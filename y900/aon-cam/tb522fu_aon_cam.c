// SPDX-License-Identifier: GPL-2.0
/*
 * TB522FU AON camera setup for the ADSP QSH gaze pipeline.
 *
 * Enables the AP-side resources required by the ADSP QSH AON camera:
 *   - camcc TITAN_TOP GDSC via a held camss runtime-PM reference
 *   - GPIO93 alt-function cam_aon_mclk4 and MCLK4 (default 19.2 MHz)
 *   - CAMCC CSIPHY4 / CSI4 PHY timer / core AHB clocks
 *   - CSIPHY4 v2.3.0 D-PHY init for OG0VE 1-lane 480.548571 Msps
 *   - CPAS AON mux release (cam_sel | mclk_sel) to the AON subsystem
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/platform_device.h>
#include <linux/pinctrl/consumer.h>
#include <linux/pinctrl/machine.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/math64.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/pm_runtime.h>
#include <linux/string.h>
#include <linux/time64.h>
#include <linux/bitops.h>
#include <linux/debugfs.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/mutex.h>
#include <linux/seq_file.h>

#define CPAS_TOP_PHYS		0xac04000UL
#define CPAS_TOP_SIZE		0x1000UL
#define CPAS_AON_SEL_OFF	0x1e0
#define CPAS_AON_MASK		0x00000101U

#define CSIPHY4_PHYS		0xadb1000UL
#define CSIPHY4_SIZE		0x2000UL

#define SM8750_PHY_RESET		0x1000
#define SM8750_PHY_LANES		0x1014
#define SM8750_PHY_POWER		0x1018
#define SM8750_PHY_CTRL7		0x101c
#define SM8750_PHY_MODE		0x108c
#define SM8750_PHY_REFGEN_STATUS	0x1184
#define SM8750_PHY_REFGEN_READY		BIT(7)

#define CSIPHY_DEFAULT_PARAMS		0
#define CSIPHY_SETTLE_CNT_LOWER_BYTE	1
#define CSIPHY_SKEW_CAL			2

/* OG0VE sensor mode: 640x480 RAW10, 1 lane, 480548571 bps/lane. */
#define OG0VE_LINK_FREQ_HZ	240274285UL
#define OG0VE_TIMER_RATE_HZ	400000000UL
#define OG0VE_LANE_MASK		(BIT(7) | BIT(0))	/* CSIPHY clk lane + D-PHY data lane 0 */

static unsigned long mclk_hz = 19200000UL;
module_param(mclk_hz, ulong, 0444);
MODULE_PARM_DESC(mclk_hz, "CAM_ASC_MCLK4 frequency in Hz (default 19200000)");

static unsigned long link_hz = OG0VE_LINK_FREQ_HZ;
module_param(link_hz, ulong, 0444);
MODULE_PARM_DESC(link_hz, "CSIPHY4 D-PHY link frequency in Hz (default 240274285)");

#include "phy4_table.h"

struct aon_clk {
	const char *compat;
	u32 id;
	const char *name;
	unsigned long rate;
	struct clk *clk;
};

static struct aon_clk aon_clks[] = {
	{ "qcom,sm8750-cambistmclkcc", 8,  "cam_bist_mclk_cc_mclk4_clk", 0, NULL },
	{ "qcom,sm8750-camcc", 49, "cam_cc_csiphy4_clk", 266666667, NULL },
	{ "qcom,sm8750-camcc", 38, "cam_cc_csi4phytimer_clk", 400000000, NULL },
	{ "qcom,sm8750-camcc", 25, "cam_cc_core_ahb_clk", 0, NULL },
};

static void __iomem *cpas_base;
static void __iomem *csi4_base;
static u32 cpas_orig;
static bool cpas_set;
static struct dentry *aon_debugfs;
static struct platform_device *camss_pdev;
static DEFINE_MUTEX(aon_lock);
static int aon_users;
static bool aon_powered;

static struct platform_device *pinctrl_pdev;
static struct pinctrl *aon_pctl;
static struct pinctrl_state *aon_pstate;
static struct pinctrl_map aon_pinmap;
static char aon_devname[32];

static struct clk *aon_of_clk(const char *compat, u32 id)
{
	struct device_node *np;
	struct of_phandle_args args = { };
	struct clk *clk;

	np = of_find_compatible_node(NULL, NULL, compat);
	if (!np)
		return ERR_PTR(-ENODEV);

	args.np = np;
	args.args_count = 1;
	args.args[0] = id;
	clk = of_clk_get_from_provider(&args);
	of_node_put(np);
	return clk;
}

static int aon_camss_get(void)
{
	struct device_node *np;
	int ret;

	np = of_find_compatible_node(NULL, NULL, "qcom,sm8750-camss");
	if (!np)
		return -ENODEV;

	camss_pdev = of_find_device_by_node(np);
	of_node_put(np);
	if (!camss_pdev)
		return -EPROBE_DEFER;

	if (!camss_pdev->dev.driver) {
		platform_device_put(camss_pdev);
		camss_pdev = NULL;
		return -EPROBE_DEFER;
	}

	ret = pm_runtime_get_sync(&camss_pdev->dev);
	if (ret < 0) {
		pm_runtime_put_noidle(&camss_pdev->dev);
		platform_device_put(camss_pdev);
		camss_pdev = NULL;
		return ret;
	}

	return 0;
}

static void aon_camss_put(void)
{
	if (!camss_pdev)
		return;

	pm_runtime_put_sync(&camss_pdev->dev);
	platform_device_put(camss_pdev);
	camss_pdev = NULL;
}

static int aon_clocks_enable(void)
{
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(aon_clks); i++) {
		struct aon_clk *c = &aon_clks[i];

		c->clk = aon_of_clk(c->compat, c->id);
		if (IS_ERR(c->clk)) {
			ret = PTR_ERR(c->clk);
			pr_err("tb522fu-aon-cam: clock %s lookup failed: %d\n",
			       c->name, ret);
			c->clk = NULL;
			return ret;
		}
		if (c->rate) {
			ret = clk_set_rate(c->clk, c->rate);
			if (ret)
				pr_warn("tb522fu-aon-cam: clk_set_rate(%s,%lu)=%d\n",
					c->name, c->rate, ret);
		}
		ret = clk_prepare_enable(c->clk);
		if (ret) {
			pr_err("tb522fu-aon-cam: clk_prepare_enable(%s)=%d\n",
			       c->name, ret);
			clk_put(c->clk);
			c->clk = NULL;
			return ret;
		}
		pr_info("tb522fu-aon-cam: %s rate=%lu\n", c->name,
			clk_get_rate(c->clk));
	}
	return 0;
}

static void aon_clocks_disable(void)
{
	int i;

	for (i = ARRAY_SIZE(aon_clks) - 1; i >= 0; i--) {
		if (aon_clks[i].clk) {
			clk_disable_unprepare(aon_clks[i].clk);
			clk_put(aon_clks[i].clk);
			aon_clks[i].clk = NULL;
		}
	}
}

static int aon_pinctrl_setup(void)
{
	int ret;

	pinctrl_pdev = platform_device_register_simple("y900-aon-mclk", 0,
						       NULL, 0);
	if (IS_ERR(pinctrl_pdev))
		return PTR_ERR(pinctrl_pdev);

	strscpy(aon_devname, dev_name(&pinctrl_pdev->dev),
		sizeof(aon_devname));

	memset(&aon_pinmap, 0, sizeof(aon_pinmap));
	aon_pinmap.dev_name = aon_devname;
	aon_pinmap.name = PINCTRL_STATE_DEFAULT;
	aon_pinmap.type = PIN_MAP_TYPE_MUX_GROUP;
	aon_pinmap.ctrl_dev_name = "f100000.pinctrl";
	aon_pinmap.data.mux.group = "gpio93";
	aon_pinmap.data.mux.function = "cam_aon_mclk4";

	ret = pinctrl_register_mappings(&aon_pinmap, 1);
	if (ret) {
		pr_err("tb522fu-aon-cam: pinctrl_register_mappings ret=%d\n", ret);
		goto err_pdev;
	}

	aon_pctl = pinctrl_get(&pinctrl_pdev->dev);
	if (IS_ERR(aon_pctl)) {
		ret = PTR_ERR(aon_pctl);
		aon_pctl = NULL;
		pr_err("tb522fu-aon-cam: pinctrl_get ret=%d\n", ret);
		goto err_unmap;
	}

	aon_pstate = pinctrl_lookup_state(aon_pctl, PINCTRL_STATE_DEFAULT);
	if (IS_ERR(aon_pstate)) {
		ret = PTR_ERR(aon_pstate);
		aon_pstate = NULL;
		pr_err("tb522fu-aon-cam: pinctrl_lookup_state ret=%d\n", ret);
		goto err_put;
	}

	ret = pinctrl_select_state(aon_pctl, aon_pstate);
	if (ret) {
		pr_err("tb522fu-aon-cam: pinctrl_select_state ret=%d\n", ret);
		goto err_put;
	}
	pr_info("tb522fu-aon-cam: pinctrl gpio93=cam_aon_mclk4 selected\n");
	return 0;

err_put:
	pinctrl_put(aon_pctl);
	aon_pctl = NULL;
err_unmap:
	pinctrl_unregister_mappings(&aon_pinmap);
err_pdev:
	platform_device_unregister(pinctrl_pdev);
	pinctrl_pdev = NULL;
	return ret;
}

static void aon_pinctrl_teardown(void)
{
	if (aon_pctl) {
		pinctrl_put(aon_pctl);
		aon_pctl = NULL;
		aon_pstate = NULL;
	}
	if (pinctrl_pdev) {
		pinctrl_unregister_mappings(&aon_pinmap);
		platform_device_unregister(pinctrl_pdev);
		pinctrl_pdev = NULL;
	}
}

static int aon_phy4_setup(void)
{
	unsigned long timer_rate = clk_get_rate(aon_clks[2].clk);
	u64 settle_ns, count;
	u32 status, val;
	u8 settle;
	int i, ret;

	if (!timer_rate)
		timer_rate = OG0VE_TIMER_RATE_HZ;

	settle_ns = 85 + div64_u64(6ULL * NSEC_PER_SEC,
				   2ULL * link_hz);
	count = div_u64(settle_ns * timer_rate, NSEC_PER_SEC);
	if (count <= 10 || count - 10 > 0xff) {
		pr_err("tb522fu-aon-cam: invalid settle count=%llu timer=%lu\n",
		       count, timer_rate);
		return -ERANGE;
	}
	settle = count - 10;
	pr_info("tb522fu-aon-cam: CSIPHY4 link=%lu Hz timer=%lu settle_ns=%llu settle=%u\n",
		link_hz, timer_rate, settle_ns, settle);

	/* Assert PHY reset while configuring lanes. */
	writel(1, csi4_base + SM8750_PHY_RESET);
	usleep_range(20, 25);

	ret = readl_poll_timeout(csi4_base + SM8750_PHY_REFGEN_STATUS, status,
				 status & SM8750_PHY_REFGEN_READY, 500, 10000);
	if (ret) {
		pr_err("tb522fu-aon-cam: CSIPHY4 refgen timeout status=%#x\n", status);
		return ret;
	}
	pr_info("tb522fu-aon-cam: CSIPHY4 refgen ready status=%#x\n", status);

	writel(OG0VE_LANE_MASK, csi4_base + SM8750_PHY_LANES);
	writel(0, csi4_base + 0x1084);
	writel(0, csi4_base + SM8750_PHY_MODE);
	usleep_range(2, 12);
	writel(0x7a, csi4_base + SM8750_PHY_CTRL7);
	writel(1, csi4_base + SM8750_PHY_POWER);

	for (i = 0; i < ARRAY_SIZE(aon_phy4_init); i++) {
		const struct aon_phy_reg *r = &aon_phy4_init[i];

		val = r->val;
		if (r->kind == CSIPHY_SETTLE_CNT_LOWER_BYTE)
			val = settle;
		else if (r->kind == CSIPHY_SKEW_CAL)
			val = 0;

		writel(val, csi4_base + r->off);
		if (r->delay_us)
			usleep_range(r->delay_us, r->delay_us + 5);
	}

	/* Keep the generic PHY's eleven interrupt sources masked. */
	for (i = 0; i < 11; i++)
		writel(0, csi4_base + 0x102c + 4 * i);

	/* Release non-combo D-PHY reset after all lanes are configured. */
	writel(2, csi4_base + SM8750_PHY_RESET);
	usleep_range(10, 15);

	pr_info("tb522fu-aon-cam: CSIPHY4 reset=%#x lanes=%#x power=%#x mode=%#x refgen=%#x\n",
		readl(csi4_base + SM8750_PHY_RESET),
		readl(csi4_base + SM8750_PHY_LANES),
		readl(csi4_base + SM8750_PHY_POWER),
		readl(csi4_base + SM8750_PHY_MODE),
		readl(csi4_base + SM8750_PHY_REFGEN_STATUS));
	pr_info("tb522fu-aon-cam: CSIPHY4 lane0 regs %#x %#x %#x %#x\n",
		readl(csi4_base + 0x0000), readl(csi4_base + 0x0004),
		readl(csi4_base + 0x0008), readl(csi4_base + 0x000c));
	return 0;
}

static int aon_enable_locked(void)
{
	int ret;

	if (aon_powered)
		return 0;

	ret = aon_camss_get();
	if (ret) {
		pr_err("tb522fu-aon-cam: camss power-up failed: %d\n", ret);
		return ret;
	}

	cpas_base = ioremap(CPAS_TOP_PHYS, CPAS_TOP_SIZE);
	if (!cpas_base) {
		ret = -ENOMEM;
		goto err_camss;
	}
	csi4_base = ioremap(CSIPHY4_PHYS, CSIPHY4_SIZE);
	if (!csi4_base) {
		ret = -ENOMEM;
		goto err_cpas;
	}

	aon_clks[0].rate = mclk_hz;
	ret = aon_pinctrl_setup();
	if (ret)
		goto err_unmap;

	ret = aon_clocks_enable();
	if (ret)
		goto err_clocks;

	cpas_orig = readl(cpas_base + CPAS_AON_SEL_OFF);
	pr_info("tb522fu-aon-cam: CPAS AON sel original=%#x\n", cpas_orig);
	/* Configure CSIPHY4 while the main camera side owns the mux. */
	writel(cpas_orig & ~CPAS_AON_MASK, cpas_base + CPAS_AON_SEL_OFF);
	usleep_range(5, 10);

	ret = aon_phy4_setup();
	if (ret) {
		writel(cpas_orig, cpas_base + CPAS_AON_SEL_OFF);
		goto err_clocks;
	}

	/* Hand CSIPHY4 and MCLK4 to the AON subsystem. */
	writel(cpas_orig | CPAS_AON_MASK, cpas_base + CPAS_AON_SEL_OFF);
	cpas_set = true;
	pr_info("tb522fu-aon-cam: CPAS AON sel written=%#x readback=%#x\n",
		cpas_orig | CPAS_AON_MASK,
		readl(cpas_base + CPAS_AON_SEL_OFF));
	aon_powered = true;
	pr_info("tb522fu-aon-cam: powered on\n");
	return 0;

err_clocks:
	aon_clocks_disable();
	aon_pinctrl_teardown();
err_unmap:
	if (csi4_base) {
		iounmap(csi4_base);
		csi4_base = NULL;
	}
err_cpas:
	if (cpas_base) {
		iounmap(cpas_base);
		cpas_base = NULL;
	}
err_camss:
	aon_camss_put();
	return ret;
}

static void aon_disable_locked(void)
{
	if (!aon_powered)
		return;

	if (cpas_set && cpas_base)
		writel(cpas_orig, cpas_base + CPAS_AON_SEL_OFF);
	cpas_set = false;
	aon_clocks_disable();
	aon_pinctrl_teardown();
	if (csi4_base) {
		iounmap(csi4_base);
		csi4_base = NULL;
	}
	if (cpas_base) {
		iounmap(cpas_base);
		cpas_base = NULL;
	}
	aon_camss_put();
	aon_powered = false;
	pr_info("tb522fu-aon-cam: powered down\n");
}

static int aon_status_show(struct seq_file *s, void *unused)
{
	static const u32 status_bases[] = {
		0x00c0, 0x04c0, 0x08c0, 0x0cc0, 0x0ec0,
	};
	int i, j;

	if (!aon_powered) {
		seq_printf(s, "state=disabled users=%d\n", aon_users);
		return 0;
	}
	seq_printf(s, "state=enabled users=%d\n", aon_users);
	if (!cpas_base || !csi4_base)
		return 0;

	seq_printf(s, "cpas_aon=%#x\n", readl(cpas_base + CPAS_AON_SEL_OFF));
	seq_printf(s, "mclk=%lu csiphy4=%lu timer=%lu ahb=%lu\n",
		   clk_get_rate(aon_clks[0].clk),
		   clk_get_rate(aon_clks[1].clk),
		   clk_get_rate(aon_clks[2].clk),
		   clk_get_rate(aon_clks[3].clk));
	seq_printf(s, "reset=%#x lanes=%#x power=%#x ctrl7=%#x mode=%#x refgen=%#x\n",
		   readl(csi4_base + SM8750_PHY_RESET),
		   readl(csi4_base + SM8750_PHY_LANES),
		   readl(csi4_base + SM8750_PHY_POWER),
		   readl(csi4_base + SM8750_PHY_CTRL7),
		   readl(csi4_base + SM8750_PHY_MODE),
		   readl(csi4_base + SM8750_PHY_REFGEN_STATUS));

	for (i = 0; i < ARRAY_SIZE(status_bases); i++) {
		seq_printf(s, "st%04x:", status_bases[i]);
		for (j = 0; j < 20; j++)
			seq_printf(s, " %08x",
				   readl(csi4_base + status_bases[i] + 4 * j));
		seq_putc(s, '\n');
	}
	for (i = 0; i < 8; i++)
		seq_printf(s, "key%04x=%08x\n", 0x0e00 + 4 * i,
			   readl(csi4_base + 0x0e00 + 4 * i));
	return 0;
}

static int aon_status_open(struct inode *inode, struct file *file)
{
	return single_open(file, aon_status_show, inode->i_private);
}

static const struct file_operations aon_status_fops = {
	.owner = THIS_MODULE,
	.open = aon_status_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

static int aon_power_open(struct inode *inode, struct file *file)
{
	int ret = 0;

	mutex_lock(&aon_lock);
	if (aon_users == 0) {
		ret = aon_enable_locked();
		if (ret)
			goto out;
	}
	aon_users++;
out:
	mutex_unlock(&aon_lock);
	return ret;
}

static int aon_power_release(struct inode *inode, struct file *file)
{
	mutex_lock(&aon_lock);
	if (aon_users > 0)
		aon_users--;
	if (aon_users == 0 && aon_powered)
		aon_disable_locked();
	mutex_unlock(&aon_lock);
	return 0;
}

static const struct file_operations aon_power_fops = {
	.owner = THIS_MODULE,
	.open = aon_power_open,
	.release = aon_power_release,
};

static struct miscdevice aon_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "tb522fu-aon-cam",
	.fops = &aon_power_fops,
	.mode = 0660,
};

static int __init aon_cam_init(void)
{
	int ret;

	aon_clks[0].rate = mclk_hz;
	ret = misc_register(&aon_misc);
	if (ret) {
		pr_err("tb522fu-aon-cam: misc_register failed: %d\n", ret);
		return ret;
	}

	aon_debugfs = debugfs_create_file("y900_aon", 0400, NULL, NULL,
					  &aon_status_fops);
	if (IS_ERR(aon_debugfs))
		aon_debugfs = NULL;
	pr_info("tb522fu-aon-cam: loaded (powered down; open /dev/%s to enable)\n",
		aon_misc.name);
	return 0;
}

static void __exit aon_cam_exit(void)
{
	debugfs_remove(aon_debugfs);
	misc_deregister(&aon_misc);
	mutex_lock(&aon_lock);
	if (aon_powered)
		aon_disable_locked();
	mutex_unlock(&aon_lock);
	pr_info("tb522fu-aon-cam: removed\n");
}

module_init(aon_cam_init);
module_exit(aon_cam_exit);
MODULE_SOFTDEP("pre: qcom_camss camcc_sm8750 cambistmclkcc_sm8750");
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("TB522FU on-demand AON camera MCLK/CPAS/CSIPHY4 setup for QSH gaze");

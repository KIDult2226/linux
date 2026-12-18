// SPDX-License-Identifier: GPL-2.0-only
/*
 * tb522fu-cdsp-enable - one-shot, non-persistent activation of the SM8750 CDSP
 * remoteproc on the Lenovo TB522FU (Y900) device tree.
 *
 * The Hexagon "NPU" on this SoC is the CDSP compute image running in the NSP
 * power domain; there is no separate NPU node. The boot device tree carries the
 * whole node (cx/mxc/nsp power domains, three reserved carveouts, a
 * qcom,non-secure-domain fastrpc child with eleven compute contexts) but marks
 * remoteproc@32300000 "disabled", so neither the PAS driver nor fastrpc binds.
 *
 * Mechanism (identical to the Iris bring-up; drivers/of/platform.c:of_platform_notify):
 * a status update from "disabled" to "okay" is an OF_RECONFIG_CHANGE_ADD on a
 * node whose parent is an OF_POPULATED_BUS, so the notifier creates the platform
 * device and qcom_q6v5_pas probes it. Nothing touches disk, no firmware is
 * installed, no service or global sysctl is changed: the change lives until the
 * next reboot and the module has no exit path on purpose.
 *
 * Firmware naming: the PAS descriptor's fallbacks are "cdsp.mdt" and
 * "cdsp_dtb.mdt" searched only in the standard firmware roots. Instead of that
 * fallback (or a global firmware search override) this changeset *adds* the
 * board-scoped "firmware-name" string list, exactly as the board DTS patch
 * would:
 *
 *     firmware-name = "qcom/sm8750/lenovo/tb522fu/cdsp.mdt",
 *                     "qcom/sm8750/lenovo/tb522fu/cdsp_dtb.mdt";
 *
 * qcom_pas_probe() reads index 0 with of_property_read_string() for the image
 * and index 1 with of_property_read_string_index() for the configuration blob,
 * so order is significant and is asserted after the apply.
 *
 * Loading without arguments only validates and refuses to act (-ECANCELED, so
 * the module is not left loaded). "confirm=1" performs the change.
 */
#include <linux/firmware.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_platform.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>
#include <linux/sizes.h>
#include <linux/string.h>
#include <linux/utsname.h>

#define PFX "tb522fu-cdsp: "

#define CDSP_PATH	"/soc@0/remoteproc@32300000"
#define APPS_SMMU_PATH	"/soc@0/iommu@15000000"
#define CDSP_LABEL	"cdsp"
#define CDSP_REMOTE_PID	5
#define CDSP_NCB	11

static const char * const cdsp_fw_names[] = {
	"qcom/sm8750/lenovo/tb522fu/cdsp.mdt",
	"qcom/sm8750/lenovo/tb522fu/cdsp_dtb.mdt",
};

/* Carveouts the node must reference, in the order qcom_q6v5_pas expects.
 * Derived from the stock runtime layout; the vendor tree uses the same three
 * regions and the same order, and pas assigns index 2 (global sync) to the DSP.
 */
static const struct {
	const char *name;
	u64 base;
	u64 size;
} want_regions[] = {
	{ "cdsp",         0x9d200000, 0x1900000 },
	{ "q6-cdsp-dtb",  0x9eb00000, 0x80000   },
	{ "global-sync",  0x82600000, 0x100000  },
};

/* Compute context ids present in sm8750.dtsi (cb9 is secure, kept downstream). */
#define CB_MASK (((1U << 1) | (1U << 2) | (1U << 3) | (1U << 4) | \
		  (1U << 5) | (1U << 6) | (1U << 7) | (1U << 8) | \
		  (1U << 12) | (1U << 13) | (1U << 14)))

static bool confirm;
module_param(confirm, bool, 0444);
MODULE_PARM_DESC(confirm,
		 "0 (default): validate only and refuse to change anything. "
		 "1: enable the CDSP node for this boot.");

static void set_error(const char *why)
{
	pr_err(PFX "%s\n", why);
}

static int check_board(void)
{
	struct device_node *root;
	int ret;

	/*
	 * vermagic already pins the exact kernel ABI. Do not hardcode a
	 * release string here: the same module source is built against every
	 * updated TB522FU kernel and its per-release activate script pins the
	 * expected release and module hash.
	 */
	root = of_find_node_by_path("/");
	if (!root) {
		set_error("no device tree");
		return -ENODEV;
	}
	ret = of_device_is_compatible(root, "lenovo,y900");
	of_node_put(root);
	if (!ret) {
		set_error("device tree is not lenovo,y900");
		return -ENODEV;
	}
	pr_info(PFX "kernel %s board lenovo,y900\n", init_utsname()->release);
	return 0;
}

static int check_regions(struct device_node *cdsp)
{
	struct device_node *rmem __free(device_node) = of_find_node_by_path("/reserved-memory");
	struct resource res;
	int i, ret;

	if (!rmem || of_property_count_u32_elems(cdsp, "memory-region") != ARRAY_SIZE(want_regions))
		return -EINVAL;
	for (i = 0; i < ARRAY_SIZE(want_regions); i++) {
		/* Check the actual reference, not a tree-wide name search. */
		struct device_node *np __free(device_node) = of_parse_phandle(cdsp, "memory-region", i);

		if (!np || np->parent != rmem || !of_node_name_eq(np, want_regions[i].name) ||
		    !of_property_read_bool(np, "no-map")) {
			pr_err(PFX "unexpected memory-region[%d]: %pOF\n", i, np);
			return -EINVAL;
		}
		ret = of_reserved_mem_region_to_resource(cdsp, i, &res);
		if (ret)
			return ret;
		if (res.start != want_regions[i].base || resource_size(&res) != want_regions[i].size) {
			pr_err(PFX "unexpected reservation for %pOF: %pr\n", np, &res);
			return -EINVAL;
		}
		pr_info(PFX "memory-region[%d] %pOF %pr\n", i, np, &res);
	}
	return 0;
}

static int check_children(struct device_node *cdsp)
{
	struct device_node *glink, *fastrpc, *cb;
	struct device_node *smmu __free(device_node) = of_find_node_by_path(APPS_SMMU_PATH);
	u32 pid = 0, reg, seen = 0, cells;
	int n = 0, ret = -EINVAL;

	if (!smmu || !of_device_is_compatible(smmu, "qcom,sm8750-smmu-500") ||
	    !of_device_is_available(smmu) || of_property_read_u32(smmu, "#iommu-cells", &cells) ||
	    cells != 2)
		return -ENODEV;

	glink = of_get_child_by_name(cdsp, "glink-edge");
	if (!glink) {
		set_error("no glink-edge child");
		return -ENODEV;
	}
	if (of_property_read_u32(glink, "qcom,remote-pid", &pid) || pid != CDSP_REMOTE_PID) {
		pr_err(PFX "glink-edge qcom,remote-pid is %u, expected %d\n",
		       pid, CDSP_REMOTE_PID);
		goto put_glink;
	}
	if (of_property_match_string(glink, "label", CDSP_LABEL) != 0) {
		set_error("unexpected glink label");
		goto put_glink;
	}

	fastrpc = of_get_child_by_name(glink, "fastrpc");
	if (!fastrpc) {
		set_error("no fastrpc child");
		goto put_glink;
	}
	if (!of_device_is_compatible(fastrpc, "qcom,fastrpc")) {
		set_error("fastrpc child is not qcom,fastrpc");
		goto put_fastrpc;
	}
	if (!of_property_read_bool(fastrpc, "qcom,non-secure-domain")) {
		set_error("fastrpc child is not a non-secure domain");
		goto put_fastrpc;
	}
	if (of_property_match_string(fastrpc, "label", CDSP_LABEL) != 0) {
		set_error("unexpected fastrpc label");
		goto put_fastrpc;
	}
	if (of_property_match_string(fastrpc, "qcom,glink-channels", "fastrpcglink-apps-dsp") != 0) {
		set_error("fastrpc child has no glink channel");
		goto put_fastrpc;
	}

	for_each_available_child_of_node(fastrpc, cb) {
		int streams, j;
		u32 sid = 0;

		if (!of_device_is_compatible(cb, "qcom,fastrpc-compute-cb"))
			continue;
		if (of_property_read_u32(cb, "reg", &reg)) {
			set_error("a compute context has no reg");
			of_node_put(cb);
			goto put_fastrpc;
		}
		if (reg >= 32 || !(CB_MASK & BIT(reg))) {
			pr_err(PFX "unexpected compute context id %u\n", reg);
			of_node_put(cb);
			goto put_fastrpc;
		}
		if (seen & BIT(reg)) {
			pr_err(PFX "duplicate compute context id %u\n", reg);
			of_node_put(cb);
			goto put_fastrpc;
		}
		seen |= BIT(reg);

		/* Each specifier includes the phandle before its two arguments. */
		streams = of_count_phandle_with_args(cb, "iommus", "#iommu-cells");
		if (streams <= 0 || of_property_count_u32_elems(cb, "iommus") != 3 * streams) {
			pr_err(PFX "compute context %u has invalid iommus\n", reg);
			of_node_put(cb);
			goto put_fastrpc;
		}
		for (j = 0; j < streams; j++) {
			struct of_phandle_args args = {};
			int err = of_parse_phandle_with_args(cb, "iommus", "#iommu-cells", j, &args);

			if (err || args.np != smmu || args.args_count != 2) {
				pr_err(PFX "compute context %u invalid stream %d\n", reg, j);
				of_node_put(args.np);
				of_node_put(cb);
				goto put_fastrpc;
			}
			if (!j)
				sid = args.args[0];
			of_node_put(args.np);
		}
		pr_info(PFX "compute-cb %u first SID %#x (%d streams)\n", reg, sid, streams);
		n++;
	}
	if (n != CDSP_NCB) {
		pr_err(PFX "%d compute contexts, expected %d\n", n, CDSP_NCB);
		goto put_fastrpc;
	}
	if (seen != CB_MASK) {
		pr_err(PFX "compute context set 0x%04x, expected 0x%04x\n",
		       seen, CB_MASK);
		goto put_fastrpc;
	}
	pr_info(PFX "fastrpc: non-secure, %d compute contexts, label cdsp\n", n);
	ret = 0;

put_fastrpc:
	of_node_put(fastrpc);
put_glink:
	of_node_put(glink);
	return ret;
}

static int check_firmware(void)
{
	const struct firmware *fw;
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(cdsp_fw_names); i++) {
		/* device = NULL so this is not cached against the remoteproc */
		ret = request_firmware(&fw, cdsp_fw_names[i], NULL);
		if (ret) {
			pr_err(PFX "%s not found under the standard firmware roots\n",
			       cdsp_fw_names[i]);
			return ret;
		}
		pr_info(PFX "firmware %s %zu bytes\n", cdsp_fw_names[i], fw->size);
		release_firmware(fw);
	}
	return 0;
}

static int __init tb522fu_cdsp_enable(void)
{
	const char *fwname[2] = { NULL, NULL };
	struct device_node *cdsp;
	struct of_changeset cs;
	struct platform_device *pdev;
	int ret;

	ret = check_board();
	if (ret)
		return ret;

	cdsp = of_find_node_by_path(CDSP_PATH);
	if (!cdsp) {
		set_error("remoteproc@32300000 is not in the live tree");
		return -ENODEV;
	}

	if (!of_device_is_compatible(cdsp, "qcom,sm8750-cdsp-pas")) {
		set_error("node is not qcom,sm8750-cdsp-pas");
		ret = -ENODEV;
		goto put;
	}
	if (of_property_match_string(cdsp, "status", "disabled") != 0) {
		set_error("node is not in status disabled; nothing to do");
		ret = -EBUSY;
		goto put;
	}
	if (of_property_present(cdsp, "firmware-name")) {
		set_error("node already carries firmware-name; drop the extra source");
		ret = -EBUSY;
		goto put;
	}
	pdev = of_find_device_by_node(cdsp);
	if (pdev) {
		put_device(&pdev->dev);
		set_error("a platform device already exists for this node");
		ret = -EBUSY;
		goto put;
	}

	ret = check_regions(cdsp);
	if (ret)
		goto put;
	ret = check_children(cdsp);
	if (ret)
		goto put;
	ret = check_firmware();
	if (ret)
		goto put;

	if (!confirm) {
		pr_info(PFX "validation passed; refusing to act (insmod with confirm=1 to enable)\n");
		ret = -ECANCELED;
		goto put;
	}

	of_changeset_init(&cs);
	/* firmware-name first: when the status change fires the notifier and
	 * qcom_q6v5_pas probes, the board path must already be readable.
	 */
	ret = of_changeset_add_prop_string_array(&cs, cdsp, "firmware-name",
						 cdsp_fw_names,
						 ARRAY_SIZE(cdsp_fw_names));
	if (!ret)
		ret = of_changeset_update_prop_string(&cs, cdsp, "status", "okay");
	if (!ret)
		ret = of_changeset_apply(&cs);
	of_changeset_destroy(&cs);
	if (ret) {
		set_error("changeset apply failed");
		goto put;
	}

	/* Read back the list the PAS driver will use, in order. */
	if (of_property_read_string_index(cdsp, "firmware-name", 0, &fwname[0]) ||
	    of_property_read_string_index(cdsp, "firmware-name", 1, &fwname[1]) ||
	    strcmp(fwname[0], cdsp_fw_names[0]) ||
	    strcmp(fwname[1], cdsp_fw_names[1])) {
		set_error("firmware-name did not read back as two board strings");
		ret = -EINVAL;
		goto put;
	}
	pr_info(PFX "firmware-name[0] = %s\n", fwname[0]);
	pr_info(PFX "firmware-name[1] = %s\n", fwname[1]);

	pdev = of_find_device_by_node(cdsp);
	if (pdev) {
		pr_info(PFX "platform device %s, driver %s\n", dev_name(&pdev->dev),
			pdev->dev.driver ? pdev->dev.driver->name : "<none>");
		put_device(&pdev->dev);
	} else {
		set_error("no platform device was created");
		ret = -ENODEV;
		goto put;
	}
	pr_info(PFX "CDSP enabled for this boot only; reboot to revert\n");
	ret = 0;
put:
	of_node_put(cdsp);
	return ret;
}
module_init(tb522fu_cdsp_enable);

MODULE_DESCRIPTION("Lenovo TB522FU: activate the SM8750 CDSP until reboot");
MODULE_LICENSE("GPL");
MODULE_AUTHOR("tb522fu-npu");

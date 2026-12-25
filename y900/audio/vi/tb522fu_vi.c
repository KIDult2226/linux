// SPDX-License-Identifier: GPL-2.0-only
/* Install the diagnostic link before coldplug, never rebind a live card. */
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>

#define BEDAIS "/soc@0/remoteproc@6800000/glink-edge/gpr/service@1/bedais"
#define SPEAKERS "/sound/speaker-dai-link"

static const u8 vi_overlay[] __initconst __aligned(8) = {
#include "vi.inc"
};

static bool __init cells_match(const char *path, const char *prop,
			       const u32 *expected, size_t count)
{
	struct device_node *np = of_find_node_by_path(path);
	u32 values[6];
	bool ok = np && of_device_is_available(np) && count <= ARRAY_SIZE(values) &&
		of_property_count_u32_elems(np, prop) == count &&
		!of_property_read_u32_array(np, prop, values, count) &&
		!memcmp(values, expected, count * sizeof(*values));

	of_node_put(np);
	return ok;
}

static bool __init missing(const char *path)
{
	struct device_node *np = of_find_node_by_path(path);

	of_node_put(np);
	return !np;
}

static int __init vi_init(void)
{
	static const u32 pins[] = { 0x187, 0x188, 0x189 };
	static const u32 cpu[] = { 0x18a, 0x28 };
	static const u32 codec[] = { 0x18e, 0x18f, 0x190, 0x191, 0x192, 0x193 };
	static const u32 platform[] = { 0x18d };
	static const u32 clocks[] = { 0x9b, 0x25, 1 };
	struct platform_device *pdev;
	struct device_node *np;
	int id = 0, ret;

	if (!of_machine_is_compatible("lenovo,y900") ||
	    !of_machine_is_compatible("qcom,sm8750") ||
	    !cells_match("/sound", "pinctrl-0", pins, ARRAY_SIZE(pins)) ||
	    !cells_match(SPEAKERS "/cpu", "sound-dai", cpu, ARRAY_SIZE(cpu)) ||
	    !cells_match(SPEAKERS "/codec", "sound-dai", codec, ARRAY_SIZE(codec)) ||
	    !cells_match(SPEAKERS "/platform", "sound-dai", platform, ARRAY_SIZE(platform)) ||
	    !cells_match(BEDAIS "/dai@28", "clocks", clocks, ARRAY_SIZE(clocks)) ||
	    !missing(BEDAIS "/dai@29") || !missing("/sound/vi-feedback-dai-link") ||
	    !missing("/soc@0/pinctrl@f100000/tb522fu-tdm-data0-state"))
		return -ENODEV;

	np = of_find_node_by_path(BEDAIS);
	if (!np || np->phandle != cpu[0]) {
		of_node_put(np);
		return -ENODEV;
	}
	pdev = of_find_device_by_node(np);
	of_node_put(np);
	if (pdev) {
		put_device(&pdev->dev);
		return -EBUSY;
	}
	np = of_find_node_by_path("/sound");
	pdev = of_find_device_by_node(np);
	of_node_put(np);
	if (!pdev)
		return -ENODEV;
	device_lock(&pdev->dev);
	ret = pdev->dev.driver ? -EBUSY : 0;
	device_unlock(&pdev->dev);
	put_device(&pdev->dev);
	if (ret)
		return ret;

	/* The caller runs before udev and refuses loaded sound modules. The
	 * overlay is boot-lifetime: never detach nodes while ASoC owns them. */
	return of_overlay_fdt_apply(vi_overlay, sizeof(vi_overlay), &id, NULL);
}
module_init(vi_init);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("TB522FU loom10 pre-coldplug secondary TDM input");

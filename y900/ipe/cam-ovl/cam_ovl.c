// SPDX-License-Identifier: GPL-2.0-only
/* Runtime spike: apply minimal SM8750 ICP/IPE overlay and create camera node. */
#include <linux/err.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>

static const unsigned char cam_overlay[] __initconst __aligned(8) = {
#include "cam-ipe.inc"
};

static int overlay_id = -1;
static struct platform_device *cam_pdev;
static bool cam_pdev_hold_ref;

static bool __init phandle_is(const char *path, u32 expected)
{
	struct device_node *np = of_find_node_by_path(path);
	bool ok = np && np->phandle == expected;

	of_node_put(np);
	return ok;
}

static int __init cam_ovl_init(void)
{
	struct device_node *np;
	int ret;

	if (!of_machine_is_compatible("lenovo,y900") ||
	    !of_machine_is_compatible("qcom,sm8750"))
		return -ENODEV;

	if (!phandle_is("/soc@0/clock-controller@ade0000", 0xd1) ||
	    !phandle_is("/soc@0/clock-controller@100000", 0x2d) ||
	    !phandle_is("/soc@0/iommu@15000000", 0x2c)) {
		pr_err("cam-ovl: base phandle mismatch, refusing overlay\n");
		return -ENODEV;
	}

	np = of_find_compatible_node(NULL, NULL, "qcom,camera");
	if (np) {
		of_node_put(np);
		pr_err("cam-ovl: qcom,camera already exists\n");
		return -EBUSY;
	}

	ret = of_overlay_fdt_apply(cam_overlay, sizeof(cam_overlay),
				   &overlay_id, NULL);
	if (ret) {
		pr_err("cam-ovl: overlay apply failed rc=%d\n", ret);
		return ret;
	}

	np = of_find_node_by_path("/soc@0/qcom,camera");
	if (!np) {
		pr_err("cam-ovl: camera node missing after overlay\n");
		of_overlay_remove(&overlay_id);
		overlay_id = -1;
		return -ENODEV;
	}

	if (!of_node_check_flag(np, OF_POPULATED)) {
		cam_pdev = of_platform_device_create(np, NULL, NULL);
		if (!cam_pdev) {
			pr_err("cam-ovl: failed to create camera platform device\n");
			of_node_put(np);
			of_overlay_remove(&overlay_id);
			overlay_id = -1;
			return -ENODEV;
		}
	} else {
		cam_pdev = of_find_device_by_node(np);
		cam_pdev_hold_ref = cam_pdev != NULL;
		if (!cam_pdev)
			pr_warn("cam-ovl: camera node populated but device not found yet\n");
	}
	of_node_put(np);

	pr_info("cam-ovl: applied id=%d camera device=%p ref=%d\n",
		overlay_id, cam_pdev, cam_pdev_hold_ref);
	return 0;
}

static void __exit cam_ovl_exit(void)
{
	if (cam_pdev) {
		device_for_each_child_reverse(&cam_pdev->dev, NULL,
					     of_platform_device_destroy);
		of_platform_device_destroy(&cam_pdev->dev, NULL);
		if (cam_pdev_hold_ref)
			platform_device_put(cam_pdev);
		cam_pdev = NULL;
		cam_pdev_hold_ref = false;
	}
	if (overlay_id >= 0) {
		of_overlay_remove(&overlay_id);
		overlay_id = -1;
	}
	pr_info("cam-ovl: removed\n");
}

module_init(cam_ovl_init);
module_exit(cam_ovl_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Y900 runtime SM8750 ICP/IPE DT overlay spike");

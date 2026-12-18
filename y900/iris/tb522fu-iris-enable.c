// SPDX-License-Identifier: GPL-2.0-only
// Enable the existing Iris on the TB522FU loom7 DT, without replacing the boot image.
#include <linux/module.h>
#include <linux/of.h>

static int __init tb522fu_enable_iris(void)
{
	struct device_node *board, *codec;
	struct of_changeset cs;
	int ret;

	board = of_find_node_by_path("/");
	ret = of_device_is_compatible(board, "lenovo,y900");
	of_node_put(board);
	if (!ret)
		return -ENODEV;

	codec = of_find_node_by_path("/soc@0/video-codec@aa00000");
	if (!codec || !of_device_is_compatible(codec, "qcom,sm8750-iris")) {
		ret = -ENODEV;
		goto put;
	}
	if (of_property_match_string(codec, "status", "disabled") != 0) {
		ret = -EBUSY;
		goto put;
	}

	/* The OF notifier creates the platform device, using the original IOMMU,
	 * power domains, OPP table, and firmware reservation. The copied string
	 * stays in the tree. Never hot-remove devices beneath open V4L2 handles.
	 */
	of_changeset_init(&cs);
	ret = of_changeset_update_prop_string(&cs, codec, "status", "okay");
	if (!ret) {
		ret = of_changeset_apply(&cs);
		if (ret && of_device_is_available(codec))
			of_changeset_revert(&cs);
	}
	of_changeset_destroy(&cs);
put:
	of_node_put(codec);
	return ret;
}
module_init(tb522fu_enable_iris);
MODULE_DESCRIPTION("Lenovo TB522FU: activate SM8750 Iris until reboot");
MODULE_LICENSE("GPL");

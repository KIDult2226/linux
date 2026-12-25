// SPDX-License-Identifier: GPL-2.0-only
/*
 * Lenovo Y900 speaker-ID GPIO driver.
 *
 * The stock vendor_dlkm module reads the speaker strap GPIO and exposes
 * 0/1 through /sys/kernel/spk_id_gpio_level/spk_id_level for the Android
 * audio HAL. Keep that sysfs ABI so userspace can consume the board ID.
 */

#include <linux/err.h>
#include <linux/gpio/consumer.h>
#include <linux/kobject.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/sysfs.h>

#include "spk_id.h"

static struct gpio_desc *spk_id_desc;
static int spk_id_level;
static struct kobject *spk_id_kobj;

int spk_id_get_level(void)
{
	return spk_id_level;
}
EXPORT_SYMBOL_GPL(spk_id_get_level);

static ssize_t spk_id_level_show(struct kobject *kobj,
				 struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", spk_id_level);
}

static ssize_t spk_id_level_store(struct kobject *kobj,
				  struct kobj_attribute *attr,
				  const char *buf, size_t count)
{
	int level;
	int ret;

	ret = kstrtoint(buf, 10, &level);
	if (ret) {
		pr_err("spk_id: Failed to convert input to integer\n");
		return ret;
	}
	if (level < 0 || level > 1) {
		pr_err("spk_id: Input level out of range (must be 0 or 1)\n");
		return -EINVAL;
	}

	spk_id_level = level;
	pr_info("spk_id: Level updated to %d via sysfs\n", level);
	return count;
}

static struct kobj_attribute spk_id_level_attr =
	__ATTR(spk_id_level, 0644, spk_id_level_show, spk_id_level_store);

static int spk_id_probe(struct platform_device *pdev)
{
	int ret;

	/* The stock property is "spk-id"; gpiod_get("spk-id") resolves the
	 * standard "spk-id-gpio" binding added to the board DTS. */
	spk_id_desc = devm_gpiod_get(&pdev->dev, "spk-id", GPIOD_IN);
	if (IS_ERR(spk_id_desc))
		return dev_err_probe(&pdev->dev, PTR_ERR(spk_id_desc),
				     "spk_id: Failed to request speaker ID GPIO\n");

	spk_id_level = gpiod_get_raw_value(spk_id_desc);
	pr_info("spk_id: GPIO initial level: %d\n", spk_id_level);

	spk_id_kobj = kobject_create_and_add("spk_id_gpio_level", kernel_kobj);
	if (!spk_id_kobj)
		return -ENOMEM;
	ret = sysfs_create_file(spk_id_kobj, &spk_id_level_attr.attr);
	if (ret) {
		pr_err("spk_id: Failed to create sysfs attribute, error=%d\n",
		       ret);
		kobject_put(spk_id_kobj);
		spk_id_kobj = NULL;
		return ret;
	}

	dev_info(&pdev->dev, "spk_id: Driver probed successfully\n");
	return 0;
}

static void spk_id_remove(struct platform_device *pdev)
{
	if (spk_id_kobj) {
		sysfs_remove_file(spk_id_kobj, &spk_id_level_attr.attr);
		kobject_put(spk_id_kobj);
		spk_id_kobj = NULL;
	}
	dev_info(&pdev->dev, "spk_id: Driver remove called\n");
}

static void spk_id_shutdown(struct platform_device *pdev)
{
	pr_info("spk_id: GPIO released during shutdown\n");
}

static const struct of_device_id spk_id_of_match[] = {
	{ .compatible = "lenovo,speaker_id" },
	{ }
};
MODULE_DEVICE_TABLE(of, spk_id_of_match);

static struct platform_driver spk_id_driver = {
	.driver = {
		.name = "spk_id",
		.of_match_table = spk_id_of_match,
	},
	.probe = spk_id_probe,
	.remove = spk_id_remove,
	.shutdown = spk_id_shutdown,
};
module_platform_driver(spk_id_driver);

MODULE_AUTHOR("wangjie46@lenovo.com");
MODULE_DESCRIPTION("Lenovo Y900 speaker ID GPIO driver with sysfs interface");
MODULE_LICENSE("GPL");

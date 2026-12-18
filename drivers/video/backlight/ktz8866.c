// SPDX-License-Identifier: GPL-2.0-only
/*
 * Backlight driver for the Kinetic KTZ8866
 *
 * Copyright (C) 2022, 2023 Jianhua Lu <lujianhua000@gmail.com>
 */

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/regmap.h>

#define DEFAULT_BRIGHTNESS 1102
#define REG_MAX 0x15

/* reg */
#define DEVICE_ID 0x01
#define BL_CFG1 0x02
#define BL_CFG2 0x03
#define BL_BRT_LSB 0x04
#define BL_BRT_MSB 0x05
#define BL_EN 0x08
#define LCD_BIAS_CFG1 0x09
#define LCD_BIAS_CFG2 0x0A
#define LCD_BIAS_CFG3 0x0B
#define LCD_BOOST_CFG 0x0C
#define OUTP_CFG 0x0D
#define OUTN_CFG 0x0E
#define FLAG 0x0F
#define BL_OPTION1 0x10
#define BL_OPTION2 0x11
#define PWM2DIG_LSBs 0x12
#define PWM2DIG_MSBs 0x13
#define BL_DIMMING 0x14
#define PWM_RAMP_TIME 0x15

/* KTZ8869 moves the global enable out of the current-sink mask. */
#define KTZ8869_BL_ENABLE 0x01
#define KTZ8869_BL_ENABLE_BIT BIT(0)

/* definition */
#define BL_EN_BIT BIT(6)
#define BL_EN_SINKS GENMASK(5, 0)
#define LCD_BIAS_EN 0x9F
#define PWM_HYST 0x5

struct ktz8866_chip_data {
	unsigned int max_brightness;
	unsigned int lsb_mask;
	unsigned int lsb_shift;
	unsigned int default_brightness;
	bool write_only;
	bool separate_enable;
};

struct ktz8866 {
	struct i2c_client *client;
	struct regmap *regmap;
	const struct ktz8866_chip_data *chip;
	bool led_on;
	unsigned int enable_mask;
	struct gpio_desc *enable_gpio;
	struct backlight_device *backlight;
	/* Second chip driving the other LED strings of the same panel */
	struct ktz8866 *secondary;
};

/* The datasheet register map has no 0x00, 0x06 or 0x07. */
static bool ktz8866_readable_reg(struct device *dev, unsigned int reg)
{
	return (reg >= DEVICE_ID && reg <= BL_BRT_MSB) || (reg >= BL_EN && reg <= REG_MAX);
}

/* Reading FLAG clears the fault bits it reports. */
static bool ktz8866_precious_reg(struct device *dev, unsigned int reg)
{
	return reg == FLAG;
}

static const struct regmap_config ktz8866_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = REG_MAX,
	.readable_reg = ktz8866_readable_reg,
	.precious_reg = ktz8866_precious_reg,
};

static int ktz8866_write(struct ktz8866 *ktz, unsigned int reg,
			 unsigned int val)
{
	int ret = regmap_write(ktz->regmap, reg, val);

	dev_dbg(&ktz->client->dev,
		"DISPLAY_OUTPUT write reg=%#x value=%#x ret=%d\n", reg, val, ret);
	return ret;
}

static int ktz8866_update_bits(struct ktz8866 *ktz, unsigned int reg,
			       unsigned int mask, unsigned int val)
{
	return regmap_update_bits(ktz->regmap, reg, mask, val);
}

static int ktz8869_set_brightness(struct ktz8866 *ktz, unsigned int brightness)
{
	int ret;

	/* Match the stock sequence: code first, then the global enable. */
	ret = ktz8866_write(ktz, BL_BRT_LSB, brightness & 0xf);
	if (ret)
		return ret;
	ret = ktz8866_write(ktz, BL_BRT_MSB, brightness >> 4);
	if (ret)
		return ret;

	/* Register 0x08 contains eight sink enables, not a global enable. */
	ret = ktz8866_write(ktz, KTZ8869_BL_ENABLE,
			    brightness ? KTZ8869_BL_ENABLE_BIT : 0);
	if (!ret)
		ktz->led_on = brightness != 0;

	return ret;
}

static int ktz8866_set_brightness(struct ktz8866 *ktz, unsigned int brightness)
{
	int ret;

	if (brightness > ktz->chip->max_brightness)
		return -EINVAL;
	if (ktz->chip->separate_enable)
		return ktz8869_set_brightness(ktz, brightness);

	if (brightness == 0) {
		if (ktz->chip->write_only) {
			ktz->enable_mask &= ~BL_EN_BIT;
			ret = ktz8866_write(ktz, BL_EN, ktz->enable_mask);
		} else {
			ret = ktz8866_update_bits(ktz, BL_EN, BL_EN_BIT, 0);
		}
		if (ret)
			return ret;
		ktz->led_on = false;
	}

	/* Set brightness */
	ret = ktz8866_write(ktz, BL_BRT_LSB, brightness & ktz->chip->lsb_mask);
	if (ret)
		return ret;

	ret = ktz8866_write(ktz, BL_BRT_MSB,
			    (brightness >> ktz->chip->lsb_shift) & 0xff);
	if (ret)
		return ret;

	if (!ktz->led_on && brightness > 0) {
		if (ktz->chip->write_only) {
			ktz->enable_mask |= BL_EN_BIT;
			ret = ktz8866_write(ktz, BL_EN, ktz->enable_mask);
		} else {
			ret = ktz8866_update_bits(ktz, BL_EN, BL_EN_BIT, BL_EN_BIT);
		}
		if (ret)
			return ret;
		ktz->led_on = true;
	}

	return 0;
}

static int ktz8866_backlight_update_status(struct backlight_device *backlight_dev)
{
	struct ktz8866 *ktz = bl_get_data(backlight_dev);
	unsigned int brightness = backlight_get_brightness(backlight_dev);
	int ret;

	dev_dbg(&ktz->client->dev,
		"DISPLAY_OUTPUT update requested=%d effective=%u power=%d state=%#x\n",
		backlight_dev->props.brightness, brightness,
		backlight_dev->props.power, backlight_dev->props.state);
	ret = ktz8866_set_brightness(ktz, brightness);
	dev_dbg(&ktz->client->dev,
		"DISPLAY_OUTPUT primary ret=%d led_on=%d\n", ret, ktz->led_on);
	if (ret || !ktz->secondary)
		return ret;

	ret = ktz8866_set_brightness(ktz->secondary, brightness);
	dev_dbg(&ktz->secondary->client->dev,
		"DISPLAY_OUTPUT secondary ret=%d led_on=%d\n",
		ret, ktz->secondary->led_on);
	return ret;
}

static const struct backlight_ops ktz8866_backlight_ops = {
	.options = BL_CORE_SUSPENDRESUME,
	.update_status = ktz8866_backlight_update_status,
};

/*
 * Apply the configuration of node @np to @ktz. The current sinks are set
 * without touching BL_EN_BIT, so a backlight that is already on stays on.
 */
static int ktz8866_init_chip(struct ktz8866 *ktz, const struct device_node *np)
{
	u8 sequence[64];
	unsigned int val = 0;
	int count;
	int ret;

	if (ktz->chip->write_only) {
		count = of_property_count_u8_elems(np, "ktz,init-sequence");
		if (count < 0 && count != -EINVAL)
			return count;
		if (count > 0) {
			if (count & 1 || count > sizeof(sequence))
				return -EINVAL;
			ret = of_property_read_u8_array(np, "ktz,init-sequence",
							sequence, count);
			if (ret)
				return ret;
			for (int i = 0; i < count; i += 2) {
				ret = ktz8866_write(ktz, sequence[i], sequence[i + 1]);
				if (ret)
					return ret;
			}
		}

		if (!of_property_read_u32(np, "ktz,enable-mask", &val))
			ktz->enable_mask = val;
		else
			ktz->enable_mask = BL_EN_BIT | BL_EN_SINKS;
		ktz->led_on = !!(ktz->enable_mask & BL_EN_BIT);
		return 0;
	}

	if (!of_property_read_u32(np, "current-num-sinks", &val))
		ret = ktz8866_update_bits(ktz, BL_EN, BL_EN_SINKS, BIT(val) - 1);
	else
		/* Enable all 6 current sinks if the number of current sinks isn't specified. */
		ret = ktz8866_update_bits(ktz, BL_EN, BL_EN_SINKS, BL_EN_SINKS);
	if (ret)
		return ret;

	if (!of_property_read_u32(np, "kinetic,current-ramp-delay-ms", &val)) {
		if (val <= 128)
			ret = ktz8866_write(ktz, BL_CFG2, BIT(7) | (ilog2(val) << 3) | PWM_HYST);
		else
			ret = ktz8866_write(ktz, BL_CFG2,
					    BIT(7) | ((5 + val / 64) << 3) | PWM_HYST);
		if (ret)
			return ret;
	}

	if (!of_property_read_u32(np, "kinetic,led-enable-ramp-delay-ms", &val)) {
		if (val == 0)
			ret = ktz8866_write(ktz, BL_DIMMING, 0);
		else {
			unsigned int ramp_off_time = ilog2(val) + 1;
			unsigned int ramp_on_time = ramp_off_time << 4;
			ret = ktz8866_write(ktz, BL_DIMMING, ramp_on_time | ramp_off_time);
		}
		if (ret)
			return ret;
	}

	if (of_property_read_bool(np, "kinetic,enable-lcd-bias"))
		return ktz8866_write(ktz, LCD_BIAS_CFG1, LCD_BIAS_EN);

	return 0;
}

/* The secondary chip takes the configuration of the primary's node. */
static int ktz8866_init(struct ktz8866 *ktz)
{
	const struct device_node *np = ktz->client->dev.of_node;
	int ret;

	ret = ktz8866_init_chip(ktz, np);
	if (ret || !ktz->secondary)
		return ret;

	return ktz8866_init_chip(ktz->secondary, np);
}

static int ktz8866_read_state(struct ktz8866 *ktz, unsigned int *brightness)
{
	unsigned int en, lsb, msb;
	int ret;

	ret = regmap_read(ktz->regmap, BL_EN, &en);
	if (ret)
		return ret;
	ret = regmap_read(ktz->regmap, BL_BRT_LSB, &lsb);
	if (ret)
		return ret;
	ret = regmap_read(ktz->regmap, BL_BRT_MSB, &msb);
	if (ret)
		return ret;

	ktz->led_on = en & BL_EN_BIT;
	*brightness = (msb << ktz->chip->lsb_shift) |
		      (lsb & ktz->chip->lsb_mask);

	return 0;
}

/*
 * Keep the brightness the bootloader left on the panel instead of writing a
 * default. @sync is set when the chips have to be written to show the
 * returned brightness: the backlight is off, or the secondary disagrees.
 */
static int ktz8866_get_boot_brightness(struct ktz8866 *ktz, unsigned int *brightness,
				       bool *sync)
{
	const struct device_node *np = ktz->client->dev.of_node;
	unsigned int secondary;
	int ret;

	if (ktz->chip->write_only) {
		*brightness = ktz->chip->default_brightness ?:
			      DEFAULT_BRIGHTNESS;
		of_property_read_u32(np, "ktz,default-brightness", brightness);
		if (*brightness > ktz->chip->max_brightness)
			return -EINVAL;
		*sync = true;
		return 0;
	}

	ret = ktz8866_read_state(ktz, brightness);
	if (ret)
		return ret;

	*sync = !ktz->led_on || !*brightness;
	if (*sync)
		*brightness = DEFAULT_BRIGHTNESS;

	if (!ktz->secondary)
		return 0;

	ret = ktz8866_read_state(ktz->secondary, &secondary);
	if (ret)
		return ret;

	if (ktz->secondary->led_on != ktz->led_on || secondary != *brightness)
		*sync = true;

	return 0;
}

static struct i2c_driver ktz8866_driver;

static int ktz8866_get_secondary(struct ktz8866 *ktz)
{
	struct device *dev = &ktz->client->dev;
	struct ktz8866 *secondary = NULL;
	struct i2c_client *client;
	struct device_node *np;
	int ret = 0;

	np = of_parse_phandle(dev->of_node, "kinetic,secondary-backlight", 0);
	if (!np)
		return 0;

	if (!of_property_read_bool(np, "kinetic,secondary")) {
		ret = dev_err_probe(dev, -EINVAL, "%pOF is not a secondary chip\n", np);
		goto out_node;
	}

	client = of_find_i2c_device_by_node(np);
	if (!client) {
		ret = dev_err_probe(dev, -EPROBE_DEFER, "secondary chip not registered\n");
		goto out_node;
	}

	device_lock(&client->dev);
	if (device_is_bound(&client->dev) && client->dev.driver == &ktz8866_driver.driver)
		secondary = i2c_get_clientdata(client);

	if (!secondary)
		ret = dev_err_probe(dev, -EPROBE_DEFER, "secondary chip not bound\n");
	else if (!device_link_add(dev, &client->dev, DL_FLAG_AUTOREMOVE_CONSUMER))
		ret = dev_err_probe(dev, -EINVAL, "failed to link the secondary chip\n");
	else
		ktz->secondary = secondary;
	device_unlock(&client->dev);

	put_device(&client->dev);
out_node:
	of_node_put(np);

	return ret;
}

static int ktz8866_probe(struct i2c_client *client)
{
	struct backlight_properties props;
	unsigned int brightness;
	struct ktz8866 *ktz;
	bool sync;
	int ret = 0;

	ktz = devm_kzalloc_obj(&client->dev, *ktz);
	if (!ktz)
		return -ENOMEM;

	ktz->client = client;
	ktz->chip = of_device_get_match_data(&client->dev);
	if (!ktz->chip)
		return -ENODEV;
	ktz->regmap = devm_regmap_init_i2c(client, &ktz8866_regmap_config);
	if (IS_ERR(ktz->regmap))
		return dev_err_probe(&client->dev, PTR_ERR(ktz->regmap), "failed to init regmap\n");

	/* A secondary chip is only programmed through its primary. */
	if (of_property_read_bool(client->dev.of_node, "kinetic,secondary")) {
		i2c_set_clientdata(client, ktz);
		return 0;
	}

	ret = ktz8866_get_secondary(ktz);
	if (ret)
		return ret;

	/*
	 * vddpos/vddneg are optional: the KTZ8869 generates them from its own
	 * boost/charge pump, and the shipped board tree wires neither.  The
	 * regulator API reports a missing supply as -ENODEV, which is not an
	 * error for an optional supply.
	 */
	ret = devm_regulator_get_enable_optional(&client->dev, "vddpos");
	if (ret == -ENODEV)
		ret = 0;
	if (ret)
		return dev_err_probe(&client->dev, ret, "get regulator vddpos failed\n");
	ret = devm_regulator_get_enable_optional(&client->dev, "vddneg");
	if (ret == -ENODEV)
		ret = 0;
	if (ret)
		return dev_err_probe(&client->dev, ret, "get regulator vddneg failed\n");

	/*
	 * HWEN low resets every register, including the LCD bias the panel may
	 * be running from, so it is never driven low here.
	 */
	ktz->enable_gpio = devm_gpiod_get_optional(&client->dev, "enable", GPIOD_OUT_HIGH);
	if (IS_ERR(ktz->enable_gpio))
		return PTR_ERR(ktz->enable_gpio);

	/* HWEN must be high for at least 150 us before the first I2C command. */
	usleep_range(150, 200);

	ret = ktz8866_get_boot_brightness(ktz, &brightness, &sync);
	if (ret)
		return dev_err_probe(&client->dev, ret, "failed to read backlight state\n");

	ret = ktz8866_init(ktz);
	if (ret)
		return dev_err_probe(&client->dev, ret, "failed to initialize backlight\n");

	memset(&props, 0, sizeof(props));
	props.type = BACKLIGHT_RAW;
	props.max_brightness = ktz->chip->max_brightness;
	props.brightness = brightness;
	props.scale = BACKLIGHT_SCALE_LINEAR;

	ktz->backlight = devm_backlight_device_register(&client->dev, "ktz8866-backlight",
							&client->dev, ktz,
							&ktz8866_backlight_ops,
							&props);
	if (IS_ERR(ktz->backlight))
		return dev_err_probe(&client->dev, PTR_ERR(ktz->backlight),
				"failed to register backlight device\n");

	i2c_set_clientdata(client, ktz);
	if (!sync)
		return 0;

	return backlight_update_status(ktz->backlight);
}

static void ktz8866_remove(struct i2c_client *client)
{
	struct ktz8866 *ktz = i2c_get_clientdata(client);

	if (!ktz->backlight)
		return;

	ktz->backlight->props.brightness = 0;
	backlight_update_status(ktz->backlight);
}

static const struct i2c_device_id ktz8866_ids[] = {
	{ .name = "ktz8866" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, ktz8866_ids);

static const struct ktz8866_chip_data ktz8866_data = {
	.max_brightness = 2047,
	.lsb_mask = 0x7,
	.lsb_shift = 3,
};

static const struct ktz8866_chip_data ktz8869_data = {
	.max_brightness = 4095,
	.lsb_mask = 0xf,
	.lsb_shift = 4,
	.default_brightness = 1628,
	.write_only = true,
	.separate_enable = true,
};

static const struct of_device_id ktz8866_match_table[] = {
	{ .compatible = "kinetic,ktz8866", .data = &ktz8866_data },
	{ .compatible = "ktz,ktz8869a", .data = &ktz8869_data },
	{ .compatible = "ktz,ktz8869b", .data = &ktz8869_data },
	{ .compatible = "kinetic,ktz8869a", .data = &ktz8869_data },
	{ .compatible = "kinetic,ktz8869b", .data = &ktz8869_data },
	{},
};
MODULE_DEVICE_TABLE(of, ktz8866_match_table);

static struct i2c_driver ktz8866_driver = {
	.driver = {
		.name = "ktz8866",
		.of_match_table = ktz8866_match_table,
	},
	.probe = ktz8866_probe,
	.remove = ktz8866_remove,
	.id_table = ktz8866_ids,
};

module_i2c_driver(ktz8866_driver);

#if IS_ENABLED(CONFIG_BACKLIGHT_KTZ8866_KUNIT_TEST)
#include "ktz8866-test.c"
#endif

MODULE_DESCRIPTION("Kinetic KTZ8866 Backlight Driver");
MODULE_AUTHOR("Jianhua Lu <lujianhua000@gmail.com>");
MODULE_LICENSE("GPL");

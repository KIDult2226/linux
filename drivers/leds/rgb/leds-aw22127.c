// SPDX-License-Identifier: GPL-2.0-only
/*
 * Awinic AW22127 RGB LED driver
 *
 * The AW22127 is an LED matrix driver with a small MCU running a program
 * kept in the chip's own flash. Lighting effects are commands to that MCU:
 * a byte stream fed through the TASK1 mailbox (REG_MCUCTR = 0x07, then one
 * REG_TASK1 write per byte) and started with REG_TASK0. Register protocol
 * and current steps from Awinic's GPL leds-aw22xxx.c; command layouts from
 * the commands the Lenovo Legion Tab Y700 (5th gen) vendor stack sends.
 *
 * All LEDs are exposed as one multicolor LED; off disables the controller
 * and holds it in reset where the board provides an accessible reset line.
 */

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/led-class-multicolor.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/regmap.h>
#include <linux/unaligned.h>

#define AW22127_REG_CHIPID	0x00
#define AW22127_REG_SRST	0x01
#define AW22127_REG_GCR		0x02
#define AW22127_REG_MCUCTR	0x04
#define AW22127_REG_TASK0	0x05
#define AW22127_REG_TASK1	0x06
#define AW22127_REG_INTEN	0x09
#define AW22127_REG_IMAX	0x0b
#define AW22127_REG_PST		0x0c
#define AW22127_REG_PAGE	0xff

#define AW22127_CHIPID		0x27
#define AW22127_SRST_RESET	0x55
#define AW22127_GCR_CHIPEN	BIT(0)
#define AW22127_MCUCTR_MAILBOX	0x07

#define AW22127_NUM_LEDS	9
#define AW22127_NUM_ZONES	3
#define AW22127_MAX_STEPS	16
#define AW22127_STEP_LEN	7
#define AW22127_STATIC_MS	500

/*
 * "LEDs in steps": this header, the number of zones, three zero bytes, per
 * zone 01, its LED count, its step count and six zero bytes; then per zone
 * its LED numbers and its steps. A step is the duration in ms (big endian),
 * the brightness at its start and at its end, and R, G, B. The MCU ramps
 * linearly within a step and loops over the steps.
 */
static const u8 aw22127_steps_hdr[] = { 0x00, 0x80, 0x01, 0x01, 0x07, 0x00, 0x00, 0x01 };

#define AW22127_STEPS_MAX	(sizeof(aw22127_steps_hdr) + 4 + \
				 AW22127_NUM_ZONES * 9 + AW22127_NUM_LEDS + \
				 AW22127_NUM_ZONES * AW22127_MAX_STEPS * AW22127_STEP_LEN)

/*
 * "Colors around the LEDs": this header, then R, G, B of each color. The
 * Lenovo stack runs its rotation with flag 0 and step 0x40, and its color
 * change with flag 1 and the fade time in the step field.
 */
static const u8 aw22127_colors_hdr[] = {
	0x00, 0x80, 0x00, 0x01, 0x04, 0x00, 0x00, 0x01, 0x00, 0x00,
	0x00, 0x40, 0x06, 0x66, 0x00, 0x09, 0x01, 0x00, 0x00, 0x00,
	0x00,
};

#define AW22127_COLORS_DIR	7
#define AW22127_COLORS_STEP	10
#define AW22127_COLORS_PERIOD	12
#define AW22127_COLORS_FLAG	14
#define AW22127_COLORS_COUNT	17
#define AW22127_DIR_CCW		0x01
#define AW22127_DIR_CW		0x02
#define AW22127_MAX_COLORS	9
#define AW22127_MIN_MS		100
#define AW22127_COLORS_MAX	(sizeof(aw22127_colors_hdr) + AW22127_MAX_COLORS * 3)

#define AW22127_CMD_MAX		AW22127_STEPS_MAX

/* REG_IMAX steps up to 30 mA, the most the vendor stack uses */
static const struct {
	u8 ma;
	u8 code;
} aw22127_imax[] = {
	{ 2, 0x08 }, { 3, 0x00 }, { 4, 0x09 }, { 6, 0x01 }, { 9, 0x02 },
	{ 10, 0x0b }, { 15, 0x03 }, { 20, 0x0c }, { 30, 0x04 },
};

#define AW22127_MAX_MA		30

struct aw22127_step {
	u16 ms;
	u8 from;
	u8 to;
};

struct aw22127 {
	struct device *dev;
	struct regmap *regmap;
	struct gpio_desc *reset;
	struct led_classdev_mc mc;
	struct mc_subled subled[3];
	struct mutex lock;	/* the chip, on, cmd, imax, zones, effect */
	bool on;
	u8 cmd[AW22127_CMD_MAX];
	size_t cmd_len;
	u8 imax;
	u32 zone_rgb[AW22127_NUM_ZONES];
	bool zones;
	/* the rotation or cycle running, as written; "" otherwise */
	char rotation[8 + 4 + AW22127_MAX_COLORS * 7 + 2];
	char cycle[8 + AW22127_MAX_COLORS * 7 + 2];
};

static const struct regmap_config aw22127_regmap = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = 0xff,
};

/* the current step for a peak brightness of @peak (255 = 30 mA) */
static unsigned int aw22127_imax_for(unsigned int peak)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(aw22127_imax) - 1; i++)
		if (aw22127_imax[i].ma * 255 >= AW22127_MAX_MA * peak)
			break;
	return i;
}

static u8 aw22127_scale(unsigned int v, unsigned int num, unsigned int den)
{
	return min_t(unsigned int, 255, DIV_ROUND_UP(v * num, den));
}

static void aw22127_power(struct aw22127 *aw, bool on)
{
	/* reset-gpios is GPIO_ACTIVE_LOW: logical 1 asserts reset (physical low),
	 * logical 0 releases it (physical high). The stock driver pulses reset
	 * low for 1-1.5 ms and then releases it for 2-3 ms before I2C access.
	 */
	if (!aw->reset)
		return;
	if (on) {
		gpiod_set_value_cansleep(aw->reset, 1);
		usleep_range(1000, 1500);
		gpiod_set_value_cansleep(aw->reset, 0);
		usleep_range(2000, 3000);
	} else {
		gpiod_set_value_cansleep(aw->reset, 1);
	}
}

static int aw22127_play(struct aw22127 *aw, const u8 *cmd, size_t len, u8 imax)
{
	struct regmap *rm = aw->regmap;
	size_t i;
	int ret;

	ret = regmap_write(rm, AW22127_REG_PAGE, 0);
	ret = ret ?: regmap_write(rm, AW22127_REG_GCR, AW22127_GCR_CHIPEN);
	if (ret)
		return ret;
	if (!aw->on)
		usleep_range(2000, 3000);

	/* REG_IMAX ignores writes while the chip is disabled */
	ret = regmap_write(rm, AW22127_REG_IMAX, imax);
	ret = ret ?: regmap_write(rm, AW22127_REG_PST, 0);
	ret = ret ?: regmap_write(rm, AW22127_REG_TASK0, 0x01);
	ret = ret ?: regmap_write(rm, AW22127_REG_MCUCTR, 0x01);
	ret = ret ?: regmap_write(rm, AW22127_REG_INTEN, 0x01);
	ret = ret ?: regmap_write(rm, AW22127_REG_MCUCTR, 0x03);
	for (i = 0; !ret && i < len; i++) {
		if (i)
			ret = regmap_write(rm, AW22127_REG_MCUCTR,
					   AW22127_MCUCTR_MAILBOX);
		ret = ret ?: regmap_write(rm, AW22127_REG_TASK1, cmd[i]);
	}
	ret = ret ?: regmap_write(rm, AW22127_REG_MCUCTR, AW22127_MCUCTR_MAILBOX);
	ret = ret ?: regmap_write(rm, AW22127_REG_TASK0, 0x80);

	return ret;
}

static void aw22127_off(struct aw22127 *aw)
{
	struct regmap *rm = aw->regmap;

	aw->rotation[0] = '\0';
	aw->cycle[0] = '\0';
	if (!aw->on)
		return;

	regmap_write(rm, AW22127_REG_PAGE, 0);
	regmap_write(rm, AW22127_REG_TASK0, 0);
	regmap_write(rm, AW22127_REG_MCUCTR, 0x01);
	regmap_write(rm, AW22127_REG_GCR, 0);
	regmap_write(rm, AW22127_REG_SRST, AW22127_SRST_RESET);
	aw22127_power(aw, false);
	aw->on = false;
}

/* a command equal to the running one is not sent: sending restarts the MCU */
static int aw22127_send(struct aw22127 *aw, const u8 *cmd, size_t len, u8 imax)
{
	int ret;

	aw->rotation[0] = '\0';
	aw->cycle[0] = '\0';
	if (aw->on && imax == aw->imax && len == aw->cmd_len &&
	    !memcmp(cmd, aw->cmd, len))
		return 0;

	if (!aw->on)
		aw22127_power(aw, true);
	ret = aw22127_play(aw, cmd, len, imax);
	if (ret) {
		/* A partial command can have enabled the MCU. Stop it even on
		 * boards where reset is not under our control.
		 */
		aw->on = true;
		aw22127_off(aw);
		aw->cmd_len = 0;
		return ret;
	}
	aw->on = true;
	memcpy(aw->cmd, cmd, len);
	aw->cmd_len = len;
	aw->imax = imax;

	return 0;
}

static int aw22127_run(struct aw22127 *aw, const struct aw22127_step *steps,
		       unsigned int nsteps)
{
	unsigned int nzones = aw->zones ? AW22127_NUM_ZONES : 1;
	unsigned int per_zone = AW22127_NUM_LEDS / nzones;
	unsigned int i, z, peak = 0, k;
	u8 cmd[AW22127_STEPS_MAX], *p = cmd;
	u32 rgb;
	u8 ma;

	for (i = 0; i < nsteps; i++)
		peak = max3(peak, (unsigned int)steps[i].from, (unsigned int)steps[i].to);
	k = aw22127_imax_for(peak);
	ma = aw22127_imax[k].ma;

	memcpy(p, aw22127_steps_hdr, sizeof(aw22127_steps_hdr));
	p += sizeof(aw22127_steps_hdr);
	*p++ = nzones;
	memset(p, 0, 3);
	p += 3;
	for (z = 0; z < nzones; z++) {
		*p++ = 0x01;
		*p++ = per_zone;
		*p++ = nsteps;
		memset(p, 0, 6);
		p += 6;
	}
	for (z = 0; z < nzones; z++) {
		for (i = 0; i < per_zone; i++)
			*p++ = z * per_zone + i;
		if (aw->zones)
			rgb = aw->zone_rgb[z];
		else
			rgb = aw->subled[0].intensity << 16 |
			      aw->subled[1].intensity << 8 |
			      aw->subled[2].intensity;
		for (i = 0; i < nsteps; i++) {
			put_unaligned_be16(steps[i].ms, p);
			p[2] = aw22127_scale(steps[i].from, AW22127_MAX_MA, ma);
			p[3] = aw22127_scale(steps[i].to, AW22127_MAX_MA, ma);
			p[4] = rgb >> 16;
			p[5] = rgb >> 8;
			p[6] = rgb;
			p += AW22127_STEP_LEN;
		}
	}

	return aw22127_send(aw, cmd, p - cmd, aw22127_imax[k].code);
}

/* this command has no brightness field: the colors carry it */
static int aw22127_colors(struct aw22127 *aw, u8 dir, u16 step, u16 period,
			  u8 flag, const u32 *rgb, unsigned int ncolors,
			  unsigned int brightness)
{
	unsigned int k = aw22127_imax_for(brightness);
	unsigned int num = AW22127_MAX_MA * brightness;
	unsigned int den = 255 * aw22127_imax[k].ma;
	u8 cmd[AW22127_COLORS_MAX], *p = cmd + sizeof(aw22127_colors_hdr);
	unsigned int i, c;

	memcpy(cmd, aw22127_colors_hdr, sizeof(aw22127_colors_hdr));
	cmd[AW22127_COLORS_DIR] = dir;
	put_unaligned_be16(step, cmd + AW22127_COLORS_STEP);
	put_unaligned_be16(period, cmd + AW22127_COLORS_PERIOD);
	cmd[AW22127_COLORS_FLAG] = flag;
	cmd[AW22127_COLORS_COUNT] = ncolors;
	for (i = 0; i < ncolors; i++)
		for (c = 0; c < 3; c++) {
			u8 v = rgb[i] >> (16 - 8 * c);

			*p++ = aw22127_scale(v, num, den);
		}

	return aw22127_send(aw, cmd, p - cmd, aw22127_imax[k].code);
}

static struct aw22127 *cdev_to_aw22127(struct led_classdev *cdev)
{
	return container_of(lcdev_to_mccdev(cdev), struct aw22127, mc);
}

static int aw22127_brightness_set(struct led_classdev *cdev,
				  enum led_brightness brightness)
{
	struct aw22127 *aw = cdev_to_aw22127(cdev);
	struct aw22127_step step = {
		.ms = AW22127_STATIC_MS,
		.from = brightness,
		.to = brightness,
	};
	int ret = 0;

	mutex_lock(&aw->lock);
	if (brightness)
		ret = aw22127_run(aw, &step, 1);
	else
		aw22127_off(aw);
	mutex_unlock(&aw->lock);

	return ret;
}

static int aw22127_pattern_set(struct led_classdev *cdev,
			       struct led_pattern *pattern, u32 len, int repeat)
{
	struct aw22127 *aw = cdev_to_aw22127(cdev);
	struct aw22127_step steps[AW22127_MAX_STEPS];
	unsigned int i;
	int ret;

	if (repeat > 0 || !len || len > AW22127_MAX_STEPS)
		return -EINVAL;

	for (i = 0; i < len; i++) {
		if (!pattern[i].delta_t || pattern[i].delta_t > U16_MAX)
			return -EINVAL;
		steps[i].ms = pattern[i].delta_t;
		steps[i].from = pattern[i].brightness;
		steps[i].to = pattern[(i + 1) % len].brightness;
	}

	mutex_lock(&aw->lock);
	ret = aw22127_run(aw, steps, len);
	mutex_unlock(&aw->lock);

	return ret;
}

static int aw22127_pattern_clear(struct led_classdev *cdev)
{
	struct aw22127 *aw = cdev_to_aw22127(cdev);

	mutex_lock(&aw->lock);
	aw22127_off(aw);
	mutex_unlock(&aw->lock);

	return 0;
}

/* "RRGGBB" words after @s into @rgb; the count, or -EINVAL */
static int aw22127_parse_colors(char *s, u32 *rgb, unsigned int max)
{
	unsigned int n = 0;
	char *w;

	while ((w = strsep(&s, "\n "))) {
		if (!*w)
			continue;
		if (n == max || strlen(w) != 6 || kstrtou32(w, 16, &rgb[n]))
			return -EINVAL;
		n++;
	}

	return n;
}

static void aw22127_format_colors(char *buf, size_t size, size_t len,
				  const u32 *rgb, unsigned int n)
{
	unsigned int i;

	for (i = 0; i < n; i++)
		len += scnprintf(buf + len, size - len, " %06x", rgb[i]);
}

/*
 * A brightness write just before is still queued in the LED core: flush it,
 * or it replaces the command written here.
 */
static int aw22127_effect_store(struct led_classdev *cdev, bool rotation,
				const char *buf, size_t count)
{
	struct aw22127 *aw = cdev_to_aw22127(cdev);
	char words[sizeof(aw->rotation)], *s = words, *w;
	u32 rgb[AW22127_MAX_COLORS];
	u8 dir = AW22127_DIR_CCW;
	int ncolors, ret;
	u16 ms;
	size_t len;

	if (count >= sizeof(words))
		return -EINVAL;
	strscpy(words, buf, count + 1);

	w = strsep(&s, "\n ");
	if (!w || kstrtou16(w, 10, &ms) || ms < AW22127_MIN_MS)
		return -EINVAL;
	if (rotation) {
		w = strsep(&s, "\n ");
		if (w && !strcmp(w, "cw"))
			dir = AW22127_DIR_CW;
		else if (!w || strcmp(w, "ccw"))
			return -EINVAL;
	}
	ncolors = aw22127_parse_colors(s, rgb, AW22127_MAX_COLORS);
	if (ncolors <= 0)
		return -EINVAL;

	flush_work(&cdev->set_brightness_work);

	mutex_lock(&aw->lock);
	if (!cdev->brightness) {
		ret = -EINVAL;
		goto out;
	}
	if (rotation)
		ret = aw22127_colors(aw, dir, 0x40, ms, 0, rgb, ncolors,
				     cdev->brightness);
	else
		ret = aw22127_colors(aw, AW22127_DIR_CCW, ms, 0x0666, 1, rgb,
				     ncolors, cdev->brightness);
	if (ret)
		goto out;

	if (rotation) {
		len = scnprintf(aw->rotation, sizeof(aw->rotation), "%u %s", ms,
				dir == AW22127_DIR_CW ? "cw" : "ccw");
		aw22127_format_colors(aw->rotation, sizeof(aw->rotation), len,
				      rgb, ncolors);
	} else {
		len = scnprintf(aw->cycle, sizeof(aw->cycle), "%u", ms);
		aw22127_format_colors(aw->cycle, sizeof(aw->cycle), len, rgb,
				      ncolors);
	}
out:
	mutex_unlock(&aw->lock);

	return ret ?: count;
}

static ssize_t rotation_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	struct aw22127 *aw = cdev_to_aw22127(dev_get_drvdata(dev));
	ssize_t len;

	mutex_lock(&aw->lock);
	len = sysfs_emit(buf, "%s\n", aw->rotation);
	mutex_unlock(&aw->lock);

	return len;
}

static ssize_t rotation_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	return aw22127_effect_store(dev_get_drvdata(dev), true, buf, count);
}
static DEVICE_ATTR_RW(rotation);

static ssize_t cycle_show(struct device *dev, struct device_attribute *attr,
			  char *buf)
{
	struct aw22127 *aw = cdev_to_aw22127(dev_get_drvdata(dev));
	ssize_t len;

	mutex_lock(&aw->lock);
	len = sysfs_emit(buf, "%s\n", aw->cycle);
	mutex_unlock(&aw->lock);

	return len;
}

static ssize_t cycle_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	return aw22127_effect_store(dev_get_drvdata(dev), false, buf, count);
}
static DEVICE_ATTR_RW(cycle);

static ssize_t zone_colors_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct aw22127 *aw = cdev_to_aw22127(dev_get_drvdata(dev));
	char out[AW22127_NUM_ZONES * 7 + 1] = "none";
	ssize_t len;

	mutex_lock(&aw->lock);
	if (aw->zones)
		aw22127_format_colors(out, sizeof(out), 0, aw->zone_rgb,
				      AW22127_NUM_ZONES);
	len = sysfs_emit(buf, "%s\n", aw->zones ? out + 1 : out);
	mutex_unlock(&aw->lock);

	return len;
}

static ssize_t zone_colors_store(struct device *dev,
				 struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct aw22127 *aw = cdev_to_aw22127(dev_get_drvdata(dev));
	char words[AW22127_NUM_ZONES * 7 + 2];
	u32 rgb[AW22127_NUM_ZONES];
	int n;

	if (count >= sizeof(words))
		return -EINVAL;
	strscpy(words, buf, count + 1);

	if (sysfs_streq(words, "none")) {
		n = 0;
	} else {
		n = aw22127_parse_colors(words, rgb, AW22127_NUM_ZONES);
		if (n != AW22127_NUM_ZONES)
			return -EINVAL;
	}

	mutex_lock(&aw->lock);
	aw->zones = n;
	if (n)
		memcpy(aw->zone_rgb, rgb, sizeof(rgb));
	mutex_unlock(&aw->lock);

	return count;
}
static DEVICE_ATTR_RW(zone_colors);

static struct attribute *aw22127_attrs[] = {
	&dev_attr_rotation.attr,
	&dev_attr_cycle.attr,
	&dev_attr_zone_colors.attr,
	NULL
};

static const struct attribute_group aw22127_group = {
	.attrs = aw22127_attrs,
};

static int aw22127_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct led_init_data init = {};
	struct aw22127 *aw;
	unsigned int id;
	int ret;

	aw = devm_kzalloc(dev, sizeof(*aw), GFP_KERNEL);
	if (!aw)
		return -ENOMEM;

	aw->dev = dev;
	mutex_init(&aw->lock);

	aw->regmap = devm_regmap_init_i2c(client, &aw22127_regmap);
	if (IS_ERR(aw->regmap))
		return PTR_ERR(aw->regmap);

	aw->reset = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(aw->reset))
		return dev_err_probe(dev, PTR_ERR(aw->reset), "reset gpio\n");

	aw22127_power(aw, true);
	ret = regmap_write(aw->regmap, AW22127_REG_PAGE, 0);
	ret = ret ?: regmap_write(aw->regmap, AW22127_REG_SRST,
				  AW22127_SRST_RESET);
	if (!ret)
		usleep_range(2000, 3000);
	if (!ret)
		ret = regmap_read(aw->regmap, AW22127_REG_SRST, &id);
	if (!ret && id != 0x76)
		dev_warn(dev, "unexpected SRST acknowledgement 0x%02x\n", id);
	if (!ret)
		ret = regmap_read(aw->regmap, AW22127_REG_CHIPID, &id);
	aw22127_power(aw, false);
	if (ret)
		return dev_err_probe(dev, ret, "reading chip ID\n");
	if (id != AW22127_CHIPID)
		return dev_err_probe(dev, -ENODEV, "chip ID 0x%02x, not an AW22127\n", id);
	dev_info(dev, "chip ID 0x%02x, reset: %s\n", id, aw->reset ? "GPIO" : "firmware");

	aw->subled[0].color_index = LED_COLOR_ID_RED;
	aw->subled[1].color_index = LED_COLOR_ID_GREEN;
	aw->subled[2].color_index = LED_COLOR_ID_BLUE;
	aw->subled[0].intensity = 255;
	aw->subled[1].intensity = 255;
	aw->subled[2].intensity = 255;

	aw->mc.subled_info = aw->subled;
	aw->mc.num_colors = ARRAY_SIZE(aw->subled);
	aw->mc.led_cdev.max_brightness = 255;
	aw->mc.led_cdev.brightness_set_blocking = aw22127_brightness_set;
	aw->mc.led_cdev.pattern_set = aw22127_pattern_set;
	aw->mc.led_cdev.pattern_clear = aw22127_pattern_clear;

	init.fwnode = dev_fwnode(dev);
	init.devicename = "aw22127";
	init.default_label = "rgb:indicator";

	ret = devm_led_classdev_multicolor_register_ext(dev, &aw->mc, &init);
	if (ret)
		return dev_err_probe(dev, ret, "registering LED\n");

	/* the multicolor class sets the LED's own attribute groups */
	ret = devm_device_add_group(aw->mc.led_cdev.dev, &aw22127_group);
	if (ret)
		return dev_err_probe(dev, ret, "adding the effect attributes\n");

	i2c_set_clientdata(client, &aw->mc);

	return 0;
}

static void aw22127_remove(struct i2c_client *client)
{
	struct led_classdev_mc *mc = i2c_get_clientdata(client);

	if (mc) {
		struct aw22127 *aw = container_of(mc, struct aw22127, mc);

		mutex_lock(&aw->lock);
		aw22127_off(aw);
		mutex_unlock(&aw->lock);
	}
}

static const struct of_device_id aw22127_of_match[] = {
	{ .compatible = "awinic,aw22127" },
	{ }
};
MODULE_DEVICE_TABLE(of, aw22127_of_match);

static struct i2c_driver aw22127_driver = {
	.driver = {
		.name = "leds-aw22127",
		.of_match_table = aw22127_of_match,
	},
	.probe = aw22127_probe,
	.remove = aw22127_remove,
};
module_i2c_driver(aw22127_driver);

MODULE_AUTHOR("Joonhoe Kim <26rote@gmail.com>");
MODULE_DESCRIPTION("Awinic AW22127 RGB LED driver");
MODULE_LICENSE("GPL");

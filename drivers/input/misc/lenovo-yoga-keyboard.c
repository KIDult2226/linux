// SPDX-License-Identifier: GPL-2.0-only
/*
 * Lenovo Yoga Tab keyboard/trackpad over its half-duplex UART connection.
 *
 * Protocol and HID usage table adapted from Lenovo's GPL keyboard driver,
 * published at AkarinServer/Y700-Gen3-Droidian commit
 * 124f2c154a6e34a66df56afc08336cadd193d9f0. TB522FU report offsets, GPIOs,
 * power sequencing and lid polarity were checked against its stock driver
 * and live Android captures. No vendor UART hooks or firmware are included.
 *
 * The white backlight uses stock steady-RGB and brightness commands. The UART
 * controller owns half-duplex direction timing; legacy DTs remain RX-only.
 */

#include <linux/bitmap.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/interrupt.h>
#include <linux/pm.h>
#include <linux/pm_wakeirq.h>
#include <linux/pm_wakeup.h>
#include <linux/jiffies.h>
#include <linux/leds.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pinctrl/consumer.h>
#include <linux/serdev.h>
#include <linux/string.h>
#include <linux/workqueue.h>

#include "lenovo-yoga-keyboard-protocol.h"

#define LY_BAUD 921600
#define LY_COMMAND_SIZE 14
#define LY_BACKLIGHT_MAX 1
/* The detachable keyboard sends 0x16 about every 400 ms when idle. */
#define LY_LINK_TIMEOUT msecs_to_jiffies(3000)
#define U KEY_UNKNOWN

/* HID keyboard page -> Linux key codes, matching the stock Lenovo table. */
static const unsigned short ly_keymap[256] = {
	0, 0, 0, 0, 30, 48, 46, 32, 18, 33, 34, 35, 23, 36, 37, 38,
	50, 49, 24, 25, 16, 19, 31, 20, 22, 47, 17, 45, 21, 44, 2, 3,
	4, 5, 6, 7, 8, 9, 10, 11, 28, 1, 14, 15, 57, 12, 13, 26,
	27, 43, 43, 39, 40, 41, 51, 52, 53, 58, 59, 60, 61, 62, 63, 64,
	65, 66, 67, 68, 87, 88, 99, 70, 119, 110, 102, 104, 111, 107, 109, 106,
	105, 108, 103, 69, 98, 55, 74, 78, 96, 79, 80, 81, 75, 76, 77, 71,
	72, 73, 82, 83, 86, 127, 116, 117, 183, 184, 185, 186, 187, 188, 189, 190,
	191, 192, 193, 194, 134, 138, 130, 132, 128, 129, 131, 137, 133, 135, 136, 113,
	115, 114, U, U, U, 121, U, 89, 93, 124, 92, 94, 95, U, U, U,
	122, 123, 90, 91, 85, U, U, U, U, U, U, U, 111, U, U, U,
	U, U, U, U, U, U, U, U, U, U, U, U, U, U, U, U,
	U, U, U, U, U, U, 179, 180, U, U, U, U, U, U, U, U,
	U, U, U, U, U, U, U, U, U, U, U, U, U, U, U, U,
	U, U, U, U, U, U, U, U, 111, U, U, U, U, U, U, U,
	29, 42, 56, 125, 97, 54, 100, 126, 164, 166, 165, 163, 161, 115, 114, 113,
	150, 158, 159, 128, 136, 177, 178, 176, 142, 152, 173, 140, U, U, U, U,
};
#undef U

static const struct {
	u16 usage;
	u16 key;
} ly_consumer_map[] = {
	{ 0x0e2, KEY_MUTE },
	{ 0x0ea, KEY_VOLUMEDOWN },
	{ 0x0e9, KEY_VOLUMEUP },
	{ 0x224, KEY_BACK },
	{ 0x070, KEY_BRIGHTNESSDOWN },
	{ 0x06f, KEY_BRIGHTNESSUP },
	{ 0x38e, KEY_SCREENLOCK },
	{ 0x390, KEY_LANGUAGE },
	{ 0x391, KEY_MICMUTE },
	{ 0x392, KEY_TOUCHPAD_TOGGLE },
	{ 0x393, KEY_SEARCH },
	{ 0x394, KEY_FULL_SCREEN },
};

struct ly_keyboard {
	struct serdev_device *serdev;
	struct input_dev *keyboard, *touchpad, *switches;
	struct gpio_desc *vcc3, *vcc5, *ocp, *mode, *tx, *detect, *lid;
	struct pinctrl *pinctrl;
	struct pinctrl_state *wake_on, *wake_off;
	struct delayed_work detect_work;
	struct delayed_work link_work;
	unsigned long last_report;
	bool online;
	struct mutex lock, tx_lock;
	struct completion echo_complete;
	struct led_classdev backlight;
	struct work_struct backlight_work;
	u8 expected_echo[LY_COMMAND_SIZE];
	bool waiting_echo, restore_backlight;
	unsigned int backlight_level;
	u8 rgb[3];
	u8 rgb_mode;
	u8 rgb_speed;
	u64 tx_echoes, tx_errors, replies;
	struct ly_receiver receiver;
	u8 payload[LY_FRAME_MAX];
	DECLARE_BITMAP(keys, KEY_CNT);
	DECLARE_BITMAP(consumer_keys, KEY_CNT);
	DECLARE_BITMAP(reported, KEY_CNT);
	int detect_irq, lid_irq;
	bool opened, irqs_enabled, stopping, powered, lid_closed;
	u64 frames, rejected, key_reports, touch_reports, sync_reports;
};

/* All input and power state changes are serialized by lock. */
static void ly_report_keys(struct ly_keyboard *kb)
{
	DECLARE_BITMAP(next, KEY_CNT);
	DECLARE_BITMAP(changed, KEY_CNT);
	unsigned int code;

	bitmap_or(next, kb->keys, kb->consumer_keys, KEY_CNT);
	bitmap_xor(changed, next, kb->reported, KEY_CNT);
	for_each_set_bit(code, changed, KEY_CNT)
		input_report_key(kb->keyboard, code, test_bit(code, next));
	input_sync(kb->keyboard);
	bitmap_copy(kb->reported, next, KEY_CNT);
}

static void ly_release_input(struct ly_keyboard *kb)
{
	unsigned int slot;

	bitmap_zero(kb->keys, KEY_CNT);
	bitmap_zero(kb->consumer_keys, KEY_CNT);
	ly_report_keys(kb);
	for (slot = 0; slot < LY_CONTACTS; slot++) {
		input_mt_slot(kb->touchpad, slot);
		input_mt_report_slot_state(kb->touchpad, MT_TOOL_FINGER, false);
	}
	input_report_key(kb->touchpad, BTN_LEFT, 0);
	input_mt_sync_frame(kb->touchpad);
	input_sync(kb->touchpad);
}

static void ly_report_keyboard(struct ly_keyboard *kb, const u8 *data)
{
	unsigned int i, code;
	bool rollover = false;

	/* data is the eight-byte HID boot report: modifiers, reserved, six keys. */
	for (i = 2; i < 8; i++)
		if (data[i] > 0 && data[i] < 4)
			rollover = true;
	if (rollover)
		return;
	bitmap_zero(kb->keys, KEY_CNT);
	for (i = 0; i < 8; i++)
		if (data[0] & BIT(i))
			__set_bit(ly_keymap[224 + i], kb->keys);
	for (i = 2; i < 8; i++) {
		code = ly_keymap[data[i]];
		if (code && code != KEY_UNKNOWN)
			__set_bit(code, kb->keys);
	}
	ly_report_keys(kb);
	kb->key_reports++;
}

static void ly_report_consumer(struct ly_keyboard *kb, const u8 *data)
{
	unsigned int i, j, usage;

	bitmap_zero(kb->consumer_keys, KEY_CNT);
	for (i = 0; i < 4; i += 2) {
		usage = data[i] | (data[i + 1] << 8);
		for (j = 0; j < ARRAY_SIZE(ly_consumer_map); j++)
			if (usage == ly_consumer_map[j].usage)
				__set_bit(ly_consumer_map[j].key, kb->consumer_keys);
	}
	ly_report_keys(kb);
}

static void ly_report_touch(struct ly_keyboard *kb, const u8 *data)
{
	unsigned int i, contacts = (data[1] - 1) / 5;
	const u8 *p;

	for (i = 0; i < contacts; i++) {
		p = data + 3 + 5 * i;
		input_mt_slot(kb->touchpad, p[0] >> 4);
		input_mt_report_slot_state(kb->touchpad,
					   p[0] & BIT(2) ? MT_TOOL_FINGER : MT_TOOL_PALM,
					   p[0] & BIT(0));
		if (p[0] & BIT(0)) {
			input_report_abs(kb->touchpad, ABS_MT_POSITION_X, p[1] | (p[2] << 8));
			input_report_abs(kb->touchpad, ABS_MT_POSITION_Y, p[3] | (p[4] << 8));
		}
	}
	input_report_key(kb->touchpad, BTN_LEFT, data[2] & BIT(0));
	input_mt_sync_frame(kb->touchpad);
	input_sync(kb->touchpad);
	kb->touch_reports++;
}

/* Called with lock held. A magnet powers the port even on passive covers. */
static void ly_set_online(struct ly_keyboard *kb, bool online)
{
	if (kb->online == online)
		return;
	kb->online = online;
	input_report_switch(kb->switches, SW_TABLET_MODE, !online);
	input_sync(kb->switches);
}

static void ly_report_seen(struct ly_keyboard *kb)
{
	kb->last_report = jiffies;
	if (!kb->online) {
		ly_set_online(kb, true);
		mod_delayed_work(system_wq, &kb->link_work, LY_LINK_TIMEOUT);
	}
}

static void ly_link_work(struct work_struct *work)
{
	struct ly_keyboard *kb = container_of(to_delayed_work(work),
					     struct ly_keyboard, link_work);
	unsigned long deadline, now;

	mutex_lock(&kb->lock);
	if (!kb->stopping && kb->online) {
		deadline = kb->last_report + LY_LINK_TIMEOUT;
		now = jiffies;
		if (time_before(now, deadline)) {
			mod_delayed_work(system_wq, &kb->link_work, deadline - now);
		} else {
			ly_release_input(kb);
			ly_set_online(kb, false);
		}
	}
	mutex_unlock(&kb->lock);
}

static size_t ly_receive(struct serdev_device *serdev, const u8 *data, size_t count)
{
	struct ly_keyboard *kb = serdev_device_get_drvdata(serdev);
	size_t i;
	int length;

	mutex_lock(&kb->lock);
	if (kb->stopping || !kb->powered)
		goto out;
	for (i = 0; i < count; i++) {
		length = ly_receive_byte(&kb->receiver, data[i], kb->payload);
		if (length < 0) {
			kb->rejected++;
			continue;
		}
		if (!length)
			continue;
		kb->frames++;
		if (kb->waiting_echo && length == LY_COMMAND_SIZE &&
		    !memcmp(kb->payload, kb->expected_echo, LY_COMMAND_SIZE)) {
			kb->waiting_echo = false;
			kb->tx_echoes++;
			complete(&kb->echo_complete);
			continue;
		}
		if (kb->payload[0] == 0x6b) {
			kb->replies++;
			dev_dbg(&serdev->dev, "Parameter response: %*ph\n", length, kb->payload);
			continue;
		}
		if (kb->payload[0] == 0x16) {
			kb->sync_reports++;
			ly_report_seen(kb);
			if (kb->restore_backlight && !kb->tx && !kb->lid_closed)
				schedule_work(&kb->backlight_work);
			continue;
		}
		if (kb->lid_closed)
			continue;
		switch (kb->payload[0]) {
		case 0x11:
			if (!ly_valid_keyboard(kb->payload, length)) {
				kb->rejected++;
				break;
			}
			ly_report_seen(kb);
			ly_report_keyboard(kb, kb->payload + 2);
			break;
		case 0x12:
			if (ly_valid_consumer(kb->payload, length))
				ly_report_consumer(kb, kb->payload + 2);
			else
				kb->rejected++;
			break;
		case 0x13:
			if (!ly_valid_touch(kb->payload, length)) {
				kb->rejected++;
				break;
			}
			ly_report_seen(kb);
			ly_report_touch(kb, kb->payload);
			break;
		}
	}
out:
	mutex_unlock(&kb->lock);
	return count;
}

static const struct serdev_device_ops ly_serdev_ops = {
	.receive_buf = ly_receive,
	.write_wakeup = serdev_device_write_wakeup,
};

/* tx_lock keeps power stable; release lock while RX delivers the local echo. */
static int ly_command(struct ly_keyboard *kb, const u8 *command)
{
	u8 wire[LY_FRAME_MAX];
	int length, ret;

	length = ly_encode(command, LY_COMMAND_SIZE, 0, wire);
	if (length < 0)
		return length;

	mutex_lock(&kb->lock);
	if (kb->stopping || !kb->powered || kb->lid_closed) {
		mutex_unlock(&kb->lock);
		return -ENODEV;
	}
	reinit_completion(&kb->echo_complete);
	memcpy(kb->expected_echo, command, LY_COMMAND_SIZE);
	kb->waiting_echo = true;
	mutex_unlock(&kb->lock);

	ret = serdev_device_write(kb->serdev, wire, length, msecs_to_jiffies(500));
	if (ret == length) {
		ret = wait_for_completion_timeout(&kb->echo_complete, msecs_to_jiffies(500));
		ret = ret ? 0 : -ETIMEDOUT;
	} else if (ret >= 0) {
		ret = -EIO;
	}
	if (ret)
		serdev_device_write_flush(kb->serdev);

	mutex_lock(&kb->lock);
	kb->waiting_echo = false;
	if (ret)
		kb->tx_errors++;
	mutex_unlock(&kb->lock);
	return ret;
}

/* Stock RGB mode table (vendor rgb_mode[]): NO, ALWAYS_LIGHT, BREATHE, PULSE, FLASH, BLINK.
 * Stock userspace names mode 2 "color_pulse" and mode 3 "breathe"; mode 3 uses
 * an all-zero RGB triple plus a period in the 11-byte firmware packet.
 */
static const char *const ly_rgb_mode_names[] = {
	"no", "always", "color_pulse", "breathe", "flash", "blink",
};
static const char *const ly_rgb_speed_names[] = {
	"slow", "medium", "fast",
};
static const u8 ly_rgb_speed_periods[] = { 2, 4, 7 };

/* Caller holds tx_lock. Stock setting writes require an echo, not a reply. */
static int ly_apply_backlight(struct ly_keyboard *kb, unsigned int level)
{
	/* Stock KeyboardInfo.setRGBBacklight() emits an 11-byte packet:
	 * 6a 09 39 07 <mode> <r> <g> <b> <period> 00 <times>
	 * and pads it to 14 bytes for the firmware command channel.
	 * The legacy 0x34 enable/disable packet is sent first so it cannot
	 * overwrite the final RGB/effect state.
	 */
	u8 rgb[LY_COMMAND_SIZE] = { 0x6a, 9, 0x39, 7, 1, 0, 0, 0 };
	/* Stock accepts 228 as enabled; 0x34 alone did not dim RGB mode. */
	u8 brightness[LY_COMMAND_SIZE] = { 0x6a, 3, 0x34, 1, level ? 228 : 0 };
	u8 mode, r, g, b, speed;
	int ret;

	mutex_lock(&kb->lock);
	mode = level ? kb->rgb_mode : 0;
	r = level ? kb->rgb[0] : 0;
	g = level ? kb->rgb[1] : 0;
	b = level ? kb->rgb[2] : 0;
	speed = kb->rgb_speed;
	mutex_unlock(&kb->lock);
	/* Stock "breathe" (mode 3) deliberately sends an all-zero RGB triple;
	 * the firmware renders its built-in white breathing pattern instead.
	 */
	if (mode == 3) {
		r = 0;
		g = 0;
		b = 0;
	}
	rgb[4] = mode;
	rgb[5] = r;
	rgb[6] = g;
	rgb[7] = b;
	rgb[8] = (mode >= 2) ? ly_rgb_speed_periods[speed] : 0;
	rgb[9] = 0;
	rgb[10] = 0;

	ret = ly_command(kb, brightness);
	if (!ret)
		ret = ly_command(kb, rgb);
	mutex_lock(&kb->lock);
	/* A failed command is not retried periodically by sync traffic. */
	kb->restore_backlight = false;
	mutex_unlock(&kb->lock);
	return ret;
}

static int ly_set_backlight(struct led_classdev *led, enum led_brightness level)
{
	struct ly_keyboard *kb = container_of(led, struct ly_keyboard, backlight);
	bool apply;
	int ret = 0;

	mutex_lock(&kb->tx_lock);
	mutex_lock(&kb->lock);
	kb->backlight_level = level;
	apply = kb->powered && !kb->lid_closed && !kb->stopping;
	kb->restore_backlight = !kb->stopping;
	mutex_unlock(&kb->lock);
	if (apply)
		ret = ly_apply_backlight(kb, level);
	mutex_unlock(&kb->tx_lock);
	return ret;
}

static void ly_backlight_work(struct work_struct *work)
{
	struct ly_keyboard *kb = container_of(work, struct ly_keyboard, backlight_work);
	unsigned int level;
	bool restore;
	int ret;

	mutex_lock(&kb->tx_lock);
	mutex_lock(&kb->lock);
	restore = kb->restore_backlight && kb->powered &&
		  !kb->lid_closed && !kb->stopping;
	level = kb->backlight_level;
	mutex_unlock(&kb->lock);
	if (restore) {
		ret = ly_apply_backlight(kb, level);
		if (ret)
			dev_warn(&kb->serdev->dev, "Backlight restore failed: %d\n", ret);
	}
	mutex_unlock(&kb->tx_lock);
}

static void ly_power_off(struct ly_keyboard *kb)
{
	kb->powered = false;
	ly_set_online(kb, false);
	kb->receiver.length = 0;
	if (kb->opened && !kb->tx)
		serdev_device_write_flush(kb->serdev);
	gpiod_set_value_cansleep(kb->tx, 0);
	gpiod_set_value_cansleep(kb->vcc5, 0);
	gpiod_set_value_cansleep(kb->ocp, 0);
	gpiod_set_value_cansleep(kb->vcc3, 0);
	msleep(30);
	gpiod_set_value_cansleep(kb->mode, 0);
	if (pinctrl_select_state(kb->pinctrl, kb->wake_off))
		dev_warn(&kb->serdev->dev, "Unable to select detached wake bias\n");
	ly_release_input(kb);
}

static int ly_power_on(struct ly_keyboard *kb)
{
	int ret;

	kb->receiver.length = 0;
	gpiod_set_value_cansleep(kb->vcc5, 1);
	usleep_range(3000, 4000);
	gpiod_set_value_cansleep(kb->vcc3, 1);
	gpiod_set_value_cansleep(kb->ocp, 1);
	msleep(30);
	gpiod_set_value_cansleep(kb->mode, !kb->lid_closed);
	msleep(70);
	ret = pinctrl_select_state(kb->pinctrl, kb->wake_on);
	if (ret) {
		ly_power_off(kb);
		return ret;
	}
	kb->powered = true;
	kb->restore_backlight = true;
	return 0;
}

static void ly_detect_work(struct work_struct *work)
{
	struct ly_keyboard *kb = container_of(to_delayed_work(work),
					     struct ly_keyboard, detect_work);
	int attached, ret;

	mutex_lock(&kb->tx_lock);
	mutex_lock(&kb->lock);
	if (kb->stopping)
		goto out;
	attached = gpiod_get_value_cansleep(kb->detect);
	if (attached < 0) {
		dev_warn(&kb->serdev->dev, "Unable to read attachment: %d\n", attached);
		goto out;
	}
	if (attached && !kb->powered) {
		ret = ly_power_on(kb);
		if (ret) {
			dev_err(&kb->serdev->dev, "Accessory power-on failed: %d\n", ret);
			goto out;
		}
	} else if (!attached && kb->powered) {
		ly_power_off(kb);
	}
out:
	mutex_unlock(&kb->lock);
	mutex_unlock(&kb->tx_lock);
}

static irqreturn_t ly_detect_irq(int irq, void *data)
{
	struct ly_keyboard *kb = data;

	if (!READ_ONCE(kb->stopping))
		mod_delayed_work(system_wq, &kb->detect_work, msecs_to_jiffies(50));
	return IRQ_HANDLED;
}

static irqreturn_t ly_lid_irq(int irq, void *data)
{
	struct ly_keyboard *kb = data;
	int closed;

	mutex_lock(&kb->lock);
	closed = gpiod_get_value_cansleep(kb->lid);
	if (!kb->stopping && closed >= 0) {
		kb->lid_closed = closed;
		if (kb->powered)
			gpiod_set_value_cansleep(kb->mode, !closed);
		if (closed) {
			ly_release_input(kb);
		} else {
			kb->restore_backlight = true;
			if (!kb->powered)
				mod_delayed_work(system_wq, &kb->detect_work, 0);
		}
		input_report_switch(kb->switches, SW_LID, closed);
		input_sync(kb->switches);
	}
	mutex_unlock(&kb->lock);
	return IRQ_HANDLED;
}

static ssize_t statistics_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct ly_keyboard *kb = dev_get_drvdata(dev);
	ssize_t length;

	mutex_lock(&kb->lock);
	length = sysfs_emit(buf, "powered=%u lid_closed=%u frames=%llu rejected=%llu "
			    "keys=%llu touch=%llu sync=%llu\n",
			    kb->powered, kb->lid_closed, kb->frames, kb->rejected,
			    kb->key_reports, kb->touch_reports, kb->sync_reports);
	length += sysfs_emit_at(buf, length, "echoes=%llu tx_errors=%llu replies=%llu\n",
			       kb->tx_echoes, kb->tx_errors, kb->replies);
	mutex_unlock(&kb->lock);
	return length;
}
static DEVICE_ATTR_RO(statistics);

static ssize_t keyboard_online_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct ly_keyboard *kb = dev_get_drvdata(dev);
	bool online;

	mutex_lock(&kb->lock);
	online = kb->online;
	mutex_unlock(&kb->lock);
	return sysfs_emit(buf, "%u\n", online);
}
static DEVICE_ATTR_RO(keyboard_online);

static ssize_t rgb_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct ly_keyboard *kb = dev_get_drvdata(dev);
	u8 r, g, b;

	mutex_lock(&kb->lock);
	r = kb->rgb[0];
	g = kb->rgb[1];
	b = kb->rgb[2];
	mutex_unlock(&kb->lock);
	return sysfs_emit(buf, "%02x%02x%02x\n", r, g, b);
}

static ssize_t rgb_store(struct device *dev, struct device_attribute *attr,
			 const char *buf, size_t count)
{
	struct ly_keyboard *kb = dev_get_drvdata(dev);
	char tmp[16];
	unsigned int r, g, b, v;
	unsigned int level;
	bool apply;
	int ret = 0;

	if (count >= sizeof(tmp))
		return -EINVAL;
	snprintf(tmp, sizeof(tmp), "%s", buf);
	strim(tmp);
	if (sscanf(tmp, "%u %u %u", &r, &g, &b) == 3) {
		/* decimal triple */
	} else if (strlen(tmp) == 6 && kstrtou32(tmp, 16, &v) == 0) {
		r = (v >> 16) & 0xff;
		g = (v >> 8) & 0xff;
		b = v & 0xff;
	} else {
		return -EINVAL;
	}
	if (r > 255 || g > 255 || b > 255)
		return -EINVAL;

	mutex_lock(&kb->tx_lock);
	mutex_lock(&kb->lock);
	kb->rgb[0] = r;
	kb->rgb[1] = g;
	kb->rgb[2] = b;
	level = kb->backlight_level;
	apply = kb->powered && !kb->lid_closed && !kb->stopping;
	mutex_unlock(&kb->lock);
	if (apply)
		ret = ly_apply_backlight(kb, level);
	mutex_unlock(&kb->tx_lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(rgb);

static ssize_t mode_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct ly_keyboard *kb = dev_get_drvdata(dev);
	u8 mode;

	mutex_lock(&kb->lock);
	mode = kb->rgb_mode;
	mutex_unlock(&kb->lock);
	return sysfs_emit(buf, "%s\n", mode < ARRAY_SIZE(ly_rgb_mode_names) ?
			  ly_rgb_mode_names[mode] : "unknown");
}

static ssize_t mode_store(struct device *dev, struct device_attribute *attr,
			  const char *buf, size_t count)
{
	struct ly_keyboard *kb = dev_get_drvdata(dev);
	char tmp[16];
	unsigned int mode, i;
	unsigned int level;
	bool found = false, apply;
	int ret = 0;

	if (count >= sizeof(tmp))
		return -EINVAL;
	snprintf(tmp, sizeof(tmp), "%s", buf);
	strim(tmp);
	if (kstrtou32(tmp, 0, &mode) == 0) {
		found = mode < ARRAY_SIZE(ly_rgb_mode_names);
	} else {
		for (i = 0; i < ARRAY_SIZE(ly_rgb_mode_names); i++) {
			if (sysfs_streq(tmp, ly_rgb_mode_names[i])) {
				mode = i;
				found = true;
				break;
			}
		}
	}
	if (!found)
		return -EINVAL;

	mutex_lock(&kb->tx_lock);
	mutex_lock(&kb->lock);
	kb->rgb_mode = mode;
	level = kb->backlight_level;
	apply = kb->powered && !kb->lid_closed && !kb->stopping;
	mutex_unlock(&kb->lock);
	if (apply)
		ret = ly_apply_backlight(kb, level);
	mutex_unlock(&kb->tx_lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(mode);

static ssize_t speed_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct ly_keyboard *kb = dev_get_drvdata(dev);
	u8 speed;

	mutex_lock(&kb->lock);
	speed = kb->rgb_speed;
	mutex_unlock(&kb->lock);
	return sysfs_emit(buf, "%s\n", speed < ARRAY_SIZE(ly_rgb_speed_names) ?
			  ly_rgb_speed_names[speed] : "unknown");
}

static ssize_t speed_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	struct ly_keyboard *kb = dev_get_drvdata(dev);
	char tmp[16];
	unsigned int speed, i, level;
	bool found = false, apply;
	int ret = 0;

	if (count >= sizeof(tmp))
		return -EINVAL;
	snprintf(tmp, sizeof(tmp), "%s", buf);
	strim(tmp);
	if (kstrtou32(tmp, 0, &speed) == 0) {
		found = speed < ARRAY_SIZE(ly_rgb_speed_names);
	} else {
		for (i = 0; i < ARRAY_SIZE(ly_rgb_speed_names); i++) {
			if (sysfs_streq(tmp, ly_rgb_speed_names[i])) {
				speed = i;
				found = true;
				break;
			}
		}
	}
	if (!found)
		return -EINVAL;

	mutex_lock(&kb->tx_lock);
	mutex_lock(&kb->lock);
	kb->rgb_speed = speed;
	level = kb->backlight_level;
	apply = kb->powered && !kb->lid_closed && !kb->stopping;
	mutex_unlock(&kb->lock);
	if (apply)
		ret = ly_apply_backlight(kb, level);
	mutex_unlock(&kb->tx_lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(speed);

static struct attribute *ly_attrs[] = {
	&dev_attr_statistics.attr,
	&dev_attr_keyboard_online.attr,
	&dev_attr_rgb.attr,
	&dev_attr_mode.attr,
	&dev_attr_speed.attr,
	NULL,
};
ATTRIBUTE_GROUPS(ly);

static void ly_stop(void *data)
{
	struct ly_keyboard *kb = data;

	if (READ_ONCE(kb->stopping))
		return;
	WRITE_ONCE(kb->stopping, true);
	if (kb->irqs_enabled) {
		disable_irq(kb->detect_irq);
		disable_irq(kb->lid_irq);
		kb->irqs_enabled = false;
	}
	cancel_delayed_work_sync(&kb->detect_work);
	disable_delayed_work_sync(&kb->link_work);
	cancel_work_sync(&kb->backlight_work);
	mutex_lock(&kb->tx_lock);
	mutex_lock(&kb->lock);
	ly_power_off(kb);
	mutex_unlock(&kb->lock);
	mutex_unlock(&kb->tx_lock);
	if (kb->opened) {
		serdev_device_close(kb->serdev);
		kb->opened = false;
	}
}

static struct input_dev *ly_input(struct ly_keyboard *kb, const char *name)
{
	struct input_dev *input = devm_input_allocate_device(&kb->serdev->dev);

	if (input) {
		input->name = name;
		input->id.bustype = BUS_RS232;
		input->id.vendor = 0x17ef;
		input->id.product = 0x62da;
		input->id.version = 0x0010;
		input->dev.parent = &kb->serdev->dev;
	}
	return input;
}

static void ly_release_wake_irq(void *data)
{
	struct device *dev = data;

	dev_pm_clear_wake_irq(dev);
	device_init_wakeup(dev, false);
}

static int ly_probe(struct serdev_device *serdev)
{
	struct device *dev = &serdev->dev;
	struct ly_keyboard *kb;
	unsigned int i;
	int ret;

	kb = devm_kzalloc(dev, sizeof(*kb), GFP_KERNEL);
	if (!kb)
		return -ENOMEM;
	kb->serdev = serdev;
	mutex_init(&kb->lock);
	mutex_init(&kb->tx_lock);
	init_completion(&kb->echo_complete);
	INIT_WORK(&kb->backlight_work, ly_backlight_work);
	INIT_DELAYED_WORK(&kb->detect_work, ly_detect_work);
	INIT_DELAYED_WORK(&kb->link_work, ly_link_work);
	serdev_device_set_drvdata(serdev, kb);
	serdev_device_set_client_ops(serdev, &ly_serdev_ops);
	kb->vcc3 = devm_gpiod_get(dev, "vcc3-enable", GPIOD_OUT_LOW);
	if (IS_ERR(kb->vcc3))
		return dev_err_probe(dev, PTR_ERR(kb->vcc3), "Missing 3.3V enable\n");
	kb->vcc5 = devm_gpiod_get(dev, "vcc5-enable", GPIOD_OUT_LOW);
	if (IS_ERR(kb->vcc5))
		return dev_err_probe(dev, PTR_ERR(kb->vcc5), "Missing 5V enable\n");
	kb->ocp = devm_gpiod_get(dev, "ocp-enable", GPIOD_OUT_LOW);
	if (IS_ERR(kb->ocp))
		return dev_err_probe(dev, PTR_ERR(kb->ocp), "Missing OCP enable\n");
	kb->mode = devm_gpiod_get(dev, "mode", GPIOD_OUT_LOW);
	if (IS_ERR(kb->mode))
		return dev_err_probe(dev, PTR_ERR(kb->mode), "Missing mode GPIO\n");
	kb->tx = devm_gpiod_get_optional(dev, "tx-enable", GPIOD_OUT_LOW);
	if (IS_ERR(kb->tx))
		return dev_err_probe(dev, PTR_ERR(kb->tx), "Missing TX enable\n");
	kb->detect = devm_gpiod_get(dev, "detect", GPIOD_IN);
	if (IS_ERR(kb->detect))
		return dev_err_probe(dev, PTR_ERR(kb->detect), "Missing attachment GPIO\n");
	kb->lid = devm_gpiod_get(dev, "lid", GPIOD_IN);
	if (IS_ERR(kb->lid))
		return dev_err_probe(dev, PTR_ERR(kb->lid), "Missing lid GPIO\n");
	kb->pinctrl = devm_pinctrl_get(dev);
	if (IS_ERR(kb->pinctrl))
		return PTR_ERR(kb->pinctrl);
	kb->wake_on = pinctrl_lookup_state(kb->pinctrl, "wake-on");
	if (IS_ERR(kb->wake_on))
		return PTR_ERR(kb->wake_on);
	kb->wake_off = pinctrl_lookup_state(kb->pinctrl, "wake-off");
	if (IS_ERR(kb->wake_off))
		return PTR_ERR(kb->wake_off);

	kb->keyboard = ly_input(kb, "Lenovo Yoga Tab Keyboard");
	kb->touchpad = ly_input(kb, "Lenovo Yoga Tab Keyboard Touchpad");
	kb->switches = ly_input(kb, "Lenovo Yoga Tab Keyboard Switches");
	if (!kb->keyboard || !kb->touchpad || !kb->switches)
		return -ENOMEM;
	__set_bit(EV_REP, kb->keyboard->evbit);
	for (i = 0; i < ARRAY_SIZE(ly_keymap); i++)
		if (ly_keymap[i] && ly_keymap[i] != KEY_UNKNOWN)
			input_set_capability(kb->keyboard, EV_KEY, ly_keymap[i]);
	for (i = 0; i < ARRAY_SIZE(ly_consumer_map); i++)
		input_set_capability(kb->keyboard, EV_KEY, ly_consumer_map[i].key);
	/* One physical click switch; libinput implements secondary clicks. */
	input_set_capability(kb->touchpad, EV_KEY, BTN_LEFT);
	input_set_abs_params(kb->touchpad, ABS_MT_POSITION_X, 0, LY_TOUCH_X_MAX, 0, 0);
	input_set_abs_params(kb->touchpad, ABS_MT_POSITION_Y, 0, LY_TOUCH_Y_MAX, 0, 0);
	input_set_abs_params(kb->touchpad, ABS_MT_TOOL_TYPE, 0, MT_TOOL_PALM, 0, 0);
	__set_bit(INPUT_PROP_BUTTONPAD, kb->touchpad->propbit);
	ret = input_mt_init_slots(kb->touchpad, LY_CONTACTS, INPUT_MT_POINTER);
	if (ret)
		return ret;
	input_set_capability(kb->switches, EV_SW, SW_LID);
	input_set_capability(kb->switches, EV_SW, SW_TABLET_MODE);
	ret = gpiod_get_value_cansleep(kb->lid);
	if (ret < 0)
		return ret;
	kb->lid_closed = ret;
	input_report_switch(kb->switches, SW_LID, ret);
	input_report_switch(kb->switches, SW_TABLET_MODE, 1);
	ret = input_register_device(kb->keyboard);
	if (ret)
		return ret;
	ret = input_register_device(kb->touchpad);
	if (ret)
		return ret;
	ret = input_register_device(kb->switches);
	if (ret)
		return ret;

	kb->detect_irq = gpiod_to_irq(kb->detect);
	if (kb->detect_irq < 0)
		return kb->detect_irq;
	kb->lid_irq = gpiod_to_irq(kb->lid);
	if (kb->lid_irq < 0)
		return kb->lid_irq;
	ret = devm_request_threaded_irq(dev, kb->detect_irq, NULL, ly_detect_irq,
		IRQF_TRIGGER_RISING | IRQF_TRIGGER_FALLING | IRQF_ONESHOT | IRQF_NO_AUTOEN,
		"lenovo-keyboard-detect", kb);
	if (ret)
		return ret;
	ret = devm_request_threaded_irq(dev, kb->lid_irq, NULL, ly_lid_irq,
		IRQF_TRIGGER_RISING | IRQF_TRIGGER_FALLING | IRQF_ONESHOT | IRQF_NO_AUTOEN,
		"lenovo-keyboard-lid", kb);
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(dev, ly_stop, kb);
	if (ret)
		return ret;
	ret = serdev_device_open(serdev);
	if (ret)
		return ret;
	kb->opened = true;
	serdev_device_set_flow_control(serdev, false);
	ret = serdev_device_set_parity(serdev, SERDEV_PARITY_NONE);
	if (ret)
		return ret;
	if (serdev_device_set_baudrate(serdev, LY_BAUD) != LY_BAUD)
		return dev_err_probe(dev, -EINVAL, "Unable to select 921600 baud\n");
	if (!kb->tx) {
		struct device_node *uart = of_get_parent(dev->of_node);
		bool direction = of_property_present(uart, "rts-gpios") &&
			of_property_present(uart, "linux,rs485-enabled-at-boot-time");

		of_node_put(uart);
		if (!direction)
			return dev_err_probe(dev, -EINVAL, "Missing UART direction control\n");
		kb->backlight.name = "lenovo:white:kbd_backlight";
		kb->backlight.max_brightness = LY_BACKLIGHT_MAX;
		kb->backlight.brightness_set_blocking = ly_set_backlight;
		kb->backlight_level = LY_BACKLIGHT_MAX;
		kb->backlight.brightness = kb->backlight_level;
		kb->rgb[0] = 100;
		kb->rgb[1] = 100;
		kb->rgb[2] = 100;
		kb->rgb_mode = 1; /* ALWAYS_LIGHT */
		kb->rgb_speed = 2; /* stock default effect speed setting */
		ret = devm_led_classdev_register(dev, &kb->backlight);
		if (ret)
			return ret;
	}
	/* Stop RX/work before devres unregisters the LED on removal. */
	ret = devm_add_action_or_reset(dev, ly_stop, kb);
	if (ret)
		return ret;
	/* GPIO11 routes to PDC 76. Arm the existing SW_LID IRQ only for sleep. */
	ret = device_init_wakeup(dev, true);
	if (ret)
		return dev_err_probe(dev, ret, "Cannot enable lid wakeup\n");
	ret = dev_pm_set_wake_irq(dev, kb->lid_irq);
	if (ret) {
		device_init_wakeup(dev, false);
		return dev_err_probe(dev, ret, "Cannot register lid wake IRQ\n");
	}
	ret = devm_add_action_or_reset(dev, ly_release_wake_irq, dev);
	if (ret)
		return ret;
	kb->irqs_enabled = true;
	enable_irq(kb->detect_irq);
	enable_irq(kb->lid_irq);
	mod_delayed_work(system_wq, &kb->detect_work, 0);
	dev_info(dev, "UART input ready at 921600 baud; backlight %s\n",
		 kb->tx ? "disabled (legacy DT)" : "enabled");
	return 0;
}

static int ly_suspend(struct device *dev)
{
	struct ly_keyboard *kb = dev_get_drvdata(dev);
	bool powered_off = false;

	mutex_lock(&kb->tx_lock);
	mutex_lock(&kb->lock);
	if (!kb->stopping && kb->lid_closed && kb->powered) {
		ly_power_off(kb);
		powered_off = true;
	}
	mutex_unlock(&kb->lock);
	mutex_unlock(&kb->tx_lock);
	if (powered_off)
		cancel_delayed_work_sync(&kb->detect_work);
	return 0;
}

static int ly_resume(struct device *dev)
{
	struct ly_keyboard *kb = dev_get_drvdata(dev);
	int closed;

	mutex_lock(&kb->lock);
	closed = gpiod_get_value_cansleep(kb->lid);
	if (!kb->stopping && closed >= 0) {
		if (closed != kb->lid_closed) {
			kb->lid_closed = closed;
			input_report_switch(kb->switches, SW_LID, closed);
			input_sync(kb->switches);
		}
		if (!closed && !kb->powered)
			mod_delayed_work(system_wq, &kb->detect_work, 0);
	}
	mutex_unlock(&kb->lock);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(ly_pm_ops, ly_suspend, ly_resume);

static void ly_shutdown(struct serdev_device *serdev)
{
	ly_stop(serdev_device_get_drvdata(serdev));
}

static const struct of_device_id ly_of_match[] = {
	{ .compatible = "lenovo,tb522fu-keyboard" },
	{ }
};
MODULE_DEVICE_TABLE(of, ly_of_match);

static struct serdev_device_driver ly_driver = {
	.probe = ly_probe,
	.shutdown = ly_shutdown,
	.driver = {
		.name = "lenovo-yoga-keyboard",
		.of_match_table = ly_of_match,
		.dev_groups = ly_groups,
		.pm = pm_sleep_ptr(&ly_pm_ops),
	},
};
module_serdev_device_driver(ly_driver);

MODULE_DESCRIPTION("Lenovo Yoga Tab UART keyboard and trackpad");
MODULE_LICENSE("GPL");

// SPDX-License-Identifier: GPL-2.0-only
/*
 * Novatek NT36536 DriverIC panels driver
 * Copyright (c) 2026 Pengyu Luo <mitltlatltl@gmail.com>
 *
 * Based on the sample code which is generated with
 * linux-mdss-dsi-panel-driver-generator
 */

#include <linux/backlight.h>
#include <linux/crc32.h>
#include <linux/y900_dsi.h>
#include <linux/y900_trace.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/device-id/of.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_graph.h>
#include <linux/regulator/consumer.h>

#include <drm/display/drm_dsc.h>
#include <drm/display/drm_dsc_helper.h>
#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>
#include <drm/drm_probe_helper.h>

#include <video/mipi_display.h>

#define NOVATEK_MAX_SUPPLIES 3

enum novatek_rail_state {
	NOVATEK_RAIL_NONE = 0,	/* no consumer reference held */
	NOVATEK_RAIL_HELD,	/* driver holds one enable reference */
	NOVATEK_RAIL_UNKNOWN,	/* release error left consumer ownership unknown */
};

struct novatek {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi[2];
	const struct panel_desc *desc;
	struct drm_dsc_config dsc;
	struct gpio_desc *reset_gpio;
	struct gpio_desc *iovdd_gpio;
	struct gpio_desc *vsp_gpio;
	struct gpio_desc *vsn_gpio;
	struct regulator_bulk_data *supplies;
	unsigned int num_supplies;
	struct backlight_device *backlight;
	enum novatek_rail_state rail_state[NOVATEK_MAX_SUPPLIES];
	bool power_ready;	/* target prepare supplied all rails successfully */
	bool keep_on_ready;	/* held rails; the DDIC still sleeps on blank */
	bool shutdown_pending;
	bool rails_uncertain;	/* a rail ended in UNKNOWN state */
};

/* The BOE panel and the wake-gesture scanner share the TDDI supplies. */
static bool keep_panel_on;
module_param(keep_panel_on, bool, 0444);
MODULE_PARM_DESC(keep_panel_on,
		 "Retain BOE panel supplies during DCS sleep without a reset GPIO");

static bool trace_power_mode;
module_param(trace_power_mode, bool, 0600);
MODULE_PARM_DESC(trace_power_mode, "Read both BOE links after initialization, before video starts");

struct panel_desc {
	unsigned int width_mm;
	unsigned int height_mm;
	unsigned int bpc;
	unsigned int lanes;
	enum mipi_dsi_pixel_format format;
	unsigned long mode_flags;
	const struct drm_dsc_config *dsc_cfg;
	const struct drm_display_mode *modes;
	unsigned int num_modes;

	int (*init_sequence)(struct mipi_dsi_multi_context *dsi_ctx);
	int (*exit_sequence)(struct mipi_dsi_multi_context *dsi_ctx);

	const char *const *supply_names;
	const unsigned int *supply_on_delays_us;
	unsigned int num_supplies;
	unsigned int post_on_delay_us;

	bool is_dual_dsi;
	bool has_dcs_backlight;
	bool retain_power_on_blank;
};

static const char *const csot_pp8807hb1_1_supplies[] = {
	"vddio", "vsp", "vsn",
};

static const char *const y900_boe_nt36536e_supplies[] = {
	"vddio", "vci", "tvdd",
};

static const unsigned int y900_boe_nt36536e_supply_delays[] = {
	20000, 0, 20000,
};

static inline struct novatek *to_novatek(struct drm_panel *panel)
{
	return container_of(panel, struct novatek, panel);
}

static inline struct mipi_dsi_device *to_primary_dsi(struct novatek *ctx)
{
	/* Sync on DSI1 for dual dsi */
	return ctx->desc->is_dual_dsi ? ctx->dsi[1] : ctx->dsi[0];
}

static bool novatek_retains_power(struct novatek *ctx)
{
	return keep_panel_on && ctx->desc->retain_power_on_blank &&
	       !ctx->reset_gpio &&
	       ctx->num_supplies <= NOVATEK_MAX_SUPPLIES;
}

static bool novatek_rails_all_held(struct novatek *ctx)
{
	unsigned int i;

	if (!ctx->num_supplies)
		return false;
	for (i = 0; i < ctx->num_supplies; i++)
		if (ctx->rail_state[i] != NOVATEK_RAIL_HELD)
			return false;
	return true;
}

static bool novatek_rails_all_none(struct novatek *ctx)
{
	unsigned int i;

	for (i = 0; i < ctx->num_supplies; i++)
		if (ctx->rail_state[i] != NOVATEK_RAIL_NONE)
			return false;
	return true;
}

static bool novatek_rails_unknown(struct novatek *ctx)
{
	unsigned int i;

	if (ctx->rails_uncertain)
		return true;
	for (i = 0; i < ctx->num_supplies; i++)
		if (ctx->rail_state[i] == NOVATEK_RAIL_UNKNOWN)
			return true;
	return false;
}

/*
 * Release held consumer references one rail at a time in reverse of the
 * enable order.  regulator_disable() can return an error before or after the
 * per-consumer reference was decremented (notifier/hardware failure versus
 * consumer-disable/coupled/parent-supply failure); the regulator API exposes
 * no single-consumer enable count and regulator_is_enabled() is only output
 * state.  A negative return is therefore UNKNOWN: never decrement that rail
 * again, and preserve its dependency rails (lower enable-order indices) while
 * the unknown rail may still be enabled.
 */
static int novatek_release_rails(struct novatek *ctx)
{
	int i, first_err = 0;

	ctx->power_ready = false;
	ctx->keep_on_ready = false;
	if (novatek_rails_unknown(ctx))
		return -EIO;

	for (i = (int)ctx->num_supplies - 1; i >= 0; i--) {
		int ret;

		if (ctx->rail_state[i] == NOVATEK_RAIL_NONE)
			continue;
		if (ctx->rail_state[i] == NOVATEK_RAIL_UNKNOWN) {
			ctx->rails_uncertain = true;
			break;
		}
		ret = regulator_disable(ctx->supplies[i].consumer);
		if (ret == 0) {
			ctx->rail_state[i] = NOVATEK_RAIL_NONE;
			continue;
		}
		ctx->rail_state[i] = NOVATEK_RAIL_UNKNOWN;
		ctx->rails_uncertain = true;
		first_err = ret;
		break;
	}

	return first_err;
}

static void novatek_reset(struct novatek *ctx)
{
	if (!ctx->reset_gpio)
		return;

	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	usleep_range(11000, 12000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(1000, 2000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	usleep_range(3000, 4000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(10000, 11000);
}

static int novatek_acquire_rails(struct novatek *ctx)
{
	int ret, rollback_ret;
	unsigned int i;

	if (!novatek_rails_all_none(ctx))
		return -EIO;
	for (i = 0; i < ctx->num_supplies; i++) {
		unsigned int delay = ctx->desc->supply_on_delays_us[i];

		ret = regulator_enable(ctx->supplies[i].consumer);
		if (ret) {
			rollback_ret = novatek_release_rails(ctx);
			if (rollback_ret < 0)
				dev_err(ctx->panel.dev, "Failed to roll back panel supplies: %d\n",
					rollback_ret);
			return ret;
		}
		ctx->rail_state[i] = NOVATEK_RAIL_HELD;
		if (delay)
			usleep_range(delay, delay + 1000);
	}
	ctx->power_ready = true;
	return 0;
}

static int novatek_prepare(struct drm_panel *panel)
{
	y900_dev_info(panel->dev, "Y900PREP enter\n");
	struct novatek *ctx = to_novatek(panel);
	int ret, i;

	y900_dev_info(panel->dev, "Y900PREP supplies=%d\n", ctx->num_supplies);
	if (novatek_retains_power(ctx)) {
		if (novatek_rails_unknown(ctx) || ctx->shutdown_pending)
			return -EIO;
		if (ctx->keep_on_ready)
			return ctx->power_ready && novatek_rails_all_held(ctx) ?
			       0 : -EIO;
		return novatek_acquire_rails(ctx);
	}

	if (ctx->desc->supply_on_delays_us) {
		/* Stock requires VDDIO to settle before VCI, then TVDD. */
		for (i = 0; i < ctx->num_supplies; i++) {
			unsigned int delay = ctx->desc->supply_on_delays_us[i];

			ret = regulator_enable(ctx->supplies[i].consumer);
			if (ret)
				goto disable_supplies;
			if (delay)
				usleep_range(delay, delay + 1000);
		}
		ret = 0;
	} else {
		ret = regulator_bulk_enable(ctx->num_supplies, ctx->supplies);
	}
	y900_dev_info(panel->dev, "Y900PREP regulator_bulk_enable -> %d\n", ret);
	if (ret < 0)
		return ret;

	if (ctx->desc->post_on_delay_us)
		usleep_range(ctx->desc->post_on_delay_us,
			     ctx->desc->post_on_delay_us + 1000);

	novatek_reset(ctx);

	/* The init sequence is sent from ->enable(): pre_enable walks the bridge
	 * chain tail-first, so ->prepare() runs before the DSI host is powered. */
	return 0;

disable_supplies:
	while (i--)
		regulator_disable(ctx->supplies[i].consumer);
	return ret;
}

/* The TDDI needs all three PMIC rails while listening for a gesture.
 * Lenovo's dsi_display_prepare cycles only the external supplies on
 * wake, after the touch follower has drained the gesture interrupt.
 * Keep RESX and KTZ HWEN in firmware ownership.
 */
static int y900_boe_wake_bias(struct novatek *ctx)
{
	int ret;

	ret = gpiod_set_value_cansleep(ctx->vsn_gpio, 0);
	if (ret)
		return ret;
	ret = gpiod_set_value_cansleep(ctx->vsp_gpio, 0);
	if (ret)
		return ret;
	ret = gpiod_set_value_cansleep(ctx->iovdd_gpio, 0);
	if (ret)
		return ret;
	usleep_range(105000, 105010);

	ret = gpiod_set_value_cansleep(ctx->iovdd_gpio, 1);
	if (ret)
		return ret;
	usleep_range(1000, 1100);
	ret = gpiod_set_value_cansleep(ctx->vsp_gpio, 1);
	if (ret)
		return ret;
	usleep_range(5000, 5100);
	ret = gpiod_set_value_cansleep(ctx->vsn_gpio, 1);
	if (ret)
		return ret;
	usleep_range(11000, 11010);
	return 0;
}

static int novatek_trace_power_mode(struct novatek *ctx, const char *stage)
{
	unsigned int i;

	/* This panel normally uses TE, not BTA. Diagnostic only: there is no
	 * board-specific power-mode mask and this does not prove scanout.
	 */
	for (i = 0; i < ARRAY_SIZE(ctx->dsi); i++) {
		u8 mode;
		int ret = mipi_dsi_dcs_get_power_mode(ctx->dsi[i], &mode);

		if (ret) {
			dev_err(ctx->panel.dev, "DSI%u %s power-mode read failed: %d\n",
				i, stage, ret);
			return ret;
		}
		dev_info(ctx->panel.dev, "DSI%u %s power-mode=%#02x\n", i,
			 stage, mode);
	}
	return 0;
}

static int novatek_enable(struct drm_panel *panel)
{
	struct novatek *ctx = to_novatek(panel);
	struct mipi_dsi_device *dsi = to_primary_dsi(ctx);
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = dsi };
	struct drm_dsc_picture_parameter_set pps;
	bool waking = ctx->keep_on_ready;
	int ret;

	if (novatek_retains_power(ctx)) {
		if (novatek_rails_unknown(ctx))
			return -EIO;
		if (!ctx->power_ready || !novatek_rails_all_held(ctx)) {
			dev_err(panel->dev,
				"Panel supplies are not ready; refusing DCS init\n");
			return -EIO;
		}
		if (ctx->shutdown_pending)
			return -EIO;
	}

	dev_dbg(panel->dev,
		"DISPLAY_OUTPUT enable prepared=%d enabled=%d flags=%#lx\n",
		panel->prepared, panel->enabled, dsi->mode_flags);
	if (waking) {
		/* Older DTs cannot bring the DDIC back from Sleep In. */
		if (!ctx->iovdd_gpio) {
			mipi_dsi_dcs_set_display_on_multi(&dsi_ctx);
			return dsi_ctx.accum_err;
		}
		ret = y900_boe_wake_bias(ctx);
		if (ret) {
			dev_err(panel->dev, "BOE wake supply sequence failed: %d\n", ret);
			return ret;
		}
		dev_dbg(panel->dev, "BOE wake external supplies restored\n");
	}
	y900_dsi_panel_init_begin();
	ret = ctx->desc->init_sequence(&dsi_ctx);
	dev_dbg(panel->dev, "DISPLAY_OUTPUT init ret=%d\n", ret);
	if (ret < 0) {
		dev_err(panel->dev, "Failed to initialize panel: %d\n", ret);
		goto out_panel_init;
	}

	drm_dsc_pps_payload_pack(&pps, &ctx->dsc);
	dev_info(panel->dev,
		 "DISPLAY_LINK pps crc=%#x pic=%ux%u slice=%ux%u count=%u bpp=%u bpc=%u\n",
		 crc32_le(0, (const u8 *)&pps, sizeof(pps)),
		 ctx->dsc.pic_width, ctx->dsc.pic_height,
		 ctx->dsc.slice_width, ctx->dsc.slice_height, ctx->dsc.slice_count,
		 ctx->dsc.bits_per_pixel, ctx->dsc.bits_per_component);
	mipi_dsi_picture_parameter_set_multi(&dsi_ctx, &pps);
	mipi_dsi_compression_mode_multi(&dsi_ctx, true);
	mipi_dsi_msleep(&dsi_ctx, 28);
	ret = dsi_ctx.accum_err;
	dev_dbg(panel->dev, "DISPLAY_OUTPUT pps ret=%d\n", ret);
	if (ret < 0)
		dev_err(panel->dev, "Failed to configure panel PPS: %d\n", ret);
	else if (novatek_retains_power(ctx) && READ_ONCE(trace_power_mode))
		ret = novatek_trace_power_mode(ctx, waking ? "wake" : "cold");

out_panel_init:
	y900_dsi_panel_init_end();
	if (ret < 0) {
		if (novatek_retains_power(ctx) && !ctx->keep_on_ready) {
			int rollback_ret = novatek_release_rails(ctx);

			if (rollback_ret < 0)
				dev_err(panel->dev,
					"Failed to release panel supplies after failure: %d\n",
					rollback_ret);
		}
		return ret;
	}
	if (novatek_retains_power(ctx)) {
		ctx->keep_on_ready = true;
		return 0;
	}

	return backlight_enable(ctx->backlight);
}

static int novatek_off(struct mipi_dsi_multi_context *dsi_ctx)
{
	mipi_dsi_dcs_set_display_off_multi(dsi_ctx);
	mipi_dsi_dcs_enter_sleep_mode_multi(dsi_ctx);

	return dsi_ctx->accum_err;
}

static int novatek_disable(struct drm_panel *panel)
{
	struct novatek *ctx = to_novatek(panel);
	struct mipi_dsi_device *dsi = to_primary_dsi(ctx);
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = dsi };
	struct device *dev = &dsi->dev;
	int ret;

	dev_dbg(panel->dev, "DISPLAY_OUTPUT disable enabled=%d\n", panel->enabled);
	if (novatek_retains_power(ctx)) {
		if (novatek_rails_unknown(ctx))
			return 0;
		if (!ctx->power_ready || !novatek_rails_all_held(ctx))
			return 0;
		if (ctx->keep_on_ready && !ctx->shutdown_pending && !ctx->iovdd_gpio)
			return 0;
	} else {
		backlight_disable(ctx->backlight);
	}

	if (ctx->desc->exit_sequence)
		ret = ctx->desc->exit_sequence(&dsi_ctx);
	else
		ret = novatek_off(&dsi_ctx);
	if (ret < 0)
		dev_err(dev, "Failed to un-initialize panel: %d\n", ret);

	return 0;
}

static int novatek_unprepare(struct drm_panel *panel)
{
	struct novatek *ctx = to_novatek(panel);
	int ret;

	if (novatek_retains_power(ctx)) {
		if (novatek_rails_unknown(ctx)) {
			ctx->keep_on_ready = false;
			return 0;
		}
		if (ctx->keep_on_ready && !ctx->shutdown_pending)
			return 0;
		dev_dbg(panel->dev, "DISPLAY_OUTPUT unprepare prepared=%d\n",
			panel->prepared);
		ret = novatek_release_rails(ctx);
		if (ret < 0)
			dev_err(panel->dev,
				"Failed to disable panel supplies: %d\n", ret);
		return 0;
	}

	dev_dbg(panel->dev, "DISPLAY_OUTPUT unprepare prepared=%d\n", panel->prepared);
	if (ctx->reset_gpio)
		gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	regulator_bulk_disable(ctx->num_supplies, ctx->supplies);

	return 0;
}

/*
 * Final unbind callback: release only references this driver actually owns.
 * This is a teardown callback, not a DRM stream-stop path; callers must have
 * stopped display streams before unbinding (no host-side claim otherwise).
 */
static void novatek_remove(struct mipi_dsi_device *dsi)
{
	struct novatek *ctx = mipi_dsi_get_drvdata(dsi);
	int ret;

	if (!ctx || !novatek_retains_power(ctx))
		return;
	ctx->shutdown_pending = true;
	if (novatek_rails_unknown(ctx))
		return;
	ret = novatek_release_rails(ctx);
	if (ret < 0)
		dev_err(&dsi->dev, "Failed to release panel supplies: %d\n", ret);
}

static void novatek_shutdown(struct mipi_dsi_device *dsi)
{
	struct novatek *ctx = mipi_dsi_get_drvdata(dsi);
	int ret;

	if (!ctx || !novatek_retains_power(ctx))
		return;
	ctx->shutdown_pending = true;
	if (novatek_rails_unknown(ctx))
		return;
	if (ctx->panel.prepared || ctx->panel.enabled)
		return;
	ret = novatek_release_rails(ctx);
	if (ret < 0)
		dev_err(&dsi->dev, "Failed to release panel supplies at shutdown: %d\n",
			ret);
}

static int novatek_get_modes(struct drm_panel *panel,
			     struct drm_connector *connector)
{
	struct novatek *ctx = to_novatek(panel);
	const struct panel_desc *desc = ctx->desc;
	int i;

	y900_dev_info(panel->dev, "Y900PANEL get_modes called, num_modes=%d\n",
		 desc->num_modes);
	for (i = 0; i < desc->num_modes; i++) {
		const struct drm_display_mode *m = &desc->modes[i];
		struct drm_display_mode *mode;

		mode = drm_mode_duplicate(connector->dev, m);
		if (!mode) {
			dev_err(panel->dev, "failed to add mode %ux%u@%u\n",
				m->hdisplay, m->vdisplay, drm_mode_vrefresh(m));
			return -ENOMEM;
		}

		mode->type = DRM_MODE_TYPE_DRIVER;
		if (i == 0)
			mode->type |= DRM_MODE_TYPE_PREFERRED;

		drm_mode_set_name(mode);
		drm_mode_probed_add(connector, mode);
	}

	connector->display_info.width_mm = desc->width_mm;
	connector->display_info.height_mm = desc->height_mm;
	connector->display_info.bpc = desc->bpc;

	return desc->num_modes;
}

static const struct drm_panel_funcs novatek_panel_funcs = {
	.prepare = novatek_prepare,
	.enable = novatek_enable,
	.disable = novatek_disable,
	.unprepare = novatek_unprepare,
	.get_modes = novatek_get_modes,
};

static int novatek_bl_update_status(struct backlight_device *bl)
{
	struct novatek *ctx = bl_get_data(bl);
	u16 brightness = backlight_get_brightness(bl);

	return mipi_dsi_dcs_set_display_brightness_large(to_primary_dsi(ctx),
							 brightness);
}

static const struct backlight_ops novatek_bl_ops = {
	.update_status = novatek_bl_update_status,
};

static struct backlight_device *novatek_create_backlight(struct novatek *ctx)
{
	struct mipi_dsi_device *dsi = to_primary_dsi(ctx);
	struct device *dev = &dsi->dev;
	const struct backlight_properties props = {
		.type = BACKLIGHT_RAW,
		.brightness = 512,
		.max_brightness = 4095,
		.scale = BACKLIGHT_SCALE_NON_LINEAR,
	};

	return devm_backlight_device_register(dev, dev_name(dev), dev, ctx,
					      &novatek_bl_ops, &props);
}

static int csot_pp8807hb1_1_init_seq(struct mipi_dsi_multi_context *dsi_ctx)
{
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xff, 0x20);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xfb, 0x01);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, MIPI_DCS_SET_PARTIAL_ROWS, 0x50);

	/* cabc */
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xff, 0x23);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xfb, 0x01);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0x89, 0xa4);

	/* pen code */
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xff, 0x26);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xfb, 0x01);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xcd, 0x8f, 0xa9, 0x00);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xce, 0x8c, 0xa9, 0x00);

	/* esd init */
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xff, 0x27);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xfb, 0x01);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0x79, 0x22);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xd0, 0x31);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xd1, 0x08, 0x08);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xd2, 0x08);

	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xff, 0xd0);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xfb, 0x01);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0x00, 0x31);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0x09, 0xee);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0x1c, 0x77);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0x1d, 0x07);

	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xff, 0xe0);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xfb, 0x01);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xbb, 0x00);

	/* IC transfer */
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xff, 0xf0);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xfb, 0x01);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xe6, 0x02);

	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xff, 0x10);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xfb, 0x01);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0x3b,
				     0x03, 0x4e, 0x1a, 0x04, 0x04, 0x01, 0x80,
				     0x36, 0x36);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0x60, 0x00);
	/* enable DSC */
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0x90, 0x03, 0x00);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0x91,
				     0xab, 0xa8, 0x00, 0x14, 0xd2, 0x00, 0x00,
				     0x00, 0x01, 0xb9, 0x00, 0x06, 0x05, 0x7a,
				     0x05, 0xb8);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0x92, 0x10, 0xe0);
	/* frame ctl */
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xb2, 0x91, 0x80);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xb3, 0x40);
	mipi_dsi_dcs_exit_sleep_mode_multi(dsi_ctx);
	mipi_dsi_msleep(dsi_ctx, 105);
	mipi_dsi_dcs_set_display_on_multi(dsi_ctx);
	mipi_dsi_msleep(dsi_ctx, 40);

	return dsi_ctx->accum_err;
}

static void y900_dcs_long_write_multi(struct mipi_dsi_multi_context *ctx,
				      const void *data, size_t len)
{
	struct mipi_dsi_device *dsi = ctx->dsi;
	const struct mipi_dsi_host_ops *ops = dsi->host->ops;
	struct mipi_dsi_msg msg = {
		.channel = dsi->channel,
		.type = MIPI_DSI_DCS_LONG_WRITE,
		.tx_buf = data,
		.tx_len = len,
	};
	ssize_t ret;

	if (ctx->accum_err)
		return;
	if (!ops || !ops->transfer) {
		ctx->accum_err = -EOPNOTSUPP;
		return;
	}
	if (dsi->mode_flags & MIPI_DSI_MODE_LPM)
		msg.flags |= MIPI_DSI_MSG_USE_LPM;

	/* Stock sends every DVT2 vendor command as 0x39, even two-byte ones. */
	ret = ops->transfer(dsi->host, &msg);
	if (ret < 0) {
		ctx->accum_err = ret;
		dev_err(&dsi->dev, "sending DCS long data %*ph failed: %zd\n",
			(int)len, data, ret);
	}
}

#define y900_dcs_long_write_seq_multi(ctx, seq...) \
	do { \
		static const u8 data[] = { seq }; \
		y900_dcs_long_write_multi(ctx, data, ARRAY_SIZE(data)); \
	} while (0)

static int y900_boe_nt36536e_init_regs(struct mipi_dsi_multi_context *dsi_ctx)
{
	/* The active stock panel is the BOE DVT2 revision. */
	y900_dcs_long_write_seq_multi(dsi_ctx, 0xff, 0x23);
	y900_dcs_long_write_seq_multi(dsi_ctx, 0xfb, 0x01);
	y900_dcs_long_write_seq_multi(dsi_ctx, 0x89, 0xa4);
	y900_dcs_long_write_seq_multi(dsi_ctx, 0x8b, 0xc1);
	y900_dcs_long_write_seq_multi(dsi_ctx, 0xff, 0x2a);
	y900_dcs_long_write_seq_multi(dsi_ctx, 0xfb, 0x01);
	y900_dcs_long_write_seq_multi(dsi_ctx, 0xbc, 0x77, 0x07);
	y900_dcs_long_write_seq_multi(dsi_ctx, 0xff, 0xf0);
	y900_dcs_long_write_seq_multi(dsi_ctx, 0xfb, 0x01);
	y900_dcs_long_write_seq_multi(dsi_ctx, 0xe6, 0x02);
	y900_dcs_long_write_seq_multi(dsi_ctx, 0xff, 0x27);
	y900_dcs_long_write_seq_multi(dsi_ctx, 0xfb, 0x01);
	y900_dcs_long_write_seq_multi(dsi_ctx, 0xd0, 0x33);
	y900_dcs_long_write_seq_multi(dsi_ctx, 0xd1, 0x05, 0x00);
	y900_dcs_long_write_seq_multi(dsi_ctx, 0xde, 0x43);
	y900_dcs_long_write_seq_multi(dsi_ctx, 0xdf, 0x02);
	y900_dcs_long_write_seq_multi(dsi_ctx, 0xff, 0xd0);
	y900_dcs_long_write_seq_multi(dsi_ctx, 0xfb, 0x01);
	y900_dcs_long_write_seq_multi(dsi_ctx, 0x02, 0x42);
	y900_dcs_long_write_seq_multi(dsi_ctx, 0x1c, 0xaa);
	y900_dcs_long_write_seq_multi(dsi_ctx, 0x1d, 0x0a);
	y900_dcs_long_write_seq_multi(dsi_ctx, 0xff, 0x10);
	y900_dcs_long_write_seq_multi(dsi_ctx, 0xfb, 0x01);
	y900_dcs_long_write_seq_multi(dsi_ctx, 0x3b, 0x03, 0x12, 0x1a, 0x04,
				      0x04, 0x01, 0x80, 0x36, 0x36);
	y900_dcs_long_write_seq_multi(dsi_ctx, 0x60, 0x00);
	y900_dcs_long_write_seq_multi(dsi_ctx, 0x90, 0x03, 0x00);
	y900_dcs_long_write_seq_multi(dsi_ctx, 0x91, 0xab, 0xa8, 0x00, 0x14,
				      0xd2, 0x00, 0x00, 0x00, 0x02, 0x52, 0x00,
				      0x0d, 0x05, 0x7a, 0x02, 0xdd);
	y900_dcs_long_write_seq_multi(dsi_ctx, 0x92, 0x10, 0xf0);
	y900_dcs_long_write_seq_multi(dsi_ctx, 0xb2, 0x91, 0x80);
	y900_dcs_long_write_seq_multi(dsi_ctx, 0xb3, 0x40);

	return dsi_ctx->accum_err;
}

static int y900_boe_nt36536e_init_seq(struct mipi_dsi_multi_context *dsi_ctx)
{
	int ret = y900_boe_nt36536e_init_regs(dsi_ctx);

	if (ret < 0)
		return ret;
	mipi_dsi_msleep(dsi_ctx, 16);
	mipi_dsi_dcs_exit_sleep_mode_multi(dsi_ctx);
	mipi_dsi_msleep(dsi_ctx, 105);
	mipi_dsi_dcs_set_display_on_multi(dsi_ctx);
	mipi_dsi_msleep(dsi_ctx, 20);

	return dsi_ctx->accum_err;
}

static int y900_boe_nt36536e_exit_seq(struct mipi_dsi_multi_context *dsi_ctx)
{
	struct mipi_dsi_device *dsi = dsi_ctx->dsi;
	unsigned long mode_flags = dsi->mode_flags;

	/* The BOE DVT2 panel's shutdown sequence uses high-speed commands. */
	dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
	mipi_dsi_dcs_set_display_off_multi(dsi_ctx);
	mipi_dsi_msleep(dsi_ctx, 20);
	mipi_dsi_dcs_enter_sleep_mode_multi(dsi_ctx);
	mipi_dsi_msleep(dsi_ctx, 120);
	dsi->mode_flags = mode_flags;

	return dsi_ctx->accum_err;
}

static struct drm_dsc_config csot_pp8807hb1_1_dsc_cfg = {
	.dsc_version_major = 1,
	.dsc_version_minor = 2,
	.slice_height = 20,
	.slice_width = 476,
	.slice_count = 2,
	.bits_per_component = 10,
	.bits_per_pixel = 8 << 4,
	.block_pred_enable = true,
};

static const struct drm_display_mode csot_pp8807hb1_1_modes[] = {
	/* 915552 KHz */
	{
		.clock = (952 + 138 + 16 + 16) * 2 * (3040 + 26 + 4 + 330) * 120 / 1000,
		.hdisplay = 952 * 2,
		.hsync_start = (952 + 138) * 2,
		.hsync_end = (952 + 138 + 16) * 2,
		.htotal = (952 + 138 + 16 + 16) * 2,
		.vdisplay = 3040,
		.vsync_start = 3040 + 26,
		.vsync_end = 3040 + 26 + 4,
		.vtotal = 3040 + 26 + 4 + 330,
	},
	{
		.clock = (952 + 138 + 16 + 16) * 2 * (3040 + 3426 + 4 + 330) * 60 / 1000,
		.hdisplay = 952 * 2,
		.hsync_start = (952 + 138) * 2,
		.hsync_end = (952 + 138 + 16) * 2,
		.htotal = (952 + 138 + 16 + 16) * 2,
		.vdisplay = 3040,
		.vsync_start = 3040 + 3426,
		.vsync_end = 3040 + 3426 + 4,
		.vtotal = 3040 + 3426 + 4 + 330,
	},
	{
		.clock = (952 + 138 + 16 + 16) * 2 * (3040 + 10226 + 4 + 330) * 30 / 1000,
		.hdisplay = 952 * 2,
		.hsync_start = (952 + 138) * 2,
		.hsync_end = (952 + 138 + 16) * 2,
		.htotal = (952 + 138 + 16 + 16) * 2,
		.vdisplay = 3040,
		.vsync_start = 3040 + 10226,
		.vsync_end = 3040 + 10226 + 4,
		.vtotal = 3040 + 10226 + 4 + 330,
	},
	/* 1064606.4 KHz */
	{
		.clock = (952 + 50 + 16 + 16) * 2 * (3040 + 26 + 4 + 50) * 165 / 1000,
		.hdisplay = 952 * 2,
		.hsync_start = (952 + 50) * 2,
		.hsync_end = (952 + 50 + 16) * 2,
		.htotal = (952 + 50 + 16 + 16) * 2,
		.vdisplay = 3040,
		.vsync_start = 3040 + 26,
		.vsync_end = 3040 + 26 + 4,
		.vtotal = 3040 + 26 + 4 + 50,
	},
	{
		.clock = (952 + 50 + 16 + 16) * 2 * (3040 + 481 + 4 + 50) * 144 / 1000,
		.hdisplay = 952 * 2,
		.hsync_start = (952 + 50) * 2,
		.hsync_end = (952 + 50 + 16) * 2,
		.htotal = (952 + 50 + 16 + 16) * 2,
		.vdisplay = 3040,
		.vsync_start = 3040 + 481,
		.vsync_end = 3040 + 481 + 4,
		.vtotal = 3040 + 481 + 4 + 50,
	},
	/* 737942.4 KHz */
	{
		.clock = (952 + 330 + 16 + 16) * 2 * (3040 + 26 + 4 + 50) * 90 / 1000,
		.hdisplay = 952 * 2,
		.hsync_start = (952 + 330) * 2,
		.hsync_end = (952 + 330 + 16) * 2,
		.htotal = (952 + 330 + 16 + 16) * 2,
		.vdisplay = 3040,
		.vsync_start = 3040 + 26,
		.vsync_end = 3040 + 26 + 4,
		.vtotal = 3040 + 26 + 4 + 50,
	},
};

static int novatek_probe(struct mipi_dsi_device *dsi)
{
	struct mipi_dsi_device_info dsi_info = {"dsi-secondary", 0, NULL};
	struct mipi_dsi_host *dsi1_host;
	struct device *dev = &dsi->dev;
	const struct panel_desc *desc;
	struct device_node *dsi1;
	struct novatek *ctx;
	int num_dsi = 1;
	int ret, i;

	ctx = devm_drm_panel_alloc(dev, struct novatek, panel,
				   &novatek_panel_funcs,
				   DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	ctx->reset_gpio = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(ctx->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ctx->reset_gpio),
				     "Failed to get reset-gpios\n");
	if (!ctx->reset_gpio)
		dev_info(dev, "No reset GPIO; preserving the bootloader panel reset state\n");

	desc = of_device_get_match_data(dev);
	if (!desc)
		return -ENODEV;
	ctx->desc = desc;
	y900_dev_info(dev, "Y900DESC init_seq=%ps\n", desc->init_sequence);
	ctx->dsc = *desc->dsc_cfg;
	ctx->dsc.pic_width = desc->modes[0].hdisplay /
		(desc->is_dual_dsi ? 2 : 1);
	ctx->dsc.pic_height = desc->modes[0].vdisplay;
	ctx->num_supplies = desc->num_supplies;
	ctx->supplies = devm_kcalloc(dev, ctx->num_supplies,
				     sizeof(*ctx->supplies), GFP_KERNEL);
	if (!ctx->supplies)
		return -ENOMEM;
	for (i = 0; i < ctx->num_supplies; i++)
		ctx->supplies[i].supply = desc->supply_names[i];
	ret = devm_regulator_bulk_get(dev, ctx->num_supplies, ctx->supplies);
	if (ret < 0)
		return ret;

	if (novatek_retains_power(ctx)) {
		/* ABL hands these over enabled. Never pulse them at probe. */
		ctx->iovdd_gpio = devm_gpiod_get_optional(dev, "iovdd", GPIOD_OUT_HIGH);
		if (IS_ERR(ctx->iovdd_gpio))
			return dev_err_probe(dev, PTR_ERR(ctx->iovdd_gpio), "IOVDD enable\n");
		if (ctx->iovdd_gpio) {
			ctx->vsp_gpio = devm_gpiod_get(dev, "vsp", GPIOD_OUT_HIGH);
			if (IS_ERR(ctx->vsp_gpio))
				return dev_err_probe(dev, PTR_ERR(ctx->vsp_gpio),
						     "positive bias\n");
			ctx->vsn_gpio = devm_gpiod_get(dev, "vsn", GPIOD_OUT_HIGH);
			if (IS_ERR(ctx->vsn_gpio))
				return dev_err_probe(dev, PTR_ERR(ctx->vsn_gpio),
						     "negative bias\n");
		} else {
			dev_warn(dev, "No IOVDD enable; cannot use BOE gesture sleep\n");
		}
	}

	if (desc->is_dual_dsi) {
		num_dsi = 2;
		dsi1 = of_graph_get_remote_node(dsi->dev.of_node, 1, -1);
		if (!dsi1) {
			dev_err(dev, "cannot get secondary DSI node.\n");
			return -ENODEV;
		}

		dsi1_host = of_find_mipi_dsi_host_by_node(dsi1);
		of_node_put(dsi1);
		if (!dsi1_host)
			return dev_err_probe(dev, -EPROBE_DEFER,
					     "cannot get secondary DSI host\n");

		ctx->dsi[1] = devm_mipi_dsi_device_register_full(dev, dsi1_host,
								 &dsi_info);
		if (IS_ERR(ctx->dsi[1])) {
			dev_err(dev, "cannot get secondary DSI device\n");
			return PTR_ERR(ctx->dsi[1]);
		}

		mipi_dsi_set_drvdata(ctx->dsi[1], ctx);
	}

	ctx->dsi[0] = dsi;
	mipi_dsi_set_drvdata(dsi, ctx);

	/*
	 * prepare() sends the panel init sequence over DSI, so the link must
	 * already be up: keep the default ordering (panel prepared after the
	 * preceding bridge's pre_enable).  With prepare_prev_first the first
	 * DCS write timed out (-110).
	 */

	ret = devm_drm_panel_add(dev, &ctx->panel);
	if (ret < 0)
		return dev_err_probe(dev, ret, "failed to add panel\n");

	for (i = 0; i < num_dsi; i++) {
		ctx->dsi[i]->lanes = desc->lanes;
		ctx->dsi[i]->format = desc->format;
		ctx->dsi[i]->mode_flags = desc->mode_flags;
		ctx->dsi[i]->dsc = &ctx->dsc;
		ret = devm_mipi_dsi_attach(dev, ctx->dsi[i]);
		if (ret < 0)
			return dev_err_probe(dev, ret,
					     "Failed to attach to DSI host\n");
	}

	if (desc->has_dcs_backlight) {
		ctx->backlight = novatek_create_backlight(ctx);
		if (IS_ERR(ctx->backlight))
			return dev_err_probe(dev, PTR_ERR(ctx->backlight),
					     "Failed to create backlight\n");
	} else {
		ret = drm_panel_of_backlight(&ctx->panel);
		if (ret)
			return dev_err_probe(dev, ret, "Failed to get backlight\n");
	}

	return 0;
}

/* Model name: CSOT PP8807HB1-1 */
static const struct panel_desc csot_pp8807hb1_1_desc = {
	.width_mm = 118,
	.height_mm = 190,
	.bpc = 10, /* set this to 8 with RGB888 format to support 8-bit mode */
	.lanes = 3,
	.format = MIPI_DSI_FMT_RGB101010,
	.mode_flags = MIPI_DSI_MODE_VIDEO | MIPI_DSI_CLOCK_NON_CONTINUOUS |
		      MIPI_DSI_MODE_NO_EOT_PACKET | MIPI_DSI_MODE_VIDEO_BURST |
		      MIPI_DSI_MODE_LPM | MIPI_DSI_MODE_DSC_ALL_SLICES_IN_PKT,
	.dsc_cfg = &csot_pp8807hb1_1_dsc_cfg,
	.modes = csot_pp8807hb1_1_modes,
	.num_modes = ARRAY_SIZE(csot_pp8807hb1_1_modes),
	.init_sequence = csot_pp8807hb1_1_init_seq,
	.supply_names = csot_pp8807hb1_1_supplies,
	.num_supplies = ARRAY_SIZE(csot_pp8807hb1_1_supplies),
	.is_dual_dsi = true,
	.has_dcs_backlight = false,
};

static const struct drm_dsc_config y900_boe_nt36536e_dsc_cfg = {
	.dsc_version_major = 1,
	.dsc_version_minor = 2,
	.slice_height = 20,
	.slice_width = 960,
	.slice_count = 2,
	.bits_per_component = 10,
	.bits_per_pixel = 8 << 4,
	.block_pred_enable = true,
};

/* BOE DVT2 dtiming@0..4, per-link horizontal porches. The first mode
 * remains preferred. These are discrete full-panel timings, not VRR.
 */
#define Y900_DFPS(hz, hfp, hsa, hbp, vfp, vbp) { \
	.clock = (1920 + hfp + hsa + hbp) * 2 * (2560 + vfp + 2 + vbp) * hz / 1000, \
	.hdisplay = 3840, .hsync_start = (1920 + hfp) * 2, \
	.hsync_end = (1920 + hfp + hsa) * 2, .htotal = (1920 + hfp + hsa + hbp) * 2, \
	.vdisplay = 2560, .vsync_start = 2560 + vfp, .vsync_end = 2560 + vfp + 2, \
	.vtotal = 2560 + vfp + 2 + vbp, \
}

static const struct drm_display_mode y900_boe_nt36536e_modes[] = {
	/*
	 * Native 120 Hz timing: htotal 4180 x vtotal 2860 x 120 Hz = 1.4346 GHz
	 * total pixel clock (717.3 MHz per link). Stock uses four mixers and
	 * four DSC encoders across the two DSI interfaces. The DPU must account
	 * for those parallel paths; the stock core clock ceiling is 575 MHz.
	 */
	Y900_DFPS(120, 80, 26, 64, 26, 272),
	Y900_DFPS(144, 40, 16, 48, 26, 52),
	Y900_DFPS(90, 240, 16, 218, 26, 52),
	Y900_DFPS(60, 80, 26, 64, 2886, 272),
	Y900_DFPS(30, 80, 26, 64, 8606, 272),
};
#undef Y900_DFPS

static const struct panel_desc y900_boe_nt36536e_desc = {
	.width_mm = 275,
	.height_mm = 183,
	.bpc = 10,
	.lanes = 3,
	.format = MIPI_DSI_FMT_RGB101010,
	.mode_flags = MIPI_DSI_MODE_VIDEO |
		      MIPI_DSI_MODE_VIDEO_BURST |
		      MIPI_DSI_MODE_LPM | MIPI_DSI_MODE_DSC_ALL_SLICES_IN_PKT,
	.dsc_cfg = &y900_boe_nt36536e_dsc_cfg,
	.modes = y900_boe_nt36536e_modes,
	.num_modes = ARRAY_SIZE(y900_boe_nt36536e_modes),
	.init_sequence = y900_boe_nt36536e_init_seq,
	.exit_sequence = y900_boe_nt36536e_exit_seq,
	.supply_names = y900_boe_nt36536e_supplies,
	.supply_on_delays_us = y900_boe_nt36536e_supply_delays,
	.num_supplies = ARRAY_SIZE(y900_boe_nt36536e_supplies),
	.is_dual_dsi = true,
	.has_dcs_backlight = false,
	.retain_power_on_blank = true,
};

static const struct of_device_id novatek_of_match[] = {
	{ .compatible = "csot,pp8807hb1-1", .data = &csot_pp8807hb1_1_desc },
	{ .compatible = "lenovo,y900-boe-nt36536e", .data = &y900_boe_nt36536e_desc },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, novatek_of_match);

static struct mipi_dsi_driver novatek_driver = {
	.probe = novatek_probe,
	.remove = novatek_remove,
	.shutdown = novatek_shutdown,
	.driver = {
		.name = "panel-novatek-nt36536",
		.of_match_table = novatek_of_match,
	},
};
module_mipi_dsi_driver(novatek_driver);

MODULE_AUTHOR("Pengyu Luo <mitltlatltl@gmail.com>");
MODULE_DESCRIPTION("Novatek NT36536 DriverIC panels driver");
MODULE_LICENSE("GPL");

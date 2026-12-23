// SPDX-License-Identifier: GPL-2.0-only
/*
 * TB522FU rear main OV13B10 capture driver (loom10 cold-boot path).
 *
 * Register sequences are generated from the factory TXD CamX sensormodule
 * (txd_ov13b10_main.bin): initGlobal 130 writes, mode0 41 writes, group-hold
 * and streamOn/Off.  The V4L2 subdev plumbing follows the board's proven
 * sc820acs driver; the OV13B10 controls/link/geometry follow the upstream
 * ov13b10 driver where compatible with the factory TXD table.
 *
 * Power sequence is the decoded CamX sensor powerUp/powerDown:
 *   RESET low 1ms, VIO 1ms, VDIG 1ms, VANA 1ms, VAF 1ms, RESET high 1ms,
 *   MCLK 24MHz 15ms.  MCLK starts at the stock/DT 19.2MHz and is restored
 *   after powerDown; rail voltages are restored as well.
 *
 * No EEPROM, VCM/AF or other I2C address is accessed; the only client is
 * slot0 0x36 at /soc@0/cci@ac7b000/i2c-bus@0/camera-sensor@36.  The vaf
 * supply remains on the sensor node for the separate AF/VCM branch, which
 * can attach a lens via the standard lens-focus property; this module does
 * not bind a lens.
 */
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/media-bus-format.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pinctrl/consumer.h>
#include <linux/regulator/consumer.h>
#include <linux/units.h>

#include <media/v4l2-cci.h>
#include <media/v4l2-common.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-fwnode.h>
#include <media/v4l2-subdev.h>

#include "vendor_txd_regs.h"

#define TB_REAR_SLOT_PATH "/soc@0/cci@ac7b000/i2c-bus@0/camera-sensor@36"
#define TB_REAR_I2C_ADDR 0x36

#define TB_REAR_ID_REG CCI_REG24(0x300a)
#define TB_REAR_ID16_TXD 0x0d42

#define TB_REAR_MCLK_INIT_HZ 19200000UL
#define TB_REAR_MCLK_HZ 24000000UL

#define TB_REAR_WIDTH 4208U
#define TB_REAR_HEIGHT 3120U
#define TB_REAR_HTS 4704U
#define TB_REAR_VTS 3196U
#define TB_REAR_VTS_MAX 0x7fffU
#define TB_REAR_VERTICAL_OFFSET 8U
#define TB_REAR_LANES 4U
#define TB_REAR_LINK_FREQ (560ULL * HZ_PER_MHZ)
#define TB_REAR_PIXEL_RATE (448ULL * HZ_PER_MHZ)
/* TXD mode 0 uses different crop offsets from upstream OV13B10. Stock
 * Camera2 reports BGGR, with both greens on the RAW10 anti-diagonal.
 */
#define TB_REAR_CODE MEDIA_BUS_FMT_SBGGR10_1X10

#define TB_REAR_REG_STREAM CCI_REG8(TB_TXD_STREAM_REG)
#define TB_REAR_REG_GROUP_HOLD CCI_REG8(TB_TXD_GROUP_HOLD_REG)
#define TB_REAR_REG_EXPOSURE CCI_REG24(0x3500)
#define TB_REAR_REG_ANALOG_GAIN CCI_REG16(0x3508)
#define TB_REAR_REG_VTS_H CCI_REG8(0x380e)
#define TB_REAR_REG_VTS_L CCI_REG8(0x380f)

#define TB_REAR_EXPOSURE_MIN 4
#define TB_REAR_EXPOSURE_MAX (TB_REAR_VTS - TB_REAR_VERTICAL_OFFSET)
#define TB_REAR_GAIN_MIN 0x80
#define TB_REAR_GAIN_MAX 0x07c0

#define TB_REAR_PWR_RESET_MS 1
#define TB_REAR_PWR_RAIL_MS 1
#define TB_REAR_PWR_RESET_RELEASE_MS 1
#define TB_REAR_PWR_MCLK_MS 15
#define TB_REAR_PWR_MCLK_OFF_MS 10

struct tb_rear_rail {
	const char *supply;
	int uv;
};

static const struct tb_rear_rail tb_rear_rails[] = {
	{ "dovdd", 1800000 },
	{ "dvdd",  1200000 },
	{ "avdd",  2800000 },
	{ "vaf",   2800000 },
};

struct tb_rear_main {
	struct v4l2_subdev sd;
	struct media_pad pad;
	struct regmap *regmap;
	struct clk *xclk;
	struct gpio_desc *reset;
	struct regulator *rails[ARRAY_SIZE(tb_rear_rails)];

	struct v4l2_ctrl_handler ctrls;
	struct v4l2_ctrl *link_freq;
	struct v4l2_ctrl *pixel_rate;
	struct v4l2_ctrl *vblank;
	struct v4l2_ctrl *hblank;
	struct v4l2_ctrl *exposure;
	struct v4l2_ctrl *gain;

	struct mutex lock;
	bool powered;
	bool streaming;
	bool rate_saved;
	bool clk_on;
	unsigned long prev_rate;
	int prev_uv[ARRAY_SIZE(tb_rear_rails)];
	int enabled;
};

static inline struct tb_rear_main *to_tb_rear(struct v4l2_subdev *sd)
{
	return container_of(sd, struct tb_rear_main, sd);
}

static void tb_rear_delay_ms(unsigned int ms)
{
	usleep_range(ms * USEC_PER_MSEC, ms * USEC_PER_MSEC + 250);
}

static const s64 tb_rear_link_freq_menu[] = { TB_REAR_LINK_FREQ };

static void tb_rear_restore_voltages(struct tb_rear_main *s)
{
	struct device *dev = s->sd.dev;
	int i, rc;

	for (i = 0; i < ARRAY_SIZE(tb_rear_rails); i++) {
		if (!s->rails[i] || s->prev_uv[i] <= 0 ||
		    s->prev_uv[i] == tb_rear_rails[i].uv)
			continue;
		rc = regulator_set_voltage(s->rails[i], s->prev_uv[i],
					   s->prev_uv[i]);
		if (rc)
			dev_warn(dev, "cannot restore rail %d voltage %d: %d\n",
				 i, s->prev_uv[i], rc);
	}
}

static int tb_rear_power_on(struct tb_rear_main *s)
{
	struct device *dev = s->sd.dev;
	int i, rc;

	if (s->powered)
		return 0;

	rc = pinctrl_pm_select_default_state(dev);
	if (rc)
		return rc;

	/* CamX powerUp: RESET asserted low for 1ms. */
	gpiod_set_value_cansleep(s->reset, 1);
	tb_rear_delay_ms(TB_REAR_PWR_RESET_MS);

	for (i = 0; i < ARRAY_SIZE(tb_rear_rails); i++) {
		rc = regulator_get_voltage(s->rails[i]);
		if (rc < 0) {
			dev_err(dev, "cannot read initial rail %d voltage: %d\n",
				i, rc);
			goto err_rails;
		}
		s->prev_uv[i] = rc;
		rc = regulator_set_voltage(s->rails[i], tb_rear_rails[i].uv,
					   tb_rear_rails[i].uv);
		if (rc) {
			dev_err(dev, "cannot set rail %d to %duV: %d\n",
				i, tb_rear_rails[i].uv, rc);
			goto err_rails;
		}
		rc = regulator_get_voltage(s->rails[i]);
		if (rc != tb_rear_rails[i].uv) {
			dev_err(dev, "unexpected rail %d voltage %d (want %d)\n",
				i, rc, tb_rear_rails[i].uv);
			rc = rc < 0 ? rc : -ERANGE;
			goto err_rails;
		}
		rc = regulator_enable(s->rails[i]);
		if (rc) {
			dev_err(dev, "cannot enable rail %d: %d\n", i, rc);
			goto err_rails;
		}
		s->enabled++;
		tb_rear_delay_ms(TB_REAR_PWR_RAIL_MS);
	}

	/* CamX: RESET released high for 1ms, then MCLK 24MHz for 15ms. */
	gpiod_set_value_cansleep(s->reset, 0);
	tb_rear_delay_ms(TB_REAR_PWR_RESET_RELEASE_MS);

	s->prev_rate = clk_get_rate(s->xclk);
	if (!s->prev_rate) {
		rc = -EINVAL;
		goto err_clk;
	}
	s->rate_saved = true;
	rc = clk_set_rate(s->xclk, TB_REAR_MCLK_HZ);
	if (rc) {
		dev_err(dev, "cannot set MCLK to %lu Hz: %d\n",
			TB_REAR_MCLK_HZ, rc);
		goto err_clk;
	}
	rc = clk_prepare_enable(s->xclk);
	if (rc) {
		dev_err(dev, "cannot enable MCLK: %d\n", rc);
		goto err_clk;
	}
	s->clk_on = true;
	tb_rear_delay_ms(TB_REAR_PWR_MCLK_MS);
	if (clk_get_rate(s->xclk) != TB_REAR_MCLK_HZ) {
		rc = -ERANGE;
		goto err_clk;
	}
	s->powered = true;
	return 0;

err_clk:
	{
		int err = rc;

		if (s->clk_on) {
			clk_disable_unprepare(s->xclk);
			tb_rear_delay_ms(TB_REAR_PWR_MCLK_OFF_MS);
			s->clk_on = false;
		}
		gpiod_set_value_cansleep(s->reset, 1);
		tb_rear_delay_ms(TB_REAR_PWR_RESET_MS);
		while (s->enabled > 0) {
			int idx = --s->enabled;

			rc = regulator_disable(s->rails[idx]);
			if (rc)
				dev_err(dev, "cannot disable rail %d: %d\n",
					idx, rc);
			tb_rear_delay_ms(TB_REAR_PWR_RAIL_MS);
		}
		if (s->rate_saved) {
			rc = clk_set_rate(s->xclk, s->prev_rate);
			if (rc)
				dev_err(dev, "cannot restore MCLK rate %lu: %d\n",
					s->prev_rate, rc);
			s->rate_saved = false;
		}
		tb_rear_restore_voltages(s);
		pinctrl_pm_select_sleep_state(dev);
		return err;
	}

err_rails:
	{
		int err = rc;

		while (s->enabled > 0) {
			int idx = --s->enabled;

			rc = regulator_disable(s->rails[idx]);
			if (rc)
				dev_err(dev, "cannot disable rail %d: %d\n",
					idx, rc);
			tb_rear_delay_ms(TB_REAR_PWR_RAIL_MS);
		}
		tb_rear_restore_voltages(s);
		pinctrl_pm_select_sleep_state(dev);
		return err;
	}
}

static void tb_rear_power_off(struct tb_rear_main *s)
{
	struct device *dev = s->sd.dev;
	int rc;

	if (!s->powered)
		return;

	/* CamX powerDown: MCLK off 10ms, RESET low 1ms, rails reverse 1ms. */
	if (s->clk_on) {
		clk_disable_unprepare(s->xclk);
		tb_rear_delay_ms(TB_REAR_PWR_MCLK_OFF_MS);
		s->clk_on = false;
	}
	gpiod_set_value_cansleep(s->reset, 1);
	tb_rear_delay_ms(TB_REAR_PWR_RESET_MS);
	while (s->enabled > 0) {
		int idx = --s->enabled;

		rc = regulator_disable(s->rails[idx]);
		if (rc)
			dev_err(dev, "cannot disable rail %d: %d\n", idx, rc);
		tb_rear_delay_ms(TB_REAR_PWR_RAIL_MS);
	}
	if (s->rate_saved) {
		rc = clk_set_rate(s->xclk, s->prev_rate);
		if (!rc && clk_get_rate(s->xclk) != s->prev_rate) {
			dev_err(dev, "restored MCLK rate mismatch: want %lu got %lu\n",
				s->prev_rate, clk_get_rate(s->xclk));
		} else if (rc) {
			dev_err(dev, "cannot restore MCLK rate %lu: %d\n",
				s->prev_rate, rc);
		}
		s->rate_saved = false;
	}
	tb_rear_restore_voltages(s);
	pinctrl_pm_select_sleep_state(dev);
	s->powered = false;
}

static int tb_rear_write_table(struct tb_rear_main *s,
			       const struct tb_txd_reg *regs, unsigned int n)
{
	unsigned int i;
	int ret;

	for (i = 0; i < n; i++) {
		ret = cci_write(s->regmap, CCI_REG8(regs[i].addr),
				regs[i].val, NULL);
		if (ret) {
			dev_err(s->sd.dev, "write 0x%04x failed: %d\n",
				regs[i].addr, ret);
			return ret;
		}
	}
	return 0;
}

static int tb_rear_write_vts(struct tb_rear_main *s, u32 vts)
{
	int ret;

	ret = cci_write(s->regmap, TB_REAR_REG_VTS_H, (vts >> 8) & 0xff, NULL);
	if (ret)
		return ret;
	return cci_write(s->regmap, TB_REAR_REG_VTS_L, vts & 0xff, NULL);
}

static int tb_rear_start_streaming(struct tb_rear_main *s)
{
	struct device *dev = s->sd.dev;
	int ret;

	ret = tb_rear_power_on(s);
	if (ret)
		return ret;

	ret = tb_rear_write_table(s, tb_txd_init_global, TB_TXD_INIT_COUNT);
	if (ret)
		goto err_power;
	ret = cci_write(s->regmap, TB_REAR_REG_GROUP_HOLD,
			TB_TXD_GROUP_HOLD_ON, NULL);
	if (ret)
		goto err_power;
	ret = tb_rear_write_table(s, tb_txd_mode0, TB_TXD_MODE0_COUNT);
	if (ret)
		goto err_power;
	ret = cci_write(s->regmap, TB_REAR_REG_GROUP_HOLD,
			TB_TXD_GROUP_HOLD_END, NULL);
	if (ret)
		goto err_power;
	ret = cci_write(s->regmap, TB_REAR_REG_GROUP_HOLD,
			TB_TXD_GROUP_HOLD_LAUNCH, NULL);
	if (ret)
		goto err_power;
	/* The mode table overwrites exposure, gain and frame length. Replay
	 * controls queued while idle before starting the first frame. */
	ret = __v4l2_ctrl_handler_setup(&s->ctrls);
	if (ret)
		goto err_power;
	ret = cci_write(s->regmap, TB_REAR_REG_STREAM,
			TB_TXD_STREAM_ON, NULL);
	if (ret)
		goto err_power;

	s->streaming = true;
	dev_info(dev, "rear main stream start: TXD init=%u mode=%u mclk=%lu\n",
		 TB_TXD_INIT_COUNT, TB_TXD_MODE0_COUNT, clk_get_rate(s->xclk));
	return 0;

err_power:
	tb_rear_power_off(s);
	return ret;
}

static void tb_rear_stop_streaming(struct tb_rear_main *s)
{
	int ret;

	ret = cci_write(s->regmap, TB_REAR_REG_STREAM,
			TB_TXD_STREAM_OFF, NULL);
	if (ret)
		dev_err(s->sd.dev, "failed to stop streaming: %d\n", ret);
	s->streaming = false;
	tb_rear_power_off(s);
}

static int tb_rear_s_stream(struct v4l2_subdev *sd, int enable)
{
	struct tb_rear_main *s = to_tb_rear(sd);
	int ret = 0;

	mutex_lock(&s->lock);
	if (enable && !s->streaming)
		ret = tb_rear_start_streaming(s);
	else if (!enable && s->streaming)
		tb_rear_stop_streaming(s);
	mutex_unlock(&s->lock);

	return ret;
}

static int tb_rear_set_ctrl(struct v4l2_ctrl *ctrl)
{
	struct tb_rear_main *s = container_of(ctrl->handler,
					      struct tb_rear_main, ctrls);
	s64 exposure_max;
	int ret = 0;

	switch (ctrl->id) {
	case V4L2_CID_VBLANK:
		exposure_max = TB_REAR_HEIGHT + ctrl->val -
			       TB_REAR_VERTICAL_OFFSET;
		__v4l2_ctrl_modify_range(s->exposure,
					 s->exposure->minimum, exposure_max,
					 s->exposure->step,
					 min_t(s64, s->exposure->val,
					       exposure_max));
		break;
	case V4L2_CID_EXPOSURE:
	case V4L2_CID_ANALOGUE_GAIN:
		break;
	default:
		return 0;
	}

	lockdep_assert_held(&s->lock);
	if (!s->powered)
		return 0;

	switch (ctrl->id) {
	case V4L2_CID_EXPOSURE:
		ret = cci_write(s->regmap, TB_REAR_REG_EXPOSURE,
				ctrl->val, NULL);
		break;
	case V4L2_CID_VBLANK:
		ret = tb_rear_write_vts(s, TB_REAR_HEIGHT + ctrl->val);
		break;
	case V4L2_CID_ANALOGUE_GAIN:
		ret = cci_write(s->regmap, TB_REAR_REG_ANALOG_GAIN,
				ctrl->val << 1, NULL);
		break;
	}
	return ret;
}

static const struct v4l2_ctrl_ops tb_rear_ctrl_ops = {
	.s_ctrl = tb_rear_set_ctrl,
};

static int tb_rear_enum_mbus_code(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *state,
				  struct v4l2_subdev_mbus_code_enum *code)
{
	if (code->index)
		return -EINVAL;
	code->code = TB_REAR_CODE;
	return 0;
}

static int tb_rear_enum_frame_size(struct v4l2_subdev *sd,
				   struct v4l2_subdev_state *state,
				   struct v4l2_subdev_frame_size_enum *fse)
{
	if (fse->index || fse->code != TB_REAR_CODE)
		return -EINVAL;
	fse->min_width = TB_REAR_WIDTH;
	fse->max_width = TB_REAR_WIDTH;
	fse->min_height = TB_REAR_HEIGHT;
	fse->max_height = TB_REAR_HEIGHT;
	return 0;
}

static void tb_rear_fill_format(struct v4l2_mbus_framefmt *fmt)
{
	fmt->width = TB_REAR_WIDTH;
	fmt->height = TB_REAR_HEIGHT;
	fmt->code = TB_REAR_CODE;
	fmt->field = V4L2_FIELD_NONE;
	fmt->colorspace = V4L2_COLORSPACE_RAW;
	fmt->ycbcr_enc = V4L2_MAP_YCBCR_ENC_DEFAULT(fmt->colorspace);
	fmt->quantization = V4L2_QUANTIZATION_FULL_RANGE;
	fmt->xfer_func = V4L2_XFER_FUNC_NONE;
}

static int tb_rear_init_state(struct v4l2_subdev *sd,
			      struct v4l2_subdev_state *state)
{
	struct v4l2_subdev_format fmt = {
		.which = V4L2_SUBDEV_FORMAT_TRY,
		.pad = 0,
	};
	struct v4l2_rect *crop;

	tb_rear_fill_format(&fmt.format);
	*v4l2_subdev_state_get_format(state, 0) = fmt.format;
	crop = v4l2_subdev_state_get_crop(state, 0);
	crop->left = 0;
	crop->top = 0;
	crop->width = TB_REAR_WIDTH;
	crop->height = TB_REAR_HEIGHT;
	return 0;
}

static int tb_rear_set_format(struct v4l2_subdev *sd,
			      const struct v4l2_subdev_client_info *ci,
			      struct v4l2_subdev_state *state,
			      struct v4l2_subdev_format *fmt)
{
	struct v4l2_rect *crop;

	tb_rear_fill_format(&fmt->format);
	*v4l2_subdev_state_get_format(state, 0) = fmt->format;
	crop = v4l2_subdev_state_get_crop(state, 0);
	crop->left = 0;
	crop->top = 0;
	crop->width = TB_REAR_WIDTH;
	crop->height = TB_REAR_HEIGHT;
	return 0;
}

static int tb_rear_get_selection(struct v4l2_subdev *sd,
				 const struct v4l2_subdev_client_info *ci,
				 struct v4l2_subdev_state *state,
				 struct v4l2_subdev_selection *sel)
{
	switch (sel->target) {
	case V4L2_SEL_TGT_CROP_DEFAULT:
	case V4L2_SEL_TGT_CROP:
		sel->r = *v4l2_subdev_state_get_crop(state, 0);
		break;
	case V4L2_SEL_TGT_CROP_BOUNDS:
	case V4L2_SEL_TGT_NATIVE_SIZE:
		sel->r.left = 0;
		sel->r.top = 0;
		sel->r.width = TB_REAR_WIDTH;
		sel->r.height = TB_REAR_HEIGHT;
		break;
	default:
		return -EINVAL;
	}
	return 0;
}

static int tb_rear_set_selection(struct v4l2_subdev *sd,
				 const struct v4l2_subdev_client_info *ci,
				 struct v4l2_subdev_state *state,
				 struct v4l2_subdev_selection *sel)
{
	struct v4l2_rect *crop;

	if (sel->target != V4L2_SEL_TGT_CROP)
		return -EINVAL;
	sel->r.left = 0;
	sel->r.top = 0;
	sel->r.width = TB_REAR_WIDTH;
	sel->r.height = TB_REAR_HEIGHT;
	crop = v4l2_subdev_state_get_crop(state, 0);
	*crop = sel->r;
	return 0;
}

static const struct v4l2_subdev_video_ops tb_rear_video_ops = {
	.s_stream = tb_rear_s_stream,
};

static const struct v4l2_subdev_pad_ops tb_rear_pad_ops = {
	.enum_mbus_code = tb_rear_enum_mbus_code,
	.enum_frame_size = tb_rear_enum_frame_size,
	.get_fmt = v4l2_subdev_get_fmt,
	.set_fmt = tb_rear_set_format,
	.get_selection = tb_rear_get_selection,
	.set_selection = tb_rear_set_selection,
};

static const struct v4l2_subdev_ops tb_rear_subdev_ops = {
	.video = &tb_rear_video_ops,
	.pad = &tb_rear_pad_ops,
};

static const struct v4l2_subdev_internal_ops tb_rear_internal_ops = {
	.init_state = tb_rear_init_state,
};

static const struct media_entity_operations tb_rear_entity_ops = {
	.link_validate = v4l2_subdev_link_validate,
};

static int tb_rear_parse_fwnode(struct tb_rear_main *s)
{
	struct fwnode_handle *ep;
	struct v4l2_fwnode_endpoint bus_cfg = {
		.bus_type = V4L2_MBUS_CSI2_DPHY,
	};
	bool found = false;
	unsigned int i;
	int ret;

	ep = fwnode_graph_get_endpoint_by_id(dev_fwnode(s->sd.dev), 0, 0,
					     FWNODE_GRAPH_ENDPOINT_NEXT);
	if (!ep)
		return dev_err_probe(s->sd.dev, -EINVAL, "endpoint not found\n");
	ret = v4l2_fwnode_endpoint_alloc_parse(ep, &bus_cfg);
	fwnode_handle_put(ep);
	if (ret)
		return dev_err_probe(s->sd.dev, ret,
				     "failed to parse endpoint\n");

	if (bus_cfg.bus_type != V4L2_MBUS_CSI2_DPHY ||
	    bus_cfg.bus.mipi_csi2.num_data_lanes != TB_REAR_LANES ||
	    bus_cfg.bus.mipi_csi2.clock_lane != 0) {
		ret = dev_err_probe(s->sd.dev, -EINVAL,
				    "expected 4-lane D-PHY clock lane 0\n");
		goto out_free;
	}
	for (i = 0; i < TB_REAR_LANES; i++) {
		if (bus_cfg.bus.mipi_csi2.data_lanes[i] != i + 1) {
			ret = dev_err_probe(s->sd.dev, -EINVAL,
					    "expected data-lanes 1 2 3 4\n");
			goto out_free;
		}
	}
	for (i = 0; i < bus_cfg.nr_of_link_frequencies; i++) {
		if (bus_cfg.link_frequencies[i] == TB_REAR_LINK_FREQ)
			found = true;
	}
	if (!found) {
		ret = dev_err_probe(s->sd.dev, -EINVAL,
				    "missing 560 MHz link frequency\n");
		goto out_free;
	}
	ret = 0;
out_free:
	v4l2_fwnode_endpoint_free(&bus_cfg);
	return ret;
}

static int tb_rear_init_controls(struct tb_rear_main *s)
{
	struct v4l2_fwnode_device_properties props;
	struct v4l2_ctrl_handler *hdl = &s->ctrls;
	int ret;

	v4l2_ctrl_handler_init(hdl, 8);
	hdl->lock = &s->lock;

	s->link_freq = v4l2_ctrl_new_int_menu(hdl, &tb_rear_ctrl_ops,
					      V4L2_CID_LINK_FREQ, 0, 0,
					      tb_rear_link_freq_menu);
	if (s->link_freq)
		s->link_freq->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	s->pixel_rate = v4l2_ctrl_new_std(hdl, &tb_rear_ctrl_ops,
					  V4L2_CID_PIXEL_RATE, 0,
					  TB_REAR_PIXEL_RATE, 1,
					  TB_REAR_PIXEL_RATE);
	if (s->pixel_rate)
		s->pixel_rate->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	s->hblank = v4l2_ctrl_new_std(hdl, &tb_rear_ctrl_ops,
				      V4L2_CID_HBLANK,
				      TB_REAR_HTS - TB_REAR_WIDTH,
				      TB_REAR_HTS - TB_REAR_WIDTH, 1,
				      TB_REAR_HTS - TB_REAR_WIDTH);
	if (s->hblank)
		s->hblank->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	s->vblank = v4l2_ctrl_new_std(hdl, &tb_rear_ctrl_ops,
				      V4L2_CID_VBLANK,
				      TB_REAR_VTS - TB_REAR_HEIGHT,
				      TB_REAR_VTS_MAX - TB_REAR_HEIGHT, 1,
				      TB_REAR_VTS - TB_REAR_HEIGHT);

	s->exposure = v4l2_ctrl_new_std(hdl, &tb_rear_ctrl_ops,
					V4L2_CID_EXPOSURE,
					TB_REAR_EXPOSURE_MIN,
					TB_REAR_EXPOSURE_MAX, 1,
					TB_TXD_EXPOSURE_DEFAULT);

	s->gain = v4l2_ctrl_new_std(hdl, &tb_rear_ctrl_ops,
				    V4L2_CID_ANALOGUE_GAIN,
				    TB_REAR_GAIN_MIN, TB_REAR_GAIN_MAX, 1,
				    TB_TXD_GAIN_CTRL_DEFAULT);

	ret = v4l2_fwnode_device_parse(s->sd.dev, &props);
	if (ret)
		goto err;
	ret = v4l2_ctrl_new_fwnode_properties(hdl, &tb_rear_ctrl_ops, &props);
	if (ret)
		goto err;
	if (hdl->error) {
		ret = hdl->error;
		goto err;
	}
	s->sd.ctrl_handler = hdl;
	return 0;
err:
	v4l2_ctrl_handler_free(hdl);
	return ret;
}

static int tb_rear_get_resources(struct tb_rear_main *s)
{
	struct device *dev = s->sd.dev;
	unsigned long freq;
	int i;

	s->xclk = devm_v4l2_sensor_clk_get(dev, NULL);
	if (IS_ERR(s->xclk))
		return dev_err_probe(dev, PTR_ERR(s->xclk),
				     "failed to get imaging clock\n");
	freq = clk_get_rate(s->xclk);
	if (freq != TB_REAR_MCLK_INIT_HZ)
		return dev_err_probe(dev, -EINVAL,
				     "initial MCLK %lu is not 19200000\n", freq);
	if (clk_round_rate(s->xclk, TB_REAR_MCLK_HZ) != TB_REAR_MCLK_HZ)
		return dev_err_probe(dev, -ERANGE,
				     "24 MHz MCLK rate not supported\n");

	for (i = 0; i < ARRAY_SIZE(tb_rear_rails); i++) {
		s->rails[i] = devm_regulator_get(dev, tb_rear_rails[i].supply);
		if (IS_ERR(s->rails[i]))
			return dev_err_probe(dev, PTR_ERR(s->rails[i]),
					     "failed to get rail %s\n",
					     tb_rear_rails[i].supply);
	}
	return 0;
}

static int tb_rear_identify(struct tb_rear_main *s)
{
	u64 val = 0;
	int err = 0;
	int ret;

	ret = cci_read(s->regmap, TB_REAR_ID_REG, &val, &err);
	if (ret)
		return ret;
	ret = (val & 0xffff) == TB_REAR_ID16_TXD ? 0 : -ENODEV;
	dev_info(s->sd.dev,
		 "rear main OV13B10 id24=%#llx id16=%#llx txd=%s result=%d\n",
		 val, val & 0xffff, ret ? "no" : "yes", ret);
	return ret;
}

static int tb_rear_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct tb_rear_main *s;
	struct device_node *slot;
	bool match;
	int ret;

	slot = of_find_node_by_path(TB_REAR_SLOT_PATH);
	match = slot && slot == dev->of_node;
	of_node_put(slot);
	if (!match || client->addr != TB_REAR_I2C_ADDR)
		return -ENODEV;

	s = devm_kzalloc(dev, sizeof(*s), GFP_KERNEL);
	if (!s)
		return -ENOMEM;
	s->sd.dev = dev;
	mutex_init(&s->lock);

	ret = tb_rear_parse_fwnode(s);
	if (ret)
		return ret;

	s->regmap = devm_cci_regmap_init_i2c(client, 16);
	if (IS_ERR(s->regmap))
		return dev_err_probe(dev, PTR_ERR(s->regmap),
				     "failed to init CCI regmap\n");

	ret = tb_rear_get_resources(s);
	if (ret)
		return ret;

	/* Logical 1 asserts reset (physical low) until power-on. */
	s->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(s->reset))
		return dev_err_probe(dev, PTR_ERR(s->reset),
				     "failed to get reset gpio\n");
	if (!gpiod_is_active_low(s->reset))
		return dev_err_probe(dev, -EINVAL, "reset gpio must be active low\n");

	v4l2_i2c_subdev_init(&s->sd, client, &tb_rear_subdev_ops);
	/* Keep the i2c driver name distinct from the in-tree ov13b10 driver,
	 * while exposing the entity name libcamera's OV13B10 helper expects.
	 */
	v4l2_i2c_subdev_set_name(&s->sd, client, "ov13b10", NULL);
	s->sd.internal_ops = &tb_rear_internal_ops;
	s->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	s->sd.entity.function = MEDIA_ENT_F_CAM_SENSOR;
	s->sd.entity.ops = &tb_rear_entity_ops;
	s->pad.flags = MEDIA_PAD_FL_SOURCE;
	ret = media_entity_pads_init(&s->sd.entity, 1, &s->pad);
	if (ret)
		return ret;

	ret = tb_rear_init_controls(s);
	if (ret)
		goto err_entity;

	mutex_lock(&s->lock);
	ret = tb_rear_power_on(s);
	if (!ret)
		ret = tb_rear_identify(s);
	tb_rear_power_off(s);
	mutex_unlock(&s->lock);
	if (ret) {
		dev_err_probe(dev, ret, "TXD OV13B10 identification failed\n");
		goto err_ctrls;
	}

	s->sd.state_lock = s->ctrls.lock;
	ret = v4l2_subdev_init_finalize(&s->sd);
	if (ret)
		goto err_ctrls;
	ret = v4l2_async_register_subdev_sensor(&s->sd);
	if (ret)
		goto err_subdev;

	dev_info(dev, "OV13B10 TXD capture subdev registered at 0x%02x\n",
		 client->addr);
	return 0;

err_subdev:
	v4l2_subdev_cleanup(&s->sd);
err_ctrls:
	v4l2_ctrl_handler_free(&s->ctrls);
err_entity:
	media_entity_cleanup(&s->sd.entity);
	return ret;
}

static void tb_rear_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct tb_rear_main *s = to_tb_rear(sd);

	mutex_lock(&s->lock);
	if (s->streaming)
		tb_rear_stop_streaming(s);
	else if (s->powered)
		tb_rear_power_off(s);
	mutex_unlock(&s->lock);
	v4l2_async_unregister_subdev(sd);
	v4l2_subdev_cleanup(sd);
	media_entity_cleanup(&s->sd.entity);
	v4l2_ctrl_handler_free(&s->ctrls);
	mutex_destroy(&s->lock);
}

static const struct of_device_id tb_rear_of_match[] = {
	{ .compatible = "ovti,ov13b10" },
	{ }
};
MODULE_DEVICE_TABLE(of, tb_rear_of_match);

static struct i2c_driver tb_rear_driver = {
	.driver = {
		.name = "tb522fu_rear_capture",
		.of_match_table = tb_rear_of_match,
	},
	.probe = tb_rear_probe,
	.remove = tb_rear_remove,
};
module_i2c_driver(tb_rear_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("TB522FU rear main OV13B10 TXD capture driver");

// SPDX-License-Identifier: GPL-2.0-only
/*
 * SmartSens SC820ACS 8 MP camera sensor driver (TB522FU front camera).
 *
 * The sensor register list, power sequence and mode parameters come from the
 * vendor sensormodule decode for this exact module (private bring-up data).
 * Board facts (CCI0 master 1, 0x36, MCLK1 GPIO90, RESET1 GPIO15, PM8010N
 * rails) come from the stock vendor FDT and are described in the DT.
 *
 * reset-gpios is declared GPIO_ACTIVE_LOW: logical 0 releases the sensor
 * (physical high), logical 1 asserts reset (physical low).
 */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/math64.h>
#include <linux/media-bus-format.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/property.h>
#include <linux/regulator/consumer.h>
#include <linux/units.h>

#include <media/v4l2-cci.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-fwnode.h>
#include <media/v4l2-subdev.h>

#include "sc820acs_regs.h"

#define SC820ACS_REG_CHIP_ID		CCI_REG16(0x3107)
#define SC820ACS_CHIP_ID		0xd154

#define SC820ACS_REG_STREAMING		CCI_REG8(0x0100)
#define SC820ACS_REG_STREAM_EXTRA	CCI_REG8(0x302d)
#define SC820ACS_REG_SW_RESET		CCI_REG8(0x0103)

#define SC820ACS_REG_EXP_H		CCI_REG8(0x3e00)
#define SC820ACS_REG_EXP_M		CCI_REG8(0x3e01)
#define SC820ACS_REG_EXP_L		CCI_REG8(0x3e02)
#define SC820ACS_REG_GAIN_H		CCI_REG8(0x3e08)
#define SC820ACS_REG_GAIN_L		CCI_REG8(0x3e07)
#define SC820ACS_REG_VTS_H		CCI_REG8(0x320e)
#define SC820ACS_REG_VTS_L		CCI_REG8(0x320f)

#define SC820ACS_XCLK_FREQ		(24 * HZ_PER_MHZ)
#define SC820ACS_EXPOSURE_MIN		2
#define SC820ACS_EXPOSURE_DEFAULT	2496
#define SC820ACS_EXPOSURE_OFFSET	4	/* verticalOffset from vendor mode */
#define SC820ACS_GAIN_Q4_MIN		16	/* 1.0x in Q4 */
#define SC820ACS_GAIN_Q4_MAX		256	/* 16.0x in Q4 */
#define SC820ACS_GAIN_Q4_DEFAULT	16
#define SC820ACS_VTS_MIN		2
#define SC820ACS_VTS_MAX		25000
#define SC820ACS_VTS_DEFAULT		2500

/* Power sequence delays decoded from the vendor module (ms). */
#define SC820ACS_PWR_VIO_MS		1
#define SC820ACS_PWR_VDIG_MS		1
#define SC820ACS_PWR_VANA_MS		2
#define SC820ACS_PWR_RESET_MS		5
#define SC820ACS_PWR_MCLK_MS		5
#define SC820ACS_PWR_RESUME_MS		50
#define SC820ACS_STREAM_START_MS	20

#define SC820ACS_NUM_SUPPLIES		3

struct sc820acs_mode {
	u32 width;
	u32 height;
	u32 hts;
	u32 vts_def;
	u32 vts_max;
	u8 lanes;
	u64 link_freq;
	u32 code;
};

struct sc820acs {
	struct v4l2_subdev sd;
	struct media_pad pad;
	struct regmap *regmap;
	struct clk *xclk;
	struct gpio_desc *reset;
	struct regulator *avdd;	/* VANA */
	struct regulator *dvdd;	/* VDIG */
	struct regulator *dovdd;	/* VIO */
	struct v4l2_ctrl_handler ctrls;
	struct v4l2_ctrl *link_freq;
	struct v4l2_ctrl *pixel_rate;
	struct v4l2_ctrl *vblank;
	struct v4l2_ctrl *exposure;
	struct v4l2_ctrl *gain;
	struct mutex lock;	/* protects streaming/power state */
	bool streaming;
	bool powered;
	const struct sc820acs_mode *mode;
};

static const struct sc820acs_mode sc820acs_modes[] = {
	{
		.width = 3264,
		.height = 2448,
		.hts = 3520, /* 1760 half-pixel clocks per line */
		.vts_def = 2500,
		.vts_max = SC820ACS_VTS_MAX,
		.lanes = 4,
		.link_freq = 340 * HZ_PER_MHZ,
		.code = MEDIA_BUS_FMT_SBGGR10_1X10,
	},
};

static const s64 sc820acs_link_freq_menu[] = {
	340 * HZ_PER_MHZ,
};

static inline struct sc820acs *to_sc820acs(struct v4l2_subdev *sd)
{
	return container_of(sd, struct sc820acs, sd);
}

static u64 sc820acs_pixel_rate(const struct sc820acs_mode *mode)
{
	return div_u64(mode->link_freq * 2 * mode->lanes, 10);
}

/*
 * Decoded power-up order: VIO, VDIG, VANA, release reset, MCLK.
 * Every step that can fail rolls back the steps already taken.
 */
static int sc820acs_power_on(struct sc820acs *s)
{
	int ret;

	if (s->powered)
		return 0;

	ret = regulator_enable(s->dovdd);
	if (ret)
		return ret;
	fsleep(SC820ACS_PWR_VIO_MS * USEC_PER_MSEC);

	ret = regulator_enable(s->dvdd);
	if (ret)
		goto err_vio;
	fsleep(SC820ACS_PWR_VDIG_MS * USEC_PER_MSEC);

	ret = regulator_enable(s->avdd);
	if (ret)
		goto err_vdig;
	fsleep(SC820ACS_PWR_VANA_MS * USEC_PER_MSEC);

	/* Logical 0 releases reset (physical high). */
	gpiod_set_value_cansleep(s->reset, 0);
	fsleep(SC820ACS_PWR_RESET_MS * USEC_PER_MSEC);

	ret = clk_prepare_enable(s->xclk);
	if (ret)
		goto err_reset;
	fsleep(SC820ACS_PWR_MCLK_MS * USEC_PER_MSEC);

	/* Keep the 50 ms margin used by the CCI resume fix. */
	fsleep(SC820ACS_PWR_RESUME_MS * USEC_PER_MSEC);
	s->powered = true;
	return 0;

err_reset:
	gpiod_set_value_cansleep(s->reset, 1);
	regulator_disable(s->avdd);
err_vdig:
	regulator_disable(s->dvdd);
err_vio:
	regulator_disable(s->dovdd);
	return ret;
}

static void sc820acs_power_off(struct sc820acs *s)
{
	if (!s->powered)
		return;

	/* Decoded power-down order: MCLK, assert reset, VANA, VDIG, VIO. */
	clk_disable_unprepare(s->xclk);
	fsleep(USEC_PER_MSEC);

	gpiod_set_value_cansleep(s->reset, 1);
	fsleep(USEC_PER_MSEC);

	regulator_disable(s->avdd);
	fsleep(USEC_PER_MSEC);
	regulator_disable(s->dvdd);
	fsleep(USEC_PER_MSEC);
	regulator_disable(s->dovdd);
	fsleep(USEC_PER_MSEC);

	s->powered = false;
}

static int sc820acs_write_vts(struct sc820acs *s, u32 vts)
{
	int ret;

	ret = cci_write(s->regmap, SC820ACS_REG_VTS_H, (vts >> 8) & 0xff, NULL);
	if (ret)
		return ret;
	return cci_write(s->regmap, SC820ACS_REG_VTS_L, vts & 0xff, NULL);
}

static int sc820acs_write_exposure(struct sc820acs *s, u32 exp_lines)
{
	u32 code = exp_lines * 32;	/* 20-bit code, 1/32 line units */
	int ret;

	ret = cci_write(s->regmap, SC820ACS_REG_EXP_H,
			(code >> 16) & 0x0f, NULL);
	if (ret)
		return ret;
	ret = cci_write(s->regmap, SC820ACS_REG_EXP_M,
			(code >> 8) & 0xff, NULL);
	if (ret)
		return ret;
	return cci_write(s->regmap, SC820ACS_REG_EXP_L, code & 0xff, NULL);
}

/*
 * Analogue gain in the SmartSens SC820ACS native encoding.  The V4L2 control
 * stays Q4 (16 = 1.0x, 256 = 16.0x); internally the vendor FillExposureSettings
 * path converts to a coarse tier + fractional fine byte:
 *   q10 = q4 * 64
 *   q10 < 2048  -> coarse 0x00, base 1024
 *   q10 < 4096  -> coarse 0x08, base 2048
 *   q10 < 8192  -> coarse 0x09, base 4096
 *   q10 < 16384 -> coarse 0x0b, base 8192
 *   otherwise   -> coarse 0x0f, base 16384
 *   fine = (q10 << 7) / base
 * Coarse goes to 0x3e08 and fine to 0x3e07 (the earlier 0x3e09 /
 * SC430CS table wrote invalid values and corrupted raw frames above 1x).
 */
static int sc820acs_write_gain(struct sc820acs *s, u32 q4)
{
	u32 q10, base, coarse, fine;
	int ret;

	if (q4 < SC820ACS_GAIN_Q4_MIN)
		q4 = SC820ACS_GAIN_Q4_MIN;
	if (q4 > SC820ACS_GAIN_Q4_MAX)
		q4 = SC820ACS_GAIN_Q4_MAX;

	q10 = q4 * 64;
	if (q10 < 2048) {
		coarse = 0x00;
		base = 1024;
	} else if (q10 < 4096) {
		coarse = 0x08;
		base = 2048;
	} else if (q10 < 8192) {
		coarse = 0x09;
		base = 4096;
	} else if (q10 < 16384) {
		coarse = 0x0b;
		base = 8192;
	} else {
		coarse = 0x0f;
		base = 16384;
	}
	fine = (q10 << 7) / base;
	if (fine > 0xff)
		fine = 0xff;

	ret = cci_write(s->regmap, SC820ACS_REG_GAIN_H, coarse, NULL);
	if (ret)
		return ret;
	return cci_write(s->regmap, SC820ACS_REG_GAIN_L, fine, NULL);
}

static int sc820acs_load_init_regs(struct sc820acs *s)
{
	unsigned int i;
	int ret;

	for (i = 0; i < ARRAY_SIZE(sc820acs_init_regs); i++) {
		ret = cci_write(s->regmap, sc820acs_init_regs[i].reg,
				sc820acs_init_regs[i].val, NULL);
		if (ret)
			return ret;

		if (sc820acs_init_regs[i].reg == SC820ACS_REG_SW_RESET)
			fsleep(USEC_PER_MSEC);
	}

	return 0;
}

static int sc820acs_start_streaming(struct sc820acs *s)
{
	int ret;

	ret = sc820acs_power_on(s);
	if (ret)
		return ret;

	ret = sc820acs_load_init_regs(s);
	if (ret)
		goto err_power;

	ret = sc820acs_write_vts(s, s->mode->height + READ_ONCE(s->vblank->val));
	if (ret)
		goto err_power;
	ret = sc820acs_write_exposure(s, READ_ONCE(s->exposure->val));
	if (ret)
		goto err_power;
	ret = sc820acs_write_gain(s, READ_ONCE(s->gain->val));
	if (ret)
		goto err_power;

	ret = cci_write(s->regmap, SC820ACS_REG_STREAMING, 1, NULL);
	if (ret)
		goto err_power;
	ret = cci_write(s->regmap, SC820ACS_REG_STREAM_EXTRA, 0, NULL);
	if (ret)
		goto err_power;

	fsleep(SC820ACS_STREAM_START_MS * USEC_PER_MSEC);
	s->streaming = true;
	return 0;

err_power:
	sc820acs_power_off(s);
	return ret;
}

static void sc820acs_stop_streaming(struct sc820acs *s)
{
	int ret;

	ret = cci_write(s->regmap, SC820ACS_REG_STREAMING, 0, NULL);
	if (ret)
		dev_err(s->sd.dev, "failed to stop streaming: %d\n", ret);

	sc820acs_power_off(s);
	s->streaming = false;
}

static int sc820acs_s_stream(struct v4l2_subdev *sd, int enable)
{
	struct sc820acs *s = to_sc820acs(sd);
	int ret = 0;

	mutex_lock(&s->lock);
	if (enable && !s->streaming)
		ret = sc820acs_start_streaming(s);
	else if (!enable && s->streaming)
		sc820acs_stop_streaming(s);
	mutex_unlock(&s->lock);

	return ret;
}

static int sc820acs_identify(struct sc820acs *s)
{
	u64 val;
	int ret;

	ret = cci_read(s->regmap, SC820ACS_REG_CHIP_ID, &val, NULL);
	if (ret)
		return ret;

	if (val != SC820ACS_CHIP_ID) {
		dev_err(s->sd.dev, "chip id mismatch: 0x%llx != 0x%x\n",
			val, SC820ACS_CHIP_ID);
		return -ENXIO;
	}

	return 0;
}

static int sc820acs_set_ctrl(struct v4l2_ctrl *ctrl)
{
	struct sc820acs *s = container_of(ctrl->handler, struct sc820acs, ctrls);
	s64 exposure_max;
	int ret = 0;

	switch (ctrl->id) {
	case V4L2_CID_VBLANK:
		exposure_max = s->mode->height + ctrl->val -
			       SC820ACS_EXPOSURE_OFFSET;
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

	mutex_lock(&s->lock);
	if (!s->streaming)
		goto out;

	switch (ctrl->id) {
	case V4L2_CID_EXPOSURE:
		ret = sc820acs_write_exposure(s, ctrl->val);
		break;
	case V4L2_CID_VBLANK:
		ret = sc820acs_write_vts(s, s->mode->height + ctrl->val);
		break;
	case V4L2_CID_ANALOGUE_GAIN:
		ret = sc820acs_write_gain(s, ctrl->val);
		break;
	}
out:
	mutex_unlock(&s->lock);
	return ret;
}

static const struct v4l2_ctrl_ops sc820acs_ctrl_ops = {
	.s_ctrl = sc820acs_set_ctrl,
};

static int sc820acs_enum_mbus_code(struct v4l2_subdev *sd,
				   struct v4l2_subdev_state *state,
				   struct v4l2_subdev_mbus_code_enum *code)
{
	if (code->index)
		return -EINVAL;
	code->code = sc820acs_modes[0].code;
	return 0;
}

static int sc820acs_enum_frame_size(struct v4l2_subdev *sd,
				    struct v4l2_subdev_state *state,
				    struct v4l2_subdev_frame_size_enum *fse)
{
	if (fse->index || fse->code != sc820acs_modes[0].code)
		return -EINVAL;

	fse->min_width = sc820acs_modes[0].width;
	fse->max_width = sc820acs_modes[0].width;
	fse->min_height = sc820acs_modes[0].height;
	fse->max_height = sc820acs_modes[0].height;
	return 0;
}

static void sc820acs_fill_format(struct sc820acs *s,
				 struct v4l2_mbus_framefmt *fmt)
{
	fmt->width = s->mode->width;
	fmt->height = s->mode->height;
	fmt->code = s->mode->code;
	fmt->field = V4L2_FIELD_NONE;
	fmt->colorspace = V4L2_COLORSPACE_RAW;
	fmt->ycbcr_enc = V4L2_MAP_YCBCR_ENC_DEFAULT(fmt->colorspace);
	fmt->quantization = V4L2_QUANTIZATION_FULL_RANGE;
	fmt->xfer_func = V4L2_XFER_FUNC_NONE;
}

static int sc820acs_set_format(struct v4l2_subdev *sd,
			       const struct v4l2_subdev_client_info *ci,
			       struct v4l2_subdev_state *state,
			       struct v4l2_subdev_format *fmt)
{
	struct sc820acs *s = to_sc820acs(sd);

	(void)ci;

	struct v4l2_rect *crop;

	s->mode = &sc820acs_modes[0];
	sc820acs_fill_format(s, &fmt->format);
	*v4l2_subdev_state_get_format(state, 0) = fmt->format;
	crop = v4l2_subdev_state_get_crop(state, 0);
	crop->left = 0;
	crop->top = 0;
	crop->width = s->mode->width;
	crop->height = s->mode->height;
	return 0;
}

static int sc820acs_init_state(struct v4l2_subdev *sd,
			       struct v4l2_subdev_state *state)
{
	struct sc820acs *s = to_sc820acs(sd);
	struct v4l2_subdev_format fmt = {
		.which = V4L2_SUBDEV_FORMAT_TRY,
		.pad = 0,
	};

	s->mode = &sc820acs_modes[0];
	sc820acs_fill_format(s, &fmt.format);
	*v4l2_subdev_state_get_format(state, 0) = fmt.format;
	return 0;
}

static int sc820acs_get_selection(struct v4l2_subdev *sd,
				   const struct v4l2_subdev_client_info *ci,
				   struct v4l2_subdev_state *state,
				   struct v4l2_subdev_selection *sel)
{
	struct sc820acs *s = to_sc820acs(sd);

	(void)ci;

	switch (sel->target) {
	case V4L2_SEL_TGT_CROP_DEFAULT:
	case V4L2_SEL_TGT_CROP:
		sel->r = *v4l2_subdev_state_get_crop(state, 0);
		break;
	case V4L2_SEL_TGT_CROP_BOUNDS:
	case V4L2_SEL_TGT_NATIVE_SIZE:
		sel->r.left = 0;
		sel->r.top = 0;
		sel->r.width = s->mode->width;
		sel->r.height = s->mode->height;
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static int sc820acs_set_selection(struct v4l2_subdev *sd,
				   const struct v4l2_subdev_client_info *ci,
				   struct v4l2_subdev_state *state,
				   struct v4l2_subdev_selection *sel)
{
	struct sc820acs *s = to_sc820acs(sd);
	struct v4l2_rect *crop;

	(void)ci;

	if (sel->target != V4L2_SEL_TGT_CROP)
		return -EINVAL;

	crop = v4l2_subdev_state_get_crop(state, 0);
	sel->r.left = clamp_t(s32, sel->r.left, 0,
			      (s32)s->mode->width - 1);
	sel->r.top = clamp_t(s32, sel->r.top, 0,
			     (s32)s->mode->height - 1);
	sel->r.width = min_t(u32, sel->r.width,
			     s->mode->width - sel->r.left);
	sel->r.height = min_t(u32, sel->r.height,
			      s->mode->height - sel->r.top);
	*crop = sel->r;
	return 0;
}

static const struct v4l2_subdev_video_ops sc820acs_video_ops = {
	.s_stream = sc820acs_s_stream,
};

static const struct v4l2_subdev_pad_ops sc820acs_pad_ops = {
	.enum_mbus_code = sc820acs_enum_mbus_code,
	.enum_frame_size = sc820acs_enum_frame_size,
	.get_fmt = v4l2_subdev_get_fmt,
	.set_fmt = sc820acs_set_format,
	.get_selection = sc820acs_get_selection,
	.set_selection = sc820acs_set_selection,
};

static const struct v4l2_subdev_ops sc820acs_subdev_ops = {
	.video = &sc820acs_video_ops,
	.pad = &sc820acs_pad_ops,
};

static const struct v4l2_subdev_internal_ops sc820acs_internal_ops = {
	.init_state = sc820acs_init_state,
};

static int sc820acs_parse_fwnode(struct sc820acs *s)
{
	struct fwnode_handle *ep;
	struct v4l2_fwnode_endpoint bus_cfg = {
		.bus_type = V4L2_MBUS_CSI2_DPHY,
	};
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
	    bus_cfg.bus.mipi_csi2.num_data_lanes != sc820acs_modes[0].lanes)
		ret = dev_err_probe(s->sd.dev, -EINVAL,
				    "expected %u D-PHY data lanes\n",
				    sc820acs_modes[0].lanes);

	v4l2_fwnode_endpoint_free(&bus_cfg);
	return ret;
}

static int sc820acs_init_controls(struct sc820acs *s)
{
	struct v4l2_fwnode_device_properties props;
	const struct sc820acs_mode *mode = s->mode;
	struct v4l2_ctrl_handler *hdl = &s->ctrls;
	s64 exposure_max = mode->vts_def - SC820ACS_EXPOSURE_OFFSET;
	int ret;

	v4l2_ctrl_handler_init(hdl, 8);

	s->link_freq = v4l2_ctrl_new_int_menu(hdl, &sc820acs_ctrl_ops,
					      V4L2_CID_LINK_FREQ, 0, 0,
					      sc820acs_link_freq_menu);
	if (s->link_freq)
		s->link_freq->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	s->pixel_rate = v4l2_ctrl_new_std(hdl, &sc820acs_ctrl_ops,
					  V4L2_CID_PIXEL_RATE, 0,
					  sc820acs_pixel_rate(mode), 1,
					  sc820acs_pixel_rate(mode));
	if (s->pixel_rate)
		s->pixel_rate->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	v4l2_ctrl_new_std(hdl, &sc820acs_ctrl_ops, V4L2_CID_HBLANK,
			  mode->hts - mode->width, mode->hts - mode->width,
			  1, mode->hts - mode->width);

	s->vblank = v4l2_ctrl_new_std(hdl, &sc820acs_ctrl_ops,
				      V4L2_CID_VBLANK, 0,
				      SC820ACS_VTS_MAX - mode->height, 1,
				      mode->vts_def - mode->height);

	s->gain = v4l2_ctrl_new_std(hdl, &sc820acs_ctrl_ops,
				    V4L2_CID_ANALOGUE_GAIN,
				    SC820ACS_GAIN_Q4_MIN,
				    SC820ACS_GAIN_Q4_MAX, 1,
				    SC820ACS_GAIN_Q4_DEFAULT);

	s->exposure = v4l2_ctrl_new_std(hdl, &sc820acs_ctrl_ops,
					V4L2_CID_EXPOSURE,
					SC820ACS_EXPOSURE_MIN, exposure_max, 1,
					SC820ACS_EXPOSURE_DEFAULT);

	ret = v4l2_fwnode_device_parse(s->sd.dev, &props);
	if (ret)
		goto err;

	ret = v4l2_ctrl_new_fwnode_properties(hdl, &sc820acs_ctrl_ops, &props);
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

static int sc820acs_get_supplies(struct sc820acs *s)
{
	struct device *dev = s->sd.dev;

	s->avdd = devm_regulator_get(dev, "avdd");
	if (IS_ERR(s->avdd))
		return dev_err_probe(dev, PTR_ERR(s->avdd), "failed to get avdd\n");

	s->dvdd = devm_regulator_get(dev, "dvdd");
	if (IS_ERR(s->dvdd))
		return dev_err_probe(dev, PTR_ERR(s->dvdd), "failed to get dvdd\n");

	s->dovdd = devm_regulator_get(dev, "dovdd");
	if (IS_ERR(s->dovdd))
		return dev_err_probe(dev, PTR_ERR(s->dovdd), "failed to get dovdd\n");

	return 0;
}

static int sc820acs_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct sc820acs *s;
	int ret;

	s = devm_kzalloc(dev, sizeof(*s), GFP_KERNEL);
	if (!s)
		return -ENOMEM;

	s->sd.dev = dev;
	s->mode = &sc820acs_modes[0];
	mutex_init(&s->lock);

	ret = sc820acs_parse_fwnode(s);
	if (ret)
		return ret;

	s->regmap = devm_cci_regmap_init_i2c(client, 16);
	if (IS_ERR(s->regmap))
		return dev_err_probe(dev, PTR_ERR(s->regmap),
				     "failed to init CCI regmap\n");

	s->xclk = devm_v4l2_sensor_clk_get_legacy(dev, NULL, true,
						  SC820ACS_XCLK_FREQ);
	if (IS_ERR(s->xclk))
		return dev_err_probe(dev, PTR_ERR(s->xclk),
				     "failed to get xclk\n");

	ret = sc820acs_get_supplies(s);
	if (ret)
		return ret;

	/* Assert reset (logical 1 == physical low) until power-on. */
	s->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(s->reset))
		return dev_err_probe(dev, PTR_ERR(s->reset),
				     "failed to get reset gpio\n");

	v4l2_i2c_subdev_init(&s->sd, client, &sc820acs_subdev_ops);
	s->sd.internal_ops = &sc820acs_internal_ops;
	s->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	s->sd.entity.function = MEDIA_ENT_F_CAM_SENSOR;
	s->pad.flags = MEDIA_PAD_FL_SOURCE;

	ret = media_entity_pads_init(&s->sd.entity, 1, &s->pad);
	if (ret)
		return ret;

	ret = sc820acs_init_controls(s);
	if (ret)
		goto err_entity;

	mutex_lock(&s->lock);
	ret = sc820acs_power_on(s);
	if (!ret)
		ret = sc820acs_identify(s);
	sc820acs_power_off(s);
	mutex_unlock(&s->lock);
	if (ret) {
		dev_err_probe(dev, ret, "sensor identification failed\n");
		goto err_ctrls;
	}

	s->sd.state_lock = s->ctrls.lock;
	ret = v4l2_subdev_init_finalize(&s->sd);
	if (ret)
		goto err_ctrls;

	ret = v4l2_async_register_subdev_sensor(&s->sd);
	if (ret)
		goto err_subdev;

	dev_info(dev, "SC820ACS detected at 0x%02x\n", client->addr);
	return 0;

err_subdev:
	v4l2_subdev_cleanup(&s->sd);
err_ctrls:
	v4l2_ctrl_handler_free(&s->ctrls);
err_entity:
	media_entity_cleanup(&s->sd.entity);
	return ret;
}

static void sc820acs_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct sc820acs *s = to_sc820acs(sd);

	v4l2_async_unregister_subdev(sd);
	v4l2_subdev_cleanup(sd);
	media_entity_cleanup(&s->sd.entity);
	v4l2_ctrl_handler_free(&s->ctrls);

	mutex_lock(&s->lock);
	if (s->streaming) {
		cci_write(s->regmap, SC820ACS_REG_STREAMING, 0, NULL);
		s->streaming = false;
	}
	sc820acs_power_off(s);
	mutex_unlock(&s->lock);
}

static const struct of_device_id sc820acs_of_match[] = {
	{ .compatible = "smartsens,sc820acs" },
	{}
};
MODULE_DEVICE_TABLE(of, sc820acs_of_match);

static struct i2c_driver sc820acs_i2c_driver = {
	.driver = {
		.name = "sc820acs",
		.of_match_table = sc820acs_of_match,
	},
	.probe = sc820acs_probe,
	.remove = sc820acs_remove,
};
module_i2c_driver(sc820acs_i2c_driver);

MODULE_DESCRIPTION("SmartSens SC820ACS camera sensor driver");
MODULE_LICENSE("GPL");

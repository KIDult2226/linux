// SPDX-License-Identifier: GPL-2.0
/*
 * Driver for the Giantec GT9772B voice coil motor (VCM) lens actuator.
 *
 * The register map, 10-bit DAC range and initialization sequence are taken
 * from the TB522FU stock OV13B10 sensor module (txd_ov13b10_main.bin,
 * actuatorDriver class, name "gt9772b_txd"):
 *
 *   - 8-bit I2C slave address 0x18 -> 7-bit 0x0c, FAST mode
 *   - actuatorType VCM, dataBitWidth 10
 *   - DAC write: 1-byte register address, 2-byte big-endian data at reg 0x03
 *   - init: 0x0b=0x50 (delay 1000 us), 0x02=0x02, 0x06=0x00, 0x07=0x08
 *   - power: module DOVDD (1.8 V shared with the sensor) first, then
 *     VAF enable with a 10 ms delay before the first I2C access; VAF
 *     disable with a 1 ms delay on power down, then DOVDD
 *   - initial DAC code 180; tuning region 0 (infinity) .. 400 (macro);
 *     damping delay 1000 us
 *
 * The 16-bit DAC register at 0x03 (D[9:8] in the first byte, D[7:0] in the
 * second) matches the register layout of the Giantec GT97xx family.
 *
 * The module's separate EEPROMDriverData (7-bit 0x50, 16-bit addressing,
 * 0x1840-byte read, plus OV13B10 on-sensor OTP accesses) is not consumed by
 * this lens driver; only the VCM actuator data is used here.
 */

#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/ktime.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>
#include <linux/types.h>

#include <media/v4l2-cci.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-event.h>
#include <media/v4l2-subdev.h>

#define GT9772B_NAME		"gt9772b"

/* Minimum VDD off dwell from the GT9772B datasheet (AN972, table 2). */
#define GT9772B_POWER_DOWN_DWELL_US	100000
/* Module DOVDD (1.8 V) must precede VAF; stock VIO delay is 1 ms. */
#define GT9772B_DOVDD_UP_DELAY_US	1000
/* Factory actuator powerUpSequence: VAF=1, 10 ms delay. */
#define GT9772B_POWER_UP_DELAY_US	10000
/* Factory actuator powerDownSequence: VAF=0, 1 ms delay. */
#define GT9772B_POWER_DOWN_DELAY_US	1000
/* Factory initSettings: delayUs=1000 after the first register write. */
#define GT9772B_INIT_WRITE_DELAY_US	1000
/* Factory tunedParams dampingDelayUs: 1000 us per movement step. */
#define GT9772B_DAMPING_DELAY_US	1000

/* 10-bit DAC: 0..1023. Factory initial code is 180. */
#define GT9772B_MAX_FOCUS_POS		1023
#define GT9772B_INITIAL_CODE		180
#define GT9772B_FOCUS_STEPS		1

/*
 * Register addresses from the factory actuatorDriver data.  The 10-bit DAC
 * value is written as two big-endian bytes starting at register 0x03.
 */
#define GT9772B_REG_CTRL		0x02
#define GT9772B_REG_DAC			CCI_REG16(0x03)
#define GT9772B_REG_AAC_MODE		0x06
#define GT9772B_REG_AAC_TIME		0x07
#define GT9772B_REG_SLSC		0x0b

/* Init values from the factory initSettings table. */
#define GT9772B_CTRL_AAC_EN		0x02
#define GT9772B_AAC_MODE_VAL		0x00
#define GT9772B_AAC_TIME_VAL		0x08
#define GT9772B_SLSC_VAL		0x50

/* Fine movement granularity, as used by the other Giantec VCM drivers. */
#define GT9772B_MOVE_STEPS		16

struct gt9772b {
	struct v4l2_subdev sd;
	struct v4l2_ctrl_handler ctrls;
	struct v4l2_ctrl *focus;
	struct regmap *regmap;
	struct regulator *dovdd;
	struct regulator *vaf;

	ktime_t power_off_time;
	bool powered_off;
};

static inline struct gt9772b *to_gt9772b(struct v4l2_subdev *sd)
{
	return container_of(sd, struct gt9772b, sd);
}

static int gt9772b_set_dac(struct gt9772b *gt, u32 val)
{
	return cci_write(gt->regmap, GT9772B_REG_DAC, val, NULL);
}

static int gt9772b_set_ctrl(struct v4l2_ctrl *ctrl)
{
	struct gt9772b *gt =
		container_of(ctrl->handler, struct gt9772b, ctrls);

	if (ctrl->id != V4L2_CID_FOCUS_ABSOLUTE)
		return -EINVAL;

	return gt9772b_set_dac(gt, ctrl->val);
}

static const struct v4l2_ctrl_ops gt9772b_ctrl_ops = {
	.s_ctrl = gt9772b_set_ctrl,
};

static int gt9772b_write_init(struct gt9772b *gt)
{
	int ret;

	/* Factory initSettings order, including the 1000 us delay. */
	ret = cci_write(gt->regmap, CCI_REG8(GT9772B_REG_SLSC),
			GT9772B_SLSC_VAL, NULL);
	if (ret)
		return ret;

	fsleep(GT9772B_INIT_WRITE_DELAY_US);

	ret = cci_write(gt->regmap, CCI_REG8(GT9772B_REG_CTRL),
			GT9772B_CTRL_AAC_EN, NULL);
	if (ret)
		return ret;

	ret = cci_write(gt->regmap, CCI_REG8(GT9772B_REG_AAC_MODE),
			GT9772B_AAC_MODE_VAL, NULL);
	if (ret)
		return ret;

	return cci_write(gt->regmap, CCI_REG8(GT9772B_REG_AAC_TIME),
			 GT9772B_AAC_TIME_VAL, NULL);
}

/*
 * Move the lens smoothly to @target in 16-step increments, waiting 1 ms per
 * step.  The factory damping table uses a 1000 us damping delay, which also
 * keeps mechanical ringing down on power-up/down restores.
 */
static int gt9772b_ramp_to(struct gt9772b *gt, u32 target)
{
	u32 val;
	int ret;

	for (val = target % GT9772B_MOVE_STEPS; val <= target;
	     val += GT9772B_MOVE_STEPS) {
		ret = gt9772b_set_dac(gt, val);
		if (ret)
			return ret;
		fsleep(GT9772B_DAMPING_DELAY_US);
	}

	return 0;
}

static int gt9772b_ramp_down(struct gt9772b *gt, u32 from)
{
	u32 val;
	int ret;

	for (val = round_down(from, GT9772B_MOVE_STEPS); ; val -= GT9772B_MOVE_STEPS) {
		ret = gt9772b_set_dac(gt, val);
		if (ret)
			return ret;
		fsleep(GT9772B_DAMPING_DELAY_US);
		if (val == 0)
			break;
	}

	return 0;
}

static int gt9772b_power_on(struct gt9772b *gt)
{
	s64 elapsed_us;
	int ret;

	if (gt->powered_off) {
		/* Wait out the minimum VDD off time before re-applying power. */
		elapsed_us = ktime_us_delta(ktime_get(), gt->power_off_time);
		if (elapsed_us < GT9772B_POWER_DOWN_DWELL_US)
			fsleep(GT9772B_POWER_DOWN_DWELL_US - elapsed_us);
	}

	ret = regulator_enable(gt->dovdd);
	if (ret)
		return ret;
	fsleep(GT9772B_DOVDD_UP_DELAY_US);

	ret = regulator_enable(gt->vaf);
	if (ret)
		goto err_dovdd;

	/* Factory actuator powerUpSequence: VAF=1, delay 10 ms. */
	fsleep(GT9772B_POWER_UP_DELAY_US);
	gt->powered_off = false;

	return 0;

err_dovdd:
	regulator_disable(gt->dovdd);
	return ret;
}

static int gt9772b_power_off(struct gt9772b *gt)
{
	int ret;

	ret = regulator_disable(gt->vaf);
	if (ret)
		return ret;

	/* Factory actuator powerDownSequence: VAF=0, delay 1 ms. */
	fsleep(GT9772B_POWER_DOWN_DELAY_US);

	ret = regulator_disable(gt->dovdd);
	if (ret)
		return ret;

	gt->power_off_time = ktime_get();
	gt->powered_off = true;

	return 0;
}

static int gt9772b_runtime_resume(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct gt9772b *gt = to_gt9772b(sd);
	int ret;

	ret = gt9772b_power_on(gt);
	if (ret) {
		dev_err(dev, "failed to enable supplies: %d\n", ret);
		return ret;
	}

	ret = gt9772b_write_init(gt);
	if (ret)
		goto err_power_off;

	ret = gt9772b_ramp_to(gt, gt->focus->val);
	if (ret)
		goto err_power_off;

	return 0;

err_power_off:
	gt9772b_power_off(gt);
	return ret;
}

static int gt9772b_runtime_suspend(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct gt9772b *gt = to_gt9772b(sd);
	int ret;

	ret = gt9772b_ramp_down(gt, gt->focus->val);
	if (ret)
		dev_err(dev, "failed to park the lens: %d\n", ret);

	ret = gt9772b_power_off(gt);
	if (ret)
		dev_err(dev, "failed to disable supplies: %d\n", ret);

	return 0;
}

static const struct dev_pm_ops gt9772b_pm_ops = {
	SYSTEM_SLEEP_PM_OPS(pm_runtime_force_suspend, pm_runtime_force_resume)
	RUNTIME_PM_OPS(gt9772b_runtime_suspend, gt9772b_runtime_resume, NULL)
};

static int gt9772b_open(struct v4l2_subdev *sd, struct v4l2_subdev_fh *fh)
{
	return pm_runtime_resume_and_get(sd->dev);
}

static int gt9772b_close(struct v4l2_subdev *sd, struct v4l2_subdev_fh *fh)
{
	pm_runtime_put_autosuspend(sd->dev);

	return 0;
}

static const struct v4l2_subdev_internal_ops gt9772b_internal_ops = {
	.open = gt9772b_open,
	.close = gt9772b_close,
};

static const struct v4l2_subdev_core_ops gt9772b_core_ops = {
	.log_status = v4l2_ctrl_subdev_log_status,
	.subscribe_event = v4l2_ctrl_subdev_subscribe_event,
	.unsubscribe_event = v4l2_event_subdev_unsubscribe,
};

static const struct v4l2_subdev_ops gt9772b_subdev_ops = {
	.core = &gt9772b_core_ops,
};

static int gt9772b_init_controls(struct gt9772b *gt)
{
	struct v4l2_ctrl_handler *hdl = &gt->ctrls;
	int ret;

	v4l2_ctrl_handler_init(hdl, 1);

	gt->focus = v4l2_ctrl_new_std(hdl, &gt9772b_ctrl_ops,
				      V4L2_CID_FOCUS_ABSOLUTE, 0,
				      GT9772B_MAX_FOCUS_POS,
				      GT9772B_FOCUS_STEPS,
				      GT9772B_INITIAL_CODE);
	if (!gt->focus || hdl->error) {
		ret = hdl->error ? : -ENOMEM;
		v4l2_ctrl_handler_free(hdl);
		return ret;
	}

	gt->sd.ctrl_handler = hdl;

	return 0;
}

static int gt9772b_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct gt9772b *gt;
	int ret;

	gt = devm_kzalloc(dev, sizeof(*gt), GFP_KERNEL);
	if (!gt)
		return -ENOMEM;

	gt->regmap = devm_cci_regmap_init_i2c(client, 8);
	if (IS_ERR(gt->regmap))
		return dev_err_probe(dev, PTR_ERR(gt->regmap),
				     "failed to init CCI regmap\n");

	gt->dovdd = devm_regulator_get(dev, "dovdd");
	if (IS_ERR(gt->dovdd))
		return dev_err_probe(dev, PTR_ERR(gt->dovdd),
				     "failed to get DOVDD supply\n");

	gt->vaf = devm_regulator_get(dev, "vaf");
	if (IS_ERR(gt->vaf))
		return dev_err_probe(dev, PTR_ERR(gt->vaf),
				     "failed to get VAF supply\n");

	v4l2_i2c_subdev_init(&gt->sd, client, &gt9772b_subdev_ops);

	ret = gt9772b_init_controls(gt);
	if (ret)
		return dev_err_probe(dev, ret, "failed to init controls\n");

	gt->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	gt->sd.internal_ops = &gt9772b_internal_ops;
	gt->sd.entity.function = MEDIA_ENT_F_LENS;

	ret = media_entity_pads_init(&gt->sd.entity, 0, NULL);
	if (ret)
		goto err_ctrls;

	/* Power up, run the factory init sequence and move to the initial code. */
	ret = gt9772b_runtime_resume(dev);
	if (ret) {
		dev_err_probe(dev, ret, "failed to power up and initialize\n");
		goto err_entity;
	}

	pm_runtime_set_active(dev);
	pm_runtime_get_noresume(dev);
	pm_runtime_enable(dev);

	ret = v4l2_async_register_subdev(&gt->sd);
	if (ret) {
		dev_err_probe(dev, ret, "failed to register V4L2 subdev\n");
		goto err_pm;
	}

	pm_runtime_set_autosuspend_delay(dev, 1000);
	pm_runtime_use_autosuspend(dev);
	pm_runtime_put_autosuspend(dev);

	return 0;

err_pm:
	pm_runtime_disable(dev);
	pm_runtime_put_noidle(dev);
	gt9772b_runtime_suspend(dev);
err_entity:
	media_entity_cleanup(&gt->sd.entity);
err_ctrls:
	v4l2_ctrl_handler_free(&gt->ctrls);

	return ret;
}

static void gt9772b_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct gt9772b *gt = to_gt9772b(sd);

	v4l2_async_unregister_subdev(sd);
	pm_runtime_disable(&client->dev);
	if (!pm_runtime_status_suspended(&client->dev))
		gt9772b_runtime_suspend(&client->dev);
	pm_runtime_set_suspended(&client->dev);
	media_entity_cleanup(&sd->entity);
	v4l2_ctrl_handler_free(&gt->ctrls);
}

static const struct of_device_id gt9772b_of_match[] = {
	{ .compatible = "giantec,gt9772b" },
	{ }
};
MODULE_DEVICE_TABLE(of, gt9772b_of_match);

static const struct i2c_device_id gt9772b_id_table[] = {
	{ GT9772B_NAME },
	{ }
};
MODULE_DEVICE_TABLE(i2c, gt9772b_id_table);

static struct i2c_driver gt9772b_i2c_driver = {
	.driver = {
		.name = GT9772B_NAME,
		.pm = pm_ptr(&gt9772b_pm_ops),
		.of_match_table = gt9772b_of_match,
	},
	.probe = gt9772b_probe,
	.remove = gt9772b_remove,
	.id_table = gt9772b_id_table,
};

module_i2c_driver(gt9772b_i2c_driver);

MODULE_AUTHOR("Y900 mainline bring-up");
MODULE_DESCRIPTION("Giantec GT9772B VCM lens driver");
MODULE_LICENSE("GPL");

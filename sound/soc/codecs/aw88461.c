// SPDX-License-Identifier: GPL-2.0-only
/*
 * Awinic AW88461 I2S amplifier (PID 0x2308).
 * Register layout and power sequencing follow the AWINIC PID 2308 driver.
 */
#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pm.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/reset.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>

#include "aw88395/aw88395_device.h"

/* Kept for existing Y900 modprobe options; volume protection is removed. */
static bool aw88461_monitor_enable = true;
module_param_named(monitor, aw88461_monitor_enable, bool, 0444);
MODULE_PARM_DESC(monitor, "Deprecated compatibility parameter; output is fixed at 1023");

static unsigned int continuous_iv_mask;
module_param(continuous_iv_mask, uint, 0400);
MODULE_PARM_DESC(continuous_iv_mask, "Disable PSM on selected channels for the next playback");

#define AW88461_ID		0x00
#define AW88461_SYSST		0x01
#define AW88461_SYSINTM		0x03
#define AW88461_SYSCTRL		0x04
#define AW88461_SYSCTRL2		0x05
#define AW88461_I2SCTRL1		0x06
#define AW88461_NGCTRL3		0x5e
#define AW88461_CHANNELS		6
#define AW88461_CHIP_ID		0x2308
#define AW88461_SOFT_RESET	0x55aa
#define AW88461_PWDN		BIT(0)
#define AW88461_AMPPD		BIT(1)
#define AW88461_HMUTE		BIT(8)
#define AW88461_TXEN		BIT(13)
#define AW88461_ULS_HMUTE	BIT(15)
#define AW88461_PSM_EN		BIT(14)
#define AW88461_VOLUME		GENMASK(9, 0)
#define AW88461_NOISE_GATE	BIT(0)
#define AW88461_PLL_LOCK		(BIT(4) | BIT(0))
#define AW88461_BOOST_READY	BIT(9)
#define AW88461_SWITCHING	BIT(8)
#define AW88461_FAULTS		(BIT(14) | BIT(11) | BIT(5) | BIT(3) | BIT(1))

struct aw88461 {
	struct aw_device aw_dev;
	struct reset_control *reset;
	/* Serialize DAPM power transitions and mixer/DAI register access. */
	struct mutex lock;
	struct work_struct start_work;
	unsigned int volume;
	unsigned int volume_limit;
	unsigned int profile_volume;
	unsigned int profile_txen;
	unsigned int profile_psm;
	bool enabled;
	bool running;
	bool powered;
	bool faulted;
	bool reset_deasserted;
	bool tdm;
};

static const struct regmap_config aw88461_regmap_config = {
	.reg_bits = 8,
	.val_bits = 16,
	.val_format_endian = REGMAP_ENDIAN_BIG,
	.max_register = 0x7f,
};

static void aw88461_reset(void *data)
{
	struct aw88461 *amp = data;

	if (amp->reset_deasserted) {
		reset_control_assert(amp->reset);
		amp->reset_deasserted = false;
	}
}

static int aw88461_fault(struct aw88461 *amp, int error)
{
	/* A shared reset must not reset other active amplifiers. */
	regmap_update_bits(amp->aw_dev.regmap, AW88461_SYSCTRL,
			   AW88461_HMUTE | AW88461_ULS_HMUTE |
			   AW88461_AMPPD | AW88461_PWDN | AW88461_TXEN,
			   AW88461_HMUTE | AW88461_ULS_HMUTE |
			   AW88461_AMPPD | AW88461_PWDN);
	amp->powered = false;
	amp->faulted = true;
	aw88461_reset(amp);
	return error;
}

static int aw88461_set_volume(struct aw88461 *amp, unsigned int attenuation)
{
	return regmap_update_bits(amp->aw_dev.regmap, AW88461_SYSCTRL2,
				  AW88461_VOLUME, min(attenuation, 1023U));
}

static int aw88461_fade(struct aw88461 *amp, int from, int to,
			unsigned int delay_us)
{
	int step = from < to ? 64 : -64;
	int ret;

	while (from != to) {
		ret = aw88461_set_volume(amp, from);
		if (ret)
			return ret;
		usleep_range(delay_us, delay_us + 10);
		from = step > 0 ? min(from + step, to) : max(from + step, to);
	}
	return aw88461_set_volume(amp, to);
}

static unsigned int aw88461_effective_att_for(struct aw88461 *amp,
					      unsigned int volume)
{
	unsigned int att = amp->profile_volume + 1023U - volume;

	return min(att, 1023U);
}

static unsigned int aw88461_effective_att(struct aw88461 *amp)
{
	return aw88461_effective_att_for(amp, amp->volume);
}

static int aw88461_pm_suspend(struct device *dev)
{
	struct aw88461 *amp = dev_get_drvdata(dev);

	if (!amp)
		return 0;
	disable_work_sync(&amp->start_work);
	return 0;
}

static int aw88461_pm_resume(struct device *dev)
{
	struct aw88461 *amp = dev_get_drvdata(dev);

	if (!amp)
		return 0;
	enable_work(&amp->start_work);
	return 0;
}

static SIMPLE_DEV_PM_OPS(aw88461_pm_ops, aw88461_pm_suspend,
			 aw88461_pm_resume);

static int aw88461_check_psm(struct aw88461 *amp, unsigned int expected)
{
	unsigned int value, ctl;
	int ret;

	if (amp->powered) {
		ret = regmap_read(amp->aw_dev.regmap, AW88461_SYSCTRL, &ctl);
		if (ret)
			return ret;
		if (ctl != 0x7250)
			return -EIO;
	}

	ret = regmap_read(amp->aw_dev.regmap, AW88461_SYSCTRL2, &value);
	if (ret)
		return ret;
	return (value & AW88461_PSM_EN) == expected ? 0 : -EIO;
}

static int aw88461_stop(struct aw88461 *amp)
{
	struct regmap *map = amp->aw_dev.regmap;
	int ret;

	if (!amp->powered)
		return 0;
	amp->powered = false;
	ret = regmap_update_bits(map, AW88461_SYSCTRL,
				 AW88461_ULS_HMUTE, AW88461_ULS_HMUTE);
	if (ret)
		return aw88461_fault(amp, ret);
	ret = aw88461_fade(amp, aw88461_effective_att(amp), 1023, 500);
	if (ret)
		return aw88461_fault(amp, ret);
	ret = regmap_update_bits(map, AW88461_SYSCTRL, AW88461_HMUTE, AW88461_HMUTE);
	if (ret)
		return aw88461_fault(amp, ret);
	usleep_range(10000, 10500);
	ret = regmap_update_bits(map, AW88461_SYSCTRL, AW88461_TXEN, 0);
	if (ret)
		return aw88461_fault(amp, ret);
	usleep_range(1000, 1200);
	ret = regmap_update_bits(map, AW88461_SYSCTRL,
				 AW88461_AMPPD | AW88461_PWDN,
				 AW88461_AMPPD | AW88461_PWDN);
	if (!ret)
		ret = regmap_update_bits(map, AW88461_SYSCTRL2,
					 AW88461_PSM_EN, amp->profile_psm);
	if (!ret)
		ret = aw88461_check_psm(amp, amp->profile_psm);
	return ret ? aw88461_fault(amp, ret) : 0;
}

static bool aw88461_active(struct aw88461 *amp)
{
	return READ_ONCE(amp->enabled) && READ_ONCE(amp->running);
}

static int aw88461_start(struct aw88461 *amp)
{
	struct regmap *map = amp->aw_dev.regmap;
	unsigned int status = 0, noise_gate, ready;
	unsigned int psm = amp->profile_psm;
	int ret;

	if (amp->faulted)
		return -EIO;
	if (amp->powered || !aw88461_active(amp))
		return 0;
	if (amp->aw_dev.channel < AW88461_CHANNELS &&
	    (READ_ONCE(continuous_iv_mask) & BIT(amp->aw_dev.channel)))
		psm = 0;
	ret = regmap_update_bits(map, AW88461_SYSCTRL2, AW88461_PSM_EN, psm);
	if (ret)
		goto stop;
	ret = regmap_update_bits(map, AW88461_SYSCTRL, AW88461_PWDN, 0);
	if (ret)
		goto stop;
	amp->powered = true;
	usleep_range(2000, 2200);
	ret = regmap_read_poll_timeout(map, AW88461_SYSST, status,
				       (status & AW88461_PLL_LOCK) == AW88461_PLL_LOCK ||
				       !aw88461_active(amp),
				       2000, 100000);
	if (ret) {
		dev_err(amp->aw_dev.dev, "PLL lock failed: %d, status %#x\n", ret, status);
		goto stop;
	}
	if (!aw88461_active(amp))
		return aw88461_stop(amp);
	ret = regmap_update_bits(map, AW88461_SYSCTRL, AW88461_AMPPD, 0);
	if (ret)
		goto stop;
	usleep_range(1000, 1200);
	ret = regmap_read(map, AW88461_NGCTRL3, &noise_gate);
	if (ret)
		goto stop;
	ready = AW88461_PLL_LOCK | AW88461_BOOST_READY;
	if (!(noise_gate & AW88461_NOISE_GATE))
		ready |= AW88461_SWITCHING;
	ret = regmap_read_poll_timeout(map, AW88461_SYSST, status,
				       (status & ready) == ready || !aw88461_active(amp),
				       2000, 20000);
	if (ret) {
		dev_err(amp->aw_dev.dev, "amplifier ready failed: %d, status %#x\n", ret, status);
		goto stop;
	}
	if (!aw88461_active(amp))
		return aw88461_stop(amp);
	if (status & AW88461_FAULTS) {
		ret = -EIO;
		goto stop;
	}
	ret = regmap_update_bits(map, AW88461_SYSCTRL, AW88461_TXEN,
				 amp->profile_txen);
	if (ret)
		goto stop;
	ret = regmap_update_bits(map, AW88461_SYSCTRL,
				 AW88461_HMUTE | AW88461_ULS_HMUTE, 0);
	if (ret)
		goto stop;
	ret = aw88461_fade(amp, 1023, aw88461_effective_att(amp), 100);
	if (ret)
		goto stop;
	return 0;
stop:
	return aw88461_fault(amp, ret);
}

static int aw88461_load_profile(struct aw88461 *amp)
{
	struct aw_device *aw_dev = &amp->aw_dev;
	const struct firmware *fw;
	struct aw_container *cfg;
	struct aw_sec_data_desc *regs = NULL;
	const char *name;
	unsigned int i, address, value;
	int ret;

	ret = device_property_read_string(aw_dev->dev, "firmware-name", &name);
	if (ret)
		return ret;
	ret = request_firmware(&fw, name, aw_dev->dev);
	if (ret)
		return ret;
	if (fw->size < sizeof(struct aw_cfg_hdr)) {
		ret = -EINVAL;
		goto release;
	}
	if (fw->size > INT_MAX) {
		ret = -EFBIG;
		goto release;
	}
	cfg = devm_kzalloc(aw_dev->dev, struct_size(cfg, data, fw->size), GFP_KERNEL);
	if (!cfg) {
		ret = -ENOMEM;
		goto release;
	}
	cfg->len = fw->size;
	memcpy(cfg->data, fw->data, fw->size);
	ret = aw88395_dev_load_acf_check(aw_dev, cfg);
	if (ret)
		goto release;
	ret = aw88395_dev_cfg_load(aw_dev, cfg);
	if (ret)
		goto release;
	for (i = 0; i < aw_dev->prof_info.count; i++) {
		struct aw_prof_desc *profile = &aw_dev->prof_info.prof_desc[i];

		if (profile->id == AW88395_PROFILE_MUSIC) {
			regs = &profile->sec_desc[AW88395_DATA_TYPE_REG];
			break;
		}
	}
	ret = -EINVAL;
	if (!regs || !regs->len || regs->len % 4)
		goto release;
	/* Validate the entire section before writing any of its registers. */
	for (i = 0; i < regs->len; i += 4) {
		address = get_unaligned_le16(regs->data + i);
		value = get_unaligned_le16(regs->data + i + 2);
		if (address == 0xff && !value)
			continue;
		if (!((address >= 3 && address <= 0x1f) ||
		      (address >= 0x30 && address <= 0x38) ||
		      (address >= 0x3a && address <= 0x3f) ||
		      (address >= 0x50 && address <= 0x6d)))
			goto release;
	}
	ret = regmap_write(aw_dev->regmap, AW88461_ID, AW88461_SOFT_RESET);
	if (ret)
		goto release;
	usleep_range(1000, 1200);
	for (i = 0; i < regs->len; i += 4) {
		address = get_unaligned_le16(regs->data + i);
		value = get_unaligned_le16(regs->data + i + 2);
		/* PID 2308 has no software VCALB register; ff is its sentinel. */
		if (address == 0xff)
			continue;
		if (address == AW88461_SYSINTM)
			value = 0xffff;
		if (address == AW88461_SYSCTRL) {
			amp->profile_txen = value & AW88461_TXEN;
			value |= AW88461_PWDN | AW88461_AMPPD |
				 AW88461_HMUTE | AW88461_ULS_HMUTE;
			value &= ~AW88461_TXEN;
		}
		if (address == AW88461_SYSCTRL2) {
			amp->profile_volume = value & AW88461_VOLUME;
			amp->profile_psm = value & AW88461_PSM_EN;
			value |= AW88461_VOLUME;
		}
		ret = regmap_write(aw_dev->regmap, address, value);
		if (ret)
			goto release;
	}
release:
	release_firmware(fw);
	return ret;
}

static int aw88461_hw_params(struct snd_pcm_substream *substream,
			     struct snd_pcm_hw_params *params, struct snd_soc_dai *dai)
{
	struct aw88461 *amp = snd_soc_component_get_drvdata(dai->component);
	unsigned int frame, width;
	int ret;

	if (params_rate(params) != 48000)
		return -EINVAL;
	guard(mutex)(&amp->lock);
	if (amp->tdm) {
		/* The board ACF owns the TDM mode and this amplifier's slot. */
		if (params_channels(params) != 8 || params_width(params) != 32 ||
		    params_physical_width(params) != 32)
			return -EINVAL;
		return amp->faulted ? -EIO : 0;
	}
	if (params_channels(params) != 2)
		return -EINVAL;
	switch (params_width(params)) {
	case 16:
		width = 0;
		break;
	case 24:
		width = 2;
		break;
	case 32:
		width = 3;
		break;
	default:
		return -EINVAL;
	}
	frame = params_physical_width(params) == 16 ? 0 : 2;
	if (amp->faulted)
		return -EIO;
	ret = regmap_update_bits(amp->aw_dev.regmap, AW88461_I2SCTRL1,
				 GENMASK(9, 0), FIELD_PREP(GENMASK(7, 6), width) |
				 FIELD_PREP(GENMASK(5, 4), frame) | 8);
	return ret ? aw88461_fault(amp, ret) : 0;
}

static int aw88461_set_fmt(struct snd_soc_dai *dai, unsigned int fmt)
{
	unsigned int format = fmt & SND_SOC_DAIFMT_FORMAT_MASK;

	if ((format != SND_SOC_DAIFMT_I2S && format != SND_SOC_DAIFMT_DSP_B) ||
	    (fmt & SND_SOC_DAIFMT_INV_MASK) != SND_SOC_DAIFMT_NB_NF ||
	    (fmt & SND_SOC_DAIFMT_CLOCK_PROVIDER_MASK) != SND_SOC_DAIFMT_BC_FC)
		return -EINVAL;
	return 0;
}

static int aw88461_set_tdm_slot(struct snd_soc_dai *dai, unsigned int tx_mask,
				unsigned int rx_mask, int slots, int slot_width)
{
	struct aw88461 *amp = snd_soc_component_get_drvdata(dai->component);

	/* Stock AW88461 profiles select one of the eight 32-bit receive slots. */
	if (tx_mask || rx_mask != 0xff || slots != 8 || slot_width != 32)
		return -EINVAL;
	guard(mutex)(&amp->lock);
	if (amp->faulted)
		return -EBUSY;
	/*
	 * Playback and read-only VI capture are separate backend links sharing
	 * this codec DAI.  The second identical TDM configuration must succeed
	 * while playback owns the amplifier; it changes no hardware state.
	 */
	if (amp->powered && !amp->tdm)
		return -EBUSY;
	amp->tdm = true;
	return 0;
}

static int aw88461_trigger(struct snd_pcm_substream *substream, int cmd,
			   struct snd_soc_dai *dai)
{
	struct aw88461 *amp = snd_soc_component_get_drvdata(dai->component);

	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
	case SNDRV_PCM_TRIGGER_RESUME:
	case SNDRV_PCM_TRIGGER_PAUSE_RELEASE:
		WRITE_ONCE(amp->running, true);
		break;
	case SNDRV_PCM_TRIGGER_STOP:
	case SNDRV_PCM_TRIGGER_SUSPEND:
	case SNDRV_PCM_TRIGGER_PAUSE_PUSH:
		WRITE_ONCE(amp->running, false);
		break;
	default:
		return -EINVAL;
	}
	/* Trigger may be atomic; all I2C and power sequencing runs in work. */
	schedule_work(&amp->start_work);
	return 0;
}

static const struct snd_soc_dai_ops aw88461_dai_ops = {
	.hw_params = aw88461_hw_params,
	.set_fmt = aw88461_set_fmt,
	.set_tdm_slot = aw88461_set_tdm_slot,
	.trigger = aw88461_trigger,
};

static struct snd_soc_dai_driver aw88461_dai = {
	.name = "aw88461-aif",
	.playback = {
		.stream_name = "Playback",
		.channels_min = 2,
		.channels_max = 8,
		.rates = SNDRV_PCM_RATE_48000,
		.formats = SNDRV_PCM_FMTBIT_S16_LE | SNDRV_PCM_FMTBIT_S24_LE |
			   SNDRV_PCM_FMTBIT_S32_LE,
	},
	.ops = &aw88461_dai_ops,
};

static int aw88461_volume_info(struct snd_kcontrol *kcontrol,
			       struct snd_ctl_elem_info *info)
{
	struct snd_soc_component *component = snd_kcontrol_chip(kcontrol);
	struct aw88461 *amp = snd_soc_component_get_drvdata(component);

	info->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	info->count = 1;
	info->value.integer.min = 0;
	info->value.integer.max = amp->volume_limit;
	return 0;
}

static int aw88461_volume_get(struct snd_kcontrol *kcontrol,
			      struct snd_ctl_elem_value *value)
{
	struct snd_soc_component *component = snd_kcontrol_chip(kcontrol);
	struct aw88461 *amp = snd_soc_component_get_drvdata(component);

	guard(mutex)(&amp->lock);
	value->value.integer.value[0] = amp->volume;
	return 0;
}

static int aw88461_volume_put(struct snd_kcontrol *kcontrol,
			      struct snd_ctl_elem_value *value)
{
	struct snd_soc_component *component = snd_kcontrol_chip(kcontrol);
	struct aw88461 *amp = snd_soc_component_get_drvdata(component);
	long volume = value->value.integer.value[0];
	int ret;

	if (volume < 0 || volume > amp->volume_limit)
		return -EINVAL;
	guard(mutex)(&amp->lock);
	if (amp->volume == volume)
		return READ_ONCE(amp->faulted) ? -EIO : 0;
	if (amp->faulted)
		return -EIO;
	amp->volume = volume;
	if (amp->powered) {
		ret = aw88461_set_volume(amp, aw88461_effective_att(amp));
		if (ret)
			return aw88461_fault(amp, ret);
	}
	return 1;
}

static const struct snd_kcontrol_new aw88461_controls[] = {
	{
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Playback Volume",
		.info = aw88461_volume_info,
		.get = aw88461_volume_get,
		.put = aw88461_volume_put,
	},
};

static int aw88461_event(struct snd_soc_dapm_widget *w,
			 struct snd_kcontrol *kcontrol, int event)
{
	struct snd_soc_component *component = snd_soc_dapm_to_component(w->dapm);
	struct aw88461 *amp = snd_soc_component_get_drvdata(component);

	if (event == SND_SOC_DAPM_POST_PMU) {
		/* The I2S source may not start its clocks until PCM trigger. */
		WRITE_ONCE(amp->enabled, true);
		schedule_work(&amp->start_work);
		return 0;
	}
	WRITE_ONCE(amp->enabled, false);
	cancel_work_sync(&amp->start_work);
	guard(mutex)(&amp->lock);
	return aw88461_stop(amp);
}

static void aw88461_start_work(struct work_struct *work)
{
	struct aw88461 *amp = container_of(work, struct aw88461, start_work);
	int ret;

	guard(mutex)(&amp->lock);
	ret = aw88461_active(amp) ? aw88461_start(amp) : aw88461_stop(amp);
	if (ret)
		dev_err(amp->aw_dev.dev, "amplifier power transition failed: %d\n", ret);
}

static void aw88461_cancel_work(void *data)
{
	struct aw88461 *amp = data;

	WRITE_ONCE(amp->enabled, false);
	disable_work_sync(&amp->start_work);
}

static const struct snd_soc_dapm_widget aw88461_widgets[] = {
	SND_SOC_DAPM_AIF_IN("AIFIN", "Playback", 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_PGA_E("Amplifier", SND_SOC_NOPM, 0, 0, NULL, 0,
			   aw88461_event, SND_SOC_DAPM_POST_PMU | SND_SOC_DAPM_PRE_PMD),
	SND_SOC_DAPM_OUTPUT("OUT"),
};

static const struct snd_soc_dapm_route aw88461_routes[] = {
	{ "Amplifier", NULL, "AIFIN" },
	{ "OUT", NULL, "Amplifier" },
};

static const struct snd_soc_component_driver aw88461_component = {
	.controls = aw88461_controls,
	.num_controls = ARRAY_SIZE(aw88461_controls),
	.dapm_widgets = aw88461_widgets,
	.num_dapm_widgets = ARRAY_SIZE(aw88461_widgets),
	.dapm_routes = aw88461_routes,
	.num_dapm_routes = ARRAY_SIZE(aw88461_routes),
};

static int aw88461_probe(struct i2c_client *client)
{
	struct aw88461 *amp;
	unsigned int id;
	int ret;

	amp = devm_kzalloc(&client->dev, sizeof(*amp), GFP_KERNEL);
	if (!amp)
		return -ENOMEM;
	amp->aw_dev.dev = &client->dev;
	amp->aw_dev.i2c = client;
	amp->aw_dev.chip_id = AW88461_CHIP_ID;
	amp->aw_dev.prof_info.prof_type = AW88395_DEV_NONE_TYPE_ID;
	amp->volume_limit = 1023;
	ret = device_property_read_u32(&client->dev, "awinic,maximum-volume",
				      &amp->volume_limit);
	if ((ret && device_property_present(&client->dev, "awinic,maximum-volume")) ||
	    amp->volume_limit != 1023)
		return -EINVAL;
	amp->volume = amp->volume_limit;
	ret = device_property_read_u32(&client->dev, "awinic,audio-channel", &amp->aw_dev.channel);
	if (ret && device_property_present(&client->dev, "awinic,audio-channel"))
		return ret;
	if (amp->aw_dev.channel >= AW88461_CHANNELS)
		return -EINVAL;
	mutex_init(&amp->lock);
	INIT_WORK(&amp->start_work, aw88461_start_work);
	i2c_set_clientdata(client, amp);
	amp->aw_dev.regmap = devm_regmap_init_i2c(client, &aw88461_regmap_config);
	if (IS_ERR(amp->aw_dev.regmap))
		return PTR_ERR(amp->aw_dev.regmap);
	amp->reset = devm_reset_control_get_shared(&client->dev, NULL);
	if (IS_ERR(amp->reset))
		return dev_err_probe(&client->dev, PTR_ERR(amp->reset), "shared reset unavailable\n");
	/* The GPIO reset controller initially holds the line asserted. Only the
	 * first consumer's deassert changes it; later consumers cannot pulse it.
	 */
	usleep_range(1000, 1200);
	ret = reset_control_deassert(amp->reset);
	if (ret)
		return ret;
	amp->reset_deasserted = true;
	ret = devm_add_action_or_reset(&client->dev, aw88461_reset, amp);
	if (ret)
		return ret;
	usleep_range(2000, 2500);
	ret = regmap_read(amp->aw_dev.regmap, AW88461_ID, &id);
	if (ret)
		return ret;
	if (id != AW88461_CHIP_ID)
		return dev_err_probe(&client->dev, -ENODEV, "unexpected chip ID %#x\n", id);
	ret = aw88461_load_profile(amp);
	if (ret)
		return dev_err_probe(&client->dev, ret, "amplifier profile load failed\n");
	ret = devm_add_action_or_reset(&client->dev, aw88461_cancel_work, amp);
	if (ret)
		return ret;
	return devm_snd_soc_register_component(&client->dev, &aw88461_component,
					       &aw88461_dai, 1);
}

static void aw88461_shutdown(struct i2c_client *client)
{
	struct aw88461 *amp = i2c_get_clientdata(client);

	aw88461_cancel_work(amp);
	guard(mutex)(&amp->lock);
	aw88461_stop(amp);
	aw88461_reset(amp);
}

static const struct of_device_id aw88461_of_match[] = {
	{ .compatible = "awinic,aw88461" },
	{ }
};
MODULE_DEVICE_TABLE(of, aw88461_of_match);

static struct i2c_driver aw88461_driver = {
	.driver = {
		.name = "aw88461",
		.of_match_table = aw88461_of_match,
		.pm = &aw88461_pm_ops,
	},
	.probe = aw88461_probe,
	.shutdown = aw88461_shutdown,
};
module_i2c_driver(aw88461_driver);

MODULE_DESCRIPTION("Awinic AW88461 I2S amplifier driver");
MODULE_LICENSE("GPL");

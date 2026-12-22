// SPDX-License-Identifier: GPL-2.0-only
/*
 * snd-soc-ak4626a.c -- AKM AK4626A codec driver (Sonos ZP120)
 *
 * The ZP120's audio codec is an AKM AK4626AVQ: 2-channel ADC plus
 * 6-channel DAC in a 44-pin LQFP. It is not a PWM controller; its analog
 * outputs feed the Tripath TC2001 Class-T stage through the amplifier
 * board.
 *
 * This driver follows AKM datasheet MS0397-E-01:
 *   - control port is I2C at 00100 CAD1 CAD0 (0x10..0x13), standard mode;
 *   - the part is a slave receiver only and has NO read command, so all
 *     register access here is write-only;
 *   - PDN (active low) resets the registers; writes are invalid while it
 *     is low, so PDN is released before the first register write;
 *   - the part stays in power-down until MCLK and LRCK are supplied, and
 *     must be held in PDN when clocks stop.
 *
 * The stock submodel-3 reset/TDM sequence is used with SMUTE retained:
 * RSTN=0, Control1=TDM256|SMUTE, Control2=0, RSTN=1.
 *
 * Register reads for ASoC mute and mixer controls are served by the
 * software cache only. No I2C read transaction is supported by the part.
 */

#include <linux/module.h>
#include <linux/i2c.h>
#include <linux/of.h>
#include <linux/regmap.h>
#include <linux/gpio/consumer.h>
#include <linux/delay.h>
#include <linux/mutex.h>
#include <sound/core.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>
#include <sound/tlv.h>

#include "snd-soc-ak4626a.h"

struct ak4626a_priv {
	struct regmap *regmap;
	struct gpio_desc *pdn;
	bool pdga_ready;
	struct mutex mute_lock;
	bool user_mute;
	bool stream_mute;
};

/* Reset values from MS0397-E-01, register definitions (pages 32-35).
 * Seed every valid register so a cache read never needs the bus. */
static const struct reg_default ak4626a_reg_defaults[] = {
	{ AK4626A_REG_CONTROL1,    AK4626A_CONTROL1_RESET },
	{ AK4626A_REG_CONTROL2,    0x00 },
	{ AK4626A_REG_LOUT1,       0x00 },
	{ AK4626A_REG_ROUT1,       0x00 },
	{ AK4626A_REG_LOUT2,       0x00 },
	{ AK4626A_REG_ROUT2,       0x00 },
	{ AK4626A_REG_LOUT3,       0x00 },
	{ AK4626A_REG_ROUT3,       0x00 },
	{ AK4626A_REG_DEEMPH,      0x15 },
	{ AK4626A_REG_ATT_RESET,   0x01 },
	{ AK4626A_REG_ZERO_DETECT, 0x3f },
};

static bool ak4626a_readable_reg(struct device *dev, unsigned int reg)
{
	/* _regmap_read() checks the cache first. Reject any attempt to
	 * fall through to hardware, including cache-bypass reads. */
	return false;
}

static const struct regmap_config ak4626a_regmap = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = AK4626A_REG_MAX,
	.readable_reg = ak4626a_readable_reg,
	.cache_type = REGCACHE_FLAT,
	.reg_defaults = ak4626a_reg_defaults,
	.num_reg_defaults = ARRAY_SIZE(ak4626a_reg_defaults),
};

static void ak4626a_power_down(struct ak4626a_priv *priv)
{
	regcache_cache_only(priv->regmap, true);
	if (priv->pdn) {
		gpiod_set_value_cansleep(priv->pdn, 0);
		/* PDN resets hardware, not our cache. Restore cached settings
		 * on the next component bind, before normal operation. */
		regcache_mark_dirty(priv->regmap);
	}
}

/* 0 dB at value 0, -0.5 dB per step down to -63 dB, mute at 0x7f. */
/* 0.5 dB per step from -63 dB: stays true when the range is capped. */
static const DECLARE_TLV_DB_SCALE(ak4626a_att_tlv, -6300, 50, 0);

/*
 * Set SMUTE on the bus even when the cache already agrees. regmap updates its
 * cache before the bus write and keeps that value if the write fails, so an
 * ordinary update after a NAK would see "no change" and skip the bus, leaving
 * the part unmuted while the mixer and LED say muted. Callers hold mute_lock.
 */
static int ak4626a_apply_mute(struct ak4626a_priv *priv, bool mute)
{
	return regmap_write_bits(priv->regmap, AK4626A_REG_CONTROL1,
				 AK4626A_SMUTE, mute ? AK4626A_SMUTE : 0);
}

/* The mixer reports user intent, not temporary stream-level muting. */
static int ak4626a_user_mute_get(struct snd_kcontrol *kcontrol,
				struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *component = snd_soc_kcontrol_component(kcontrol);
	struct ak4626a_priv *priv = snd_soc_component_get_drvdata(component);

	mutex_lock(&priv->mute_lock);
	/* ALSA playback switches read 1 when audio is enabled. */
	ucontrol->value.integer.value[0] = !priv->user_mute;
	mutex_unlock(&priv->mute_lock);
	return 0;
}

static int ak4626a_user_mute_put(struct snd_kcontrol *kcontrol,
				struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *component = snd_soc_kcontrol_component(kcontrol);
	struct ak4626a_priv *priv = snd_soc_component_get_drvdata(component);
	long value = ucontrol->value.integer.value[0];
	bool changed, user_mute;
	int ret;

	if (value != 0 && value != 1)
		return -EINVAL;
	user_mute = !value;
	mutex_lock(&priv->mute_lock);
	changed = priv->user_mute != user_mute;
	ret = ak4626a_apply_mute(priv, user_mute || priv->stream_mute);
	if (!ret)
		priv->user_mute = user_mute;
	mutex_unlock(&priv->mute_lock);
	return ret ? ret : changed;
}

/*
 * Six DAC channels share the same attenuator semantics. DAC1 drives both
 * speaker pairs, so it is "Speaker"; its switch is the codec's soft mute,
 * which silences all three DACs but only DAC1 carries audio. Volume and
 * switch share one name so mixers that mute through the volume's element
 * (snapclient's hardware mixer) find the switch. What DAC2 and DAC3 feed is
 * still open (stock-subwoofer-path.md), so they keep the codec's names.
 */
static const struct snd_kcontrol_new ak4626a_controls[] = {
	SOC_DOUBLE_R_TLV("Speaker Playback Volume", AK4626A_REG_LOUT1,
			 AK4626A_REG_ROUT1, 0, AK4626A_ATT_MAX, 1,
			 ak4626a_att_tlv),
	SOC_DOUBLE_R_TLV("OUT2 Playback Volume", AK4626A_REG_LOUT2,
			 AK4626A_REG_ROUT2, 0, AK4626A_ATT_MAX, 1,
			 ak4626a_att_tlv),
	SOC_DOUBLE_R_TLV("OUT3 Playback Volume", AK4626A_REG_LOUT3,
			 AK4626A_REG_ROUT3, 0, AK4626A_ATT_MAX, 1,
			 ak4626a_att_tlv),
	/* Playback switch on means unmuted, as expected by alsamixer. */
	SOC_SINGLE_EXT("Speaker Playback Switch", AK4626A_REG_CONTROL1, 0, 1, 0,
		       ak4626a_user_mute_get, ak4626a_user_mute_put),
};

static int ak4626a_write_seq(struct ak4626a_priv *priv)
{
	static const struct reg_sequence init[] = {
		/* Stock submodel 3, audiodev.o i2c_device_init */
		{ AK4626A_REG_ATT_RESET, 0x00 },		/* RSTN = 0 */
		{ AK4626A_REG_CONTROL1, AK4626A_CONTROL1_TDM256 | AK4626A_SMUTE },
		{ AK4626A_REG_CONTROL2, 0x00 },
		{ AK4626A_REG_ATT_RESET, AK4626A_RSTN },	/* RSTN = 1 */
		/*
		 * Not stock: start every output at -30 dB rather than the
		 * reset default of 0 dB (full scale is about 32 V peak at the
		 * speaker terminals). Whatever sets the volume later
		 * (snapclient, a saved setting) takes over; no ceiling.
		 */
		{ AK4626A_REG_LOUT1, AK4626A_ATT_BOOT },
		{ AK4626A_REG_ROUT1, AK4626A_ATT_BOOT },
		{ AK4626A_REG_LOUT2, AK4626A_ATT_BOOT },
		{ AK4626A_REG_ROUT2, AK4626A_ATT_BOOT },
		{ AK4626A_REG_LOUT3, AK4626A_ATT_BOOT },
		{ AK4626A_REG_ROUT3, AK4626A_ATT_BOOT },
	};

	return regmap_multi_reg_write(priv->regmap, init, ARRAY_SIZE(init));
}

static int ak4626a_component_probe(struct snd_soc_component *component)
{
	struct ak4626a_priv *priv = snd_soc_component_get_drvdata(component);
	int ret;

	/* A component (re)bind has no active stream. Seed mute into the cache
	 * before syncing it, so restore cannot transiently write unmuted state. */
	mutex_lock(&priv->mute_lock);
	priv->stream_mute = true;
	regcache_cache_only(priv->regmap, true);
	ret = regmap_update_bits(priv->regmap, AK4626A_REG_CONTROL1,
				AK4626A_SMUTE, AK4626A_SMUTE);
	mutex_unlock(&priv->mute_lock);
	if (ret < 0)
		return ret;

	/* PDN must be released before any register write is valid. */
	if (priv->pdn) {
		gpiod_set_value_cansleep(priv->pdn, 1);
		msleep(10);
	}

	regcache_cache_only(priv->regmap, false);
	ret = regcache_sync(priv->regmap);
	if (ret) {
		dev_err(component->dev, "cache restore failed: %d\n", ret);
		ak4626a_power_down(priv);
		return ret;
	}

	ret = ak4626a_write_seq(priv);
	if (ret) {
		dev_err(component->dev, "init write failed: %d\n", ret);
		ak4626a_power_down(priv);
		return ret;
	}
	/* The reset sequence overwrites CONTROL1; restore the effective mute. */
	mutex_lock(&priv->mute_lock);
	ret = ak4626a_apply_mute(priv, priv->user_mute || priv->stream_mute);
	mutex_unlock(&priv->mute_lock);
	if (ret) {
		dev_err(component->dev, "mute restore failed: %d\n", ret);
		ak4626a_power_down(priv);
		return ret;
	}

	dev_info(component->dev,
		 "AK4626A initialised (TDM256, RSTN released, write-only cache)\n");
	return 0;
}

static void ak4626a_component_remove(struct snd_soc_component *component)
{
	struct ak4626a_priv *priv = snd_soc_component_get_drvdata(component);

	/* Mute all outputs and put the part back into power-down. */
	regmap_write(priv->regmap, AK4626A_REG_CONTROL1,
		     AK4626A_CONTROL1_TDM256 | AK4626A_SMUTE);
	ak4626a_power_down(priv);
}

static int ak4626a_set_fmt(struct snd_soc_dai *dai, unsigned int fmt)
{
	switch (fmt & SND_SOC_DAIFMT_FORMAT_MASK) {
	case SND_SOC_DAIFMT_DSP_A:	/* TDM256 */
	case SND_SOC_DAIFMT_I2S:
		break;
	default:
		return -EINVAL;
	}

	if ((fmt & SND_SOC_DAIFMT_CLOCK_PROVIDER_MASK) !=
	    SND_SOC_DAIFMT_CBC_CFC)
		return -EINVAL;

	return 0;
}

static int ak4626a_hw_params(struct snd_pcm_substream *substream,
			     struct snd_pcm_hw_params *params,
			     struct snd_soc_dai *dai)
{
	/*
	 * TDM256 normal-speed mode, BICK = 256fs, on the board's fixed clock:
	 * an 11.2896 MHz crystal, so 44.1 kHz (measured 44,099 Hz at the default clock trim).
	 * Stock's register setup is unchanged.
	 */
	if (params_rate(params) != 44100)
		return -EINVAL;
	if (params_width(params) != 24 && params_width(params) != 32)
		return -EINVAL;

	return 0;
}

static int ak4626a_mute_stream(struct snd_soc_dai *dai, int mute, int direction)
{
	struct snd_soc_component *component = dai->component;
	struct ak4626a_priv *priv = snd_soc_component_get_drvdata(component);
	int ret;

	mutex_lock(&priv->mute_lock);
	ret = ak4626a_apply_mute(priv, mute || priv->user_mute);
	if (!ret)
		priv->stream_mute = !!mute;
	mutex_unlock(&priv->mute_lock);
	/* ASoC ignores this return value, so make a failure visible here. */
	if (ret)
		dev_err_ratelimited(component->dev, "%s failed: %d\n",
				    mute ? "mute" : "unmute", ret);
	return ret;
}

static const struct snd_soc_dai_ops ak4626a_dai_ops = {
	.set_fmt	= ak4626a_set_fmt,
	.hw_params	= ak4626a_hw_params,
	.mute_stream	= ak4626a_mute_stream,
	.no_capture_mute = 1,
};

static struct snd_soc_dai_driver ak4626a_dai = {
	.name = "ak4626a-hifi",
	.playback = {
		.stream_name	= "Playback",
		.channels_min	= 2,
		.channels_max	= 6,
		.rates		= SNDRV_PCM_RATE_44100,
		.formats	= SNDRV_PCM_FMTBIT_S24_LE |
				  SNDRV_PCM_FMTBIT_S32_LE |
				  SNDRV_PCM_FMTBIT_S32_BE,	/* the DAI's */
	},
	.ops = &ak4626a_dai_ops,
};

static const struct snd_soc_component_driver ak4626a_component = {
	.probe			= ak4626a_component_probe,
	.remove			= ak4626a_component_remove,
	.controls		= ak4626a_controls,
	.num_controls		= ARRAY_SIZE(ak4626a_controls),
	.endianness		= 1,
};

/* I2C is a slave receiver only: no reads, no chip-ID register exists. */
static int ak4626a_i2c_probe(struct i2c_client *client)
{
	struct ak4626a_priv *priv;
	int ret;

	if (client->addr < 0x10 || client->addr > 0x13)
		return dev_err_probe(&client->dev, -ENODEV,
				     "not an AK4626A address\n");

	priv = devm_kzalloc(&client->dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;
	mutex_init(&priv->mute_lock);
	/* No stream has requested unmute at probe. Mixer writes must not
	 * release this independent stream-level mute. */
	priv->stream_mute = true;

	priv->regmap = devm_regmap_init_i2c(client, &ak4626a_regmap);
	if (IS_ERR(priv->regmap))
		return dev_err_probe(&client->dev, PTR_ERR(priv->regmap),
				     "regmap init failed\n");
	i2c_set_clientdata(client, priv);

	priv->pdn = devm_gpiod_get_optional(&client->dev, "pdn",
					    GPIOD_OUT_LOW);
	if (IS_ERR(priv->pdn))
		return dev_err_probe(&client->dev, PTR_ERR(priv->pdn),
				     "PDN GPIO failed\n");

	/* Liveness: a write that is rejected on NAK. Reset leaves the part
	 * unmuted at 0 dB, so make it the first write and set SMUTE. Requires
	 * PDN high. */
	if (priv->pdn) {
		gpiod_set_value_cansleep(priv->pdn, 1);
		msleep(10);
	}
	ret = regmap_write(priv->regmap, AK4626A_REG_CONTROL1,
			   AK4626A_CONTROL1_RESET | AK4626A_SMUTE);
	if (ret) {
		if (priv->pdn)
			gpiod_set_value_cansleep(priv->pdn, 0);
		return dev_err_probe(&client->dev, ret,
				     "codec did not acknowledge at 0x%02x\n",
				     client->addr);
	}

	/* Stay powered down until the card binds, in case it never does. */
	ak4626a_power_down(priv);

	dev_info(&client->dev, "AK4626A present at 0x%02x\n", client->addr);

	return devm_snd_soc_register_component(&client->dev,
					       &ak4626a_component,
					       &ak4626a_dai, 1);
}

/* The part must be held in PDN when the clocks stop, as they do on reboot. */
static void ak4626a_i2c_shutdown(struct i2c_client *client)
{
	struct ak4626a_priv *priv = i2c_get_clientdata(client);

	mutex_lock(&priv->mute_lock);
	ak4626a_apply_mute(priv, true);
	mutex_unlock(&priv->mute_lock);
	ak4626a_power_down(priv);
}

static const struct of_device_id ak4626a_of_match[] = {
	{ .compatible = "asahi-kasei,ak4626a" },
	{ }
};
MODULE_DEVICE_TABLE(of, ak4626a_of_match);

static const struct i2c_device_id ak4626a_i2c_id[] = {
	{ "ak4626a", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, ak4626a_i2c_id);

static struct i2c_driver ak4626a_i2c_driver = {
	.driver = {
		.name		= "ak4626a",
		.of_match_table	= ak4626a_of_match,
	},
	.id_table = ak4626a_i2c_id,
	.probe	= ak4626a_i2c_probe,
	.shutdown = ak4626a_i2c_shutdown,
};
module_i2c_driver(ak4626a_i2c_driver);

MODULE_AUTHOR("ZP120 replacement project");
MODULE_DESCRIPTION("AKM AK4626A codec (Sonos ZP120)");
MODULE_LICENSE("GPL");

// SPDX-License-Identifier: GPL-2.0+
/*
 * wembley-audio.c  --  ASoC machine driver for the Sonos ZP120
 *                      ("Wembley") audio subsystem
 *
 * Wiring (from audiodev.o disassembly, docs/hardware.md):
 *
 *   MPC8247 (MPC8272 family) CPM2
 *     SCC4 TDM (SI2/TSA)    --data--> AK4626A DAC  --> power amp
 *     I2C (i2c-cpm)         --ctrl--> AK4626A
 *     SMC2                  --console-- (not audio)
 *
 *   Amplifier power, mute and fault inputs: wembley-amp-shim.c,
 *   which follows the stream on the real pins. Buttons: gpio-keys.
 *
 * The CPU DAI is snd-soc-cpm2-audio-dai.c.
 *
 * Copyright (C) 2026 Stefan Larsson
 */

#include <linux/module.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <sound/soc.h>

static const struct snd_soc_dapm_widget wembley_widgets[] = {
	SND_SOC_DAPM_SPK("Speaker", NULL),
	SND_SOC_DAPM_LINE("Line In", NULL),
};

static const struct snd_soc_dapm_route wembley_routes[] = {
	/* The codec DAI's auto-created widget is named after its
	 * stream_name ("Playback"); route it to the speaker. */
	{ "Speaker", NULL, "Playback" },
};

static int wembley_probe(struct snd_soc_card *card)
{
	struct device *dev = card->dev;

	strscpy(card->snd_card->mixername, "AK4626A",
		sizeof(card->snd_card->mixername));
	dev_info(dev, "Wembley audio card probing\n");
	return 0;
}

/*
 * Bench kernels only: a volume ceiling, so a fault in the audio path can't
 * drive a test load at full scale (about 32 V peak). Normal builds have none.
 */
static int wembley_late_probe(struct snd_soc_card *card)
{
#ifdef CONFIG_SND_SOC_WEMBLEY_PCM_TEST
	static const char *const ctl[] = {
		"Speaker Playback Volume", "OUT2 Playback Volume",
		"OUT3 Playback Volume",
	};
	/* -12 dB: 126 steps of 0.5 dB, so the top 24 are cut off. */
	const int max = 126 - 24;
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(ctl); i++) {
		ret = snd_soc_limit_volume(card, ctl[i], max);
		if (ret)
			return dev_err_probe(card->dev, ret, "can't cap %s\n",
					     ctl[i]);
	}
	dev_warn(card->dev, "bench build: volume capped at -12 dB\n");
#endif
	return 0;
}

static struct snd_soc_dai_link_component wembley_cpus[] = {
	{
		/*
		 * CPU side: the CPM2 SCC4 TDM DAI (this tree,
		 * fsl,cpm2-audio). DT sound-dai = <&audio_dai>.
		 */
		.dai_name = "fsl-cpm2-audio-dai",
	},
};

static struct snd_soc_dai_link_component wembley_codecs[] = {
	{
		.dai_name = "ak4626a-hifi",
	},
};

static struct snd_soc_dai_link wembley_dai_link = {
	.name		= "Wembley HiFi",
	.stream_name	= "Wembley HiFi",
	.playback_only	= 1,
	.cpus		= wembley_cpus,
	.num_cpus	= ARRAY_SIZE(wembley_cpus),
	.codecs		= wembley_codecs,
	.num_codecs	= ARRAY_SIZE(wembley_codecs),
	/*
	 * The codec consumes both clocks (CBC_CFC — required by
	 * ak4626a_set_fmt); the CPM provides them in hardware.  The
	 * slot framing is fixed TDM256 (DSP_A-ish); the codec driver
	 * accepts I2S or DSP_A as the nominal format label.
	 */
	.dai_fmt = SND_SOC_DAIFMT_I2S | SND_SOC_DAIFMT_CBC_CFC,
};

static struct snd_soc_card wembley_card = {
	.name		= "Wembley",
	.owner		= THIS_MODULE,
	.dai_link	= &wembley_dai_link,
	.num_links	= 1,
	.dapm_widgets	= wembley_widgets,
	.num_dapm_widgets = ARRAY_SIZE(wembley_widgets),
	.dapm_routes	= wembley_routes,
	.num_dapm_routes = ARRAY_SIZE(wembley_routes),
	.probe		= wembley_probe,
	.late_probe	= wembley_late_probe,
};

static void wembley_put_node(void *node)
{
	of_node_put(node);
}

static int wembley_audio_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *dai_np, *codec_np;
	int ret;

	/*
	 * 6.18 ASoC requires every DAI-link component to name a device
	 * (exactly one of .name / .of_node).  The link is described by the
	 * machine node: audio-dai = <&audio_dai>, audio-codec = <&ak4626a>.
	 */
	dai_np = of_parse_phandle(dev->of_node, "audio-dai", 0);
	codec_np = of_parse_phandle(dev->of_node, "audio-codec", 0);
	if (!dai_np || !codec_np) {
		dev_err(dev, "missing audio-dai/audio-codec phandles\n");
		of_node_put(dai_np);
		of_node_put(codec_np);
		return -EINVAL;
	}
	ret = devm_add_action_or_reset(dev, wembley_put_node, dai_np);
	if (ret) {
		of_node_put(codec_np);
		return ret;
	}
	ret = devm_add_action_or_reset(dev, wembley_put_node, codec_np);
	if (ret)
		return ret;
	wembley_cpus[0].of_node = dai_np;
	wembley_codecs[0].of_node = codec_np;

	wembley_card.dev = dev;
	ret = devm_snd_soc_register_card(dev, &wembley_card);
	if (ret)
		return dev_err_probe(dev, ret, "card registration failed\n");

	return 0;
}

static const struct of_device_id wembley_audio_of_match[] = {
	{ .compatible = "sonos,wembley-audio", },
	{ }
};
MODULE_DEVICE_TABLE(of, wembley_audio_of_match);

static struct platform_driver wembley_audio_driver = {
	.driver = {
		.name		= "wembley-audio",
		.of_match_table	= wembley_audio_of_match,
	},
	.probe		= wembley_audio_probe,
};
module_platform_driver(wembley_audio_driver);

MODULE_AUTHOR("ZP120 replacement project");
MODULE_DESCRIPTION("Sonos ZP120 (Wembley) ASoC machine driver");
MODULE_LICENSE("GPL");

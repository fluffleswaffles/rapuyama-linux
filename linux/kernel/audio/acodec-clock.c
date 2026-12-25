// SPDX-License-Identifier: GPL-2.0
/*
 * Nokia RapuYama: keep the audio codec interface clock on for the modem's audio path
 *
 * Under Symbian the modem firmware's audio server asks the power manager for the
 * EHwClkACodec clock resource (CGC resource 0x22, gate 0x28 in clk-rapuyama.c) while it
 * plays. With the firmware running as a userspace runtime its clock requests never reach
 * the hardware, so Linux has to hold the clock: this driver enables it while it is bound
 * (load the module before the audio path starts, unload it to switch the clock off), the
 * role of the E6 runtime's audio_clock.ko. Device tree: a node with
 * compatible "nokia,rapuyama-acodec-clock" and clocks = <&cgc 0x22>, plus any other clock of the
 * audio path; all of them are held. On the E72 that is also EHwClkDspSpi1 (resource 0x21): Symbian
 * switches it on late in its boot, so a Linux started early (16 s after power-on) had the earpiece but
 * no microphone in calls (2026-12-09). Without that node
 * (an older dtb) the module takes resource 0x22 straight from the "nokia,rapuyama-cgc"
 * provider at load and releases it at unload.
 */
#include <linux/clk.h>
#include <linux/err.h>
#include <linux/module.h>
#include <linux/mod_devicetable.h>
#include <linux/of.h>
#include <linux/of_clk.h>
#include <linux/platform_device.h>

#define ACODEC_RES 0x22	/* EHwClkACodec */

static int acodec_clock_probe(struct platform_device *pdev)
{
	struct clk_bulk_data *clks;
	int ret = devm_clk_bulk_get_all_enable(&pdev->dev, &clks);

	if (ret)
		return dev_err_probe(&pdev->dev, ret, "audio path clocks\n");
	dev_info(&pdev->dev, "audio path clocks on\n");
	return 0;
}

static void acodec_clock_remove(struct platform_device *pdev)
{
	dev_info(&pdev->dev, "audio path clocks off\n");	/* devm disables them after this */
}

static const struct of_device_id acodec_clock_of_match[] = {
	{ .compatible = "nokia,rapuyama-acodec-clock" },
	{ }
};
MODULE_DEVICE_TABLE(of, acodec_clock_of_match);

static struct platform_driver acodec_clock_driver = {
	.probe = acodec_clock_probe,
	.remove = acodec_clock_remove,
	.driver = {
		.name = "rapuyama-acodec-clock",
		.of_match_table = acodec_clock_of_match,
	},
};
static struct clk *direct_clk;	/* no device tree node: the clock taken from the CGC directly */

static int __init acodec_clock_init(void)
{
	struct device_node *np = of_find_compatible_node(NULL, NULL, "nokia,rapuyama-acodec-clock");
	struct of_phandle_args spec = { .args_count = 1, .args = { ACODEC_RES } };
	struct clk *clk;
	int ret;

	if (np) {
		of_node_put(np);
		return platform_driver_register(&acodec_clock_driver);
	}
	spec.np = of_find_compatible_node(NULL, NULL, "nokia,rapuyama-cgc");
	if (!spec.np)
		return -ENODEV;
	clk = of_clk_get_from_provider(&spec);
	of_node_put(spec.np);
	if (IS_ERR(clk))
		return PTR_ERR(clk);
	ret = clk_prepare_enable(clk);
	if (ret) {
		clk_put(clk);
		return ret;
	}
	direct_clk = clk;
	pr_info("rapuyama-acodec-clock: ACodec clock on (CGC resource 0x%x, no device tree node)\n", ACODEC_RES);
	return 0;
}
module_init(acodec_clock_init);

static void __exit acodec_clock_exit(void)
{
	if (direct_clk) {
		clk_disable_unprepare(direct_clk);
		clk_put(direct_clk);
		pr_info("rapuyama-acodec-clock: ACodec clock off\n");
		return;
	}
	platform_driver_unregister(&acodec_clock_driver);
}
module_exit(acodec_clock_exit);
MODULE_DESCRIPTION("Nokia RapuYama ACodec clock holder for the modem audio path");
MODULE_LICENSE("GPL");

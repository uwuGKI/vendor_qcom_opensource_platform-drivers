// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2016-2021, The Linux Foundation. All rights reserved.
 * Copyright (c) 2023 Qualcomm Innovation Center, Inc. All rights reserved.
 */

#include <linux/cpu.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regulator/consumer.h>

static void limits_supply_disable(void *private)
{
	struct regulator *supply = private;

	regulator_disable(supply);
	regulator_set_load(supply, 0);
}

static int limits_isens_qref_init(struct device *dev, const char *name,
				  const char *property)
{
	struct regulator *supply;
	u32 settings[3];
	int ret;

	if (!of_property_present(dev->of_node, property))
		return 0;
	ret = of_property_read_u32_array(dev->of_node, property, settings, 3);
	if (ret)
		return ret;
	if (!settings[0] || settings[0] > settings[1] ||
	    settings[1] > INT_MAX || settings[2] > INT_MAX)
		return -EINVAL;
	supply = devm_regulator_get(dev, name);
	if (IS_ERR(supply))
		return dev_err_probe(dev, PTR_ERR(supply), "Cannot get %s\n", name);
	ret = regulator_set_voltage(supply, settings[0], settings[1]);
	if (ret)
		return ret;
	ret = regulator_set_load(supply, settings[2]);
	if (ret < 0)
		return ret;
	ret = regulator_enable(supply);
	if (ret) {
		regulator_set_load(supply, 0);
		return ret;
	}
	return devm_add_action_or_reset(dev, limits_supply_disable, supply);
}

static int limits_dcvs_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	int cpu, ret;

	/* Aston uses qcom-cpufreq-hw for hardware throttling and pressure. */
	for_each_possible_cpu(cpu) {
		struct device_node *node = of_cpu_device_node_get(cpu);
		struct device_node *limits = of_parse_phandle(node, "qcom,lmh-dcvs", 0);
		bool legacy_irq = limits == dev->of_node;

		of_node_put(limits);
		of_node_put(node);
		if (legacy_irq)
			return dev_err_probe(dev, -EOPNOTSUPP,
				"Legacy per-cluster LMH IRQ binding is unsupported on Aston\n");
	}
	ret = limits_isens_qref_init(dev, "isens_vref_1p8", "isens-vref-1p8-settings");
	if (ret)
		return ret;
	return limits_isens_qref_init(dev, "isens_vref_0p8", "isens-vref-0p8-settings");
}

static const struct of_device_id limits_dcvs_match[] = {
	{ .compatible = "qcom,msm-hw-limits" },
	{}
};
MODULE_DEVICE_TABLE(of, limits_dcvs_match);

static struct platform_driver limits_dcvs_driver = {
	.probe = limits_dcvs_probe,
	.driver = {
		.name = KBUILD_MODNAME,
		.of_match_table = limits_dcvs_match,
	},
};
module_platform_driver(limits_dcvs_driver);
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("Aston LMH current-sense reference supplies");

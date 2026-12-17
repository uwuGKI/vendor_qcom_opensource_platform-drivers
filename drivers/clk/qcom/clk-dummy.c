// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2018-2019, 2021, The Linux Foundation. All rights reserved.
 */

#include <linux/clk-provider.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include "common.h"
#include "clk-debug.h"

#define RESET_MAX 100
#define to_clk_dummy(_hw) container_of(_hw, struct clk_dummy, hw)

static int dummy_clk_set_rate(struct clk_hw *hw, unsigned long rate, unsigned long parent_rate)
{
	struct clk_dummy *dummy = to_clk_dummy(hw);

	WRITE_ONCE(dummy->rrate, rate);
	return 0;
}

static long dummy_clk_round_rate(struct clk_hw *hw, unsigned long rate, unsigned long *parent_rate)
{
	return rate;
}

static unsigned long dummy_clk_recalc_rate(struct clk_hw *hw, unsigned long parent_rate)
{
	struct clk_dummy *dummy = to_clk_dummy(hw);

	return READ_ONCE(dummy->rrate);
}

const struct clk_ops clk_dummy_ops = {
	.set_rate = dummy_clk_set_rate,
	.round_rate = dummy_clk_round_rate,
	.recalc_rate = dummy_clk_recalc_rate,
	.debug_init = clk_debug_measure_add,
};
EXPORT_SYMBOL(clk_dummy_ops);

static int dummy_reset_assert(struct reset_controller_dev *reset, unsigned long id)
{
	return 0;
}

static int dummy_reset_deassert(struct reset_controller_dev *reset, unsigned long id)
{
	return 0;
}

static const struct reset_control_ops dummy_reset_ops = {
	.assert = dummy_reset_assert,
	.deassert = dummy_reset_deassert,
};

static int dummy_clk_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct clk_init_data init = { .ops = &clk_dummy_ops };
	struct clk_dummy *dummy;
	const char *name = "dummy_clk";
	int ret;

	dummy = devm_kzalloc(dev, sizeof(*dummy), GFP_KERNEL);
	if (!dummy)
		return -ENOMEM;
	of_property_read_string(dev->of_node, "clock-output-names", &name);
	init.name = name;
	dummy->hw.init = &init;
	ret = devm_clk_hw_register(dev, &dummy->hw);
	if (ret)
		return ret;
	dummy->reset.owner = THIS_MODULE;
	dummy->reset.of_node = dev->of_node;
	dummy->reset.ops = &dummy_reset_ops;
	dummy->reset.nr_resets = RESET_MAX;
	ret = devm_reset_controller_register(dev, &dummy->reset);
	if (ret)
		return ret;
	return devm_of_clk_add_hw_provider(dev, of_clk_hw_simple_get, &dummy->hw);
}

static const struct of_device_id dummy_clk_match_table[] = {
	{ .compatible = "qcom,dummycc" },
	{}
};
MODULE_DEVICE_TABLE(of, dummy_clk_match_table);

static struct platform_driver dummy_clk_driver = {
	.probe = dummy_clk_probe,
	.driver = {
		.name = "clk-dummy",
		.of_match_table = dummy_clk_match_table,
	},
};
module_platform_driver(dummy_clk_driver);

MODULE_DESCRIPTION("QTI Dummy Clock Driver");
MODULE_LICENSE("GPL v2");

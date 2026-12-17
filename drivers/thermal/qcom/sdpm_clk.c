// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2020, The Linux Foundation. All rights reserved.
 * Copyright (c) 2021 Qualcomm Innovation Center, Inc. All rights reserved.
 */

#include <linux/clk.h>
#include <linux/err.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>

#define CSR_MAX_VAL 7
#define CSR_OFFSET 0xf00

struct sdpm_clk_data {
	struct notifier_block clk_nb;
	struct notifier_block reg_nb;
	struct clk *clk;
	struct regulator *reg;
	void __iomem *csr;
	struct mutex lock;
	unsigned long frequency;
	u32 sequence;
	bool enabled;
};

static void sdpm_csr_write(struct sdpm_clk_data *data, unsigned long frequency)
{
	data->frequency = frequency;
	writel_relaxed(data->enabled ? frequency : 0, data->csr);
}

static int sdpm_reg_notifier(struct notifier_block *nb, unsigned long event,
			      void *unused)
{
	struct sdpm_clk_data *data = container_of(nb, struct sdpm_clk_data, reg_nb);

	if (event != REGULATOR_EVENT_ENABLE && event != REGULATOR_EVENT_DISABLE)
		return NOTIFY_DONE;
	mutex_lock(&data->lock);
	data->sequence++;
	data->enabled = event == REGULATOR_EVENT_ENABLE;
	sdpm_csr_write(data, data->frequency);
	mutex_unlock(&data->lock);
	return NOTIFY_OK;
}

static int sdpm_clock_notifier(struct notifier_block *nb,
				unsigned long event, void *private)
{
	struct sdpm_clk_data *data = container_of(nb, struct sdpm_clk_data, clk_nb);
	struct clk_notifier_data *change = private;

	mutex_lock(&data->lock);
	data->sequence++;
	switch (event) {
	case PRE_RATE_CHANGE:
		if (change->new_rate > change->old_rate)
			sdpm_csr_write(data, change->new_rate / 1000000);
		break;
	case POST_RATE_CHANGE:
		if (change->new_rate < change->old_rate)
			sdpm_csr_write(data, change->new_rate / 1000000);
		break;
	case ABORT_RATE_CHANGE:
		if (change->new_rate > change->old_rate)
			sdpm_csr_write(data, change->old_rate / 1000000);
		break;
	}
	mutex_unlock(&data->lock);
	return NOTIFY_DONE;
}

static void sdpm_clear_csr(void *private)
{
	struct sdpm_clk_data *data = private;

	/* Registered earlier than the notifiers, so they are removed first. */
	writel_relaxed(0, data->csr);
}

static int sdpm_initial_state(struct sdpm_clk_data *data)
{
	unsigned long frequency;
	u32 sequence;
	int enabled;

	for (;;) {
		mutex_lock(&data->lock);
		sequence = data->sequence;
		mutex_unlock(&data->lock);
		/* Clock and regulator locks must be acquired outside the callback lock. */
		frequency = clk_get_rate(data->clk) / 1000000;
		enabled = data->reg ? regulator_is_enabled(data->reg) : 1;
		if (enabled < 0)
			return enabled;
		mutex_lock(&data->lock);
		if (sequence == data->sequence) {
			data->enabled = enabled != 0;
			sdpm_csr_write(data, frequency);
			mutex_unlock(&data->lock);
			return 0;
		}
		mutex_unlock(&data->lock);
	}
}

static int sdpm_clk_device_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct sdpm_clk_data *clocks;
	struct resource *resource;
	void __iomem *base;
	int count, i, ret;

	resource = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!resource)
		return -EINVAL;
	base = devm_ioremap_resource(dev, resource);
	if (IS_ERR(base))
		return PTR_ERR(base);
	count = of_property_count_strings(dev->of_node, "clock-names");
	if (count <= 0 || of_property_count_u32_elems(dev->of_node, "csr-id") != count)
		return -EINVAL;
	clocks = devm_kcalloc(dev, count, sizeof(*clocks), GFP_KERNEL);
	if (!clocks)
		return -ENOMEM;

	for (i = 0; i < count; i++) {
		struct sdpm_clk_data *data = &clocks[i];
		const char *name;
		u32 id;

		ret = of_property_read_u32_index(dev->of_node, "csr-id", i, &id);
		if (ret)
			return ret;
		if (id > CSR_MAX_VAL || CSR_OFFSET + (id + 1) * sizeof(u32) > resource_size(resource))
			return -EINVAL;
		ret = of_property_read_string_index(dev->of_node, "clock-names", i, &name);
		if (ret)
			return ret;
		data->clk = devm_clk_get(dev, name);
		if (IS_ERR(data->clk))
			return PTR_ERR(data->clk);
		data->reg = devm_regulator_get_optional(dev, name);
		if (IS_ERR(data->reg)) {
			if (PTR_ERR(data->reg) != -ENODEV)
				return PTR_ERR(data->reg);
			data->reg = NULL;
		}
		data->csr = base + CSR_OFFSET + id * sizeof(u32);
		mutex_init(&data->lock);
		data->clk_nb.notifier_call = sdpm_clock_notifier;
		data->reg_nb.notifier_call = sdpm_reg_notifier;
		ret = devm_add_action_or_reset(dev, sdpm_clear_csr, data);
		if (ret)
			return ret;
		ret = devm_clk_notifier_register(dev, data->clk, &data->clk_nb);
		if (ret)
			return ret;
		if (data->reg) {
			ret = devm_regulator_register_notifier(data->reg, &data->reg_nb);
			if (ret)
				return ret;
		}
		ret = sdpm_initial_state(data);
		if (ret)
			return ret;
	}
	return 0;
}

static const struct of_device_id sdpm_clk_match[] = {
	{ .compatible = "qcom,sdpm" },
	{}
};
MODULE_DEVICE_TABLE(of, sdpm_clk_match);

static struct platform_driver sdpm_clk_driver = {
	.probe = sdpm_clk_device_probe,
	.driver = {
		.name = "sdpm-clk-notify",
		.of_match_table = sdpm_clk_match,
	},
};
module_platform_driver(sdpm_clk_driver);
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("QTI SDPM clock and regulator notifications");

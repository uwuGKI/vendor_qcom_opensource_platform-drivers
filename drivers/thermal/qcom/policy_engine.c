// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2020-2021, The Linux Foundation. All rights reserved.
 * Copyright (c) 2021-2022, Qualcomm Innovation Center, Inc. All rights reserved.
 */

#include <linux/err.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/thermal.h>

#define PE_INT_ENABLE_OFFSET 0x530
#define PE_STATUS_OFFSET 0x590
#define PE_INT_STATUS_OFFSET 0x620
#define PE_INT_STATUS1_OFFSET 0x630
#define PE_INTR_CFG 0x11000
#define PE_INTR_CLEAR 0x11111
#define PE_STS_CLEAR 0xffff

struct pe_sensor_data {
	struct thermal_zone_device *tz;
	void __iomem *base;
	struct mutex lock;
	int irq;
	int high_thresh;
	int low_thresh;
	int last_value;
	bool enabled;
	bool irq_ready;
	bool stopping;
	bool wake_enabled;
};

static int pe_sensor_read(struct thermal_zone_device *tz, int *temp)
{
	struct pe_sensor_data *data = thermal_zone_device_priv(tz);

	*temp = (readl_relaxed(data->base + PE_STATUS_OFFSET) >> 16) & 0x1f;
	WRITE_ONCE(data->last_value, *temp);
	return 0;
}

static int pe_sensor_get_trend(struct thermal_zone_device *tz,
			       const struct thermal_trip *trip,
			       enum thermal_trend *trend)
{
	struct pe_sensor_data *data = thermal_zone_device_priv(tz);

	if (READ_ONCE(data->last_value))
		return -EINVAL;
	*trend = THERMAL_TREND_DROPPING;
	return 0;
}

static int pe_sensor_set_trips(struct thermal_zone_device *tz, int low, int high)
{
	struct pe_sensor_data *data = thermal_zone_device_priv(tz);

	mutex_lock(&data->lock);
	data->low_thresh = low;
	data->high_thresh = high;
	mutex_unlock(&data->lock);
	return 0;
}

static int pe_sensor_change_mode(struct thermal_zone_device *tz,
				enum thermal_device_mode mode)
{
	struct pe_sensor_data *data = thermal_zone_device_priv(tz);

	mutex_lock(&data->lock);
	data->enabled = mode == THERMAL_DEVICE_ENABLED && !data->stopping;
	if (data->irq_ready)
		writel_relaxed(data->enabled ? PE_INTR_CFG : 0,
			       data->base + PE_INT_ENABLE_OFFSET);
	mutex_unlock(&data->lock);
	return 0;
}

static const struct thermal_zone_device_ops pe_sensor_ops = {
	.get_temp = pe_sensor_read,
	.get_trend = pe_sensor_get_trend,
	.set_trips = pe_sensor_set_trips,
	.change_mode = pe_sensor_change_mode,
};

static irqreturn_t pe_handle_irq(int irq, void *private)
{
	struct pe_sensor_data *data = private;
	bool notify;
	int value;

	writel_relaxed(PE_INTR_CLEAR, data->base + PE_INT_STATUS_OFFSET);
	writel_relaxed(PE_STS_CLEAR, data->base + PE_INT_STATUS1_OFFSET);
	value = (readl_relaxed(data->base + PE_STATUS_OFFSET) >> 16) & 0x1f;
	mutex_lock(&data->lock);
	notify = data->enabled && !data->stopping &&
		(value >= data->high_thresh || value <= data->low_thresh);
	mutex_unlock(&data->lock);
	if (notify)
		thermal_zone_device_update(data->tz, THERMAL_TRIP_VIOLATED);
	return IRQ_HANDLED;
}

static void pe_stop_irq(void *private)
{
	struct pe_sensor_data *data = private;

	mutex_lock(&data->lock);
	data->stopping = true;
	data->enabled = false;
	writel_relaxed(0, data->base + PE_INT_ENABLE_OFFSET);
	mutex_unlock(&data->lock);
	disable_irq(data->irq);
	if (data->wake_enabled)
		disable_irq_wake(data->irq);
}

static int pe_sens_device_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct pe_sensor_data *data;
	struct thermal_zone_device *tz;
	struct resource *resource;
	int ret;

	data = devm_kzalloc(dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;
	resource = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!resource || resource_size(resource) < PE_INT_STATUS1_OFFSET + sizeof(u32))
		return -EINVAL;
	data->base = devm_ioremap_resource(dev, resource);
	if (IS_ERR(data->base))
		return PTR_ERR(data->base);
	data->irq = platform_get_irq(pdev, 0);
	if (data->irq < 0)
		return data->irq;
	mutex_init(&data->lock);
	data->low_thresh = -INT_MAX;
	data->high_thresh = INT_MAX;
	writel_relaxed(0, data->base + PE_INT_ENABLE_OFFSET);
	tz = devm_thermal_of_zone_register(dev, 0, data, &pe_sensor_ops);
	if (IS_ERR(tz))
		return dev_err_probe(dev, PTR_ERR(tz), "Cannot register policy sensor\n");
	data->tz = tz;
	ret = devm_request_threaded_irq(dev, data->irq, NULL, pe_handle_irq,
			IRQF_TRIGGER_HIGH | IRQF_ONESHOT | IRQF_NO_AUTOEN,
			dev_name(dev), data);
	if (ret)
		return ret;
	mutex_lock(&data->lock);
	writel_relaxed(PE_INTR_CLEAR, data->base + PE_INT_STATUS_OFFSET);
	writel_relaxed(PE_STS_CLEAR, data->base + PE_INT_STATUS1_OFFSET);
	data->irq_ready = true;
	writel_relaxed(data->enabled ? PE_INTR_CFG : 0,
		       data->base + PE_INT_ENABLE_OFFSET);
	mutex_unlock(&data->lock);
	enable_irq(data->irq);
	ret = enable_irq_wake(data->irq);
	if (!ret)
		data->wake_enabled = true;
	else
		dev_warn(dev, "Policy sensor IRQ cannot wake the system: %d\n", ret);
	return devm_add_action_or_reset(dev, pe_stop_irq, data);
}

static const struct of_device_id pe_sens_device_match[] = {
	{ .compatible = "qcom,policy-engine" },
	{}
};
MODULE_DEVICE_TABLE(of, pe_sens_device_match);

static struct platform_driver pe_sens_device_driver = {
	.probe = pe_sens_device_probe,
	.driver = {
		.name = "policy-engine-sensor",
		.of_match_table = pe_sens_device_match,
	},
};
module_platform_driver(pe_sens_device_driver);
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("QTI hardware policy-engine mitigation sensor");

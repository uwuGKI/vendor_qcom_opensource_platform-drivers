// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2021, The Linux Foundation. All rights reserved.
 * Copyright (c) 2021-2022, Qualcomm Innovation Center, Inc. All rights reserved.
 */

#include <linux/devfreq.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_opp.h>
#include <linux/pm_qos.h>
#include <linux/slab.h>
#include <linux/thermal.h>

struct devfreq_cdev_device {
	struct device *supplier;
	unsigned long *freq_table;
	unsigned long cur_state;
	unsigned long max_state;
	struct dev_pm_qos_request qos;
};

static int devfreq_cdev_set_state(struct thermal_cooling_device *cdev,
				  unsigned long state)
{
	struct devfreq_cdev_device *data = cdev->devdata;
	int ret;

	if (state > data->max_state)
		return -EINVAL;
	if (state == data->cur_state)
		return 0;
	ret = dev_pm_qos_update_request(&data->qos, data->freq_table[state]);
	if (ret < 0)
		return ret;
	WRITE_ONCE(data->cur_state, state);
	return 0;
}

static int devfreq_cdev_get_state(struct thermal_cooling_device *cdev,
				  unsigned long *state)
{
	struct devfreq_cdev_device *data = cdev->devdata;

	*state = READ_ONCE(data->cur_state);
	return 0;
}

static int devfreq_cdev_get_max_state(struct thermal_cooling_device *cdev,
				      unsigned long *state)
{
	struct devfreq_cdev_device *data = cdev->devdata;

	*state = data->max_state;
	return 0;
}

static const struct thermal_cooling_device_ops devfreq_cdev_ops = {
	.set_cur_state = devfreq_cdev_set_state,
	.get_cur_state = devfreq_cdev_get_state,
	.get_max_state = devfreq_cdev_get_max_state,
};

static void devfreq_cdev_put_device(void *device)
{
	put_device(device);
}

static void devfreq_cdev_remove_qos(void *request)
{
	dev_pm_qos_remove_request(request);
}

static int devfreq_cdev_create_table(struct device *dev,
				     struct devfreq_cdev_device *data)
{
	struct dev_pm_opp *opp;
	unsigned long freq = ULONG_MAX;
	int count, i;

	count = dev_pm_opp_get_opp_count(data->supplier);
	if (count <= 0)
		return count ? count : -EPROBE_DEFER;
	data->freq_table = devm_kcalloc(dev, count, sizeof(*data->freq_table), GFP_KERNEL);
	if (!data->freq_table)
		return -ENOMEM;

	for (i = 0; i < count; i++) {
		opp = dev_pm_opp_find_freq_floor(data->supplier, &freq);
		if (IS_ERR(opp))
			return PTR_ERR(opp);
		dev_pm_opp_put(opp);
		/* Device PM QoS frequencies use kHz and a signed 32-bit value. */
		if (!freq || DIV_ROUND_UP_ULL(freq, 1000) > S32_MAX)
			return -ERANGE;
		data->freq_table[i] = DIV_ROUND_UP_ULL(freq, 1000);
		freq--;
	}
	data->max_state = count - 1;
	return 0;
}

static int devfreq_cdev_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct devfreq_cdev_device *data;
	struct thermal_cooling_device *cdev;
	struct platform_device *supplier;
	struct device_node *node;
	struct devfreq *devfreq;
	int ret;

	data = devm_kzalloc(dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;
	node = of_parse_phandle(dev->of_node, "qcom,devfreq", 0);
	if (!node)
		return -EINVAL;
	supplier = of_find_device_by_node(node);
	of_node_put(node);
	if (!supplier)
		return -EPROBE_DEFER;
	data->supplier = &supplier->dev;
	ret = devm_add_action_or_reset(dev, devfreq_cdev_put_device, data->supplier);
	if (ret)
		return ret;
	/* The driver core removes this consumer before unbinding the GPU. */
	if (!device_link_add(dev, data->supplier, DL_FLAG_AUTOREMOVE_CONSUMER))
		return -EINVAL;

	devfreq = devfreq_get_devfreq_by_node(data->supplier->of_node);
	if (IS_ERR(devfreq))
		return dev_err_probe(dev, -EPROBE_DEFER, "Waiting for GPU devfreq\n");
	ret = devfreq_cdev_create_table(dev, data);
	if (ret)
		return ret;
	ret = dev_pm_qos_add_request(data->supplier, &data->qos,
				    DEV_PM_QOS_MAX_FREQUENCY,
				    PM_QOS_MAX_FREQUENCY_DEFAULT_VALUE);
	if (ret < 0)
		return ret;
	ret = devm_add_action_or_reset(dev, devfreq_cdev_remove_qos, &data->qos);
	if (ret)
		return ret;
	cdev = devm_thermal_of_cooling_device_register(dev, NULL, "gpu", data,
						      &devfreq_cdev_ops);
	return PTR_ERR_OR_ZERO(cdev);
}

static const struct of_device_id devfreq_cdev_match[] = {
	{ .compatible = "qcom,devfreq-cdev" },
	{}
};
MODULE_DEVICE_TABLE(of, devfreq_cdev_match);

static struct platform_driver devfreq_cdev_driver = {
	.probe = devfreq_cdev_probe,
	.driver = {
		.name = "qcom-devfreq-cdev",
		.of_match_table = devfreq_cdev_match,
	},
};
module_platform_driver(devfreq_cdev_driver);
MODULE_DESCRIPTION("Qualcomm Technologies, Inc. devfreq cooling device driver");
MODULE_LICENSE("GPL v2");

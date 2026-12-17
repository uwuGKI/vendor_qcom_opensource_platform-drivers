// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2020-2021, The Linux Foundation. All rights reserved.
 * Copyright (c) 2021 Qualcomm Innovation Center, Inc. All rights reserved.
 */

#include <linux/err.h>
#include <linux/interconnect.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/overflow.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/thermal.h>

struct ddr_cdev {
	u32 cur_state;
	u32 max_state;
	struct icc_path *icc_path;
	u32 *freq_table;
};

static int ddr_set_cur_state(struct thermal_cooling_device *cdev,
			      unsigned long state)
{
	struct ddr_cdev *data = cdev->devdata;
	int ret;

	if (state > data->max_state)
		return -EINVAL;
	if (state == data->cur_state)
		return 0;
	ret = icc_set_bw(data->icc_path, 0, data->freq_table[state]);
	if (ret)
		return ret;
	WRITE_ONCE(data->cur_state, state);
	return 0;
}

static int ddr_get_cur_state(struct thermal_cooling_device *cdev,
			      unsigned long *state)
{
	struct ddr_cdev *data = cdev->devdata;

	*state = READ_ONCE(data->cur_state);
	return 0;
}

static int ddr_get_max_state(struct thermal_cooling_device *cdev,
			      unsigned long *state)
{
	struct ddr_cdev *data = cdev->devdata;

	*state = data->max_state;
	return 0;
}

static const struct thermal_cooling_device_ops ddr_cdev_ops = {
	.get_max_state = ddr_get_max_state,
	.get_cur_state = ddr_get_cur_state,
	.set_cur_state = ddr_set_cur_state,
};

static int ddr_cdev_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct thermal_cooling_device *cdev;
	struct ddr_cdev *data;
	u32 bus_width;
	int count, i, ret;

	data = devm_kzalloc(dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;
	data->icc_path = devm_of_icc_get(dev, NULL);
	if (IS_ERR(data->icc_path))
		return dev_err_probe(dev, PTR_ERR(data->icc_path), "Cannot get DDR path\n");
	if (!data->icc_path)
		return -ENODEV;
	count = of_property_count_u32_elems(dev->of_node, "qcom,freq-table");
	if (count <= 0)
		return -EINVAL;
	data->freq_table = devm_kcalloc(dev, (size_t)count + 1,
				       sizeof(*data->freq_table), GFP_KERNEL);
	if (!data->freq_table)
		return -ENOMEM;
	ret = of_property_read_u32_array(dev->of_node, "qcom,freq-table",
					&data->freq_table[1], count);
	if (ret)
		return ret;
	ret = of_property_read_u32(dev->of_node, "qcom,bus-width", &bus_width);
	if (ret)
		return ret;
	if (!bus_width)
		return -EINVAL;
	for (i = 1; i <= count; i++) {
		if (check_mul_overflow(data->freq_table[i], bus_width,
				       &data->freq_table[i]))
			return -ERANGE;
	}
	data->max_state = count;
	/* State zero removes the vote. Keep the 5.15 state-to-bandwidth order. */
	ret = icc_set_bw(data->icc_path, 0, 0);
	if (ret)
		return ret;
	/* devm_of_icc_get withdraws the vote after the cooling device is removed. */
	cdev = devm_thermal_of_cooling_device_register(dev, dev->of_node,
						      "ddr-cdev", data, &ddr_cdev_ops);
	return PTR_ERR_OR_ZERO(cdev);
}

static const struct of_device_id ddr_cdev_match[] = {
	{ .compatible = "qcom,ddr-cooling-device" },
	{}
};
MODULE_DEVICE_TABLE(of, ddr_cdev_match);

static struct platform_driver ddr_cdev_driver = {
	.probe = ddr_cdev_probe,
	.driver = {
		.name = KBUILD_MODNAME,
		.of_match_table = ddr_cdev_match,
	},
};
module_platform_driver(ddr_cdev_driver);
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("QTI DDR thermal bandwidth voting");

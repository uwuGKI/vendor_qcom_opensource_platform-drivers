// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2021, The Linux Foundation. All rights reserved.
 * Copyright (c) 2021 Qualcomm Innovation Center, Inc. All rights reserved.
 */

#include <linux/err.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/thermal.h>

struct userspace_cdev {
	unsigned int cur_level;
	unsigned int max_level;
};

static int userspace_get_max_state(struct thermal_cooling_device *cdev,
				   unsigned long *state)
{
	struct userspace_cdev *usr_cdev = cdev->devdata;

	*state = usr_cdev->max_level;
	return 0;
}

static int userspace_get_cur_state(struct thermal_cooling_device *cdev,
				   unsigned long *state)
{
	struct userspace_cdev *usr_cdev = cdev->devdata;

	*state = READ_ONCE(usr_cdev->cur_level);
	return 0;
}

static int userspace_set_cur_state(struct thermal_cooling_device *cdev,
				   unsigned long state)
{
	struct userspace_cdev *usr_cdev = cdev->devdata;

	if (state > usr_cdev->max_level)
		return -EINVAL;
	WRITE_ONCE(usr_cdev->cur_level, state);
	return 0;
}

static const struct thermal_cooling_device_ops userspace_cdev_ops = {
	.get_max_state = userspace_get_max_state,
	.get_cur_state = userspace_get_cur_state,
	.set_cur_state = userspace_set_cur_state,
};

static int userspace_device_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct thermal_cooling_device *cdev;
	struct userspace_cdev *usr_cdev;
	int ret;

	if (!of_get_available_child_count(dev->of_node))
		return -EINVAL;

	for_each_available_child_of_node_scoped(dev->of_node, np) {
		usr_cdev = devm_kzalloc(dev, sizeof(*usr_cdev), GFP_KERNEL);
		if (!usr_cdev)
			return -ENOMEM;
		ret = of_property_read_u32(np, "qcom,max-level", &usr_cdev->max_level);
		if (ret)
			return dev_err_probe(dev, ret, "Missing max level for %pOF\n", np);

		cdev = devm_thermal_of_cooling_device_register(dev, np, np->name,
						usr_cdev, &userspace_cdev_ops);
		if (IS_ERR(cdev))
			return dev_err_probe(dev, PTR_ERR(cdev),
					     "Cannot register %pOF\n", np);
	}
	return 0;
}

static const struct of_device_id userspace_device_match[] = {
	{ .compatible = "qcom,userspace-cooling-devices" },
	{}
};
MODULE_DEVICE_TABLE(of, userspace_device_match);

static struct platform_driver userspace_cdev_driver = {
	.probe = userspace_device_probe,
	.driver = {
		.name = "userspace-cdev",
		.of_match_table = userspace_device_match,
	},
};
module_platform_driver(userspace_cdev_driver);
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("Userspace cooling device driver");

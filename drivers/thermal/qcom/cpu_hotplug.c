// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2020-2021, The Linux Foundation. All rights reserved.
 * Copyright (c) 2021,2023 Qualcomm Innovation Center, Inc. All rights reserved.
 */

#include <linux/cpu.h>
#include <linux/err.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/thermal.h>

#define CPU_HOT_MAX_RETRIES 10
#define CPU_HOT_RETRY_MS 50

struct cpu_hot_cdev {
	struct list_head node;
	struct device *dev;
	unsigned int cpu;
	unsigned int retries;
	bool requested;
	bool cur_state;
	bool offlined;
	bool stopping;
	spinlock_t lock;
	struct thermal_cooling_device *cdev;
	struct delayed_work work;
};

struct cpu_hot_driver_data {
	struct list_head cdevs;
	struct hlist_node hotplug_node;
	bool hotplug_registered;
};

static int cpu_hp_online;

static int cpu_hot_hp_online(unsigned int cpu, struct hlist_node *node)
{
	struct cpu_hot_driver_data *driver =
		container_of(node, struct cpu_hot_driver_data, hotplug_node);
	struct cpu_hot_cdev *data;
	bool blocked;

	list_for_each_entry(data, &driver->cdevs, node) {
		if (data->cpu != cpu)
			continue;
		spin_lock(&data->lock);
		blocked = data->requested && !data->stopping;
		spin_unlock(&data->lock);
		if (blocked)
			return -EBUSY;
	}
	return 0;
}

static int cpu_hot_set_cur_state(struct thermal_cooling_device *cdev,
				  unsigned long state)
{
	struct cpu_hot_cdev *data = cdev->devdata;

	if (state > 1)
		return -EINVAL;
	spin_lock(&data->lock);
	if (data->stopping) {
		spin_unlock(&data->lock);
		return -ENODEV;
	}
	data->requested = state != 0;
	data->retries = CPU_HOT_MAX_RETRIES;
	mod_delayed_work(system_highpri_wq, &data->work, 0);
	spin_unlock(&data->lock);
	return 0;
}

static int cpu_hot_get_cur_state(struct thermal_cooling_device *cdev,
				  unsigned long *state)
{
	struct cpu_hot_cdev *data = cdev->devdata;

	spin_lock(&data->lock);
	*state = data->cur_state;
	spin_unlock(&data->lock);
	return 0;
}

static int cpu_hot_get_max_state(struct thermal_cooling_device *cdev,
				  unsigned long *state)
{
	*state = 1;
	return 0;
}

static const struct thermal_cooling_device_ops cpu_hot_cooling_ops = {
	.get_max_state = cpu_hot_get_max_state,
	.get_cur_state = cpu_hot_get_cur_state,
	.set_cur_state = cpu_hot_set_cur_state,
};

static void cpu_hot_execute(struct work_struct *work)
{
	struct cpu_hot_cdev *data = container_of(to_delayed_work(work),
						 struct cpu_hot_cdev, work);
	bool requested, did_offline = false;
	int ret = 0;

	for (;;) {
		spin_lock(&data->lock);
		if (data->stopping) {
			spin_unlock(&data->lock);
			return;
		}
		requested = data->requested;
		spin_unlock(&data->lock);

		/* CPU hotplug may call cpu_hot_hp_online, so hold no driver lock. */
		if (requested) {
			if (!cpu_online(data->cpu)) {
				ret = 0;
				did_offline = data->offlined;
			} else {
				ret = remove_cpu(data->cpu);
				if (!ret)
					did_offline = true;
			}
		} else {
			if (!data->offlined) {
				ret = 0;
				did_offline = false;
			} else {
				ret = add_cpu(data->cpu);
				if (!ret)
					did_offline = false;
			}
		}
		if (ret) {
			dev_err(data->dev, "CPU%u hotplug state %u failed: %d\n",
				data->cpu, requested, ret);
			spin_lock(&data->lock);
			if (!data->stopping && data->requested == requested &&
			    data->retries) {
				data->retries--;
				mod_delayed_work(system_highpri_wq, &data->work,
						 msecs_to_jiffies(CPU_HOT_RETRY_MS));
			}
			spin_unlock(&data->lock);
			return;
		}
		spin_lock(&data->lock);
		data->offlined = did_offline;
		data->cur_state = requested;
		if (data->requested == requested) {
			spin_unlock(&data->lock);
			return;
		}
		spin_unlock(&data->lock);
	}
}

static void cpu_hot_cleanup(struct cpu_hot_driver_data *driver)
{
	struct cpu_hot_cdev *data;
	int ret;

	list_for_each_entry(data, &driver->cdevs, node) {
		spin_lock(&data->lock);
		data->stopping = true;
		spin_unlock(&data->lock);
	}
	if (driver->hotplug_registered)
		cpuhp_state_remove_instance_nocalls(cpu_hp_online, &driver->hotplug_node);
	list_for_each_entry(data, &driver->cdevs, node) {
		if (data->cdev)
			thermal_cooling_device_unregister(data->cdev);
		disable_delayed_work_sync(&data->work);
		if (data->offlined) {
			ret = add_cpu(data->cpu);
			if (ret)
				dev_err(data->dev, "Cannot restore CPU%u: %d\n", data->cpu, ret);
		}
	}
}

static int cpu_hot_probe(struct platform_device *pdev)
{
	struct cpu_hot_driver_data *driver;
	struct cpu_hot_cdev *data;
	struct thermal_cooling_device *cdev;
	int ret;

	driver = devm_kzalloc(&pdev->dev, sizeof(*driver), GFP_KERNEL);
	if (!driver)
		return -ENOMEM;
	INIT_LIST_HEAD(&driver->cdevs);
	platform_set_drvdata(pdev, driver);
	for_each_available_child_of_node_scoped(pdev->dev.of_node, node) {
		struct device_node *cpu_node;
		const char *alias;
		char name[THERMAL_NAME_LENGTH];
		int cpu;

		cpu_node = of_parse_phandle(node, "qcom,cpu", 0);
		cpu = of_cpu_node_to_id(cpu_node);
		of_node_put(cpu_node);
		if (cpu < 0) {
			ret = -EINVAL;
			goto cleanup;
		}
		data = devm_kzalloc(&pdev->dev, sizeof(*data), GFP_KERNEL);
		if (!data) {
			ret = -ENOMEM;
			goto cleanup;
		}
		data->dev = &pdev->dev;
		data->cpu = cpu;
		spin_lock_init(&data->lock);
		INIT_DELAYED_WORK(&data->work, cpu_hot_execute);
		list_add_tail(&data->node, &driver->cdevs);
		if (of_property_read_string(node, "qcom,cdev-alias", &alias)) {
			snprintf(name, sizeof(name), "cpu-hotplug%u", data->cpu);
			alias = name;
		}
		cdev = thermal_of_cooling_device_register(node, alias, data,
							 &cpu_hot_cooling_ops);
		if (IS_ERR(cdev)) {
			ret = PTR_ERR(cdev);
			goto cleanup;
		}
		data->cdev = cdev;
	}
	if (list_empty(&driver->cdevs))
		return -EINVAL;
	/* Registration is independent of whether each CPU is currently online. */
	ret = cpuhp_state_add_instance_nocalls(cpu_hp_online, &driver->hotplug_node);
	if (ret)
		goto cleanup;
	driver->hotplug_registered = true;
	return 0;
cleanup:
	cpu_hot_cleanup(driver);
	return ret;
}

static void cpu_hot_remove(struct platform_device *pdev)
{
	cpu_hot_cleanup(platform_get_drvdata(pdev));
}

static const struct of_device_id cpu_hot_match[] = {
	{ .compatible = "qcom,cpu-hotplug" },
	{}
};
MODULE_DEVICE_TABLE(of, cpu_hot_match);

static struct platform_driver cpu_hot_driver = {
	.probe = cpu_hot_probe,
	.remove = cpu_hot_remove,
	.driver = {
		.name = KBUILD_MODNAME,
		.of_match_table = cpu_hot_match,
	},
};

static int __init cpu_hot_init(void)
{
	int ret;

	cpu_hp_online = cpuhp_setup_state_multi(CPUHP_AP_ONLINE_DYN,
			"cpu-hotplug/cdev:online", cpu_hot_hp_online, NULL);
	if (cpu_hp_online < 0)
		return cpu_hp_online;
	ret = platform_driver_register(&cpu_hot_driver);
	if (ret)
		cpuhp_remove_multi_state(cpu_hp_online);
	return ret;
}
module_init(cpu_hot_init);

static void __exit cpu_hot_exit(void)
{
	platform_driver_unregister(&cpu_hot_driver);
	cpuhp_remove_multi_state(cpu_hp_online);
}
module_exit(cpu_hot_exit);
MODULE_DESCRIPTION("CPU Hotplug cooling device driver");
MODULE_LICENSE("GPL v2");

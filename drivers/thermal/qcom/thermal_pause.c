// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2021, The Linux Foundation. All rights reserved.
 */

#include <linux/cpu.h>
#include <linux/cpu_thermal_pause.h>
#include <linux/delay.h>
#include <linux/err.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/suspend.h>
#include <linux/thermal.h>
#include <linux/thermal_pause.h>
#include <linux/workqueue.h>
#include <asm/cpufeature.h>

#define THERMAL_PAUSE_RETRIES 20
#define THERMAL_PAUSE_RETRY_MS 20

struct thermal_pause_cdev {
	struct list_head node;
	cpumask_t cpus;
	struct device_node *np;
	struct thermal_cooling_device *cdev;
	bool requested;
	bool applied;
};

struct thermal_pause_data {
	struct device *dev;
	struct list_head cdevs;
	struct delayed_work work;
	struct notifier_block pm_nb;
	unsigned int retries;
	bool ready;
	bool stopping;
	bool suspended;
	bool pm_registered;
};

static DEFINE_MUTEX(thermal_pause_lock);
static BLOCKING_NOTIFIER_HEAD(thermal_pause_notifier);
static cpumask_t cpus_in_max_cooling_level;
static struct thermal_pause_data *thermal_pause_driver_data;

void thermal_pause_notifier_register(struct notifier_block *n)
{
	blocking_notifier_chain_register(&thermal_pause_notifier, n);
}
EXPORT_SYMBOL(thermal_pause_notifier_register);

void thermal_pause_notifier_unregister(struct notifier_block *n)
{
	blocking_notifier_chain_unregister(&thermal_pause_notifier, n);
}
EXPORT_SYMBOL(thermal_pause_notifier_unregister);

const struct cpumask *thermal_paused_cpumask(void)
{
	return &cpus_in_max_cooling_level;
}
EXPORT_SYMBOL(thermal_paused_cpumask);

static int thermal_pause_apply(struct thermal_pause_data *driver)
{
	struct thermal_pause_cdev *data;
	cpumask_t requested, applied, changed;
	int cpu, ret;

	lockdep_assert_held(&thermal_pause_lock);
	cpumask_clear(&requested);
	if (!driver->stopping && !driver->suspended) {
		list_for_each_entry(data, &driver->cdevs, node) {
			if (data->requested)
				cpumask_or(&requested, &requested, &data->cpus);
		}
	}
	ret = cpu_thermal_pause_set(&requested, &applied);
	cpumask_xor(&changed, &applied, &cpus_in_max_cooling_level);
	for_each_cpu(cpu, &changed) {
		bool paused = cpumask_test_cpu(cpu, &applied);

		if (paused)
			cpumask_set_cpu(cpu, &cpus_in_max_cooling_level);
		else
			cpumask_clear_cpu(cpu, &cpus_in_max_cooling_level);
		blocking_notifier_call_chain(&thermal_pause_notifier, paused,
					     (void *)(long)cpu);
	}
	list_for_each_entry(data, &driver->cdevs, node)
		data->applied = data->requested && !driver->suspended &&
				!driver->stopping &&
				cpumask_subset(&data->cpus, &applied);
	return ret;
}

static void thermal_pause_work(struct work_struct *work)
{
	struct thermal_pause_data *driver = container_of(to_delayed_work(work),
						struct thermal_pause_data, work);
	int ret;

	mutex_lock(&thermal_pause_lock);
	if (driver->stopping)
		goto out;
	ret = thermal_pause_apply(driver);
	if (ret) {
		dev_err_ratelimited(driver->dev, "CPU pause update failed: %d\n", ret);
		if (driver->retries) {
			driver->retries--;
			mod_delayed_work(system_highpri_wq, &driver->work,
					 msecs_to_jiffies(THERMAL_PAUSE_RETRY_MS));
		}
	}
out:
	mutex_unlock(&thermal_pause_lock);
}

static int thermal_pause_set_cur_state(struct thermal_cooling_device *cdev,
				       unsigned long state)
{
	struct thermal_pause_cdev *data = cdev->devdata;
	struct thermal_pause_data *driver;
	int ret = 0;

	if (state > 1)
		return -EINVAL;
	mutex_lock(&thermal_pause_lock);
	driver = thermal_pause_driver_data;
	if (!driver || driver->stopping) {
		ret = -ENODEV;
	} else {
		data->requested = state;
		driver->retries = THERMAL_PAUSE_RETRIES;
		if (driver->ready)
			mod_delayed_work(system_highpri_wq, &driver->work, 0);
	}
	mutex_unlock(&thermal_pause_lock);
	return ret;
}

static int thermal_pause_get_cur_state(struct thermal_cooling_device *cdev,
				       unsigned long *state)
{
	struct thermal_pause_cdev *data = cdev->devdata;

	mutex_lock(&thermal_pause_lock);
	*state = data->applied;
	mutex_unlock(&thermal_pause_lock);
	return 0;
}

static int thermal_pause_get_max_state(struct thermal_cooling_device *cdev,
				       unsigned long *state)
{
	*state = 1;
	return 0;
}

static const struct thermal_cooling_device_ops thermal_pause_ops = {
	.get_max_state = thermal_pause_get_max_state,
	.get_cur_state = thermal_pause_get_cur_state,
	.set_cur_state = thermal_pause_set_cur_state,
};

static int thermal_pause_pm_notify(struct notifier_block *nb,
				   unsigned long event, void *unused)
{
	struct thermal_pause_data *driver = container_of(nb,
						struct thermal_pause_data, pm_nb);
	int ret = 0;

	mutex_lock(&thermal_pause_lock);
	switch (event) {
	case PM_SUSPEND_PREPARE:
	case PM_HIBERNATION_PREPARE:
	case PM_RESTORE_PREPARE:
		driver->suspended = true;
		ret = thermal_pause_apply(driver);
		if (!ret)
			break;
		driver->suspended = false;
		fallthrough;
	case PM_POST_SUSPEND:
	case PM_POST_HIBERNATION:
	case PM_POST_RESTORE:
		driver->suspended = false;
		driver->retries = THERMAL_PAUSE_RETRIES;
		mod_delayed_work(system_highpri_wq, &driver->work, 0);
		break;
	}
	mutex_unlock(&thermal_pause_lock);
	return notifier_from_errno(ret);
}

static void thermal_pause_cleanup(struct thermal_pause_data *driver)
{
	struct thermal_pause_cdev *data;
	int ret;

	mutex_lock(&thermal_pause_lock);
	driver->stopping = true;
	mutex_unlock(&thermal_pause_lock);
	if (driver->pm_registered)
		unregister_pm_notifier(&driver->pm_nb);
	list_for_each_entry(data, &driver->cdevs, node) {
		if (data->cdev)
			thermal_cooling_device_unregister(data->cdev);
	}
	disable_delayed_work_sync(&driver->work);
	mutex_lock(&thermal_pause_lock);
	/* Never leave withdrawn CPUs behind after the controller is released. */
	while ((ret = thermal_pause_apply(driver))) {
		dev_err_ratelimited(driver->dev, "CPU resume on detach failed: %d\n", ret);
		mutex_unlock(&thermal_pause_lock);
		msleep(THERMAL_PAUSE_RETRY_MS);
		mutex_lock(&thermal_pause_lock);
	}
	thermal_pause_driver_data = NULL;
	mutex_unlock(&thermal_pause_lock);
	list_for_each_entry(data, &driver->cdevs, node)
		of_node_put(data->np);
}

static int thermal_pause_parse_cpus(struct device_node *node,
				    struct cpumask *cpus)
{
	int count, index, cpu;

	count = of_count_phandle_with_args(node, "qcom,cpus", NULL);
	if (count <= 0)
		return -EINVAL;
	cpumask_clear(cpus);
	for (index = 0; index < count; index++) {
		struct device_node *cpu_node = of_parse_phandle(node, "qcom,cpus", index);

		if (!cpu_node)
			return -EINVAL;
		cpu = of_cpu_node_to_id(cpu_node);
		of_node_put(cpu_node);
		if (cpu < 0 || !cpu_possible(cpu))
			return -EINVAL;
		cpumask_set_cpu(cpu, cpus);
	}
	if (cpumask_test_cpu(cpumask_first(cpu_possible_mask), cpus))
		return -EINVAL;
	if (!cpumask_empty(system_32bit_el0_cpumask()) &&
	    cpumask_test_cpu(cpumask_first(system_32bit_el0_cpumask()), cpus))
		return -EINVAL;
	return 0;
}

static int thermal_pause_probe(struct platform_device *pdev)
{
	struct thermal_pause_data *driver;
	struct thermal_pause_cdev *data;
	unsigned int sleep_flags;
	int ret;

	driver = devm_kzalloc(&pdev->dev, sizeof(*driver), GFP_KERNEL);
	if (!driver)
		return -ENOMEM;
	driver->dev = &pdev->dev;
	INIT_LIST_HEAD(&driver->cdevs);
	INIT_DELAYED_WORK(&driver->work, thermal_pause_work);
	driver->pm_nb.notifier_call = thermal_pause_pm_notify;
	sleep_flags = lock_system_sleep();
	mutex_lock(&thermal_pause_lock);
	if (thermal_pause_driver_data) {
		mutex_unlock(&thermal_pause_lock);
		unlock_system_sleep(sleep_flags);
		return -EBUSY;
	}
	thermal_pause_driver_data = driver;
	mutex_unlock(&thermal_pause_lock);
	platform_set_drvdata(pdev, driver);

	for_each_available_child_of_node_scoped(pdev->dev.of_node, node) {
		data = devm_kzalloc(&pdev->dev, sizeof(*data), GFP_KERNEL);
		if (!data) {
			ret = -ENOMEM;
			goto cleanup;
		}
		ret = thermal_pause_parse_cpus(node, &data->cpus);
		if (ret)
			goto cleanup;
		data->np = of_node_get(node);
		list_add_tail(&data->node, &driver->cdevs);
	}
	if (list_empty(&driver->cdevs)) {
		ret = -EINVAL;
		goto cleanup;
	}
	ret = register_pm_notifier(&driver->pm_nb);
	if (ret)
		goto cleanup;
	driver->pm_registered = true;
	list_for_each_entry(data, &driver->cdevs, node) {
		const char *alias;
		char name[THERMAL_NAME_LENGTH];

		if (of_property_read_string(data->np, "qcom,cdev-alias", &alias)) {
			snprintf(name, sizeof(name), "thermal-pause-%lX",
				 cpumask_bits(&data->cpus)[0]);
			alias = name;
		}
		data->cdev = thermal_of_cooling_device_register(data->np, alias, data,
							     &thermal_pause_ops);
		if (IS_ERR(data->cdev)) {
			ret = PTR_ERR(data->cdev);
			data->cdev = NULL;
			goto cleanup;
		}
	}
	mutex_lock(&thermal_pause_lock);
	driver->ready = true;
	driver->retries = THERMAL_PAUSE_RETRIES;
	mod_delayed_work(system_highpri_wq, &driver->work, 0);
	mutex_unlock(&thermal_pause_lock);
	unlock_system_sleep(sleep_flags);
	return 0;
cleanup:
	thermal_pause_cleanup(driver);
	unlock_system_sleep(sleep_flags);
	return ret;
}

static void thermal_pause_remove(struct platform_device *pdev)
{
	unsigned int sleep_flags = lock_system_sleep();

	thermal_pause_cleanup(platform_get_drvdata(pdev));
	unlock_system_sleep(sleep_flags);
}

static const struct of_device_id thermal_pause_match[] = {
	{ .compatible = "qcom,thermal-pause" },
	{}
};
MODULE_DEVICE_TABLE(of, thermal_pause_match);

static struct platform_driver thermal_pause_driver = {
	.probe = thermal_pause_probe,
	.remove = thermal_pause_remove,
	.driver = {
		.name = KBUILD_MODNAME,
		.of_match_table = thermal_pause_match,
	},
};
module_platform_driver(thermal_pause_driver);

MODULE_DESCRIPTION("QTI CPU pause cooling using the native scheduler hotplug state");
MODULE_LICENSE("GPL v2");

// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2021, The Linux Foundation. All rights reserved.
 * Copyright (c) 2021-2023, 2024, Qualcomm Innovation Center, Inc. All rights reserved.
 */

#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_qos.h>
#include <linux/slab.h>
#include <linux/sort.h>
#include <linux/thermal.h>
#include <linux/workqueue.h>

#define MAX_RETRY_CNT 20
#define RETRY_DELAY msecs_to_jiffies(1000)

struct cpufreq_cdev_device {
	struct list_head node;
	struct device *dev;
	struct thermal_cooling_device *cdev;
	unsigned int cpu;
	unsigned long cur_state;
	unsigned long max_state;
	unsigned int *freq_table;
	atomic_t retries;
	struct freq_qos_request qos;
	char name[THERMAL_NAME_LENGTH];
	struct cpufreq_policy *policy;
	struct delayed_work register_work;
};

struct cpufreq_cdev_driver_data {
	struct list_head cdevs;
	struct hlist_node hotplug_node;
	struct notifier_block policy_nb;
	bool policy_nb_registered;
};

static int cpu_hp_online;

static int cpufreq_cdev_set_state(struct thermal_cooling_device *cdev,
				  unsigned long state)
{
	struct cpufreq_cdev_device *data = cdev->devdata;
	int ret;

	if (state > data->max_state)
		return -EINVAL;
	if (state == data->cur_state)
		return 0;
	ret = freq_qos_update_request(&data->qos, data->freq_table[state]);
	if (ret < 0)
		return ret;
	WRITE_ONCE(data->cur_state, state);
	return 0;
}

static int cpufreq_cdev_get_state(struct thermal_cooling_device *cdev,
				  unsigned long *state)
{
	struct cpufreq_cdev_device *data = cdev->devdata;

	*state = READ_ONCE(data->cur_state);
	return 0;
}

static int cpufreq_cdev_get_max_state(struct thermal_cooling_device *cdev,
				      unsigned long *state)
{
	struct cpufreq_cdev_device *data = cdev->devdata;

	*state = data->max_state;
	return 0;
}

static const struct thermal_cooling_device_ops cpufreq_cdev_ops = {
	.set_cur_state = cpufreq_cdev_set_state,
	.get_cur_state = cpufreq_cdev_get_state,
	.get_max_state = cpufreq_cdev_get_max_state,
};

static int descending_frequency(const void *left, const void *right)
{
	unsigned int a = *(const unsigned int *)left;
	unsigned int b = *(const unsigned int *)right;

	return (a < b) - (a > b);
}

static int cpufreq_cdev_create_table(struct cpufreq_cdev_device *data,
				     struct cpufreq_policy *policy)
{
	struct cpufreq_frequency_table *entry;
	unsigned int count, i = 0;

	if (!policy->freq_table)
		return -ENODEV;
	count = cpufreq_table_count_valid_entries(policy);
	if (!count)
		return -ENODEV;
	data->freq_table = kmalloc_array(count, sizeof(*data->freq_table), GFP_KERNEL);
	if (!data->freq_table)
		return -ENOMEM;
	cpufreq_for_each_valid_entry(entry, policy->freq_table)
		data->freq_table[i++] = entry->frequency;
	sort(data->freq_table, count, sizeof(*data->freq_table), descending_frequency, NULL);
	data->max_state = count - 1;
	return 0;
}

static void cpufreq_cdev_register(struct work_struct *work)
{
	struct cpufreq_cdev_device *data = container_of(work,
				struct cpufreq_cdev_device, register_work.work);
	struct thermal_cooling_device *cdev;
	struct cpufreq_policy *policy;
	int ret;

	if (READ_ONCE(data->cdev))
		return;
	policy = cpufreq_cpu_get(data->cpu);
	if (!policy) {
		atomic_dec_if_positive(&data->retries);
		if (cpu_online(data->cpu))
			queue_delayed_work(system_highpri_wq, &data->register_work,
					   RETRY_DELAY);
		return;
	}
	down_read(&policy->rwsem);
	ret = cpufreq_cdev_create_table(data, policy);
	up_read(&policy->rwsem);
	if (ret)
		goto put_policy;
	ret = freq_qos_add_request(&policy->constraints, &data->qos,
				   FREQ_QOS_MAX, data->freq_table[0]);
	if (ret < 0)
		goto free_table;

	/* Keep the vendor userspace name as an independent frequency-QoS vote. */
	cdev = thermal_cooling_device_register(data->name, data, &cpufreq_cdev_ops);
	if (IS_ERR(cdev)) {
		ret = PTR_ERR(cdev);
		freq_qos_remove_request(&data->qos);
		goto free_table;
	}
	data->policy = policy;
	WRITE_ONCE(data->cdev, cdev);
	return;
free_table:
	kfree(data->freq_table);
	data->freq_table = NULL;
put_policy:
	cpufreq_cpu_put(policy);
	if ((ret == -ENODEV || ret == -EAGAIN) && cpu_online(data->cpu)) {
		queue_delayed_work(system_highpri_wq, &data->register_work,
				   RETRY_DELAY);
		return;
	}
	dev_err(data->dev, "Cooling device %s registration failed: %d\n", data->name, ret);
}

static int cpufreq_cdev_policy_notify(struct notifier_block *nb,
				      unsigned long val, void *arg)
{
	struct cpufreq_cdev_driver_data *driver =
		container_of(nb, struct cpufreq_cdev_driver_data, policy_nb);
	struct cpufreq_policy *policy = arg;
	struct cpufreq_cdev_device *data;

	if (val != CPUFREQ_CREATE_POLICY || !policy)
		return NOTIFY_DONE;

	list_for_each_entry(data, &driver->cdevs, node) {
		if (READ_ONCE(data->cdev))
			continue;
		if (data->cpu == policy->cpu ||
		    cpumask_test_cpu(data->cpu, policy->related_cpus)) {
			atomic_set(&data->retries, MAX_RETRY_CNT);
			mod_delayed_work(system_highpri_wq, &data->register_work, 0);
		}
	}
	return NOTIFY_OK;
}

static int cpufreq_cdev_hp_online(unsigned int cpu, struct hlist_node *node)
{
	struct cpufreq_cdev_driver_data *driver =
		container_of(node, struct cpufreq_cdev_driver_data, hotplug_node);
	struct cpufreq_cdev_device *data;

	list_for_each_entry(data, &driver->cdevs, node) {
		if (data->cpu != cpu || READ_ONCE(data->cdev))
			continue;
		atomic_set(&data->retries, MAX_RETRY_CNT);
		queue_delayed_work(system_highpri_wq, &data->register_work, 0);
	}
	return 0;
}

static void cpufreq_cdev_cleanup(struct cpufreq_cdev_driver_data *driver)
{
	struct cpufreq_cdev_device *data;

	list_for_each_entry(data, &driver->cdevs, node) {
		disable_delayed_work_sync(&data->register_work);
		if (data->cdev)
			thermal_cooling_device_unregister(data->cdev);
		if (freq_qos_request_active(&data->qos))
			freq_qos_remove_request(&data->qos);
		if (data->policy)
			cpufreq_cpu_put(data->policy);
		kfree(data->freq_table);
	}
}

static int cpufreq_cdev_probe(struct platform_device *pdev)
{
	struct cpufreq_cdev_driver_data *driver;
	struct cpufreq_cdev_device *data;
	int ret;

	driver = devm_kzalloc(&pdev->dev, sizeof(*driver), GFP_KERNEL);
	if (!driver)
		return -ENOMEM;
	INIT_LIST_HEAD(&driver->cdevs);
	platform_set_drvdata(pdev, driver);
	for_each_available_child_of_node_scoped(pdev->dev.of_node, child) {
		struct device_node *cpu_node;
		int count, i, cpu = -ENODEV;

		count = of_count_phandle_with_args(child, "qcom,cpus", NULL);
		if (count <= 0)
			return -EINVAL;
		for (i = 0; i < count; i++) {
			cpu_node = of_parse_phandle(child, "qcom,cpus", i);
			cpu = of_cpu_node_to_id(cpu_node);
			of_node_put(cpu_node);
			if (cpu >= 0)
				break;
		}
		if (cpu < 0)
			return cpu;
		data = devm_kzalloc(&pdev->dev, sizeof(*data), GFP_KERNEL);
		if (!data)
			return -ENOMEM;
		data->dev = &pdev->dev;
		data->cpu = cpu;
		strscpy(data->name, child->name, sizeof(data->name));
		atomic_set(&data->retries, MAX_RETRY_CNT);
		INIT_DEFERRABLE_WORK(&data->register_work, cpufreq_cdev_register);
		list_add_tail(&data->node, &driver->cdevs);
	}
	if (list_empty(&driver->cdevs))
		return -EINVAL;
	driver->policy_nb.notifier_call = cpufreq_cdev_policy_notify;
	ret = cpufreq_register_notifier(&driver->policy_nb,
					CPUFREQ_POLICY_NOTIFIER);
	if (!ret)
		driver->policy_nb_registered = true;
	ret = cpuhp_state_add_instance(cpu_hp_online, &driver->hotplug_node);
	if (ret) {
		if (driver->policy_nb_registered)
			cpufreq_unregister_notifier(&driver->policy_nb,
						    CPUFREQ_POLICY_NOTIFIER);
		cpufreq_cdev_cleanup(driver);
	}
	return ret;
}

static void cpufreq_cdev_remove(struct platform_device *pdev)
{
	struct cpufreq_cdev_driver_data *driver = platform_get_drvdata(pdev);

	if (driver->policy_nb_registered)
		cpufreq_unregister_notifier(&driver->policy_nb,
					    CPUFREQ_POLICY_NOTIFIER);
	cpuhp_state_remove_instance_nocalls(cpu_hp_online, &driver->hotplug_node);
	cpufreq_cdev_cleanup(driver);
}

static const struct of_device_id cpufreq_cdev_match[] = {
	{ .compatible = "qcom,cpufreq-cdev" },
	{}
};
MODULE_DEVICE_TABLE(of, cpufreq_cdev_match);

static struct platform_driver cpufreq_cdev_driver = {
	.probe = cpufreq_cdev_probe,
	.remove = cpufreq_cdev_remove,
	.driver = {
		.name = "qcom-cpufreq-cdev",
		.of_match_table = cpufreq_cdev_match,
	},
};

static int __init cpufreq_cdev_init(void)
{
	int ret;

	cpu_hp_online = cpuhp_setup_state_multi(CPUHP_AP_ONLINE_DYN,
			"thermal-cpu/cdev:online", cpufreq_cdev_hp_online, NULL);
	if (cpu_hp_online < 0)
		return cpu_hp_online;
	ret = platform_driver_register(&cpufreq_cdev_driver);
	if (ret)
		cpuhp_remove_multi_state(cpu_hp_online);
	return ret;
}
module_init(cpufreq_cdev_init);

static void __exit cpufreq_cdev_exit(void)
{
	platform_driver_unregister(&cpufreq_cdev_driver);
	cpuhp_remove_multi_state(cpu_hp_online);
}
module_exit(cpufreq_cdev_exit);
MODULE_DESCRIPTION("Qualcomm Technologies, Inc. cpufreq cooling driver");
MODULE_LICENSE("GPL v2");

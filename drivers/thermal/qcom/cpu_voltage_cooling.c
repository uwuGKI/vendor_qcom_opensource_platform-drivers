// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2020-2021, The Linux Foundation. All rights reserved.
 * Copyright (c) 2021,2023 Qualcomm Innovation Center, Inc. All rights reserved.
 */

#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_opp.h>
#include <linux/pm_qos.h>
#include <linux/slab.h>
#include <linux/sort.h>
#include <linux/thermal.h>

#define CPU_MAP_CT 2

struct limits_freq_table {
	unsigned long frequency;
	unsigned long volt;
};

struct limits_freq_map {
	unsigned long frequency[CPU_MAP_CT];
};

struct cc_limits_data {
	struct device *dev;
	unsigned int domain_count;
	unsigned int state_count;
	unsigned long thermal_state;
	struct limits_freq_map *map_freq;
	struct cpufreq_policy *policy[CPU_MAP_CT];
	struct freq_qos_request qos[CPU_MAP_CT];
};

static int cc_set_cur_state(struct thermal_cooling_device *cdev,
			     unsigned long state)
{
	struct cc_limits_data *data = cdev->devdata;
	unsigned int i;
	int ret;

	if (state >= data->state_count)
		return -EINVAL;
	/* Reapply all domains so a previous partial failure can be retried. */
	for (i = 0; i < data->domain_count; i++) {
		ret = freq_qos_update_request(&data->qos[i],
					     data->map_freq[state].frequency[i]);
		if (ret < 0)
			goto restore;
	}
	WRITE_ONCE(data->thermal_state, state);
	return 0;
restore:
	while (i--) {
		int undo = freq_qos_update_request(&data->qos[i],
			data->map_freq[data->thermal_state].frequency[i]);

		if (undo < 0)
			dev_err(data->dev, "Cannot restore domain %u QoS: %d\n", i, undo);
	}
	return ret;
}

static int cc_get_cur_state(struct thermal_cooling_device *cdev,
			     unsigned long *state)
{
	struct cc_limits_data *data = cdev->devdata;

	*state = READ_ONCE(data->thermal_state);
	return 0;
}

static int cc_get_max_state(struct thermal_cooling_device *cdev,
			     unsigned long *state)
{
	struct cc_limits_data *data = cdev->devdata;

	*state = data->state_count - 1;
	return 0;
}

static const struct thermal_cooling_device_ops cc_cooling_ops = {
	.get_max_state = cc_get_max_state,
	.get_cur_state = cc_get_cur_state,
	.set_cur_state = cc_set_cur_state,
};

static int fetch_opp_table(struct device *dev, struct limits_freq_table **table)
{
	struct limits_freq_table *entries;
	struct dev_pm_opp *opp;
	unsigned long freq = 0;
	int count, i, ret;

	count = dev_pm_opp_get_opp_count(dev);
	if (count <= 0)
		return count ? count : -EPROBE_DEFER;
	entries = kcalloc(count, sizeof(*entries), GFP_KERNEL);
	if (!entries)
		return -ENOMEM;

	for (i = 0; i < count; i++, freq++) {
		opp = dev_pm_opp_find_freq_ceil(dev, &freq);
		if (IS_ERR(opp)) {
			ret = PTR_ERR(opp);
			goto free_table;
		}
		entries[i].frequency = freq / 1000;
		entries[i].volt = dev_pm_opp_get_voltage(opp) / 1000;
		dev_pm_opp_put(opp);
		if (!entries[i].frequency || entries[i].frequency > S32_MAX ||
		    !entries[i].volt || freq == ULONG_MAX) {
			ret = -ERANGE;
			goto free_table;
		}
		/* Voltage levels must be monotonic for this coupled-rail mapping. */
		if (i && entries[i].volt < entries[i - 1].volt) {
			ret = -EINVAL;
			goto free_table;
		}
	}
	*table = entries;
	return count;
free_table:
	kfree(entries);
	return ret;
}

static int ascending_frequency(const void *left, const void *right)
{
	const struct limits_freq_table *a = left;
	const struct limits_freq_table *b = right;

	return (a->frequency > b->frequency) - (a->frequency < b->frequency);
}

static int fetch_policy_table(struct cpufreq_policy *policy,
			      struct limits_freq_table **table)
{
	struct limits_freq_table *entries;
	struct cpufreq_frequency_table *entry;
	int count, i = 0;

	down_read(&policy->rwsem);
	if (!policy->freq_table) {
		count = -ENODEV;
		goto unlock;
	}
	count = cpufreq_table_count_valid_entries(policy);
	if (!count) {
		count = -ENODEV;
		goto unlock;
	}
	entries = kcalloc(count, sizeof(*entries), GFP_KERNEL);
	if (!entries) {
		count = -ENOMEM;
		goto unlock;
	}
	cpufreq_for_each_valid_entry(entry, policy->freq_table) {
		if (!entry->frequency || entry->frequency > S32_MAX) {
			kfree(entries);
			count = -ERANGE;
			goto unlock;
		}
		entries[i++].frequency = entry->frequency;
	}
	sort(entries, count, sizeof(*entries), ascending_frequency, NULL);
	*table = entries;
unlock:
	up_read(&policy->rwsem);
	return count;
}

static int build_unified_table(struct cc_limits_data *data,
			       struct limits_freq_table **tables, int *counts)
{
	unsigned int primary = 0, secondary, i;
	int j;

	if (data->domain_count == 2 &&
	    (tables[1][counts[1] - 1].volt > tables[0][counts[0] - 1].volt ||
	     (tables[1][counts[1] - 1].volt == tables[0][counts[0] - 1].volt &&
	      counts[1] > counts[0])))
		primary = 1;
	secondary = !primary;
	data->state_count = counts[primary];
	data->map_freq = devm_kcalloc(data->dev, data->state_count,
				      sizeof(*data->map_freq), GFP_KERNEL);
	if (!data->map_freq)
		return -ENOMEM;

	for (i = 0; i < data->state_count; i++) {
		const struct limits_freq_table *entry =
			&tables[primary][data->state_count - i - 1];

		data->map_freq[i].frequency[primary] = entry->frequency;
		if (data->domain_count == 1)
			continue;
		for (j = counts[secondary] - 1; j > 0; j--) {
			if (tables[secondary][j].volt <= entry->volt)
				break;
		}
		data->map_freq[i].frequency[secondary] = tables[secondary][j].frequency;
	}
	return 0;
}

static void cc_release_policies(void *private)
{
	struct cc_limits_data *data = private;
	unsigned int i;

	for (i = 0; i < data->domain_count; i++) {
		if (freq_qos_request_active(&data->qos[i]))
			freq_qos_remove_request(&data->qos[i]);
		if (data->policy[i])
			cpufreq_cpu_put(data->policy[i]);
	}
}

static int first_cluster_cpu(struct device_node *node, const char *property)
{
	struct device_node *cpu_node;
	int count, i, cpu;

	count = of_count_phandle_with_args(node, property, NULL);
	if (count <= 0)
		return -ENODEV;
	for (i = 0; i < count; i++) {
		cpu_node = of_parse_phandle(node, property, i);
		cpu = of_cpu_node_to_id(cpu_node);
		of_node_put(cpu_node);
		if (cpu >= 0)
			return cpu;
	}
	return -ENODEV;
}

static int cc_register(struct device *dev, struct device_node *node)
{
	struct limits_freq_table *tables[CPU_MAP_CT] = {};
	struct thermal_cooling_device *cdev;
	struct cc_limits_data *data;
	int cpus[CPU_MAP_CT], counts[CPU_MAP_CT] = {};
	unsigned int i;
	int ret;

	data = devm_kzalloc(dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;
	data->dev = dev;
	cpus[0] = first_cluster_cpu(node, "qcom,cluster0");
	cpus[1] = first_cluster_cpu(node, "qcom,cluster1");
	if (cpus[0] < 0) {
		cpus[0] = cpus[1];
		cpus[1] = -ENODEV;
	}
	if (cpus[0] < 0)
		return -EINVAL;
	data->domain_count = cpus[1] >= 0 ? 2 : 1;
	for (i = 0; i < data->domain_count; i++) {
		data->policy[i] = cpufreq_cpu_get(cpus[i]);
		if (!data->policy[i]) {
			ret = -EPROBE_DEFER;
			goto release;
		}
	}
	if (data->domain_count == 2 && data->policy[0] == data->policy[1]) {
		ret = -EINVAL;
		goto release;
	}
	for (i = 0; i < data->domain_count; i++) {
		if (data->domain_count == 1)
			counts[i] = fetch_policy_table(data->policy[i], &tables[i]);
		else
			counts[i] = fetch_opp_table(get_cpu_device(cpus[i]), &tables[i]);
		if (counts[i] < 0) {
			ret = counts[i];
			goto release;
		}
	}
	ret = build_unified_table(data, tables, counts);
	for (i = 0; i < CPU_MAP_CT; i++) {
		kfree(tables[i]);
		tables[i] = NULL;
	}
	if (ret)
		goto release;
	for (i = 0; i < data->domain_count; i++) {
		ret = freq_qos_add_request(&data->policy[i]->constraints,
			&data->qos[i], FREQ_QOS_MAX, data->map_freq[0].frequency[i]);
		if (ret < 0)
			goto release;
	}
	ret = devm_add_action_or_reset(dev, cc_release_policies, data);
	if (ret)
		return ret;
	cdev = devm_thermal_of_cooling_device_register(dev, node, node->name,
						      data, &cc_cooling_ops);
	return PTR_ERR_OR_ZERO(cdev);
release:
	for (i = 0; i < CPU_MAP_CT; i++)
		kfree(tables[i]);
	cc_release_policies(data);
	return ret;
}

static int cc_cooling_probe(struct platform_device *pdev)
{
	int ret;

	if (!of_get_available_child_count(pdev->dev.of_node))
		return -EINVAL;
	for_each_available_child_of_node_scoped(pdev->dev.of_node, node) {
		ret = cc_register(&pdev->dev, node);
		if (ret)
			return dev_err_probe(&pdev->dev, ret, "Cannot register %pOF\n", node);
	}
	return 0;
}

static const struct of_device_id cc_cooling_match[] = {
	{ .compatible = "qcom,cc-cooling-devices" },
	{}
};
MODULE_DEVICE_TABLE(of, cc_cooling_match);

static struct platform_driver cc_cooling_driver = {
	.probe = cc_cooling_probe,
	.driver = {
		.name = "CPU-voltage-cdev",
		.of_match_table = cc_cooling_match,
	},
};
module_platform_driver(cc_cooling_driver);
MODULE_DESCRIPTION("CPU Voltage cooling device driver");
MODULE_LICENSE("GPL v2");

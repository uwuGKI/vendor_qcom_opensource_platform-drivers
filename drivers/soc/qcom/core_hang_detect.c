// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2015-2016, 2018, 2021 The Linux Foundation. All rights reserved.
 * Copyright (c) 2023 Qualcomm Innovation Center, Inc. All rights reserved.
 * Copyright (c) 2026 Aston kernel contributors.
 */

#include <linux/cpu.h>
#include <linux/firmware/qcom/qcom_scm.h>
#include <linux/kobject.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/sysfs.h>

#define CHD_PMU_MAX 0x1f
#define CHD_PMU_SHIFT 4
#define CHD_PMU_MASK (CHD_PMU_MAX << CHD_PMU_SHIFT)
#define CHD_ENABLE BIT(1)

struct core_hang_cpu {
	phys_addr_t threshold;
	phys_addr_t config;
	u32 saved;
};

struct core_hang {
	struct kobject kobj;
	struct device *dev;
	struct mutex lock;
	cpumask_t cpus;
	struct core_hang_cpu cpu[NR_CPUS];
};

static int enable = 1;
module_param(enable, int, 0444);
MODULE_PARM_DESC(enable, "Expose core hang detector configuration");

static int core_hang_read(struct core_hang *hang, bool threshold, u32 *value)
{
	struct core_hang_cpu *cpu = &hang->cpu[cpumask_first(&hang->cpus)];
	int ret;

	mutex_lock(&hang->lock);
	ret = qcom_scm_io_readl(threshold ? cpu->threshold : cpu->config, value);
	mutex_unlock(&hang->lock);
	return ret;
}

static int core_hang_update(struct core_hang *hang, bool threshold, u32 mask, u32 value)
{
	struct core_hang_cpu *info;
	phys_addr_t address;
	int cpu, failed_cpu, ret, rollback;

	mutex_lock(&hang->lock);
	/* Capture every old value before any CPU register is changed. */
	for_each_cpu(cpu, &hang->cpus) {
		info = &hang->cpu[cpu];
		address = threshold ? info->threshold : info->config;
		ret = qcom_scm_io_readl(address, &info->saved);
		if (ret)
			goto out;
	}
	for_each_cpu(cpu, &hang->cpus) {
		info = &hang->cpu[cpu];
		address = threshold ? info->threshold : info->config;
		ret = qcom_scm_io_writel(address, (info->saved & ~mask) | (value & mask));
		if (ret)
			goto restore;
	}
	ret = 0;
	goto out;
restore:
	failed_cpu = cpu;
	/* A failed SCM call may have changed the failing register as well. */
	for_each_cpu(cpu, &hang->cpus) {
		if (cpu > failed_cpu)
			break;
		info = &hang->cpu[cpu];
		address = threshold ? info->threshold : info->config;
		rollback = qcom_scm_io_writel(address, info->saved);
		if (rollback)
			dev_err(hang->dev, "CPU%d register %pa restore failed: %d\n",
				cpu, &address, rollback);
	}
out:
	mutex_unlock(&hang->lock);
	return ret;
}

static ssize_t threshold_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	struct core_hang *hang = container_of(kobj, struct core_hang, kobj);
	u32 value;
	int ret = core_hang_read(hang, true, &value);

	return ret ? ret : sysfs_emit(buf, "0x%x\n", value);
}

static ssize_t threshold_store(struct kobject *kobj, struct kobj_attribute *attr,
			       const char *buf, size_t count)
{
	struct core_hang *hang = container_of(kobj, struct core_hang, kobj);
	u32 value;
	int ret;

	ret = kstrtou32(buf, 0, &value);
	if (ret)
		return ret;
	if (!value)
		return -EINVAL;
	ret = core_hang_update(hang, true, U32_MAX, value);
	return ret ? ret : count;
}

static ssize_t pmu_event_sel_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	struct core_hang *hang = container_of(kobj, struct core_hang, kobj);
	u32 value;
	int ret = core_hang_read(hang, false, &value);

	return ret ? ret : sysfs_emit(buf, "0x%x\n", (value & CHD_PMU_MASK) >> CHD_PMU_SHIFT);
}

static ssize_t pmu_event_sel_store(struct kobject *kobj, struct kobj_attribute *attr,
				   const char *buf, size_t count)
{
	struct core_hang *hang = container_of(kobj, struct core_hang, kobj);
	u32 value;
	int ret;

	ret = kstrtou32(buf, 0, &value);
	if (ret)
		return ret;
	if (value > CHD_PMU_MAX)
		return -EINVAL;
	ret = core_hang_update(hang, false, CHD_PMU_MASK, value << CHD_PMU_SHIFT);
	return ret ? ret : count;
}

static ssize_t enable_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	struct core_hang *hang = container_of(kobj, struct core_hang, kobj);
	u32 value;
	int ret = core_hang_read(hang, false, &value);

	return ret ? ret : sysfs_emit(buf, "%u\n", !!(value & CHD_ENABLE));
}

static ssize_t enable_store(struct kobject *kobj, struct kobj_attribute *attr,
			    const char *buf, size_t count)
{
	struct core_hang *hang = container_of(kobj, struct core_hang, kobj);
	bool enabled;
	int ret;

	ret = kstrtobool(buf, &enabled);
	if (ret)
		return ret;
	ret = core_hang_update(hang, false, CHD_ENABLE, enabled ? CHD_ENABLE : 0);
	return ret ? ret : count;
}

static struct kobj_attribute threshold_attr = __ATTR_RW(threshold);
static struct kobj_attribute pmu_event_sel_attr = __ATTR_RW(pmu_event_sel);
static struct kobj_attribute enable_attr = __ATTR_RW(enable);
static struct attribute *core_hang_attrs[] = {
	&threshold_attr.attr,
	&pmu_event_sel_attr.attr,
	&enable_attr.attr,
	NULL
};
ATTRIBUTE_GROUPS(core_hang);

static void core_hang_release(struct kobject *kobj)
{
	struct core_hang *hang = container_of(kobj, struct core_hang, kobj);

	put_device(hang->dev);
	kfree(hang);
}

static const struct kobj_type core_hang_type = {
	.sysfs_ops = &kobj_sysfs_ops,
	.default_groups = core_hang_groups,
	.release = core_hang_release,
};

static int core_hang_parse(struct core_hang *hang, const char **label)
{
	struct device_node *node = hang->dev->of_node;
	struct of_phandle_args args;
	u32 cluster;
	bool cluster_found = false;
	int count, entry, cpu, other, ret;

	ret = of_property_read_string(node, "label", label);
	if (ret)
		return ret;
	if (!**label || strchr(*label, '/'))
		return -EINVAL;
	if (of_find_property(node, "cluster-id", NULL)) {
		ret = of_property_read_u32(node, "cluster-id", &cluster);
		if (ret)
			return ret;
		for_each_possible_cpu(cpu)
			if (topology_physical_package_id(cpu) == cluster)
				cluster_found = true;
		if (!cluster_found)
			return -EINVAL;
	}
	count = of_property_count_u32_elems(node, "qcom,chd-percpu-info");
	if (count <= 0 || count % 3)
		return -EINVAL;
	for (entry = 0; entry < count / 3; entry++) {
		ret = of_parse_phandle_with_fixed_args(node, "qcom,chd-percpu-info", 2, entry, &args);
		if (ret)
			return ret;
		cpu = of_cpu_node_to_id(args.np);
		of_node_put(args.np);
		/* The reference binding may also describe CPUs absent on this SKU. */
		if (cpu < 0)
			continue;
		if (cpu >= nr_cpu_ids || !cpu_possible(cpu) || cpumask_test_cpu(cpu, &hang->cpus) ||
		    !args.args[0] || !args.args[1] || args.args[0] == args.args[1] ||
		    !IS_ALIGNED(args.args[0], sizeof(u32)) || !IS_ALIGNED(args.args[1], sizeof(u32)))
			return -EINVAL;
		for_each_cpu(other, &hang->cpus)
			if (hang->cpu[other].threshold == args.args[0] ||
			    hang->cpu[other].config == args.args[0] ||
			    hang->cpu[other].threshold == args.args[1] ||
			    hang->cpu[other].config == args.args[1])
				return -EINVAL;
		hang->cpu[cpu].threshold = args.args[0];
		hang->cpu[cpu].config = args.args[1];
		cpumask_set_cpu(cpu, &hang->cpus);
	}
	return cpumask_equal(&hang->cpus, cpu_possible_mask) ? 0 : -EINVAL;
}

static int core_hang_probe(struct platform_device *pdev)
{
	struct core_hang *hang;
	struct device *root;
	const char *label;
	int ret;

	if (!enable)
		return -ENODEV;
	if (!qcom_scm_is_available())
		return -EPROBE_DEFER;
	hang = kzalloc(sizeof(*hang), GFP_KERNEL);
	if (!hang)
		return -ENOMEM;
	hang->dev = get_device(&pdev->dev);
	mutex_init(&hang->lock);
	kobject_init(&hang->kobj, &core_hang_type);
	ret = core_hang_parse(hang, &label);
	if (ret)
		goto put;
	root = bus_get_dev_root(&cpu_subsys);
	if (!root) {
		ret = -EPROBE_DEFER;
		goto put;
	}
	ret = kobject_add(&hang->kobj, &root->kobj, "hang_detect_%s", label);
	put_device(root);
	if (ret)
		goto put;
	platform_set_drvdata(pdev, hang);
	return 0;
put:
	kobject_put(&hang->kobj);
	return dev_err_probe(&pdev->dev, ret, "cannot initialize core hang detector\n");
}

static void core_hang_remove(struct platform_device *pdev)
{
	struct core_hang *hang = platform_get_drvdata(pdev);

	kobject_del(&hang->kobj);
	kobject_put(&hang->kobj);
}

static const struct of_device_id core_hang_match[] = {
	{ .compatible = "qcom,core-hang-detect" },
	{ }
};
MODULE_DEVICE_TABLE(of, core_hang_match);

static struct platform_driver core_hang_driver = {
	.probe = core_hang_probe,
	.remove = core_hang_remove,
	.driver = {
		.name = "msm_hang_detect",
		.of_match_table = core_hang_match,
	},
};
module_platform_driver(core_hang_driver);

MODULE_DESCRIPTION("Qualcomm core hang detector configuration");
MODULE_LICENSE("GPL v2");

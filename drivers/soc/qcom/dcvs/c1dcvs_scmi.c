// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2021, The Linux Foundation. All rights reserved. */

#include <linux/cpu.h>
#include <linux/err.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/scmi_c1dcvs.h>
#include <linux/scmi_protocol.h>
#include <linux/slab.h>

static DEFINE_MUTEX(c1dcvs_lock);
static struct scmi_device *c1dcvs_owner;
static struct scmi_protocol_handle *ph;
static const struct scmi_c1dcvs_vendor_ops *ops;
static unsigned int user_enable = 1;
static unsigned int kernel_enable = 1;

static int update_enable_c1dcvs(unsigned int user, unsigned int kernel)
{
	unsigned int enable = min(user, kernel);

	lockdep_assert_held(&c1dcvs_lock);
	if (!ops)
		return -EPROBE_DEFER;
	return ops->set_enable_c1dcvs(ph, &enable);
}

int c1dcvs_enable(bool enable)
{
	int ret;

	mutex_lock(&c1dcvs_lock);
	ret = update_enable_c1dcvs(user_enable, enable);
	if (!ret)
		kernel_enable = enable;
	mutex_unlock(&c1dcvs_lock);
	return ret;
}
EXPORT_SYMBOL(c1dcvs_enable);

static ssize_t enable_c1dcvs_store(struct kobject *kobj, struct kobj_attribute *attr,
				   const char *buf, size_t count)
{
	unsigned int value;
	int ret;

	ret = kstrtouint(buf, 10, &value);
	if (ret)
		return ret;
	mutex_lock(&c1dcvs_lock);
	ret = update_enable_c1dcvs(value, kernel_enable);
	if (!ret)
		user_enable = value;
	mutex_unlock(&c1dcvs_lock);
	return ret ? ret : count;
}

#define C1DCVS_SCALAR_SHOW(name) \
static ssize_t name##_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf) \
{ \
	u32 value; \
	int ret; \
	mutex_lock(&c1dcvs_lock); \
	ret = ops ? ops->get_##name(ph, &value) : -ENODEV; \
	mutex_unlock(&c1dcvs_lock); \
	return ret ? ret : sysfs_emit(buf, "%u\n", le32_to_cpu(value)); \
}

#define C1DCVS_SCALAR_STORE(name) \
static ssize_t name##_store(struct kobject *kobj, struct kobj_attribute *attr, \
			    const char *buf, size_t count) \
{ \
	u32 value; \
	int ret = kstrtouint(buf, 10, &value); \
	if (ret) \
		return ret; \
	mutex_lock(&c1dcvs_lock); \
	ret = ops ? ops->set_##name(ph, &value) : -ENODEV; \
	mutex_unlock(&c1dcvs_lock); \
	return ret ? ret : count; \
}

C1DCVS_SCALAR_SHOW(enable_c1dcvs)
C1DCVS_SCALAR_SHOW(enable_trace)
C1DCVS_SCALAR_STORE(enable_trace)
C1DCVS_SCALAR_SHOW(hysteresis)
C1DCVS_SCALAR_STORE(hysteresis)
C1DCVS_SCALAR_SHOW(c1dcvs_opt_mode)
C1DCVS_SCALAR_STORE(c1dcvs_opt_mode)

static int c1dcvs_parse_threshold(const char *buf, u32 *values)
{
	char first[32], second[32], extra;
	int ret;

	if (sscanf(buf, "%31s %31s %c", first, second, &extra) != 2)
		return -EINVAL;
	ret = kstrtou32(first, 10, &values[0]);
	if (ret)
		return ret;
	return kstrtou32(second, 10, &values[1]);
}

#define C1DCVS_THRESHOLD(name) \
static ssize_t name##_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf) \
{ \
	u32 *values; \
	int ret, i, length = 0; \
	values = kcalloc(num_possible_cpus(), sizeof(*values), GFP_KERNEL); \
	if (!values) \
		return -ENOMEM; \
	mutex_lock(&c1dcvs_lock); \
	ret = ops ? ops->get_##name(ph, values) : -ENODEV; \
	mutex_unlock(&c1dcvs_lock); \
	if (ret) \
		goto out; \
	for (i = 0; i < num_possible_cpus() && values[i]; i++) \
		length += sysfs_emit_at(buf, length, "%u\t", le32_to_cpu(values[i])); \
	length += sysfs_emit_at(buf, length, "\n"); \
	ret = length; \
out: \
	kfree(values); \
	return ret; \
} \
static ssize_t name##_store(struct kobject *kobj, struct kobj_attribute *attr, \
			    const char *buf, size_t count) \
{ \
	u32 values[2]; \
	int ret = c1dcvs_parse_threshold(buf, values); \
	if (ret) \
		return ret; \
	mutex_lock(&c1dcvs_lock); \
	ret = ops ? ops->set_##name(ph, values) : -ENODEV; \
	mutex_unlock(&c1dcvs_lock); \
	return ret ? ret : count; \
}

C1DCVS_THRESHOLD(ipc_thresh)
C1DCVS_THRESHOLD(efreq_thresh)

static struct kobj_attribute enable_c1dcvs = __ATTR_RW(enable_c1dcvs);
static struct kobj_attribute enable_trace = __ATTR_RW(enable_trace);
static struct kobj_attribute ipc_thresh = __ATTR_RW(ipc_thresh);
static struct kobj_attribute efreq_thresh = __ATTR_RW(efreq_thresh);
static struct kobj_attribute hysteresis = __ATTR_RW(hysteresis);
static struct kobj_attribute c1dcvs_opt_mode = __ATTR_RW(c1dcvs_opt_mode);

static struct attribute *c1dcvs_attrs[] = {
	&enable_c1dcvs.attr, &enable_trace.attr, &ipc_thresh.attr,
	&efreq_thresh.attr, &hysteresis.attr, &c1dcvs_opt_mode.attr, NULL,
};
ATTRIBUTE_GROUPS(c1dcvs);

static int scmi_c1dcvs_probe(struct scmi_device *sdev)
{
	const struct scmi_c1dcvs_vendor_ops *new_ops;
	struct scmi_protocol_handle *new_ph;
	struct device *cpu_root;
	struct kobject *kobj;
	int ret;

	if (!sdev->handle)
		return -ENODEV;
	new_ops = sdev->handle->devm_protocol_get(sdev, SCMI_C1DCVS_PROTOCOL, &new_ph);
	if (IS_ERR(new_ops))
		return PTR_ERR(new_ops);
	cpu_root = bus_get_dev_root(&cpu_subsys);
	if (!cpu_root)
		return -EPROBE_DEFER;
	mutex_lock(&c1dcvs_lock);
	if (c1dcvs_owner) {
		ret = -EBUSY;
		goto unlock;
	}
	kobj = kobject_create_and_add("c1dcvs", &cpu_root->kobj);
	if (!kobj) {
		ret = -ENOMEM;
		goto unlock;
	}
	ops = new_ops;
	ph = new_ph;
	c1dcvs_owner = sdev;
	user_enable = kernel_enable = 1;
	dev_set_drvdata(&sdev->dev, kobj);
	mutex_unlock(&c1dcvs_lock);
	put_device(cpu_root);
	ret = sysfs_create_groups(kobj, c1dcvs_groups);
	if (ret) {
		mutex_lock(&c1dcvs_lock);
		ops = NULL;
		ph = NULL;
		c1dcvs_owner = NULL;
		mutex_unlock(&c1dcvs_lock);
		kobject_put(kobj);
	}
	return ret;
unlock:
	mutex_unlock(&c1dcvs_lock);
	put_device(cpu_root);
	return ret;
}

static void scmi_c1dcvs_remove(struct scmi_device *sdev)
{
	struct kobject *kobj = dev_get_drvdata(&sdev->dev);

	sysfs_remove_groups(kobj, c1dcvs_groups);
	kobject_put(kobj);
	mutex_lock(&c1dcvs_lock);
	ops = NULL;
	ph = NULL;
	c1dcvs_owner = NULL;
	mutex_unlock(&c1dcvs_lock);
}

static const struct scmi_device_id scmi_id_table[] = {
	{ .protocol_id = SCMI_C1DCVS_PROTOCOL, .name = "scmi_c1dcvs_protocol" },
	{}
};
MODULE_DEVICE_TABLE(scmi, scmi_id_table);

static struct scmi_driver scmi_c1dcvs_driver = {
	.name = "scmi-c1dcvs-driver",
	.probe = scmi_c1dcvs_probe,
	.remove = scmi_c1dcvs_remove,
	.id_table = scmi_id_table,
};
module_scmi_driver(scmi_c1dcvs_driver);
MODULE_SOFTDEP("pre: c1dcvs_vendor");
MODULE_DESCRIPTION("ARM SCMI C1DCVS driver");
MODULE_LICENSE("GPL v2");

// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2021, The Linux Foundation. All rights reserved.
 * Copyright (c) 2021-2024, Qualcomm Innovation Center, Inc. All rights reserved.
 */

#include <linux/cdev.h>
#include <linux/compat.h>
#include <linux/fs.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/slab.h>
#include <linux/soc/qcom/smem.h>
#include <linux/uaccess.h>
#include <soc/qcom/subsystem_sleep_stats.h>
#include "sleep_stats.h"
#include "subsystem_stats_uapi.h"

#define STATS_DEVICE_NAME "stats"
#define SMEM_APSS 631

struct subsystem_data {
	const char *name;
	u32 item;
	u32 host;
};

static const struct subsystem_data subsystems[] = {
	{ "apss", SMEM_APSS, QCOM_SMEM_HOST_ANY },
	{ "modem", 605, 1 },
	{ "adsp", 606, 2 },
	{ "adsp_island", 613, 2 },
	{ "cdsp", 607, 5 },
	{ "slpi", 608, 3 },
	{ "slpi_island", 613, 3 },
	{ "gpu", 609, 0 },
	{ "display", 610, 0 },
};

static const char * const system_names[] = { "aosd", "cxsd", "ddr" };

struct sleep_stats_data {
	struct sleep_stats_region region;
	struct device device;
	struct class *class;
	struct cdev cdev;
	struct sleep_stats before_system[SLEEP_STATS_MAX_RECORDS];
	struct sleep_stats after_system[SLEEP_STATS_MAX_RECORDS];
	struct sleep_stats before_subsystem[ARRAY_SIZE(subsystems)];
	struct sleep_stats after_subsystem[ARRAY_SIZE(subsystems)];
	int before_error[ARRAY_SIZE(subsystems)];
	int after_error[ARRAY_SIZE(subsystems)];
	bool online;
	bool added;
	bool system_valid;
	bool capture_started;
	bool snapshot_ready;
};

static DEFINE_MUTEX(sleep_stats_mutex);
static struct sleep_stats_data *stats_data;
static bool subsystem_stats_debug_on;

static int stats_data_open(struct inode *inode, struct file *file)
{
	struct sleep_stats_data *data = container_of(inode->i_cdev, struct sleep_stats_data, cdev);
	int ret = 0;

	get_device(&data->device);
	mutex_lock(&sleep_stats_mutex);
	if (data->online)
		file->private_data = data;
	else
		ret = -ENODEV;
	mutex_unlock(&sleep_stats_mutex);
	if (ret)
		put_device(&data->device);
	return ret;
}

static int stats_data_release(struct inode *inode, struct file *file)
{
	struct sleep_stats_data *data = file->private_data;

	put_device(&data->device);
	return 0;
}

static bool subsystem_absent(int error)
{
	return error == -ENOENT || error == -ENODEV || error == -EPROBE_DEFER;
}

bool has_system_slept(void)
{
	struct sleep_stats_data *data;
	bool slept = false;
	int i;

	mutex_lock(&sleep_stats_mutex);
	data = stats_data;
	if (!data || !data->snapshot_ready || !data->system_valid)
		goto unlock;
	slept = true;
	for (i = 0; i < data->region.config->num_records; i++) {
		if (data->before_system[i].count == data->after_system[i].count) {
			pr_warn("System %s has not entered sleep\n", system_names[i]);
			slept = false;
		}
	}
unlock:
	mutex_unlock(&sleep_stats_mutex);
	return slept;
}
EXPORT_SYMBOL_GPL(has_system_slept);

bool has_subsystem_slept(void)
{
	struct sleep_stats_data *data;
	bool slept = false;
	int i;

	mutex_lock(&sleep_stats_mutex);
	data = stats_data;
	if (!data || !data->snapshot_ready)
		goto unlock;
	slept = true;
	for (i = 0; i < ARRAY_SIZE(subsystems); i++) {
		if (subsystems[i].item == SMEM_APSS)
			continue;
		if (subsystem_absent(data->before_error[i]) && subsystem_absent(data->after_error[i]))
			continue;
		if (data->before_error[i] || data->after_error[i]) {
			slept = false;
			continue;
		}
		if (data->before_subsystem[i].count == data->after_subsystem[i].count &&
		    data->after_subsystem[i].last_entered_at <= data->after_subsystem[i].last_exited_at) {
			pr_warn("Subsystem %s has not entered sleep\n", subsystems[i].name);
			slept = false;
		}
	}
unlock:
	mutex_unlock(&sleep_stats_mutex);
	return slept;
}
EXPORT_SYMBOL_GPL(has_subsystem_slept);

bool current_subsystem_sleep(void)
{
	struct sleep_stats stats;
	bool slept = false;
	int i, ret;

	mutex_lock(&sleep_stats_mutex);
	if (!stats_data)
		goto unlock;
	slept = true;
	for (i = 0; i < ARRAY_SIZE(subsystems); i++) {
		if (subsystems[i].item == SMEM_APSS)
			continue;
		ret = sleep_stats_read_smem(subsystems[i].host, subsystems[i].item, &stats);
		if (subsystem_absent(ret))
			continue;
		if (ret || stats.last_entered_at <= stats.last_exited_at) {
			slept = false;
			break;
		}
	}
unlock:
	mutex_unlock(&sleep_stats_mutex);
	return slept;
}
EXPORT_SYMBOL_GPL(current_subsystem_sleep);

void subsystem_sleep_debug_enable(bool enable)
{
	mutex_lock(&sleep_stats_mutex);
	subsystem_stats_debug_on = enable;
	if (stats_data) {
		stats_data->snapshot_ready = false;
		stats_data->capture_started = false;
	}
	mutex_unlock(&sleep_stats_mutex);
}
EXPORT_SYMBOL_GPL(subsystem_sleep_debug_enable);

static int stats_ioctl_read(struct sleep_stats_data *data, unsigned int command,
			    struct sleep_stats *stats)
{
	unsigned int host, item;

	switch (command) {
	case APSS_IOCTL:
		host = QCOM_SMEM_HOST_ANY;
		item = SMEM_APSS;
		break;
	case MODEM_IOCTL:
		host = 1;
		item = 605;
		break;
	case WPSS_IOCTL:
		host = 13;
		item = 605;
		break;
	case ADSP_IOCTL:
		host = 2;
		item = 606;
		break;
	case ADSP_ISLAND_IOCTL:
		host = 2;
		item = 613;
		break;
	case CDSP_IOCTL:
		host = 5;
		item = 607;
		break;
	case SLPI_IOCTL:
		host = 3;
		item = 608;
		break;
	case GPU_IOCTL:
		host = 0;
		item = 609;
		break;
	case DISPLAY_IOCTL:
		host = 0;
		item = 610;
		break;
	case SLPI_ISLAND_IOCTL:
		host = 3;
		item = 613;
		break;
	case AOSD_IOCTL:
		return sleep_stats_read(&data->region, 0, stats);
	case CXSD_IOCTL:
		return sleep_stats_read(&data->region, 1, stats);
	case DDR_IOCTL:
		return sleep_stats_read(&data->region, 2, stats);
	default:
		return -EINVAL;
	}
	return sleep_stats_read_smem(host, item, stats);
}

static int stats_ddr_read(struct sleep_stats_data *data, struct sleep_stats *output)
{
	struct ddr_stats_entry entries[DDR_STATS_MAX_NUM_MODES];
	int count, i, ret, modes = DDR_STATS_MAX_NUM_MODES;

	if (data->region.freq_update) {
		ret = ddr_stats_freq_sync_send_msg();
		if (ret)
			return ret;
	}
	count = sleep_stats_read_ddr(&data->region, entries);
	if (count < 0)
		return count;
	for (i = 0; i < count; i++) {
		output[i].stat_type = entries[i].name;
		output[i].count = entries[i].count;
		output[i].last_entered_at = 0xdeaddead;
		output[i].last_exited_at = 0xdeaddead;
		output[i].accumulated = entries[i].duration;
		if (data->region.freq_update && ((entries[i].name >> 8) & 0xff) == 1 && !entries[i].count)
			modes = 4;
	}
	return modes;
}

static long stats_data_ioctl(struct file *file, unsigned int command, unsigned long argument)
{
	struct sleep_stats_data *data = file->private_data;
	struct sleep_stats *output;
	size_t count = command == DDR_STATS_IOCTL ? DDR_STATS_MAX_NUM_MODES : 1;
	int ret;

	output = kcalloc(count, sizeof(*output), GFP_KERNEL);
	if (!output)
		return -ENOMEM;
	mutex_lock(&sleep_stats_mutex);
	if (!data->online) {
		ret = -ENODEV;
		goto unlock;
	}
	if (command == DDR_STATS_IOCTL) {
		ret = stats_ddr_read(data, output);
		if (ret < 0)
			goto unlock;
		count = ret;
	} else {
		ret = stats_ioctl_read(data, command, output);
		if (ret)
			goto unlock;
		sleep_stats_adjust(output);
	}
	ret = copy_to_user((void __user *)argument, output, count * sizeof(*output)) ? -EFAULT : 0;
unlock:
	mutex_unlock(&sleep_stats_mutex);
	kfree(output);
	return ret;
}

#ifdef CONFIG_COMPAT
static long stats_data_compat_ioctl(struct file *file, unsigned int command, unsigned long argument)
{
	if (_IOC_TYPE(command) != SUBSYSTEM_STATS_MAGIC_NUM || _IOC_DIR(command) != _IOC_READ ||
	    _IOC_NR(command) > _IOC_NR(DDR_STATS_IOCTL) || _IOC_SIZE(command) != sizeof(compat_uptr_t))
		return -EINVAL;
	command = _IOC(_IOC_READ, SUBSYSTEM_STATS_MAGIC_NUM, _IOC_NR(command), sizeof(void *));
	return stats_data_ioctl(file, command, (unsigned long)compat_ptr(argument));
}
#endif

static const struct file_operations stats_data_fops = {
	.owner = THIS_MODULE,
	.open = stats_data_open,
	.release = stats_data_release,
	.unlocked_ioctl = stats_data_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl = stats_data_compat_ioctl,
#endif
};

static void stats_device_release(struct device *device)
{
	struct sleep_stats_data *data = container_of(device, struct sleep_stats_data, device);

	kfree(data);
}

static void subsystem_stats_release(void *private)
{
	struct sleep_stats_data *data = private;

	mutex_lock(&sleep_stats_mutex);
	data->online = false;
	if (stats_data == data)
		stats_data = NULL;
	mutex_unlock(&sleep_stats_mutex);
	if (data->added)
		cdev_device_del(&data->cdev, &data->device);
	if (data->class)
		class_destroy(data->class);
	if (data->device.devt)
		unregister_chrdev_region(data->device.devt, 1);
	/* Open files and in-flight cdev opens retain the enclosing allocation. */
	put_device(&data->device);
}

static int stats_link_soc_provider(struct device *consumer)
{
	struct device_node *node;
	struct platform_device *supplier;
	struct device_link *link;
	int ret = 0;

	node = of_find_compatible_node(NULL, NULL, "qcom,rpmh-sleep-stats");
	if (!node)
		return -ENODEV;
	supplier = of_find_device_by_node(node);
	of_node_put(node);
	if (!supplier)
		return -EPROBE_DEFER;
	if (!device_is_bound(&supplier->dev)) {
		ret = -EPROBE_DEFER;
		goto put;
	}
	link = device_link_add(consumer, &supplier->dev, DL_FLAG_AUTOREMOVE_CONSUMER);
	if (!link)
		ret = -ENOMEM;
put:
	put_device(&supplier->dev);
	return ret;
}

static int subsystem_stats_probe(struct platform_device *pdev)
{
	const struct stats_config *config = device_get_match_data(&pdev->dev);
	struct sleep_stats_data *data;
	struct class *class;
	int ret;

	data = kzalloc(sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;
	device_initialize(&data->device);
	data->device.release = stats_device_release;
	data->device.parent = &pdev->dev;
	ret = sleep_stats_map(pdev, config, &data->region);
	if (ret) {
		put_device(&data->device);
		return ret;
	}
	ret = devm_add_action_or_reset(&pdev->dev, subsystem_stats_release, data);
	if (ret)
		return ret;
	if (data->region.freq_update) {
		ret = stats_link_soc_provider(&pdev->dev);
		if (ret)
			return ret;
	}
	ret = alloc_chrdev_region(&data->device.devt, 0, 1, STATS_DEVICE_NAME);
	if (ret)
		return ret;
	class = class_create(STATS_DEVICE_NAME);
	if (IS_ERR(class))
		return PTR_ERR(class);
	data->class = class;
	data->device.class = class;
	ret = dev_set_name(&data->device, STATS_DEVICE_NAME);
	if (ret)
		return ret;
	cdev_init(&data->cdev, &stats_data_fops);
	data->cdev.owner = THIS_MODULE;
	mutex_lock(&sleep_stats_mutex);
	if (stats_data) {
		mutex_unlock(&sleep_stats_mutex);
		return -EBUSY;
	}
	stats_data = data;
	data->online = true;
	mutex_unlock(&sleep_stats_mutex);
	ret = cdev_device_add(&data->cdev, &data->device);
	if (ret)
		return ret;
	data->added = true;
	platform_set_drvdata(pdev, data);
	return 0;
}

static int subsystem_stats_suspend(struct device *device)
{
	struct sleep_stats_data *data = dev_get_drvdata(device);
	int i;

	mutex_lock(&sleep_stats_mutex);
	data->snapshot_ready = false;
	data->capture_started = false;
	data->system_valid = false;
	if (!subsystem_stats_debug_on)
		goto unlock;
	data->system_valid = true;
	for (i = 0; i < ARRAY_SIZE(subsystems); i++)
		data->before_error[i] = sleep_stats_read_smem(subsystems[i].host, subsystems[i].item,
							   &data->before_subsystem[i]);
	for (i = 0; i < data->region.config->num_records; i++) {
		if (sleep_stats_read(&data->region, i, &data->before_system[i]))
			data->system_valid = false;
	}
	data->capture_started = true;
unlock:
	mutex_unlock(&sleep_stats_mutex);
	return 0;
}

static int subsystem_stats_resume(struct device *device)
{
	struct sleep_stats_data *data = dev_get_drvdata(device);
	int i;

	mutex_lock(&sleep_stats_mutex);
	if (!subsystem_stats_debug_on || !data->capture_started)
		goto unlock;
	for (i = 0; i < ARRAY_SIZE(subsystems); i++)
		data->after_error[i] = sleep_stats_read_smem(subsystems[i].host, subsystems[i].item,
							  &data->after_subsystem[i]);
	for (i = 0; i < data->region.config->num_records; i++) {
		if (sleep_stats_read(&data->region, i, &data->after_system[i]))
			data->system_valid = false;
	}
	data->snapshot_ready = true;
	data->capture_started = false;
unlock:
	mutex_unlock(&sleep_stats_mutex);
	return 0;
}

static const struct stats_config rpmh_data = {
	.offset_addr = 0x4,
	.ddr_offset_addr = 0x1c,
	.num_records = 3,
};

static const struct stats_config rpm_data = {
	.offset_addr = 0x14,
	.num_records = 2,
	.appended_stats_avail = true,
};

static const struct of_device_id subsystem_stats_table[] = {
	{ .compatible = "qcom,subsystem-sleep-stats", .data = &rpmh_data },
	{ .compatible = "qcom,subsystem-sleep-stats-v2", .data = &rpm_data },
	{}
};
MODULE_DEVICE_TABLE(of, subsystem_stats_table);

static const struct dev_pm_ops subsystem_stats_pm_ops = {
	.suspend_late = subsystem_stats_suspend,
	.resume_early = subsystem_stats_resume,
};

static struct platform_driver subsystem_sleep_stats_driver = {
	.probe = subsystem_stats_probe,
	.driver = {
		.name = "subsystem_sleep_stats",
		.of_match_table = subsystem_stats_table,
		.pm = &subsystem_stats_pm_ops,
	},
};
module_platform_driver(subsystem_sleep_stats_driver);

MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("Qualcomm Technologies, Inc. (QTI) subsystem sleep stats driver");

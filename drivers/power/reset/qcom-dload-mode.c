// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2020, 2021 The Linux Foundation. All rights reserved. */

#include <linux/firmware/qcom/qcom_scm.h>
#include <linux/io.h>
#include <linux/kobject.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of_address.h>
#include <linux/panic_notifier.h>
#include <linux/platform_device.h>
#include <linux/qcom-dload-mode.h>
#include <linux/reboot.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/suspend.h>
#include <linux/syscore_ops.h>
#include <soc/qcom/minidump.h>

#define DLOAD_NODUMP 0x00
#define DLOAD_EDL 0x01
#define DLOAD_FULL 0x10
#define DLOAD_MINI 0x20
#define DLOAD_BOTH (DLOAD_FULL | DLOAD_MINI)
#define DLOAD_DEST_QPST 0
#define DLOAD_DEST_EMMC 2
#define DLOAD_RESET_RTC 0x80000005
#define DLOAD_RESET_TWM 0x80000006

struct qcom_dload {
	struct kobject kobj;
	struct notifier_block panic_nb;
	struct notifier_block reboot_nb;
	struct notifier_block restart_nb;
	void __iomem *destination;
	u32 previous_mode;
	u32 current_mode;
	u32 reset_type;
	bool in_panic;
	bool stopping;
};

static DEFINE_MUTEX(dload_mode_lock);
static struct qcom_dload *active_dload;
static bool enable_dump = true;
static u32 dump_mode = DLOAD_FULL;

static int set_download_mode(struct qcom_dload *dload, u32 mode, bool retain)
{
	int ret;

	if ((mode & DLOAD_MINI) && !msm_minidump_enabled()) {
		mode &= ~DLOAD_MINI;
		if (!mode)
			return -ENODEV;
	}
	ret = qcom_scm_dload_set(mode, retain);
	if (!ret)
		WRITE_ONCE(dload->current_mode, mode);
	return ret;
}

int get_dump_mode(void)
{
	return READ_ONCE(dump_mode);
}
EXPORT_SYMBOL(get_dump_mode);

static int param_set_download_mode(const char *value, const struct kernel_param *param)
{
	bool enable;
	int ret;

	ret = kstrtobool(value, &enable);
	if (ret)
		return ret;
	mutex_lock(&dload_mode_lock);
	if (active_dload) {
		ret = set_download_mode(active_dload, enable ? dump_mode : DLOAD_NODUMP, false);
		if (ret)
			goto unlock;
		if (enable)
			WRITE_ONCE(dump_mode, active_dload->current_mode);
	}
	WRITE_ONCE(enable_dump, enable);
unlock:
	mutex_unlock(&dload_mode_lock);
	if (!ret && !enable && qcom_scm_is_available())
		ret = qcom_scm_sdi_disable();
	return ret;
}

static int param_get_download_mode(char *buffer, const struct kernel_param *param)
{
	return sysfs_emit(buffer, "%u\n", READ_ONCE(enable_dump));
}

static const struct kernel_param_ops download_mode_ops = {
	.set = param_set_download_mode,
	.get = param_get_download_mode,
};
module_param_cb(download_mode, &download_mode_ops, NULL, 0644);
MODULE_PARM_DESC(download_mode, "Enable download mode after an unexpected restart");

static ssize_t emmc_dload_show(struct kobject *kobj, struct kobj_attribute *attr, char *buffer)
{
	struct qcom_dload *dload = container_of(kobj, struct qcom_dload, kobj);

	if (!dload->destination)
		return -ENODEV;
	return sysfs_emit(buffer, "%u\n", readl(dload->destination) == DLOAD_DEST_EMMC);
}

static ssize_t emmc_dload_store(struct kobject *kobj, struct kobj_attribute *attr,
			       const char *buffer, size_t count)
{
	struct qcom_dload *dload = container_of(kobj, struct qcom_dload, kobj);
	bool enable;
	int ret;

	if (!dload->destination)
		return -ENODEV;
	ret = kstrtobool(buffer, &enable);
	if (ret)
		return ret;
	writel(enable ? DLOAD_DEST_EMMC : DLOAD_DEST_QPST, dload->destination);
	return count;
}

static ssize_t dload_mode_show(struct kobject *kobj, struct kobj_attribute *attr, char *buffer)
{
	const char *mode = "unknown";

	switch (READ_ONCE(dump_mode)) {
	case DLOAD_FULL:
		mode = "full";
		break;
	case DLOAD_MINI:
		mode = "mini";
		break;
	case DLOAD_BOTH:
		mode = "both";
		break;
	}
	return sysfs_emit(buffer, "DLOAD dump type: %s\n", mode);
}

static ssize_t dload_mode_store(struct kobject *kobj, struct kobj_attribute *attr,
			       const char *buffer, size_t count)
{
	struct qcom_dload *dload = container_of(kobj, struct qcom_dload, kobj);
	u32 mode;
	int ret = 0;

	if (sysfs_streq(buffer, "full"))
		mode = DLOAD_FULL;
	else if (sysfs_streq(buffer, "mini"))
		mode = DLOAD_MINI;
	else if (sysfs_streq(buffer, "both"))
		mode = DLOAD_BOTH;
	else
		return -EINVAL;

	mutex_lock(&dload_mode_lock);
	if (dload->stopping)
		ret = -ENODEV;
	else if (enable_dump)
		ret = set_download_mode(dload, mode, false);
	if (!ret)
		WRITE_ONCE(dump_mode, enable_dump ? dload->current_mode : mode);
	mutex_unlock(&dload_mode_lock);
	return ret ? ret : count;
}

static struct kobj_attribute emmc_dload_attr = __ATTR_RW(emmc_dload);
static struct kobj_attribute dload_mode_attr = __ATTR_RW(dload_mode);
static struct attribute *dload_attrs[] = {
	&emmc_dload_attr.attr,
	&dload_mode_attr.attr,
	NULL,
};
ATTRIBUTE_GROUPS(dload);

static void dload_release(struct kobject *kobj)
{
	kfree(container_of(kobj, struct qcom_dload, kobj));
}

static const struct kobj_type dload_type = {
	.sysfs_ops = &kobj_sysfs_ops,
	.default_groups = dload_groups,
	.release = dload_release,
};

static void qcom_dload_resume(void)
{
	struct qcom_dload *dload = READ_ONCE(active_dload);

	if (dload && !READ_ONCE(dload->stopping))
		qcom_scm_dload_set(READ_ONCE(enable_dump) ? READ_ONCE(dump_mode) : DLOAD_NODUMP, false);
}

static struct syscore_ops dload_syscore_ops = { .resume = qcom_dload_resume };

static int qcom_dload_panic(struct notifier_block *nb, unsigned long action, void *data)
{
	struct qcom_dload *dload = container_of(nb, struct qcom_dload, panic_nb);

	if (!READ_ONCE(dload->stopping)) {
		WRITE_ONCE(dload->in_panic, true);
		if (READ_ONCE(enable_dump) && !qcom_scm_dload_set(READ_ONCE(dump_mode), true))
			WRITE_ONCE(dload->current_mode, READ_ONCE(dump_mode));
	}
	return NOTIFY_DONE;
}

static int qcom_dload_reboot(struct notifier_block *nb, unsigned long action, void *data)
{
	struct qcom_dload *dload = container_of(nb, struct qcom_dload, reboot_nb);
	const char *command = data;
	u32 mode = DLOAD_NODUMP;
	int ret;

	mutex_lock(&dload_mode_lock);
	if (dload->stopping)
		goto unlock;
	dload->reset_type = 0;
	if (READ_ONCE(dload->in_panic) && enable_dump)
		mode = dump_mode;
	if (command && action == SYS_RESTART) {
		if (!strcmp(command, "edl"))
			mode = DLOAD_EDL;
		else if (!strcmp(command, "qcom_dload"))
			mode = dump_mode;
		else if (!strcmp(command, "rtc"))
			dload->reset_type = DLOAD_RESET_RTC;
		else if (!strcmp(command, "twm"))
			dload->reset_type = DLOAD_RESET_TWM;
	}
	ret = set_download_mode(dload, mode, mode != DLOAD_NODUMP);
	if (!ret && (mode || dload->reset_type))
		reboot_mode = REBOOT_WARM;
unlock:
	mutex_unlock(&dload_mode_lock);
	return NOTIFY_DONE;
}

static int qcom_dload_restart(struct notifier_block *nb, unsigned long action, void *data)
{
	struct qcom_dload *dload = container_of(nb, struct qcom_dload, restart_nb);

	if (!READ_ONCE(dload->stopping) &&
	    (reboot_mode == REBOOT_WARM || READ_ONCE(dload->reset_type)))
		qcom_scm_system_reset(READ_ONCE(dload->reset_type));
	return NOTIFY_DONE;
}

static void __iomem *map_dload_destination(void)
{
	struct device_node *node;
	struct resource resource;
	void __iomem *mapping = NULL;

	node = of_find_compatible_node(NULL, NULL, "qcom,msm-imem-dload-type");
	if (!node)
		return NULL;
	if (!of_address_to_resource(node, 0, &resource) && resource_size(&resource) >= sizeof(u32))
		mapping = of_iomap(node, 0);
	of_node_put(node);
	return mapping;
}

static int qcom_dload_probe(struct platform_device *pdev)
{
	struct qcom_dload *dload;
	unsigned int sleep_flags;
	int ret;

	dload = kzalloc(sizeof(*dload), GFP_KERNEL);
	if (!dload)
		return -ENOMEM;
	kobject_init(&dload->kobj, &dload_type);
	ret = qcom_scm_dload_get(&dload->previous_mode);
	if (ret)
		goto put_kobject;
	dload->destination = map_dload_destination();
	dload->panic_nb.notifier_call = qcom_dload_panic;
	dload->panic_nb.priority = INT_MAX;
	dload->reboot_nb.notifier_call = qcom_dload_reboot;
	dload->reboot_nb.priority = 255;
	dload->restart_nb.notifier_call = qcom_dload_restart;
	dload->restart_nb.priority = 255;
	ret = atomic_notifier_chain_register(&panic_notifier_list, &dload->panic_nb);
	if (ret)
		goto unmap;
	ret = register_reboot_notifier(&dload->reboot_nb);
	if (ret)
		goto unregister_panic;
	ret = register_restart_handler(&dload->restart_nb);
	if (ret)
		goto unregister_reboot;

	mutex_lock(&dload_mode_lock);
	if (active_dload)
		ret = -EBUSY;
	else {
		ret = set_download_mode(dload, enable_dump ? dump_mode : DLOAD_NODUMP, false);
		if (!ret)
			WRITE_ONCE(active_dload, dload);
	}
	mutex_unlock(&dload_mode_lock);
	if (ret)
		goto unregister_restart;
	if (!enable_dump)
		qcom_scm_sdi_disable();

	sleep_flags = lock_system_sleep();
	register_syscore_ops(&dload_syscore_ops);
	unlock_system_sleep(sleep_flags);
	ret = kobject_add(&dload->kobj, kernel_kobj, "dload");
	if (ret)
		goto unregister_syscore;
	platform_set_drvdata(pdev, dload);
	return 0;

unregister_syscore:
	sleep_flags = lock_system_sleep();
	unregister_syscore_ops(&dload_syscore_ops);
	unlock_system_sleep(sleep_flags);
	mutex_lock(&dload_mode_lock);
	WRITE_ONCE(dload->stopping, true);
	WRITE_ONCE(active_dload, NULL);
	qcom_scm_dload_set(dload->previous_mode, false);
	mutex_unlock(&dload_mode_lock);
unregister_restart:
	unregister_restart_handler(&dload->restart_nb);
unregister_reboot:
	unregister_reboot_notifier(&dload->reboot_nb);
unregister_panic:
	atomic_notifier_chain_unregister(&panic_notifier_list, &dload->panic_nb);
unmap:
	if (dload->destination)
		iounmap(dload->destination);
put_kobject:
	kobject_put(&dload->kobj);
	return ret;
}

static void qcom_dload_remove(struct platform_device *pdev)
{
	struct qcom_dload *dload = platform_get_drvdata(pdev);
	unsigned int sleep_flags;

	mutex_lock(&dload_mode_lock);
	WRITE_ONCE(dload->stopping, true);
	WRITE_ONCE(active_dload, NULL);
	mutex_unlock(&dload_mode_lock);
	kobject_del(&dload->kobj);
	sleep_flags = lock_system_sleep();
	unregister_syscore_ops(&dload_syscore_ops);
	unlock_system_sleep(sleep_flags);
	unregister_restart_handler(&dload->restart_nb);
	unregister_reboot_notifier(&dload->reboot_nb);
	atomic_notifier_chain_unregister(&panic_notifier_list, &dload->panic_nb);
	qcom_scm_dload_set(dload->previous_mode, false);
	if (dload->destination)
		iounmap(dload->destination);
	kobject_put(&dload->kobj);
}

static const struct of_device_id qcom_dload_match[] = {
	{ .compatible = "qcom,dload-mode" },
	{ }
};
MODULE_DEVICE_TABLE(of, qcom_dload_match);

static struct platform_driver qcom_dload_driver = {
	.driver = {
		.name = "qcom-dload-mode",
		.of_match_table = qcom_dload_match,
	},
	.probe = qcom_dload_probe,
	.remove = qcom_dload_remove,
};
module_platform_driver(qcom_dload_driver);

MODULE_DESCRIPTION("Qualcomm download and minidump mode control");
MODULE_LICENSE("GPL v2");

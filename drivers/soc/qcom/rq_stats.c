// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2010-2015, 2017, 2019-2021 The Linux Foundation. All rights reserved.
 * Copyright (c) 2026 Aston kernel contributors.
 */

#include <linux/cpu.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/spinlock.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>
#include <trace/hooks/sched.h>

#define DEFAULT_DEF_TIMER_JIFFIES 5

static DEFINE_RAW_SPINLOCK(rq_lock);
static unsigned long timer_jiffies = DEFAULT_DEF_TIMER_JIFFIES;
static unsigned long last_jiffy;
static u64 timer_started;
static struct kobject *rq_kobj;
static struct workqueue_struct *rq_wq;

static void rq_notify(struct work_struct *work)
{
	sysfs_notify(rq_kobj, NULL, "def_timer_ms");
}
static DECLARE_WORK(rq_notify_work, rq_notify);

static void wakeup_user(void *unused, void *extra)
{
	unsigned long flags, now;

	raw_spin_lock_irqsave(&rq_lock, flags);
	now = jiffies;
	if (now - last_jiffy >= timer_jiffies) {
		last_jiffy = now;
		queue_work(rq_wq, &rq_notify_work);
	}
	raw_spin_unlock_irqrestore(&rq_lock, flags);
}

static ssize_t def_timer_ms_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	unsigned long flags;
	u32 elapsed;

	raw_spin_lock_irqsave(&rq_lock, flags);
	elapsed = div_u64(ktime_get_ns() - timer_started, NSEC_PER_MSEC);
	raw_spin_unlock_irqrestore(&rq_lock, flags);
	return sysfs_emit(buf, "%u\n", elapsed);
}

static ssize_t def_timer_ms_store(struct kobject *kobj, struct kobj_attribute *attr,
				  const char *buf, size_t count)
{
	unsigned long flags;
	unsigned int milliseconds;
	int ret;

	ret = kstrtouint(buf, 0, &milliseconds);
	if (ret)
		return ret;
	raw_spin_lock_irqsave(&rq_lock, flags);
	timer_jiffies = msecs_to_jiffies(milliseconds);
	timer_started = ktime_get_ns();
	raw_spin_unlock_irqrestore(&rq_lock, flags);
	return count;
}

static struct kobj_attribute def_timer_ms_attr =
	__ATTR(def_timer_ms, 0600, def_timer_ms_show, def_timer_ms_store);
static struct attribute *rq_attrs[] = { &def_timer_ms_attr.attr, NULL };
static const struct attribute_group rq_attr_group = { .attrs = rq_attrs };

static int __init msm_rq_stats_init(void)
{
	struct device *cpu;
	int ret;

	if (!IS_ENABLED(CONFIG_SMP))
		return -EPERM;
	cpu = get_cpu_device(0);
	if (!cpu)
		return -ENODEV;
	rq_wq = alloc_ordered_workqueue("rq_stats", WQ_MEM_RECLAIM);
	if (!rq_wq)
		return -ENOMEM;
	rq_kobj = kobject_create_and_add("rq-stats", &cpu->kobj);
	if (!rq_kobj) {
		ret = -ENOMEM;
		goto destroy_queue;
	}
	ret = sysfs_create_group(rq_kobj, &rq_attr_group);
	if (ret)
		goto put_kobj;
	ret = register_trace_android_vh_jiffies_update(wakeup_user, NULL);
	if (ret)
		goto remove_group;
	kobject_uevent(rq_kobj, KOBJ_ADD);
	return 0;
remove_group:
	sysfs_remove_group(rq_kobj, &rq_attr_group);
put_kobj:
	kobject_put(rq_kobj);
destroy_queue:
	destroy_workqueue(rq_wq);
	return ret;
}
module_init(msm_rq_stats_init);

static void __exit msm_rq_stats_exit(void)
{
	unregister_trace_android_vh_jiffies_update(wakeup_user, NULL);
	tracepoint_synchronize_unregister();
	cancel_work_sync(&rq_notify_work);
	sysfs_remove_group(rq_kobj, &rq_attr_group);
	kobject_put(rq_kobj);
	destroy_workqueue(rq_wq);
}
module_exit(msm_rq_stats_exit);

MODULE_DESCRIPTION("QCOM jiffies-driven rq-stats notification timer");
MODULE_LICENSE("GPL v2");

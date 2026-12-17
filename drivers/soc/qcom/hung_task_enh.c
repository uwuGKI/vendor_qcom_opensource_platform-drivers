// SPDX-License-Identifier: GPL-2.0-only

/*
 * Copyright (c) 2021, The Linux Foundation. All rights reserved.
 * Copyright (c) 2022 Qualcomm Innovation Center, Inc. All rights reserved.
 */

#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/overflow.h>
#include <linux/pid.h>
#include <linux/sched/signal.h>
#include <linux/sysctl.h>
#include <linux/xarray.h>

#include <trace/hooks/hung_task.h>
#include <trace/hooks/sched.h>

#define DEFAULT_MAX_IOWAIT_TASK 5

enum {
	TASK_DEFAULT = 0,
	TASK_IN_WHITELIST,
	TASK_IN_BLACKLIST,
};

enum {
	HUNG_TASK_MODE_WHITELIST = 0,
	HUNG_TASK_MODE_BLACKLIST,
};

/**
 * struct hung_task_enh_data
 * @read_pid: PID of the process will be read
 * @global_detect_mode: The global detect mode switch, 0-Whitelist/1-Blacklist
 * @curr_iowait_task_cnt: Count the number of iowait processes in one scan cycle
 * @max_iowait_task_cnt: Max number of iowait processes
 * @curr_iowait_timeout_cnt: Count how many times the iowait condition is met
 * @max_iowait_timeout_cnt: Max times of the iowait condition is met
 * @ctl_table_hdr: hung_task_enh ctl table header
 */
struct hung_task_enh_data {
	int read_pid;
	int global_detect_mode;
	int curr_iowait_task_cnt;
	int max_iowait_task_cnt;
	int curr_iowait_timeout_cnt;
	int max_iowait_timeout_cnt;
	struct ctl_table_header *ctl_table_hdr;
};

static struct hung_task_enh_data hung_task_enh;
static DEFINE_XARRAY_FLAGS(hung_task_states, XA_FLAGS_LOCK_IRQ);

static unsigned int task_detect_status(struct task_struct *task)
{
	void *entry;
	unsigned int status;

	rcu_read_lock();
	entry = xa_load(&hung_task_states, (unsigned long)task);
	status = entry ? xa_to_value(entry) : TASK_DEFAULT;
	rcu_read_unlock();
	return status;
}

static void free_task_detect_status(void *ignore, struct task_struct *task)
{
	xa_erase(&hung_task_states, (unsigned long)task);
}

static void qcom_before_check_tasks(void *ignore, struct task_struct *t, unsigned long timeout,
							bool *need_check)
{
	unsigned int status = task_detect_status(t);
	int mode = READ_ONCE(hung_task_enh.global_detect_mode);
	unsigned long duration, last_switch;
	unsigned int state;

	if ((mode == HUNG_TASK_MODE_WHITELIST && status != TASK_IN_WHITELIST) ||
	    (mode == HUNG_TASK_MODE_BLACKLIST && status == TASK_IN_BLACKLIST)) {
		*need_check = false;
		return;
	}

	*need_check = true;

	if (check_mul_overflow(timeout, (unsigned long)HZ, &duration))
		return;
	state = READ_ONCE(t->__state);
	last_switch = READ_ONCE(t->last_switch_time);
	if (unlikely(t->in_iowait) && (state == TASK_UNINTERRUPTIBLE ||
	    state == TASK_STOPPED || state == TASK_TRACED) && last_switch &&
	    time_is_before_jiffies(last_switch + duration) &&
	    READ_ONCE(t->mm) && t == t->group_leader &&
	    hung_task_enh.curr_iowait_task_cnt < INT_MAX)
		hung_task_enh.curr_iowait_task_cnt++;
}

static void qcom_check_tasks_done(void *ignore, void *extra)
{
	int max_tasks = READ_ONCE(hung_task_enh.max_iowait_task_cnt);
	int max_timeouts = READ_ONCE(hung_task_enh.max_iowait_timeout_cnt);

	if (hung_task_enh.curr_iowait_task_cnt >= max_tasks) {
		if (hung_task_enh.curr_iowait_timeout_cnt < INT_MAX)
			hung_task_enh.curr_iowait_timeout_cnt++;
	} else {
		hung_task_enh.curr_iowait_timeout_cnt = 0;
	}

	if (max_timeouts && hung_task_enh.curr_iowait_timeout_cnt >= max_timeouts)
		panic("Detect IO wait too long time for multiple tasks!\n");

	hung_task_enh.curr_iowait_task_cnt = 0;
}

static DEFINE_MUTEX(readpid_mutex);
static int read_pid_handler(const struct ctl_table *table, int write,
			    void *buffer, size_t *lenp, loff_t *ppos)
{
	int ret;

	mutex_lock(&readpid_mutex);
	ret = proc_dointvec_minmax(table, write, buffer, lenp, ppos);
	mutex_unlock(&readpid_mutex);

	return ret;
}

static int hung_task_handler(const struct ctl_table *table, int write,
			     void *buffer, size_t *lenp, loff_t *ppos)
{
	int ret;
	struct task_struct *task;
	unsigned int status;
	void *previous;
	int pid_and_val[2] = {-1, -1};

	struct ctl_table tmp = {
		.data	= &pid_and_val,
		.maxlen	= sizeof(pid_and_val),
		.mode	= table->mode,
	};

	mutex_lock(&readpid_mutex);

	if (!write) {
		rcu_read_lock();
		task = get_pid_task(find_vpid(hung_task_enh.read_pid),
				PIDTYPE_PID);
		rcu_read_unlock();
		if (!task) {
			ret = -ENOENT;
			goto unlock_mutex;
		}
		pid_and_val[0] = hung_task_enh.read_pid;
		pid_and_val[1] = task_detect_status(task);
		ret = proc_dointvec(&tmp, write, buffer, lenp, ppos);
		goto put_task;
	}

	ret = proc_dointvec(&tmp, write, buffer, lenp, ppos);
	if (ret)
		goto unlock_mutex;

	if (pid_and_val[0] <= 0 || pid_and_val[1] < 0 || pid_and_val[1] > 1) {
		ret = -ENOENT;
		goto unlock_mutex;
	}

	rcu_read_lock();
	task = get_pid_task(find_vpid(pid_and_val[0]), PIDTYPE_PID);
	rcu_read_unlock();
	if (!task) {
		ret = -ENOENT;
		goto unlock_mutex;
	}

	if (pid_and_val[1] == 1) {
		if (READ_ONCE(hung_task_enh.global_detect_mode) == HUNG_TASK_MODE_WHITELIST)
			status = TASK_IN_WHITELIST;
		else
			status = TASK_IN_BLACKLIST;
		previous = xa_store(&hung_task_states, (unsigned long)task,
				    xa_mk_value(status), GFP_KERNEL);
		ret = xa_err(previous);
	} else {
		xa_erase(&hung_task_states, (unsigned long)task);
	}

put_task:
	put_task_struct(task);
unlock_mutex:
	mutex_unlock(&readpid_mutex);

	return ret;
}

static const struct ctl_table hung_task_table[] = {
	{
		.procname	= "global_detect_mode",
		.data		= &hung_task_enh.global_detect_mode,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= SYSCTL_ZERO,
		.extra2		= SYSCTL_ONE,
	},
	{
		.procname	= "per_task_detect_mode",
		.data		= (int *) 0,
		.maxlen		= sizeof(unsigned int) * 2,
		.mode		= 0644,
		.proc_handler	= hung_task_handler,
	},
	{
		.procname	= "max_iowait_timeout_cnt",
		.data		= &hung_task_enh.max_iowait_timeout_cnt,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= SYSCTL_ZERO,
		.extra2		= SYSCTL_INT_MAX,
	},
	{
		.procname	= "max_iowait_task_cnt",
		.data		= &hung_task_enh.max_iowait_task_cnt,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= SYSCTL_ONE,
		.extra2		= SYSCTL_INT_MAX,
	},
	{
		.procname	= "read_pid",
		.data		= &hung_task_enh.read_pid,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= read_pid_handler,
		.extra1		= SYSCTL_ONE,
		.extra2		= SYSCTL_INT_MAX,
	},
};

static int __init hung_task_enh_init(void)
{
	int ret;

	hung_task_enh.max_iowait_task_cnt = DEFAULT_MAX_IOWAIT_TASK;
	ret = register_trace_android_vh_free_task(free_task_detect_status, NULL);
	if (ret)
		return ret;

	ret = register_trace_android_vh_check_uninterruptible_tasks(
						qcom_before_check_tasks, NULL);
	if (ret)
		goto unregister_free_task;

	ret = register_trace_android_vh_check_uninterruptible_tasks_dn(
						qcom_check_tasks_done, NULL);
	if (ret) {
		unregister_trace_android_vh_check_uninterruptible_tasks(
						qcom_before_check_tasks, NULL);
		goto unregister_free_task;
	}

	hung_task_enh.ctl_table_hdr = register_sysctl("hung_task_enh", hung_task_table);
	if (!hung_task_enh.ctl_table_hdr) {
		unregister_trace_android_vh_check_uninterruptible_tasks(
						qcom_before_check_tasks, NULL);
		unregister_trace_android_vh_check_uninterruptible_tasks_dn(
						qcom_check_tasks_done, NULL);
		ret = -ENOMEM;
		goto unregister_free_task;
	}

	return 0;
unregister_free_task:
	unregister_trace_android_vh_free_task(free_task_detect_status, NULL);
	tracepoint_synchronize_unregister();
	xa_destroy(&hung_task_states);
	return ret;
}
module_init(hung_task_enh_init);

static void __exit hung_task_enh_exit(void)
{
	unregister_sysctl_table(hung_task_enh.ctl_table_hdr);
	unregister_trace_android_vh_check_uninterruptible_tasks(
						qcom_before_check_tasks, NULL);
	unregister_trace_android_vh_check_uninterruptible_tasks_dn(
						qcom_check_tasks_done, NULL);
	unregister_trace_android_vh_free_task(free_task_detect_status, NULL);
	tracepoint_synchronize_unregister();
	xa_destroy(&hung_task_states);
}
module_exit(hung_task_enh_exit);

MODULE_DESCRIPTION("QCOM Hung Task Enhancement");
MODULE_LICENSE("GPL v2");

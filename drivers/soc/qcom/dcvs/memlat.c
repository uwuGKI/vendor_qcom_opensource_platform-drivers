// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2020-2021, The Linux Foundation. All rights reserved.
 */

#define pr_fmt(fmt) "qcom-memlat: " fmt

#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/delay.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/interrupt.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/slab.h>
#include <linux/irq.h>
#include <linux/cpu_pm.h>
#include <linux/cpu.h>
#include <linux/of_fdt.h>
#include <linux/of_device.h>
#include <linux/of_platform.h>
#include <linux/hrtimer.h>
#include <linux/math64.h>
#include <linux/completion.h>
#include <asm/smp_plat.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <trace/hooks/sched.h>
#include <linux/cpufreq.h>
#include <soc/qcom/dcvs.h>
#include <soc/qcom/pmu_lib.h>
#include <linux/scmi_protocol.h>
#include <linux/scmi_memlat.h>
#include "memlat.h"
#define CREATE_TRACE_POINTS
#include "trace-dcvs.h"

#define MAX_MEMLAT_GRPS	NUM_DCVS_HW_TYPES
#define FP_NAME		"memlat_fp"
#define MAX_SPM_WINDOW_SIZE 20U
#define MISS_DELTA_PCT_THRES 30U
#define SPM_CPU_FREQ_IGN 200U
#define CPUCP_MAX_FREQ_ROWS	14U


enum common_ev_idx {
	INST_IDX,
	CYC_IDX,
	FE_STALL_IDX,
	BE_STALL_IDX,
	NUM_COMMON_EVS
};

enum grp_ev_idx {
	MISS_IDX,
	WB_IDX,
	ACC_IDX,
	NUM_GRP_EVS
};

enum mon_type {
	SAMPLING_MON	= BIT(0),
	THREADLAT_MON	= BIT(1),
	CPUCP_MON	= BIT(2),
	NUM_MON_TYPES
};

#define SAMPLING_VOTER	max(num_possible_cpus(), 8U)
#define NUM_FP_VOTERS	(SAMPLING_VOTER + 1)

/* The root owns the storage and waits for sysfs references before freeing it. */
struct memlat_kobject {
	struct kobject kobj;
	struct completion released;
	bool initialized;
};

struct cpu_ctrs {
	u64				common_ctrs[NUM_COMMON_EVS];
	u64				grp_ctrs[MAX_MEMLAT_GRPS][NUM_GRP_EVS];
};

struct cpu_stats {
	struct cpu_ctrs			prev;
	struct cpu_ctrs			curr;
	struct cpu_ctrs			delta;
	struct qcom_pmu_data		raw_ctrs;
	bool				seeded;
	bool				idle_sample;
	ktime_t				sample_ts;
	ktime_t				last_sample_ts;
	spinlock_t			ctrs_lock;
	u32				freq_mhz;
	u32				fe_stall_pct;
	u32				be_stall_pct;
	u32				ipm[MAX_MEMLAT_GRPS];
	u32				wb_pct[MAX_MEMLAT_GRPS];
	u32				spm[MAX_MEMLAT_GRPS];
};

struct cpufreq_memfreq_map {
	unsigned int			cpufreq_mhz;
	unsigned int			memfreq_khz;
};

/* cur_freq is maintained by sampling algorithm only */
struct memlat_mon {
	struct device			*dev;
	struct memlat_group		*memlat_grp;
	enum mon_type			type;
	u32				cpus_mpidr;
	cpumask_t			cpus;
	struct cpufreq_memfreq_map	*freq_map;
	u32				freq_map_len;
	u32				ipm_ceil;
	u32				fe_stall_floor;
	u32				be_stall_floor;
	u32				freq_scale_pct;
	u32				freq_scale_ceil_mhz;
	u32				freq_scale_floor_mhz;
	u32				wb_pct_thres;
	u32				wb_filter_ipm;
	u32				min_freq;
	u32				max_freq;
	u32				mon_min_freq;
	u32				mon_max_freq;
	u32				cur_freq;
	struct memlat_kobject		sysfs;
	bool				is_compute;
	u32				index;
	u32			spm_enable_voting;
	u32			spm_thres;
	u32			spm_drop_pct;
	u32			spm_window_size;
	u32			spm_sampled_max_spm[MAX_SPM_WINDOW_SIZE];
	u32			spm_sampled_max_cpu_freq[MAX_SPM_WINDOW_SIZE];
	u32			spm_sampled_spm_idx;
	u32			spm_vote_inc_steps;
	u32			spm_max_vote;
	u32			spm_disable_spm_value;
	u64			spm_prev_max_miss;
};

struct memlat_group {
	struct device			*dev;
	struct kobject			*dcvs_kobj;
	enum dcvs_hw_type		hw_type;
	enum dcvs_path_type		sampling_path_type;
	bool				cpucp_enabled;
	u32				sampling_cur_freq;
	u32				adaptive_cur_freq;
	u32				adaptive_high_freq;
	u32				adaptive_low_freq;
	bool				fp_voting_enabled;
	u32				fp_freq;
	u32				*fp_votes;
	u32				grp_ev_ids[NUM_GRP_EVS];
	struct memlat_mon		*mons;
	u32				num_mons;
	u32				num_inited_mons;
	bool				voter_registered;
	struct memlat_kobject		sysfs;
};

struct memlat_dev_data {
	struct device			*dev;
	struct memlat_kobject		sysfs;
	u32				common_ev_ids[NUM_COMMON_EVS];
	u32				cpus_mpidr;
	struct work_struct		work;
	struct workqueue_struct		*memlat_wq;
	u32				sample_ms;
	struct hrtimer			timer;
	ktime_t				last_update_ts;
	ktime_t				last_jiffy_ts;
	struct memlat_group		*groups[MAX_MEMLAT_GRPS];
	int				num_grps;
	bool				fp_enabled;
	bool				sampling_enabled;
	bool				tick_registered;
	bool				jiffies_registered;
	bool				idle_registered;
	bool				inited;
/* CPUCP related struct fields */
	const struct scmi_memlat_vendor_ops *memlat_ops;
	struct scmi_protocol_handle	*ph;
	struct scmi_device		*scmi_owner;
	bool				cpucp_started;
	u32				cpucp_sample_ms;
	u32				cpucp_log_level;
	unsigned int    *max_cpu_freq_array;
};

static struct memlat_dev_data		*memlat_data;
static DEFINE_PER_CPU(struct cpu_stats *, sampling_stats);
static DEFINE_MUTEX(memlat_lock);

struct qcom_memlat_attr {
	struct attribute		attr;
	ssize_t (*show)(struct kobject *kobj, struct attribute *attr,
			char *buf);
	ssize_t (*store)(struct kobject *kobj, struct attribute *attr,
			const char *buf, size_t count);
};

#define to_memlat_attr(_attr) \
	container_of(_attr, struct qcom_memlat_attr, attr)
#define to_memlat_mon(k) container_of(k, struct memlat_mon, sysfs.kobj)
#define to_memlat_grp(k) container_of(k, struct memlat_group, sysfs.kobj)

#define MEMLAT_ATTR_RW(_name)						\
static struct qcom_memlat_attr _name =					\
__ATTR(_name, 0644, show_##_name, store_##_name)			\

#define MEMLAT_ATTR_RO(_name)						\
static struct qcom_memlat_attr _name =					\
__ATTR(_name, 0444, show_##_name, NULL)					\

#define show_attr(name)							\
static ssize_t show_##name(struct kobject *kobj,			\
			struct attribute *attr, char *buf)		\
{									\
	struct memlat_mon *mon = to_memlat_mon(kobj);			\
	return scnprintf(buf, PAGE_SIZE, "%u\n", mon->name);		\
}									\

#define store_attr(name, _min, _max)					\
static ssize_t store_##name(struct kobject *kobj,			\
			struct attribute *attr, const char *buf,	\
			size_t count)					\
{									\
	int ret;							\
	unsigned int val;						\
	struct memlat_mon *mon = to_memlat_mon(kobj);			\
	struct memlat_group *grp = mon->memlat_grp;			\
	const struct scmi_memlat_vendor_ops *ops = memlat_data->memlat_ops;	\
	ret = kstrtouint(buf, 10, &val);				\
	if (ret < 0)							\
		return ret;						\
	val = max(val, _min);						\
	val = min(val, _max);						\
	if (mon->type & CPUCP_MON && ops) {					\
		ret = ops->name(memlat_data->ph, grp->hw_type,		\
				mon->index, val);			\
		if (ret < 0) {						\
			pr_err("failed to set mon tunable :%d\n", ret);	\
			return ret;					\
		}							\
	}								\
	mon->name = val;						\
	return count;							\
}									\

#define show_grp_attr(name)						\
static ssize_t show_##name(struct kobject *kobj,			\
			struct attribute *attr, char *buf)		\
{									\
	struct memlat_group *grp = to_memlat_grp(kobj);			\
	return scnprintf(buf, PAGE_SIZE, "%u\n", grp->name);		\
}									\

#define store_grp_attr(name, _min, _max)				\
static ssize_t store_##name(struct kobject *kobj,			\
			struct attribute *attr, const char *buf,	\
			size_t count)					\
{									\
	int ret;							\
	unsigned int val;						\
	struct memlat_group *grp = to_memlat_grp(kobj);			\
	const struct scmi_memlat_vendor_ops *ops = memlat_data->memlat_ops;	\
	ret = kstrtouint(buf, 10, &val);				\
	if (ret < 0)							\
		return ret;						\
	val = max(val, _min);						\
	val = min(val, _max);						\
	if (grp->cpucp_enabled && ops) {					\
		ret = ops->name(memlat_data->ph, grp->hw_type,		\
				0, val);				\
		if (ret < 0) {						\
			pr_err("failed to set grp tunable :%d\n", ret);	\
			return ret;					\
		}							\
	}								\
	grp->name = val;						\
	return count;							\
}									\

static ssize_t store_min_freq(struct kobject *kobj,
			struct attribute *attr, const char *buf,
			size_t count)
{
	int ret;
	unsigned int freq;
	struct memlat_mon *mon = to_memlat_mon(kobj);
	struct memlat_group *grp = mon->memlat_grp;
	const struct scmi_memlat_vendor_ops *ops = memlat_data->memlat_ops;

	ret = kstrtouint(buf, 10, &freq);
	if (ret < 0)
		return ret;
	freq = max(freq, mon->mon_min_freq);
	freq = min(freq, mon->max_freq);

	if (mon->type & CPUCP_MON && ops) {
		ret = ops->min_freq(memlat_data->ph, grp->hw_type,
				    mon->index, freq);
		if (ret < 0) {
			pr_err("failed to set min_freq :%d\n", ret);
			return ret;
		}
	}

	mon->min_freq = freq;
	return count;
}

static ssize_t store_max_freq(struct kobject *kobj,
			struct attribute *attr, const char *buf,
			size_t count)
{
	int ret;
	unsigned int freq;
	struct memlat_mon *mon = to_memlat_mon(kobj);
	struct memlat_group *grp = mon->memlat_grp;
	const struct scmi_memlat_vendor_ops *ops = memlat_data->memlat_ops;

	ret = kstrtouint(buf, 10, &freq);
	if (ret < 0)
		return ret;
	freq = max(freq, mon->min_freq);
	freq = min(freq, mon->mon_max_freq);

	if (mon->type & CPUCP_MON && ops) {
		ret = ops->max_freq(memlat_data->ph, grp->hw_type,
				    mon->index, freq);
		if (ret < 0) {
			pr_err("failed to set max_freq :%d\n", ret);
			return ret;
		}
	}

	mon->max_freq = freq;
	return count;
}

static ssize_t show_freq_map(struct kobject *kobj,
			struct attribute *attr, char *buf)
{
	struct memlat_mon *mon = to_memlat_mon(kobj);
	struct cpufreq_memfreq_map *map = mon->freq_map;
	unsigned int cnt = 0;

	cnt += scnprintf(buf, PAGE_SIZE, "CPU freq (MHz)\tMem freq (kHz)\n");

	while (map->cpufreq_mhz && cnt < PAGE_SIZE) {
		cnt += scnprintf(buf + cnt, PAGE_SIZE - cnt, "%14u\t%14u\n",
				map->cpufreq_mhz, map->memfreq_khz);
		map++;
	}
	if (cnt < PAGE_SIZE)
		cnt += scnprintf(buf + cnt, PAGE_SIZE - cnt, "\n");

	return cnt;
}

#define MIN_SAMPLE_MS	4U
#define MAX_SAMPLE_MS	1000U
static ssize_t store_sample_ms(struct kobject *kobj,
			struct attribute *attr, const char *buf,
			size_t count)
{
	int ret;
	unsigned int val;

	ret = kstrtouint(buf, 10, &val);
	if (ret < 0)
		return ret;
	val = max(val, MIN_SAMPLE_MS);
	val = min(val, MAX_SAMPLE_MS);

	WRITE_ONCE(memlat_data->sample_ms, val);

	return count;
}

static ssize_t show_sample_ms(struct kobject *kobj,
			struct attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%u\n", memlat_data->sample_ms);
}

static ssize_t store_cpucp_sample_ms(struct kobject *kobj,
				     struct attribute *attr, const char *buf,
				     size_t count)
{
	int ret, i;
	unsigned int val;
	const struct scmi_memlat_vendor_ops *ops = memlat_data->memlat_ops;
	struct memlat_group *grp;

	if (!ops)
		return -ENODEV;

	for (i = 0; i < MAX_MEMLAT_GRPS; i++) {
		grp = memlat_data->groups[i];
		if (grp && grp->cpucp_enabled)
			break;
	}
	if (i == MAX_MEMLAT_GRPS)
		return count;

	ret = kstrtouint(buf, 10, &val);
	if (ret < 0)
		return ret;
	val = max(val, MIN_SAMPLE_MS);
	val = min(val, MAX_SAMPLE_MS);

	ret = ops->sample_ms(memlat_data->ph, val);
	if (ret < 0) {
		pr_err("Failed to set cpucp sample ms :%d\n", ret);
		return ret;
	}

	memlat_data->cpucp_sample_ms = val;
	return count;
}

static ssize_t show_cpucp_sample_ms(struct kobject *kobj,
				    struct attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%u\n", memlat_data->cpucp_sample_ms);
}

static ssize_t store_cpucp_log_level(struct kobject *kobj,
				     struct attribute *attr, const char *buf,
				     size_t count)
{
	int ret, i;
	unsigned int val;
	const struct scmi_memlat_vendor_ops *ops = memlat_data->memlat_ops;
	struct memlat_group *grp;

	if (!ops)
		return -ENODEV;

	for (i = 0; i < MAX_MEMLAT_GRPS; i++) {
		grp = memlat_data->groups[i];
		if (grp && grp->cpucp_enabled)
			break;
	}
	if (i == MAX_MEMLAT_GRPS)
		return count;

	ret = kstrtouint(buf, 10, &val);
	if (ret < 0)
		return ret;

	ret = ops->set_log_level(memlat_data->ph, val);
	if (ret < 0) {
		pr_err("failed to configure log_level, ret = %d\n", ret);
		return ret;
	}

	memlat_data->cpucp_log_level = val;
	return count;
}

#define MIN_SPM_WINDOW_SIZE 1U
static ssize_t store_spm_window_size(struct kobject *kobj,
			struct attribute *attr, const char *buf,
			size_t count)
{
	int ret;
	u32 spm_window_size;
	struct memlat_mon *mon = to_memlat_mon(kobj);

	ret = kstrtouint(buf, 10, &spm_window_size);
	if (ret < 0)
		return ret;
	spm_window_size = max(spm_window_size, MIN_SPM_WINDOW_SIZE);
	spm_window_size = min(spm_window_size, MAX_SPM_WINDOW_SIZE);
	mon->spm_window_size = spm_window_size;
	mon->spm_sampled_spm_idx = 0;
	memset(mon->spm_sampled_max_spm, 0, sizeof(mon->spm_sampled_max_spm));
	memset(mon->spm_sampled_max_cpu_freq, 0,
	       sizeof(mon->spm_sampled_max_cpu_freq));
	return count;
}

#define MIN_SPM_DROP_PCT 1U
#define MAX_SPM_DROP_PCT 100U
static ssize_t store_spm_drop_pct(struct kobject *kobj,
			struct attribute *attr, const char *buf,
			size_t count)
{
	int ret;
	u32 spm_drop_pct;
	struct memlat_mon *mon = to_memlat_mon(kobj);

	ret = kstrtouint(buf, 10, &spm_drop_pct);
	if (ret < 0)
		return ret;
	spm_drop_pct = max(spm_drop_pct, MIN_SPM_DROP_PCT);
	spm_drop_pct = min(spm_drop_pct, MAX_SPM_DROP_PCT);
	mon->spm_drop_pct = spm_drop_pct;
	mon->spm_disable_spm_value = mon->spm_thres -
				mult_frac(mon->spm_thres, mon->spm_drop_pct, 100);

	return count;
}

#define MIN_SPM_THRES 1U
#define MAX_SPM_THRES 1000U
static ssize_t store_spm_thres(struct kobject *kobj,
			struct attribute *attr, const char *buf,
			size_t count)
{
	int ret;
	u32 spm_thres;
	struct memlat_mon *mon = to_memlat_mon(kobj);

	ret = kstrtouint(buf, 10, &spm_thres);
	if (ret < 0)
		return ret;
	spm_thres = max(spm_thres, MIN_SPM_THRES);
	spm_thres = min(spm_thres, MAX_SPM_THRES);
	mon->spm_thres = spm_thres;
	if (mon->spm_thres < MAX_SPM_THRES)
		mon->spm_enable_voting = 1;
	else
		mon->spm_enable_voting = 0;
	mon->spm_disable_spm_value = mon->spm_thres -
				mult_frac(mon->spm_thres, mon->spm_drop_pct, 100);
	return count;
}
static ssize_t store_spm_max_vote(struct kobject *kobj,
			struct attribute *attr, const char *buf,
			size_t count)
{
	int ret;
	u32 spm_max_vote;
	struct memlat_mon *mon = to_memlat_mon(kobj);

	ret = kstrtouint(buf, 10, &spm_max_vote);
	if (ret < 0)
		return ret;
	spm_max_vote = max(spm_max_vote, mon->min_freq);
	spm_max_vote = min(spm_max_vote, mon->max_freq);
	mon->spm_max_vote = spm_max_vote;
	return count;
}

static ssize_t show_cpucp_log_level(struct kobject *kobj,
				    struct attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%u\n", memlat_data->cpucp_log_level);
}

static ssize_t store_flush_cpucp_log(struct kobject *kobj,
				     struct attribute *attr, const char *buf,
				     size_t count)
{
	int ret;
	const struct scmi_memlat_vendor_ops *ops = memlat_data->memlat_ops;

	if (!ops)
		return -ENODEV;

	ret = ops->flush_cpucp_log(memlat_data->ph);
	if (ret < 0) {
		pr_err("failed to flush cpucp log, ret = %d\n", ret);
		return ret;
	}

	return count;
}

static ssize_t show_flush_cpucp_log(struct kobject *kobj,
				    struct attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "Echo here to flush cpucp logs\n");
}

static ssize_t show_hlos_cpucp_offset(struct kobject *kobj,
				      struct attribute *attr, char *buf)
{
	int ret;
	const struct scmi_memlat_vendor_ops *ops = memlat_data->memlat_ops;
	uint64_t cpucp_ts, hlos_ts;

	if (!ops)
		return -ENODEV;

	ret = ops->get_timestamp(memlat_data->ph, &cpucp_ts);
	if (ret < 0) {
		pr_err("failed to get cpucp timestamp\n");
		return ret;
	}

	hlos_ts = ktime_get()/1000;

	return scnprintf(buf, PAGE_SIZE, "%lld\n", (s64)(le64_to_cpu(cpucp_ts) - hlos_ts));
}

static ssize_t show_cur_freq(struct kobject *kobj,
			     struct attribute *attr, char *buf)
{
	const struct scmi_memlat_vendor_ops *ops = memlat_data->memlat_ops;
	struct memlat_mon *mon = to_memlat_mon(kobj);
	struct memlat_group *grp = mon->memlat_grp;
	uint32_t cur_freq;
	int ret;

	if (!(mon->type & CPUCP_MON))
		return scnprintf(buf, PAGE_SIZE, "%u\n", mon->cur_freq);

	if (!ops)
		return -ENODEV;

	ret = ops->get_cur_freq(memlat_data->ph, grp->hw_type, mon->index, &cur_freq);
	if (ret < 0) {
		pr_err("failed to get mon current frequency\n");
		return ret;
	}
	return scnprintf(buf, PAGE_SIZE, "%u\n", le32_to_cpu(cur_freq));
}

static ssize_t show_adaptive_cur_freq(struct kobject *kobj,
				      struct attribute *attr, char *buf)
{
	const struct scmi_memlat_vendor_ops *ops = memlat_data->memlat_ops;
	uint32_t adaptive_cur_freq;
	struct memlat_group *grp = to_memlat_grp(kobj);
	int ret;

	if (!grp->cpucp_enabled)
		return scnprintf(buf, PAGE_SIZE, "%u\n", grp->adaptive_cur_freq);

	if (!ops)
		return -ENODEV;

	ret = ops->get_adaptive_cur_freq(memlat_data->ph, grp->hw_type, 0, &adaptive_cur_freq);
	if (ret < 0) {
		pr_err("failed to get grp adaptive current frequency\n");
		return ret;
	}
	return scnprintf(buf, PAGE_SIZE, "%u\n", le32_to_cpu(adaptive_cur_freq));
}

show_grp_attr(sampling_cur_freq);
show_grp_attr(adaptive_high_freq);
store_grp_attr(adaptive_high_freq, 0U, 8000000U);
show_grp_attr(adaptive_low_freq);
store_grp_attr(adaptive_low_freq, 0U, 8000000U);

show_attr(min_freq);
show_attr(max_freq);
show_attr(ipm_ceil);
store_attr(ipm_ceil, 1U, 50000U);
show_attr(fe_stall_floor);
store_attr(fe_stall_floor, 0U, 100U);
show_attr(be_stall_floor);
store_attr(be_stall_floor, 0U, 100U);
show_attr(freq_scale_pct);
store_attr(freq_scale_pct, 0U, 1000U);
show_attr(wb_pct_thres);
store_attr(wb_pct_thres, 0U, 100U);
show_attr(wb_filter_ipm);
store_attr(wb_filter_ipm, 0U, 50000U);
store_attr(freq_scale_ceil_mhz, 0U, 5000U);
show_attr(freq_scale_ceil_mhz);
store_attr(freq_scale_floor_mhz, 0U, 5000U);
show_attr(freq_scale_floor_mhz);
show_attr(spm_drop_pct);
show_attr(spm_thres);
show_attr(spm_max_vote);
show_attr(spm_window_size);

MEMLAT_ATTR_RW(sample_ms);
MEMLAT_ATTR_RW(cpucp_sample_ms);
MEMLAT_ATTR_RW(cpucp_log_level);
MEMLAT_ATTR_RW(flush_cpucp_log);
MEMLAT_ATTR_RO(hlos_cpucp_offset);

MEMLAT_ATTR_RO(sampling_cur_freq);
MEMLAT_ATTR_RO(adaptive_cur_freq);
MEMLAT_ATTR_RW(adaptive_low_freq);
MEMLAT_ATTR_RW(adaptive_high_freq);

MEMLAT_ATTR_RW(min_freq);
MEMLAT_ATTR_RW(max_freq);
MEMLAT_ATTR_RO(freq_map);
MEMLAT_ATTR_RO(cur_freq);
MEMLAT_ATTR_RW(ipm_ceil);
MEMLAT_ATTR_RW(fe_stall_floor);
MEMLAT_ATTR_RW(be_stall_floor);
MEMLAT_ATTR_RW(freq_scale_pct);
MEMLAT_ATTR_RW(wb_pct_thres);
MEMLAT_ATTR_RW(wb_filter_ipm);
MEMLAT_ATTR_RW(freq_scale_ceil_mhz);
MEMLAT_ATTR_RW(freq_scale_floor_mhz);
MEMLAT_ATTR_RW(spm_thres);
MEMLAT_ATTR_RW(spm_max_vote);
MEMLAT_ATTR_RW(spm_drop_pct);
MEMLAT_ATTR_RW(spm_window_size);

static struct attribute *memlat_settings_attr[] = {
	&sample_ms.attr,
	&cpucp_sample_ms.attr,
	&cpucp_log_level.attr,
	&flush_cpucp_log.attr,
	&hlos_cpucp_offset.attr,
	NULL,
};

static struct attribute *memlat_grp_attr[] = {
	&sampling_cur_freq.attr,
	&adaptive_cur_freq.attr,
	&adaptive_high_freq.attr,
	&adaptive_low_freq.attr,
	NULL,
};

static struct attribute *memlat_mon_attr[] = {
	&min_freq.attr,
	&max_freq.attr,
	&freq_map.attr,
	&cur_freq.attr,
	&ipm_ceil.attr,
	&fe_stall_floor.attr,
	&be_stall_floor.attr,
	&freq_scale_pct.attr,
	&wb_pct_thres.attr,
	&wb_filter_ipm.attr,
	&freq_scale_ceil_mhz.attr,
	&freq_scale_floor_mhz.attr,
	&spm_max_vote.attr,
	&spm_thres.attr,
	&spm_drop_pct.attr,
	&spm_window_size.attr,
	NULL,
};

static struct attribute *compute_mon_attr[] = {
	&min_freq.attr,
	&max_freq.attr,
	&freq_map.attr,
	&cur_freq.attr,
	NULL,
};

static ssize_t attr_show(struct kobject *kobj, struct attribute *attr,
				char *buf)
{
	struct qcom_memlat_attr *memlat_attr = to_memlat_attr(attr);
	ssize_t ret = -EIO;

	mutex_lock(&memlat_lock);
	if (!memlat_data || !memlat_data->inited)
		ret = -ENODEV;
	else if (memlat_attr->show)
		ret = memlat_attr->show(kobj, attr, buf);
	mutex_unlock(&memlat_lock);

	return ret;
}

static ssize_t attr_store(struct kobject *kobj, struct attribute *attr,
				const char *buf, size_t count)
{
	struct qcom_memlat_attr *memlat_attr = to_memlat_attr(attr);
	ssize_t ret = -EIO;

	mutex_lock(&memlat_lock);
	if (!memlat_data || !memlat_data->inited)
		ret = -ENODEV;
	else if (memlat_attr->store)
		ret = memlat_attr->store(kobj, attr, buf, count);
	mutex_unlock(&memlat_lock);

	return ret;
}

static const struct sysfs_ops memlat_sysfs_ops = {
	.show	= attr_show,
	.store	= attr_store,
};

static void memlat_kobject_release(struct kobject *kobj)
{
	struct memlat_kobject *sysfs = container_of(kobj, struct memlat_kobject, kobj);

	complete(&sysfs->released);
}

static int memlat_kobject_add(struct memlat_kobject *sysfs,
			     const struct kobj_type *type,
			     struct kobject *parent, const char *name)
{
	init_completion(&sysfs->released);
	sysfs->initialized = true;
	return kobject_init_and_add(&sysfs->kobj, type, parent, "%s", name);
}

static void memlat_kobject_remove(struct memlat_kobject *sysfs)
{
	if (!sysfs->initialized)
		return;
	kobject_del(&sysfs->kobj);
	kobject_put(&sysfs->kobj);
	wait_for_completion(&sysfs->released);
	sysfs->initialized = false;
}

static const struct attribute_group memlat_settings_group = { .attrs = memlat_settings_attr };
static const struct attribute_group *memlat_settings_groups[] = { &memlat_settings_group, NULL };

static struct kobj_type memlat_settings_ktype = {
	.release	= memlat_kobject_release,
	.sysfs_ops	= &memlat_sysfs_ops,
	.default_groups	= memlat_settings_groups,
};

static const struct attribute_group memlat_mon_group = { .attrs = memlat_mon_attr };
static const struct attribute_group *memlat_mon_groups[] = { &memlat_mon_group, NULL };

static struct kobj_type memlat_mon_ktype = {
	.release	= memlat_kobject_release,
	.sysfs_ops	= &memlat_sysfs_ops,
	.default_groups	= memlat_mon_groups,
};

static const struct attribute_group compute_mon_group = { .attrs = compute_mon_attr };
static const struct attribute_group *compute_mon_groups[] = { &compute_mon_group, NULL };

static struct kobj_type compute_mon_ktype = {
	.release	= memlat_kobject_release,
	.sysfs_ops	= &memlat_sysfs_ops,
	.default_groups	= compute_mon_groups,
};

static const struct attribute_group memlat_grp_group = { .attrs = memlat_grp_attr };
static const struct attribute_group *memlat_grp_groups[] = { &memlat_grp_group, NULL };

static struct kobj_type memlat_grp_ktype = {
	.release	= memlat_kobject_release,
	.sysfs_ops	= &memlat_sysfs_ops,
	.default_groups	= memlat_grp_groups,
};

static u32 cpufreq_to_memfreq(struct memlat_mon *mon, u32 cpu_mhz)
{
	struct cpufreq_memfreq_map *map = mon->freq_map;
	u32 mem_khz = 0;

	if (!map)
		goto out;

	while (map->cpufreq_mhz && map->cpufreq_mhz < cpu_mhz)
		map++;
	if (!map->cpufreq_mhz)
		map--;
	mem_khz = map->memfreq_khz;

out:
	return mem_khz;
}

static u32 memlat_ratio(u64 numerator, u64 denominator)
{
	u64 value = denominator ? div64_u64(numerator, denominator) : numerator;

	return min_t(u64, value, U32_MAX);
}

static u32 memlat_percent(u64 numerator, u64 denominator)
{
	if (!denominator)
		return 0;
	if (numerator >= denominator)
		return 100;
	return mul_u64_u64_div_u64(numerator, 100, denominator);
}

static void calculate_sampling_stats(void)
{
	struct memlat_group *group;
	struct cpu_stats *stats;
	struct cpu_ctrs *delta;
	ktime_t now = ktime_get();
	s64 delta_us, update_us;
	unsigned long flags;
	int i, grp, cpu;

	update_us = ktime_us_delta(now, memlat_data->last_update_ts);
	memlat_data->last_update_ts = now;
	for_each_possible_cpu(cpu) {
		stats = per_cpu(sampling_stats, cpu);
		spin_lock_irqsave(&stats->ctrs_lock, flags);
		delta = &stats->delta;
		if (stats->idle_sample) {
			delta_us = update_us;
			stats->last_sample_ts = now;
		} else {
			delta_us = ktime_us_delta(stats->sample_ts, stats->last_sample_ts);
			stats->last_sample_ts = stats->sample_ts;
		}
		for (i = 0; i < NUM_COMMON_EVS; i++) {
			delta->common_ctrs[i] =
				stats->curr.common_ctrs[i] >= stats->prev.common_ctrs[i] ?
				stats->curr.common_ctrs[i] - stats->prev.common_ctrs[i] : 0;
		}
		for (grp = 0; grp < MAX_MEMLAT_GRPS; grp++) {
			for (i = 0; i < NUM_GRP_EVS; i++) {
				delta->grp_ctrs[grp][i] =
					stats->curr.grp_ctrs[grp][i] >= stats->prev.grp_ctrs[grp][i] ?
					stats->curr.grp_ctrs[grp][i] - stats->prev.grp_ctrs[grp][i] : 0;
			}
		}
		stats->freq_mhz = delta_us > 0 ?
			memlat_ratio(delta->common_ctrs[CYC_IDX], delta_us) : 0;
		stats->fe_stall_pct = memlat_data->common_ev_ids[FE_STALL_IDX] ?
			memlat_percent(delta->common_ctrs[FE_STALL_IDX], delta->common_ctrs[CYC_IDX]) : 100;
		stats->be_stall_pct = memlat_data->common_ev_ids[BE_STALL_IDX] ?
			memlat_percent(delta->common_ctrs[BE_STALL_IDX], delta->common_ctrs[CYC_IDX]) : 100;
		for (grp = 0; grp < MAX_MEMLAT_GRPS; grp++) {
			group = memlat_data->groups[grp];
			if (!group)
				continue;
			stats->ipm[grp] = memlat_ratio(delta->common_ctrs[INST_IDX],
						      delta->grp_ctrs[grp][MISS_IDX]);
			stats->spm[grp] = grp == DCVS_DDR && delta->grp_ctrs[DCVS_L3][MISS_IDX] ?
				memlat_ratio(delta->common_ctrs[BE_STALL_IDX],
					     delta->grp_ctrs[DCVS_L3][MISS_IDX]) : 0;
			stats->wb_pct[grp] = memlat_percent(delta->grp_ctrs[grp][WB_IDX],
							  delta->grp_ctrs[grp][ACC_IDX]);
			trace_memlat_dev_meas(dev_name(group->dev), cpu,
					     delta->common_ctrs[INST_IDX],
					     delta->grp_ctrs[grp][MISS_IDX],
					     stats->freq_mhz, stats->be_stall_pct,
					     stats->wb_pct[grp], stats->ipm[grp],
					     stats->fe_stall_pct);
		}
		stats->prev = stats->curr;
		spin_unlock_irqrestore(&stats->ctrs_lock, flags);
	}
}

static inline void set_higher_freq(int *max_cpu, int cpu, u32 *max_cpufreq,
			    u32 cpufreq)
{
	if (cpufreq > *max_cpufreq) {
		*max_cpu = cpu;
		*max_cpufreq = cpufreq;
	}
}

static inline void apply_adaptive_freq(struct memlat_group *memlat_grp,
					u32 *max_freq)
{
	u32 prev_freq = memlat_grp->adaptive_cur_freq;

	if (*max_freq < memlat_grp->adaptive_low_freq) {
		*max_freq = memlat_grp->adaptive_low_freq;
		memlat_grp->adaptive_cur_freq = memlat_grp->adaptive_low_freq;
	} else if (*max_freq < memlat_grp->adaptive_high_freq) {
		*max_freq = memlat_grp->adaptive_high_freq;
		memlat_grp->adaptive_cur_freq = memlat_grp->adaptive_high_freq;
	} else
		memlat_grp->adaptive_cur_freq = memlat_grp->adaptive_high_freq;

	if (prev_freq != memlat_grp->adaptive_cur_freq)
		trace_memlat_dev_update(dev_name(memlat_grp->dev),
				0, 0, 0, 0, memlat_grp->adaptive_cur_freq);
}

static void calculate_spm_boost(struct memlat_mon *mon, unsigned int *max_memfreq,
	unsigned int max_spm_cpufreq, unsigned int max_spm, unsigned long long max_miss,
	int max_cpu, unsigned int max_cpufreq)
{
	char flags = 'N';
	u32 i, j, vote_idx;
	u64 factor;
	u64 miss_delta, spm_sum = 0;
	u32 max_max_spm_cpufreq = 0, base_vote = 0, indexed_spm_thres = 0,
		avg_spm = 0, indexed_disable_spm_value = 0, miss_delta_pct = 0;
	struct cpufreq_memfreq_map *map;

	base_vote = *max_memfreq;
	mon->spm_sampled_max_spm[mon->spm_sampled_spm_idx] = max_spm;
	mon->spm_sampled_max_cpu_freq[mon->spm_sampled_spm_idx] = max_spm_cpufreq;
	mon->spm_sampled_spm_idx = (mon->spm_sampled_spm_idx + 1) % mon->spm_window_size;
	for (i = 0; i < mon->spm_window_size; i++) {
		spm_sum += mon->spm_sampled_max_spm[i];
		max_max_spm_cpufreq = max(max_max_spm_cpufreq,
			mon->spm_sampled_max_cpu_freq[i]);
	}
	avg_spm = div_u64(spm_sum, mon->spm_window_size);
	factor = max_max_spm_cpufreq ? div64_u64(100ULL * memlat_data->max_cpu_freq_array[max_cpu],
		(u64)max_max_spm_cpufreq * 1000) : 100;
	indexed_spm_thres = min_t(u64, div64_u64(factor * mon->spm_thres, 100), U32_MAX);
	indexed_disable_spm_value = min_t(u64,
		div64_u64(factor * mon->spm_disable_spm_value, 100), U32_MAX);
	if (avg_spm >= indexed_spm_thres) {
		mon->spm_vote_inc_steps = min(mon->spm_vote_inc_steps + 1,
					      mon->freq_map_len);
		flags = 'I';
	} else if (avg_spm < indexed_disable_spm_value
		&& mon->spm_vote_inc_steps >= 1) {
		mon->spm_vote_inc_steps--;
		flags = 'D';
	}

	if (mon->spm_vote_inc_steps && max_miss < mon->spm_prev_max_miss) {
		miss_delta = mon->spm_prev_max_miss - max_miss;
		miss_delta_pct = memlat_percent(miss_delta, mon->spm_prev_max_miss);
		if (miss_delta_pct >= MISS_DELTA_PCT_THRES) {
			mon->spm_vote_inc_steps = 0;
			flags = 'R';
		}
	}
	mon->spm_prev_max_miss = max_miss;
	if (max_spm_cpufreq < SPM_CPU_FREQ_IGN) {
		mon->spm_vote_inc_steps = 0;
		flags = 'O';
	}
	map = mon->freq_map;
	if (mon->spm_vote_inc_steps && *max_memfreq < mon->spm_max_vote) {
		for (i = 0; i < mon->freq_map_len && map[i].cpufreq_mhz; i++) {
			if (map[i].memfreq_khz >= *max_memfreq)
				break;
		}
		for (j = i; j < mon->freq_map_len && map[j].cpufreq_mhz; j++) {
			if (map[j].memfreq_khz >= mon->spm_max_vote)
				break;
		}
		if (i != mon->freq_map_len && j != mon->freq_map_len) {
			vote_idx = i + mon->spm_vote_inc_steps;
			vote_idx = min(vote_idx, j);
			if (i + mon->spm_vote_inc_steps > j)
				mon->spm_vote_inc_steps = j - i;
			if (vote_idx < mon->freq_map_len && map[vote_idx].memfreq_khz)
				*max_memfreq = min(map[vote_idx].memfreq_khz,
			mon->spm_max_vote);
		}
	}

	*max_memfreq = max(*max_memfreq, mon->min_freq);
	*max_memfreq = min(*max_memfreq, mon->max_freq);

	if (max_cpufreq || mon->cur_freq != mon->min_freq) {
		trace_memlat_spm_update(dev_name(mon->dev),
			max_spm_cpufreq, max_max_spm_cpufreq, base_vote,
			*max_memfreq, mon->spm_vote_inc_steps,
			flags, indexed_spm_thres, avg_spm,
			indexed_disable_spm_value, miss_delta_pct, max_miss);
	}
}

static void calculate_mon_sampling_freq(struct memlat_mon *mon)
{
	struct cpu_stats *stats;
	int cpu, max_cpu = cpumask_first(&mon->cpus);
	u32 max_memfreq, max_cpufreq = 0, max_spm_cpufreq = 0, max_cpufreq_scaled = 0,
		ipm_diff, max_spm = 0;
	u32 hw = mon->memlat_grp->hw_type;
	u64 max_miss = 0;

	if (hw >= NUM_DCVS_HW_TYPES)
		return;

	for_each_cpu(cpu, &mon->cpus) {
		stats = per_cpu(sampling_stats, cpu);
		/* these are max of any CPU (for SPM algo) */
		max_miss = max(stats->delta.grp_ctrs[hw][MISS_IDX], max_miss);
		max_spm_cpufreq = max(stats->freq_mhz, max_spm_cpufreq);
		if (mon->is_compute || (stats->wb_pct[hw] >= mon->wb_pct_thres
		    && stats->ipm[hw] <= mon->wb_filter_ipm))
			set_higher_freq(&max_cpu, cpu, &max_cpufreq,
					stats->freq_mhz);
		else if (stats->ipm[hw] <= mon->ipm_ceil) {
			ipm_diff = mon->ipm_ceil - stats->ipm[hw];
			max_cpufreq_scaled = stats->freq_mhz;
			if (mon->spm_enable_voting && stats->freq_mhz >= SPM_CPU_FREQ_IGN)
				max_spm = max(stats->spm[hw], max_spm);
			if (mon->freq_scale_pct &&
			    (stats->freq_mhz > mon->freq_scale_floor_mhz &&
			     stats->freq_mhz < mon->freq_scale_ceil_mhz) &&
			    (stats->fe_stall_pct >= mon->fe_stall_floor ||
			     stats->be_stall_pct >= mon->be_stall_floor)) {
				max_cpufreq_scaled = min_t(u64, U32_MAX,
					(u64)stats->freq_mhz + div64_u64((u64)stats->freq_mhz *
					ipm_diff * mon->freq_scale_pct, (u64)mon->ipm_ceil * 100));
				max_cpufreq_scaled = min(mon->freq_scale_ceil_mhz,
							 max_cpufreq_scaled);
			}
			set_higher_freq(&max_cpu, cpu, &max_cpufreq,
					max_cpufreq_scaled);
		}
	}

	max_memfreq = cpufreq_to_memfreq(mon, max_cpufreq);

	if (mon->spm_enable_voting)
		calculate_spm_boost(mon, &max_memfreq, max_spm_cpufreq, max_spm, max_miss,
			max_cpu, max_cpufreq);

	max_memfreq = max(max_memfreq, mon->min_freq);
	max_memfreq = min(max_memfreq, mon->max_freq);

	if (max_cpufreq || mon->cur_freq != mon->min_freq) {
		stats = per_cpu(sampling_stats, max_cpu);
		trace_memlat_dev_update(dev_name(mon->dev), max_cpu,
				stats->delta.common_ctrs[INST_IDX],
				stats->delta.grp_ctrs[hw][MISS_IDX],
				max_cpufreq, max_memfreq);
	}

	mon->cur_freq = max_memfreq;
}

/*
 * updates fast path votes for "cpu" (i.e. fp_votes index)
 * fp_freqs array length MAX_MEMLAT_GRPS (i.e. one freq per grp)
 */
static void update_memlat_fp_vote(int cpu, u32 *fp_freqs)
{
	struct dcvs_freq votes[MAX_MEMLAT_GRPS] = {};
	struct memlat_group *group;
	u32 mask = 0;
	int grp, i, ret;

	lockdep_assert_held(&memlat_lock);
	if (!memlat_data->fp_enabled || cpu < 0 || cpu >= NUM_FP_VOTERS)
		return;

	for (grp = 0; grp < MAX_MEMLAT_GRPS; grp++) {
		group = memlat_data->groups[grp];
		if (!group || !group->fp_voting_enabled)
			continue;
		group->fp_votes[cpu] = fp_freqs[grp];
		votes[grp].hw_type = grp;
		for (i = 0; i < NUM_FP_VOTERS; i++)
			votes[grp].ib = max(votes[grp].ib, group->fp_votes[i]);
		if (votes[grp].ib != group->fp_freq)
			mask |= BIT(grp);
	}
	if (!mask)
		return;

	ret = qcom_dcvs_update_votes(FP_NAME, votes, mask, DCVS_FAST_PATH);
	if (ret) {
		pr_err_ratelimited("error updating qcom dcvs fp: %d\n", ret);
		return;
	}
	for (grp = 0; grp < MAX_MEMLAT_GRPS; grp++) {
		if (mask & BIT(grp)) {
			group = memlat_data->groups[grp];
			group->fp_freq = votes[grp].ib;
			group->sampling_cur_freq = fp_freqs[grp];
		}
	}
}

/* sampling path update work */
static void memlat_update_work(struct work_struct *work)
{
	int i, grp, ret;
	struct memlat_group *memlat_grp;
	struct memlat_mon *mon;
	struct dcvs_freq new_freq;
	u32 max_freqs[MAX_MEMLAT_GRPS] = { 0 };

	mutex_lock(&memlat_lock);
	if (!memlat_data->inited)
		goto unlock;
	calculate_sampling_stats();

	/* aggregate mons to calculate max freq per memlat_group */
	for (grp = 0; grp < MAX_MEMLAT_GRPS; grp++) {
		memlat_grp = memlat_data->groups[grp];
		if (!memlat_grp)
			continue;
		for (i = 0; i < memlat_grp->num_inited_mons; i++) {
			mon = &memlat_grp->mons[i];
			if (!mon || !(mon->type & SAMPLING_MON))
				continue;
			calculate_mon_sampling_freq(mon);
			max_freqs[grp] = max(mon->cur_freq, max_freqs[grp]);
		}
		if (memlat_grp->adaptive_high_freq ||
				memlat_grp->adaptive_low_freq ||
				memlat_grp->adaptive_cur_freq)
			apply_adaptive_freq(memlat_grp, &max_freqs[grp]);
	}

	update_memlat_fp_vote(SAMPLING_VOTER, max_freqs);

	for (grp = 0; grp < MAX_MEMLAT_GRPS; grp++) {
		memlat_grp = memlat_data->groups[grp];
		if (!memlat_grp || memlat_grp->sampling_cur_freq == max_freqs[grp] ||
		    memlat_grp->sampling_path_type == NUM_DCVS_PATHS)
			continue;
		if (memlat_grp->fp_voting_enabled)
			continue;
		new_freq.ib = max_freqs[grp];
		new_freq.ab = 0;
		new_freq.hw_type = grp;
		ret = qcom_dcvs_update_votes(dev_name(memlat_grp->dev),
				&new_freq, 1, memlat_grp->sampling_path_type);
		if (ret < 0)
			dev_err_ratelimited(memlat_grp->dev, "qcom dcvs err: %d\n", ret);
		else
			memlat_grp->sampling_cur_freq = max_freqs[grp];
	}
unlock:
	mutex_unlock(&memlat_lock);
}

static enum hrtimer_restart memlat_hrtimer_handler(struct hrtimer *timer)
{
	struct memlat_dev_data *data = container_of(timer, struct memlat_dev_data, timer);

	if (smp_load_acquire(&data->inited))
		queue_work(data->memlat_wq, &data->work);
	return HRTIMER_NORESTART;
}

static const u64 HALF_TICK_NS = (NSEC_PER_SEC / HZ) >> 1;
#define MEMLAT_UPDATE_DELAY (100 * NSEC_PER_USEC)
static void memlat_jiffies_update_cb(void *unused, void *extra)
{
	ktime_t now = ktime_get();
	s64 delta_ns = now - memlat_data->last_jiffy_ts + HALF_TICK_NS;

	if (unlikely(!smp_load_acquire(&memlat_data->inited)))
		return;

	if (delta_ns > ms_to_ktime(READ_ONCE(memlat_data->sample_ms))) {
		hrtimer_start(&memlat_data->timer, MEMLAT_UPDATE_DELAY,
						HRTIMER_MODE_REL_PINNED);
		memlat_data->last_jiffy_ts = now;
	}
}

/*
 * Note: must hold stats->ctrs_lock and populate stats->raw_ctrs
 * before calling this API.
 */
static void process_raw_ctrs(struct cpu_stats *stats)
{
	int i, grp, idx;
	struct cpu_ctrs *curr_ctrs = &stats->curr;
	struct qcom_pmu_data *raw_ctrs = &stats->raw_ctrs;
	struct memlat_group *memlat_grp;
	u32 event_id;
	u64 ev_data;

	for (i = 0; i < min_t(u32, raw_ctrs->num_evs, QCOM_PMU_MAX_EVS); i++) {
		event_id = raw_ctrs->event_ids[i];
		ev_data = raw_ctrs->ev_data[i];
		if (!event_id)
			break;

		for (idx = 0; idx < NUM_COMMON_EVS; idx++) {
			if (event_id != memlat_data->common_ev_ids[idx])
				continue;
			curr_ctrs->common_ctrs[idx] = ev_data;
			break;
		}
		if (idx < NUM_COMMON_EVS)
			continue;

		for (grp = 0; grp < MAX_MEMLAT_GRPS; grp++) {
			memlat_grp = memlat_data->groups[grp];
			if (!memlat_grp)
				continue;
			for (idx = 0; idx < NUM_GRP_EVS; idx++) {
				if (event_id != memlat_grp->grp_ev_ids[idx])
					continue;
				curr_ctrs->grp_ctrs[grp][idx] = ev_data;
				break;
			}
		}
	}
	if (!stats->seeded) {
		stats->prev = stats->curr;
		stats->last_sample_ts = stats->sample_ts;
		stats->seeded = true;
	}

}

static void memlat_pmu_idle_cb(struct qcom_pmu_data *data, int cpu, int state)
{
	struct cpu_stats *stats = per_cpu(sampling_stats, cpu);
	unsigned long flags;

	if (unlikely(!smp_load_acquire(&memlat_data->inited)))
		return;

	spin_lock_irqsave(&stats->ctrs_lock, flags);
	stats->sample_ts = ktime_get();
	memcpy(&stats->raw_ctrs, data, sizeof(*data));
	process_raw_ctrs(stats);
	stats->idle_sample = true;
	spin_unlock_irqrestore(&stats->ctrs_lock, flags);
}

static struct qcom_pmu_notif_node memlat_idle_notif = {
	.idle_cb = memlat_pmu_idle_cb,
};

static void memlat_sched_tick_cb(void *unused, struct rq *rq)
{
	int ret, cpu = smp_processor_id();
	struct cpu_stats *stats = per_cpu(sampling_stats, cpu);
	ktime_t now = ktime_get();
	s64 delta_ns;
	unsigned long flags;

	if (unlikely(!smp_load_acquire(&memlat_data->inited)))
		return;

	spin_lock_irqsave(&stats->ctrs_lock, flags);
	delta_ns = now - stats->last_sample_ts + HALF_TICK_NS;
	if (delta_ns < ms_to_ktime(READ_ONCE(memlat_data->sample_ms)))
		goto out;
	stats->raw_ctrs.num_evs = 0;
	ret = qcom_pmu_read_all_local(&stats->raw_ctrs);
	if (ret < 0 || stats->raw_ctrs.num_evs == 0) {
		pr_err_ratelimited("error reading pmu counters on cpu%d: %d\n", cpu, ret);
		goto out;
	}
	stats->sample_ts = now;
	stats->idle_sample = false;
	process_raw_ctrs(stats);

out:
	spin_unlock_irqrestore(&stats->ctrs_lock, flags);
}

static int get_mask_and_mpidr_from_pdev(struct platform_device *pdev,
					cpumask_t *mask, u32 *cpus_mpidr)
{
	struct device_node *node;
	int count, i, cpu;
	u64 mpidr;
	u32 physical;

	count = of_count_phandle_with_args(pdev->dev.of_node, "qcom,cpulist", NULL);
	if (count <= 0)
		return -EINVAL;
	cpumask_clear(mask);
	*cpus_mpidr = 0;
	for (i = 0; i < count; i++) {
		node = of_parse_phandle(pdev->dev.of_node, "qcom,cpulist", i);
		if (!node)
			return -EINVAL;
		cpu = of_cpu_node_to_id(node);
		of_node_put(node);
		if (cpu < 0)
			return cpu;
		mpidr = cpu_logical_map(cpu);
		physical = MPIDR_AFFINITY_LEVEL(mpidr, 1);
		if (mpidr == INVALID_HWID || physical >= 32)
			return -EINVAL;
		cpumask_set_cpu(cpu, mask);
		*cpus_mpidr |= BIT(physical);
	}
	return 0;
}

#define COREDEV_TBL_PROP	"qcom,cpufreq-memfreq-tbl"
#define NUM_COLS		2
static struct cpufreq_memfreq_map *
init_cpufreq_memfreq_map(struct device *dev, struct device_node *node, u32 *count)
{
	struct cpufreq_memfreq_map *table;
	int cells, rows, i, ret;
	u32 cpu_khz, mem_khz;

	cells = of_property_count_u32_elems(node, COREDEV_TBL_PROP);
	if (cells <= 0 || cells % NUM_COLS)
		return ERR_PTR(-EINVAL);
	rows = cells / NUM_COLS;
	table = devm_kcalloc(dev, rows + 1, sizeof(*table), GFP_KERNEL);
	if (!table)
		return ERR_PTR(-ENOMEM);
	for (i = 0; i < rows; i++) {
		ret = of_property_read_u32_index(node, COREDEV_TBL_PROP, i * 2, &cpu_khz);
		if (ret)
			return ERR_PTR(ret);
		ret = of_property_read_u32_index(node, COREDEV_TBL_PROP, i * 2 + 1, &mem_khz);
		if (ret)
			return ERR_PTR(ret);
		table[i].cpufreq_mhz = cpu_khz / 1000;
		table[i].memfreq_khz = mem_khz;
		/* DDRQOS uses valid 0/1 votes in the memory column. */
		if (!table[i].cpufreq_mhz ||
		    (i && (table[i].cpufreq_mhz <= table[i - 1].cpufreq_mhz ||
			   mem_khz < table[i - 1].memfreq_khz)))
			return ERR_PTR(-EINVAL);
	}
	*count = rows;
	return table;
}

static void memlat_sampling_stop(struct memlat_dev_data *data)
{
	if (data->tick_registered)
		unregister_trace_android_vh_scheduler_tick(memlat_sched_tick_cb, NULL);
	if (data->jiffies_registered)
		unregister_trace_android_vh_jiffies_update(memlat_jiffies_update_cb, NULL);
	if (data->tick_registered || data->jiffies_registered)
		tracepoint_synchronize_unregister();
	if (data->idle_registered)
		qcom_pmu_idle_unregister(&memlat_idle_notif);
	data->tick_registered = false;
	data->jiffies_registered = false;
	data->idle_registered = false;
	if (data->memlat_wq) {
		hrtimer_cancel(&data->timer);
		cancel_work_sync(&data->work);
		destroy_workqueue(data->memlat_wq);
		data->memlat_wq = NULL;
	}
}

static int memlat_sampling_init(void)
{
	struct device *dev = memlat_data->dev;
	struct cpu_stats *stats;
	int cpu, ret;

	for_each_possible_cpu(cpu) {
		stats = devm_kzalloc(dev, sizeof(*stats), GFP_KERNEL);
		if (!stats)
			return -ENOMEM;
		per_cpu(sampling_stats, cpu) = stats;
		spin_lock_init(&stats->ctrs_lock);
		stats->last_sample_ts = ktime_get();
		stats->sample_ts = stats->last_sample_ts;
	}
	INIT_WORK(&memlat_data->work, memlat_update_work);
	hrtimer_setup(&memlat_data->timer, memlat_hrtimer_handler,
		      CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	memlat_data->memlat_wq = create_freezable_workqueue("memlat_wq");
	if (!memlat_data->memlat_wq)
		return -ENOMEM;

	ret = register_trace_android_vh_scheduler_tick(memlat_sched_tick_cb, NULL);
	if (ret)
		return ret;
	memlat_data->tick_registered = true;
	ret = register_trace_android_vh_jiffies_update(memlat_jiffies_update_cb, NULL);
	if (ret)
		return ret;
	memlat_data->jiffies_registered = true;
	ret = qcom_pmu_idle_register(&memlat_idle_notif);
	if (ret)
		return ret;
	memlat_data->idle_registered = true;
	memlat_data->last_update_ts = ktime_get();
	memlat_data->last_jiffy_ts = memlat_data->last_update_ts;
	return 0;
}

static int configure_cpucp_common_events(void)
{
	const struct scmi_memlat_vendor_ops *ops = memlat_data->memlat_ops;
	int ret = 0, i, j = 0;
	u8 ev_map[NUM_COMMON_EVS];

	memset(ev_map, 0xFF, NUM_COMMON_EVS);
	for (i = 0; i < NUM_COMMON_EVS; i++, j++) {
		if (!memlat_data->common_ev_ids[i])
			continue;

		ret = qcom_get_cpucp_id(memlat_data->common_ev_ids[i], 0);
		if (ret < 0)
			return ret;
		if (ret >= MAX_CPUCP_EVT)
			return -EPROBE_DEFER;
		ev_map[j] = ret;
	}

	ret = ops->set_common_ev_map(memlat_data->ph, ev_map, NUM_COMMON_EVS);
	return ret;
}

static int configure_cpucp_grp(struct memlat_group *grp)
{
	const struct scmi_memlat_vendor_ops *ops = memlat_data->memlat_ops;
	int ret = 0, i, j = 0;
	struct device_node *of_node = grp->dev->of_node;
	u8 ev_map[NUM_GRP_EVS];

	ret = ops->set_mem_grp(memlat_data->ph, memlat_data->cpus_mpidr,
			       grp->hw_type);
	if (ret < 0) {
		pr_err("Failed to configure mem grp %s\n", of_node->name);
		return ret;
	}

	memset(ev_map, 0xFF, NUM_GRP_EVS);
	for (i = 0; i < NUM_GRP_EVS; i++, j++) {
		if (!grp->grp_ev_ids[i])
			continue;

		ret = qcom_get_cpucp_id(grp->grp_ev_ids[i], 0);
		if (ret < 0)
			return ret;
		if (ret >= MAX_CPUCP_EVT)
			return -EPROBE_DEFER;
		ev_map[j] = ret;
	}

	ret = ops->set_grp_ev_map(memlat_data->ph, grp->hw_type, ev_map, NUM_GRP_EVS);
	if (ret < 0) {
		pr_err("Failed to configure event map for mem grp %s\n",
							of_node->name);
		return ret;
	}

	ret = ops->adaptive_low_freq(memlat_data->ph, grp->hw_type, 0, grp->adaptive_low_freq);
	if (ret < 0) {
		pr_err("Failed to configure grp adaptive low freq for mem grp %s\n",
								of_node->name);
		return ret;
	}

	ret = ops->adaptive_high_freq(memlat_data->ph, grp->hw_type, 0, grp->adaptive_high_freq);
	if (ret < 0)
		pr_err("Failed to configure grp adaptive high freq for mem grp %s\n",
									of_node->name);
	return ret;
}

static int configure_cpucp_mon(struct memlat_mon *mon)
{
	struct memlat_group *grp = mon->memlat_grp;
	const struct scmi_memlat_vendor_ops *ops = memlat_data->memlat_ops;
	struct device_node *of_node = mon->dev->of_node;
	int ret;
	const char *name = strrchr(dev_name(mon->dev), ':');

	name = name ? name + 1 : dev_name(mon->dev);

	ret = ops->set_mon(memlat_data->ph, mon->cpus_mpidr, grp->hw_type,
			   mon->is_compute, mon->index, name);
	if (ret < 0) {
		pr_err("failed to configure monitor %s\n", of_node->name);
		return ret;
	}

	ret = ops->ipm_ceil(memlat_data->ph, grp->hw_type, mon->index,
			    mon->ipm_ceil);
	if (ret < 0) {
		pr_err("failed to set ipm ceil for %s\n", of_node->name);
		return ret;
	}

	ret = ops->fe_stall_floor(memlat_data->ph, grp->hw_type, mon->index,
				  mon->fe_stall_floor);
	if (ret < 0) {
		pr_err("failed to set fe stall floor for %s\n", of_node->name);
		return ret;
	}

	ret = ops->be_stall_floor(memlat_data->ph, grp->hw_type, mon->index,
				  mon->be_stall_floor);
	if (ret < 0) {
		pr_err("failed to set be stall floor for %s\n", of_node->name);
		return ret;
	}

	ret = ops->wb_pct_thres(memlat_data->ph, grp->hw_type, mon->index,
				mon->wb_pct_thres);
	if (ret < 0) {
		pr_err("failed to set wb pct for %s\n", of_node->name);
		return ret;
	}

	ret = ops->wb_filter_ipm(memlat_data->ph, grp->hw_type, mon->index,
				 mon->wb_filter_ipm);
	if (ret < 0) {
		pr_err("failed to set wb filter ipm for %s\n", of_node->name);
		return ret;
	}

	ret = ops->freq_scale_pct(memlat_data->ph, grp->hw_type, mon->index,
				  mon->freq_scale_pct);
	if (ret < 0) {
		pr_err("failed to set freq_scale_pct for %s\n", of_node->name);
		return ret;
	}

	ret = ops->freq_scale_ceil_mhz(memlat_data->ph, grp->hw_type, mon->index,
					mon->freq_scale_ceil_mhz);
	if (ret < 0) {
		pr_err("failed to set freq_scale_ceil for %s\n", of_node->name);
		return ret;
	}

	ret = ops->freq_scale_floor_mhz(memlat_data->ph, grp->hw_type, mon->index,
					mon->freq_scale_floor_mhz);
	if (ret < 0) {
		pr_err("failed to set freq_scale_floor on %s\n", of_node->name);
		return ret;
	}

	ret = ops->freq_map(memlat_data->ph, grp->hw_type, mon->index,
			    mon->freq_map_len, mon->freq_map);
	if (ret < 0) {
		pr_err("failed to configure freq_map for %s\n", of_node->name);
		return ret;
	}

	ret = ops->min_freq(memlat_data->ph, grp->hw_type, mon->index,
			    mon->min_freq);
	if (ret < 0) {
		pr_err("failed to set min_freq for %s\n", of_node->name);
		return ret;
	}

	ret = ops->max_freq(memlat_data->ph, grp->hw_type, mon->index,
			    mon->max_freq);
	if (ret < 0)
		pr_err("failed to set max_freq for %s\n", of_node->name);

	return ret;
}


static void cpucp_memlat_stop(struct memlat_dev_data *data)
{
	int ret;

	lockdep_assert_held(&memlat_lock);
	if (data->cpucp_started) {
		ret = data->memlat_ops->stop_timer(data->ph);
		if (ret)
			dev_warn(data->dev, "CPUCP timer stop failed: %d\n", ret);
	}
	data->cpucp_started = false;
	data->memlat_ops = NULL;
	data->ph = NULL;
	data->scmi_owner = NULL;
}

static void cpucp_memlat_release(void *arg)
{
	struct scmi_device *sdev = arg;

	mutex_lock(&memlat_lock);
	if (memlat_data && memlat_data->scmi_owner == sdev)
		cpucp_memlat_stop(memlat_data);
	mutex_unlock(&memlat_lock);
}

int cpucp_memlat_init(struct scmi_device *sdev)
{
	struct scmi_protocol_handle *ph;
	const struct scmi_memlat_vendor_ops *ops;
	struct memlat_group *grp;
	struct device_link *link = NULL;
	bool start_timer = false;
	int ret, i, j;

	if (!sdev || !sdev->handle)
		return -EINVAL;
	ops = sdev->handle->devm_protocol_get(sdev, SCMI_PROTOCOL_MEMLAT, &ph);
	if (IS_ERR(ops))
		return PTR_ERR(ops);

	mutex_lock(&memlat_lock);
	if (!memlat_data || !memlat_data->inited) {
		ret = -EPROBE_DEFER;
		goto unlock;
	}
	if (memlat_data->scmi_owner) {
		ret = -EBUSY;
		goto unlock;
	}
	link = device_link_add(&sdev->dev, memlat_data->dev,
			      DL_FLAG_AUTOREMOVE_CONSUMER);
	if (!link) {
		ret = -ENOMEM;
		goto unlock;
	}
	memlat_data->ph = ph;
	memlat_data->memlat_ops = ops;
	memlat_data->scmi_owner = sdev;

	for (i = 0; i < MAX_MEMLAT_GRPS; i++) {
		grp = memlat_data->groups[i];
		if (grp && grp->cpucp_enabled)
			start_timer = true;
	}
	if (start_timer) {
		/* Stop a previous firmware session before replacing its tables. */
		ret = ops->stop_timer(ph);
		if (ret)
			goto stop;
		ret = configure_cpucp_common_events();
		if (ret)
			goto stop;
		for (i = 0; i < MAX_MEMLAT_GRPS; i++) {
			grp = memlat_data->groups[i];
			if (!grp || !grp->cpucp_enabled)
				continue;
			ret = configure_cpucp_grp(grp);
			if (ret)
				goto stop;
			for (j = 0; j < grp->num_inited_mons; j++) {
				if (!(grp->mons[j].type & CPUCP_MON))
					continue;
				ret = configure_cpucp_mon(&grp->mons[j]);
				if (ret)
					goto stop;
			}
		}
		ret = ops->sample_ms(ph, memlat_data->cpucp_sample_ms);
		if (ret)
			goto stop;
		/* Also issue STOP after a START whose reply was lost. */
		memlat_data->cpucp_started = true;
		ret = ops->start_timer(ph);
		if (ret)
			goto stop;
	}
	ret = devm_add_action(&sdev->dev, cpucp_memlat_release, sdev);
	if (ret)
		goto stop;
	goto unlock;
stop:
	cpucp_memlat_stop(memlat_data);
	device_link_del(link);
unlock:
	mutex_unlock(&memlat_lock);
	return ret;
}
EXPORT_SYMBOL(cpucp_memlat_init);

#define INST_EV		0x08
#define CYC_EV		0x11
static int memlat_link_provider(struct device *consumer, const char *compatible)
{
	struct device_node *node;
	struct platform_device *provider;
	struct device_link *link;
	int ret = 0;

	node = of_find_compatible_node(NULL, NULL, compatible);
	if (!node)
		return -ENODEV;
	provider = of_find_device_by_node(node);
	of_node_put(node);
	if (!provider)
		return -EPROBE_DEFER;
	if (!device_is_bound(&provider->dev)) {
		ret = -EPROBE_DEFER;
		goto put;
	}
	link = device_link_add(consumer, &provider->dev,
			       DL_FLAG_AUTOREMOVE_CONSUMER);
	if (!link)
		ret = -ENOMEM;
put:
	put_device(&provider->dev);
	return ret;
}

static int memlat_dev_init(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct memlat_dev_data *data = memlat_data;
	struct cpufreq_policy *policy;
	struct cpufreq_frequency_table *entry;
	struct kobject *dcvs_kobj;
	u32 event_id, max_freq, physical;
	u64 mpidr;
	int cpu, i, ret;

	ret = memlat_link_provider(dev, "qcom,pmu");
	if (ret)
		return ret;
	ret = memlat_link_provider(dev, "qcom,dcvs");
	if (ret)
		return ret;
	data->sample_ms = 8;
	data->cpucp_sample_ms = 8;
	data->common_ev_ids[INST_IDX] = INST_EV;
	data->common_ev_ids[CYC_IDX] = CYC_EV;
	of_property_read_u32(dev->of_node, "qcom,inst-ev",
			     &data->common_ev_ids[INST_IDX]);
	of_property_read_u32(dev->of_node, "qcom,cyc-ev",
			     &data->common_ev_ids[CYC_IDX]);
	of_property_read_u32(dev->of_node, "qcom,fe-stall-ev",
			     &data->common_ev_ids[FE_STALL_IDX]);
	of_property_read_u32(dev->of_node, "qcom,be-stall-ev",
			     &data->common_ev_ids[BE_STALL_IDX]);
	if (!data->common_ev_ids[INST_IDX] || !data->common_ev_ids[CYC_IDX])
		return -EINVAL;

	for_each_possible_cpu(cpu) {
		mpidr = cpu_logical_map(cpu);
		physical = MPIDR_AFFINITY_LEVEL(mpidr, 1);
		if (mpidr == INVALID_HWID || physical >= 32)
			return -EINVAL;
		data->cpus_mpidr |= BIT(physical);
		for (i = 0; i < NUM_COMMON_EVS; i++) {
			event_id = data->common_ev_ids[i];
			if (!event_id)
				continue;
			ret = qcom_pmu_event_supported(event_id, cpu);
			if (!ret)
				continue;
			if (ret == -EPROBE_DEFER || i == INST_IDX || i == CYC_IDX)
				return ret;
			data->common_ev_ids[i] = 0;
		}
	}

	data->max_cpu_freq_array = devm_kcalloc(dev, nr_cpu_ids,
					       sizeof(unsigned int), GFP_KERNEL);
	if (!data->max_cpu_freq_array)
		return -ENOMEM;
	for_each_possible_cpu(cpu) {
		policy = cpufreq_cpu_get(cpu);
		if (!policy)
			return -EPROBE_DEFER;
		max_freq = 0;
		if (policy->freq_table) {
			cpufreq_for_each_valid_entry(entry, policy->freq_table) {
				if (!(entry->flags & CPUFREQ_BOOST_FREQ))
					max_freq = max(max_freq, entry->frequency);
			}
		}
		if (!max_freq)
			max_freq = policy->cpuinfo.max_freq;
		cpufreq_cpu_put(policy);
		if (!max_freq)
			return -EINVAL;
		data->max_cpu_freq_array[cpu] = max_freq;
	}
	dcvs_kobj = qcom_dcvs_kobject_get(NUM_DCVS_HW_TYPES);
	if (IS_ERR(dcvs_kobj))
		return PTR_ERR(dcvs_kobj);
	if (!dcvs_kobj)
		return -EPROBE_DEFER;
	return memlat_kobject_add(&data->sysfs, &memlat_settings_ktype,
				  dcvs_kobj, "memlat_settings");
}

static int memlat_mon_init(struct memlat_group *group, struct device_node *node)
{
	struct platform_device *pdev;
	struct memlat_mon *mon;
	struct device_node *table;
	const struct kobj_type *type;
	int ret;

	if (group->num_inited_mons >= group->num_mons)
		return -E2BIG;
	mon = &group->mons[group->num_inited_mons++];
	mon->index = group->num_inited_mons - 1;
	mon->memlat_grp = group;
	pdev = of_platform_device_create(node, NULL, group->dev);
	if (!pdev)
		return -ENODEV;
	mon->dev = &pdev->dev;
	ret = get_mask_and_mpidr_from_pdev(pdev, &mon->cpus, &mon->cpus_mpidr);
	if (ret)
		return ret;

	if (of_property_read_bool(node, "qcom,sampling-enabled")) {
		if (group->sampling_path_type >= NUM_DCVS_PATHS)
			return -EINVAL;
		mon->type |= SAMPLING_MON;
		memlat_data->sampling_enabled = true;
	}
	/* The reference threadlat path has no implemented sampling backend. */
	if (of_property_read_bool(node, "qcom,threadlat-enabled"))
		return -EOPNOTSUPP;
	if (of_property_read_bool(node, "qcom,cpucp-enabled")) {
		mon->type |= CPUCP_MON;
		group->cpucp_enabled = true;
	}
	if (!mon->type)
		return -EINVAL;
	mon->is_compute = of_property_read_bool(node, "qcom,compute-mon");
	mon->ipm_ceil = 400;
	mon->wb_pct_thres = 100;
	mon->wb_filter_ipm = 25000;
	mon->freq_scale_ceil_mhz = 5000;
	mon->freq_scale_floor_mhz = 5000;
	mon->spm_thres = MAX_SPM_THRES;
	mon->spm_drop_pct = 20;
	mon->spm_window_size = 10;
	mon->spm_disable_spm_value = 800;

	table = of_parse_phandle(node, COREDEV_TBL_PROP, 0);
	if (!table)
		table = of_node_get(node);
	if (of_get_available_child_count(table)) {
		struct device_node *parent = table;

		table = qcom_dcvs_get_ddr_child_node(parent);
		of_node_put(parent);
	}
	if (!table)
		return -EINVAL;
	mon->freq_map = init_cpufreq_memfreq_map(memlat_data->dev, table,
						&mon->freq_map_len);
	of_node_put(table);
	if (IS_ERR(mon->freq_map))
		return PTR_ERR(mon->freq_map);
	if ((mon->type & CPUCP_MON) && mon->freq_map_len > CPUCP_MAX_FREQ_ROWS)
		return -E2BIG;
	mon->mon_min_freq = mon->min_freq = cpufreq_to_memfreq(mon, 0);
	mon->mon_max_freq = mon->max_freq = cpufreq_to_memfreq(mon, U32_MAX);
	mon->cur_freq = mon->min_freq;
	mon->spm_max_vote = mon->min_freq;
	type = mon->is_compute ? &compute_mon_ktype : &memlat_mon_ktype;
	return memlat_kobject_add(&mon->sysfs, type, group->dcvs_kobj,
				  dev_name(mon->dev));
}

static int memlat_grp_init(struct device_node *node)
{
	struct memlat_group *group;
	struct device_node *target, *path, *child;
	struct platform_device *pdev;
	struct device *owner = memlat_data->dev;
	u32 hw_type, path_type, event_id;
	int ret, cpu, i;

	target = of_parse_phandle(node, "qcom,target-dev", 0);
	if (!target)
		return -EINVAL;
	ret = of_property_read_u32(target, "qcom,dcvs-hw-type", &hw_type);
	of_node_put(target);
	if (ret || hw_type >= NUM_DCVS_HW_TYPES)
		return -EINVAL;
	if (memlat_data->groups[hw_type])
		return -EEXIST;

	group = devm_kzalloc(owner, sizeof(*group), GFP_KERNEL);
	if (!group)
		return -ENOMEM;
	memlat_data->groups[hw_type] = group;
	group->hw_type = hw_type;
	group->sampling_path_type = NUM_DCVS_PATHS;
	pdev = of_platform_device_create(node, NULL, owner);
	if (!pdev)
		return -ENODEV;
	group->dev = &pdev->dev;
	group->dcvs_kobj = qcom_dcvs_kobject_get(hw_type);
	if (IS_ERR(group->dcvs_kobj))
		return PTR_ERR(group->dcvs_kobj);
	if (!group->dcvs_kobj)
		return -EPROBE_DEFER;

	path = of_parse_phandle(node, "qcom,sampling-path", 0);
	if (path) {
		ret = of_property_read_u32(path, "qcom,dcvs-path-type", &path_type);
		of_node_put(path);
		if (ret || path_type >= NUM_DCVS_PATHS)
			return -EINVAL;
		if (path_type == DCVS_PERCPU_PATH)
			return -EOPNOTSUPP;
		group->sampling_path_type = path_type;
	}
	group->num_mons = of_get_available_child_count(node);
	if (!group->num_mons)
		return -ENODEV;
	group->mons = devm_kcalloc(owner, group->num_mons,
				   sizeof(*group->mons), GFP_KERNEL);
	if (!group->mons)
		return -ENOMEM;
	ret = of_property_read_u32(node, "qcom,miss-ev",
				   &group->grp_ev_ids[MISS_IDX]);
	if (ret || !group->grp_ev_ids[MISS_IDX])
		return -EINVAL;
	of_property_read_u32(node, "qcom,access-ev", &group->grp_ev_ids[ACC_IDX]);
	of_property_read_u32(node, "qcom,wb-ev", &group->grp_ev_ids[WB_IDX]);
	for_each_possible_cpu(cpu) {
		for (i = 0; i < NUM_GRP_EVS; i++) {
			event_id = group->grp_ev_ids[i];
			if (!event_id)
				continue;
			ret = qcom_pmu_event_supported(event_id, cpu);
			if (ret)
				return ret;
		}
	}
	if (group->sampling_path_type == DCVS_FAST_PATH) {
		group->fp_votes = devm_kcalloc(owner, NUM_FP_VOTERS,
					       sizeof(*group->fp_votes), GFP_KERNEL);
		if (!group->fp_votes)
			return -ENOMEM;
		group->fp_voting_enabled = true;
		memlat_data->fp_enabled = true;
	}
	if (group->sampling_path_type < NUM_DCVS_PATHS) {
		ret = qcom_dcvs_register_voter(group->fp_voting_enabled ?
					      FP_NAME : dev_name(group->dev),
					      hw_type, group->sampling_path_type);
		if (ret)
			return ret;
		group->voter_registered = true;
	}
	ret = memlat_kobject_add(&group->sysfs, &memlat_grp_ktype,
				 group->dcvs_kobj, "memlat");
	if (ret)
		return ret;
	for_each_available_child_of_node(node, child) {
		if (!of_device_is_compatible(child, "qcom,memlat-mon"))
			ret = -EINVAL;
		else
			ret = memlat_mon_init(group, child);
		if (ret) {
			of_node_put(child);
			return ret;
		}
	}
	return 0;
}

/* Runs without memlat_lock so active sysfs/work callbacks can finish. */
static void memlat_cleanup(struct memlat_dev_data *data)
{
	struct dcvs_freq votes[MAX_MEMLAT_GRPS] = {};
	struct memlat_group *group;
	struct memlat_mon *mon;
	const char *name;
	u32 mask;
	int grp, i, cpu, ret;

	mutex_lock(&memlat_lock);
	WRITE_ONCE(data->inited, false);
	cpucp_memlat_stop(data);
	mutex_unlock(&memlat_lock);
	memlat_sampling_stop(data);
	for (grp = 0; grp < MAX_MEMLAT_GRPS; grp++) {
		group = data->groups[grp];
		if (!group)
			continue;
		for (i = 0; i < group->num_inited_mons; i++) {
			mon = &group->mons[i];
			memlat_kobject_remove(&mon->sysfs);
			if (mon->dev)
				of_platform_device_destroy(mon->dev, NULL);
		}
		memlat_kobject_remove(&group->sysfs);
		if (group->voter_registered) {
			name = group->fp_voting_enabled ? FP_NAME : dev_name(group->dev);
			mask = group->fp_voting_enabled ? BIT(grp) : 1;
			votes[group->fp_voting_enabled ? grp : 0].hw_type = grp;
			ret = qcom_dcvs_update_votes(name, votes, mask,
						    group->sampling_path_type);
			if (ret)
				dev_warn(data->dev, "vote withdrawal failed for %u: %d\n",
					 grp, ret);
			qcom_dcvs_unregister_voter(name, grp, group->sampling_path_type);
		}
		if (group->dev)
			of_platform_device_destroy(group->dev, NULL);
	}
	memlat_kobject_remove(&data->sysfs);
	mutex_lock(&memlat_lock);
	for_each_possible_cpu(cpu)
		per_cpu(sampling_stats, cpu) = NULL;
	memlat_data = NULL;
	mutex_unlock(&memlat_lock);
}

static int qcom_memlat_probe(struct platform_device *pdev)
{
	struct memlat_dev_data *data;
	struct device_node *child;
	int ret;

	data = devm_kzalloc(&pdev->dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;
	data->dev = &pdev->dev;
	data->num_grps = of_get_available_child_count(pdev->dev.of_node);
	if (!data->num_grps || data->num_grps > MAX_MEMLAT_GRPS)
		return -EINVAL;
	mutex_lock(&memlat_lock);
	if (memlat_data) {
		mutex_unlock(&memlat_lock);
		return -EBUSY;
	}
	memlat_data = data;
	ret = memlat_dev_init(pdev);
	if (ret)
		goto unlock;
	for_each_available_child_of_node(pdev->dev.of_node, child) {
		if (!of_device_is_compatible(child, "qcom,memlat-grp"))
			ret = -EINVAL;
		else
			ret = memlat_grp_init(child);
		if (ret) {
			of_node_put(child);
			goto unlock;
		}
	}
	if (data->sampling_enabled) {
		ret = memlat_sampling_init();
		if (ret)
			goto unlock;
	}
	platform_set_drvdata(pdev, data);
	smp_store_release(&data->inited, true);
unlock:
	mutex_unlock(&memlat_lock);
	if (ret) {
		memlat_cleanup(data);
		return dev_err_probe(&pdev->dev, ret, "Memlat initialization failed\n");
	}
	return 0;
}

static void qcom_memlat_remove(struct platform_device *pdev)
{
	memlat_cleanup(platform_get_drvdata(pdev));
}

static const struct of_device_id memlat_match_table[] = {
	{ .compatible = "qcom,memlat" },
	{}
};
MODULE_DEVICE_TABLE(of, memlat_match_table);

static struct platform_driver qcom_memlat_driver = {
	.probe = qcom_memlat_probe,
	.remove = qcom_memlat_remove,
	.driver = {
		.name = "qcom-memlat",
		.of_match_table = memlat_match_table,
	},
};
module_platform_driver(qcom_memlat_driver);

MODULE_DESCRIPTION("QCOM MEMLAT Driver");
MODULE_LICENSE("GPL v2");

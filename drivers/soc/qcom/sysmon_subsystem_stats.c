// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2021, The Linux Foundation. All rights reserved.
 */

#include <linux/debugfs.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/overflow.h>
#include <linux/seq_file.h>
#include <linux/soc/qcom/smem.h>
#include <linux/soc/qcom/sysmon_subsystem_stats.h>
#include <linux/unaligned.h>
#include <clocksource/arm_arch_timer.h>

#define SYSMON_SMEM_ID		634
#define SLEEPSTATS_SMEM_ID_ADSP	606
#define SLEEPSTATS_SMEM_ID_CDSP	607
#define SLEEPSTATS_SMEM_ID_SLPI	608
#define SLEEPSTATS_LPI_SMEM_ID	613
#define DSPPMSTATS_SMEM_ID	624
#define SYS_CLK_TICKS_PER_MS	19200
#define DSPPMSTATS_NUMPD		5
#define HMX_HVX_PMU_EVENTS_NA	0xffff

enum feature_id {
	SYSMONSTATS_Q6_LOAD_FEATUREID = 1,
	SYSMONSTATS_Q6_EVENT_FEATUREID,
	SYSMON_POWER_STATS_FEATUREID,
	SYSMON_HMX_UTIL_FEATUREID,
	SYSMON_HVX_UTIL_FEATUREID,
};

struct pd_clients {
	int pid;
	u32 num_active;
};

struct dsppm_stats {
	u32 version;
	u32 latency_us;
	u32 timestamp;
	struct pd_clients pd[DSPPMSTATS_NUMPD];
};

/* Q6, HVX and HMX use the same three-word firmware layout. */
struct sysmon_load_stats {
	u32 average;
	u32 timestamp_lsb;
	u32 timestamp_msb;
};

static struct dentry *sysmon_debugfs;

static bool sysmon_valid_dsp(enum dsp_id_t dsp_id)
{
	return dsp_id == ADSP || dsp_id == CDSP || dsp_id == SLPI;
}

static int sysmon_feature_copy(const void *buffer, size_t size,
			       enum feature_id wanted, void *output, size_t output_size)
{
	const u8 *cursor = buffer;
	u32 header, feature, length;

	while (size >= sizeof(header)) {
		header = get_unaligned_le32(cursor);
		feature = header >> 28;
		length = (header >> 16) & 0xfff;
		if (length < sizeof(header) || length > size)
			return -EPROTO;
		if (feature == wanted) {
			if (output_size > length - sizeof(header))
				return -EPROTO;
			memcpy(output, cursor + sizeof(header), output_size);
			return 0;
		}
		cursor += length;
		size -= length;
	}
	return size ? -EPROTO : -ENOKEY;
}

static int sysmon_query_feature(enum dsp_id_t dsp_id, enum feature_id feature,
				void *output, size_t size)
{
	void *buffer;
	size_t available;

	if (!sysmon_valid_dsp(dsp_id) || !output)
		return -EINVAL;
	/* Look up each SMEM allocation again after DSP restart or late startup. */
	buffer = qcom_smem_get(dsp_id, SYSMON_SMEM_ID, &available);
	if (IS_ERR(buffer))
		return PTR_ERR(buffer) == -ENOENT ? -ENOKEY : PTR_ERR(buffer);
	return sysmon_feature_copy(buffer, available, feature, output, size);
}

static int sysmon_query_item(enum dsp_id_t dsp_id, unsigned int item,
			     void *output, size_t size)
{
	void *buffer;
	size_t available;

	buffer = qcom_smem_get(dsp_id, item, &available);
	if (IS_ERR(buffer))
		return PTR_ERR(buffer) == -ENOENT ? -ENOKEY : PTR_ERR(buffer);
	if (available < size)
		return -EPROTO;
	memcpy(output, buffer, size);
	return 0;
}

int sysmon_stats_query_power_residency(enum dsp_id_t dsp_id,
				      struct sysmon_smem_power_stats *stats)
{
	return sysmon_query_feature(dsp_id, SYSMON_POWER_STATS_FEATUREID,
				    stats, sizeof(*stats));
}
EXPORT_SYMBOL(sysmon_stats_query_power_residency);

int sysmon_stats_query_q6_votes(enum dsp_id_t dsp_id,
			       struct sysmon_smem_q6_event_stats *stats)
{
	return sysmon_query_feature(dsp_id, SYSMONSTATS_Q6_EVENT_FEATUREID,
				    stats, sizeof(*stats));
}
EXPORT_SYMBOL(sysmon_stats_query_q6_votes);

static int sysmon_query_load(enum dsp_id_t dsp_id, enum feature_id feature, u32 *average)
{
	struct sysmon_load_stats load;
	u64 now, timestamp;
	int ret;

	if (!average)
		return -EINVAL;
	ret = sysmon_query_feature(dsp_id, feature, &load, sizeof(load));
	if (ret)
		return ret;
	timestamp = ((u64)load.timestamp_msb << 32) | load.timestamp_lsb;
	now = arch_timer_read_counter();
	if (now > timestamp && div_u64(now - timestamp, SYS_CLK_TICKS_PER_MS) > 100)
		load.average = 0;
	*average = load.average;
	return 0;
}

int sysmon_stats_query_q6_load(enum dsp_id_t dsp_id, u32 *average)
{
	return sysmon_query_load(dsp_id, SYSMONSTATS_Q6_LOAD_FEATUREID, average);
}
EXPORT_SYMBOL(sysmon_stats_query_q6_load);

static int sysmon_query_utilization(enum feature_id feature, u32 *average)
{
	int ret;

	ret = sysmon_query_load(CDSP, feature, average);
	if (ret)
		return ret;
	if (*average == HMX_HVX_PMU_EVENTS_NA) {
		*average = 0;
		return DSP_PMU_COUNTER_NA;
	}
	return 0;
}

int sysmon_stats_query_hmx_utlization(u32 *average)
{
	return sysmon_query_utilization(SYSMON_HMX_UTIL_FEATUREID, average);
}
EXPORT_SYMBOL(sysmon_stats_query_hmx_utlization);

int sysmon_stats_query_hvx_utlization(u32 *average)
{
	return sysmon_query_utilization(SYSMON_HVX_UTIL_FEATUREID, average);
}
EXPORT_SYMBOL(sysmon_stats_query_hvx_utlization);

static void sysmon_adjust_sleep(struct sleep_stats *stats)
{
	u64 now = arch_timer_read_counter();
	u64 accumulated;

	if (stats->last_entered_at <= stats->last_exited_at || now < stats->last_entered_at)
		return;
	if (check_add_overflow(stats->accumulated, now - stats->last_entered_at, &accumulated))
		accumulated = U64_MAX;
	stats->accumulated = accumulated;
}

int sysmon_stats_query_sleep(enum dsp_id_t dsp_id, struct sleep_stats *lpm,
			     struct sleep_stats_island *lpi)
{
	struct sleep_stats sleep, island;
	unsigned int item;
	int ret;

	if (!sysmon_valid_dsp(dsp_id) || (!lpm && !lpi))
		return -EINVAL;
	if (dsp_id == CDSP && !lpm)
		return -EOPNOTSUPP;
	if (lpm) {
		switch (dsp_id) {
		case ADSP:
			item = SLEEPSTATS_SMEM_ID_ADSP;
			break;
		case CDSP:
			item = SLEEPSTATS_SMEM_ID_CDSP;
			break;
		default:
			item = SLEEPSTATS_SMEM_ID_SLPI;
			break;
		}
		ret = sysmon_query_item(dsp_id, item, &sleep, sizeof(sleep));
		if (ret)
			return ret;
		sysmon_adjust_sleep(&sleep);
	}
	if (lpi && dsp_id != CDSP) {
		ret = sysmon_query_item(dsp_id, SLEEPSTATS_LPI_SMEM_ID,
					&island, sizeof(island));
		if (ret)
			return ret;
		sysmon_adjust_sleep(&island);
	}
	if (lpm)
		*lpm = sleep;
	if (lpi && dsp_id != CDSP)
		memcpy(lpi, &island, sizeof(*lpi));
	return 0;
}
EXPORT_SYMBOL(sysmon_stats_query_sleep);

static void sysmon_print_sleep(struct seq_file *s, const struct sleep_stats *stats)
{
	seq_printf(s, "Count = %u\n", stats->count);
	seq_printf(s, "Last Entered At = %llu\n", stats->last_entered_at);
	seq_printf(s, "Last Exited At = %llu\n", stats->last_exited_at);
	seq_printf(s, "Accumulated Duration = %llu\n", stats->accumulated);
}

static int master_stats_show(struct seq_file *s, void *unused)
{
	enum dsp_id_t dsp_id = (unsigned long)s->private;
	struct sysmon_smem_q6_event_stats votes;
	struct sysmon_smem_power_stats power;
	struct sleep_stats sleep;
	struct sleep_stats_island island;
	struct dsppm_stats dsppm;
	u32 load, utilization;
	int i, ret;

	if (!sysmon_stats_query_q6_votes(dsp_id, &votes)) {
		seq_puts(s, "\nsysMon stats:\n\n");
		seq_printf(s, "Core clock: %u\n", votes.QDSP6_clk);
		seq_printf(s, "Ab vote: %llu\n", ((u64)votes.Ab_vote_msb << 32) | votes.Ab_vote_lsb);
		seq_printf(s, "Ib vote: %llu\n", ((u64)votes.Ib_vote_msb << 32) | votes.Ib_vote_lsb);
		seq_printf(s, "Sleep latency: %u\n", votes.Sleep_latency ?: U32_MAX);
	}
	if (!sysmon_query_item(dsp_id, DSPPMSTATS_SMEM_ID, &dsppm, sizeof(dsppm))) {
		seq_puts(s, "\nDSPPM stats:\n\n");
		seq_printf(s, "Version: %u\n", dsppm.version);
		seq_printf(s, "Sleep latency: %u\n", dsppm.latency_us);
		seq_printf(s, "Timestamp: %u\n", dsppm.timestamp);
		for (i = 0; i < DSPPMSTATS_NUMPD; i++)
			seq_printf(s, "Pid: %d, Num active clients: %u\n",
				   dsppm.pd[i].pid, dsppm.pd[i].num_active);
	}
	if (!sysmon_stats_query_sleep(dsp_id, &sleep, NULL)) {
		seq_puts(s, "\nLPM stats:\n\n");
		sysmon_print_sleep(s, &sleep);
	}
	if (dsp_id == ADSP && !sysmon_stats_query_sleep(dsp_id, NULL, &island)) {
		memcpy(&sleep, &island, sizeof(sleep));
		seq_puts(s, "\nLPI stats:\n\n");
		sysmon_print_sleep(s, &sleep);
	}
	if (!sysmon_stats_query_power_residency(dsp_id, &power)) {
		seq_puts(s, "\nPower Stats:\n\n");
		for (i = 0; i < SYSMON_POWER_STATS_MAX_CLK_LEVELS; i++) {
			if (power.clk_arr[i])
				seq_printf(s, "%u: Core Clock = %u, Active Time = %u\n",
					   i, power.clk_arr[i], power.active_time[i]);
		}
		seq_printf(s, "Power collapse time(sec) = %u\n", power.pc_time);
		seq_printf(s, "LPI time(sec) = %u\n", power.lpi_time);
	}
	if (!sysmon_stats_query_q6_load(dsp_id, &load)) {
		seq_puts(s, "\nQ6 load:\n\n");
		seq_printf(s, "Average Q6 load in KCPS = %u\n", load);
	}
	if (dsp_id != CDSP)
		return 0;
	ret = sysmon_stats_query_hmx_utlization(&utilization);
	if (ret) {
		seq_printf(s, "\nHMX stats not available, error code: %d\n", ret);
	} else {
		seq_puts(s, "\nHMX stats:\n\n");
		seq_printf(s, "HMX utilization in percentage = %u\n", utilization);
	}
	ret = sysmon_stats_query_hvx_utlization(&utilization);
	if (ret) {
		seq_printf(s, "\nHVX stats not available, error code: %d\n", ret);
	} else {
		seq_puts(s, "\nHVX Stats:\n\n");
		seq_printf(s, "HVX utilization in percentage = %u\n", utilization);
	}
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(master_stats);

static int __init sysmon_stats_init(void)
{
	static_assert(sizeof(struct sleep_stats) == 32);
	static_assert(sizeof(struct sleep_stats_island) == sizeof(struct sleep_stats));
	static_assert(sizeof(struct sysmon_smem_q6_event_stats) == 24);
	static_assert(sizeof(struct sysmon_smem_power_stats) == 136);
	static_assert(sizeof(struct sysmon_load_stats) == 12);

	sysmon_debugfs = debugfs_create_dir("sysmon_subsystem_stats", NULL);
	if (!IS_ERR(sysmon_debugfs)) {
		debugfs_create_file("master_adsp_stats", 0444, sysmon_debugfs,
				    (void *)(unsigned long)ADSP, &master_stats_fops);
		debugfs_create_file("master_cdsp_stats", 0444, sysmon_debugfs,
				    (void *)(unsigned long)CDSP, &master_stats_fops);
	}
	return 0;
}

static void __exit sysmon_stats_exit(void)
{
	debugfs_remove_recursive(sysmon_debugfs);
}
module_init(sysmon_stats_init);
module_exit(sysmon_stats_exit);

MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("Qualcomm Technologies, Inc. Sysmon subsystem Stats driver");

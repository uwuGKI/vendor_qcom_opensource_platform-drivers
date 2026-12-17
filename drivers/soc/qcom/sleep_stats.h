/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _ASTON_SLEEP_STATS_H
#define _ASTON_SLEEP_STATS_H

#include <linux/io.h>
#include <linux/platform_device.h>
#include <soc/qcom/soc_sleep_stats.h>

#define DDR_STATS_MAGIC_KEY	0xa1157a75
#define DDR_STATS_MAX_NUM_MODES	20
#define SLEEP_STATS_MAX_RECORDS	3

struct sleep_stats {
	u32 stat_type;
	u32 count;
	u64 last_entered_at;
	u64 last_exited_at;
	u64 accumulated;
};

struct ddr_stats_entry {
	u32 name;
	u32 count;
	u64 duration;
};

struct sleep_stats_region {
	const struct stats_config *config;
	void __iomem *stats;
	void __iomem *ddr;
	size_t size;
	bool freq_update;
};

int sleep_stats_map(struct platform_device *pdev, const struct stats_config *config,
		    struct sleep_stats_region *region);
int sleep_stats_read(struct sleep_stats_region *region, unsigned int index,
		     struct sleep_stats *stats);
int sleep_stats_read_smem(unsigned int host, unsigned int item, struct sleep_stats *stats);
int sleep_stats_read_ddr(struct sleep_stats_region *region, struct ddr_stats_entry *entries);
void sleep_stats_adjust(struct sleep_stats *stats);

#endif

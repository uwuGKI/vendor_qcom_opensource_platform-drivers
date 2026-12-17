// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2021-2023 Qualcomm Innovation Center, Inc. All rights reserved. */

#include <linux/of.h>
#include <linux/overflow.h>
#include <linux/soc/qcom/smem.h>
#include <clocksource/arm_arch_timer.h>
#include "sleep_stats.h"

#define SNAPSHOT_RETRIES 8
#define DDR_HEADER_SIZE 8

static void __iomem *sleep_stats_map_offset(struct device *dev,
					  const struct resource *resource, u32 offset)
{
	void __iomem *locator;
	phys_addr_t address, end;
	resource_size_t size = resource_size(resource);

	if (offset > size || sizeof(u32) > size - offset)
		return ERR_PTR(-EINVAL);
	locator = ioremap(resource->start + offset, sizeof(u32));
	if (!locator)
		return ERR_PTR(-ENOMEM);
	/* The legacy firmware publishes the low address bits in this word. */
	address = resource->start | readl(locator);
	iounmap(locator);
	if (!IS_ALIGNED(address, sizeof(u64)) ||
	    check_add_overflow(address, size - 1, &end))
		return ERR_PTR(-EINVAL);
	locator = devm_ioremap(dev, address, size);
	return locator ?: ERR_PTR(-ENOMEM);
}

int sleep_stats_map(struct platform_device *pdev, const struct stats_config *config,
		    struct sleep_stats_region *region)
{
	struct resource *resource;
	size_t stride;

	static_assert(sizeof(struct sleep_stats) == 32);
	static_assert(sizeof(struct ddr_stats_entry) == 16);
	if (!config || !config->num_records || config->num_records > SLEEP_STATS_MAX_RECORDS)
		return -EINVAL;
	resource = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!resource || resource->end < resource->start)
		return -EINVAL;
	region->size = resource_size(resource);
	stride = sizeof(struct sleep_stats);
	if (config->appended_stats_avail)
		stride += sizeof(struct appended_stats);
	if (region->size < config->num_records * stride)
		return -EINVAL;
	region->stats = sleep_stats_map_offset(&pdev->dev, resource, config->offset_addr);
	if (IS_ERR(region->stats))
		return PTR_ERR(region->stats);
	region->config = config;
	if (config->ddr_offset_addr) {
		region->ddr = sleep_stats_map_offset(&pdev->dev, resource, config->ddr_offset_addr);
		if (IS_ERR(region->ddr))
			return PTR_ERR(region->ddr);
	}
	region->freq_update = of_property_read_bool(pdev->dev.of_node, "ddr-freq-update");
	return 0;
}

static int sleep_stats_snapshot(const void __iomem *address, struct sleep_stats *stats)
{
	struct sleep_stats previous;
	int retry;

	for (retry = 0; retry < SNAPSHOT_RETRIES; retry++) {
		memcpy_fromio(&previous, address, sizeof(previous));
		rmb();
		memcpy_fromio(stats, address, sizeof(*stats));
		if (!memcmp(&previous, stats, sizeof(*stats)))
			return 0;
		cpu_relax();
	}
	return -EAGAIN;
}

int sleep_stats_read(struct sleep_stats_region *region, unsigned int index,
		     struct sleep_stats *stats)
{
	size_t stride = sizeof(*stats);

	if (index >= region->config->num_records)
		return -EINVAL;
	if (region->config->appended_stats_avail)
		stride += sizeof(struct appended_stats);
	return sleep_stats_snapshot(region->stats + index * stride, stats);
}

int sleep_stats_read_smem(unsigned int host, unsigned int item, struct sleep_stats *stats)
{
	struct sleep_stats previous;
	const void *address;
	size_t size;
	int retry;

	address = qcom_smem_get(host, item, &size);
	if (IS_ERR(address))
		return PTR_ERR(address);
	if (size < sizeof(*stats))
		return -EPROTO;
	for (retry = 0; retry < SNAPSHOT_RETRIES; retry++) {
		memcpy(&previous, address, sizeof(previous));
		rmb();
		memcpy(stats, address, sizeof(*stats));
		if (!memcmp(&previous, stats, sizeof(*stats)))
			return 0;
		cpu_relax();
	}
	return -EAGAIN;
}

int sleep_stats_read_ddr(struct sleep_stats_region *region, struct ddr_stats_entry *entries)
{
	u32 count, after;
	int retry;

	if (!region->ddr || region->size < DDR_HEADER_SIZE)
		return -EOPNOTSUPP;
	for (retry = 0; retry < SNAPSHOT_RETRIES; retry++) {
		if (readl(region->ddr) != DDR_STATS_MAGIC_KEY)
			return -EPROTO;
		count = readl(region->ddr + sizeof(u32));
		if (count > DDR_STATS_MAX_NUM_MODES ||
		    count > (region->size - DDR_HEADER_SIZE) / sizeof(*entries))
			return -EPROTO;
		memcpy_fromio(entries, region->ddr + DDR_HEADER_SIZE, count * sizeof(*entries));
		rmb();
		after = readl(region->ddr + sizeof(u32));
		if (count == after)
			return count;
		cpu_relax();
	}
	return -EAGAIN;
}

void sleep_stats_adjust(struct sleep_stats *stats)
{
	u64 now = arch_timer_read_counter();
	u64 accumulated;

	if (stats->last_entered_at <= stats->last_exited_at || now < stats->last_entered_at)
		return;
	if (check_add_overflow(stats->accumulated, now - stats->last_entered_at, &accumulated))
		accumulated = U64_MAX;
	stats->accumulated = accumulated;
}

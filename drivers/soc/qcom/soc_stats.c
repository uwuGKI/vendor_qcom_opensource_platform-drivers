// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2011-2021, The Linux Foundation. All rights reserved.
 * Copyright (c) 2021-2023, Qualcomm Innovation Center, Inc. All rights reserved.
 */

#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/mailbox_client.h>
#include <linux/mailbox/qmp.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/soc/qcom/smem.h>
#include "sleep_stats.h"

#define DRV_ABSENT 0xdeaddead
#define DRV_INVALID 0xffffdead
#define VOTE_MASK 0x3fff

struct subsystem_data {
	const char *name;
	u32 item;
	u32 host;
};

static const struct subsystem_data subsystems[] = {
	{ "modem", 605, 1 },
	{ "wpss", 605, 13 },
	{ "adsp", 606, 2 },
	{ "adsp_island", 613, 2 },
	{ "cdsp", 607, 5 },
	{ "cdsp1", 607, 12 },
	{ "gpdsp0", 607, 17 },
	{ "gpdsp1", 607, 18 },
	{ "slpi", 608, 3 },
	{ "slpi_island", 613, 3 },
	{ "gpu", 609, 0 },
	{ "display", 610, 0 },
	{ "apss", 631, QCOM_SMEM_HOST_ANY },
};

struct soc_stats_data;
struct soc_stats_entry {
	struct soc_stats_data *data;
	const struct subsystem_data *subsystem;
	unsigned int index;
};

struct soc_stats_data {
	struct sleep_stats_region region;
	struct mbox_client client;
	struct mbox_chan *channel;
	struct dentry *directory;
	struct soc_stats_entry entries[SLEEP_STATS_MAX_RECORDS + ARRAY_SIZE(subsystems)];
	u32 drv_max;
	u32 last_aosd_count;
	bool online;
};

static DEFINE_MUTEX(soc_stats_lock);
static struct soc_stats_data *soc_stats;

u64 get_aosd_sleep_exit_time(void)
{
	struct sleep_stats stats;
	u64 exited = 0;
	unsigned int i;

	mutex_lock(&soc_stats_lock);
	if (!soc_stats || !soc_stats->online)
		goto out;
	for (i = 0; i < soc_stats->region.config->num_records; i++) {
		if (sleep_stats_read(&soc_stats->region, i, &stats))
			continue;
		if (memcmp(&stats.stat_type, "aosd", sizeof(stats.stat_type)))
			continue;
		if (stats.count != soc_stats->last_aosd_count) {
			soc_stats->last_aosd_count = stats.count;
			exited = stats.last_exited_at;
		}
		break;
	}
out:
	mutex_unlock(&soc_stats_lock);
	return exited;
}
EXPORT_SYMBOL(get_aosd_sleep_exit_time);

static int soc_stats_send(struct soc_stats_data *data, const char *message)
{
	char buffer[40] = {};
	struct qmp_pkt packet;
	int length, ret;

	if (!data->channel)
		return -EOPNOTSUPP;
	length = strscpy(buffer, message, sizeof(buffer));
	if (length < 0)
		return length;
	packet.data = buffer;
	packet.size = ALIGN(length + 1, sizeof(u32));
	ret = mbox_send_message(data->channel, &packet);
	if (ret < 0)
		return ret;
	/* The AOP updates the shared statistics after acknowledging the command. */
	usleep_range(500, 750);
	return 0;
}

int ddr_stats_freq_sync_send_msg(void)
{
	int ret;

	mutex_lock(&soc_stats_lock);
	ret = soc_stats ? soc_stats_send(soc_stats, "{class: ddr, action: freqsync}") : -ENODEV;
	mutex_unlock(&soc_stats_lock);
	return ret;
}
EXPORT_SYMBOL(ddr_stats_freq_sync_send_msg);

int ddr_stats_get_freq_count(void)
{
	struct ddr_stats_entry entries[DDR_STATS_MAX_NUM_MODES];
	int count, i, frequencies = 0;

	mutex_lock(&soc_stats_lock);
	count = soc_stats ? sleep_stats_read_ddr(&soc_stats->region, entries) : -ENODEV;
	if (count >= 0) {
		for (i = 0; i < count; i++)
			frequencies += ((entries[i].name >> 8) & 0xff) == 1;
		count = frequencies;
	}
	mutex_unlock(&soc_stats_lock);
	return count;
}
EXPORT_SYMBOL(ddr_stats_get_freq_count);

int ddr_stats_get_residency(int freq_count, struct ddr_freq_residency *residency)
{
	struct ddr_stats_entry entries[DDR_STATS_MAX_NUM_MODES];
	int count, i, copied = 0;

	if (freq_count < 0 || !residency)
		return -EINVAL;
	mutex_lock(&soc_stats_lock);
	count = soc_stats ? sleep_stats_read_ddr(&soc_stats->region, entries) : -ENODEV;
	if (count < 0)
		goto unlock;
	for (i = 0; i < count; i++) {
		if (((entries[i].name >> 8) & 0xff) != 1)
			continue;
		if (soc_stats->region.freq_update && !entries[i].count) {
			count = -EAGAIN;
			goto unlock;
		}
	}
	for (i = 0; i < count && copied < freq_count; i++) {
		if (((entries[i].name >> 8) & 0xff) != 1)
			continue;
		residency[copied].freq = entries[i].name >> 16;
		residency[copied].residency = entries[i].duration;
		copied++;
	}
	count = copied;
unlock:
	mutex_unlock(&soc_stats_lock);
	return count;
}
EXPORT_SYMBOL(ddr_stats_get_residency);

int ddr_stats_get_ss_count(void)
{
	int count;

	mutex_lock(&soc_stats_lock);
	count = !soc_stats ? -ENODEV :
		(soc_stats->channel && soc_stats->drv_max ? soc_stats->drv_max : -EOPNOTSUPP);
	mutex_unlock(&soc_stats_lock);
	return count;
}
EXPORT_SYMBOL(ddr_stats_get_ss_count);

int ddr_stats_get_ss_vote_info(int ss_count, struct ddr_stats_ss_vote_info *vote_info)
{
	struct ddr_stats_entry entries[DDR_STATS_MAX_NUM_MODES];
	struct soc_stats_data *data;
	size_t offset;
	u32 value;
	int count, i, ret;

	if (!vote_info || ss_count <= 0)
		return -EINVAL;
	mutex_lock(&soc_stats_lock);
	data = soc_stats;
	if (!data) {
		ret = -ENODEV;
		goto unlock;
	}
	if (!data->drv_max || ss_count != data->drv_max) {
		ret = -EINVAL;
		goto unlock;
	}
	ret = soc_stats_send(data, "{class: ddr, res: drvs_ddr_votes}");
	if (ret)
		goto unlock;
	count = sleep_stats_read_ddr(&data->region, entries);
	if (count < 0) {
		ret = count;
		goto unlock;
	}
	offset = 8 + count * sizeof(*entries);
	if (ss_count > (data->region.size - offset) / sizeof(u32)) {
		ret = -EPROTO;
		goto unlock;
	}
	for (i = 0; i < ss_count; i++) {
		value = readl(data->region.ddr + offset + i * sizeof(u32));
		if (value == DRV_ABSENT || value == DRV_INVALID) {
			vote_info[i].ab = value;
			vote_info[i].ib = value;
		} else {
			vote_info[i].ab = (value >> 14) & VOTE_MASK;
			vote_info[i].ib = value & VOTE_MASK;
		}
	}
unlock:
	mutex_unlock(&soc_stats_lock);
	return ret;
}
EXPORT_SYMBOL(ddr_stats_get_ss_vote_info);

static void print_sleep_stats(struct seq_file *s, struct sleep_stats *stats)
{
	sleep_stats_adjust(stats);
	seq_printf(s, "Count = %u\n", stats->count);
	seq_printf(s, "Last Entered At = %llu\n", stats->last_entered_at);
	seq_printf(s, "Last Exited At = %llu\n", stats->last_exited_at);
	seq_printf(s, "Accumulated Duration = %llu\n", stats->accumulated);
}

static int soc_sleep_stats_show(struct seq_file *s, void *unused)
{
	struct soc_stats_entry *entry = s->private;
	struct soc_stats_data *data;
	struct sleep_stats stats;
	u32 votes;
	int ret;

	ret = debugfs_file_get(s->file->f_path.dentry);
	if (ret)
		return ret;
	mutex_lock(&soc_stats_lock);
	data = entry->data;
	if (!data->online) {
		ret = -ENODEV;
		goto unlock;
	}
	if (entry->subsystem)
		ret = sleep_stats_read_smem(entry->subsystem->host, entry->subsystem->item, &stats);
	else
		ret = sleep_stats_read(&data->region, entry->index, &stats);
	if (ret)
		goto unlock;
	print_sleep_stats(s, &stats);
	if (!entry->subsystem && data->region.config->appended_stats_avail) {
		votes = readl(data->region.stats + entry->index *
			      (sizeof(stats) + sizeof(struct appended_stats)) + sizeof(stats));
		seq_printf(s, "Client_votes = %#x\n", votes);
	}
unlock:
	mutex_unlock(&soc_stats_lock);
	debugfs_file_put(s->file->f_path.dentry);
	return ret;
}
DEFINE_SHOW_ATTRIBUTE(soc_sleep_stats);

static int ddr_stats_show(struct seq_file *s, void *unused)
{
	struct soc_stats_data *data = s->private;
	struct ddr_stats_entry entries[DDR_STATS_MAX_NUM_MODES];
	u32 type, percent;
	u64 lpm_total = 0, freq_total = 0, total;
	int count, i, lpm_count = 0, ret;

	ret = debugfs_file_get(s->file->f_path.dentry);
	if (ret)
		return ret;
	mutex_lock(&soc_stats_lock);
	if (!data->online) {
		ret = -ENODEV;
		goto unlock;
	}
	if (data->region.freq_update) {
		ret = soc_stats_send(data, "{class: ddr, action: freqsync}");
		if (ret)
			goto unlock;
	}
	count = sleep_stats_read_ddr(&data->region, entries);
	if (count < 0) {
		ret = count;
		goto unlock;
	}
	for (i = 0; i < count; i++) {
		type = (entries[i].name >> 8) & 0xff;
		if (type == 0)
			lpm_total += min(entries[i].duration, U64_MAX - lpm_total);
		else if (type == 1)
			freq_total += min(entries[i].duration, U64_MAX - freq_total);
	}
	for (i = 0; i < count; i++) {
		type = (entries[i].name >> 8) & 0xff;
		total = type == 0 ? lpm_total : freq_total;
		percent = total ? mul_u64_u64_div_u64(entries[i].duration, 100, total) : 0;
		if (type == 0) {
			seq_printf(s, "LPM %d:\tName:0x%x\tcount:%u\tDuration (ticks):%llu (~%u%%)\n",
				   ++lpm_count, entries[i].name & 0xff, entries[i].count,
				   entries[i].duration, percent);
		} else if (type == 1 && (entries[i].name >> 16)) {
			if (data->region.freq_update && !entries[i].count) {
				ret = -EAGAIN;
				goto unlock;
			}
			seq_printf(s, "Freq %uMhz:\tCP IDX:%u\tDuration (ticks):%llu (~%u%%)\n",
				   entries[i].name >> 16, entries[i].name & 0x1f,
				   entries[i].duration, percent);
		}
	}
unlock:
	mutex_unlock(&soc_stats_lock);
	debugfs_file_put(s->file->f_path.dentry);
	return ret;
}
DEFINE_SHOW_ATTRIBUTE(ddr_stats);

static void soc_stats_release(void *private)
{
	struct soc_stats_data *data = private;

	mutex_lock(&soc_stats_lock);
	data->online = false;
	if (soc_stats == data)
		soc_stats = NULL;
	mutex_unlock(&soc_stats_lock);
	debugfs_remove_recursive(data->directory);
	if (data->channel)
		mbox_free_channel(data->channel);
}

static int soc_sleep_stats_probe(struct platform_device *pdev)
{
	const struct stats_config *config = device_get_match_data(&pdev->dev);
	struct soc_stats_data *data;
	struct soc_stats_entry *entry;
	struct sleep_stats stats;
	char name[sizeof(u32) + 1];
	const char *subsystem;
	int ret, i, j, next;

	data = devm_kzalloc(&pdev->dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;
	ret = sleep_stats_map(pdev, config, &data->region);
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(&pdev->dev, soc_stats_release, data);
	if (ret)
		return ret;
	if (config->ddr_offset_addr) {
		of_property_read_u32(pdev->dev.of_node, "qcom,drv-max", &data->drv_max);
		if (data->drv_max > (data->region.size - 8) / sizeof(u32))
			return -EINVAL;
		data->client.dev = &pdev->dev;
		data->client.tx_block = true;
		data->client.tx_tout = 1000;
		data->channel = mbox_request_channel(&data->client, 0);
		if (IS_ERR(data->channel)) {
			ret = PTR_ERR(data->channel);
			data->channel = NULL;
			if (data->region.freq_update || ret == -EPROBE_DEFER)
				return dev_err_probe(&pdev->dev, ret, "DDR statistics mailbox unavailable\n");
		}
	}
	mutex_lock(&soc_stats_lock);
	if (soc_stats) {
		mutex_unlock(&soc_stats_lock);
		return -EBUSY;
	}
	soc_stats = data;
	data->online = true;
	mutex_unlock(&soc_stats_lock);
	data->directory = debugfs_create_dir("qcom_sleep_stats", NULL);
	if (IS_ERR(data->directory))
		return 0;
	for (i = 0; i < config->num_records; i++) {
		ret = sleep_stats_read(&data->region, i, &stats);
		if (ret)
			return ret;
		memcpy(name, &stats.stat_type, sizeof(u32));
		name[sizeof(u32)] = '\0';
		strim(name);
		entry = &data->entries[i];
		entry->data = data;
		entry->index = i;
		debugfs_create_file(name, 0444, data->directory, entry, &soc_sleep_stats_fops);
	}
	next = config->num_records;
	i = 0;
	while (!of_property_read_string_index(pdev->dev.of_node, "ss-name", i++, &subsystem)) {
		for (j = 0; j < ARRAY_SIZE(subsystems); j++) {
			if (strcmp(subsystem, subsystems[j].name))
				continue;
			if (next >= ARRAY_SIZE(data->entries))
				return -E2BIG;
			entry = &data->entries[next++];
			entry->data = data;
			entry->subsystem = &subsystems[j];
			debugfs_create_file(subsystem, 0444, data->directory, entry, &soc_sleep_stats_fops);
			break;
		}
	}
	if (data->region.ddr && readl(data->region.ddr) == DDR_STATS_MAGIC_KEY)
		debugfs_create_file("ddr_stats", 0444, data->directory, data, &ddr_stats_fops);
	return 0;
}

static const struct stats_config rpm_data = {
	.offset_addr = 0x14,
	.num_records = 2,
	.appended_stats_avail = true,
};

static const struct stats_config rpmh_legacy_data = {
	.offset_addr = 0x4,
	.num_records = 3,
};

static const struct stats_config rpmh_data = {
	.offset_addr = 0x4,
	.ddr_offset_addr = 0x1c,
	.num_records = 3,
};

static const struct of_device_id soc_sleep_stats_table[] = {
	{ .compatible = "qcom,rpm-sleep-stats", .data = &rpm_data },
	{ .compatible = "qcom,rpmh-sleep-stats-legacy", .data = &rpmh_legacy_data },
	{ .compatible = "qcom,rpmh-sleep-stats", .data = &rpmh_data },
	{}
};
MODULE_DEVICE_TABLE(of, soc_sleep_stats_table);

static struct platform_driver soc_sleep_stats_driver = {
	.probe = soc_sleep_stats_probe,
	.driver = {
		.name = "soc_sleep_stats",
		.of_match_table = soc_sleep_stats_table,
	},
};
module_platform_driver(soc_sleep_stats_driver);

MODULE_DESCRIPTION("Qualcomm Technologies, Inc. (QTI) SoC Sleep Stats driver");
MODULE_LICENSE("GPL v2");

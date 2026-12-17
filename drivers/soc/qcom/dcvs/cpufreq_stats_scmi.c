// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2023, Qualcomm Innovation Center, Inc. All rights reserved. */

#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/devm-helpers.h>
#include <linux/err.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/overflow.h>
#include <linux/scmi_cpufreq_stats.h>
#include <linux/scmi_protocol.h>
#include <linux/slab.h>
#include <linux/unaligned.h>

#define STATS_SIGNATURE 0x50455246
#define STATS_HEADER_SIZE 16
#define MATCH_SEQUENCE_OFFSET 12
#define DOMAIN_HEADER_SIZE 16
#define LEVEL_SIZE 24
#define SNAPSHOT_RETRIES 100
#define SNAPSHOT_FAST_RETRIES 20
#define SNAPSHOT_BURST 8
#define PROBE_RETRIES 6
#define COUNTER_RECHECKS 5
#define CROSSCHECK_POLLS 48
#define CROSSCHECK_MATCHES 3
#define CROSSCHECK_MASK 0x80000001U

struct stats_info;
struct clkdom_entry {
	struct stats_info *info;
	u32 offset;
	u16 levels;
	bool residency;
	bool observed;
};

struct stats_info {
	void __iomem *base;
	u32 size;
	struct dentry *directory;
	struct clkdom_entry *entries;
	struct device *dev;
	struct delayed_work counter_check;
	u16 domains;
	unsigned int rechecks;
	bool aston;
};

static int stats_domain_layout(const void *header, u32 size, u32 offset,
				u16 *levels)
{
	u32 count = get_unaligned_le16(header);

	if (offset > size || DOMAIN_HEADER_SIZE > size - offset)
		return -EINVAL;
	if (count > (size - offset - DOMAIN_HEADER_SIZE) / LEVEL_SIZE)
		return -EINVAL;
	*levels = count;
	return 0;
}

struct stats_observation {
	u32 first, last;
	unsigned int zero, odd, changed;
	u32 verified_first, verified_last;
	unsigned int matches, mismatches;
};

static int stats_snapshot(struct stats_info *info, u32 offset, void *buffer,
			  size_t size, struct stats_observation *obs)
{
	int retry, poll;

	if (info->size < STATS_HEADER_SIZE || offset > info->size ||
	    size > info->size - offset)
		return -EINVAL;
	for (retry = 0; retry < SNAPSHOT_RETRIES; retry++) {
		/*
		 * Catch short publication windows without a timer wakeup on
		 * every busy read. Only one table copy per outer attempt.
		 */
		for (poll = 0; poll < SNAPSHOT_BURST; poll++) {
			u32 before = readl(info->base + MATCH_SEQUENCE_OFFSET);
			u32 after;

			if (obs) {
				if (!retry && !poll)
					obs->first = before;
				obs->last = before;
			}
			if (!before || (before & 1)) {
				if (obs) {
					obs->zero += !before;
					obs->odd += before & 1;
				}
				cpu_relax();
				continue;
			}
			memcpy_fromio(buffer, info->base + offset, size);
			rmb();
			after = readl(info->base + MATCH_SEQUENCE_OFFSET);
			if (obs)
				obs->last = after;
			if (before == after)
				return 0;
			if (obs)
				obs->changed++;
			break;
		}
		if (retry + 1 < SNAPSHOT_FAST_RETRIES)
			usleep_range(10, 20);
		else if (retry + 1 < SNAPSHOT_RETRIES)
			usleep_range(1000, 1500);
	}
	return -EAGAIN;
}

/*
 * Some Aston warm boots show a moving, predominantly odd publication
 * counter. Never reinterpret its low bit for the SCMI files. For the
 * explicitly separate observed_* files, require the same complete image
 * in three successive windows. The middle copy is bracketed by identical
 * images on both sides. A stalled writer cannot pass by holding one value.
 */
static int stats_crosscheck(struct stats_info *info, u32 offset, void *buffer,
			    size_t size, struct stats_observation *obs)
{
	unsigned int poll;
	u32 prev = 0;
	void *next;
	int ret = -EAGAIN;

	if (offset > info->size || size > info->size - offset ||
	    size < DOMAIN_HEADER_SIZE + LEVEL_SIZE)
		return -EINVAL;
	if (!info->aston || obs->zero || obs->odd < SNAPSHOT_RETRIES * SNAPSHOT_BURST / 2 ||
	    (obs->first & CROSSCHECK_MASK) != CROSSCHECK_MASK ||
	    (obs->last & CROSSCHECK_MASK) != CROSSCHECK_MASK || obs->last <= obs->first)
		return -EAGAIN;

	next = kvmalloc(size, GFP_KERNEL);
	if (!next)
		return -ENOMEM;
	for (poll = 0; poll < CROSSCHECK_POLLS; poll++) {
		u32 before, after;

		if (poll)
			usleep_range(100, 150);
		before = readl(info->base + MATCH_SEQUENCE_OFFSET);
		if ((before & CROSSCHECK_MASK) != CROSSCHECK_MASK || before < obs->last ||
		    before < prev)
			break;
		if (before == prev)
			continue;

		memcpy_fromio(next, info->base + offset, size);
		rmb();
		after = readl(info->base + MATCH_SEQUENCE_OFFSET);
		if (before != after) {
			obs->matches = 0;
			obs->mismatches++;
			continue;
		}
		if (!obs->matches || before - prev != 2 || memcmp(buffer, next, size)) {
			if (obs->matches)
				obs->mismatches++;
			memcpy(buffer, next, size);
			obs->verified_first = before;
			obs->matches = 1;
		} else {
			obs->matches++;
		}
		prev = before;
		obs->verified_last = after;
		if (obs->matches == CROSSCHECK_MATCHES) {
			ret = 0;
			break;
		}
	}
	kvfree(next);
	return ret;
}

/* Keep one complete formatted image per open file. A short read or EOF
 * must not fetch a different counter generation or fail on a busy writer.
 * A read from offset zero requests a fresh image, even after a seek.
 */
struct stats_reader {
	struct mutex lock;
	char *output;
	size_t length;
};

static int stats_open(struct inode *inode, struct file *file)
{
	struct stats_reader *reader = kzalloc(sizeof(*reader), GFP_KERNEL);

	if (!reader)
		return -ENOMEM;
	mutex_init(&reader->lock);
	file->private_data = reader;
	return 0;
}

static int stats_release(struct inode *inode, struct file *file)
{
	struct stats_reader *reader = file->private_data;

	kvfree(reader->output);
	mutex_destroy(&reader->lock);
	kfree(reader);
	return 0;
}

static int stats_refresh(struct stats_reader *reader, struct clkdom_entry *entry)
{
	struct stats_observation obs = {};
	struct stats_info *info = entry->info;
	void *snapshot;
	size_t snapshot_size, output_size, length = 0;
	u16 levels;
	unsigned int i;
	int ret;

	/* Probe rejects zero levels. A failed refresh leaves no readable image. */
	reader->length = 0;
	snapshot_size = DOMAIN_HEADER_SIZE + (size_t)entry->levels * LEVEL_SIZE;
	snapshot = kvmalloc(snapshot_size, GFP_KERNEL);
	if (!snapshot)
		return -ENOMEM;
	ret = stats_snapshot(info, entry->offset, snapshot, snapshot_size,
			     entry->observed ? &obs : NULL);
	if (ret == -EAGAIN && entry->observed)
		ret = stats_crosscheck(info, entry->offset, snapshot, snapshot_size, &obs);
	if (ret)
		goto free_snapshot;
	ret = stats_domain_layout(snapshot, info->size, entry->offset, &levels);
	if (ret)
		goto free_snapshot;
	if (levels != entry->levels) {
		ret = -EAGAIN;
		goto free_snapshot;
	}
	/* u32 frequency, space, u64 counter, newline and terminator. */
	output_size = (size_t)levels * 33 + 1;
	if (!reader->output) {
		reader->output = kvmalloc(output_size, GFP_KERNEL);
		if (!reader->output) {
			ret = -ENOMEM;
			goto free_snapshot;
		}
	}
	for (i = 0; i < levels; i++) {
		const void *level = snapshot + DOMAIN_HEADER_SIZE + i * LEVEL_SIZE;
		u32 frequency = get_unaligned_le32(level);
		u64 value = get_unaligned_le64(level + (entry->residency ? 16 : 8));

		length += scnprintf(reader->output + length, output_size - length,
				    "%u %llu\n", frequency, value);
	}
	reader->length = length;
free_snapshot:
	kvfree(snapshot);
	return ret;
}

static ssize_t stats_get(struct file *file, char __user *user, size_t count, loff_t *position)
{
	struct stats_reader *reader = file->private_data;
	ssize_t ret;

	if (*position < 0)
		return -EINVAL;
	if (!count)
		return 0;
	ret = mutex_lock_interruptible(&reader->lock);
	if (ret)
		return ret;
	ret = debugfs_file_get(file->f_path.dentry);
	if (ret)
		goto unlock;
	if (!*position || !reader->length) {
		ret = stats_refresh(reader, file_inode(file)->i_private);
		if (ret)
			goto put_file;
	}
	ret = simple_read_from_buffer(user, count, position, reader->output, reader->length);
put_file:
	debugfs_file_put(file->f_path.dentry);
unlock:
	mutex_unlock(&reader->lock);
	return ret;
}

static const struct file_operations stats_ops = {
	.owner = THIS_MODULE,
	.open = stats_open,
	.release = stats_release,
	.read = stats_get,
	.llseek = default_llseek,
};

static void stats_remove_debugfs(void *private)
{
	struct stats_info *info = private;

	debugfs_remove_recursive(info->directory);
}

/* Share a bounded retry budget across all domains during probe only. */
static bool stats_retry_busy(int ret, unsigned int *remaining)
{
	if (ret != -EAGAIN || !*remaining)
		return false;
	--*remaining;
	msleep(20);
	return true;
}

/*
 * Revision 1 has a fixed layout. match_sequence protects live counters,
 * not the signature, offset directory or number of performance levels.
 * Compare just those immutable fields, never the current level or timestamps.
 */
static int stats_probe_layout(struct stats_info *info, u32 offset, void *buffer,
			      size_t size, unsigned int *remaining)
{
	u8 check[MATCH_SEQUENCE_OFFSET];

	if (!size || size > sizeof(check) || offset > info->size ||
	    size > info->size - offset)
		return -EINVAL;
	do {
		memcpy_fromio(buffer, info->base + offset, size);
		rmb();
		memcpy_fromio(check, info->base + offset, size);
		if (!memcmp(buffer, check, size))
			return 0;
	} while (stats_retry_busy(-EAGAIN, remaining));
	return -EAGAIN;
}

/* Exercise the same full-domain reads as debugfs, off the module load path. */
static void stats_check_counters(struct work_struct *work)
{
	struct stats_info *info = container_of(to_delayed_work(work), struct stats_info,
					      counter_check);
	struct device *dev = info->dev;
	u16 i, busy = 0, observed = 0;
	bool failed = false;
	int ret;

	for (i = 0; i < info->domains; i++) {
		struct clkdom_entry *entry = &info->entries[i * 2];
		struct stats_observation obs = {};
		size_t size = DOMAIN_HEADER_SIZE + (size_t)entry->levels * LEVEL_SIZE;
		void *sample = kvmalloc(size, GFP_KERNEL);

		if (!sample) {
			dev_warn(dev, "domain %u counter check allocation failed\n", i);
			failed = true;
			continue;
		}
		ret = stats_snapshot(info, entry->offset, sample, size, &obs);
		if (!ret && get_unaligned_le16(sample) != entry->levels)
			ret = -EPROTO;
		dev_info(dev, "counter check %u domain %u: rc=%d seq=%u..%u zero=%u odd=%u changed=%u\n",
			 info->rechecks, i, ret, obs.first, obs.last, obs.zero, obs.odd, obs.changed);
		if (ret == -EAGAIN && info->aston) {
			ret = stats_crosscheck(info, entry->offset, sample, size, &obs);
			if (!ret && get_unaligned_le16(sample) != entry->levels)
				ret = -EPROTO;
			if (!ret)
				observed++;
			dev_info(dev, "domain %u observed rc=%d markers=%u..%u matches=%u resets=%u\n",
				 i, ret, obs.verified_first, obs.verified_last,
				 obs.matches, obs.mismatches);
		}
		kvfree(sample);
		if (!ret)
			continue;
		if (ret == -EAGAIN) {
			busy++;
			continue;
		}
		dev_warn(dev, "domain %u counter check failed: %d\n", i, ret);
		failed = true;
	}
	if (failed)
		return;
	/* An observation must never consume a successful SCMI recheck. */
	if (observed)
		dev_info(dev, "counter sources: strict=%u observed=%u unavailable=%u after %u rechecks\n",
			 info->domains - busy - observed, observed, busy, info->rechecks);
	if (busy || observed) {
		unsigned int delay;

		/* Aston can still be publishing odd sequences after the 16s
		 * retry. Allow two sparse checks without extending probe time.
		 */
		if (info->rechecks < COUNTER_RECHECKS)
			delay = 1U << info->rechecks;
		else if (info->aston && info->rechecks < COUNTER_RECHECKS + 2)
			delay = 30U << (info->rechecks - COUNTER_RECHECKS);
		else {
			dev_warn(dev, "counter sample unavailable: %u/%u domains busy (strict), %u observed\n",
				 busy + observed, info->domains, observed);
			return;
		}
		info->rechecks++;
		schedule_delayed_work(&info->counter_check, delay * HZ);
		return;
	}
	dev_info(dev, "counter samples consistent: %u domains after %u rechecks\n",
		 info->domains, info->rechecks);
}

static int scmi_cpufreq_stats_probe(struct scmi_device *sdev)
{
	const struct scmi_cpufreq_stats_vendor_ops *ops;
	struct scmi_protocol_handle *ph;
	struct cpufreq_stats_prot_attr attributes = {};
	struct device *dev = &sdev->dev;
	struct stats_info *info;
	struct dentry *directory, *file;
	const char *model;
	u64 physical, end;
	u8 header[MATCH_SEQUENCE_OFFSET];
	u16 domains, i;
	unsigned int kind;
	unsigned int remaining = PROBE_RETRIES;
	u32 size;
	int ret;

	if (!sdev->handle)
		return -ENODEV;
	/* The vendor protocol also queries firmware during instance_init. */
	do {
		ops = sdev->handle->devm_protocol_get(sdev, SCMI_CPUFREQ_STATS_PROTOCOL, &ph);
	} while (IS_ERR(ops) && stats_retry_busy(PTR_ERR(ops), &remaining));
	if (IS_ERR(ops))
		return dev_err_probe(dev, PTR_ERR(ops), "statistics protocol unavailable\n");
	do {
		ret = ops->cpufreq_stats_info_get(ph, &attributes);
	} while (stats_retry_busy(ret, &remaining));
	if (ret)
		return dev_err_probe(dev, ret, "statistics address request failed\n");
	physical = le32_to_cpu(attributes.statistics_address_low) |
		(u64)le32_to_cpu(attributes.statistics_address_high) << 32;
	size = le32_to_cpu(attributes.statistics_len);
	if (!physical || size < STATS_HEADER_SIZE || check_add_overflow(physical, (u64)size - 1, &end))
		return -EINVAL;
	info = devm_kzalloc(dev, sizeof(*info), GFP_KERNEL);
	if (!info)
		return -ENOMEM;
	info->size = size;
	info->base = devm_ioremap(dev, physical, size);
	if (!info->base)
		return -ENOMEM;
	ret = stats_probe_layout(info, 0, header, sizeof(header), &remaining);
	if (ret)
		return dev_err_probe(dev, ret, "statistics header unavailable\n");
	if (get_unaligned_le32(header) != STATS_SIGNATURE || get_unaligned_le16(header + 4) != 1)
		return -EPROTO;
	domains = get_unaligned_le16(header + 8);
	if (!domains || domains > (size - STATS_HEADER_SIZE) / sizeof(u32))
		return -EINVAL;
	info->aston = domains == 4 && !of_property_read_string(of_root, "model", &model) &&
		      !strcmp(model, "Qualcomm Technologies, Inc. Kalama MTP,aston");
	info->entries = devm_kcalloc(dev, domains * (info->aston ? 4 : 2),
				     sizeof(*info->entries), GFP_KERNEL);
	if (!info->entries)
		return -ENOMEM;
	for (i = 0; i < domains; i++) {
		u8 level_count[sizeof(u16)];
		__le32 word_offset;
		u32 offset;
		u16 levels;

		ret = stats_probe_layout(info, STATS_HEADER_SIZE + i * sizeof(word_offset),
					 &word_offset, sizeof(word_offset), &remaining);
		if (ret)
			return dev_err_probe(dev, ret, "domain %u offset unavailable\n", i);
		if (check_mul_overflow(le32_to_cpu(word_offset), 4U, &offset) ||
		    offset < STATS_HEADER_SIZE + domains * sizeof(word_offset))
			return -EINVAL;
		ret = stats_probe_layout(info, offset, level_count,
					 sizeof(level_count), &remaining);
		if (ret)
			return dev_err_probe(dev, ret, "domain %u header unavailable\n", i);
		ret = stats_domain_layout(level_count, size, offset, &levels);
		if (ret || !levels)
			return -EINVAL;
		for (kind = 0; kind < 2; kind++) {
			struct clkdom_entry *entry = &info->entries[i * 2 + kind];

			entry->info = info;
			entry->offset = offset;
			entry->levels = levels;
			entry->residency = kind != 0;
			if (info->aston) {
				entry[domains * 2] = *entry;
				entry[domains * 2].observed = true;
			}
		}
	}
	info->directory = debugfs_create_dir("cpufreq_stats", NULL);
	if (IS_ERR(info->directory))
		return PTR_ERR(info->directory);
	ret = devm_add_action_or_reset(dev, stats_remove_debugfs, info);
	if (ret)
		return ret;
	for (i = 0; i < domains; i++) {
		char name[24];

		snprintf(name, sizeof(name), "clkdom%u", i);
		directory = debugfs_create_dir(name, info->directory);
		if (IS_ERR(directory))
			return PTR_ERR(directory);
		file = debugfs_create_file("usage", 0400, directory,
					   &info->entries[i * 2], &stats_ops);
		if (IS_ERR(file))
			return PTR_ERR(file);
		file = debugfs_create_file("time_in_state", 0400, directory,
					   &info->entries[i * 2 + 1], &stats_ops);
		if (IS_ERR(file))
			return PTR_ERR(file);
		if (info->aston) {
			struct clkdom_entry *extra = &info->entries[(domains + i) * 2];

			file = debugfs_create_file("observed_usage", 0400, directory,
						   &extra[0], &stats_ops);
			if (IS_ERR(file))
				return PTR_ERR(file);
			file = debugfs_create_file("observed_time_in_state", 0400, directory,
						   &extra[1], &stats_ops);
			if (IS_ERR(file))
				return PTR_ERR(file);
		}
	}
	info->dev = dev;
	info->domains = domains;
	ret = devm_delayed_work_autocancel(dev, &info->counter_check, stats_check_counters);
	if (ret)
		return ret;
	dev_info(dev, "statistics layout ready: %u domains, %u probe retries\n",
		 domains, PROBE_RETRIES - remaining);
	schedule_delayed_work(&info->counter_check, 0);
	return 0;
}

static const struct scmi_device_id scmi_id_table[] = {
	{ .protocol_id = SCMI_CPUFREQ_STATS_PROTOCOL, .name = "scmi_cpufreq_stats_protocol" },
	{}
};
MODULE_DEVICE_TABLE(scmi, scmi_id_table);

static struct scmi_driver scmi_cpufreq_stats_driver = {
	.name = "scmi-cpufreq-stats-driver",
	.probe = scmi_cpufreq_stats_probe,
	.id_table = scmi_id_table,
};
module_scmi_driver(scmi_cpufreq_stats_driver);
MODULE_SOFTDEP("pre: cpufreq_stats_vendor");
MODULE_DESCRIPTION("ARM SCMI CPUFREQ STATS driver");
MODULE_LICENSE("GPL v2");

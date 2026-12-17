// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2013-2019, 2021 The Linux Foundation. All rights reserved.
 * Copyright (c) 2022-2024 Qualcomm Innovation Center, Inc. All rights reserved.
 * Copyright (c) 2026 Aston kernel contributors.
 */

#include <linux/delay.h>
#include <linux/io.h>
#include <linux/kobject.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/of_address.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/suspend.h>
#include <linux/sysfs.h>
#include <soc/qcom/boot_stats.h>
#include <soc/qcom/soc_sleep_stats.h>
#include <asm/arch_timer.h>

#define MARKER_STRING_WIDTH 40
#define BOOTKPI_BUF_SIZE (PAGE_SIZE * 4)
#define MAX_NUM_MARKERS (BOOTKPI_BUF_SIZE / 55)
#define COUNTER_RETRIES 10

/* Bootloader-owned IMEM ABI, eight consecutive little-endian 32-bit ticks. */
struct boot_stats {
	u32 bootloader_start;
	u32 bootloader_end;
	u32 bootloader_load_boot_start;
	u32 bootloader_load_boot_end;
	u32 bootloader_load_vendor_boot_start;
	u32 bootloader_load_vendor_boot_end;
	u32 bootloader_load_init_boot_start;
	u32 bootloader_load_init_boot_end;
} __packed;

struct boot_marker {
	char name[MARKER_STRING_WIDTH];
	u64 ticks;
};

static DEFINE_RAW_SPINLOCK(boot_stats_lock);
static struct boot_marker markers[MAX_NUM_MARKERS];
static unsigned int marker_count;
static void __iomem *boot_imem, *mpm_counter, *mpm_hr_counter;
static u32 mpm_frequency;
static bool boot_stats_online;
static struct kobject *bootkpi_obj;

static u64 boot_stats_sclk_locked(void)
{
	u32 previous, sample;
	int attempt, retry;

	if (!boot_stats_online || !mpm_counter)
		return (u64)-EINVAL;
	for (attempt = 0; attempt < 3; attempt++) {
		previous = readl_relaxed(mpm_counter);
		for (retry = 0; retry < COUNTER_RETRIES; retry++) {
			udelay(1);
			sample = readl_relaxed(mpm_counter);
			if (previous == sample && sample)
				return sample;
			previous = sample;
		}
	}
	return 0;
}

unsigned long long msm_timer_get_sclk_ticks(void)
{
	unsigned long flags;
	u64 ticks;

	raw_spin_lock_irqsave(&boot_stats_lock, flags);
	ticks = boot_stats_sclk_locked();
	raw_spin_unlock_irqrestore(&boot_stats_lock, flags);
	return ticks;
}
EXPORT_SYMBOL(msm_timer_get_sclk_ticks);

unsigned long long msm_hr_timer_get_sclk_ticks(void)
{
	unsigned long flags;
	u32 high, low;
	u64 ticks = (u64)-EINVAL;
	int retry;

	raw_spin_lock_irqsave(&boot_stats_lock, flags);
	if (!boot_stats_online || !mpm_hr_counter)
		goto out;
	ticks = 0;
	for (retry = 0; retry < COUNTER_RETRIES; retry++) {
		high = readl_relaxed(mpm_hr_counter + 0xc);
		low = readl_relaxed(mpm_hr_counter + 0x8);
		if (high == readl_relaxed(mpm_hr_counter + 0xc)) {
			ticks = (u64)high << 32 | low;
			break;
		}
	}
out:
	raw_spin_unlock_irqrestore(&boot_stats_lock, flags);
	return ticks;
}
EXPORT_SYMBOL(msm_hr_timer_get_sclk_ticks);

static void boot_marker_record_locked(const char *name, u64 ticks)
{
	char truncated[MARKER_STRING_WIDTH];
	unsigned int i;

	if (!name || !*name || !boot_stats_online)
		return;
	strscpy(truncated, name, sizeof(truncated));
	for (i = 0; i < marker_count; i++)
		if (!strcmp(markers[i].name, truncated))
			break;
	if (i == marker_count) {
		if (marker_count == MAX_NUM_MARKERS)
			return;
		marker_count++;
		strscpy(markers[i].name, truncated, sizeof(markers[i].name));
	}
	markers[i].ticks = ticks;
}

void place_marker(const char *name)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&boot_stats_lock, flags);
	boot_marker_record_locked(name, boot_stats_sclk_locked());
	raw_spin_unlock_irqrestore(&boot_stats_lock, flags);
}
EXPORT_SYMBOL(place_marker);

void destroy_marker(const char *name)
{
	unsigned long flags;
	unsigned int i = 0;

	if (!name)
		return;
	raw_spin_lock_irqsave(&boot_stats_lock, flags);
	while (i < marker_count) {
		if (!strstr(markers[i].name, name)) {
			i++;
			continue;
		}
		marker_count--;
		memmove(&markers[i], &markers[i + 1], (marker_count - i) * sizeof(*markers));
	}
	raw_spin_unlock_irqrestore(&boot_stats_lock, flags);
}
EXPORT_SYMBOL(destroy_marker);

static ssize_t bootkpi_reader(struct file *file, struct kobject *obj,
			      const struct bin_attribute *attr, char *buffer, loff_t offset, size_t count)
{
	struct boot_marker *snapshot;
	unsigned int i, number;
	unsigned long flags;
	u32 frequency;
	u64 seconds, remainder;
	char *text;
	size_t length = 0;
	ssize_t ret;

	if (offset < 0)
		return -EINVAL;
	if (!count)
		return 0;
	snapshot = kmalloc_array(MAX_NUM_MARKERS, sizeof(*snapshot), GFP_KERNEL);
	if (!snapshot)
		return -ENOMEM;
	text = kmalloc(BOOTKPI_BUF_SIZE, GFP_KERNEL);
	if (!text) {
		kfree(snapshot);
		return -ENOMEM;
	}
	raw_spin_lock_irqsave(&boot_stats_lock, flags);
	number = marker_count;
	frequency = mpm_frequency;
	memcpy(snapshot, markers, number * sizeof(*markers));
	raw_spin_unlock_irqrestore(&boot_stats_lock, flags);
	for (i = 0; i < number && length < BOOTKPI_BUF_SIZE - 1; i++) {
		seconds = div64_u64_rem(snapshot[i].ticks, frequency, &remainder);
		length += scnprintf(text + length, BOOTKPI_BUF_SIZE - length, "%-40s%8llu.%03llu s\n",
				    snapshot[i].name, seconds, div_u64(remainder * 1000, frequency));
	}
	ret = memory_read_from_buffer(buffer, count, &offset, text, length);
	kfree(text);
	kfree(snapshot);
	return ret;
}

static ssize_t bootkpi_writer(struct file *file, struct kobject *obj,
			      const struct bin_attribute *attr, char *buffer, loff_t offset, size_t count)
{
	char name[MARKER_STRING_WIDTH];

	if (count >= sizeof(name))
		return -EINVAL;
	memcpy(name, buffer, count);
	name[count] = '\0';
	place_marker(name);
	return count;
}

static ssize_t mpm_timer_show(struct kobject *obj, struct kobj_attribute *attr, char *buffer)
{
	u64 ticks = msm_timer_get_sclk_ticks();
	u64 seconds, remainder;

	seconds = div64_u64_rem(ticks, mpm_frequency, &remainder);
	return sysfs_emit(buffer, "%llu.%03llu seconds\n", seconds,
			  div_u64(remainder * 1000, mpm_frequency));
}

static struct kobj_attribute mpm_timer_attr = __ATTR(mpm_timer, 0444, mpm_timer_show, NULL);
static const struct bin_attribute kpi_values_attr =
	__BIN_ATTR(kpi_values, 0664, bootkpi_reader, bootkpi_writer, 0);
static struct attribute *bootkpi_attrs[] = { &mpm_timer_attr.attr, NULL };
static const struct bin_attribute * const bootkpi_bin_attrs[] = { &kpi_values_attr, NULL };
static const struct attribute_group bootkpi_group = {
	.attrs = bootkpi_attrs,
	.bin_attrs = bootkpi_bin_attrs,
};

static int bootkpi_pm_notify(struct notifier_block *nb, unsigned long action, void *unused)
{
	u64 now, exited, milliseconds;
	u32 rate;
	char name[50];

	if (action != PM_POST_SUSPEND)
		return NOTIFY_DONE;
	now = arch_timer_read_counter();
	exited = get_aosd_sleep_exit_time();
	rate = arch_timer_get_cntfrq();
	destroy_marker("M - STR Wakeup");
	if (exited && exited <= now && rate) {
		milliseconds = mul_u64_u32_div(now - exited, MSEC_PER_SEC, rate);
		snprintf(name, sizeof(name), "M - STR Wakeup : %llu ms", milliseconds);
		place_marker(name);
	}
	return NOTIFY_DONE;
}

static struct notifier_block bootkpi_pm_nb = { .notifier_call = bootkpi_pm_notify };

static void __iomem *boot_stats_map(const char *compatible, size_t minimum, u32 *frequency)
{
	struct device_node *node;
	struct resource resource;
	void __iomem *mapping;
	int ret;

	node = of_find_compatible_node(NULL, NULL, compatible);
	if (!node)
		return ERR_PTR(-ENOENT);
	if (!of_device_is_available(node)) {
		ret = -ENODEV;
		goto fail;
	}
	ret = of_address_to_resource(node, 0, &resource);
	if (ret)
		goto fail;
	if (resource.end < resource.start || resource_size(&resource) < minimum ||
	    !IS_ALIGNED(resource.start, sizeof(u32))) {
		ret = -EINVAL;
		goto fail;
	}
	if (frequency) {
		ret = of_property_read_u32(node, "clock-frequency", frequency);
		if (ret)
			goto fail;
		if (!*frequency) {
			ret = -EINVAL;
			goto fail;
		}
	}
	mapping = ioremap(resource.start, minimum);
	of_node_put(node);
	return mapping ?: ERR_PTR(-ENOMEM);
fail:
	of_node_put(node);
	return ERR_PTR(ret);
}

static void boot_stats_unmap(void)
{
	unsigned long flags;
	void __iomem *imem, *mpm, *hr;

	raw_spin_lock_irqsave(&boot_stats_lock, flags);
	boot_stats_online = false;
	marker_count = 0;
	imem = boot_imem;
	mpm = mpm_counter;
	hr = mpm_hr_counter;
	boot_imem = NULL;
	mpm_counter = NULL;
	mpm_hr_counter = NULL;
	raw_spin_unlock_irqrestore(&boot_stats_lock, flags);
	iounmap(hr);
	iounmap(mpm);
	iounmap(imem);
}

static void boot_stats_import(void)
{
	static const char * const names[][3] = {
		{ "M - APPSBL Boot Load Start - ", "M - APPSBL Boot Load End - ", "D - APPSBL Boot Load Time - " },
		{ "M - APPSBL Vendor Boot Load Start - ", "M - APPSBL Vendor Boot Load End - ",
		  "D - APPSBL Vendor Boot Load Time - " },
		{ "M - APPSBL Init Boot Load Start - ", "M - APPSBL Init Boot Load End - ",
		  "D - APPSBL Init Load Time - " },
	};
	unsigned long flags;
	u32 first, last;
	unsigned int i;

	raw_spin_lock_irqsave(&boot_stats_lock, flags);
	boot_marker_record_locked("M - APPSBL Start - ", readl_relaxed(boot_imem));
	for (i = 0; i < ARRAY_SIZE(names); i++) {
		first = readl_relaxed(boot_imem + (2 + i * 2) * sizeof(u32));
		if (!first)
			continue;
		last = readl_relaxed(boot_imem + (3 + i * 2) * sizeof(u32));
		boot_marker_record_locked(names[i][0], first);
		boot_marker_record_locked(names[i][1], last);
		boot_marker_record_locked(names[i][2], (u32)(last - first));
	}
	boot_marker_record_locked("M - APPSBL End - ", readl_relaxed(boot_imem + sizeof(u32)));
	raw_spin_unlock_irqrestore(&boot_stats_lock, flags);
}

static int __init boot_stats_init(void)
{
	int ret;

	static_assert(sizeof(struct boot_stats) == 32);
	boot_imem = boot_stats_map("qcom,msm-imem-boot_stats", sizeof(struct boot_stats), NULL);
	if (IS_ERR(boot_imem)) {
		ret = PTR_ERR(boot_imem);
		boot_imem = NULL;
		return ret;
	}
	mpm_counter = boot_stats_map("qcom,mpm2-sleep-counter", sizeof(u32), &mpm_frequency);
	if (IS_ERR(mpm_counter)) {
		ret = PTR_ERR(mpm_counter);
		mpm_counter = NULL;
		goto unmap;
	}
	mpm_hr_counter = boot_stats_map("qcom,mpm-hr-counter", 16, NULL);
	if (IS_ERR(mpm_hr_counter)) {
		ret = PTR_ERR(mpm_hr_counter);
		mpm_hr_counter = NULL;
		if (ret != -ENOENT)
			goto unmap;
	}
	boot_stats_online = true;
	pr_info("KPI: Bootloader start count = %u\n", readl_relaxed(boot_imem));
	pr_info("KPI: Bootloader end count = %u\n", readl_relaxed(boot_imem + 4));
	pr_info("KPI: Bootloader load kernel count = %u\n",
		readl_relaxed(boot_imem + 12) - readl_relaxed(boot_imem + 8));
	pr_info("KPI: Kernel MPM timestamp = %u\n", readl_relaxed(mpm_counter));
	pr_info("KPI: Kernel MPM Clock frequency = %u\n", mpm_frequency);
	boot_stats_import();
	ret = register_pm_notifier(&bootkpi_pm_nb);
	if (ret)
		goto unmap;
	bootkpi_obj = kobject_create_and_add("boot_kpi", kernel_kobj);
	if (!bootkpi_obj) {
		ret = -ENOMEM;
		goto unregister;
	}
	ret = sysfs_create_group(bootkpi_obj, &bootkpi_group);
	if (!ret)
		return 0;
	kobject_put(bootkpi_obj);
unregister:
	unregister_pm_notifier(&bootkpi_pm_nb);
unmap:
	boot_stats_unmap();
	return ret;
}
module_init(boot_stats_init);

static void __exit boot_stats_exit(void)
{
	sysfs_remove_group(bootkpi_obj, &bootkpi_group);
	kobject_put(bootkpi_obj);
	unregister_pm_notifier(&bootkpi_pm_nb);
	boot_stats_unmap();
}
module_exit(boot_stats_exit);

MODULE_DESCRIPTION("Qualcomm bootloader statistics and boot KPI markers");
MODULE_LICENSE("GPL v2");

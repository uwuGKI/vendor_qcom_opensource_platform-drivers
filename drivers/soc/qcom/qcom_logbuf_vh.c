// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2021, The Linux Foundation. All rights reserved.
 * Copyright (c) 2022 Qualcomm Innovation Center, Inc. All rights reserved.
 * Copyright (c) 2026 Aston kernel contributors.
 */

#include <linux/init.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/overflow.h>
#include <linux/platform_device.h>
#include <linux/printk.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <soc/qcom/minidump.h>

#include "debug_symbol.h"
#include "../../../common/kernel/printk/printk_ringbuffer.h"

struct logbuf_minidump {
	struct md_region regions[3];
	unsigned int registered;
};

static int prepare_log_region(struct md_region *region, const char *name,
			      void *address, size_t size)
{
	if (!address || !size || !IS_ALIGNED(size, sizeof(u32)))
		return -EINVAL;

	strscpy(region->name, name, sizeof(region->name));
	region->virt_addr = (uintptr_t)address;
	region->phys_addr = virt_to_phys(address);
	region->size = size;
	return 0;
}

static int prepare_log_minidump(struct logbuf_minidump *log,
				struct printk_ringbuffer *buffer)
{
	unsigned int text_bits, count_bits;
	size_t descriptors, desc_size, info_size;
	int ret;

	if (!buffer)
		return -EINVAL;

	text_bits = READ_ONCE(buffer->text_data_ring.size_bits);
	count_bits = READ_ONCE(buffer->desc_ring.count_bits);
	if (text_bits >= BITS_PER_LONG || count_bits >= BITS_PER_LONG)
		return -EOVERFLOW;
	descriptors = 1UL << count_bits;
	if (check_mul_overflow(descriptors, sizeof(struct prb_desc), &desc_size) ||
	    check_mul_overflow(descriptors, sizeof(struct printk_info), &info_size))
		return -EOVERFLOW;

	ret = prepare_log_region(&log->regions[0], "KLOGBUF",
				 READ_ONCE(buffer->text_data_ring.data),
				 1UL << text_bits);
	if (ret)
		return ret;
	ret = prepare_log_region(&log->regions[1], "LOG_DESC",
				 READ_ONCE(buffer->desc_ring.descs), desc_size);
	if (ret)
		return ret;
	return prepare_log_region(&log->regions[2], "LOG_INFO",
				  READ_ONCE(buffer->desc_ring.infos), info_size);
}

static struct printk_ringbuffer *get_printk_ringbuffer(void)
{
	unsigned long address;

	address = debug_symbol_lookup_name("prb");
	if (!address)
		return NULL;

	return READ_ONCE(*(struct printk_ringbuffer **)address);
}

static int logbuf_vh_probe(struct platform_device *pdev)
{
	struct printk_ringbuffer *buffer;
	struct logbuf_minidump *log;
	int ret;

	if (!msm_minidump_ready())
		return -EPROBE_DEFER;
	ret = debug_symbol_avaliable();
	if (ret)
		return ret;
	buffer = get_printk_ringbuffer();
	if (!buffer)
		return dev_err_probe(&pdev->dev, -ENOENT,
				     "printk ringbuffer symbol is unavailable\n");

	log = devm_kzalloc(&pdev->dev, sizeof(*log), GFP_KERNEL);
	if (!log)
		return -ENOMEM;
	ret = prepare_log_minidump(log, buffer);
	if (ret)
		return ret;
	while (log->registered < ARRAY_SIZE(log->regions)) {
		ret = msm_minidump_add_region(&log->regions[log->registered]);
		if (ret < 0)
			goto remove_regions;
		log->registered++;
	}
	platform_set_drvdata(pdev, log);

	return 0;

remove_regions:
	while (log->registered)
		msm_minidump_remove_region(&log->regions[--log->registered]);
	return ret;
}

static void logbuf_vh_remove(struct platform_device *pdev)
{
	struct logbuf_minidump *log = platform_get_drvdata(pdev);
	int ret;

	while (log->registered) {
		ret = msm_minidump_remove_region(&log->regions[--log->registered]);
		if (ret)
			dev_warn(&pdev->dev, "failed to remove printk region: %d\n", ret);
	}
}

static const struct of_device_id logbuf_vh_match[] = {
	{ .compatible = "qcom,logbuf-vendor-hooks" },
	{ }
};
MODULE_DEVICE_TABLE(of, logbuf_vh_match);

static struct platform_driver logbuf_vh_driver = {
	.driver = {
		.name = "qcom-logbuf-vh",
		.of_match_table = logbuf_vh_match,
	},
	.probe = logbuf_vh_probe,
	.remove = logbuf_vh_remove,
};

module_platform_driver(logbuf_vh_driver);

MODULE_DESCRIPTION("Qualcomm printk ringbuffer minidump registration");
MODULE_LICENSE("GPL v2");

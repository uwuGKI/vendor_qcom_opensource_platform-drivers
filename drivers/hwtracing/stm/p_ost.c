// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2021-2022 Qualcomm Innovation Center, Inc. All rights reserved.
 * Copyright (c) 2018 Intel Corporation.
 * Copyright (c) 2026 Aston kernel contributors.
 *
 * MIPI Open System Trace framing for the native STM core.
 */

#include <linux/device.h>
#include <linux/module.h>
#include <linux/sched.h>
#include <linux/sched/clock.h>
#include <linux/stm.h>
#include <linux/unaligned.h>

#include "../../../common/drivers/hwtracing/stm/stm.h"

#define OST_TOKEN_STARTSIMPLE 0x10
#define OST_VERSION_MIPI1 (0x10 << 8)
#define OST_ENTITY_FTRACE (0x01 << 16)
#define OST_CONTROL_PROTOCOL (0x0 << 24)
#define DATA_HEADER (OST_TOKEN_STARTSIMPLE | OST_VERSION_MIPI1 | \
		     OST_ENTITY_FTRACE | OST_CONTROL_PROTOCOL)
#define STM_MAKE_VERSION(major, minor) (((major) << 8) | (minor))
#define STM_HEADER_MAGIC 0x5953

static ssize_t notrace ost_write(struct stm_data *data, struct stm_output *output,
				 unsigned int chan, const char *buf, size_t count,
				 struct stm_source_data *source)
{
	__le32 header = cpu_to_le32(DATA_HEADER);
	u8 metadata[24];
	const u8 nil = 0;
	unsigned int channel;
	ssize_t written, tail;

	if (!count)
		return 0;
	if (chan >= output->nr_chans || chan > UINT_MAX - output->channel)
		return -EINVAL;
	channel = output->channel + chan;
	written = data->packet(data, output->master, channel, STP_PACKET_DATA,
			       STP_PACKET_MARKED, sizeof(header), (u8 *)&header);
	if (written <= 0)
		return written;
	if (written != sizeof(header)) {
		written = -EIO;
		goto close;
	}
	put_unaligned_le16(STM_MAKE_VERSION(0, 3), metadata);
	put_unaligned_le16(STM_HEADER_MAGIC, metadata + 2);
	put_unaligned_le32(raw_smp_processor_id(), metadata + 4);
	put_unaligned_le64(sched_clock(), metadata + 8);
	put_unaligned_le64(task_tgid_nr(current), metadata + 16);
	written = stm_data_write(data, output->master, channel, false, metadata, sizeof(metadata));
	if (written != sizeof(metadata)) {
		if (written >= 0)
			written = -EIO;
		goto close;
	}
	written = stm_data_write(data, output->master, channel, false, buf, count);
close:
	/* Close partial frames too, so the next marked header starts a new frame. */
	tail = data->packet(data, output->master, channel, STP_PACKET_FLAG,
			    STP_PACKET_TIMESTAMPED, 0, &nil);
	return tail < 0 && written >= 0 ? tail : written;
}

static const struct stm_protocol_driver ost_pdrv = {
	.owner = THIS_MODULE,
	.name = "p_ost",
	.write = ost_write,
};

static int __init ost_stm_init(void)
{
	return stm_register_protocol(&ost_pdrv);
}

static void __exit ost_stm_exit(void)
{
	stm_unregister_protocol(&ost_pdrv);
}

module_init(ost_stm_init);
module_exit(ost_stm_exit);

MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("MIPI Open System Trace STM framing protocol driver");

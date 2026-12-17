// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2020-2021, The Linux Foundation. All rights reserved.
 * Copyright (c) 2021-2022, Qualcomm Innovation Center, Inc. All rights reserved.
 *
 */

#define pr_fmt(fmt) "%s: " fmt, __func__

#include <linux/debugfs.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/mailbox_client.h>
#include <linux/mailbox/qmp.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/types.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_platform.h>
#include <linux/slab.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include <soc/qcom/subsystem_sleep_stats.h>

#define MAX_QMP_MSG_SIZE	96
#define MODE_AOSS		0xaa
#define MODE_CXPC		0xcc
#define MODE_DDR		0xdd
#define MODE_STR(m)		(m == MODE_CXPC ? "CXPC" :	\
				(m == MODE_AOSS ? "AOSS" :	\
				(m == MODE_DDR  ? "DDR"  : "")))

#define VX_MODE_MASK_TYPE		0xFF
#define VX_MODE_MASK_LOGSIZE		0xFF
#define VX_MODE_SHIFT_LOGSIZE		8
#define VX_FLAG_MASK_DUR		0xFFFF
#define VX_FLAG_MASK_TS			0xFF
#define VX_FLAG_SHIFT_TS		16
#define VX_FLAG_MASK_FLUSH_THRESH	0xFF
#define VX_FLAG_SHIFT_FLUSH_THRESH	24

#define MAX_MSG_LEN		96
#define DEFAULT_DEBUG_TIME (10 * 1000)

#define read_word(base, itr) ({					\
		u32 v;						\
		v = le32_to_cpu(readl_relaxed(base + itr));	\
		pr_debug("Addr:%p val:%#x\n", base + itr, v);	\
		itr += sizeof(u32);				\
		/* Barrier to enssure sequential read */	\
		smp_rmb();					\
		v;						\
		})

struct vx_header {
	struct {
		u16 unused;
		u8 logsize;
		u8 type;
	} mode;
	struct {
		u8 flush_threshold;
		u8 ts_shift;
		u16 dur_ms;
	} flags;
};

struct vx_data {
	u64 ts;
	u32 *drv_vx;
};

struct vx_log {
	struct vx_header header;
	struct vx_data *data;
	int loglines;
};

struct vx_platform_data {
	void __iomem *base;
	size_t size;
	struct dentry *vx_file;
	size_t ndrv;
	const char * const *drvs;
	struct mutex lock;
	struct mbox_chan *mbox_ch;
	struct mbox_client mbox_cl;
	ktime_t suspend_time;
	ktime_t resume_time;
	bool debug_enable;
	u32 detect_time_ms;
	bool monitor_enable;
};

static int sys_pm_vx_send_msg(struct vx_platform_data *pd, bool enable);

static const char * const drv_names_lahaina[] = {
	"TZ", "HYP", "HLOS", "L3", "SECPROC", "AUDIO", "SENSOR", "AOP",
	"DEBUG", "GPU", "DISPLAY", "COMPUTE", "MDM SW", "MDM HW", "WLAN RF",
	"WLAN BB", "DDR AUX", "ARC CPRF",
	""
};

static const char * const drv_names_waipio[] = {
	"TZ", "HYP", "HLOS", "L3", "SECPROC", "AUDIO", "SENSOR", "AOP",
	"DEBUG", "GPU", "DISPLAY", "COMPUTE_DSP", "TME_SW", "TME_HW",
	"MDM SW", "MDM HW", "WLAN RF", "WLAN BB", "DDR AUX", "ARC CPRF",
	""
};

static const char * const drv_names_kalama[] = {
	"TZ", "HYP", "HLOS", "L3", "SECPROC", "AUDIO", "AOP", "DEBUG",
	"GPU", "DISPLAY", "COMPUTE_DSP", "TME_SW", "TME_HW", "MDM SW",
	"MDM HW", "WLAN RF", "WLAN BB", "CAM_IFE0", "CAM_IFE1", "CAM_IFE2",
	"DDR AUX", "ARC CPRF",
	""
};

static ssize_t debug_time_ms_show(struct device *dev,
			struct device_attribute *attr, char *buf)
{
	struct vx_platform_data *pd = dev_get_drvdata(dev);

	return scnprintf(buf, PAGE_SIZE, "%d\n", READ_ONCE(pd->detect_time_ms));
}

static ssize_t debug_time_ms_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t count)
{
	struct vx_platform_data *pd = dev_get_drvdata(dev);
	int val;

	if (kstrtos32(buf, 0, &val))
		return -EINVAL;

	if (val <= 0) {
		pr_err("debug time ms should be greater than zero\n");
		return -EINVAL;
	}

	mutex_lock(&pd->lock);
	WRITE_ONCE(pd->detect_time_ms, val);
	mutex_unlock(&pd->lock);

	return count;
}
static DEVICE_ATTR_RW(debug_time_ms);

static ssize_t debug_enable_show(struct device *dev,
			struct device_attribute *attr, char *buf)
{
	struct vx_platform_data *pd = dev_get_drvdata(dev);

	return scnprintf(buf, PAGE_SIZE, "%d\n", READ_ONCE(pd->debug_enable));
}

static ssize_t debug_enable_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t count)
{
	struct vx_platform_data *pd = dev_get_drvdata(dev);
	unsigned int enable;
	int ret;

	ret = kstrtouint(buf, 0, &enable);
	if (ret)
		return ret;
	if (enable > 1)
		return -EINVAL;
	mutex_lock(&pd->lock);
	if (!enable && pd->monitor_enable) {
		ret = sys_pm_vx_send_msg(pd, false);
		if (ret)
			goto unlock;
		pd->monitor_enable = false;
	}
	WRITE_ONCE(pd->debug_enable, enable);
	subsystem_sleep_debug_enable(enable);
unlock:
	mutex_unlock(&pd->lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(debug_enable);

static int sys_pm_vx_send_msg(struct vx_platform_data *pd, bool enable)
{
	char buffer[MAX_MSG_LEN] = {};
	struct qmp_pkt packet;
	int length, ret;

	lockdep_assert_held(&pd->lock);
	if (enable)
		length = scnprintf(buffer, sizeof(buffer),
			"{class: lpm_mon, type: cxpc, dur: 1000, flush: 5, ts_adj: 1}");
	else
		length = scnprintf(buffer, sizeof(buffer),
			"{class: lpm_mon, type: cxpc, dur: 1000, flush: 1, log_once: 1}");
	packet.data = buffer;
	packet.size = ALIGN(length + 1, sizeof(u32));
	ret = mbox_send_message(pd->mbox_ch, &packet);
	return ret < 0 ? ret : 0;
}

static int read_vx_data(struct vx_platform_data *pd, struct vx_log *log)
{
	void __iomem *base = pd->base;
	struct vx_header *header = &log->header;
	struct vx_data *data;
	u32 value, cursor = 0;
	size_t row_size;
	int i, j, k;

	if (pd->size < 8 || !pd->ndrv)
		return -EPROTO;
	value = read_word(base, cursor);
	if (!value)
		return -ENOENT;
	header->mode.type = value & VX_MODE_MASK_TYPE;
	header->mode.logsize = (value >> VX_MODE_SHIFT_LOGSIZE) & VX_MODE_MASK_LOGSIZE;
	if (header->mode.type != MODE_AOSS && header->mode.type != MODE_CXPC &&
	    header->mode.type != MODE_DDR)
		return -EPROTO;
	value = read_word(base, cursor);
	header->flags.dur_ms = value & VX_FLAG_MASK_DUR;
	header->flags.ts_shift = (value >> VX_FLAG_SHIFT_TS) & VX_FLAG_MASK_TS;
	header->flags.flush_threshold = (value >> VX_FLAG_SHIFT_FLUSH_THRESH) & VX_FLAG_MASK_FLUSH_THRESH;
	row_size = sizeof(u32) + ALIGN(pd->ndrv, 4);
	if (!header->mode.logsize || header->flags.ts_shift >= 32 ||
	    header->mode.logsize > (pd->size - 8) / row_size)
		return -EPROTO;
	data = kcalloc(header->mode.logsize, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;
	for (i = 0; i < header->mode.logsize; i++) {
		value = read_word(base, cursor);
		if (!value)
			break;
		data[i].ts = (u64)value << header->flags.ts_shift;
		data[i].drv_vx = kcalloc(pd->ndrv, sizeof(u32), GFP_KERNEL);
		if (!data[i].drv_vx)
			goto no_memory;
		for (j = 0; j < pd->ndrv; j += 4) {
			value = read_word(base, cursor);
			for (k = 0; k < 4 && j + k < pd->ndrv; k++)
				data[i].drv_vx[j + k] = (value >> (8 * k)) & 0xff;
		}
	}
	log->data = data;
	log->loglines = i;
	return 0;
no_memory:
	while (i--)
		kfree(data[i].drv_vx);
	kfree(data);
	return -ENOMEM;
}

static void vx_check_drv(struct vx_platform_data *pd)
{
	struct vx_log log;
	int i, j, ret;

	ret = read_vx_data(pd, &log);
	if (ret) {
		pr_err("fail to read vx data\n");
		return;
	}

	for (i = 0; i < pd->ndrv; i++) {
		for (j = 0; j < log.loglines; j++) {
			if (log.data[j].drv_vx[i] == 0)
				break;
			if (j == log.loglines - 1)
				pr_warn("DRV: %s has blocked power collapse\n", pd->drvs[i]);
		}
	}

	for (i = 0; i < log.loglines; i++)
		kfree(log.data[i].drv_vx);
	kfree(log.data);
}

static void show_vx_data(struct vx_platform_data *pd, struct vx_log *log,
			 struct seq_file *seq)
{
	int i, j;
	struct vx_header *hdr = &log->header;
	struct vx_data *data;
	u32 prev;
	bool from_exit = false;

	seq_printf(seq, "Mode           : %s\n"
			"Duration (ms)  : %u\n"
			"Time Shift     : %u\n"
			"Flush Threshold: %u\n"
			"Max Log Entries: %u\n",
			MODE_STR(hdr->mode.type),
			hdr->flags.dur_ms,
			hdr->flags.ts_shift,
			hdr->flags.flush_threshold,
			hdr->mode.logsize);

	seq_puts(seq, "Timestamp|");

	for (i = 0; i < pd->ndrv; i++)
		seq_printf(seq, "%*s|", 8, pd->drvs[i]);
	seq_puts(seq, "\n");

	for (i = 0; i < log->loglines; i++) {
		data = &log->data[i];
		seq_printf(seq, "%*llx|", 9, data->ts);
		/* An all-zero line indicates we entered LPM */
		for (j = 0, prev = data->drv_vx[0]; j < pd->ndrv; j++)
			prev |= data->drv_vx[j];
		if (!prev) {
			if (!from_exit) {
				seq_printf(seq, "%s Enter\n", MODE_STR(hdr->mode.type));
				from_exit = true;
			} else {
				seq_printf(seq, "%s Exit\n", MODE_STR(hdr->mode.type));
				from_exit = false;
			}
			continue;
		}
		for (j = 0; j < pd->ndrv; j++)
			seq_printf(seq, "%*u|", 8, data->drv_vx[j]);
		seq_puts(seq, "\n");
	}
}

static int vx_show(struct seq_file *seq, void *unused)
{
	struct vx_platform_data *pd = seq->private;
	struct vx_log log;
	int ret, i;

	ret = debugfs_file_get(seq->file->f_path.dentry);
	if (ret)
		return ret;
	mutex_lock(&pd->lock);
	ret = read_vx_data(pd, &log);
	if (!ret) {
		show_vx_data(pd, &log, seq);
		for (i = 0; i < log.loglines; i++)
			kfree(log.data[i].drv_vx);
		kfree(log.data);
	}
	mutex_unlock(&pd->lock);
	debugfs_file_put(seq->file->f_path.dentry);
	return ret;
}

static int open_vx(struct inode *inode, struct file *file)
{
	return single_open(file, vx_show, inode->i_private);
}

static const struct file_operations sys_pm_vx_fops = {
	.owner = THIS_MODULE,
	.open = open_vx,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

#if defined(CONFIG_DEBUG_FS)
static int vx_create_debug_nodes(struct vx_platform_data *pd)
{
	struct dentry *pf;

	pf = debugfs_create_file("sys_pm_violators", 0400, NULL,
				 pd, &sys_pm_vx_fops);
	if (IS_ERR(pf))
		return PTR_ERR(pf);

	pd->vx_file = pf;

	return 0;
}
#endif

static const struct of_device_id drv_match_table[] = {
	{ .compatible = "qcom,sys-pm-lahaina",
	  .data = drv_names_lahaina },
	{ .compatible = "qcom,sys-pm-waipio",
	  .data = drv_names_waipio },
	{ .compatible = "qcom,sys-pm-kalama",
	  .data = drv_names_kalama },
	{ }
};

static struct attribute *vx_attributes[] = {
	&dev_attr_debug_time_ms.attr,
	&dev_attr_debug_enable.attr,
	NULL,
};

static const struct attribute_group vx_attribute_group = {
	.attrs = vx_attributes,
};

static void vx_cleanup(void *private)
{
	struct vx_platform_data *pd = private;
	int ret;

	debugfs_remove(pd->vx_file);
	mutex_lock(&pd->lock);
	if (pd->monitor_enable) {
		ret = sys_pm_vx_send_msg(pd, false);
		if (ret)
			pr_warn("failed to stop AOP low-power monitoring: %d\n", ret);
	}
	subsystem_sleep_debug_enable(false);
	mutex_unlock(&pd->lock);
	mbox_free_channel(pd->mbox_ch);
}

static int vx_link_stats(struct device *dev)
{
	struct device_node *node;
	struct platform_device *supplier;
	struct device_link *link;
	int ret = 0;

	node = of_find_compatible_node(NULL, NULL, "qcom,subsystem-sleep-stats");
	if (!node)
		return -ENODEV;
	supplier = of_find_device_by_node(node);
	of_node_put(node);
	if (!supplier)
		return -EPROBE_DEFER;
	if (!device_is_bound(&supplier->dev))
		ret = -EPROBE_DEFER;
	else {
		link = device_link_add(dev, &supplier->dev, DL_FLAG_AUTOREMOVE_CONSUMER);
		if (!link)
			ret = -ENOMEM;
	}
	put_device(&supplier->dev);
	return ret;
}

static int vx_probe(struct platform_device *pdev)
{
	const struct of_device_id *match;
	struct vx_platform_data *pd;
	struct resource *resource;
	int ret;

	ret = vx_link_stats(&pdev->dev);
	if (ret)
		return ret;
	match = of_match_node(drv_match_table, pdev->dev.of_node);
	if (!match)
		return -ENODEV;
	pd = devm_kzalloc(&pdev->dev, sizeof(*pd), GFP_KERNEL);
	if (!pd)
		return -ENOMEM;
	pd->base = devm_platform_get_and_ioremap_resource(pdev, 0, &resource);
	if (IS_ERR(pd->base))
		return PTR_ERR(pd->base);
	pd->size = resource_size(resource);
	pd->drvs = match->data;
	while (pd->drvs[pd->ndrv][0])
		pd->ndrv++;
	mutex_init(&pd->lock);
	pd->detect_time_ms = DEFAULT_DEBUG_TIME;
	platform_set_drvdata(pdev, pd);
	pd->mbox_cl.dev = &pdev->dev;
	pd->mbox_cl.tx_block = true;
	pd->mbox_cl.tx_tout = 1000;
	pd->mbox_ch = mbox_request_channel(&pd->mbox_cl, 0);
	if (IS_ERR(pd->mbox_ch))
		return PTR_ERR(pd->mbox_ch);
	ret = devm_add_action_or_reset(&pdev->dev, vx_cleanup, pd);
	if (ret)
		return ret;
#if defined(CONFIG_DEBUG_FS)
	ret = vx_create_debug_nodes(pd);
	if (ret)
		return ret;
#endif
	return devm_device_add_group(&pdev->dev, &vx_attribute_group);
}

static int vx_suspend(struct device *dev)
{
	struct vx_platform_data *pd = dev_get_drvdata(dev);
	int ret = 0;

	mutex_lock(&pd->lock);
	if (pd->debug_enable) {
		pd->suspend_time = ktime_get_boottime();
		if (pd->monitor_enable)
			ret = sys_pm_vx_send_msg(pd, true);
	}
	mutex_unlock(&pd->lock);
	return ret;
}

static int vx_resume(struct device *dev)
{
	struct vx_platform_data *pd = dev_get_drvdata(dev);
	int ret = 0;

	mutex_lock(&pd->lock);
	if (!pd->debug_enable ||
	    ktime_ms_delta(ktime_get_boottime(), pd->suspend_time) <= pd->detect_time_ms)
		goto unlock;
	if (has_system_slept() || !has_subsystem_slept()) {
		if (pd->monitor_enable)
			ret = sys_pm_vx_send_msg(pd, false);
		if (!ret)
			pd->monitor_enable = false;
	} else if (pd->monitor_enable) {
		vx_check_drv(pd);
	} else {
		pd->monitor_enable = true;
	}
unlock:
	mutex_unlock(&pd->lock);
	return ret;
}

static const struct of_device_id vx_table[] = {
	{ .compatible = "qcom,sys-pm-violators" },
	{ }
};

MODULE_DEVICE_TABLE(of, vx_table);

static const struct dev_pm_ops vx_pm_ops = {
	.suspend = vx_suspend,
	.resume = vx_resume,
};

static struct platform_driver vx_driver = {
	.probe = vx_probe,
	.driver = {
		.name = "sys-pm-violators",
		.of_match_table = vx_table,
		.pm = &vx_pm_ops,
	},
};
module_platform_driver(vx_driver);

MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("Qualcomm Technologies, Inc. (QTI) System PM Violators driver");
MODULE_ALIAS("platform:sys_pm_vx");

MODULE_DESCRIPTION("Qualcomm low-power mode violator diagnostics");

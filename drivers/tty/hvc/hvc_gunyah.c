// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2020-2021 The Linux Foundation. All rights reserved.
 * Copyright (c) 2026 Aston kernel contributors.
 *
 * Gunyah VM console adapters backed by Resource Manager console RPCs.
 */

#include <linux/gunyah/gh_common.h>
#include <linux/gunyah/gh_msgq.h>
#include <linux/gunyah/gh_rm_drv.h>
#include <linux/init.h>
#include <linux/kfifo.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>

#include "../../../common/drivers/tty/hvc/hvc_console.h"

#define GH_HVC_COOKIE 0x474e5948
#define GH_HVC_WRITE_SIZE (GH_MSGQ_MAX_MSG_SIZE_BYTES - 12)
#define GH_HVC_FIFO_SIZE 1024

struct gh_hvc_instance {
	enum gh_vm_names vm_name;
	struct hvc_struct *hvc;
	DECLARE_KFIFO(input, u8, GH_HVC_FIFO_SIZE);
	DECLARE_KFIFO(output, u8, GH_HVC_FIFO_SIZE);
	spinlock_t fifo_lock;
	struct mutex tx_lock;
	struct delayed_work tx_work;
	bool closing;
};

static struct gh_hvc_instance gh_hvc[GH_VM_MAX];
static struct notifier_block gh_hvc_notifier;
static bool gh_hvc_notifier_registered;
static bool gh_hvc_stopping;

static int gh_hvc_vm_from_vterm(u32 vterm, enum gh_vm_names *vm_name)
{
	if (vterm < GH_HVC_COOKIE || vterm - GH_HVC_COOKIE >= GH_VM_MAX)
		return -EINVAL;
	*vm_name = vterm - GH_HVC_COOKIE;
	return 0;
}

static int gh_hvc_notify_console(struct notifier_block *nb, unsigned long action, void *data)
{
	struct gh_rm_notif_vm_console_chars *message = data;
	struct gh_hvc_instance *instance;
	enum gh_vm_names vm_name;
	unsigned long flags;
	int ret, accepted;

	if (action != GH_RM_NOTIF_VM_CONSOLE_CHARS || !message)
		return NOTIFY_DONE;
	ret = gh_rm_get_vm_name(message->vmid, &vm_name);
	if (ret || (unsigned int)vm_name >= GH_VM_MAX)
		return NOTIFY_DONE;
	instance = &gh_hvc[vm_name];
	spin_lock_irqsave(&instance->fifo_lock, flags);
	/* RM has checked the complete reassembled notification length. */
	accepted = kfifo_in(&instance->input, (const u8 *)(message + 1), message->num_bytes);
	spin_unlock_irqrestore(&instance->fifo_lock, flags);
	if (accepted < message->num_bytes)
		pr_warn_ratelimited("hvc_gunyah: dropped %u console bytes for VM%d\n",
				    message->num_bytes - accepted, vm_name);
	if (accepted && instance->hvc && hvc_poll(instance->hvc))
		hvc_kick();
	return NOTIFY_OK;
}

static void gh_hvc_schedule_tx(struct gh_hvc_instance *instance, unsigned long delay)
{
	unsigned long flags;

	spin_lock_irqsave(&instance->fifo_lock, flags);
	if (!READ_ONCE(gh_hvc_stopping) && !instance->closing && !kfifo_is_empty(&instance->output))
		schedule_delayed_work(&instance->tx_work, delay);
	spin_unlock_irqrestore(&instance->fifo_lock, flags);
}

static int gh_hvc_drain(struct gh_hvc_instance *instance)
{
	gh_vmid_t vmid;
	u8 buffer[GH_HVC_WRITE_SIZE];
	unsigned long flags;
	unsigned int count, removed, remaining = GH_HVC_FIFO_SIZE;
	int ret = 0;

	mutex_lock(&instance->tx_lock);
	while (remaining) {
		spin_lock_irqsave(&instance->fifo_lock, flags);
		count = kfifo_out_peek(&instance->output, buffer, min_t(size_t, sizeof(buffer), remaining));
		spin_unlock_irqrestore(&instance->fifo_lock, flags);
		if (!count) {
			ret = 0;
			break;
		}
		ret = gh_rm_get_vmid(instance->vm_name, &vmid);
		if (ret)
			break;
		ret = gh_rm_console_write(vmid, (const char *)buffer, count);
		if (ret)
			break;
		spin_lock_irqsave(&instance->fifo_lock, flags);
		removed = kfifo_out(&instance->output, buffer, count);
		spin_unlock_irqrestore(&instance->fifo_lock, flags);
		if (removed != count) {
			ret = -EIO;
			break;
		}
		remaining -= count;
	}
	if (!ret && !remaining) {
		spin_lock_irqsave(&instance->fifo_lock, flags);
		if (!kfifo_is_empty(&instance->output))
			ret = -EAGAIN;
		spin_unlock_irqrestore(&instance->fifo_lock, flags);
	}
	mutex_unlock(&instance->tx_lock);
	return ret;
}

static void gh_hvc_tx_work(struct work_struct *work)
{
	struct gh_hvc_instance *instance = container_of(to_delayed_work(work),
							struct gh_hvc_instance, tx_work);
	int ret;

	ret = gh_hvc_drain(instance);
	gh_hvc_schedule_tx(instance, ret ? msecs_to_jiffies(100) : 0);
}

static ssize_t gh_hvc_get_chars(u32 vterm, u8 *buffer, size_t count)
{
	struct gh_hvc_instance *instance;
	enum gh_vm_names vm_name;
	unsigned long flags;
	int ret;

	ret = gh_hvc_vm_from_vterm(vterm, &vm_name);
	if (ret)
		return ret;
	instance = &gh_hvc[vm_name];
	spin_lock_irqsave(&instance->fifo_lock, flags);
	ret = READ_ONCE(gh_hvc_stopping) ? -EPIPE :
		kfifo_out(&instance->input, buffer, min_t(size_t, count, GH_HVC_FIFO_SIZE));
	spin_unlock_irqrestore(&instance->fifo_lock, flags);
	return ret;
}

static ssize_t gh_hvc_put_chars(u32 vterm, const u8 *buffer, size_t count)
{
	struct gh_hvc_instance *instance;
	enum gh_vm_names vm_name;
	unsigned long flags;
	unsigned int accepted;

	if (gh_hvc_vm_from_vterm(vterm, &vm_name))
		return -EINVAL;
	instance = &gh_hvc[vm_name];
	spin_lock_irqsave(&instance->fifo_lock, flags);
	if (READ_ONCE(gh_hvc_stopping) || instance->closing) {
		spin_unlock_irqrestore(&instance->fifo_lock, flags);
		return -EPIPE;
	}
	accepted = kfifo_in(&instance->output, buffer, min_t(size_t, count, GH_HVC_FIFO_SIZE));
	spin_unlock_irqrestore(&instance->fifo_lock, flags);
	if (accepted)
		gh_hvc_schedule_tx(instance, 0);
	return accepted;
}

static int gh_hvc_flush(u32 vterm, bool wait)
{
	struct gh_hvc_instance *instance;
	enum gh_vm_names vm_name;
	gh_vmid_t vmid;
	int ret;

	if (gh_hvc_vm_from_vterm(vterm, &vm_name))
		return -EINVAL;
	if (!wait)
		return 0;
	instance = &gh_hvc[vm_name];
	cancel_delayed_work_sync(&instance->tx_work);
	ret = gh_hvc_drain(instance);
	if (ret) {
		gh_hvc_schedule_tx(instance, msecs_to_jiffies(100));
		return ret;
	}
	ret = gh_rm_get_vmid(vm_name, &vmid);
	return ret ? ret : gh_rm_console_flush(vmid);
}

static int gh_hvc_notifier_add(struct hvc_struct *hvc, int data)
{
	enum gh_vm_names vm_name = data;
	struct gh_hvc_instance *instance;
	unsigned long flags;
	gh_vmid_t vmid;
	int ret;

	if ((unsigned int)vm_name >= GH_VM_MAX || READ_ONCE(gh_hvc_stopping))
		return -ENODEV;
	ret = gh_rm_get_vmid(vm_name, &vmid);
	if (!ret)
		ret = gh_rm_console_open(vmid);
	if (!ret) {
		instance = &gh_hvc[vm_name];
		spin_lock_irqsave(&instance->fifo_lock, flags);
		instance->closing = false;
		spin_unlock_irqrestore(&instance->fifo_lock, flags);
	}
	return ret;
}

static void gh_hvc_notifier_del(struct hvc_struct *hvc, int data)
{
	enum gh_vm_names vm_name = data;
	struct gh_hvc_instance *instance;
	unsigned long flags;
	gh_vmid_t vmid;
	int ret;

	if ((unsigned int)vm_name >= GH_VM_MAX)
		return;
	instance = &gh_hvc[vm_name];
	spin_lock_irqsave(&instance->fifo_lock, flags);
	instance->closing = true;
	spin_unlock_irqrestore(&instance->fifo_lock, flags);
	gh_hvc_flush(GH_HVC_COOKIE + vm_name, true);
	ret = gh_rm_get_vmid(vm_name, &vmid);
	if (!ret)
		gh_rm_console_close(vmid);
	mutex_lock(&instance->tx_lock);
	spin_lock_irqsave(&instance->fifo_lock, flags);
	kfifo_reset(&instance->input);
	kfifo_reset(&instance->output);
	spin_unlock_irqrestore(&instance->fifo_lock, flags);
	mutex_unlock(&instance->tx_lock);
}

static const struct hv_ops gh_hvc_ops = {
	.get_chars = gh_hvc_get_chars,
	.put_chars = gh_hvc_put_chars,
	.flush = gh_hvc_flush,
	.notifier_add = gh_hvc_notifier_add,
	.notifier_del = gh_hvc_notifier_del,
	.notifier_hangup = gh_hvc_notifier_del,
};

static int __init gh_hvc_init(void)
{
	struct gh_hvc_instance *instance;
	int i, ret;

	WRITE_ONCE(gh_hvc_stopping, false);
	for (i = 0; i < GH_VM_MAX; i++) {
		instance = &gh_hvc[i];
		instance->vm_name = i;
		INIT_KFIFO(instance->input);
		INIT_KFIFO(instance->output);
		spin_lock_init(&instance->fifo_lock);
		mutex_init(&instance->tx_lock);
		INIT_DELAYED_WORK(&instance->tx_work, gh_hvc_tx_work);
	}
	for (i = 0; i < GH_VM_MAX; i++) {
		instance = &gh_hvc[i];
		instance->hvc = hvc_alloc(GH_HVC_COOKIE + i, i, &gh_hvc_ops, 256);
		if (IS_ERR(instance->hvc)) {
			ret = PTR_ERR(instance->hvc);
			instance->hvc = NULL;
			goto remove_hvc;
		}
	}
	gh_hvc_notifier.notifier_call = gh_hvc_notify_console;
	ret = gh_rm_register_notifier(&gh_hvc_notifier);
	if (ret)
		goto remove_hvc;
	gh_hvc_notifier_registered = true;
	return 0;
remove_hvc:
	WRITE_ONCE(gh_hvc_stopping, true);
	while (--i >= 0) {
		cancel_delayed_work_sync(&gh_hvc[i].tx_work);
		hvc_remove(gh_hvc[i].hvc);
		gh_hvc[i].hvc = NULL;
	}
	return ret;
}
module_init(gh_hvc_init);


MODULE_DESCRIPTION("Qualcomm Gunyah VM HVC console driver");
MODULE_LICENSE("GPL v2");

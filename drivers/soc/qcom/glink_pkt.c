// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2014-2021, The Linux Foundation. All rights reserved.
 * Aston GLINK packet interface on the Linux 6.18 RPMsg transport.
 */

#include <linux/cdev.h>
#include <linux/compat.h>
#include <linux/fs.h>
#include <linux/idr.h>
#include <linux/kref.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/poll.h>
#include <linux/rpmsg.h>
#include <linux/rpmsg/qcom_glink.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/termios.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>

#include "glink_pkt_uapi.h"

static dev_t glink_pkt_devt;
static struct class *glink_pkt_class;
static DEFINE_IDA(glink_pkt_minors);

struct glink_pkt_device {
	struct device dev;
	struct cdev cdev;
	struct list_head list;
	struct device_node *edge_node;
	struct rpmsg_driver driver;
	struct rpmsg_device_id matches[2];
	char *driver_name;
	const char *channel;
	bool fragmented_read;
	bool enable_ch_close;
	bool registered;
	bool dead;
	bool connected;
	unsigned int users;
	unsigned int open_timeout;

	/* Driver registration can invoke probe/remove, which take lock. */
	struct mutex driver_lock;
	struct mutex read_lock;
	struct mutex lock;
	struct rpmsg_device *rpdev;
	struct sk_buff_head queue;
	struct sk_buff *rx_skb;
	unsigned int offset;
	u64 signal_seq;
	u64 signal_seen;
	wait_queue_head_t wait;
};

struct glink_pkt_transfer {
	struct list_head list;
	struct page **pages;
	unsigned long page_count;
	unsigned long address;
};

/* A VMA can contain several independent snapshots, released by DONE or unmap. */
struct glink_pkt_mapping {
	struct kref ref;
	struct list_head transfers;
	struct mm_struct *mm;
};

static struct glink_pkt_device *to_packet_device(struct device *dev)
{
	return container_of(dev, struct glink_pkt_device, dev);
}

static struct glink_pkt_device *from_rpdev(struct rpmsg_device *rpdev)
{
	struct rpmsg_driver *driver = container_of(rpdev->dev.driver, struct rpmsg_driver, drv);

	return container_of(driver, struct glink_pkt_device, driver);
}

static int glink_pkt_status(struct glink_pkt_device *packet)
{
	if (READ_ONCE(packet->dead))
		return -ENODEV;
	return READ_ONCE(packet->connected) ? 0 : -ENETRESET;
}

static void glink_pkt_consume(struct glink_pkt_device *packet)
{
	struct sk_buff *skb = packet->rx_skb;

	WRITE_ONCE(packet->rx_skb, NULL);
	packet->offset = 0;
	kfree_skb(skb);
}

static void glink_pkt_discard(struct glink_pkt_device *packet)
{
	lockdep_assert_held(&packet->read_lock);
	skb_queue_purge(&packet->queue);
	glink_pkt_consume(packet);
}

static int glink_pkt_rx(struct rpmsg_device *rpdev, void *data, int length,
			void *private, u32 source)
{
	struct glink_pkt_device *packet = from_rpdev(rpdev);
	struct sk_buff *skb;
	unsigned long flags;

	if (length < 0)
		return -EINVAL;
	skb = alloc_skb(length, GFP_ATOMIC);
	if (!skb)
		return -ENOMEM;
	skb_put_data(skb, data, length);
	spin_lock_irqsave(&packet->queue.lock, flags);
	if (!packet->connected || packet->dead || packet->rpdev != rpdev) {
		spin_unlock_irqrestore(&packet->queue.lock, flags);
		kfree_skb(skb);
		return -ENETRESET;
	}
	__skb_queue_tail(&packet->queue, skb);
	spin_unlock_irqrestore(&packet->queue.lock, flags);
	wake_up_interruptible(&packet->wait);
	return 0;
}

static int glink_pkt_signals(struct rpmsg_device *rpdev, void *private, bool pause)
{
	struct glink_pkt_device *packet = from_rpdev(rpdev);
	unsigned long flags;

	spin_lock_irqsave(&packet->queue.lock, flags);
	if (packet->connected && !packet->dead && packet->rpdev == rpdev)
		packet->signal_seq++;
	spin_unlock_irqrestore(&packet->queue.lock, flags);
	wake_up_interruptible(&packet->wait);
	return 0;
}

static int glink_pkt_rpmsg_probe(struct rpmsg_device *rpdev)
{
	struct glink_pkt_device *packet = from_rpdev(rpdev);
	unsigned long flags;
	int ret = 0;

	if (!rpdev->dev.parent || rpdev->dev.parent->of_node != packet->edge_node)
		return -ENODEV;
	mutex_lock(&packet->lock);
	if (packet->dead || packet->rpdev) {
		ret = packet->dead ? -ENODEV : -EBUSY;
		goto unlock;
	}
	spin_lock_irqsave(&packet->queue.lock, flags);
	packet->rpdev = rpdev;
	WRITE_ONCE(packet->connected, true);
	packet->signal_seq = packet->signal_seen = 0;
	spin_unlock_irqrestore(&packet->queue.lock, flags);
unlock:
	mutex_unlock(&packet->lock);
	wake_up_interruptible(&packet->wait);
	return ret;
}

static void glink_pkt_rpmsg_remove(struct rpmsg_device *rpdev)
{
	struct glink_pkt_device *packet = from_rpdev(rpdev);
	unsigned long flags;

	mutex_lock(&packet->read_lock);
	mutex_lock(&packet->lock);
	spin_lock_irqsave(&packet->queue.lock, flags);
	WRITE_ONCE(packet->connected, false);
	packet->rpdev = NULL;
	spin_unlock_irqrestore(&packet->queue.lock, flags);
	glink_pkt_discard(packet);
	mutex_unlock(&packet->lock);
	mutex_unlock(&packet->read_lock);
	wake_up_interruptible(&packet->wait);
}

static void glink_pkt_close_user(struct glink_pkt_device *packet)
{
	mutex_lock(&packet->driver_lock);
	if (!--packet->users) {
		if (packet->enable_ch_close && packet->registered) {
			unregister_rpmsg_driver(&packet->driver);
			packet->registered = false;
		}
		mutex_lock(&packet->read_lock);
		glink_pkt_discard(packet);
		mutex_unlock(&packet->read_lock);
	}
	mutex_unlock(&packet->driver_lock);
	put_device(&packet->dev);
}

static int glink_pkt_open(struct inode *inode, struct file *file)
{
	struct glink_pkt_device *packet = container_of(inode->i_cdev, struct glink_pkt_device, cdev);
	long timeout, waited;
	int ret;

	get_device(&packet->dev);
	mutex_lock(&packet->driver_lock);
	if (READ_ONCE(packet->dead)) {
		ret = -ENODEV;
		goto put;
	}
	if (!packet->registered) {
		ret = register_rpmsg_driver(&packet->driver);
		if (ret)
			goto put;
		packet->registered = true;
	}
	packet->users++;
	mutex_unlock(&packet->driver_lock);
	timeout = msecs_to_jiffies(READ_ONCE(packet->open_timeout) * 1000);
	waited = wait_event_interruptible_timeout(packet->wait,
		READ_ONCE(packet->connected) || READ_ONCE(packet->dead), timeout);
	if (waited < 0)
		ret = waited;
	else if (!waited)
		ret = -ETIMEDOUT;
	else
		ret = glink_pkt_status(packet);
	if (ret) {
		glink_pkt_close_user(packet);
		return ret;
	}
	file->private_data = packet;
	return stream_open(inode, file);
put:
	mutex_unlock(&packet->driver_lock);
	put_device(&packet->dev);
	return ret;
}

static int glink_pkt_release(struct inode *inode, struct file *file)
{
	glink_pkt_close_user(file->private_data);
	return 0;
}

/* Return with read_lock held so read, mapping and reset share one packet cursor. */
static int glink_pkt_lock_data(struct glink_pkt_device *packet, struct file *file)
{
	int ret;

	for (;;) {
		if (mutex_lock_interruptible(&packet->read_lock))
			return -ERESTARTSYS;
		ret = glink_pkt_status(packet);
		if (ret) {
			mutex_unlock(&packet->read_lock);
			return ret;
		}
		if (!packet->rx_skb)
			WRITE_ONCE(packet->rx_skb, skb_dequeue(&packet->queue));
		if (packet->rx_skb)
			return 0;
		mutex_unlock(&packet->read_lock);
		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;
		ret = wait_event_interruptible(packet->wait,
			!skb_queue_empty(&packet->queue) || READ_ONCE(packet->rx_skb) ||
			glink_pkt_status(packet));
		if (ret)
			return ret;
	}
}

static ssize_t glink_pkt_read(struct file *file, char __user *buffer, size_t count, loff_t *position)
{
	struct glink_pkt_device *packet = file->private_data;
	size_t length;
	int ret;

	if (!count)
		return 0;
	ret = glink_pkt_lock_data(packet, file);
	if (ret)
		return ret;
	length = min_t(size_t, count, packet->rx_skb->len - packet->offset);
	if (copy_to_user(buffer, packet->rx_skb->data + packet->offset, length)) {
		ret = -EFAULT;
		goto unlock;
	}
	packet->offset += length;
	if (!packet->fragmented_read || packet->offset == packet->rx_skb->len)
		glink_pkt_consume(packet);
	ret = length;
unlock:
	mutex_unlock(&packet->read_lock);
	return ret;
}

static ssize_t glink_pkt_write(struct file *file, const char __user *buffer,
			      size_t count, loff_t *position)
{
	struct glink_pkt_device *packet = file->private_data;
	void *data;
	int ret;

	if (!count)
		return 0;
	if (count > INT_MAX)
		return -EMSGSIZE;
	data = vmemdup_user(buffer, count);
	if (IS_ERR(data))
		return PTR_ERR(data);
	if (mutex_lock_interruptible(&packet->lock)) {
		ret = -ERESTARTSYS;
		goto free;
	}
	ret = glink_pkt_status(packet);
	if (!ret) {
		if (file->f_flags & O_NONBLOCK)
			ret = rpmsg_trysend(packet->rpdev->ept, data, count);
		else
			ret = rpmsg_send(packet->rpdev->ept, data, count);
	}
	mutex_unlock(&packet->lock);
free:
	kvfree(data);
	return ret < 0 ? ret : count;
}

static __poll_t glink_pkt_poll(struct file *file, poll_table *wait)
{
	struct glink_pkt_device *packet = file->private_data;
	__poll_t mask = 0;
	unsigned long flags;

	poll_wait(file, &packet->wait, wait);
	mutex_lock(&packet->lock);
	if (glink_pkt_status(packet)) {
		mask = EPOLLHUP | EPOLLPRI;
		goto unlock;
	}
	spin_lock_irqsave(&packet->queue.lock, flags);
	if (!skb_queue_empty(&packet->queue) || READ_ONCE(packet->rx_skb))
		mask |= EPOLLIN | EPOLLRDNORM;
	if (packet->signal_seq != packet->signal_seen)
		mask |= EPOLLPRI;
	spin_unlock_irqrestore(&packet->queue.lock, flags);
	mask |= rpmsg_poll(packet->rpdev->ept, file, wait);
unlock:
	mutex_unlock(&packet->lock);
	return mask;
}

static void glink_pkt_free_pages(struct glink_pkt_transfer *transfer)
{
	unsigned long i;

	for (i = 0; i < transfer->page_count; i++)
		__free_page(transfer->pages[i]);
	kvfree(transfer->pages);
	transfer->pages = NULL;
	transfer->page_count = 0;
	transfer->address = 0;
}

static void glink_pkt_mapping_release(struct kref *ref)
{
	struct glink_pkt_mapping *mapping = container_of(ref, struct glink_pkt_mapping, ref);
	struct glink_pkt_transfer *transfer, *next;

	list_for_each_entry_safe(transfer, next, &mapping->transfers, list) {
		list_del(&transfer->list);
		glink_pkt_free_pages(transfer);
		kfree(transfer);
	}
	mmdrop(mapping->mm);
	kfree(mapping);
}

static void glink_pkt_vma_open(struct vm_area_struct *vma)
{
	struct glink_pkt_mapping *mapping = vma->vm_private_data;

	kref_get(&mapping->ref);
}

static void glink_pkt_vma_close(struct vm_area_struct *vma)
{
	struct glink_pkt_mapping *mapping = vma->vm_private_data;

	kref_put(&mapping->ref, glink_pkt_mapping_release);
}

static int glink_pkt_vma_mremap(struct vm_area_struct *vma)
{
	/* DONE identifies a snapshot by its original virtual address. */
	return -EINVAL;
}

static const struct vm_operations_struct glink_pkt_vm_ops = {
	.open = glink_pkt_vma_open,
	.close = glink_pkt_vma_close,
	.mremap = glink_pkt_vma_mremap,
};

static int glink_pkt_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct glink_pkt_mapping *mapping;

	if (vma->vm_flags & (VM_WRITE | VM_EXEC))
		return -EPERM;
	mapping = kzalloc(sizeof(*mapping), GFP_KERNEL);
	if (!mapping)
		return -ENOMEM;
	kref_init(&mapping->ref);
	INIT_LIST_HEAD(&mapping->transfers);
	mapping->mm = vma->vm_mm;
	mmgrab(mapping->mm);
	vm_flags_clear(vma, VM_MAYWRITE | VM_MAYEXEC);
	vm_flags_set(vma, VM_MIXEDMAP | VM_DONTCOPY | VM_DONTEXPAND | VM_DONTDUMP);
	vma->vm_ops = &glink_pkt_vm_ops;
	vma->vm_private_data = mapping;
	return 0;
}

/* Handle VMA splits and holes created by a concurrent partial munmap. */
static void glink_pkt_zap_mapping(struct glink_pkt_mapping *mapping,
				 struct glink_pkt_transfer *transfer)
{
	unsigned long start = transfer->address;
	unsigned long end = start + transfer->page_count * PAGE_SIZE;
	struct vm_area_struct *vma;
	unsigned long last;

	mmap_assert_write_locked(mapping->mm);
	while (start < end) {
		vma = find_vma(mapping->mm, start);
		if (!vma || vma->vm_start >= end)
			break;
		start = max(start, vma->vm_start);
		last = min(end, vma->vm_end);
		if (vma->vm_ops == &glink_pkt_vm_ops && vma->vm_private_data == mapping)
			zap_page_range_single(vma, start, last - start, NULL);
		start = last;
	}
}

static int glink_pkt_snapshot(struct glink_pkt_transfer *transfer, struct sk_buff *skb,
			      unsigned int offset)
{
	unsigned int length = skb->len - offset;
	unsigned int copied = 0, bytes;
	unsigned long count = max_t(size_t, 1, DIV_ROUND_UP((size_t)length, PAGE_SIZE));
	struct page *page;
	void *data;
	int ret;

	transfer->pages = kvmalloc_array(count, sizeof(*transfer->pages), GFP_KERNEL);
	if (!transfer->pages)
		return -ENOMEM;
	while (transfer->page_count < count) {
		page = alloc_page(GFP_KERNEL | __GFP_ZERO);
		if (!page) {
			ret = -ENOMEM;
			goto free;
		}
		transfer->pages[transfer->page_count++] = page;
		bytes = min_t(unsigned int, PAGE_SIZE, length - copied);
		data = kmap_local_page(page);
		ret = skb_copy_bits(skb, offset + copied, data, bytes);
		kunmap_local(data);
		if (ret)
			goto free;
		copied += bytes;
	}
	return 0;
free:
	glink_pkt_free_pages(transfer);
	return ret;
}

static int glink_pkt_zerocopy_receive(struct file *file, struct glink_pkt_zerocopy_receive *zc,
				    void __user *argument)
{
	struct glink_pkt_device *packet = file->private_data;
	struct glink_pkt_mapping *mapping;
	struct glink_pkt_transfer *transfer, *pending;
	unsigned long address = zc->address;
	unsigned long count, end;
	struct vm_area_struct *vma;
	int ret;

	if (address != zc->address || !PAGE_ALIGNED(address))
		return -EINVAL;
	if (mutex_lock_interruptible(&packet->read_lock))
		return -ERESTARTSYS;
	ret = glink_pkt_status(packet);
	if (ret)
		goto unlock_read;
	if (!packet->rx_skb)
		WRITE_ONCE(packet->rx_skb, skb_dequeue(&packet->queue));
	if (!packet->rx_skb) {
		ret = -EIO;
		goto unlock_read;
	}
	if (mmap_write_lock_killable(current->mm)) {
		ret = -EINTR;
		goto unlock_read;
	}
	vma = vma_lookup(current->mm, address);
	if (!vma || vma->vm_ops != &glink_pkt_vm_ops || vma->vm_file != file) {
		ret = -EINVAL;
		goto unlock_mm;
	}
	mapping = vma->vm_private_data;
	if (mapping->mm != current->mm) {
		ret = -EINVAL;
		goto unlock_mm;
	}
	count = max_t(size_t, 1, DIV_ROUND_UP((size_t)packet->rx_skb->len - packet->offset, PAGE_SIZE));
	if (count > (vma->vm_end - address) / PAGE_SIZE) {
		ret = -ENOSPC;
		goto unlock_mm;
	}
	end = address + count * PAGE_SIZE;
	list_for_each_entry(pending, &mapping->transfers, list) {
		if (address < pending->address + pending->page_count * PAGE_SIZE &&
		    pending->address < end) {
			ret = -EBUSY;
			goto unlock_mm;
		}
	}
	transfer = kzalloc(sizeof(*transfer), GFP_KERNEL);
	if (!transfer) {
		ret = -ENOMEM;
		goto unlock_mm;
	}
	ret = glink_pkt_snapshot(transfer, packet->rx_skb, packet->offset);
	if (ret) {
		kfree(transfer);
		goto unlock_mm;
	}
	transfer->address = address;
	ret = vm_insert_pages(vma, address, transfer->pages, &count);
	if (ret) {
		glink_pkt_zap_mapping(mapping, transfer);
		glink_pkt_free_pages(transfer);
		kfree(transfer);
		goto unlock_mm;
	}
	list_add_tail(&transfer->list, &mapping->transfers);
	kref_get(&mapping->ref);
	/* Usercopy can fault and must run after releasing the mmap write lock. */
	mmap_write_unlock(current->mm);
	zc->length = packet->rx_skb->len - packet->offset;
	zc->offset = 0;
	if (copy_to_user(argument, zc, sizeof(*zc))) {
		mmap_write_lock(current->mm);
		glink_pkt_zap_mapping(mapping, transfer);
		list_del(&transfer->list);
		glink_pkt_free_pages(transfer);
		kfree(transfer);
		mmap_write_unlock(current->mm);
		ret = -EFAULT;
	} else {
		glink_pkt_consume(packet);
		ret = 0;
	}
	kref_put(&mapping->ref, glink_pkt_mapping_release);
	goto unlock_read;
unlock_mm:
	mmap_write_unlock(current->mm);
unlock_read:
	mutex_unlock(&packet->read_lock);
	return ret;
}

static int glink_pkt_zerocopy_done(struct file *file, struct glink_pkt_zerocopy_receive *zc)
{
	struct glink_pkt_device *packet = file->private_data;
	struct glink_pkt_mapping *mapping;
	struct glink_pkt_transfer *transfer;
	unsigned long address = zc->address;
	struct vm_area_struct *vma;
	int ret = -EINVAL;

	if (address != zc->address || !PAGE_ALIGNED(address))
		return -EINVAL;
	if (mutex_lock_interruptible(&packet->read_lock))
		return -ERESTARTSYS;
	if (mmap_write_lock_killable(current->mm)) {
		ret = -EINTR;
		goto unlock_read;
	}
	vma = vma_lookup(current->mm, address);
	if (!vma || vma->vm_ops != &glink_pkt_vm_ops || vma->vm_file != file)
		goto unlock_mm;
	mapping = vma->vm_private_data;
	if (mapping->mm != current->mm)
		goto unlock_mm;
	list_for_each_entry(transfer, &mapping->transfers, list) {
		if (transfer->address != address)
			continue;
		glink_pkt_zap_mapping(mapping, transfer);
		list_del(&transfer->list);
		glink_pkt_free_pages(transfer);
		kfree(transfer);
		ret = 0;
		break;
	}
unlock_mm:
	mmap_write_unlock(current->mm);
unlock_read:
	mutex_unlock(&packet->read_lock);
	return ret;
}

static long glink_pkt_ioctl(struct file *file, unsigned int command, unsigned long arg)
{
	struct glink_pkt_device *packet = file->private_data;
	struct glink_pkt_zerocopy_receive zc;
	void __user *argument = (void __user *)arg;
	unsigned long flags;
	u64 sequence;
	u32 value, set = 0, clear = 0;
	int ret;

	if (command == GLINK_PKT_IOCTL_ZC_RECV || command == GLINK_PKT_IOCTL_ZC_DONE) {
		if (copy_from_user(&zc, argument, sizeof(zc)))
			return -EFAULT;
		if (command == GLINK_PKT_IOCTL_ZC_RECV)
			return glink_pkt_zerocopy_receive(file, &zc, argument);
		return glink_pkt_zerocopy_done(file, &zc);
	}
	if (mutex_lock_interruptible(&packet->lock))
		return -ERESTARTSYS;
	ret = glink_pkt_status(packet);
	if (ret)
		goto unlock;
	switch (command) {
	case TIOCMGET:
		spin_lock_irqsave(&packet->queue.lock, flags);
		sequence = packet->signal_seq;
		ret = qcom_glink_get_signals(packet->rpdev->ept);
		spin_unlock_irqrestore(&packet->queue.lock, flags);
		if (ret < 0)
			break;
		ret = put_user(ret, (int __user *)argument);
		if (!ret) {
			spin_lock_irqsave(&packet->queue.lock, flags);
			packet->signal_seen = sequence;
			spin_unlock_irqrestore(&packet->queue.lock, flags);
		}
		break;
	case TIOCMSET:
	case TIOCMBIS:
	case TIOCMBIC:
		ret = get_user(value, (u32 __user *)argument);
		if (ret)
			break;
		if (command != TIOCMBIC)
			set = value;
		if (command == TIOCMSET)
			clear = ~value;
		else if (command == TIOCMBIC)
			clear = value;
		ret = qcom_glink_set_signals(packet->rpdev->ept, set, clear);
		break;
	case GLINK_PKT_IOCTL_QUEUE_RX_INTENT:
		/* As in 5.15, native GLINK allocates intents on remote requests. */
		ret = 0;
		break;
	default:
		ret = -ENOIOCTLCMD;
	}
unlock:
	mutex_unlock(&packet->lock);
	return ret;
}

static const struct file_operations glink_pkt_fops = {
	.owner = THIS_MODULE,
	.open = glink_pkt_open,
	.release = glink_pkt_release,
	.read = glink_pkt_read,
	.write = glink_pkt_write,
	.poll = glink_pkt_poll,
	.mmap = glink_pkt_mmap,
	.unlocked_ioctl = glink_pkt_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
	.llseek = noop_llseek,
};

static ssize_t name_show(struct device *dev, struct device_attribute *attribute, char *buffer)
{
	return sysfs_emit(buffer, "%s\n", to_packet_device(dev)->channel);
}
static DEVICE_ATTR_RO(name);

static ssize_t open_timeout_show(struct device *dev, struct device_attribute *attribute, char *buffer)
{
	return sysfs_emit(buffer, "%u\n", READ_ONCE(to_packet_device(dev)->open_timeout));
}

static ssize_t open_timeout_store(struct device *dev, struct device_attribute *attribute,
				  const char *buffer, size_t length)
{
	unsigned int timeout;
	int ret = kstrtouint(buffer, 0, &timeout);

	if (ret)
		return ret;
	if (timeout > UINT_MAX / 1000)
		return -ERANGE;
	WRITE_ONCE(to_packet_device(dev)->open_timeout, timeout);
	return length;
}
static DEVICE_ATTR_RW(open_timeout);

static struct attribute *glink_pkt_attrs[] = {
	&dev_attr_name.attr,
	&dev_attr_open_timeout.attr,
	NULL,
};
ATTRIBUTE_GROUPS(glink_pkt);

static struct device_node *glink_pkt_find_edge(const char *edge)
{
	struct device_node *node, *found = NULL;
	const char *label, *glink_label;

	for_each_node_by_name(node, "glink-edge") {
		if (!of_device_is_available(node) || !of_device_is_available(node->parent))
			continue;
		label = glink_label = NULL;
		of_property_read_string(node, "label", &label);
		of_property_read_string(node, "qcom,glink-label", &glink_label);
		if ((!label || strcmp(label, edge)) && (!glink_label || strcmp(glink_label, edge)))
			continue;
		if (found) {
			of_node_put(found);
			of_node_put(node);
			return ERR_PTR(-EINVAL);
		}
		found = of_node_get(node);
	}
	return found ?: ERR_PTR(-ENODEV);
}

static void glink_pkt_device_release(struct device *dev)
{
	struct glink_pkt_device *packet = to_packet_device(dev);

	of_node_put(packet->edge_node);
	of_node_put(dev->of_node);
	ida_free(&glink_pkt_minors, MINOR(dev->devt));
	kfree(packet->driver_name);
	kfree(packet);
}

static void glink_pkt_destroy(struct glink_pkt_device *packet)
{
	unsigned long flags;

	mutex_lock(&packet->lock);
	spin_lock_irqsave(&packet->queue.lock, flags);
	WRITE_ONCE(packet->dead, true);
	WRITE_ONCE(packet->connected, false);
	spin_unlock_irqrestore(&packet->queue.lock, flags);
	mutex_unlock(&packet->lock);
	wake_up_interruptible(&packet->wait);
	cdev_device_del(&packet->cdev, &packet->dev);
	mutex_lock(&packet->driver_lock);
	if (packet->registered) {
		unregister_rpmsg_driver(&packet->driver);
		packet->registered = false;
	}
	mutex_unlock(&packet->driver_lock);
	mutex_lock(&packet->read_lock);
	glink_pkt_discard(packet);
	mutex_unlock(&packet->read_lock);
	put_device(&packet->dev);
}

static int glink_pkt_create(struct device *parent, struct device_node *node, struct list_head *devices)
{
	struct glink_pkt_device *packet;
	struct device_node *edge_node;
	const char *name, *channel, *edge;
	int ret, minor;

	if (of_property_read_string(node, "qcom,glinkpkt-dev-name", &name) || !*name ||
	    strchr(name, '/') ||
	    of_property_read_string(node, "qcom,glinkpkt-ch-name", &channel) || !*channel ||
	    strlen(channel) >= RPMSG_NAME_SIZE ||
	    of_property_read_string(node, "qcom,glinkpkt-edge", &edge))
		return -EINVAL;
	edge_node = glink_pkt_find_edge(edge);
	if (IS_ERR(edge_node))
		return PTR_ERR(edge_node);
	packet = kzalloc(sizeof(*packet), GFP_KERNEL);
	if (!packet) {
		of_node_put(edge_node);
		return -ENOMEM;
	}
	minor = ida_alloc_max(&glink_pkt_minors, MINORMASK, GFP_KERNEL);
	if (minor < 0) {
		of_node_put(edge_node);
		kfree(packet);
		return minor;
	}
	device_initialize(&packet->dev);
	packet->dev.devt = MKDEV(MAJOR(glink_pkt_devt), minor);
	packet->dev.release = glink_pkt_device_release;
	packet->dev.parent = parent;
	packet->dev.class = glink_pkt_class;
	packet->dev.groups = glink_pkt_groups;
	packet->dev.of_node = of_node_get(node);
	packet->edge_node = edge_node;
	packet->channel = channel;
	packet->open_timeout = 120;
	packet->fragmented_read = of_property_read_bool(node, "qcom,glinkpkt-fragmented-read");
	packet->enable_ch_close = of_property_read_bool(node, "qcom,glinkpkt-enable-ch-close");
	mutex_init(&packet->lock);
	mutex_init(&packet->read_lock);
	mutex_init(&packet->driver_lock);
	skb_queue_head_init(&packet->queue);
	init_waitqueue_head(&packet->wait);
	cdev_init(&packet->cdev, &glink_pkt_fops);
	packet->cdev.owner = THIS_MODULE;
	ret = dev_set_name(&packet->dev, "%s", name);
	if (ret)
		goto put;
	packet->driver_name = kasprintf(GFP_KERNEL, "glink_pkt_%s", name);
	if (!packet->driver_name) {
		ret = -ENOMEM;
		goto put;
	}
	strscpy(packet->matches[0].name, channel, RPMSG_NAME_SIZE);
	packet->driver.id_table = packet->matches;
	packet->driver.drv.name = packet->driver_name;
	packet->driver.probe = glink_pkt_rpmsg_probe;
	packet->driver.remove = glink_pkt_rpmsg_remove;
	packet->driver.callback = glink_pkt_rx;
	packet->driver.flowcontrol = glink_pkt_signals;
	/* Serialize userspace open with initial driver registration. */
	mutex_lock(&packet->driver_lock);
	ret = cdev_device_add(&packet->cdev, &packet->dev);
	if (ret) {
		WRITE_ONCE(packet->dead, true);
		mutex_unlock(&packet->driver_lock);
		goto put;
	}
	ret = register_rpmsg_driver(&packet->driver);
	if (!ret)
		packet->registered = true;
	mutex_unlock(&packet->driver_lock);
	if (ret) {
		glink_pkt_destroy(packet);
		return ret;
	}
	list_add_tail(&packet->list, devices);
	return 0;
put:
	put_device(&packet->dev);
	return ret;
}

static void glink_pkt_remove(struct platform_device *pdev)
{
	struct list_head *devices = platform_get_drvdata(pdev);
	struct glink_pkt_device *packet, *next;

	list_for_each_entry_safe(packet, next, devices, list) {
		list_del(&packet->list);
		glink_pkt_destroy(packet);
	}
}

static int glink_pkt_probe(struct platform_device *pdev)
{
	struct list_head *devices;
	struct device_node *node;
	int ret;

	devices = devm_kmalloc(&pdev->dev, sizeof(*devices), GFP_KERNEL);
	if (!devices)
		return -ENOMEM;
	INIT_LIST_HEAD(devices);
	platform_set_drvdata(pdev, devices);
	for_each_available_child_of_node(pdev->dev.of_node, node) {
		ret = glink_pkt_create(&pdev->dev, node, devices);
		if (ret) {
			of_node_put(node);
			glink_pkt_remove(pdev);
			return ret;
		}
	}
	return 0;
}

static const struct of_device_id glink_pkt_match[] = {
	{ .compatible = "qcom,glinkpkt" },
	{},
};
MODULE_DEVICE_TABLE(of, glink_pkt_match);

static struct platform_driver glink_pkt_driver = {
	.probe = glink_pkt_probe,
	.remove = glink_pkt_remove,
	.driver = {
		.name = "glink_pkt",
		.of_match_table = glink_pkt_match,
	},
};

static int __init glink_pkt_init(void)
{
	int ret;

	ret = alloc_chrdev_region(&glink_pkt_devt, 0, MINORMASK + 1, "glinkpkt");
	if (ret)
		return ret;
	glink_pkt_class = class_create("glinkpkt");
	if (IS_ERR(glink_pkt_class)) {
		ret = PTR_ERR(glink_pkt_class);
		goto unregister;
	}
	ret = platform_driver_register(&glink_pkt_driver);
	if (!ret)
		return 0;
	class_destroy(glink_pkt_class);
unregister:
	unregister_chrdev_region(glink_pkt_devt, MINORMASK + 1);
	return ret;
}
module_init(glink_pkt_init);

static void __exit glink_pkt_exit(void)
{
	platform_driver_unregister(&glink_pkt_driver);
	class_destroy(glink_pkt_class);
	unregister_chrdev_region(glink_pkt_devt, MINORMASK + 1);
	ida_destroy(&glink_pkt_minors);
}
module_exit(glink_pkt_exit);

MODULE_DESCRIPTION("MSM G-Link Packet Port");
MODULE_LICENSE("GPL v2");

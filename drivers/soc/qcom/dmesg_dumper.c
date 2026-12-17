// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2022 Qualcomm Innovation Center, Inc. All rights reserved. */

#include <linux/gunyah/gh_rm_drv.h>
#include <linux/io.h>
#include <linux/ioport.h>
#include <linux/kmsg_dump.h>
#include <linux/kref.h>
#include <linux/kthread.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/wait.h>
#include <soc/qcom/secure_buffer.h>

struct qcom_dmesg_dumper {
	struct device *dev;
	struct kref ref;
	struct mutex lock;
	struct resource resource;
	struct resource *reservation;
	struct kmsg_dumper dump;
	struct notifier_block notifier;
	wait_queue_head_t wait;
	atomic_t wake;
	atomic_t dumping;
	void *base;
	size_t size;
	u32 label;
	enum gh_vm_names peer_name;
	gh_vmid_t self;
	gh_vmid_t peer;
	gh_memparcel_handle_t handle;
	bool primary;
	bool assigned;
	bool uncertain;
	bool reclaim;
	bool detached;
	bool worker_running;
};

static void qcom_ddump_free(struct kref *ref)
{
	struct qcom_dmesg_dumper *qdd = container_of(ref, struct qcom_dmesg_dumper, ref);

	if (qdd->base)
		memunmap(qdd->base);
	if (qdd->reservation)
		release_mem_region(qdd->resource.start, qdd->size);
	put_device(qdd->dev);
	kfree(qdd);
}

static void qcom_ddump_to_shm(struct kmsg_dumper *dumper, struct kmsg_dump_detail *detail)
{
	struct qcom_dmesg_dumper *qdd = container_of(dumper, struct qcom_dmesg_dumper, dump);
	struct kmsg_dump_iter iter;
	size_t length = 0;

	if (atomic_cmpxchg(&qdd->dumping, 0, 1))
		return;
	kmsg_dump_rewind(&iter);
	memset(qdd->base, 0, qdd->size);
	kmsg_dump_get_buffer(&iter, true, qdd->base, qdd->size, &length);
	wmb();
	atomic_set(&qdd->dumping, 0);
}

static struct device_node *qcom_ddump_guest_memory(struct qcom_dmesg_dumper *qdd)
{
	struct device_node *node, *memory;
	u32 label;

	for_each_compatible_node(node, NULL, "qcom,ddump-gunyah-gen") {
		if (of_property_read_u32(node, "qcom,label", &label) || label != qdd->label)
			continue;
		memory = of_parse_phandle(node, "memory-region", 0);
		of_node_put(node);
		return memory;
	}
	return NULL;
}

static int qcom_ddump_map_memory(struct qcom_dmesg_dumper *qdd)
{
	struct device_node *memory;
	u64 size;
	int ret;

	memory = of_parse_phandle(qdd->dev->of_node, "shared-buffer", 0);
	if (!memory && !qdd->primary)
		memory = qcom_ddump_guest_memory(qdd);
	if (!memory)
		return -EINVAL;
	ret = of_address_to_resource(memory, 0, &qdd->resource);
	of_node_put(memory);
	if (ret)
		return ret;
	size = resource_size(&qdd->resource);
	if (qdd->resource.end < qdd->resource.start || !size || size > UINT_MAX ||
	    !IS_ALIGNED(qdd->resource.start, PAGE_SIZE) || !IS_ALIGNED(size, PAGE_SIZE))
		return -EINVAL;
	qdd->size = size;
	qdd->reservation = request_mem_region(qdd->resource.start, qdd->size, dev_name(qdd->dev));
	if (!qdd->reservation)
		return -EBUSY;
	if (!qdd->primary) {
		qdd->base = memremap(qdd->resource.start, qdd->size, MEMREMAP_WC);
		if (!qdd->base)
			return -ENOMEM;
	}
	return 0;
}

/* qdd->lock serializes RM notifications, rollback and device detach. */
static int qcom_ddump_unshare_mem(struct qcom_dmesg_dumper *qdd)
{
	u32 source[] = { qdd->self, qdd->peer };
	int destination[] = { qdd->self };
	int permissions[] = { PERM_READ | PERM_WRITE | PERM_EXEC };
	int ret;

	if (qdd->uncertain)
		return -EADDRNOTAVAIL;
	if (qdd->handle) {
		ret = gh_rm_mem_reclaim(qdd->handle, 0);
		if (ret)
			return ret;
		qdd->handle = 0;
	}
	if (qdd->assigned) {
		ret = hyp_assign_phys(qdd->resource.start, qdd->size, source, ARRAY_SIZE(source),
				      destination, permissions, ARRAY_SIZE(destination));
		if (ret) {
			qdd->uncertain = ret == -EADDRNOTAVAIL;
			return ret;
		}
		qdd->assigned = false;
	}
	qdd->reclaim = false;
	return 0;
}

static int qcom_ddump_recover(void *data)
{
	struct qcom_dmesg_dumper *qdd = data;
	bool detached;
	int ret;

	for (;;) {
		mutex_lock(&qdd->lock);
		if (qdd->reclaim) {
			ret = qcom_ddump_unshare_mem(qdd);
			if (ret)
				dev_err_ratelimited(qdd->dev, "dump buffer reclaim failed: %d\n", ret);
		}
		if (!qdd->assigned && !qdd->uncertain && !qdd->handle)
			break;
		mutex_unlock(&qdd->lock);
		wait_event_timeout(qdd->wait, atomic_xchg(&qdd->wake, 0), HZ);
	}
	qdd->worker_running = false;
	detached = qdd->detached;
	mutex_unlock(&qdd->lock);
	if (detached)
		gh_rm_unregister_notifier(&qdd->notifier);
	kref_put(&qdd->ref, qcom_ddump_free);
	module_put_and_kthread_exit(0);
}

static int qcom_ddump_start_worker(struct qcom_dmesg_dumper *qdd)
{
	struct task_struct *task;

	if (qdd->worker_running)
		return 0;
	if (!try_module_get(THIS_MODULE))
		return -ENODEV;
	kref_get(&qdd->ref);
	qdd->worker_running = true;
	task = kthread_run(qcom_ddump_recover, qdd, "ddump_reclaim");
	if (IS_ERR(task)) {
		qdd->worker_running = false;
		kref_put(&qdd->ref, qcom_ddump_free);
		module_put(THIS_MODULE);
		return PTR_ERR(task);
	}
	return 0;
}

static int qcom_ddump_share_mem(struct qcom_dmesg_dumper *qdd, gh_vmid_t peer)
{
	u32 source[] = { qdd->self };
	int destinations[] = { qdd->self, peer };
	int permissions[] = { PERM_READ | PERM_WRITE, PERM_READ | PERM_WRITE };
	struct gh_acl_desc *acl;
	struct gh_sgl_desc *sgl;
	int ret;

	if (!peer || peer == qdd->self || peer == GH_VMID_INVAL)
		return -EINVAL;
	if (qdd->uncertain)
		return -EADDRNOTAVAIL;
	if (qdd->assigned || qdd->handle)
		return qdd->reclaim ? -EBUSY : 0;
	acl = kzalloc(struct_size(acl, acl_entries, 2), GFP_KERNEL);
	if (!acl)
		return -ENOMEM;
	sgl = kzalloc(struct_size(sgl, sgl_entries, 1), GFP_KERNEL);
	if (!sgl) {
		ret = -ENOMEM;
		goto free_acl;
	}
	acl->n_acl_entries = 2;
	acl->acl_entries[0].vmid = qdd->self;
	acl->acl_entries[1].vmid = peer;
	acl->acl_entries[0].perms = acl->acl_entries[1].perms = GH_RM_ACL_R | GH_RM_ACL_W;
	sgl->n_sgl_entries = 1;
	sgl->sgl_entries[0].ipa_base = qdd->resource.start;
	sgl->sgl_entries[0].size = qdd->size;
	ret = qcom_ddump_start_worker(qdd);
	if (ret)
		goto free_sgl;
	qdd->peer = peer;
	ret = hyp_assign_phys(qdd->resource.start, qdd->size, source, ARRAY_SIZE(source),
			      destinations, permissions, ARRAY_SIZE(destinations));
	if (ret) {
		qdd->uncertain = ret == -EADDRNOTAVAIL;
		goto free_sgl;
	}
	qdd->assigned = true;
	ret = gh_rm_mem_share(GH_RM_MEM_TYPE_NORMAL, 0, qdd->label, acl, sgl, NULL, &qdd->handle);
	if (ret) {
		qdd->reclaim = true;
		qcom_ddump_unshare_mem(qdd);
	}
free_sgl:
	kfree(sgl);
free_acl:
	kfree(acl);
	return ret;
}

static int qcom_ddump_rm_cb(struct notifier_block *notifier, unsigned long action, void *data)
{
	struct qcom_dmesg_dumper *qdd = container_of(notifier, struct qcom_dmesg_dumper, notifier);
	struct gh_rm_notif_vm_status_payload *status = data;
	gh_vmid_t peer;
	int ret = 0;

	if (action != GH_RM_NOTIF_VM_STATUS || !status)
		return NOTIFY_DONE;
	mutex_lock(&qdd->lock);
	if (qdd->handle || qdd->assigned || qdd->uncertain)
		peer = qdd->peer;
	else if (gh_rm_get_vmid(qdd->peer_name, &peer))
		goto unlock;
	if (status->vmid != peer)
		goto unlock;
	if (status->vm_status == GH_RM_VM_STATUS_READY && !qdd->detached)
		ret = qcom_ddump_share_mem(qdd, peer);
	else if (status->vm_status == GH_RM_VM_STATUS_RESET) {
		qdd->reclaim = true;
		atomic_set(&qdd->wake, 1);
		wake_up(&qdd->wait);
	}
unlock:
	mutex_unlock(&qdd->lock);
	if (ret)
		dev_err_ratelimited(qdd->dev, "dump buffer share failed: %d\n", ret);
	return NOTIFY_DONE;
}

static int qcom_ddump_probe(struct platform_device *pdev)
{
	struct qcom_dmesg_dumper *qdd;
	u32 peer;
	int ret;

	qdd = kzalloc(sizeof(*qdd), GFP_KERNEL);
	if (!qdd)
		return -ENOMEM;
	qdd->dev = get_device(&pdev->dev);
	kref_init(&qdd->ref);
	mutex_init(&qdd->lock);
	init_waitqueue_head(&qdd->wait);
	atomic_set(&qdd->wake, 0);
	atomic_set(&qdd->dumping, 0);
	ret = of_property_read_u32(pdev->dev.of_node, "gunyah-label", &qdd->label);
	if (ret)
		goto fail;
	qdd->primary = of_property_read_bool(pdev->dev.of_node, "qcom,primary-vm");
	ret = qcom_ddump_map_memory(qdd);
	if (ret)
		goto fail;
	if (qdd->primary) {
		ret = gh_rm_get_vmid(GH_PRIMARY_VM, &qdd->self);
		if (ret)
			goto fail;
		if (!qdd->self || qdd->self == GH_VMID_INVAL) {
			ret = -EINVAL;
			goto fail;
		}
		ret = of_property_read_u32(pdev->dev.of_node, "peer-name", &peer);
		if (!ret && (peer >= GH_VM_MAX || peer == GH_PRIMARY_VM)) {
			ret = -EINVAL;
			goto fail;
		}
		qdd->peer_name = ret ? GH_SELF_VM : peer;
		qdd->notifier.notifier_call = qcom_ddump_rm_cb;
		qdd->notifier.priority = INT_MAX;
		ret = gh_rm_register_notifier(&qdd->notifier);
	} else {
		qdd->dump.dump = qcom_ddump_to_shm;
		ret = kmsg_dump_register(&qdd->dump);
	}
	if (ret)
		goto fail;
	platform_set_drvdata(pdev, qdd);
	return 0;
fail:
	kref_put(&qdd->ref, qcom_ddump_free);
	return dev_err_probe(&pdev->dev, ret, "cannot initialize VM crash log buffer\n");
}

static void qcom_ddump_remove(struct platform_device *pdev)
{
	struct qcom_dmesg_dumper *qdd = platform_get_drvdata(pdev);
	bool worker;

	if (qdd->primary) {
		mutex_lock(&qdd->lock);
		qdd->detached = true;
		qdd->reclaim = true;
		worker = qdd->worker_running;
		atomic_set(&qdd->wake, 1);
		wake_up(&qdd->wait);
		mutex_unlock(&qdd->lock);
		if (!worker)
			gh_rm_unregister_notifier(&qdd->notifier);
	} else {
		kmsg_dump_unregister(&qdd->dump);
	}
	kref_put(&qdd->ref, qcom_ddump_free);
}

static const struct of_device_id qcom_ddump_match[] = {
	{ .compatible = "qcom,dmesg-dump" },
	{ }
};
MODULE_DEVICE_TABLE(of, qcom_ddump_match);

static struct platform_driver qcom_ddump_driver = {
	.probe = qcom_ddump_probe,
	.remove = qcom_ddump_remove,
	.driver = {
		.name = "qcom_dmesg_dumper",
		.of_match_table = qcom_ddump_match,
	},
};
module_platform_driver(qcom_ddump_driver);
MODULE_DESCRIPTION("Qualcomm Gunyah VM crash message buffer");
MODULE_LICENSE("GPL v2");

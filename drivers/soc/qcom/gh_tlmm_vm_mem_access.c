// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2021, The Linux Foundation. All rights reserved.
 * Copyright (c) 2026 Aston kernel contributors.
 */

#include <linux/gunyah/gh_mem_notifier.h>
#include <linux/gunyah/gh_rm_drv.h>
#include <linux/ioport.h>
#include <linux/kref.h>
#include <linux/kthread.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of_gpio.h>
#include <linux/of_platform.h>
#include <linux/pinctrl/qcom-pinctrl.h>
#include <linux/platform_device.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/wait.h>

#define GH_TLMM_MEM_LABEL 0x8

struct gh_tlmm_parcel {
	struct gh_sgl_desc *sgl;
	gh_memparcel_handle_t handle;
	gh_vmid_t peer;
	bool reclaim;
};

struct gh_tlmm_vm {
	struct device *dev;
	struct kref ref;
	struct list_head entry;
	struct mutex lock;
	struct notifier_block notifier;
	wait_queue_head_t wait;
	atomic_t wake;
	struct gh_tlmm_parcel shared;
	struct gh_tlmm_parcel lent;
	enum gh_vm_names peer_name;
	gh_vmid_t primary;
	bool master;
	bool provisioned;
	bool guest_released;
	bool detached;
	bool worker_running;
};

/* A detached instance retains its reservation until every parcel is returned. */
static LIST_HEAD(gh_tlmm_devices);
static DEFINE_MUTEX(gh_tlmm_devices_lock);

static void gh_tlmm_free(struct kref *ref)
{
	struct gh_tlmm_vm *vm = container_of(ref, struct gh_tlmm_vm, ref);

	mutex_lock(&gh_tlmm_devices_lock);
	list_del(&vm->entry);
	mutex_unlock(&gh_tlmm_devices_lock);
	kfree(vm->shared.sgl);
	kfree(vm->lent.sgl);
	put_device(vm->dev);
	kfree(vm);
}

static bool gh_tlmm_has_handles(struct gh_tlmm_vm *vm)
{
	return vm->shared.handle || vm->lent.handle;
}

static void gh_tlmm_wake(struct gh_tlmm_vm *vm)
{
	atomic_set(&vm->wake, 1);
	wake_up(&vm->wait);
}

static int gh_tlmm_reclaim(struct gh_tlmm_vm *vm,
			   struct gh_tlmm_parcel *parcel)
{
	int ret;

	if (!parcel->handle || !parcel->reclaim)
		return 0;
	ret = gh_rm_mem_reclaim(parcel->handle, 0);
	if (ret) {
		dev_err_ratelimited(vm->dev, "reclaim %#x failed: %d\n",
				    parcel->handle, ret);
		return ret;
	}
	parcel->handle = 0;
	parcel->reclaim = false;
	return 0;
}

static int gh_tlmm_guest_release(struct gh_tlmm_vm *vm)
{
	int ret;

	if (!vm->shared.handle)
		return 0;
	if (!vm->guest_released) {
		ret = gh_rm_mem_release(vm->shared.handle, 0);
		if (ret)
			return ret;
		vm->guest_released = true;
	}
	ret = gh_rm_mem_notify(vm->shared.handle, GH_RM_MEM_NOTIFY_OWNER_RELEASED,
			       GH_MEM_NOTIFIER_TAG_TLMM, NULL);
	if (!ret)
		vm->shared.handle = 0;
	return ret;
}

static int gh_tlmm_recover(void *data)
{
	struct gh_tlmm_vm *vm = data;
	bool detached;
	int ret;

	for (;;) {
		mutex_lock(&vm->lock);
		if (vm->master) {
			gh_tlmm_reclaim(vm, &vm->shared);
			gh_tlmm_reclaim(vm, &vm->lent);
		} else {
			ret = gh_tlmm_guest_release(vm);
			if (ret)
				dev_err_ratelimited(vm->dev, "guest release failed: %d\n", ret);
		}
		if (!gh_tlmm_has_handles(vm))
			break;
		mutex_unlock(&vm->lock);
		wait_event_timeout(vm->wait, atomic_xchg(&vm->wake, 0), HZ);
	}
	vm->worker_running = false;
	detached = vm->detached;
	mutex_unlock(&vm->lock);
	/* RM uses SRCU. Unregister outside the callback and outside vm->lock. */
	if (detached && vm->master)
		gh_rm_unregister_notifier(&vm->notifier);
	kref_put(&vm->ref, gh_tlmm_free);
	module_put_and_kthread_exit(0);
}

/* Called under vm->lock before the first RPC can create a live parcel. */
static int gh_tlmm_start_worker(struct gh_tlmm_vm *vm)
{
	struct task_struct *task;

	if (vm->worker_running)
		return 0;
	if (!try_module_get(THIS_MODULE))
		return -ENODEV;
	kref_get(&vm->ref);
	vm->worker_running = true;
	task = kthread_run(gh_tlmm_recover, vm, "gh_tlmm_recover");
	if (IS_ERR(task)) {
		vm->worker_running = false;
		kref_put(&vm->ref, gh_tlmm_free);
		module_put(THIS_MODULE);
		return PTR_ERR(task);
	}
	return 0;
}

static int gh_tlmm_share(struct gh_tlmm_vm *vm,
			 struct gh_tlmm_parcel *parcel, gh_vmid_t peer, bool lend)
{
	struct gh_acl_desc *acl;
	int ret;

	if (!parcel->sgl)
		return 0;
	acl = kzalloc(struct_size(acl, acl_entries, lend ? 1 : 2), GFP_KERNEL);
	if (!acl)
		return -ENOMEM;
	acl->n_acl_entries = lend ? 1 : 2;
	acl->acl_entries[0].vmid = peer;
	acl->acl_entries[0].perms = lend ? GH_RM_ACL_R | GH_RM_ACL_W : GH_RM_ACL_R;
	if (!lend) {
		acl->acl_entries[1].vmid = vm->primary;
		acl->acl_entries[1].perms = GH_RM_ACL_R | GH_RM_ACL_W;
	}
	if (lend)
		ret = gh_rm_mem_lend(GH_RM_MEM_TYPE_IO, 0, GH_TLMM_MEM_LABEL,
				     acl, parcel->sgl, NULL, &parcel->handle);
	else
		ret = gh_rm_mem_share(GH_RM_MEM_TYPE_IO, 0, GH_TLMM_MEM_LABEL,
				      acl, parcel->sgl, NULL, &parcel->handle);
	if (!ret) {
		parcel->peer = peer;
		parcel->reclaim = false;
	}
	kfree(acl);
	return ret;
}

static int gh_tlmm_ready(struct gh_tlmm_vm *vm, gh_vmid_t peer)
{
	int ret;

	if (vm->detached || vm->provisioned || gh_tlmm_has_handles(vm))
		return 0;
	if (peer == vm->primary || peer == GH_VMID_INVAL)
		return -EINVAL;
	ret = gh_tlmm_start_worker(vm);
	if (ret)
		return ret;
	ret = gh_tlmm_share(vm, &vm->shared, peer, false);
	if (ret)
		return ret;
	ret = gh_tlmm_share(vm, &vm->lent, peer, true);
	if (ret) {
		vm->shared.reclaim = true;
		gh_tlmm_reclaim(vm, &vm->shared);
		gh_tlmm_wake(vm);
		return ret;
	}
	vm->provisioned = true;
	return 0;
}

static int gh_tlmm_notifier(struct notifier_block *nb, unsigned long action, void *data)
{
	struct gh_tlmm_vm *vm = container_of(nb, struct gh_tlmm_vm, notifier);
	struct gh_rm_notif_mem_released_payload *released = data;
	struct gh_rm_notif_vm_status_payload *status = data;
	struct gh_tlmm_parcel *parcel;
	gh_vmid_t peer;
	int ret = 0;

	if (!data || (action != GH_RM_NOTIF_VM_STATUS && action != GH_RM_NOTIF_MEM_RELEASED))
		return NOTIFY_DONE;
	mutex_lock(&vm->lock);
	if (action == GH_RM_NOTIF_MEM_RELEASED) {
		if (released->mem_info_tag != GH_MEM_NOTIFIER_TAG_TLMM || !released->mem_handle)
			goto out;
		if (released->mem_handle == vm->shared.handle)
			parcel = &vm->shared;
		else if (released->mem_handle == vm->lent.handle)
			parcel = &vm->lent;
		else
			goto out;
		if (released->participant_vmid != parcel->peer)
			goto out;
		parcel->reclaim = true;
		gh_tlmm_reclaim(vm, parcel);
		gh_tlmm_wake(vm);
	} else if (!vm->detached) {
		ret = gh_rm_get_vmid(vm->peer_name, &peer);
		if (ret || peer != status->vmid)
			goto out;
		if (status->vm_status == GH_RM_VM_STATUS_READY) {
			/* This must finish before lower-priority READY consumers start the VM. */
			ret = gh_tlmm_ready(vm, peer);
		} else if (status->vm_status == GH_RM_VM_STATUS_RESET) {
			vm->provisioned = false;
			vm->shared.reclaim = true;
			vm->lent.reclaim = true;
			gh_tlmm_wake(vm);
		}
	}
out:
	mutex_unlock(&vm->lock);
	if (ret)
		dev_err_ratelimited(vm->dev, "VM memory setup failed: %d\n", ret);
	return NOTIFY_DONE;
}

static bool gh_tlmm_overlap(const struct gh_sgl_entry *a, const struct gh_sgl_entry *b)
{
	return a->ipa_base < b->ipa_base + b->size && b->ipa_base < a->ipa_base + a->size;
}

static int gh_tlmm_gpio_resource(struct gh_tlmm_vm *vm, const char *property,
				 unsigned int index, struct resource *res)
{
	struct of_phandle_args args;
	struct platform_device *supplier;
	struct device_link *link;
	struct resource *region;
	int gpio, ret, i;

	ret = of_parse_phandle_with_args(vm->dev->of_node, property, "#gpio-cells", index, &args);
	if (ret)
		return ret;
	supplier = of_find_device_by_node(args.np);
	of_node_put(args.np);
	if (!supplier)
		return -EPROBE_DEFER;
	ret = -EPROBE_DEFER;
	if (!device_is_bound(&supplier->dev))
		goto out;
	link = device_link_add(vm->dev, &supplier->dev, DL_FLAG_AUTOREMOVE_CONSUMER);
	if (!link) {
		ret = -EINVAL;
		goto out;
	}
	gpio = of_get_named_gpio(vm->dev->of_node, property, index);
	if (gpio < 0) {
		ret = gpio;
		goto out;
	}
	ret = -EINVAL;
	if (!msm_gpio_get_pin_address(gpio, res) || res->end < res->start ||
	    !resource_size(res) || !IS_ALIGNED(res->start, SZ_4K) ||
	    !IS_ALIGNED(resource_size(res), SZ_4K) || res->end == (resource_size_t)-1)
		goto out;
	for (i = 0; (region = platform_get_resource(supplier, IORESOURCE_MEM, i)); i++) {
		if (res->start >= region->start && res->end <= region->end) {
			ret = 0;
			break;
		}
	}
out:
	put_device(&supplier->dev);
	return ret;
}

static int gh_tlmm_prepare(struct gh_tlmm_vm *vm, struct gh_tlmm_parcel *parcel,
			   const char *property)
{
	struct gh_sgl_desc *sgl;
	struct resource res;
	int count, i, j, ret;

	if (!of_find_property(vm->dev->of_node, property, NULL))
		return 0;
	count = of_count_phandle_with_args(vm->dev->of_node, property, "#gpio-cells");
	if (count <= 0 || count > U16_MAX)
		return count < 0 ? count : -EINVAL;
	sgl = kzalloc(struct_size(sgl, sgl_entries, count), GFP_KERNEL);
	if (!sgl)
		return -ENOMEM;
	parcel->sgl = sgl;
	sgl->n_sgl_entries = count;
	for (i = 0; i < count; i++) {
		ret = gh_tlmm_gpio_resource(vm, property, i, &res);
		if (ret)
			return ret;
		sgl->sgl_entries[i].ipa_base = res.start;
		sgl->sgl_entries[i].size = resource_size(&res);
		for (j = 0; j < i; j++)
			if (gh_tlmm_overlap(&sgl->sgl_entries[i], &sgl->sgl_entries[j]))
				return -EINVAL;
	}
	return 0;
}

static int gh_tlmm_parse(struct gh_tlmm_vm *vm)
{
	struct device_node *np = vm->dev->of_node;
	struct gh_sgl_desc *shared, *lent;
	u32 name = GH_TRUSTED_VM;
	int ret, i, j;

	vm->master = of_property_read_bool(np, "qcom,master");
	if (!vm->master) {
		ret = of_property_read_u32_index(np, "qcom,rm-mem-handle", 1, &vm->shared.handle);
		if (ret)
			return ret;
		return vm->shared.handle ? 0 : -EINVAL;
	}
	if (of_find_property(np, "peer-name", NULL)) {
		ret = of_property_read_u32(np, "peer-name", &name);
		if (ret)
			return ret;
	}
	if (name <= GH_PRIMARY_VM || name >= GH_VM_MAX)
		return -EINVAL;
	vm->peer_name = name;
	ret = gh_tlmm_prepare(vm, &vm->shared, "tlmm-vm-gpio-list");
	if (ret)
		return ret;
	ret = gh_tlmm_prepare(vm, &vm->lent, "tlmm-vm-gpio-lend-list");
	if (ret)
		return ret;
	shared = vm->shared.sgl;
	lent = vm->lent.sgl;
	if (!shared && !lent)
		return -EINVAL;
	if (shared && lent)
		for (i = 0; i < shared->n_sgl_entries; i++)
			for (j = 0; j < lent->n_sgl_entries; j++)
				if (gh_tlmm_overlap(&shared->sgl_entries[i], &lent->sgl_entries[j]))
					return -EINVAL;
	return 0;
}

static int gh_tlmm_probe(struct platform_device *pdev)
{
	struct gh_tlmm_vm *vm;
	int ret;

	vm = kzalloc(sizeof(*vm), GFP_KERNEL);
	if (!vm)
		return -ENOMEM;
	vm->dev = get_device(&pdev->dev);
	kref_init(&vm->ref);
	mutex_init(&vm->lock);
	init_waitqueue_head(&vm->wait);
	atomic_set(&vm->wake, 0);
	INIT_LIST_HEAD(&vm->entry);
	mutex_lock(&gh_tlmm_devices_lock);
	if (!list_empty(&gh_tlmm_devices)) {
		mutex_unlock(&gh_tlmm_devices_lock);
		ret = -EBUSY;
		goto fail;
	}
	list_add_tail(&vm->entry, &gh_tlmm_devices);
	mutex_unlock(&gh_tlmm_devices_lock);
	ret = gh_rm_get_vmid(GH_PRIMARY_VM, &vm->primary);
	if (ret)
		goto fail;
	if (!vm->primary || vm->primary == GH_VMID_INVAL) {
		ret = -EINVAL;
		goto fail;
	}
	ret = gh_tlmm_parse(vm);
	if (ret)
		goto fail;
	if (vm->master) {
		vm->notifier.notifier_call = gh_tlmm_notifier;
		vm->notifier.priority = INT_MAX;
		ret = gh_rm_register_notifier(&vm->notifier);
	} else {
		mutex_lock(&vm->lock);
		ret = gh_tlmm_start_worker(vm);
		mutex_unlock(&vm->lock);
	}
	if (ret)
		goto fail;
	platform_set_drvdata(pdev, vm);
	return 0;
fail:
	kref_put(&vm->ref, gh_tlmm_free);
	return dev_err_probe(&pdev->dev, ret, "cannot initialize TLMM VM memory\n");
}

static void gh_tlmm_remove(struct platform_device *pdev)
{
	struct gh_tlmm_vm *vm = platform_get_drvdata(pdev);
	bool worker;

	mutex_lock(&vm->lock);
	vm->detached = true;
	vm->shared.reclaim = true;
	vm->lent.reclaim = true;
	worker = vm->worker_running;
	gh_tlmm_wake(vm);
	mutex_unlock(&vm->lock);
	if (!worker && vm->master)
		gh_rm_unregister_notifier(&vm->notifier);
	/* An active worker keeps the notifier, device, parcels and module alive. */
	kref_put(&vm->ref, gh_tlmm_free);
}

static const struct of_device_id gh_tlmm_match[] = {
	{ .compatible = "qcom,tlmm-vm-mem-access" },
	{ }
};
MODULE_DEVICE_TABLE(of, gh_tlmm_match);

static struct platform_driver gh_tlmm_driver = {
	.probe = gh_tlmm_probe,
	.remove = gh_tlmm_remove,
	.driver = {
		.name = "gh_tlmm_vm_mem_access",
		.of_match_table = gh_tlmm_match,
	},
};
module_platform_driver(gh_tlmm_driver);

MODULE_DESCRIPTION("Qualcomm TLMM Gunyah memory sharing and lending");
MODULE_LICENSE("GPL v2");

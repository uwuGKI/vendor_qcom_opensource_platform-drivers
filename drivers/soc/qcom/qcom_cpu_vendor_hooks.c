// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2021 Qualcomm Innovation Center, Inc. All rights reserved.
 * Copyright (c) 2024 Qualcomm Innovation Center, Inc. All rights reserved.
 */

#define pr_fmt(fmt) "VendorHooks: " fmt

#include <linux/init.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/kdebug.h>
#include <linux/kprobes.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/resource.h>
#include <linux/spinlock.h>
#include <linux/atomic.h>
#include <linux/sched/debug.h>
#include <linux/suspend.h>
#include <linux/syscore_ops.h>
#include <linux/uaccess.h>

#include <asm/insn.h>
#include <asm/memory.h>
#include <asm/pointer_auth.h>
#include <soc/qcom/watchdog.h>

#include <trace/hooks/debug.h>
#include <trace/hooks/printk.h>
#include <trace/hooks/timer.h>

extern u64 kimage_vaddr;

static DEFINE_PER_CPU(struct pt_regs, regs_before_stop);
static DEFINE_RAW_SPINLOCK(stop_lock);
static atomic_t hooks_active = ATOMIC_INIT(0);

static void printk_hotplug(void *unused, int *flag)
{
	*flag = 1;
}

static void trace_ipi_stop(void *unused, struct pt_regs *regs)
{
	unsigned int cpu = smp_processor_id();
	unsigned long flags;

	if (!regs)
		return;
	per_cpu(regs_before_stop, cpu) = *regs;
	raw_spin_lock_irqsave(&stop_lock, flags);
	pr_crit("CPU%u: stopping\n", cpu);
	show_regs(regs);
	raw_spin_unlock_irqrestore(&stop_lock, flags);
}

static void timer_recalc_index(void *unused,
			unsigned int lvl, unsigned long *expires)
{
	*expires -= 1;
}

static void dump_instr(const char *name, unsigned long address)
{
	char instructions[64], *next = instructions;
	__le32 instruction;
	int index, ret;

	for (index = -4; index <= 0; index++) {
		ret = copy_from_kernel_nofault(&instruction,
				(void *)(address + index * AARCH64_INSN_SIZE),
				sizeof(instruction));
		if (ret) {
			scnprintf(next, sizeof(instructions) - (next - instructions),
				  "bad value");
			break;
		}
		next += scnprintf(next, sizeof(instructions) - (next - instructions),
				  index ? "%08x " : "(%08x)",
				  le32_to_cpu(instruction));
	}
	pr_emerg("%s Code: %s\n", name, instructions);
}

static int cpu_fault_notify(struct notifier_block *nb, unsigned long action, void *data)
{
	struct die_args *args = data;
	struct pt_regs *regs;
	int index;

	if (action != DIE_OOPS || !args || !args->regs || !args->str)
		return NOTIFY_DONE;
	regs = args->regs;
	if (user_mode(regs) ||
	    (strcmp(args->str, "Oops - Undefined instruction") &&
	     strcmp(args->str, "Oops - FPAC")))
		return NOTIFY_DONE;

	dump_instr("PC", regs->pc);
	dump_instr("LR", ptrauth_strip_kernel_insn_pac(regs->regs[30]));
	pr_emerg("ESR: %016lx pc: %016llx lr: %016llx sp: %016llx\n",
		 args->err, regs->pc, regs->regs[30], regs->sp);
	for (index = 0; index < 30; index += 2)
		pr_emerg("x%-2d: %016llx x%-2d: %016llx\n", index, regs->regs[index],
			 index + 1, regs->regs[index + 1]);
	return NOTIFY_DONE;
}

static struct notifier_block cpu_fault_notifier = {
	.notifier_call = cpu_fault_notify,
};

#if IS_ENABLED(CONFIG_DEBUG_SPINLOCK) && \
	(IS_ENABLED(CONFIG_DEBUG_SPINLOCK_BITE_ON_BUG) || IS_ENABLED(CONFIG_DEBUG_SPINLOCK_PANIC_ON_BUG))
static int entry_spin_bug(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	raw_spinlock_t *lock = (raw_spinlock_t *)regs->regs[0];
	const char *msg = (const char *)regs->regs[1];
	struct task_struct *owner = READ_ONCE(lock->owner);

	if (!debug_locks_off())
		return 0;

	/* Dup of spin_bug in kernel/locking/spinlock_debug.c */
	if (owner == SPINLOCK_OWNER_INIT)
		owner = NULL;
	printk(KERN_EMERG "BUG: spinlock %s on CPU#%d, %s/%d\n",
		msg, raw_smp_processor_id(),
		current->comm, task_pid_nr(current));
	printk(KERN_EMERG " lock: %pS, .magic: %08x, .owner: %s/%d, "
			".owner_cpu: %d\n",
		lock, READ_ONCE(lock->magic),
		owner ? owner->comm : "<none>",
		owner ? task_pid_nr(owner) : -1,
		READ_ONCE(lock->owner_cpu));

#if IS_ENABLED(CONFIG_DEBUG_SPINLOCK_BITE_ON_BUG)
	qcom_wdt_trigger_bite();
#elif IS_ENABLED(CONFIG_DEBUG_SPINLOCK_PANIC_ON_BUG)
	BUG();
#else
# error "Neither CONFIG_DEBUG_SPINLOCK_BITE_ON_BUG nor CONFIG_DEBUG_SPINLOCK_PANIC_ON_BUG is enabled yet trying to enable spin_bug hook"
#endif
	return 0;
}

struct kretprobe spin_bug_probe = {
	.entry_handler = entry_spin_bug,
	.maxactive = 1,
	.kp.symbol_name = "spin_bug",
};

static bool spin_bug_probe_registered;

static void register_spinlock_bug_hook(struct platform_device *pdev)
{
	int ret;

	ret = register_kretprobe(&spin_bug_probe);
	if (ret) {
		dev_err(&pdev->dev, "Failed to register spin_bug_probe: %x\n", ret);
		return;
	}
	spin_bug_probe_registered = true;
}

static void unregister_spinlock_bug_hook(void)
{
	if (!spin_bug_probe_registered)
		return;
	unregister_kretprobe(&spin_bug_probe);
	spin_bug_probe_registered = false;
}
#else
static inline void register_spinlock_bug_hook(struct platform_device *pdev) { }
static inline void unregister_spinlock_bug_hook(void) { }
#endif

#ifdef CONFIG_RANDOMIZE_BASE
static void __iomem *kaslr_offset_mem;

static void map_kaslr_offset(void)
{
	struct device_node *node;
	struct resource resource;

	node = of_find_compatible_node(NULL, NULL,
				      "qcom,msm-imem-kaslr_offset");
	if (!node)
		return;
	if (of_address_to_resource(node, 0, &resource) ||
	    resource_size(&resource) < 3 * sizeof(u32)) {
		of_node_put(node);
		pr_err("KASLR offset region is missing or too small\n");
		return;
	}
	kaslr_offset_mem = of_iomap(node, 0);
	of_node_put(node);
	if (!kaslr_offset_mem)
		pr_err("Unable to map KASLR offset region\n");
}

static void store_kaslr_offset(void)
{
	u64 offset = kimage_vaddr - KIMAGE_VADDR;

	if (!kaslr_offset_mem)
		return;
	writel(0xdead4ead, kaslr_offset_mem);
	writel(lower_32_bits(offset), kaslr_offset_mem + sizeof(u32));
	writel(upper_32_bits(offset), kaslr_offset_mem + 2 * sizeof(u32));
}

static void unmap_kaslr_offset(void)
{
	if (!kaslr_offset_mem)
		return;
	iounmap(kaslr_offset_mem);
	kaslr_offset_mem = NULL;
}
#else
static void map_kaslr_offset(void) {}
static void store_kaslr_offset(void) {}
static void unmap_kaslr_offset(void) {}
#endif /* CONFIG_RANDOMIZE_BASE */

#ifdef CONFIG_HIBERNATION
static struct syscore_ops kaslr_offset_restore_syscore_ops = {
	.resume = store_kaslr_offset,
};
#endif /* CONFIG_HIBERNATION */

static int cpu_vendor_hooks_driver_probe(struct platform_device *pdev)
{
#ifdef CONFIG_HIBERNATION
	unsigned int sleep_flags;
#endif
	int ret;

	if (atomic_cmpxchg(&hooks_active, 0, 1))
		return -EBUSY;
	map_kaslr_offset();
	store_kaslr_offset();
#ifdef CONFIG_HIBERNATION
	sleep_flags = lock_system_sleep();
	register_syscore_ops(&kaslr_offset_restore_syscore_ops);
	unlock_system_sleep(sleep_flags);
#endif

	ret = register_trace_android_vh_ipi_stop(trace_ipi_stop, NULL);
	if (ret) {
		dev_err(&pdev->dev, "Failed to register android_vh_ipi_stop hook\n");
		goto unregister_syscore;
	}

	ret = register_trace_android_vh_printk_hotplug(printk_hotplug, NULL);
	if (ret) {
		dev_err(&pdev->dev, "Failed to android_vh_printk_hotplug hook\n");
		goto unregister_ipi_stop;
	}

	ret = register_trace_android_vh_timer_calc_index(timer_recalc_index, NULL);
	if (ret) {
		dev_err(&pdev->dev, "Failed to android_vh_timer_calc_index hook\n");
		goto unregister_printk_hotplug;
	}
	ret = register_die_notifier(&cpu_fault_notifier);
	if (ret)
		goto unregister_timer;

	register_spinlock_bug_hook(pdev);
	return 0;

unregister_timer:
	unregister_trace_android_vh_timer_calc_index(timer_recalc_index, NULL);
unregister_printk_hotplug:
	unregister_trace_android_vh_printk_hotplug(printk_hotplug, NULL);
unregister_ipi_stop:
	unregister_trace_android_vh_ipi_stop(trace_ipi_stop, NULL);
unregister_syscore:
#ifdef CONFIG_HIBERNATION
	sleep_flags = lock_system_sleep();
	unregister_syscore_ops(&kaslr_offset_restore_syscore_ops);
	unlock_system_sleep(sleep_flags);
#endif
	unmap_kaslr_offset();
	tracepoint_synchronize_unregister();
	atomic_set(&hooks_active, 0);
	return ret;
}

static void cpu_vendor_hooks_driver_remove(struct platform_device *pdev)
{
#ifdef CONFIG_HIBERNATION
	unsigned int sleep_flags;
#endif

	/* Reset all initialized global variables and unregister callbacks. */
	unregister_trace_android_vh_ipi_stop(trace_ipi_stop, NULL);
	unregister_trace_android_vh_printk_hotplug(printk_hotplug, NULL);
	unregister_trace_android_vh_timer_calc_index(timer_recalc_index, NULL);
	unregister_die_notifier(&cpu_fault_notifier);
#ifdef CONFIG_HIBERNATION
	sleep_flags = lock_system_sleep();
	unregister_syscore_ops(&kaslr_offset_restore_syscore_ops);
	unlock_system_sleep(sleep_flags);
#endif
	unmap_kaslr_offset();
	unregister_spinlock_bug_hook();
	tracepoint_synchronize_unregister();
	atomic_set(&hooks_active, 0);
}

static const struct of_device_id cpu_vendor_hooks_of_match[] = {
	{ .compatible = "qcom,cpu-vendor-hooks" },
	{ }
};
MODULE_DEVICE_TABLE(of, cpu_vendor_hooks_of_match);

static struct platform_driver cpu_vendor_hooks_driver = {
	.driver = {
		.name = "qcom-cpu-vendor-hooks",
		.of_match_table = cpu_vendor_hooks_of_match,
	},
	.probe = cpu_vendor_hooks_driver_probe,
	.remove = cpu_vendor_hooks_driver_remove,
};

module_platform_driver(cpu_vendor_hooks_driver);

MODULE_DESCRIPTION("QCOM CPU Vendor Hooks Driver");
MODULE_LICENSE("GPL v2");

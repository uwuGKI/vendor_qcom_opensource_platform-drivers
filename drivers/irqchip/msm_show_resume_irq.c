// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2011, 2014-2016, 2018, 2020-2021, The Linux Foundation. All rights reserved.
 * Copyright (c) 2022 Qualcomm Innovation Center, Inc. All rights reserved.
 */

#include <linux/cpu.h>
#include <linux/cpuidle.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/irq.h>
#include <linux/irqchip/arm-gic-v3.h>
#include <linux/irqdesc.h>
#include <linux/irqdomain.h>
#include <linux/module.h>
#include <linux/of_address.h>
#include <linux/rcupdate.h>
#include <linux/syscore_ops.h>
#include <linux/suspend.h>
#include <trace/hooks/cpuidle_psci.h>

static int msm_show_resume_irq_mask;
module_param_named(debug_mask, msm_show_resume_irq_mask, int, 0664);
MODULE_PARM_DESC(debug_mask, "Print enabled pending GIC SPI sources at resume");

static void __iomem *gic_distributor;
static struct irq_domain *gic_domain;
static unsigned int gic_lines;
static atomic_t cpus_in_s2idle = ATOMIC_INIT(0);

static void msm_show_resume_irqs(void)
{
	struct irq_desc *desc;
	unsigned long flags;
	unsigned int word, bit, hwirq, irq;
	u32 pending;
	char name[80];

	if (!READ_ONCE(msm_show_resume_irq_mask))
		return;
	/* The native GIC driver retains ownership of all interrupt state. */
	for (word = 1; word * 32 < gic_lines; word++) {
		pending = readl_relaxed(gic_distributor + GICD_ISPENDR + word * 4) &
			  readl_relaxed(gic_distributor + GICD_ISENABLER + word * 4);
		while (pending) {
			bit = __ffs(pending);
			pending &= ~BIT(bit);
			hwirq = word * 32 + bit;
			if (hwirq >= gic_lines)
				break;
			rcu_read_lock();
			irq = irq_find_mapping(gic_domain, hwirq);
			desc = irq ? irq_to_desc(irq) : NULL;
			strscpy(name, "stray irq", sizeof(name));
			if (desc) {
				raw_spin_lock_irqsave(&desc->lock, flags);
				strscpy(name, desc->action && desc->action->name ?
					desc->action->name : "null", sizeof(name));
				raw_spin_unlock_irqrestore(&desc->lock, flags);
			}
			rcu_read_unlock();
			pr_warn("%s: IRQ %u HWIRQ %u triggered %s\n", __func__, irq, hwirq, name);
		}
	}
}

static void gic_s2idle_enter(void *unused, struct cpuidle_device *device, bool s2idle)
{
	if (s2idle)
		atomic_inc(&cpus_in_s2idle);
}

static void gic_s2idle_exit(void *unused, struct cpuidle_device *device, bool s2idle)
{
	if (s2idle && atomic_fetch_dec(&cpus_in_s2idle) == num_online_cpus())
		msm_show_resume_irqs();
}

static struct syscore_ops resume_irq_syscore_ops = {
	.resume = msm_show_resume_irqs,
};

static int __init msm_show_resume_irq_init(void)
{
	struct device_node *node;
	struct resource resource;
	unsigned int sleep_flags;
	int ret;

	node = of_find_compatible_node(NULL, NULL, "arm,gic-v3");
	if (!node)
		return -ENODEV;
	gic_domain = irq_find_host(node);
	ret = of_address_to_resource(node, 0, &resource);
	if (!ret && gic_domain)
		gic_distributor = of_iomap(node, 0);
	of_node_put(node);
	if (ret)
		return ret;
	if (!gic_domain)
		return -EPROBE_DEFER;
	if (!gic_distributor)
		return -ENOMEM;
	if (resource_size(&resource) < GICD_ISPENDR + 32 * sizeof(u32)) {
		ret = -EINVAL;
		goto unmap;
	}
	gic_lines = min(GICD_TYPER_SPIS(readl_relaxed(gic_distributor + GICD_TYPER)), 1020U);
	ret = register_trace_prio_android_vh_cpuidle_psci_enter(gic_s2idle_enter, NULL, INT_MAX);
	if (ret)
		goto unmap;
	ret = register_trace_prio_android_vh_cpuidle_psci_exit(gic_s2idle_exit, NULL, INT_MAX);
	if (ret) {
		unregister_trace_android_vh_cpuidle_psci_enter(gic_s2idle_enter, NULL);
		tracepoint_synchronize_unregister();
		goto unmap;
	}
	sleep_flags = lock_system_sleep();
	register_syscore_ops(&resume_irq_syscore_ops);
	unlock_system_sleep(sleep_flags);
	return 0;
unmap:
	iounmap(gic_distributor);
	gic_distributor = NULL;
	return ret;
}

static void __exit msm_show_resume_irq_exit(void)
{
	unsigned int sleep_flags = lock_system_sleep();

	unregister_syscore_ops(&resume_irq_syscore_ops);
	unlock_system_sleep(sleep_flags);
	unregister_trace_android_vh_cpuidle_psci_enter(gic_s2idle_enter, NULL);
	unregister_trace_android_vh_cpuidle_psci_exit(gic_s2idle_exit, NULL);
	tracepoint_synchronize_unregister();
	iounmap(gic_distributor);
}
module_init(msm_show_resume_irq_init);
module_exit(msm_show_resume_irq_exit);

MODULE_DESCRIPTION("Qualcomm Technologies, Inc. IRQ Logging driver");
MODULE_LICENSE("GPL v2");

// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2020-2021, The Linux Foundation. All rights reserved.
 * Copyright (c) 2021-2024 Qualcomm Innovation Center, Inc. All rights reserved.
 * SEA policy adapted from arch/arm64/mm/fault.c, Copyright (C) 2012 ARM Ltd.
 */

#include <linux/gfp.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/tracepoint.h>
#include <asm/esr.h>
#include <asm/ptrace.h>
#include <trace/hooks/fault.h>
#include <trace/hooks/mm.h>
#include <trace/hooks/vmscan.h>

static unsigned int kswapd_threads;

static int param_set_kswapd_threads(const char *value, const struct kernel_param *param)
{
	unsigned int threads;
	int ret;

	ret = kstrtouint(value, 0, &threads);
	if (ret)
		return ret;
	if (threads > 1)
		return -EOPNOTSUPP;
	WRITE_ONCE(kswapd_threads, threads);
	return 0;
}

static const struct kernel_param_ops kswapd_threads_ops = {
	.set = param_set_kswapd_threads,
	.get = param_get_uint,
};
module_param_cb(kswapd_threads, &kswapd_threads_ops, &kswapd_threads, 0644);
MODULE_PARM_DESC(kswapd_threads, "0 or 1 retains the native per-node kswapd");

static void can_fixup_sea(void *unused, unsigned long addr, unsigned long esr,
			  struct pt_regs *regs, bool *can_fixup)
{
	*can_fixup = !user_mode(regs) && ESR_ELx_EC(esr) != ESR_ELx_EC_IABT_CUR;
}

static void readahead_set(void *unused, gfp_t *flags)
{
	if (*flags & __GFP_MOVABLE) {
		*flags |= __GFP_CMA;
		*flags &= ~__GFP_HIGHMEM;
	}
}

static void gfp_zone_set(void *unused, gfp_t *flags)
{
	if (!IS_ENABLED(CONFIG_HIGHMEM) &&
	    (*flags & __GFP_MOVABLE) && !(*flags & __GFP_CMA))
		*flags &= ~__GFP_HIGHMEM;
}

static void balance_reclaim(void *unused, bool *balance_anon_file_reclaim)
{
	*balance_anon_file_reclaim = true;
}

static int __init init_mem_hooks(void)
{
	int ret;

	ret = register_trace_android_vh_try_fixup_sea(can_fixup_sea, NULL);
	if (ret)
		return ret;
	ret = register_trace_android_rvh_set_readahead_gfp_mask(readahead_set, NULL);
	if (ret)
		return ret > 0 ? -ret : ret;
	ret = register_trace_android_rvh_set_gfp_zone_flags(gfp_zone_set, NULL);
	if (ret)
		return ret > 0 ? -ret : ret;
	ret = register_trace_android_rvh_set_balance_anon_file_reclaim(balance_reclaim, NULL);
	return ret > 0 ? -ret : ret;
}

/* Restricted vendor hooks cannot be unregistered; module stays resident. */
module_init(init_mem_hooks);
MODULE_DESCRIPTION("Qualcomm memory allocation, reclaim and SEA trace policies");
MODULE_LICENSE("GPL v2");

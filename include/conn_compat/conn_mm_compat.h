/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _ASTON_CONN_MM_COMPAT_H_
#define _ASTON_CONN_MM_COMPAT_H_

#ifdef __KERNEL__
#include <linux/version.h>
#include <linux/types.h>
#include <linux/timer.h>
#include <linux/random.h>

/* Additional 6.18 API shims for connectivity, multimedia, audio & SoC drivers */
#ifndef destroy_timer_on_stack
#define destroy_timer_on_stack(t) timer_destroy_on_stack(t)
#endif

#ifndef prandom_u32
#define prandom_u32() get_random_u32()
#endif

#ifndef prandom_u32_max
#define prandom_u32_max(ep_ro) get_random_u32_below(ep_ro)
#endif

#ifndef PIN_CONFIG_OUTPUT
#define PIN_CONFIG_OUTPUT PIN_CONFIG_LEVEL
#endif

#ifndef DMA_ATTR_SYS_CACHE_ONLY
#define DMA_ATTR_SYS_CACHE_ONLY 0UL
#endif

#ifndef DMA_ATTR_IOMMU_USE_UPSTREAM_HINT
#define DMA_ATTR_IOMMU_USE_UPSTREAM_HINT 0UL
#endif

#ifndef netif_rx_ni
#define netif_rx_ni netif_rx
#endif

#ifndef create_singlethread_power_efficient_workqueue
#define create_singlethread_power_efficient_workqueue(name) \
	alloc_ordered_workqueue("%s", __WQ_LEGACY | WQ_MEM_RECLAIM, (name))
#endif

#ifndef u64_stats_fetch_begin_irq
#define u64_stats_fetch_begin_irq u64_stats_fetch_begin
#endif

#ifndef u64_stats_fetch_retry_irq
#define u64_stats_fetch_retry_irq u64_stats_fetch_retry
#endif

#ifndef random_ether_addr
#define random_ether_addr(addr) eth_random_addr(addr)
#endif

/* Module _MODULE macros so IS_ENABLED() resolves exported symbols across our tree */
#ifndef CONFIG_QCOM_RPROC_COMMON_MODULE
#define CONFIG_QCOM_RPROC_COMMON_MODULE 1
#endif
#ifndef CONFIG_PCI_MSM_MODULE
#define CONFIG_PCI_MSM_MODULE 1
#endif
#ifndef CONFIG_MHI_BUS_MODULE
#define CONFIG_MHI_BUS_MODULE 1
#endif
#ifndef CONFIG_MHI_BUS_MISC
#define CONFIG_MHI_BUS_MISC 1
#endif
#ifndef CONFIG_EP_PCIE_MODULE
#define CONFIG_EP_PCIE_MODULE 1
#endif
#ifndef CONFIG_MSM_MHI_DEV_MODULE
#define CONFIG_MSM_MHI_DEV_MODULE 1
#endif
#ifndef CONFIG_MSM_MHI_NET_DEV_MODULE
#define CONFIG_MSM_MHI_NET_DEV_MODULE 1
#endif
#ifndef CONFIG_QCOM_ESOC_MODULE
#define CONFIG_QCOM_ESOC_MODULE 1
#endif
#ifndef CONFIG_INPUT_QPNP_POWER_ON_MODULE
#define CONFIG_INPUT_QPNP_POWER_ON_MODULE 1
#endif
#ifndef CONFIG_IPA3_MODULE
#define CONFIG_IPA3_MODULE 1
#endif
#ifndef CONFIG_QCOM_SYSMON_MODULE
#define CONFIG_QCOM_SYSMON_MODULE 1
#endif
#ifndef CONFIG_QCOM_MDT_LOADER_MODULE
#define CONFIG_QCOM_MDT_LOADER_MODULE 1
#endif
#ifndef CONFIG_QCOM_SOCINFO_MODULE
#define CONFIG_QCOM_SOCINFO_MODULE 1
#endif
#ifndef CONFIG_QCOM_SMEM_MODULE
#define CONFIG_QCOM_SMEM_MODULE 1
#endif
#ifndef CONFIG_QCOM_RPMH_MODULE
#define CONFIG_QCOM_RPMH_MODULE 1
#endif
#ifndef CONFIG_QCOM_COMMAND_DB_MODULE
#define CONFIG_QCOM_COMMAND_DB_MODULE 1
#endif
#ifndef CONFIG_MSM_MMRM_MODULE
#define CONFIG_MSM_MMRM_MODULE 1
#endif
#ifndef CONFIG_QCOM_FSA4480_I2C_MODULE
#define CONFIG_QCOM_FSA4480_I2C_MODULE 1
#endif
#ifndef CONFIG_QCOM_WCD_USBSS_I2C_MODULE
#define CONFIG_QCOM_WCD_USBSS_I2C_MODULE 1
#endif
#ifndef CONFIG_MSM_EXT_DISPLAY_MODULE
#define CONFIG_MSM_EXT_DISPLAY_MODULE 1
#endif

#endif /* __KERNEL__ */
#endif /* _ASTON_CONN_MM_COMPAT_H_ */

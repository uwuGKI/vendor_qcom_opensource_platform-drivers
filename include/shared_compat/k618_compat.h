/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _ASTON_K618_COMPAT_H_
#define _ASTON_K618_COMPAT_H_

#ifdef __KERNEL__

#include <linux/version.h>
#include <linux/types.h>
#include <linux/compiler.h>
#include <linux/string.h>
#include <linux/fs.h>
#include <linux/idr.h>
#include <linux/timer.h>
#include <linux/of.h>
#include <linux/of_gpio.h>
#include <linux/device/class.h>
#include <linux/eventfd.h>

/* 8. Legacy <linux/of_gpio.h> helpers removed in 6.9+ */
#ifndef OF_GPIO_ACTIVE_LOW
enum of_gpio_flags {
	OF_GPIO_ACTIVE_LOW = 0x1,
	OF_GPIO_SINGLE_ENDED = 0x2,
	OF_GPIO_OPEN_DRAIN = 0x4,
	OF_GPIO_TRANSITORY = 0x8,
	OF_GPIO_PULL_UP = 0x10,
	OF_GPIO_PULL_DOWN = 0x20,
	OF_GPIO_PULL_DISABLE = 0x40,
};

static inline int of_get_named_gpio_flags(const struct device_node *np,
					  const char *list_name, int index,
					  enum of_gpio_flags *flags)
{
	int gpio = of_get_named_gpio(np, list_name, index);

	if (flags) {
		struct of_phandle_args gpiospec;

		*flags = 0;
		if (gpio >= 0 &&
		    !of_parse_phandle_with_args(np, list_name, "#gpio-cells",
						index, &gpiospec)) {
			if (gpiospec.args_count >= 2)
				*flags = (enum of_gpio_flags)gpiospec.args[1];
			of_node_put(gpiospec.np);
		}
	}
	return gpio;
}

#endif /* OF_GPIO_ACTIVE_LOW */

#ifndef CONFIG_QCOM_WDT_CORE_MODULE
#define CONFIG_QCOM_WDT_CORE_MODULE 1
#endif
#ifndef CONFIG_GH_VIRT_WATCHDOG_MODULE
#define CONFIG_GH_VIRT_WATCHDOG_MODULE 1
#endif
#ifndef CONFIG_QCOM_DEBUG_SYMBOL_MODULE
#define CONFIG_QCOM_DEBUG_SYMBOL_MODULE 1
#endif
extern unsigned long debug_symbol_lookup_name(const char *name);
#ifndef DEBUG_SYMBOL_LOOKUP
#define DEBUG_SYMBOL_LOOKUP(name) ((void *)debug_symbol_lookup_name(#name))
#endif

/* 11. Shared Foundation CONFIG_*_MODULE=1 so IS_ENABLED() resolves extern symbols everywhere */
#ifndef CONFIG_QCOM_PANEL_EVENT_NOTIFIER_MODULE
#define CONFIG_QCOM_PANEL_EVENT_NOTIFIER_MODULE 1
#endif
#ifndef CONFIG_QCOM_MINIDUMP_MODULE
#define CONFIG_QCOM_MINIDUMP_MODULE 1
#endif
#ifndef CONFIG_QCOM_VA_MINIDUMP_MODULE
#define CONFIG_QCOM_VA_MINIDUMP_MODULE 1
#endif
#ifndef CONFIG_QTI_THERMAL_MINIDUMP_MODULE
#define CONFIG_QTI_THERMAL_MINIDUMP_MODULE 1
#endif
#ifndef CONFIG_QCOM_MEMORY_DUMP_V2_MODULE
#define CONFIG_QCOM_MEMORY_DUMP_V2_MODULE 1
#endif
#ifndef CONFIG_QCOM_RAMDUMP_MODULE
#define CONFIG_QCOM_RAMDUMP_MODULE 1
#endif
#ifndef CONFIG_QCOM_IOMMU_UTIL_MODULE
#define CONFIG_QCOM_IOMMU_UTIL_MODULE 1
#endif
#ifndef CONFIG_QTI_IOMMU_SUPPORT_MODULE
#define CONFIG_QTI_IOMMU_SUPPORT_MODULE 1
#endif
#ifndef CONFIG_QCOM_LAZY_MAPPING_MODULE
#define CONFIG_QCOM_LAZY_MAPPING_MODULE 1
#endif
#ifndef CONFIG_QCOM_SECURE_BUFFER_MODULE
#define CONFIG_QCOM_SECURE_BUFFER_MODULE 1
#endif
#ifndef CONFIG_GH_ARM64_DRV_MODULE
#define CONFIG_GH_ARM64_DRV_MODULE 1
#endif
#ifndef CONFIG_GH_DBL_MODULE
#define CONFIG_GH_DBL_MODULE 1
#endif
#ifndef CONFIG_GH_MSGQ_MODULE
#define CONFIG_GH_MSGQ_MODULE 1
#endif
#ifndef CONFIG_GH_RM_DRV_MODULE
#define CONFIG_GH_RM_DRV_MODULE 1
#endif
#ifndef CONFIG_GH_IRQ_LEND_MODULE
#define CONFIG_GH_IRQ_LEND_MODULE 1
#endif
#ifndef CONFIG_GH_MEM_NOTIFIER_MODULE
#define CONFIG_GH_MEM_NOTIFIER_MODULE 1
#endif
#ifndef CONFIG_QCOM_MEM_BUF_MODULE
#define CONFIG_QCOM_MEM_BUF_MODULE 1
#endif
#ifndef CONFIG_QCOM_MEM_BUF_DEV_MODULE
#define CONFIG_QCOM_MEM_BUF_DEV_MODULE 1
#endif
#ifndef CONFIG_QCOM_MEM_BUF_MSGQ_MODULE
#define CONFIG_QCOM_MEM_BUF_MSGQ_MODULE 1
#endif
#ifndef CONFIG_QCOM_DCVS_MODULE
#define CONFIG_QCOM_DCVS_MODULE 1
#endif
#ifndef CONFIG_QCOM_DCVS_FP_MODULE
#define CONFIG_QCOM_DCVS_FP_MODULE 1
#endif
#ifndef CONFIG_QCOM_BWMON_MODULE
#define CONFIG_QCOM_BWMON_MODULE 1
#endif
#ifndef CONFIG_QCOM_PMU_LIB_MODULE
#define CONFIG_QCOM_PMU_LIB_MODULE 1
#endif
#ifndef CONFIG_QCOM_LLCC_PMU_MODULE
#define CONFIG_QCOM_LLCC_PMU_MODULE 1
#endif
#ifndef CONFIG_MSM_PERFORMANCE_MODULE
#define CONFIG_MSM_PERFORMANCE_MODULE 1
#endif
#ifndef CONFIG_QTI_PLH_SCMI_CLIENT_MODULE
#define CONFIG_QTI_PLH_SCMI_CLIENT_MODULE 1
#endif
#ifndef CONFIG_OPLUS_FEATURE_OPROJECT_MODULE
#define CONFIG_OPLUS_FEATURE_OPROJECT_MODULE 1
#endif
#ifndef CONFIG_OPLUS_FEATURE_PROJECTINFO_MODULE
#define CONFIG_OPLUS_FEATURE_PROJECTINFO_MODULE 1
#endif
#ifndef CONFIG_OPLUS_FEATURE_FEEDBACK_MODULE
#define CONFIG_OPLUS_FEATURE_FEEDBACK_MODULE 1
#endif
#ifndef CONFIG_OPLUS_FEATURE_OLC_MODULE
#define CONFIG_OPLUS_FEATURE_OLC_MODULE 1
#endif
#ifndef CONFIG_TOUCHPANEL_NOTIFY_MODULE
#define CONFIG_TOUCHPANEL_NOTIFY_MODULE 1
#endif

struct tcs_cmd;
extern int rpmh_init_fast_path(const struct device *dev, struct tcs_cmd *msg, int n);
extern int rpmh_update_fast_path(const struct device *dev, struct tcs_cmd *msg, int n, u32 update_mask);

#endif /* __KERNEL__ */
#endif /* _ASTON_K618_COMPAT_H_ */

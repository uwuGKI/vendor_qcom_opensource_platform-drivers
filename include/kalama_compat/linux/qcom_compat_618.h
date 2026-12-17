/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _QCOM_COMPAT_618_H_
#define _QCOM_COMPAT_618_H_

#include <linux/timer.h>
#include <linux/string.h>
#include <linux/proc_fs.h>
#include <linux/vmalloc.h>
#include <linux/of_gpio.h>
#include <linux/of_device.h>
#include <linux/random.h>
#include <linux/pinctrl/consumer.h>

enum of_gpio_flags {
	OF_GPIO_ACTIVE_LOW = 0x1,
};

static inline int of_get_named_gpio_flags(const struct device_node *np,
					  const char *list_name, int index,
					  enum of_gpio_flags *flags)
{
	struct of_phandle_args gpiospec;

	if (flags) {
		*flags = 0;
		if (np && list_name &&
		    of_parse_phandle_with_args(np, list_name, "#gpio-cells",
					       index, &gpiospec) == 0) {
			if (gpiospec.args_count >= 2)
				*flags = (enum of_gpio_flags)gpiospec.args[1];
			of_node_put(gpiospec.np);
		}
	}
	return of_get_named_gpio(np, list_name, index);
}

#endif /* _QCOM_COMPAT_618_H_ */

/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _OPLUS_PERIPHERALS_EXTRA_COMPAT_H_
#define _OPLUS_PERIPHERALS_EXTRA_COMPAT_H_

#ifdef __KERNEL__
#include <linux/blkdev.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/gpio.h>

#ifndef GPIOF_DIR_OUT
#define GPIOF_DIR_OUT	(0 << 0)
#define GPIOF_DIR_IN	(1 << 0)
#endif

#ifndef FMODE_EXCL
#define FMODE_EXCL	0
#endif

static inline void devm_gpio_free(struct device *dev, unsigned int gpio)
{
	(void)dev;
	(void)gpio;
}

/* Block-device users own native struct file handles. */

static inline dev_t __k618_name_to_dev_t(const char *name)
{
	dev_t dev = 0;

	if (!strncmp(name, "PARTLABEL=", 10)) {
		char path[96];

		snprintf(path, sizeof(path), "/dev/block/by-name/%s", name + 10);
		if (!lookup_bdev(path, &dev))
			return dev;
	}
	if (!lookup_bdev(name, &dev))
		return dev;
	return 0;
}
#define name_to_dev_t(name) __k618_name_to_dev_t(name)

/* Legacy struct gpio array helpers removed in 6.x */
struct gpio {
	unsigned	gpio;
	unsigned long	flags;
	const char	*label;
};

static inline int gpio_request_array(const struct gpio *array, size_t num)
{
	size_t i;
	int err;

	for (i = 0; i < num; i++, array++) {
		err = gpio_request_one(array->gpio, array->flags, array->label);
		if (err)
			goto err_free;
	}
	return 0;

err_free:
	while (i--)
		gpio_free((--array)->gpio);
	return err;
}

static inline void gpio_free_array(const struct gpio *array, size_t num)
{
	while (num--)
		gpio_free((array++)->gpio);
}

#endif /* __KERNEL__ */
#endif /* _OPLUS_PERIPHERALS_EXTRA_COMPAT_H_ */

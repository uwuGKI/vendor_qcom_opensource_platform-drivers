/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _COMPAT_QCOM_IO_PGTABLE_H_
#define _COMPAT_QCOM_IO_PGTABLE_H_

#include <linux/io-pgtable.h>

struct qcom_io_pgtable_info {
	struct io_pgtable_cfg cfg;
};

#define QCOM_ARM_64_LPAE_S1 ARM_64_LPAE_S1
#ifndef IO_PGTABLE_QUIRK_QCOM_USE_LLC_NWA
#define IO_PGTABLE_QUIRK_QCOM_USE_LLC_NWA IO_PGTABLE_QUIRK_ARM_OUTER_WBWA
#endif

static inline struct io_pgtable_ops *
qcom_alloc_io_pgtable_ops(enum io_pgtable_fmt fmt,
			  struct qcom_io_pgtable_info *pgtbl_info,
			  void *cookie)
{
	(void)fmt;
	return alloc_io_pgtable_ops(ARM_64_LPAE_S1, &pgtbl_info->cfg, cookie);
}

static inline void qcom_free_io_pgtable_ops(struct io_pgtable_ops *ops)
{
	free_io_pgtable_ops(ops);
}

#endif /* _COMPAT_QCOM_IO_PGTABLE_H_ */

/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _COMPAT_QCOM_IOMMU_UTIL_H_
#define _COMPAT_QCOM_IOMMU_UTIL_H_

#include <linux/iommu.h>

#define QCOM_IOMMU_FAULT_MODEL_NON_FATAL	BIT(0)
#define QCOM_IOMMU_FAULT_MODEL_NO_CFRE		BIT(1)
#define QCOM_IOMMU_FAULT_MODEL_NO_STALL		BIT(2)
#define QCOM_IOMMU_FAULT_MODEL_HUPCF		BIT(3)

#ifndef IOMMU_SYS_CACHE
#define IOMMU_SYS_CACHE		(1 << 6)
#endif
#ifndef IOMMU_SYS_CACHE_NWA
#define IOMMU_SYS_CACHE_NWA	(1 << 7)
#endif

#ifndef IOMMU_FAULT_TRANSLATION
#define IOMMU_FAULT_TRANSLATION		(1 << 2)
#define IOMMU_FAULT_PERMISSION		(1 << 3)
#define IOMMU_FAULT_EXTERNAL		(1 << 4)
#define IOMMU_FAULT_TRANSACTION_STALLED	(1 << 5)
#endif

static inline void qcom_skip_tlb_management(struct device *dev, bool skip)
{
	(void)dev;
	(void)skip;
}

int qcom_iommu_get_context_bank_nr(struct iommu_domain *domain);
int qcom_iommu_get_asid_nr(struct iommu_domain *domain);
int qcom_iommu_set_fault_model(struct iommu_domain *domain, int fault_model);
int qcom_iommu_set_secure_vmid(struct iommu_domain *domain, int vmid);

#endif /* _COMPAT_QCOM_IOMMU_UTIL_H_ */

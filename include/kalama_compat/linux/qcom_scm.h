/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _COMPAT_LINUX_QCOM_SCM_H_
#define _COMPAT_LINUX_QCOM_SCM_H_

#include <linux/firmware/qcom/qcom_scm.h>

static inline bool qcom_scm_kgsl_set_smmu_aperture_available(void)
{
	return qcom_scm_set_gpu_smmu_aperture_is_available();
}

static inline int qcom_scm_kgsl_set_smmu_aperture(unsigned int num_context_bank)
{
	return qcom_scm_set_gpu_smmu_aperture(num_context_bank);
}

static inline int qcom_scm_pas_shutdown_retry(u32 peripheral)
{
	return qcom_scm_pas_shutdown(peripheral);
}

static inline int qcom_scm_io_reset(void) { return -EOPNOTSUPP; }
static inline int qcom_scm_dcvs_reset(void) { return -EOPNOTSUPP; }
static inline bool qcom_scm_dcvs_core_available(void) { return false; }
static inline bool qcom_scm_dcvs_ca_available(void) { return false; }
static inline int qcom_scm_dcvs_init_v2(phys_addr_t addr, size_t size, unsigned int *ver)
{
	(void)addr; (void)size; (void)ver;
	return -EOPNOTSUPP;
}
static inline int qcom_scm_dcvs_init_ca_v2(phys_addr_t addr, size_t size)
{
	(void)addr; (void)size;
	return -EOPNOTSUPP;
}
static inline int qcom_scm_dcvs_update(int level, s64 total_time, s64 busy_time)
{
	(void)level; (void)total_time; (void)busy_time;
	return -EOPNOTSUPP;
}
static inline int qcom_scm_dcvs_update_v2(int level, s64 total_time, s64 busy_time)
{
	(void)level; (void)total_time; (void)busy_time;
	return -EOPNOTSUPP;
}
static inline int qcom_scm_dcvs_update_ca_v2(int level, s64 total_time, s64 busy_time, u32 ctxt_cnt)
{
	(void)level; (void)total_time; (void)busy_time; (void)ctxt_cnt;
	return -EOPNOTSUPP;
}

#endif /* _COMPAT_LINUX_QCOM_SCM_H_ */

/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Linux 6.18 compatibility shim mapping downstream `qtee_shmbridge_*` APIs
 * onto Normal Cacheable (`WB`) kernel linear memory + built-in `qcom_tzmem`
 * (`qcom_tzmem_shm_bridge_create` / `delete`) with reference-counted bridges.
 */
#ifndef _COMPAT_QTEE_SHMBRIDGE_H_
#define _COMPAT_QTEE_SHMBRIDGE_H_

#include <linux/err.h>
#include <linux/firmware/qcom/qcom_tzmem.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/sizes.h>
#include <linux/types.h>

#ifndef PERM_READ
#define PERM_READ  0x4
#define PERM_WRITE 0x2
#define PERM_EXEC  0x1
#endif

struct qtee_shm {
	phys_addr_t paddr;
	void *vaddr;
	size_t size;
};

int aston_shmbridge_alloc(size_t size, struct qtee_shm *shm);
void aston_shmbridge_free(struct qtee_shm *shm);
void aston_shmbridge_cache_clean_inval(struct qtee_shm *shm);
int aston_shmbridge_register(phys_addr_t paddr, size_t size, uint64_t *handle);
int aston_shmbridge_deregister(uint64_t handle);

static inline bool qtee_shmbridge_is_enabled(void)
{
	return true;
}

static inline int qtee_shmbridge_allocate_shm(size_t size, struct qtee_shm *shm)
{
	return aston_shmbridge_alloc(size, shm);
}

static inline void qtee_shmbridge_free_shm(struct qtee_shm *shm)
{
	aston_shmbridge_free(shm);
}

static inline void qtee_shmbridge_flush_shm_buf(struct qtee_shm *shm)
{
	aston_shmbridge_cache_clean_inval(shm);
}

static inline void qtee_shmbridge_inv_shm_buf(struct qtee_shm *shm)
{
	aston_shmbridge_cache_clean_inval(shm);
}

static inline int qtee_shmbridge_register(phys_addr_t paddr, size_t size,
					  uint32_t *ns_vmid_list,
					  uint32_t *ns_vm_perms_list,
					  uint32_t ns_vmid_nums,
					  uint32_t tz_perm,
					  uint64_t *handle)
{
	(void)ns_vmid_list;
	(void)ns_vm_perms_list;
	(void)ns_vmid_nums;
	(void)tz_perm;
	return aston_shmbridge_register(paddr, size, handle);
}

static inline int qtee_shmbridge_deregister(uint64_t handle)
{
	return aston_shmbridge_deregister(handle);
}

#endif /* _COMPAT_QTEE_SHMBRIDGE_H_ */

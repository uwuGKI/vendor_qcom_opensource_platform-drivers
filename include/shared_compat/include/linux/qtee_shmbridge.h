/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _SHARED_COMPAT_QTEE_SHMBRIDGE_H_
#define _SHARED_COMPAT_QTEE_SHMBRIDGE_H_
#include <linux/err.h>
#include <linux/firmware/qcom/qcom_tzmem.h>
#include <linux/mm.h>
#include <linux/slab.h>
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
	u64 _bridge_handle;
};
static inline bool qtee_shmbridge_is_enabled(void) { return true; }
static inline int qtee_shmbridge_register(phys_addr_t paddr, size_t size,
	uint32_t *ns_vmid_list, uint32_t *ns_vm_perms_list, uint32_t ns_vmid_nums,
	uint32_t tz_perm, uint64_t *handle)
{
	phys_addr_t aligned_pa = paddr & PAGE_MASK;
	size_t aligned_sz = PAGE_ALIGN(size + (paddr - aligned_pa));
	(void)ns_vmid_list; (void)ns_vm_perms_list; (void)ns_vmid_nums; (void)tz_perm;
	return qcom_tzmem_shm_bridge_create(aligned_pa, aligned_sz ? aligned_sz : PAGE_SIZE, handle);
}
static inline int qtee_shmbridge_deregister(uint64_t handle)
{
	if (handle) qcom_tzmem_shm_bridge_delete(handle);
	return 0;
}
static inline int qtee_shmbridge_allocate_shm(size_t size, struct qtee_shm *shm)
{
	size_t aligned = PAGE_ALIGN(size ? size : PAGE_SIZE);
	void *va;
	int ret;
	if (!shm) return -EINVAL;
	memset(shm, 0, sizeof(*shm));
	va = alloc_pages_exact(aligned, GFP_KERNEL | __GFP_ZERO);
	if (!va) return -ENOMEM;
	shm->vaddr = va;
	shm->paddr = virt_to_phys(va);
	shm->size = aligned;
	ret = qcom_tzmem_shm_bridge_create(shm->paddr, aligned, &shm->_bridge_handle);
	if (ret) { free_pages_exact(va, aligned); memset(shm, 0, sizeof(*shm)); return ret; }
	return 0;
}
static inline void qtee_shmbridge_free_shm(struct qtee_shm *shm)
{
	if (!shm || !shm->vaddr) return;
	if (shm->_bridge_handle) qcom_tzmem_shm_bridge_delete(shm->_bridge_handle);
	free_pages_exact(shm->vaddr, shm->size);
	memset(shm, 0, sizeof(*shm));
}
static inline void qtee_shmbridge_flush_shm_buf(struct qtee_shm *shm) { (void)shm; }
static inline void qtee_shmbridge_inv_shm_buf(struct qtee_shm *shm) { (void)shm; }
#endif

/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _ASTON_COMPAT_LINUX_QCOM_SCM_H_
#define _ASTON_COMPAT_LINUX_QCOM_SCM_H_

#include <linux/firmware/qcom/qcom_scm.h>
#include <linux/slab.h>

#define QCOM_SCM_CAMERA_MAX_QOS_CNT 2
#define QCOM_SCM_VMID_HLOS       0x3
#define QCOM_SCM_VMID_MSS_MSA    0xF
#define QCOM_SCM_VMID_WLAN       0x18
#define QCOM_SCM_VMID_WLAN_CE    0x19

struct qcom_scm_camera_qos {
	u32 offset;
	u32 val;
};

enum qcom_download_mode {
	QCOM_DOWNLOAD_NODUMP    = 0x00,
	QCOM_DOWNLOAD_EDL       = 0x01,
	QCOM_DOWNLOAD_FULLDUMP  = 0x10,
	QCOM_DOWNLOAD_MINIDUMP  = 0x20,
};

struct qcom_scm_current_perm_info {
	__le32 vmid;
	__le32 perm;
	__le64 ctx;
	__le32 ctx_size;
	__le32 unused;
};

struct qcom_scm_mem_map_info {
	__le64 mem_addr;
	__le64 mem_size;
};

static inline void qcom_scm_populate_vmperm_info(
		struct qcom_scm_current_perm_info *destvm, int vmid, int perm)
{
	if (!destvm)
		return;
	destvm->vmid = cpu_to_le32(vmid);
	destvm->perm = cpu_to_le32(perm);
	destvm->ctx = 0;
	destvm->ctx_size = 0;
}

static inline void qcom_scm_populate_mem_map_info(
		struct qcom_scm_mem_map_info *mem_to_map,
		phys_addr_t mem_addr, size_t mem_size)
{
	if (!mem_to_map)
		return;
	mem_to_map->mem_addr = cpu_to_le64(mem_addr);
	mem_to_map->mem_size = cpu_to_le64(mem_size);
}

/* Map 5.15 qcom_scm_assign_mem_regions onto 6.18 qcom_scm_assign_mem */
static inline int qcom_scm_assign_mem_regions(
		struct qcom_scm_mem_map_info *mem_regions, size_t mem_regions_sz,
		u32 *srcvms, size_t src_sz,
		struct qcom_scm_current_perm_info *newvms, size_t newvms_sz)
{
	size_t n_reg = mem_regions_sz / sizeof(*mem_regions);
	size_t n_src = src_sz / sizeof(*srcvms);
	size_t n_dst = newvms_sz / sizeof(*newvms);
	struct qcom_scm_vmperm *perms;
	u64 src_mask = 0;
	size_t i;
	int ret = 0;

	if (!n_reg || !n_src || !n_dst)
		return -EINVAL;

	for (i = 0; i < n_src; i++)
		src_mask |= BIT_ULL(srcvms[i]);

	perms = kcalloc(n_dst, sizeof(*perms), GFP_KERNEL);
	if (!perms)
		return -ENOMEM;

	for (i = 0; i < n_dst; i++) {
		perms[i].vmid = (int)le32_to_cpu(newvms[i].vmid);
		perms[i].perm = (int)le32_to_cpu(newvms[i].perm);
	}

	for (i = 0; i < n_reg; i++) {
		u64 cur_src = src_mask;
		phys_addr_t pa = (phys_addr_t)le64_to_cpu(mem_regions[i].mem_addr);
		size_t sz = (size_t)le64_to_cpu(mem_regions[i].mem_size);

		ret = qcom_scm_assign_mem(pa, sz, &cur_src, perms, (unsigned int)n_dst);
		if (ret)
			break;
	}

	kfree(perms);
	return ret;
}

/* Legacy SCM operations without a native equivalent */
static inline void qcom_scm_disable_sdi(void) {}
static inline int qcom_scm_set_download_mode(enum qcom_download_mode m, phys_addr_t a)
{ (void)a; return qcom_scm_dload_set(m, false); }
static inline int qcom_scm_assign_dump_table_region(bool a, phys_addr_t p, size_t s) { (void)a; (void)p; (void)s; return 0; }
static inline int qcom_scm_mem_protect_sd_ctrl(u32 d, phys_addr_t a, u64 s, u32 v)
{ (void)d; (void)a; (void)s; (void)v; return 0; }
static inline int qcom_scm_smmu_notify_secure_lut(u64 dev_id, bool secure)
{ (void)dev_id; (void)secure; return 0; }
static inline int qcom_scm_get_tz_log_feat_id(u64 *v) { if (v) *v = 0; return -EOPNOTSUPP; }
static inline int qcom_scm_get_tz_feat_id_version(u64 f, u64 *v) { (void)f; if (v) *v = 0; return -EOPNOTSUPP; }
static inline int qcom_scm_register_qsee_log_buf(phys_addr_t b, size_t l) { (void)b; (void)l; return -EOPNOTSUPP; }
static inline int qcom_scm_query_encrypted_log_feature(u64 *e) { if (e) *e = 0; return -EOPNOTSUPP; }
static inline int qcom_scm_request_encrypted_log(phys_addr_t b, size_t l, u32 id, bool s, bool e)
{ (void)b; (void)l; (void)id; (void)s; (void)e; return -EOPNOTSUPP; }
static inline int qcom_scm_camera_protect_phy_lanes(bool p, u64 m) { (void)p; (void)m; return 0; }

#endif /* _ASTON_COMPAT_LINUX_QCOM_SCM_H_ */

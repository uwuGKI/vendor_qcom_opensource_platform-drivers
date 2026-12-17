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

/* Map 5.15 KGSL SCM helpers onto 6.18 upstream GPU SCM APIs */
static inline int qcom_scm_kgsl_init_regs(u32 gpu_req)
{
	int ret = qcom_scm_gpu_init_regs(gpu_req);

	return ret ? -EOPNOTSUPP : 0;
}

static inline bool qcom_scm_kgsl_set_smmu_aperture_available(void)
{
	return qcom_scm_set_gpu_smmu_aperture_is_available();
}

static inline int qcom_scm_kgsl_set_smmu_aperture(unsigned int num_context_bank)
{
	return qcom_scm_set_gpu_smmu_aperture(num_context_bank);
}

/* LPAC aperture programming is provided by the selected cloud SCM core. */

/* Non-critical diagnostic/optional SCM stubs */
static inline bool qcom_scm_is_secure_wdog_trigger_available(void) { return false; }
static inline int qcom_scm_sec_wdog_trigger(void) { return -EOPNOTSUPP; }
static inline int qcom_scm_sec_wdog_deactivate(void) { return 0; }
static inline void qcom_scm_disable_sdi(void) {}
static inline int qcom_scm_set_download_mode(enum qcom_download_mode m, phys_addr_t a)
{ (void)a; return qcom_scm_dload_set(m, false); }
static inline int qcom_scm_get_download_mode(unsigned int *m, phys_addr_t a)
{ (void)a; return qcom_scm_dload_get(m); }
static inline int qcom_scm_get_sec_dump_state(u32 *s) { if (s) *s = 0; return 0; }
static inline int qcom_scm_assign_dump_table_region(bool a, phys_addr_t p, size_t s) { (void)a; (void)p; (void)s; return 0; }
static inline int qcom_scm_iommu_secure_map(phys_addr_t a, size_t b, size_t c, u64 d, int e, unsigned long f, size_t g)
{ (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; (void)g; return -EOPNOTSUPP; }
static inline int qcom_scm_iommu_secure_unmap(u64 d, int e, unsigned long f, size_t g)
{ (void)d; (void)e; (void)f; (void)g; return -EOPNOTSUPP; }
static inline int qcom_scm_mem_protect_sd_ctrl(u32 d, phys_addr_t a, u64 s, u32 v)
{ (void)d; (void)a; (void)s; (void)v; return 0; }
static inline int qcom_scm_paravirt_smmu_attach(u64 a, u64 b, u64 c, u64 d, u64 e, u64 f)
{ (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return -EOPNOTSUPP; }
static inline int qcom_scm_paravirt_tlb_inv(u64 a, u64 b) { (void)a; (void)b; return -EOPNOTSUPP; }
static inline int qcom_scm_paravirt_smmu_detach(u64 a) { (void)a; return -EOPNOTSUPP; }
static inline int qcom_scm_smmu_change_pgtbl_format(u64 dev_id, int cbndx)
{ return qcom_scm_iommu_set_pt_format((u32)dev_id, (u32)cbndx, 1); }
static inline int qcom_scm_smmu_notify_secure_lut(u64 dev_id, bool secure)
{ (void)dev_id; (void)secure; return 0; }
static inline int qcom_scm_get_tz_log_feat_id(u64 *v) { if (v) *v = 0; return -EOPNOTSUPP; }
static inline int qcom_scm_get_tz_feat_id_version(u64 f, u64 *v) { (void)f; if (v) *v = 0; return -EOPNOTSUPP; }
static inline int qcom_scm_register_qsee_log_buf(phys_addr_t b, size_t l) { (void)b; (void)l; return -EOPNOTSUPP; }
static inline int qcom_scm_query_encrypted_log_feature(u64 *e) { if (e) *e = 0; return -EOPNOTSUPP; }
static inline int qcom_scm_request_encrypted_log(phys_addr_t b, size_t l, u32 id, bool s, bool e)
{ (void)b; (void)l; (void)id; (void)s; (void)e; return -EOPNOTSUPP; }
static inline int qcom_scm_qdss_invoke(phys_addr_t a, size_t s, u64 *o) { (void)a; (void)s; if (o) *o = 0; return -EOPNOTSUPP; }
static inline int qcom_scm_camera_protect_all(u32 p, u32 a) { (void)p; (void)a; return 0; }
static inline int qcom_scm_camera_protect_phy_lanes(bool p, u64 m) { (void)p; (void)m; return 0; }
static inline int qcom_scm_camera_update_camnoc_qos(u32 id, u32 cnt, struct qcom_scm_camera_qos *b)
{ (void)id; (void)cnt; (void)b; return 0; }
static inline int qcom_scm_tsens_reinit(int *r) { if (r) *r = 0; return 0; }
static inline bool qcom_scm_is_lmh_debug_set_available(void) { return false; }
static inline bool qcom_scm_is_lmh_debug_read_buf_size_available(void) { return false; }
static inline bool qcom_scm_is_lmh_debug_read_buf_available(void) { return false; }
static inline bool qcom_scm_is_lmh_debug_get_type_available(void) { return false; }
static inline int qcom_scm_lmh_read_buf_size(int *s) { if (s) *s = 0; return -EOPNOTSUPP; }
static inline int qcom_scm_lmh_limit_dcvsh(phys_addr_t p, u32 ps, u64 ln, u32 nid, u64 v)
{ (void)p; (void)ps; (void)ln; (void)nid; (void)v; return -EOPNOTSUPP; }
static inline int qcom_scm_lmh_debug_read(phys_addr_t p, u32 s) { (void)p; (void)s; return -EOPNOTSUPP; }
static inline int qcom_scm_lmh_debug_set_config_write(phys_addr_t p, int ps, u32 *b, int bs)
{ (void)p; (void)ps; (void)b; (void)bs; return -EOPNOTSUPP; }
static inline int qcom_scm_lmh_get_type(phys_addr_t p, u64 ps, u64 dt, u32 gf, u32 *s)
{ (void)p; (void)ps; (void)dt; (void)gf; if (s) *s = 0; return -EOPNOTSUPP; }
static inline int qcom_scm_lmh_fetch_data(u32 nid, u32 dt, u32 *pk, u32 *avg)
{ (void)nid; (void)dt; if (pk) *pk = 0; if (avg) *avg = 0; return -EOPNOTSUPP; }

#endif /* _ASTON_COMPAT_LINUX_QCOM_SCM_H_ */

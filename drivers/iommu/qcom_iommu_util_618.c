// SPDX-License-Identifier: GPL-2.0-only
/*
 * Linux 6.18 native adapter for Qualcomm SM8550 `qcom_iommu_util.ko`:
 *   - Supplies helpers absent from the selected cloud SMMU core and bridges
 *     Qualcomm page-table allocation onto the native io-pgtable API.
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/of.h>
#include <linux/iommu.h>
#include <linux/io-pgtable.h>
#include <linux/qcom-io-pgtable.h>
#include <linux/qcom-iommu-util.h>

int qcom_iommu_generate_dma_regions(struct device *dev, struct list_head *head)
{
	(void)dev;
	(void)head;
	return 0;
}
EXPORT_SYMBOL(qcom_iommu_generate_dma_regions);

void qcom_iommu_generate_resv_regions(struct device *dev, struct list_head *head)
{
	struct device_node *np = dev ? dev->of_node : NULL;
	const __be32 *prop;
	int len, i;

	if (!np || !head)
		return;

	prop = of_get_property(np, "qcom,iommu-Identity-map", &len);
	if (!prop)
		return;

	len /= sizeof(__be32);
	for (i = 0; i + 4 <= len; i += 4) {
		u64 base = ((u64)be32_to_cpu(prop[i]) << 32) | be32_to_cpu(prop[i + 1]);
		u64 size = ((u64)be32_to_cpu(prop[i + 2]) << 32) | be32_to_cpu(prop[i + 3]);
		struct iommu_resv_region *reg;

		reg = iommu_alloc_resv_region(base, size, IOMMU_READ | IOMMU_WRITE,
					      IOMMU_RESV_DIRECT, GFP_KERNEL);
		if (reg)
			list_add_tail(&reg->list, head);
	}
}
EXPORT_SYMBOL(qcom_iommu_generate_resv_regions);

void qcom_iommu_get_resv_regions(struct device *dev, struct list_head *list)
{
	qcom_iommu_generate_resv_regions(dev, list);
}
EXPORT_SYMBOL(qcom_iommu_get_resv_regions);

void qcom_iommu_put_resv_regions(struct device *dev, struct list_head *list)
{
	struct iommu_resv_region *entry, *next;

	(void)dev;
	if (!list)
		return;
	list_for_each_entry_safe(entry, next, list, list)
		kfree(entry);
}
EXPORT_SYMBOL(qcom_iommu_put_resv_regions);

int qcom_iommu_get_fast_iova_range(struct device *dev, dma_addr_t *ret_iova_base,
				   dma_addr_t *ret_iova_end)
{
	if (!dev || !ret_iova_base || !ret_iova_end)
		return -EINVAL;
	if (dev->of_node) {
		u64 vals[2];

		if (!of_property_read_u64_array(dev->of_node, "qcom,iommu-dma-addr-pool", vals, 2)) {
			*ret_iova_base = (dma_addr_t)vals[0];
			*ret_iova_end = (dma_addr_t)(vals[0] + vals[1] - 1);
			return 0;
		}
	}
	return -ENODEV;
}
EXPORT_SYMBOL(qcom_iommu_get_fast_iova_range);

phys_addr_t qcom_iommu_iova_to_phys_hard(struct iommu_domain *domain,
					 struct qcom_iommu_atos_txn *txn)
{
	if (!domain || !txn)
		return 0;
	return iommu_iova_to_phys(domain, txn->addr);
}
EXPORT_SYMBOL(qcom_iommu_iova_to_phys_hard);

int qcom_iommu_sid_switch(struct device *dev, enum sid_switch_direction dir)
{
	(void)dev;
	(void)dir;
	return 0;
}
EXPORT_SYMBOL(qcom_iommu_sid_switch);

int qcom_iommu_get_fault_ids(struct iommu_domain *domain,
			     struct qcom_iommu_fault_ids *f_ids)
{
	if (!domain || !f_ids)
		return -EINVAL;
	f_ids->bid = 0;
	f_ids->pid = 0;
	f_ids->mid = 0;
	return 0;
}
EXPORT_SYMBOL(qcom_iommu_get_fault_ids);

int qcom_skip_tlb_management(struct device *dev, bool skip)
{
	(void)dev;
	(void)skip;
	return 0;
}
EXPORT_SYMBOL_GPL(qcom_skip_tlb_management);

/* Context-bank, ASID, secure-VMID and fault-model helpers are owned by
 * the selected cloud arm-smmu core. Keep only locally missing helpers. */

int qcom_iommu_enable_s1_translation(struct iommu_domain *domain)
{
	(void)domain;
	return 0;
}
EXPORT_SYMBOL(qcom_iommu_enable_s1_translation);

int qcom_iommu_get_mappings_configuration(struct iommu_domain *domain)
{
	(void)domain;
	return QCOM_IOMMU_MAPPING_CONF_S1_BYPASS;
}
EXPORT_SYMBOL(qcom_iommu_get_mappings_configuration);

struct io_pgtable_ops *qcom_alloc_io_pgtable_ops(enum io_pgtable_fmt fmt,
				struct qcom_io_pgtable_info *pgtbl_info,
				void *cookie)
{
	if (!pgtbl_info)
		return NULL;
	if (fmt == QCOM_ARM_64_LPAE_S1)
		fmt = ARM_64_LPAE_S1;
	if (fmt < IO_PGTABLE_NUM_FMTS)
		return alloc_io_pgtable_ops(fmt, &pgtbl_info->cfg, cookie);
	return NULL;
}
EXPORT_SYMBOL(qcom_alloc_io_pgtable_ops);

void qcom_free_io_pgtable_ops(struct io_pgtable_ops *ops)
{
	if (ops)
		free_io_pgtable_ops(ops);
}
EXPORT_SYMBOL(qcom_free_io_pgtable_ops);

void qcom_io_pgtable_free_page(void *cookie, void *virt, int order)
{
	(void)cookie;
	if (virt)
		free_pages((unsigned long)virt, order);
}
EXPORT_SYMBOL(qcom_io_pgtable_free_page);

MODULE_DESCRIPTION("Qualcomm SM8550 IOMMU Utility Adapter for Linux 6.18");
MODULE_LICENSE("GPL");

MODULE_IMPORT_NS("DMA_BUF");

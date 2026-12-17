// SPDX-License-Identifier: GPL-2.0-only
/*
 * Qualcomm SM8550 (`kalama` / `aston`) Named DMA-BUF Heaps Exporter for Linux 6.18:
 *   - Exports `/dev/dma_heap/qcom,system` (forwarding to built-in `system` heap)
 *   - Parses `compatible = "qcom,dma-heaps"` DT children (`qcom,qseecom`, `qcom,qseecom-ta`,
 *     `qcom,display`, `qcom,demura`, `qcom,cma-secure-cdsp`, `qcom,user-contig`,
 *     `qcom,sp-hlos`, `qcom,audio-ml`, `qcom,adsp`) and binds each CMA `memory-region`
 *     via `of_reserved_mem_device_init_by_idx()`.
 */

#define pr_fmt(fmt) "qcom-dma-heaps: " fmt

#include <linux/cma.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <linux/dma-map-ops.h>
#include <linux/dma-mapping.h>
#include <linux/err.h>
#include <linux/highmem.h>
#include <linux/iosys-map.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>
#include <linux/scatterlist.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>

#ifndef ASTON_HLOS_DMABUF_MAGIC
#define ASTON_HLOS_DMABUF_MAGIC 0x4153544e444d4142ULL
struct mem_buf_vmperm;
struct aston_hlos_dmabuf_meta {
	u64 magic;
	struct sg_table sgt;
	struct mem_buf_vmperm *vmperm;
	int (*vmperm_release_fn)(struct mem_buf_vmperm *vmperm);
};
#endif

#define HEAP_TYPE_CMA 2

struct aston_cma_heap {
	struct dma_heap *heap;
	struct cma *cma;
	struct platform_device *holder_pdev;
	u32 max_align;
};

struct aston_sys_heap {
	struct device *dev;
	bool uncached;
};

struct aston_cma_buffer {
	struct aston_hlos_dmabuf_meta meta;
	struct aston_cma_heap *heap;
	struct list_head attachments;
	struct mutex lock;
	unsigned long len;
	struct page *cma_pages;
	struct page **pages;
	pgoff_t pagecount;
	int vmap_cnt;
	void *vaddr;
	bool is_cma;
	bool uncached;
};

struct aston_heap_attachment {
	struct device *dev;
	struct sg_table table;
	struct list_head list;
	int dma_map_attrs;
	bool mapped;
};

static int aston_cma_attach(struct dma_buf *dmabuf,
			    struct dma_buf_attachment *attachment)
{
	struct aston_cma_buffer *buffer = dmabuf->priv;
	struct aston_heap_attachment *a;
	int ret;

	a = kzalloc(sizeof(*a), GFP_KERNEL);
	if (!a)
		return -ENOMEM;

	ret = sg_alloc_table_from_pages(&a->table, buffer->pages,
					buffer->pagecount, 0,
					buffer->pagecount << PAGE_SHIFT,
					GFP_KERNEL);
	if (ret) {
		kfree(a);
		return ret;
	}

	a->dev = attachment->dev;
	INIT_LIST_HEAD(&a->list);
	a->mapped = false;
	attachment->priv = a;

	mutex_lock(&buffer->lock);
	list_add(&a->list, &buffer->attachments);
	mutex_unlock(&buffer->lock);
	return 0;
}

static void aston_cma_detach(struct dma_buf *dmabuf,
			     struct dma_buf_attachment *attachment)
{
	struct aston_cma_buffer *buffer = dmabuf->priv;
	struct aston_heap_attachment *a = attachment->priv;

	mutex_lock(&buffer->lock);
	list_del(&a->list);
	mutex_unlock(&buffer->lock);

	sg_free_table(&a->table);
	kfree(a);
}

static struct sg_table *aston_cma_map_dma_buf(struct dma_buf_attachment *attachment,
					      enum dma_data_direction direction)
{
	struct aston_cma_buffer *buffer = attachment->dmabuf->priv;
	struct aston_heap_attachment *a = attachment->priv;
	struct sg_table *table = &a->table;
	int attrs = attachment->dma_map_attrs | (buffer->uncached ? DMA_ATTR_SKIP_CPU_SYNC : 0);
	int ret;

	mutex_lock(&buffer->lock);
	ret = dma_map_sgtable(attachment->dev, table, direction, attrs);
	if (ret) {
		mutex_unlock(&buffer->lock);
		return ERR_PTR(ret);
	}
	a->dma_map_attrs = attrs;
	a->mapped = true;
	mutex_unlock(&buffer->lock);
	return table;
}

static void aston_cma_unmap_dma_buf(struct dma_buf_attachment *attachment,
				    struct sg_table *table,
				    enum dma_data_direction direction)
{
	struct aston_cma_buffer *buffer = attachment->dmabuf->priv;
	struct aston_heap_attachment *a = attachment->priv;
	int attrs;

	mutex_lock(&buffer->lock);
	attrs = a->dma_map_attrs | attachment->dma_map_attrs |
		(buffer->uncached ? DMA_ATTR_SKIP_CPU_SYNC : 0);
	a->mapped = false;
	dma_unmap_sgtable(attachment->dev, table, direction, attrs);
	mutex_unlock(&buffer->lock);
}

static int aston_cma_begin_cpu_access(struct dma_buf *dmabuf,
				      enum dma_data_direction direction)
{
	struct aston_cma_buffer *buffer = dmabuf->priv;
	struct aston_heap_attachment *a;

	if (buffer->uncached)
		return 0;

	mutex_lock(&buffer->lock);
	if (buffer->vmap_cnt)
		invalidate_kernel_vmap_range(buffer->vaddr, buffer->len);
	list_for_each_entry(a, &buffer->attachments, list) {
		if (!a->mapped || (a->dma_map_attrs & DMA_ATTR_SKIP_CPU_SYNC))
			continue;
		dma_sync_sgtable_for_cpu(a->dev, &a->table, direction);
	}
	mutex_unlock(&buffer->lock);
	return 0;
}

static int aston_cma_end_cpu_access(struct dma_buf *dmabuf,
				    enum dma_data_direction direction)
{
	struct aston_cma_buffer *buffer = dmabuf->priv;
	struct aston_heap_attachment *a;

	if (buffer->uncached)
		return 0;

	mutex_lock(&buffer->lock);
	if (buffer->vmap_cnt)
		flush_kernel_vmap_range(buffer->vaddr, buffer->len);
	list_for_each_entry(a, &buffer->attachments, list) {
		if (!a->mapped || (a->dma_map_attrs & DMA_ATTR_SKIP_CPU_SYNC))
			continue;
		dma_sync_sgtable_for_device(a->dev, &a->table, direction);
	}
	mutex_unlock(&buffer->lock);
	return 0;
}

static int aston_cma_mmap(struct dma_buf *dmabuf, struct vm_area_struct *vma)
{
	struct aston_cma_buffer *buffer = dmabuf->priv;
	unsigned long uaddr = vma->vm_start;
	unsigned long pgoff = vma->vm_pgoff;
	unsigned long npages = vma_pages(vma);
	unsigned long i;
	int ret;

	if ((vma->vm_flags & (VM_SHARED | VM_MAYSHARE)) == 0)
		return -EINVAL;
	if (pgoff >= buffer->pagecount || npages > buffer->pagecount - pgoff)
		return -EINVAL;

	if (buffer->uncached)
		vma->vm_page_prot = pgprot_writecombine(vma->vm_page_prot);

	vm_flags_set(vma, VM_IO | VM_DONTEXPAND | VM_DONTDUMP);
	for (i = 0; i < npages; i++) {
		ret = remap_pfn_range(vma, uaddr,
				      page_to_pfn(buffer->pages[pgoff + i]),
				      PAGE_SIZE, vma->vm_page_prot);
		if (ret)
			return ret;
		uaddr += PAGE_SIZE;
	}
	return 0;
}

static int aston_cma_vmap(struct dma_buf *dmabuf, struct iosys_map *map)
{
	struct aston_cma_buffer *buffer = dmabuf->priv;
	pgprot_t pgprot = buffer->uncached ? pgprot_writecombine(PAGE_KERNEL) : PAGE_KERNEL;
	void *vaddr;
	int ret = 0;

	mutex_lock(&buffer->lock);
	if (buffer->vmap_cnt) {
		buffer->vmap_cnt++;
		iosys_map_set_vaddr(map, buffer->vaddr);
		goto out;
	}
	vaddr = vmap(buffer->pages, buffer->pagecount, VM_MAP, pgprot);
	if (!vaddr) {
		ret = -ENOMEM;
		goto out;
	}
	buffer->vaddr = vaddr;
	buffer->vmap_cnt++;
	iosys_map_set_vaddr(map, buffer->vaddr);
out:
	mutex_unlock(&buffer->lock);
	return ret;
}

static void aston_cma_vunmap(struct dma_buf *dmabuf, struct iosys_map *map)
{
	struct aston_cma_buffer *buffer = dmabuf->priv;

	mutex_lock(&buffer->lock);
	if (!--buffer->vmap_cnt) {
		vunmap(buffer->vaddr);
		buffer->vaddr = NULL;
	}
	mutex_unlock(&buffer->lock);
	iosys_map_clear(map);
}

static void aston_cma_release(struct dma_buf *dmabuf)
{
	struct aston_cma_buffer *buffer = dmabuf->priv;
	struct aston_cma_heap *cma_heap = buffer->heap;
	pgoff_t pg;
	int reclaim_rc = 0;

	if (buffer->meta.vmperm && buffer->meta.vmperm_release_fn)
		reclaim_rc = buffer->meta.vmperm_release_fn(buffer->meta.vmperm);

	if (buffer->vmap_cnt > 0) {
		vunmap(buffer->vaddr);
		buffer->vaddr = NULL;
	}
	sg_free_table(&buffer->meta.sgt);
	if (!reclaim_rc) {
		if (buffer->is_cma) {
			cma_release(cma_heap->cma, buffer->cma_pages, buffer->pagecount);
		} else {
			for (pg = 0; pg < buffer->pagecount; pg++) {
				if (buffer->pages[pg])
					__free_page(buffer->pages[pg]);
			}
		}
	}
	kvfree(buffer->pages);
	kfree(buffer);
}

static const struct dma_buf_ops aston_cma_buf_ops = {
	.attach = aston_cma_attach,
	.detach = aston_cma_detach,
	.map_dma_buf = aston_cma_map_dma_buf,
	.unmap_dma_buf = aston_cma_unmap_dma_buf,
	.begin_cpu_access = aston_cma_begin_cpu_access,
	.end_cpu_access = aston_cma_end_cpu_access,
	.mmap = aston_cma_mmap,
	.vmap = aston_cma_vmap,
	.vunmap = aston_cma_vunmap,
	.release = aston_cma_release,
};

static struct dma_buf *aston_cma_allocate(struct dma_heap *heap,
					  unsigned long len,
					  u32 fd_flags,
					  u64 heap_flags)
{
	struct aston_cma_heap *cma_heap = dma_heap_get_drvdata(heap);
	struct aston_cma_buffer *buffer;
	DEFINE_DMA_BUF_EXPORT_INFO(exp_info);
	size_t size = PAGE_ALIGN(len);
	pgoff_t pagecount = size >> PAGE_SHIFT;
	unsigned long align = get_order(size);
	struct page *cma_pages;
	struct dma_buf *dmabuf;
	pgoff_t pg;
	int ret = -ENOMEM;

	(void)heap_flags;
	if (!pagecount)
		return ERR_PTR(-EINVAL);

	buffer = kzalloc(sizeof(*buffer), GFP_KERNEL);
	if (!buffer)
		return ERR_PTR(-ENOMEM);

	INIT_LIST_HEAD(&buffer->attachments);
	mutex_init(&buffer->lock);
	buffer->len = size;

	if (align > cma_heap->max_align)
		align = cma_heap->max_align;

	cma_pages = cma_alloc(cma_heap->cma, pagecount, align, false);
	if (!cma_pages)
		goto free_buffer;

	memset(page_address(cma_pages), 0, size);

	buffer->pages = kvcalloc(pagecount, sizeof(*buffer->pages), GFP_KERNEL);
	if (!buffer->pages)
		goto free_cma;

	for (pg = 0; pg < pagecount; pg++)
		buffer->pages[pg] = &cma_pages[pg];

	buffer->cma_pages = cma_pages;
	buffer->heap = cma_heap;
	buffer->pagecount = pagecount;
	buffer->is_cma = true;
	buffer->uncached = false;
	buffer->meta.magic = ASTON_HLOS_DMABUF_MAGIC;
	ret = sg_alloc_table_from_pages(&buffer->meta.sgt, buffer->pages,
					buffer->pagecount, 0, buffer->len,
					GFP_KERNEL);
	if (ret)
		goto free_pages;

	exp_info.exp_name = dma_heap_get_name(heap);
	exp_info.ops = &aston_cma_buf_ops;
	exp_info.size = buffer->len;
	exp_info.flags = fd_flags;
	exp_info.priv = buffer;
	dmabuf = dma_buf_export(&exp_info);
	if (IS_ERR(dmabuf)) {
		ret = PTR_ERR(dmabuf);
		sg_free_table(&buffer->meta.sgt);
		goto free_pages;
	}
	return dmabuf;

free_pages:
	kvfree(buffer->pages);
free_cma:
	cma_release(cma_heap->cma, cma_pages, pagecount);
free_buffer:
	kfree(buffer);
	return ERR_PTR(ret);
}

static const struct dma_heap_ops aston_cma_heap_ops = {
	.allocate = aston_cma_allocate,
};

static struct dma_buf *aston_sys_allocate(struct dma_heap *heap,
					  unsigned long len,
					  u32 fd_flags,
					  u64 heap_flags)
{
	struct aston_sys_heap *sh = dma_heap_get_drvdata(heap);
	struct aston_cma_buffer *buffer;
	DEFINE_DMA_BUF_EXPORT_INFO(exp_info);
	size_t size = PAGE_ALIGN(len);
	pgoff_t pagecount = size >> PAGE_SHIFT;
	struct dma_buf *dmabuf;
	pgoff_t pg;
	int ret = -ENOMEM;

	(void)heap_flags;
	if (!pagecount)
		return ERR_PTR(-EINVAL);

	buffer = kzalloc(sizeof(*buffer), GFP_KERNEL);
	if (!buffer)
		return ERR_PTR(-ENOMEM);

	INIT_LIST_HEAD(&buffer->attachments);
	mutex_init(&buffer->lock);
	buffer->len = size;
	buffer->pagecount = pagecount;
	buffer->is_cma = false;
	buffer->uncached = sh->uncached;

	buffer->pages = kvcalloc(pagecount, sizeof(*buffer->pages), GFP_KERNEL);
	if (!buffer->pages)
		goto free_buffer;

	for (pg = 0; pg < pagecount; pg++) {
		if (fatal_signal_pending(current)) {
			ret = -EINTR;
			goto free_pages;
		}
		buffer->pages[pg] = alloc_page(GFP_HIGHUSER | __GFP_ZERO);
		if (!buffer->pages[pg])
			goto free_pages;
		if (sh->uncached && sh->dev) {
			dma_addr_t daddr = dma_map_page(sh->dev, buffer->pages[pg], 0,
							PAGE_SIZE, DMA_BIDIRECTIONAL);
			if (!dma_mapping_error(sh->dev, daddr))
				dma_unmap_page(sh->dev, daddr, PAGE_SIZE, DMA_BIDIRECTIONAL);
		}
	}

	buffer->meta.magic = ASTON_HLOS_DMABUF_MAGIC;
	ret = sg_alloc_table_from_pages(&buffer->meta.sgt, buffer->pages,
					buffer->pagecount, 0, buffer->len,
					GFP_KERNEL);
	if (ret)
		goto free_pages;

	exp_info.exp_name = dma_heap_get_name(heap);
	exp_info.ops = &aston_cma_buf_ops;
	exp_info.size = buffer->len;
	exp_info.flags = fd_flags;
	exp_info.priv = buffer;
	dmabuf = dma_buf_export(&exp_info);
	if (IS_ERR(dmabuf)) {
		ret = PTR_ERR(dmabuf);
		sg_free_table(&buffer->meta.sgt);
		goto free_pages;
	}
	return dmabuf;

free_pages:
	while (pg > 0) {
		--pg;
		__free_page(buffer->pages[pg]);
	}
	kvfree(buffer->pages);
free_buffer:
	kfree(buffer);
	return ERR_PTR(ret);
}

static const struct dma_heap_ops aston_sys_heap_ops = {
	.allocate = aston_sys_allocate,
};

static void register_sys_heap(struct device *dev, const char *heap_name, bool uncached)
{
	struct aston_sys_heap *sh;
	struct dma_heap_export_info exp_info = {};
	struct dma_heap *h;

	sh = devm_kzalloc(dev, sizeof(*sh), GFP_KERNEL);
	if (!sh)
		return;
	sh->dev = dev;
	sh->uncached = uncached;

	exp_info.name = heap_name;
	exp_info.ops = &aston_sys_heap_ops;
	exp_info.priv = sh;
	h = dma_heap_add(&exp_info);
	if (IS_ERR(h))
		pr_warn("failed to register system heap %s: %ld\n", heap_name, PTR_ERR(h));
	else
		pr_info("registered system heap /dev/dma_heap/%s (uncached=%d)\n",
			heap_name, uncached ? 1 : 0);
}

static bool export_system_heap = true;
module_param(export_system_heap, bool, 0444);

static bool export_qcom_system_heap = true;
module_param(export_qcom_system_heap, bool, 0444);

static int aston_dma_heaps_probe(struct platform_device *pdev)
{
	struct device_node *child;
	int added = 0;

	dma_coerce_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(64));

	if (export_system_heap) {
		register_sys_heap(&pdev->dev, "system", false);
		register_sys_heap(&pdev->dev, "system-uncached", true);
	}
	if (export_qcom_system_heap) {
		register_sys_heap(&pdev->dev, "qcom,system", false);
		register_sys_heap(&pdev->dev, "qcom,system-uncached", true);
	}

	for_each_available_child_of_node(pdev->dev.of_node, child) {
		const char *heap_name = NULL;
		u32 heap_type = 0;
		u32 max_align = CONFIG_CMA_ALIGNMENT;
		struct platform_device *hpdev;
		struct cma *cma;
		struct aston_cma_heap *ch;
		struct dma_heap_export_info exp_info = {};
		int rc;

		if (of_property_read_string(child, "qcom,dma-heap-name", &heap_name))
			continue;
		if (of_property_read_u32(child, "qcom,dma-heap-type", &heap_type))
			continue;
		if (heap_type != HEAP_TYPE_CMA)
			continue;
		of_property_read_u32(child, "qcom,max-align", &max_align);
		if (max_align > CONFIG_CMA_ALIGNMENT)
			max_align = CONFIG_CMA_ALIGNMENT;

		hpdev = platform_device_alloc(heap_name, PLATFORM_DEVID_AUTO);
		if (!hpdev)
			continue;
		hpdev->dev.parent = &pdev->dev;
		hpdev->dev.of_node = child;
		rc = platform_device_add(hpdev);
		if (rc) {
			platform_device_put(hpdev);
			continue;
		}

		rc = of_reserved_mem_device_init_by_idx(&hpdev->dev, child, 0);
		cma = dev_get_cma_area(&hpdev->dev);
		if (rc || !cma)
			cma = dev_get_cma_area(NULL);
		if (!cma) {
			pr_warn("no CMA area available for %s (rc=%d)\n", heap_name, rc);
			platform_device_unregister(hpdev);
			continue;
		}

		ch = devm_kzalloc(&pdev->dev, sizeof(*ch), GFP_KERNEL);
		if (!ch) {
			platform_device_unregister(hpdev);
			continue;
		}
		ch->cma = cma;
		ch->holder_pdev = hpdev;
		ch->max_align = max_align;

		exp_info.name = heap_name;
		exp_info.ops = &aston_cma_heap_ops;
		exp_info.priv = ch;
		ch->heap = dma_heap_add(&exp_info);
		if (IS_ERR(ch->heap)) {
			pr_warn("dma_heap_add(%s) failed: %ld\n", heap_name, PTR_ERR(ch->heap));
			platform_device_unregister(hpdev);
			continue;
		}
		added++;
		pr_info("registered CMA heap /dev/dma_heap/%s (cma=%s)\n",
			heap_name, cma_get_name(cma));
	}

	pr_info("probed qcom,dma-heaps (%d CMA heaps + 2 system aliases)\n", added);
	return 0;
}

static const struct of_device_id aston_dma_heaps_match[] = {
	{ .compatible = "qcom,dma-heaps" },
	{},
};
MODULE_DEVICE_TABLE(of, aston_dma_heaps_match);

static struct platform_driver aston_dma_heaps_driver = {
	.probe = aston_dma_heaps_probe,
	.driver = {
		.name = "qcom-dma-heaps",
		.of_match_table = aston_dma_heaps_match,
	},
};
module_platform_driver(aston_dma_heaps_driver);

MODULE_DESCRIPTION("Qualcomm SM8550 Named DMA-BUF Heaps Exporter");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("DMA_BUF");
MODULE_IMPORT_NS("DMA_BUF_HEAP");

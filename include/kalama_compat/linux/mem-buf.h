/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _COMPAT_LINUX_MEM_BUF_H_
#define _COMPAT_LINUX_MEM_BUF_H_

#include <linux/dma-buf.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/slab.h>
#include <linux/types.h>
#include <uapi/linux/mem-buf.h>

static inline bool mem_buf_dma_buf_exclusive_owner(struct dma_buf *dmabuf)
{
	(void)dmabuf;
	return true;
}

static inline int mem_buf_dma_buf_copy_vmperm(struct dma_buf *dmabuf,
					      int **vmids, int **perms,
					      int *nr_acl_entries)
{
	int *v, *p;

	(void)dmabuf;
	if (!vmids || !perms || !nr_acl_entries)
		return -EINVAL;
	v = kmalloc(sizeof(int), GFP_KERNEL);
	p = kmalloc(sizeof(int), GFP_KERNEL);
	if (!v || !p) {
		kfree(v);
		kfree(p);
		return -ENOMEM;
	}
	v[0] = 3; /* VMID_HLOS */
	p[0] = 7; /* PERM_READ | PERM_WRITE | PERM_EXEC */
	*vmids = v;
	*perms = p;
	*nr_acl_entries = 1;
	return 0;
}

#endif /* _COMPAT_LINUX_MEM_BUF_H_ */

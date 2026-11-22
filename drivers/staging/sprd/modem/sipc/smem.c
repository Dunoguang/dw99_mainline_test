/*
 * Copyright (C) 2015 Spreadtrum Communications Inc.
 *
 * This software is licensed under the terms of the GNU General Public
 * License version 2, as published by the Free Software Foundation, and
 * may be copied, distributed, and modified under those terms.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 */

#include <linux/debugfs.h>
#include <linux/genalloc.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/list.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/overflow.h>
#include <linux/vmalloc.h>
#include <linux/sched.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/sipc.h>

#include "../include/sipc_priv.h"
#include "sipc_debugfs.h"

struct smem_phead {
	struct list_head smem_phead;
	spinlock_t		lock;
	u32		poolnum;
	u32		main_pool_addr;
};

struct smem_pool {
	struct list_head smem_head;
	struct list_head smem_plist;
	spinlock_t		lock;

	u32		addr;
	u32		size;
	u32		dst;

	atomic_t		used;

	struct gen_pool		*gen;
};

struct smem_record {
	struct list_head smem_list;
	struct task_struct *task;
	u32 size;
	u32 addr;
};

struct smem_map {
	struct list_head map_list;
	void *mem;
	bool iram;
};

static struct smem_phead	sipc_smem_phead;
static LIST_HEAD(smem_mappings);
static DEFINE_SPINLOCK(smem_mappings_lock);

int smem_set_default_pool(u32 addr)
{
	struct smem_phead *phead = &sipc_smem_phead;

	phead->main_pool_addr = addr;

	pr_info("set main_pool_addr = 0x%x.\n",
		phead->main_pool_addr);

	return 0;
}

int smem_init(u32 addr, u32 size, u32 dst)
{
	struct smem_phead *phead = &sipc_smem_phead;
	struct smem_pool *spool, *pos;
	unsigned long flags;

	if (!phead->poolnum) {
		spin_lock_init(&phead->lock);
		INIT_LIST_HEAD(&phead->smem_phead);
	}

	spin_lock_irqsave(&phead->lock, flags);
	list_for_each_entry(pos, &phead->smem_phead, smem_plist) {
		if (pos->addr == addr) {
			/* Already exist */
			spin_unlock_irqrestore(&phead->lock, flags);
			return 0;
		}
	}
	spin_unlock_irqrestore(&phead->lock, flags);

	spool = kzalloc(sizeof(struct smem_pool), GFP_KERNEL);
	if (!spool)
		return -1;

	spin_lock_irqsave(&phead->lock, flags);
	list_add_tail(&spool->smem_plist, &phead->smem_phead);
	phead->poolnum++;
	spin_unlock_irqrestore(&phead->lock, flags);

	spool->addr = addr;
	spool->dst = dst;

	if (size >= SMEM_ALIGN_POOLSZ)
		size = PAGE_ALIGN(size);
	else
		size = SMEM_ALCSZ_ALIGN(size, SMEM_ALIGN_BYTES);

	spool->size = size;
	atomic_set(&spool->used, 0);
	spin_lock_init(&spool->lock);
	INIT_LIST_HEAD(&spool->smem_head);

	/* allocator block size is times of pages */
	if (spool->size >= SMEM_ALIGN_POOLSZ)
		spool->gen = gen_pool_create(PAGE_SHIFT, -1);
	else
		spool->gen = gen_pool_create(SMEM_MIN_ORDER, -1);

	if (!spool->gen) {
		pr_err("Failed to create smem gen pool!\n");
		return -1;
	}

	if (gen_pool_add(spool->gen, spool->addr, spool->size, -1) != 0) {
		pr_err("Failed to add smem gen pool!\n");
		return -1;
	}
	pr_info("%s: pool addr = 0x%x, size = 0x%x added.\n",
		__func__, spool->addr, spool->size);

	return 0;
}

/* ****************************************************************** */

u32 smem_alloc_ex(u32 size, u32 paddr)
{
	struct smem_phead *phead = &sipc_smem_phead;
	struct smem_pool *spool = NULL;
	struct smem_pool *pos;
	struct smem_record *recd;
	unsigned long flags;
	u32 addr = 0;

	if (!paddr)
		goto error;

	spin_lock_irqsave(&phead->lock, flags);
	list_for_each_entry(pos, &phead->smem_phead, smem_plist) {
		if (pos->addr == paddr)
			spool = pos;

	}
	spin_unlock_irqrestore(&phead->lock, flags);

	if (spool == NULL) {
		pr_err("smem_alloc_ex: pool addr 0x%x is not existed!\n", paddr);
		addr = 0;
		goto error;
	}

	recd = kzalloc(sizeof(struct smem_record), GFP_KERNEL);
	if (!recd) {
		pr_err("failed to alloc smem record\n");
		addr = 0;
		goto error;
	}

	if (spool->size >= SMEM_ALIGN_POOLSZ)
		size = PAGE_ALIGN(size);
	else
		size = SMEM_ALCSZ_ALIGN(size, SMEM_ALIGN_BYTES);

	addr = gen_pool_alloc(spool->gen, size);
	if (!addr) {
		pr_err("failed to alloc smem from gen pool\n");
		kfree(recd);
		goto error;
	}

	/* record smem alloc info */
	atomic_add(size, &spool->used);
	recd->size = size;
	recd->task = current;
	recd->addr = addr;
	spin_lock_irqsave(&spool->lock, flags);
	list_add_tail(&recd->smem_list, &spool->smem_head);
	spin_unlock_irqrestore(&spool->lock, flags);

error:
	return addr;
}
EXPORT_SYMBOL(smem_alloc_ex);

u32 smem_alloc(u32 size)
{
	struct smem_phead *phead = &sipc_smem_phead;

	return smem_alloc_ex(size, phead->main_pool_addr);
}
EXPORT_SYMBOL(smem_alloc);

static void *shmem_ram_vmap(phys_addr_t start, size_t size, bool noncached)
{
	unsigned long first_pfn = PHYS_PFN(start);
	unsigned int i, page_count;
	struct smem_map *map;
	struct page **pages;
	unsigned long flags;
	phys_addr_t last;
	pgprot_t prot;
	bool iram;
	void *vaddr;

	if (!size || check_add_overflow(start, size - 1, &last) ||
	    PHYS_PFN(last) - first_pfn >= UINT_MAX)
		return NULL;

	iram = !pfn_valid(first_pfn);
	if (iram && !noncached)
		return NULL;

	map = kmalloc(sizeof(*map), GFP_KERNEL);
	if (!map)
		return NULL;

	if (iram) {
		/*
		 * The modem loader and PM SYS rings also live in on-chip SRAM.
		 * Map that memory without requiring struct pages or aliasing RAM.
		 */
		vaddr = memremap(start, size, MEMREMAP_WC);
	} else {
		page_count = PHYS_PFN(last) - first_pfn + 1;
		pages = kvmalloc_array(page_count, sizeof(*pages), GFP_KERNEL);
		if (!pages)
			goto free_map;
		for (i = 0; i < page_count; i++) {
			if (!pfn_valid(first_pfn + i))
				break;
			pages[i] = pfn_to_page(first_pfn + i);
		}
		/* Preserve the ordering and cache attributes of shared DDR. */
		prot = noncached ? pgprot_noncached(PAGE_KERNEL) : PAGE_KERNEL;
		vaddr = i == page_count ?
			vmap(pages, page_count, VM_MAP, prot) : NULL;
		kvfree(pages);
		if (vaddr)
			vaddr += offset_in_page(start);
	}
	if (!vaddr)
		goto free_map;

	map->mem = vaddr;
	map->iram = iram;
	spin_lock_irqsave(&smem_mappings_lock, flags);
	list_add_tail(&map->map_list, &smem_mappings);
	spin_unlock_irqrestore(&smem_mappings_lock, flags);
	return vaddr;

free_map:
	kfree(map);
	return NULL;
}

void shmem_ram_unmap(const void *mem)
{
	struct smem_map *map;
	unsigned long flags;

	spin_lock_irqsave(&smem_mappings_lock, flags);
	list_for_each_entry(map, &smem_mappings, map_list) {
		if (map->mem != mem)
			continue;

		list_del(&map->map_list);
		spin_unlock_irqrestore(&smem_mappings_lock, flags);
		if (map->iram)
			memunmap(map->mem);
		else
			vunmap(map->mem - offset_in_page(map->mem));
		kfree(map);
		return;
	}
	spin_unlock_irqrestore(&smem_mappings_lock, flags);
}
EXPORT_SYMBOL(shmem_ram_unmap);

void *shmem_ram_vmap_nocache(phys_addr_t start, size_t size)
{
	return shmem_ram_vmap(start, size, true);
}
EXPORT_SYMBOL(shmem_ram_vmap_nocache);

void *shmem_ram_vmap_cache(phys_addr_t start, size_t size)
{
	return shmem_ram_vmap(start, size, false);
}
EXPORT_SYMBOL(shmem_ram_vmap_cache);

void smem_free_ex(u32 addr, u32 size, u32 paddr)
{
	struct smem_phead *phead = &sipc_smem_phead;
	struct smem_pool *spool = NULL;
	struct smem_pool *pos;
	struct smem_record *recd, *next;
	unsigned long flags;

	if (!paddr)
		return;

	spin_lock_irqsave(&phead->lock, flags);
	list_for_each_entry(pos, &phead->smem_phead, smem_plist) {
		if (pos->addr == paddr)
			spool = pos;

	}
	spin_unlock_irqrestore(&phead->lock, flags);

	if (spool == NULL) {
		pr_err("smem_free_ex: pool addr 0x%x is not existed!\n", paddr);
		return;
	}

	if (size >= SMEM_ALIGN_POOLSZ)
		size = PAGE_ALIGN(size);
	else
		size = SMEM_ALCSZ_ALIGN(size, SMEM_ALIGN_BYTES);

	atomic_sub(size, &spool->used);
	gen_pool_free(spool->gen, addr, size);
	/* delete record node from list */
	spin_lock_irqsave(&spool->lock, flags);
	list_for_each_entry_safe(recd, next, &spool->smem_head, smem_list) {
		if (recd->addr == addr) {
			list_del(&recd->smem_list);
			kfree(recd);
			break;
		}
	}
	spin_unlock_irqrestore(&spool->lock, flags);
}
EXPORT_SYMBOL(smem_free_ex);

void smem_free(u32 addr, u32 size)
{
	struct smem_phead *phead = &sipc_smem_phead;

	smem_free_ex(addr, size, phead->main_pool_addr);
}
EXPORT_SYMBOL(smem_free);

#ifdef CONFIG_DEBUG_FS
static int smem_debug_show(struct seq_file *m, void *private)
{
	struct smem_phead *phead = &sipc_smem_phead;
	struct smem_pool *spool, *pos;
	struct smem_record *recd;
	u32 fsize;
	unsigned long flags;
	u32 cnt = 1;

	spin_lock_irqsave(&phead->lock, flags);
	list_for_each_entry(pos, &phead->smem_phead, smem_plist) {
		spool = pos;
		fsize = gen_pool_avail(spool->gen);

		sipc_debug_putline(m, '*', 80);
		seq_printf(m, "%d, dst:%d, name: %s, smem pool info:\n",
			   cnt++, spool->dst,
			   (smsg_ipcs[spool->dst])->name);
		seq_printf(m, "phys_addr=0x%x, total=0x%x, used=0x%x, free=0x%x\n",
			spool->addr, spool->size, spool->used.counter, fsize);
		seq_puts(m, "smem record list:\n");

		list_for_each_entry(recd, &spool->smem_head, smem_list) {
			seq_printf(m, "task %s: pid=%u, addr=0x%x, size=0x%x\n",
				recd->task->comm,
				recd->task->pid,
				recd->addr,
				recd->size);
		}
	}
	spin_unlock_irqrestore(&phead->lock, flags);
	return 0;
}

static int smem_debug_open(struct inode *inode, struct file *file)
{
	return single_open(file, smem_debug_show, inode->i_private);
}

static const struct file_operations smem_debug_fops = {
	.open = smem_debug_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

int smem_init_debugfs(void *root)
{
	if (!root)
		return -ENXIO;
	debugfs_create_file("smem", S_IRUGO,
			    (struct dentry *)root, NULL,
			    &smem_debug_fops);
	return 0;
}
EXPORT_SYMBOL_GPL(smem_init_debugfs);

#endif /* endof CONFIG_DEBUG_FS */


MODULE_AUTHOR("Chen Gaopeng");
MODULE_DESCRIPTION("SIPC/SMEM driver");
MODULE_LICENSE("GPL");

// SPDX-License-Identifier: GPL-2.0
/*
 * AMD GPU framebuffer size + SDMA v6.0 copy path for pcie_drv.
 *
 * Copyright Advanced Micro Devices, Inc. All rights reserved.
 */
#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/limits.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include "pcie_gpu_fb.h"
#include "pcie_gpu_fb_regs.h"

struct pcie_gpu_fb {
	struct pcie_dev *tdev;
	void __iomem *mmio;
	u64 mmio_len;
	int mmio_bar;

	u32 memsize_mib;
	u64 size_bytes;
	u64 fb_base; /* GPU byte address of FB start */

	u32 *ring;
	dma_addr_t ring_dma;
	u32 ring_size; /* bytes */
	u32 ring_dw;   /* dwords capacity */
	u32 wptr;      /* dword index */
	u32 seq;

	u32 *fence;
	dma_addr_t fence_dma;

	bool sdma_ready;
	struct mutex lock;
};

static u32 pcie_gpu_rr32(struct pcie_gpu_fb *fb, u32 dword_off)
{
	u64 byte_off = (u64)dword_off << 2;

	if (!fb->mmio || byte_off + 4 > fb->mmio_len)
		return 0xffffffffu;
	return readl(fb->mmio + byte_off);
}

static void pcie_gpu_wr32(struct pcie_gpu_fb *fb, u32 dword_off, u32 val)
{
	u64 byte_off = (u64)dword_off << 2;

	if (!fb->mmio || byte_off + 4 > fb->mmio_len)
		return;
	writel(val, fb->mmio + byte_off);
}

bool pcie_gpu_fb_is_amd_gpu(struct pci_dev *pdev)
{
	u8 base;
	u8 sub;

	if (!pdev || pdev->vendor != PCIE_GPU_ATI_VENDOR)
		return false;
	base = (pdev->class >> 16) & 0xff;
	sub = (pdev->class >> 8) & 0xff;
	if (base == PCIE_GPU_CLASS_DISPLAY &&
	    (sub == PCIE_GPU_SUBCLASS_VGA || sub == PCIE_GPU_SUBCLASS_OTHER))
		return true;
	if (base == PCIE_GPU_CLASS_ACCEL && sub == PCIE_GPU_SUBCLASS_VGA)
		return true;
	return false;
}

static int pcie_gpu_fb_pick_mmio_bar(struct pcie_dev *tdev)
{
	int i;
	int best = -1;
	u64 best_len = 0;

	for (i = 0; i < PCIE_BAR_COUNT; i++) {
		u32 flags = tdev->bar_flags[i];
		u64 len = tdev->bar_length[i];

		if (!(flags & PCIE_BAR_MEM) || (flags & PCIE_BAR_UPPER) ||
		    (flags & PCIE_BAR_UNIMPLEMENTED) || !len)
			continue;
		/* Prefer non-prefetchable (MMIO) BAR. */
		if (flags & PCIE_BAR_PREFETCH)
			continue;
		if (len > best_len) {
			best_len = len;
			best = i;
		}
	}
	if (best >= 0)
		return best;

	/* Fallback: any memory BAR large enough for SDMA regs. */
	for (i = 0; i < PCIE_BAR_COUNT; i++) {
		u32 flags = tdev->bar_flags[i];
		u64 len = tdev->bar_length[i];

		if (!(flags & PCIE_BAR_MEM) || (flags & PCIE_BAR_UPPER) ||
		    (flags & PCIE_BAR_UNIMPLEMENTED) || len < SZ_1M)
			continue;
		return i;
	}
	return -ENODEV;
}

static void pcie_gpu_fb_ring_write(struct pcie_gpu_fb *fb, u32 value)
{
	fb->ring[fb->wptr & (fb->ring_dw - 1)] = value;
	fb->wptr++;
}

static void pcie_gpu_fb_commit_wptr(struct pcie_gpu_fb *fb)
{
	u64 bytes = (u64)fb->wptr << 2;

	pcie_gpu_wr32(fb, PCIE_GPU_SDMA0_Q0_MINOR_PTR_UPDATE_DW, 1);
	pcie_gpu_wr32(fb, PCIE_GPU_SDMA0_Q0_RB_WPTR_DW, lower_32_bits(bytes));
	pcie_gpu_wr32(fb, PCIE_GPU_SDMA0_Q0_RB_WPTR_HI_DW, upper_32_bits(bytes));
	pcie_gpu_wr32(fb, PCIE_GPU_SDMA0_Q0_MINOR_PTR_UPDATE_DW, 0);
}

static void pcie_gpu_fb_emit_copy(struct pcie_gpu_fb *fb, u64 src, u64 dst, u32 bytes,
				 u32 src_sw, u32 dst_sw)
{
	pcie_gpu_fb_ring_write(fb, PCIE_GPU_PKT_OP(PCIE_GPU_SDMA_OP_COPY) |
					   PCIE_GPU_PKT_SUBOP(PCIE_GPU_SDMA_SUBOP_COPY_LINEAR));
	pcie_gpu_fb_ring_write(fb, bytes - 1);
	pcie_gpu_fb_ring_write(fb, PCIE_GPU_COPY_SRC_SW(src_sw) | PCIE_GPU_COPY_DST_SW(dst_sw));
	pcie_gpu_fb_ring_write(fb, lower_32_bits(src));
	pcie_gpu_fb_ring_write(fb, upper_32_bits(src));
	pcie_gpu_fb_ring_write(fb, lower_32_bits(dst));
	pcie_gpu_fb_ring_write(fb, upper_32_bits(dst));
}

static void pcie_gpu_fb_emit_fence(struct pcie_gpu_fb *fb, u32 seq)
{
	pcie_gpu_fb_ring_write(fb, PCIE_GPU_PKT_OP(PCIE_GPU_SDMA_OP_FENCE) | PCIE_GPU_FENCE_MTYPE(3) |
					   PCIE_GPU_FENCE_SYS);
	pcie_gpu_fb_ring_write(fb, lower_32_bits(fb->fence_dma));
	pcie_gpu_fb_ring_write(fb, upper_32_bits(fb->fence_dma));
	pcie_gpu_fb_ring_write(fb, seq);
}

static int pcie_gpu_fb_wait_fence(struct pcie_gpu_fb *fb, u32 seq)
{
	unsigned long timeout = jiffies + msecs_to_jiffies(PCIE_GPU_FENCE_TIMEOUT_MS);

	while (time_before(jiffies, timeout)) {
		if (READ_ONCE(*fb->fence) == seq)
			return 0;
		usleep_range(50, 100);
	}
	return -ETIMEDOUT;
}

static int pcie_gpu_fb_sdma_start(struct pcie_gpu_fb *fb)
{
	u32 rb_cntl;
	u32 rb_bufsz;
	u32 f32;

	fb->wptr = 0;
	fb->seq = 0;
	WRITE_ONCE(*fb->fence, 0);

	rb_bufsz = order_base_2(fb->ring_dw);
	rb_cntl = (rb_bufsz << PCIE_GPU_RB_SIZE_SHIFT) | PCIE_GPU_RB_PRIV |
		  PCIE_GPU_RPTR_WRITEBACK_ENABLE | PCIE_GPU_F32_WPTR_POLL_ENABLE;
	pcie_gpu_wr32(fb, PCIE_GPU_SDMA0_Q0_RB_CNTL_DW, rb_cntl);

	pcie_gpu_wr32(fb, PCIE_GPU_SDMA0_Q0_RB_RPTR_DW, 0);
	pcie_gpu_wr32(fb, PCIE_GPU_SDMA0_Q0_RB_RPTR_HI_DW, 0);
	pcie_gpu_wr32(fb, PCIE_GPU_SDMA0_Q0_RB_WPTR_DW, 0);
	pcie_gpu_wr32(fb, PCIE_GPU_SDMA0_Q0_RB_WPTR_HI_DW, 0);

	pcie_gpu_wr32(fb, PCIE_GPU_SDMA0_Q0_RB_RPTR_ADDR_HI_DW, upper_32_bits(fb->fence_dma));
	pcie_gpu_wr32(fb, PCIE_GPU_SDMA0_Q0_RB_RPTR_ADDR_LO_DW,
		      lower_32_bits(fb->fence_dma) & ~0x3u);

	pcie_gpu_wr32(fb, PCIE_GPU_SDMA0_Q0_RB_BASE_DW, lower_32_bits(fb->ring_dma >> 8));
	pcie_gpu_wr32(fb, PCIE_GPU_SDMA0_Q0_RB_BASE_HI_DW, upper_32_bits(fb->ring_dma >> 8));

	/* Doorbell unused; register wptr path. */
	pcie_gpu_wr32(fb, PCIE_GPU_SDMA0_Q0_DOORBELL_DW, 0);

	f32 = pcie_gpu_rr32(fb, PCIE_GPU_SDMA0_F32_CNTL_DW);
	if (f32 != 0xffffffffu)
		pcie_gpu_wr32(fb, PCIE_GPU_SDMA0_F32_CNTL_DW, f32 & ~PCIE_GPU_F32_HALT);

	rb_cntl |= PCIE_GPU_RB_ENABLE;
	pcie_gpu_wr32(fb, PCIE_GPU_SDMA0_Q0_RB_CNTL_DW, rb_cntl);
	return 0;
}

static void pcie_gpu_fb_sdma_stop(struct pcie_gpu_fb *fb)
{
	u32 rb_cntl;
	u32 f32;

	rb_cntl = pcie_gpu_rr32(fb, PCIE_GPU_SDMA0_Q0_RB_CNTL_DW);
	if (rb_cntl != 0xffffffffu)
		pcie_gpu_wr32(fb, PCIE_GPU_SDMA0_Q0_RB_CNTL_DW, rb_cntl & ~PCIE_GPU_RB_ENABLE);

	f32 = pcie_gpu_rr32(fb, PCIE_GPU_SDMA0_F32_CNTL_DW);
	if (f32 != 0xffffffffu)
		pcie_gpu_wr32(fb, PCIE_GPU_SDMA0_F32_CNTL_DW, f32 | PCIE_GPU_F32_HALT);
}

static bool pcie_gpu_fb_memsize_ok(u32 memsize)
{
	/* Reject empty / fault; allow up to 1 TiB reported in MiB. */
	return memsize != 0 && memsize != 0xffffffffu && memsize <= (1u << 20);
}

static int pcie_gpu_fb_read_memsize(struct pcie_gpu_fb *fb)
{
	u32 memsize;
	u32 loc;

	memsize = pcie_gpu_rr32(fb, PCIE_GPU_RCC_CONFIG_MEMSIZE_DW);
	if (!pcie_gpu_fb_memsize_ok(memsize))
		memsize = pcie_gpu_rr32(fb, PCIE_GPU_LEGACY_CONFIG_MEMSIZE_DW);
	if (!pcie_gpu_fb_memsize_ok(memsize))
		return -ENODEV;

	fb->memsize_mib = memsize;
	fb->size_bytes = (u64)memsize << 20;

	loc = pcie_gpu_rr32(fb, PCIE_GPU_GCMC_VM_FB_LOCATION_BASE_DW);
	if (loc != 0xffffffffu)
		fb->fb_base = ((u64)(loc & PCIE_GPU_FB_BASE_MASK)) << PCIE_GPU_FB_LOCATION_SHIFT;
	else
		fb->fb_base = 0;

	return 0;
}

int pcie_gpu_fb_init(struct pcie_dev *tdev)
{
	struct pcie_gpu_fb *fb;
	struct device *dev;
	int bar;
	int ret;

	if (!tdev || !tdev->pdev || !pcie_gpu_fb_is_amd_gpu(tdev->pdev))
		return 0;

	dev = &tdev->pdev->dev;
	fb = kzalloc(sizeof(*fb), GFP_KERNEL);
	if (!fb)
		return -ENOMEM;

	fb->tdev = tdev;
	mutex_init(&fb->lock);

	bar = pcie_gpu_fb_pick_mmio_bar(tdev);
	if (bar < 0) {
		ret = bar;
		goto err_free;
	}
	if (!tdev->bar_iomap[bar]) {
		ret = -ENODEV;
		goto err_free;
	}

	fb->mmio_bar = bar;
	fb->mmio = tdev->bar_iomap[bar];
	fb->mmio_len = tdev->bar_length[bar];

	ret = pcie_gpu_fb_read_memsize(fb);
	if (ret) {
		dev_warn(dev, "pcie_gpu_fb: CONFIG_MEMSIZE read failed (%d)\n", ret);
		goto err_free;
	}

	pci_set_master(tdev->pdev);

	fb->ring_size = PCIE_GPU_RING_SIZE;
	fb->ring_dw = fb->ring_size / 4;
	fb->ring = dma_alloc_coherent(dev, fb->ring_size, &fb->ring_dma, GFP_KERNEL);
	if (!fb->ring) {
		ret = -ENOMEM;
		goto err_free;
	}
	fb->fence = dma_alloc_coherent(dev, sizeof(u32), &fb->fence_dma, GFP_KERNEL);
	if (!fb->fence) {
		ret = -ENOMEM;
		goto err_ring;
	}

	ret = pcie_gpu_fb_sdma_start(fb);
	if (ret)
		goto err_fence;

	fb->sdma_ready = true;
	tdev->gpu_fb = fb;
	dev_info(dev,
		 "pcie_gpu_fb: AMD GPU FB size=%llu MiB base=%#llx SDMA ready (mmio BAR%d)\n",
		 (unsigned long long)fb->memsize_mib, (unsigned long long)fb->fb_base, bar);
	return 0;

err_fence:
	dma_free_coherent(dev, sizeof(u32), fb->fence, fb->fence_dma);
err_ring:
	dma_free_coherent(dev, fb->ring_size, fb->ring, fb->ring_dma);
err_free:
	kfree(fb);
	tdev->gpu_fb = NULL;
	return ret;
}

void pcie_gpu_fb_fini(struct pcie_dev *tdev)
{
	struct pcie_gpu_fb *fb;
	struct device *dev;

	if (!tdev || !tdev->gpu_fb)
		return;

	fb = tdev->gpu_fb;
	dev = &tdev->pdev->dev;

	mutex_lock(&fb->lock);
	if (fb->sdma_ready)
		pcie_gpu_fb_sdma_stop(fb);
	fb->sdma_ready = false;
	mutex_unlock(&fb->lock);

	if (fb->fence)
		dma_free_coherent(dev, sizeof(u32), fb->fence, fb->fence_dma);
	if (fb->ring)
		dma_free_coherent(dev, fb->ring_size, fb->ring, fb->ring_dma);

	kfree(fb);
	tdev->gpu_fb = NULL;
}

long pcie_gpu_fb_get_mem_size(struct pcie_dev *tdev, void __user *uptr)
{
	struct pcie_gpu_mem_info info;
	struct pcie_gpu_fb *fb;

	if (!tdev || !tdev->gpu_fb)
		return -ENODEV;

	fb = tdev->gpu_fb;
	memset(&info, 0, sizeof(info));
	mutex_lock(&fb->lock);
	info.memsize_mib = fb->memsize_mib;
	info.size_bytes = fb->size_bytes;
	if (fb->sdma_ready)
		info.flags |= PCIE_GPU_MEM_SDMA_READY;
	mutex_unlock(&fb->lock);

	if (copy_to_user(uptr, &info, sizeof(info)))
		return -EFAULT;
	return 0;
}

static int pcie_gpu_fb_xfer_chunk(struct pcie_gpu_fb *fb, dma_addr_t host_dma, u64 fb_addr,
				  u32 length, u32 direction)
{
	u32 seq;
	u32 src_sw;
	u32 dst_sw;
	u64 src;
	u64 dst;

	if (direction == PCIE_GPU_FB_H2D) {
		src = host_dma;
		dst = fb_addr;
		src_sw = 1;
		dst_sw = 0;
	} else {
		src = fb_addr;
		dst = host_dma;
		src_sw = 0;
		dst_sw = 1;
	}

	seq = ++fb->seq;
	WRITE_ONCE(*fb->fence, 0);
	pcie_gpu_fb_emit_copy(fb, src, dst, length, src_sw, dst_sw);
	pcie_gpu_fb_emit_fence(fb, seq);
	pcie_gpu_fb_commit_wptr(fb);
	return pcie_gpu_fb_wait_fence(fb, seq);
}

long pcie_gpu_fb_xfer(struct pcie_dev *tdev, void __user *uptr)
{
	struct pcie_gpu_fb_xfer req;
	struct pcie_gpu_fb *fb;
	struct device *dev;
	u64 remaining;
	u64 fb_off;
	u8 __user *user_ptr;
	long ret = 0;

	if (!tdev || !tdev->gpu_fb)
		return -ENODEV;

	if (copy_from_user(&req, uptr, sizeof(req)))
		return -EFAULT;

	if (req.direction != PCIE_GPU_FB_H2D && req.direction != PCIE_GPU_FB_D2H)
		return -EINVAL;
	if (!req.length || !req.host_ptr)
		return -EINVAL;
	if (req.fb_offset > U64_MAX - req.length)
		return -EINVAL;

	fb = tdev->gpu_fb;
	dev = &tdev->pdev->dev;

	mutex_lock(&fb->lock);
	if (!fb->sdma_ready) {
		ret = -ENODEV;
		goto out_unlock;
	}
	if (req.fb_offset + req.length > fb->size_bytes) {
		ret = -EFAULT;
		goto out_unlock;
	}

	remaining = req.length;
	fb_off = req.fb_offset;
	user_ptr = (u8 __user *)(uintptr_t)req.host_ptr;

	while (remaining) {
		u32 chunk = remaining > PCIE_GPU_XFER_CHUNK ? PCIE_GPU_XFER_CHUNK : (u32)remaining;
		unsigned long offset_in_page = offset_in_page((unsigned long)user_ptr);
		unsigned long first_page_bytes = PAGE_SIZE - offset_in_page;
		struct page **pages;
		int npages;
		int pinned;
		int i;
		size_t mapped = 0;

		if (chunk > first_page_bytes && offset_in_page)
			chunk = first_page_bytes;

		npages = DIV_ROUND_UP(offset_in_page + chunk, PAGE_SIZE);
		pages = kcalloc(npages, sizeof(*pages), GFP_KERNEL);
		if (!pages) {
			ret = -ENOMEM;
			break;
		}

		pinned = pin_user_pages_fast((unsigned long)user_ptr, npages,
					     req.direction == PCIE_GPU_FB_H2D ? 0 : FOLL_WRITE,
					     pages);
		if (pinned != npages) {
			if (pinned > 0)
				unpin_user_pages(pages, pinned);
			kfree(pages);
			ret = pinned < 0 ? pinned : -EFAULT;
			break;
		}

		for (i = 0; i < npages && mapped < chunk; i++) {
			dma_addr_t dma;
			u32 page_off = (i == 0) ? offset_in_page : 0;
			u32 n = min_t(u32, chunk - mapped, PAGE_SIZE - page_off);
			enum dma_data_direction dir =
				req.direction == PCIE_GPU_FB_H2D ? DMA_TO_DEVICE : DMA_FROM_DEVICE;

			dma = dma_map_page(dev, pages[i], page_off, n, dir);
			if (dma_mapping_error(dev, dma)) {
				ret = -EIO;
				break;
			}

			ret = pcie_gpu_fb_xfer_chunk(fb, dma, fb->fb_base + fb_off + mapped, n,
						    req.direction);
			dma_unmap_page(dev, dma, n, dir);
			if (ret)
				break;
			mapped += n;
		}

		unpin_user_pages(pages, pinned);
		kfree(pages);
		if (ret)
			break;

		remaining -= mapped;
		fb_off += mapped;
		user_ptr += mapped;
	}

out_unlock:
	mutex_unlock(&fb->lock);
	return ret;
}

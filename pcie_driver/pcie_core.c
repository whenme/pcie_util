// SPDX-License-Identifier: GPL-2.0
/*
 * pcie_drv - PCI backend demo for the PCI interconnect.
 *
 * User-facing tree is /dev/pcie/<bdf>/{vendor,device,class,config,...}
 * via pciefs (see pcie_fs.c). This file owns the pci_driver, config/BAR/IRQ
 * helpers, and bind/unbind for lab ownership of a function.
 *
 * Copyright Advanced Micro Devices, Inc. All rights reserved.
 */

#include <linux/version.h>
#include <linux/aperture.h>
#include <linux/atomic.h>
#include <linux/cred.h>
#include <linux/fs.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pci.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/uidgid.h>
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 12, 0)
#include <linux/unaligned.h>
#else
#include <asm/unaligned.h>
#endif
#include <linux/wait.h>

#include "pcie_internal.h"
#include "pcie_gpu_fb.h"
#include "pcie_gpu_fb_regs.h"

/* Newer kernels renamed PCI_IRQ_LEGACY to PCI_IRQ_INTX; some dropped the alias. */
#ifndef PCI_IRQ_INTX
#define PCI_IRQ_INTX PCI_IRQ_LEGACY
#endif

static unsigned int vendor_id;
static unsigned int device_id = 0xffffffff;
static int bus_master;
static bool auto_bind_gpu = true;
int allow_bar_cfg_write;
int pcie_gid;

module_param(vendor_id, uint, 0444);
MODULE_PARM_DESC(vendor_id, "PCI vendor id to bind at load; 0 binds nothing");
module_param(device_id, uint, 0444);
MODULE_PARM_DESC(device_id, "PCI device id to bind; 0xffffffff is any device");
module_param(bus_master, int, 0644);
MODULE_PARM_DESC(bus_master, "Set bus master in probe (default 0)");
module_param(auto_bind_gpu, bool, 0444);
MODULE_PARM_DESC(auto_bind_gpu,
		 "Auto-bind unbound AMD GPU display/accel functions at load (default Y)");
module_param(allow_bar_cfg_write, int, 0644);
MODULE_PARM_DESC(allow_bar_cfg_write, "Allow configuration writes that cover BAR registers");
module_param(pcie_gid, int, 0644);
MODULE_PARM_DESC(pcie_gid, "Group id allowed to open config/ctl/resource in addition to CAP_SYS_RAWIO");

bool pcie_allowed(void)
{
	if (capable(CAP_SYS_RAWIO))
		return true;
	if (pcie_gid > 0 && in_group_p(KGIDT_INIT(pcie_gid)))
		return true;
	return false;
}

static void pcie_record_bars(struct pcie_dev *tdev)
{
	struct pci_dev *pdev = tdev->pdev;
	bool upper = false;
	int i;

	for (i = 0; i < PCIE_BAR_COUNT; i++) {
		unsigned long flags;
		u32 out = 0;

		if (upper) {
			tdev->bar_flags[i] = PCIE_BAR_UPPER;
			upper = false;
			continue;
		}

		flags = pci_resource_flags(pdev, i);
		tdev->bar_start[i] = pci_resource_start(pdev, i);
		tdev->bar_length[i] = pci_resource_len(pdev, i);
		if (!flags || !tdev->bar_length[i]) {
			tdev->bar_flags[i] = PCIE_BAR_UNIMPLEMENTED;
			tdev->bar_start[i] = 0;
			tdev->bar_length[i] = 0;
			continue;
		}

		if (flags & IORESOURCE_IO)
			out |= PCIE_BAR_IO;
		if (flags & IORESOURCE_MEM)
			out |= PCIE_BAR_MEM;
		if (flags & IORESOURCE_MEM_64)
			out |= PCIE_BAR_64;
		if (flags & IORESOURCE_PREFETCH)
			out |= PCIE_BAR_PREFETCH;
		if (flags & IORESOURCE_READONLY)
			out |= PCIE_BAR_READONLY;
		tdev->bar_flags[i] = out;

		if ((flags & IORESOURCE_MEM) && (flags & IORESOURCE_MEM_64))
			upper = true;

		if (flags & IORESOURCE_MEM) {
			tdev->bar_iomap[i] = pci_iomap(pdev, i, 0);
			if (!tdev->bar_iomap[i])
				dev_warn(&pdev->dev, "pci_iomap failed for BAR %d\n", i);
		}
	}
}

static bool pcie_cfg_width_ok(u32 offset, u32 width, u32 cfg_size)
{
	if (width != 1 && width != 2 && width != 4)
		return false;
	if (offset & (width - 1))
		return false;
	if (offset > cfg_size || width > cfg_size - offset)
		return false;
	return true;
}

bool pcie_cfg_write_denied_pdev(struct pci_dev *pdev, u8 hdr_type, bool allow_bar,
			       u64 pos, u64 count)
{
	u64 bar_lo;
	u64 bar_hi;
	u64 rom;

	(void)pdev;
	if (allow_bar || allow_bar_cfg_write)
		return false;

	if (hdr_type == PCI_HEADER_TYPE_BRIDGE) {
		bar_lo = 0x10;
		bar_hi = 0x18;
		rom = 0x38;
	} else {
		bar_lo = 0x10;
		bar_hi = 0x28;
		rom = 0x30;
	}

	if (pos < bar_hi && pos + count > bar_lo)
		return true;
	if (pos < rom + 4 && pos + count > rom)
		return true;
	return false;
}

bool pcie_cfg_write_denied(struct pcie_dev *tdev, u64 pos, u64 count)
{
	return pcie_cfg_write_denied_pdev(tdev->pdev, tdev->hdr_type, tdev->allow_bar_write, pos,
					 count);
}

int pcie_cfg_read_bytes_pdev(struct pci_dev *pdev, u32 offset, u8 *dst, u32 count)
{
	u32 i;
	int ret = 0;

	for (i = 0; i < count; i++) {
		ret = pci_read_config_byte(pdev, offset + i, &dst[i]);
		if (ret)
			break;
	}
	return ret ? -EIO : 0;
}

int pcie_cfg_write_bytes_pdev(struct pci_dev *pdev, u32 offset, const u8 *src, u32 count,
			     u8 hdr_type, bool allow_bar)
{
	u32 i;
	int ret = 0;

	if (pcie_cfg_write_denied_pdev(pdev, hdr_type, allow_bar, offset, count))
		return -EPERM;

	for (i = 0; i < count; i++) {
		ret = pci_write_config_byte(pdev, offset + i, src[i]);
		if (ret)
			break;
	}
	return ret ? -EIO : 0;
}

int pcie_cfg_read_width(struct pcie_dev *tdev, u32 offset, u32 width, u32 *value)
{
	int ret;

	if (!pcie_cfg_width_ok(offset, width, tdev->cfg_size))
		return -EINVAL;

	mutex_lock(&tdev->lock);
	switch (width) {
	case 1: {
		u8 v;

		ret = pci_read_config_byte(tdev->pdev, offset, &v);
		*value = v;
		break;
	}
	case 2: {
		u16 v;

		ret = pci_read_config_word(tdev->pdev, offset, &v);
		*value = v;
		break;
	}
	default: {
		u32 v;

		ret = pci_read_config_dword(tdev->pdev, offset, &v);
		*value = v;
		break;
	}
	}
	mutex_unlock(&tdev->lock);
	return ret ? -EIO : 0;
}

int pcie_cfg_write_width(struct pcie_dev *tdev, u32 offset, u32 width, u32 value)
{
	int ret;

	if (!pcie_cfg_width_ok(offset, width, tdev->cfg_size))
		return -EINVAL;
	if (pcie_cfg_write_denied(tdev, offset, width))
		return -EPERM;

	mutex_lock(&tdev->lock);
	switch (width) {
	case 1:
		ret = pci_write_config_byte(tdev->pdev, offset, (u8)value);
		break;
	case 2:
		ret = pci_write_config_word(tdev->pdev, offset, (u16)value);
		break;
	default:
		ret = pci_write_config_dword(tdev->pdev, offset, value);
		break;
	}
	mutex_unlock(&tdev->lock);
	return ret ? -EIO : 0;
}

static int pcie_pio_read(u16 port, u32 width, u32 *value)
{
#if defined(CONFIG_X86)
	switch (width) {
	case 1:
		*value = inb(port);
		return 0;
	case 2:
		*value = inw(port);
		return 0;
	case 4:
		*value = inl(port);
		return 0;
	default:
		return -EINVAL;
	}
#else
	(void)port;
	(void)width;
	(void)value;
	return -ENODEV;
#endif
}

static int pcie_pio_write(u16 port, u32 width, u32 value)
{
#if defined(CONFIG_X86)
	switch (width) {
	case 1:
		outb((u8)value, port);
		return 0;
	case 2:
		outw((u16)value, port);
		return 0;
	case 4:
		outl(value, port);
		return 0;
	default:
		return -EINVAL;
	}
#else
	(void)port;
	(void)width;
	(void)value;
	return -ENODEV;
#endif
}

int pcie_port_access(struct pcie_dev *tdev, struct pcie_port *req, bool is_write)
{
	u64 start;
	u64 length;
	u64 port;
	int ret;

	if (req->bar >= PCIE_BAR_COUNT)
		return -EINVAL;
	if (req->width != 1 && req->width != 2 && req->width != 4)
		return -EINVAL;
	if (req->offset & (req->width - 1))
		return -EINVAL;
	if (!(tdev->bar_flags[req->bar] & PCIE_BAR_IO))
		return -ENODEV;

	start = tdev->bar_start[req->bar];
	length = tdev->bar_length[req->bar];
	if (req->offset > length || req->width > length - req->offset)
		return -EFAULT;
	port = start + req->offset;
	if (port > 0xffff)
		return -EFAULT;

	mutex_lock(&tdev->lock);
	if (is_write)
		ret = pcie_pio_write((u16)port, req->width, req->value);
	else
		ret = pcie_pio_read((u16)port, req->width, &req->value);
	mutex_unlock(&tdev->lock);
	return ret;
}

void pcie_irq_wake_all(struct pcie_dev *tdev)
{
	int i;

	for (i = 0; i < PCIE_MAX_IRQ; i++)
		wake_up_interruptible(&tdev->vec[i].wq);
}

void pcie_irq_free(struct pcie_dev *tdev)
{
	int i;

	if (!tdev->irq_active && tdev->nr_vec == 0)
		return;

	tdev->irq_active = false;
	pcie_irq_wake_all(tdev);

	for (i = 0; i < tdev->nr_vec; i++) {
		if (!tdev->vec[i].requested)
			continue;
		free_irq(pci_irq_vector(tdev->pdev, i), &tdev->vec[i]);
		tdev->vec[i].requested = false;
		atomic_set(&tdev->vec[i].count, 0);
	}
	pci_free_irq_vectors(tdev->pdev);
	tdev->nr_vec = 0;
	tdev->irq_mode = 0;
}

static irqreturn_t pcie_irq(int irq, void *data)
{
	struct pcie_vec *vec = data;

	(void)irq;
	atomic_inc(&vec->count);
	wake_up_interruptible(&vec->wq);
	return IRQ_HANDLED;
}

int pcie_irq_alloc(struct pcie_dev *tdev, struct pcie_irq_alloc *req)
{
	unsigned int preference[3];
	unsigned int npref = 0;
	unsigned int flags = 0;
	unsigned int want;
	int got = -EINVAL;
	unsigned int i;
	int ret;

	if (req->mode & PCIE_IRQ_MSIX)
		preference[npref++] = PCI_IRQ_MSIX;
	if (req->mode & PCIE_IRQ_MSI)
		preference[npref++] = PCI_IRQ_MSI;
	if (req->mode & PCIE_IRQ_LEGACY)
		preference[npref++] = PCI_IRQ_INTX;
	if (npref == 0) {
		preference[0] = PCI_IRQ_MSIX;
		preference[1] = PCI_IRQ_MSI;
		preference[2] = PCI_IRQ_INTX;
		npref = 3;
	}

	want = req->count ? req->count : 1;
	if (want > PCIE_MAX_IRQ)
		want = PCIE_MAX_IRQ;

	mutex_lock(&tdev->lock);
	if (tdev->irq_active)
		pcie_irq_free(tdev);

	for (i = 0; i < npref; i++) {
		flags |= preference[i];
		got = pci_alloc_irq_vectors(tdev->pdev, 1, want, flags);
		if (got > 0)
			break;
	}
	if (got < 0) {
		mutex_unlock(&tdev->lock);
		return got;
	}

	tdev->nr_vec = got;
	tdev->irq_mode = flags;
	for (i = 0; i < (unsigned int)got; i++) {
		unsigned long irq_flags = 0;
		int virq = pci_irq_vector(tdev->pdev, i);

		if (!(flags & (PCI_IRQ_MSIX | PCI_IRQ_MSI)) ||
		    (!tdev->pdev->msix_enabled && !tdev->pdev->msi_enabled))
			irq_flags = IRQF_SHARED;

		ret = request_irq(virq, pcie_irq, irq_flags, "pcie_drv", &tdev->vec[i]);
		if (ret) {
			while (i > 0) {
				i--;
				free_irq(pci_irq_vector(tdev->pdev, i), &tdev->vec[i]);
				tdev->vec[i].requested = false;
			}
			pci_free_irq_vectors(tdev->pdev);
			tdev->nr_vec = 0;
			mutex_unlock(&tdev->lock);
			return ret;
		}
		tdev->vec[i].requested = true;
		req->vector[i] = i;
	}

	tdev->irq_active = true;
	req->count = got;
	req->flags = 0;
	if (!tdev->pdev->msix_enabled && !tdev->pdev->msi_enabled)
		req->flags |= PCIE_IRQ_F_SHARED;
	mutex_unlock(&tdev->lock);
	return 0;
}

int pcie_irq_wait(struct pcie_dev *tdev, struct pcie_irq_wait *req)
{
	struct pcie_vec *vec;
	int ret;

	if (req->vector >= PCIE_MAX_IRQ)
		return -EINVAL;

	mutex_lock(&tdev->lock);
	if (!tdev->irq_active || req->vector >= (u32)tdev->nr_vec ||
	    !tdev->vec[req->vector].requested) {
		mutex_unlock(&tdev->lock);
		return -EINVAL;
	}
	vec = &tdev->vec[req->vector];
	mutex_unlock(&tdev->lock);

	if (req->timeout_ms == 0) {
		ret = wait_event_interruptible(vec->wq,
					       atomic_read(&vec->count) != req->last_seen ||
						       !tdev->irq_active || tdev->removing);
	} else {
		ret = wait_event_interruptible_timeout(vec->wq,
						       atomic_read(&vec->count) != req->last_seen ||
							       !tdev->irq_active || tdev->removing,
						       msecs_to_jiffies(req->timeout_ms));
		if (ret == 0)
			return -ETIMEDOUT;
		if (ret > 0)
			ret = 0;
	}
	if (ret)
		return ret;
	if (!tdev->irq_active || tdev->removing)
		return -ENODEV;

	req->count = atomic_read(&vec->count);
	return 0;
}

void pcie_fill_info_pdev(struct pci_dev *pdev, struct pcie_info *info)
{
	u8 hdr_type = pdev->hdr_type & 0x7f;

	memset(info, 0, sizeof(*info));
	info->domain = (u16)pci_domain_nr(pdev->bus);
	info->bus = pdev->bus->number;
	info->dev = PCI_SLOT(pdev->devfn);
	info->func = PCI_FUNC(pdev->devfn);
	info->header_type = hdr_type;
	info->vendor = pdev->vendor;
	info->device_id = pdev->device;
	info->revision = pdev->revision;
	info->class_code = pdev->class & 0xffffff;
	info->numa_node = dev_to_node(&pdev->dev);
	info->config_size = pdev->cfg_size ? pdev->cfg_size : 256;

	if (hdr_type == PCI_HEADER_TYPE_BRIDGE) {
		u8 secondary = 0;
		u8 subordinate = 0;

		if (!pci_read_config_byte(pdev, PCI_SECONDARY_BUS, &secondary))
			info->secondary_bus = secondary;
		if (!pci_read_config_byte(pdev, PCI_SUBORDINATE_BUS, &subordinate))
			info->subordinate_bus = subordinate;
	}
}

void pcie_fill_info(struct pcie_dev *tdev, struct pcie_info *info)
{
	pcie_fill_info_pdev(tdev->pdev, info);
	info->config_size = tdev->cfg_size;
	info->header_type = tdev->hdr_type;
}

int pcie_open_owned(struct pcie_dev *tdev, struct file *filp)
{
	int ret = 0;

	if (!tdev)
		return -ENODEV;

	mutex_lock(&tdev->open_lock);
	if (!tdev->ready || tdev->removing) {
		ret = -ENODEV;
		goto out;
	}
	if ((filp->f_flags & O_EXCL) && atomic_read(&tdev->open_count)) {
		ret = -EBUSY;
		goto out;
	}
	if (tdev->exclusive) {
		ret = -EBUSY;
		goto out;
	}
	if (filp->f_flags & O_EXCL)
		tdev->exclusive = true;
	atomic_inc(&tdev->open_count);
out:
	mutex_unlock(&tdev->open_lock);
	return ret;
}

void pcie_release_owned(struct pcie_dev *tdev, struct file *filp)
{
	(void)filp;
	if (!tdev)
		return;

	mutex_lock(&tdev->open_lock);
	if (atomic_dec_and_test(&tdev->open_count)) {
		tdev->exclusive = false;
		wake_up(&tdev->close_wq);
	}
	mutex_unlock(&tdev->open_lock);
}

ssize_t pcie_mmio_rw(u64 phys_start, u64 length, u32 flags, char __user *buf,
			size_t count, loff_t *ppos, bool is_write)
{
	u64 offset;
	size_t todo;
	size_t done = 0;
	u8 *kbuf;
	ssize_t ret = 0;

	if (!phys_start || !length)
		return -ENODEV;
	if (!(flags & PCIE_BAR_MEM))
		return -ENODEV;
	if (is_write && (flags & PCIE_BAR_READONLY))
		return -EPERM;

	offset = *ppos;
	if (offset >= length)
		return 0;
	todo = count;
	if (todo > length - offset)
		todo = length - offset;
	if (!todo)
		return 0;

	kbuf = kmalloc(PAGE_SIZE, GFP_KERNEL);
	if (!kbuf)
		return -ENOMEM;

	/*
	 * Map one page at a time so large GPU BARs do not need a full ioremap
	 * and so access works without binding/claiming the PCI function.
	 */
	while (done < todo) {
		u64 cur = phys_start + offset + done;
		unsigned long page_off = cur & (PAGE_SIZE - 1);
		size_t chunk = todo - done;
		void __iomem *map;

		if (chunk > PAGE_SIZE - page_off)
			chunk = PAGE_SIZE - page_off;

		map = ioremap(cur & PAGE_MASK, PAGE_SIZE);
		if (!map) {
			ret = done ? (ssize_t)done : -ENOMEM;
			break;
		}

		if (is_write) {
			if (copy_from_user(kbuf, buf + done, chunk)) {
				iounmap(map);
				ret = done ? (ssize_t)done : -EFAULT;
				break;
			}
			memcpy_toio(map + page_off, kbuf, chunk);
		} else {
			memcpy_fromio(kbuf, map + page_off, chunk);
			if (copy_to_user(buf + done, kbuf, chunk)) {
				iounmap(map);
				ret = done ? (ssize_t)done : -EFAULT;
				break;
			}
		}
		iounmap(map);
		done += chunk;
	}

	if (!ret) {
		*ppos = offset + done;
		ret = done;
	}
	kfree(kbuf);
	return ret;
}

ssize_t pcie_pio_region_rw(u64 io_start, u64 length, char __user *buf, size_t count,
			      loff_t *ppos, bool is_write)
{
	u64 offset;
	size_t done = 0;
	ssize_t ret = 0;

	if (!length)
		return -ENODEV;

	offset = *ppos;
	if (offset >= length)
		return 0;
	if (count > length - offset)
		count = length - offset;

	while (done < count) {
		u64 port = io_start + offset + done;
		u32 width;
		u32 value = 0;
		u8 tmp[4];

		if (port > 0xffff) {
			ret = done ? (ssize_t)done : -EFAULT;
			break;
		}

		if (((offset + done) & 3) == 0 && count - done >= 4)
			width = 4;
		else if (((offset + done) & 1) == 0 && count - done >= 2)
			width = 2;
		else
			width = 1;

		if (is_write) {
			if (copy_from_user(tmp, buf + done, width)) {
				ret = done ? (ssize_t)done : -EFAULT;
				break;
			}
			if (width == 4)
				value = get_unaligned_le32(tmp);
			else if (width == 2)
				value = get_unaligned_le16(tmp);
			else
				value = tmp[0];
			ret = pcie_pio_write((u16)port, width, value);
			if (ret) {
				ret = done ? (ssize_t)done : ret;
				break;
			}
		} else {
			ret = pcie_pio_read((u16)port, width, &value);
			if (ret) {
				ret = done ? (ssize_t)done : ret;
				break;
			}
			if (width == 4)
				put_unaligned_le32(value, tmp);
			else if (width == 2)
				put_unaligned_le16((u16)value, tmp);
			else
				tmp[0] = (u8)value;
			if (copy_to_user(buf + done, tmp, width)) {
				ret = done ? (ssize_t)done : -EFAULT;
				break;
			}
		}
		done += width;
		ret = 0;
	}

	if (!ret) {
		*ppos = offset + done;
		ret = done;
	}
	return ret;
}

int pcie_mmap_bar_phys(u64 start, u64 length, u32 flags, struct vm_area_struct *vma,
		       bool write_combine)
{
	unsigned long page_index = vma->vm_pgoff;
	resource_size_t phys;
	unsigned long pfn;
	unsigned long map_len;
	u64 byte_off;

	if (!(flags & PCIE_BAR_MEM))
		return -ENODEV;
	if (!start || !length)
		return -ENODEV;
	if ((flags & PCIE_BAR_READONLY) && (vma->vm_flags & VM_WRITE))
		return -EPERM;
	/* Reject WC maps of non-prefetchable BARs (uncached-only regions). */
	if (write_combine && !(flags & PCIE_BAR_PREFETCH))
		return -EINVAL;

	map_len = vma->vm_end - vma->vm_start;
	byte_off = (u64)page_index * PAGE_SIZE;
	if (byte_off >= length)
		return -EFAULT;
	/* Reject start+length wrap before forming the page-aligned end bound. */
	if (length > ~(u64)0 - start)
		return -EFAULT;

	phys = start + byte_off;
	{
		u64 map_base = phys & PAGE_MASK;
		u64 bar_end_aligned = (start + length + PAGE_SIZE - 1) & PAGE_MASK;

		/*
		 * Subtraction form avoids overflow when map_base + map_len wraps.
		 * bar_end_aligned may extend to the next page past a non-aligned
		 * BAR end (same as sysfs resource mmap).
		 */
		if (map_base > bar_end_aligned || map_len > bar_end_aligned - map_base)
			return -EFAULT;
	}
	pfn = phys >> PAGE_SHIFT;

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 3, 0)
	vm_flags_set(vma, VM_IO | VM_DONTEXPAND | VM_DONTDUMP);
#else
	vma->vm_flags |= VM_IO | VM_DONTEXPAND | VM_DONTDUMP;
#endif
	vma->vm_page_prot = write_combine ? pgprot_writecombine(vma->vm_page_prot) :
					    pgprot_noncached(vma->vm_page_prot);

	return io_remap_pfn_range(vma, vma->vm_start, pfn, map_len, vma->vm_page_prot);
}

int pcie_owned_mmap_bar(struct pcie_dev *tdev, struct vm_area_struct *vma,
			unsigned int bar, bool write_combine)
{
	if (!tdev || tdev->removing)
		return -ENODEV;
	if (bar >= PCIE_BAR_COUNT)
		return -EINVAL;
	return pcie_mmap_bar_phys(tdev->bar_start[bar], tdev->bar_length[bar],
				  tdev->bar_flags[bar], vma, write_combine);
}

long pcie_owned_ioctl(struct pcie_dev *tdev, unsigned int cmd, unsigned long arg)
{
	void __user *uptr = (void __user *)arg;
	int ret;

	if (!tdev || tdev->removing)
		return -ENODEV;

	switch (cmd) {
	case PCIE_GET_INFO: {
		struct pcie_info info;

		pcie_fill_info(tdev, &info);
		if (copy_to_user(uptr, &info, sizeof(info)))
			return -EFAULT;
		return 0;
	}
	case PCIE_GET_BARS: {
		struct pcie_bars bars;
		int i;

		memset(&bars, 0, sizeof(bars));
		for (i = 0; i < PCIE_BAR_COUNT; i++) {
			bars.bar[i].flags = tdev->bar_flags[i];
			bars.bar[i].start = tdev->bar_start[i];
			bars.bar[i].length = tdev->bar_length[i];
		}
		if (copy_to_user(uptr, &bars, sizeof(bars)))
			return -EFAULT;
		return 0;
	}
	case PCIE_CFG_READ: {
		struct pcie_cfg cfg;

		if (copy_from_user(&cfg, uptr, sizeof(cfg)))
			return -EFAULT;
		ret = pcie_cfg_read_width(tdev, cfg.offset, cfg.width, &cfg.value);
		if (ret)
			return ret;
		if (copy_to_user(uptr, &cfg, sizeof(cfg)))
			return -EFAULT;
		return 0;
	}
	case PCIE_CFG_WRITE: {
		struct pcie_cfg cfg;

		if (copy_from_user(&cfg, uptr, sizeof(cfg)))
			return -EFAULT;
		return pcie_cfg_write_width(tdev, cfg.offset, cfg.width, cfg.value);
	}
	case PCIE_IO_READ: {
		struct pcie_port port;

		if (copy_from_user(&port, uptr, sizeof(port)))
			return -EFAULT;
		ret = pcie_port_access(tdev, &port, false);
		if (ret)
			return ret;
		if (copy_to_user(uptr, &port, sizeof(port)))
			return -EFAULT;
		return 0;
	}
	case PCIE_IO_WRITE: {
		struct pcie_port port;

		if (copy_from_user(&port, uptr, sizeof(port)))
			return -EFAULT;
		return pcie_port_access(tdev, &port, true);
	}
	case PCIE_IRQ_ALLOC: {
		struct pcie_irq_alloc alloc;

		if (copy_from_user(&alloc, uptr, sizeof(alloc)))
			return -EFAULT;
		memset(alloc.vector, 0, sizeof(alloc.vector));
		ret = pcie_irq_alloc(tdev, &alloc);
		if (ret)
			return ret;
		if (copy_to_user(uptr, &alloc, sizeof(alloc)))
			return -EFAULT;
		return 0;
	}
	case PCIE_IRQ_FREE:
		mutex_lock(&tdev->lock);
		pcie_irq_free(tdev);
		mutex_unlock(&tdev->lock);
		return 0;
	case PCIE_IRQ_WAIT: {
		struct pcie_irq_wait wait;

		if (copy_from_user(&wait, uptr, sizeof(wait)))
			return -EFAULT;
		ret = pcie_irq_wait(tdev, &wait);
		if (ret)
			return ret;
		if (copy_to_user(uptr, &wait, sizeof(wait)))
			return -EFAULT;
		return 0;
	}
	case PCIE_SET_MASTER: {
		struct pcie_master master;

		if (copy_from_user(&master, uptr, sizeof(master)))
			return -EFAULT;
		mutex_lock(&tdev->lock);
		if (master.enable)
			pci_set_master(tdev->pdev);
		else
			pci_clear_master(tdev->pdev);
		mutex_unlock(&tdev->lock);
		return 0;
	}
	case PCIE_GET_GPU_MEM_SIZE:
		return pcie_gpu_fb_get_mem_size(tdev, uptr);
	case PCIE_GPU_FB_XFER:
		return pcie_gpu_fb_xfer(tdev, uptr);
	default:
		return -ENOTTY;
	}
}

long pcie_pdev_ioctl(struct pci_dev *pdev, u8 hdr_type, u32 cfg_size, bool allow_bar,
		     const u32 *bar_flags, const u64 *bar_start, const u64 *bar_length,
		     unsigned int cmd, unsigned long arg)
{
	void __user *uptr = (void __user *)arg;
	int ret;

	if (!pdev || !bar_flags || !bar_start || !bar_length)
		return -ENODEV;

	switch (cmd) {
	case PCIE_GET_INFO: {
		struct pcie_info info;

		pcie_fill_info_pdev(pdev, &info);
		if (copy_to_user(uptr, &info, sizeof(info)))
			return -EFAULT;
		return 0;
	}
	case PCIE_GET_BARS: {
		struct pcie_bars bars;
		int i;

		memset(&bars, 0, sizeof(bars));
		for (i = 0; i < PCIE_BAR_COUNT; i++) {
			bars.bar[i].flags = bar_flags[i];
			bars.bar[i].start = bar_start[i];
			bars.bar[i].length = bar_length[i];
		}
		if (copy_to_user(uptr, &bars, sizeof(bars)))
			return -EFAULT;
		return 0;
	}
	case PCIE_CFG_READ: {
		struct pcie_cfg cfg;
		u8 tmp[4];

		if (copy_from_user(&cfg, uptr, sizeof(cfg)))
			return -EFAULT;
		if (!pcie_cfg_width_ok(cfg.offset, cfg.width, cfg_size))
			return -EINVAL;
		ret = pcie_cfg_read_bytes_pdev(pdev, cfg.offset, tmp, cfg.width);
		if (ret)
			return ret;
		if (cfg.width == 1)
			cfg.value = tmp[0];
		else if (cfg.width == 2)
			cfg.value = get_unaligned_le16(tmp);
		else
			cfg.value = get_unaligned_le32(tmp);
		if (copy_to_user(uptr, &cfg, sizeof(cfg)))
			return -EFAULT;
		return 0;
	}
	case PCIE_CFG_WRITE: {
		struct pcie_cfg cfg;
		u8 tmp[4];

		if (copy_from_user(&cfg, uptr, sizeof(cfg)))
			return -EFAULT;
		if (!pcie_cfg_width_ok(cfg.offset, cfg.width, cfg_size))
			return -EINVAL;
		if (cfg.width == 1)
			tmp[0] = (u8)cfg.value;
		else if (cfg.width == 2)
			put_unaligned_le16((u16)cfg.value, tmp);
		else
			put_unaligned_le32(cfg.value, tmp);
		return pcie_cfg_write_bytes_pdev(pdev, cfg.offset, tmp, cfg.width, hdr_type,
						 allow_bar);
	}
	case PCIE_IO_READ:
	case PCIE_IO_WRITE: {
		struct pcie_port port;
		u64 start;
		u64 length;
		u64 io_port;
		bool is_write = (cmd == PCIE_IO_WRITE);

		if (copy_from_user(&port, uptr, sizeof(port)))
			return -EFAULT;
		if (port.bar >= PCIE_BAR_COUNT)
			return -EINVAL;
		if (port.width != 1 && port.width != 2 && port.width != 4)
			return -EINVAL;
		if (port.offset & (port.width - 1))
			return -EINVAL;
		if (!(bar_flags[port.bar] & PCIE_BAR_IO))
			return -ENODEV;
		start = bar_start[port.bar];
		length = bar_length[port.bar];
		if (port.offset > length || port.width > length - port.offset)
			return -EFAULT;
		io_port = start + port.offset;
		if (io_port > 0xffff)
			return -EFAULT;
		if (is_write)
			ret = pcie_pio_write((u16)io_port, port.width, port.value);
		else
			ret = pcie_pio_read((u16)io_port, port.width, &port.value);
		if (ret)
			return ret;
		if (!is_write && copy_to_user(uptr, &port, sizeof(port)))
			return -EFAULT;
		return 0;
	}
	case PCIE_SET_MASTER: {
		struct pcie_master master;

		if (copy_from_user(&master, uptr, sizeof(master)))
			return -EFAULT;
		if (master.enable)
			pci_set_master(pdev);
		else
			pci_clear_master(pdev);
		return 0;
	}
	case PCIE_IRQ_ALLOC:
	case PCIE_IRQ_FREE:
	case PCIE_IRQ_WAIT:
		/* IRQ allocation needs a bound pci_driver probe path. */
		return -ENODEV;
	case PCIE_GET_GPU_MEM_SIZE:
	case PCIE_GPU_FB_XFER:
		/* GPU FB-DMA needs a bound AMD GPU function. */
		return -ENODEV;
	default:
		return -ENOTTY;
	}
}

static void pcie_iounmap_all(struct pcie_dev *tdev)
{
	int i;

	for (i = 0; i < PCIE_BAR_COUNT; i++) {
		if (!tdev->bar_iomap[i])
			continue;
		pci_iounmap(tdev->pdev, tdev->bar_iomap[i]);
		tdev->bar_iomap[i] = NULL;
	}
}

static int pcie_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	struct pcie_dev *tdev;
	int ret;
	int i;

	(void)id;

	/*
	 * BOOTFB / simpledrm often reserve the large prefetchable FB BAR.
	 * Drop those apertures before pci_request_regions so AMD GPU bind works.
	 */
	if (pcie_gpu_fb_is_amd_gpu(pdev)) {
		ret = aperture_remove_conflicting_pci_devices(pdev, "pcie_drv");
		if (ret)
			dev_warn(&pdev->dev,
				 "aperture_remove_conflicting_pci_devices failed: %d\n", ret);
	}

	ret = pci_enable_device(pdev);
	if (ret)
		return ret;

	ret = pci_request_regions(pdev, "pcie_drv");
	if (ret)
		goto err_disable;

	if (bus_master)
		pci_set_master(pdev);

	tdev = devm_kzalloc(&pdev->dev, sizeof(*tdev), GFP_KERNEL);
	if (!tdev) {
		ret = -ENOMEM;
		goto err_regions;
	}

	tdev->pdev = pdev;
	tdev->hdr_type = pdev->hdr_type & 0x7f;
	tdev->cfg_size = pdev->cfg_size ? pdev->cfg_size : 256;
	tdev->allow_bar_write = allow_bar_cfg_write;
	mutex_init(&tdev->lock);
	mutex_init(&tdev->open_lock);
	init_waitqueue_head(&tdev->close_wq);
	atomic_set(&tdev->open_count, 0);
	for (i = 0; i < PCIE_MAX_IRQ; i++) {
		init_waitqueue_head(&tdev->vec[i].wq);
		atomic_set(&tdev->vec[i].count, 0);
	}

	if (strscpy(tdev->name, pci_name(pdev), sizeof(tdev->name)) < 0) {
		ret = -ENAMETOOLONG;
		goto err_regions;
	}

	pcie_record_bars(tdev);
	pci_set_drvdata(pdev, tdev);
	tdev->ready = true;

	ret = pcie_gpu_fb_init(tdev);
	if (ret)
		dev_warn(&pdev->dev, "pcie_gpu_fb_init failed: %d (PCI path still available)\n",
			 ret);

	ret = pciefs_bind_owned(tdev);
	if (ret)
		goto err_iomap;

	dev_info(&pdev->dev, "pcie_drv bound; owned files under /dev/pcie/%s\n", tdev->name);
	return 0;

err_iomap:
	tdev->ready = false;
	pcie_gpu_fb_fini(tdev);
	pcie_iounmap_all(tdev);
	pci_set_drvdata(pdev, NULL);
err_regions:
	pci_release_regions(pdev);
err_disable:
	pci_disable_device(pdev);
	return ret;
}

static void pcie_remove(struct pci_dev *pdev)
{
	struct pcie_dev *tdev = pci_get_drvdata(pdev);

	if (!tdev)
		return;

	tdev->ready = false;
	tdev->removing = true;
	pcie_irq_wake_all(tdev);
	wait_event(tdev->close_wq, atomic_read(&tdev->open_count) == 0);

	pciefs_unbind_owned(tdev);

	mutex_lock(&tdev->lock);
	pcie_irq_free(tdev);
	mutex_unlock(&tdev->lock);

	pcie_gpu_fb_fini(tdev);
	pcie_iounmap_all(tdev);
	pci_release_regions(pdev);
	pci_disable_device(pdev);
	pci_set_drvdata(pdev, NULL);
}

static const struct pci_device_id pcie_id_table[] = {
	{ 0, }
};
MODULE_DEVICE_TABLE(pci, pcie_id_table);

static struct pci_driver pcie_driver = {
	.name = "pcie_drv",
	.id_table = pcie_id_table,
	.probe = pcie_probe,
	.remove = pcie_remove,
};

/*
 * Claim unbound AMD GPU functions (display VGA/other or accel VGA) so
 * PCIE_GET_GPU_MEM_SIZE / PCIE_GPU_FB_XFER work without a manual new_id/bind.
 * Does not steal devices already owned by amdgpu or another driver.
 */
static void pcie_auto_bind_amd_gpus(void)
{
	struct pci_dev *pdev = NULL;

	while ((pdev = pci_get_device(PCIE_GPU_ATI_VENDOR, PCI_ANY_ID, pdev))) {
		int ret;

		if (!pcie_gpu_fb_is_amd_gpu(pdev))
			continue;
		if (pdev->dev.driver) {
			pr_info("pcie_drv: skip auto-bind %s (owned by %s)\n", pci_name(pdev),
				pdev->dev.driver->name);
			continue;
		}

		ret = pci_add_dynid(&pcie_driver, pdev->vendor, pdev->device, PCI_ANY_ID,
				    PCI_ANY_ID, 0, 0, 0);
		if (ret == -EEXIST)
			continue;
		if (ret) {
			pr_warn("pcie_drv: auto-bind dynid %04x:%04x for %s failed: %d\n",
				pdev->vendor, pdev->device, pci_name(pdev), ret);
			continue;
		}
		if (pdev->dev.driver == &pcie_driver.driver) {
			pr_info("pcie_drv: auto-bound AMD GPU %s (%04x:%04x)\n", pci_name(pdev),
				pdev->vendor, pdev->device);
		} else {
			pr_warn("pcie_drv: auto-bind dynid added for %s (%04x:%04x) but probe did not claim it\n",
				pci_name(pdev), pdev->vendor, pdev->device);
		}
	}
}

static int __init pcie_init(void)
{
	int ret;

	BUILD_BUG_ON(sizeof(struct pcie_info) != 32);
	BUILD_BUG_ON(sizeof(struct pcie_bar) != 24);

	ret = pciefs_init();
	if (ret)
		return ret;

	ret = pci_register_driver(&pcie_driver);
	if (ret)
		goto err_fs;

	if (vendor_id) {
		unsigned int match_device = device_id;

		ret = pci_add_dynid(&pcie_driver, vendor_id, match_device, PCI_ANY_ID,
				    PCI_ANY_ID, 0, 0, 0);
		if (ret)
			pr_warn("pcie_drv: pci_add_dynid %04x:%04x failed: %d\n", vendor_id,
				match_device, ret);
	}

	if (auto_bind_gpu)
		pcie_auto_bind_amd_gpus();

	return 0;

err_fs:
	pciefs_exit();
	return ret;
}

static void __exit pcie_exit(void)
{
	pci_unregister_driver(&pcie_driver);
	pciefs_exit();
}

module_init(pcie_init);
module_exit(pcie_exit);

MODULE_AUTHOR("Advanced Micro Devices, Inc.");
MODULE_DESCRIPTION("PCI backend demo with /dev/pcie pciefs");
MODULE_LICENSE("GPL");
MODULE_VERSION("0.2");

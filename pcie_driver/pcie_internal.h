/* SPDX-License-Identifier: GPL-2.0 */
#ifndef PCIE_INTERNAL_H
#define PCIE_INTERNAL_H

#include <linux/atomic.h>
#include <linux/cdev.h>
#include <linux/fs.h>
#include <linux/interrupt.h>
#include <linux/mutex.h>
#include <linux/pci.h>
#include <linux/wait.h>

#include "pcie_uapi.h"

#define PCIE_NAME_LEN 32

struct pcie_gpu_fb;

struct pcie_vec {
	atomic_t count;
	wait_queue_head_t wq;
	bool requested;
};

/*
 * Per-function state when this driver owns the PCI device (probe succeeded).
 * Enumeration-only devices have a pciefs directory but no pcie_dev.
 */
struct pcie_dev {
	struct pci_dev *pdev;
	char name[PCIE_NAME_LEN];

	struct mutex lock;
	struct mutex open_lock;
	atomic_t open_count;
	wait_queue_head_t close_wq;
	bool exclusive;
	bool ready;
	bool removing;

	u8 hdr_type;
	u32 cfg_size;
	bool allow_bar_write;

	u32 bar_flags[PCIE_BAR_COUNT];
	u64 bar_start[PCIE_BAR_COUNT];
	u64 bar_length[PCIE_BAR_COUNT];
	void __iomem *bar_iomap[PCIE_BAR_COUNT];

	bool irq_active;
	int nr_vec;
	u32 irq_mode;
	struct pcie_vec vec[PCIE_MAX_IRQ];

	/* AMD GPU FB-DMA state (NULL when not applicable). */
	struct pcie_gpu_fb *gpu_fb;
};

/* Module parameters (defined in pcie.c). */
extern int allow_bar_cfg_write;
extern int pcie_gid;

bool pcie_allowed(void);
bool pcie_cfg_write_denied(struct pcie_dev *tdev, u64 pos, u64 count);
bool pcie_cfg_write_denied_pdev(struct pci_dev *pdev, u8 hdr_type, bool allow_bar,
			       u64 pos, u64 count);

int pcie_cfg_read_bytes_pdev(struct pci_dev *pdev, u32 offset, u8 *dst, u32 count);
int pcie_cfg_write_bytes_pdev(struct pci_dev *pdev, u32 offset, const u8 *src,
			     u32 count, u8 hdr_type, bool allow_bar);

int pcie_cfg_read_width(struct pcie_dev *tdev, u32 offset, u32 width, u32 *value);
int pcie_cfg_write_width(struct pcie_dev *tdev, u32 offset, u32 width, u32 value);

int pcie_port_access(struct pcie_dev *tdev, struct pcie_port *req, bool is_write);
int pcie_irq_alloc(struct pcie_dev *tdev, struct pcie_irq_alloc *req);
void pcie_irq_free(struct pcie_dev *tdev);
int pcie_irq_wait(struct pcie_dev *tdev, struct pcie_irq_wait *req);
void pcie_irq_wake_all(struct pcie_dev *tdev);
void pcie_fill_info(struct pcie_dev *tdev, struct pcie_info *info);
void pcie_fill_info_pdev(struct pci_dev *pdev, struct pcie_info *info);

long pcie_owned_ioctl(struct pcie_dev *tdev, unsigned int cmd, unsigned long arg);
long pcie_pdev_ioctl(struct pci_dev *pdev, u8 hdr_type, u32 cfg_size, bool allow_bar,
		     const u32 *bar_flags, const u64 *bar_start, const u64 *bar_length,
		     unsigned int cmd, unsigned long arg);
int pcie_owned_mmap_bar(struct pcie_dev *tdev, struct vm_area_struct *vma,
			unsigned int bar, bool write_combine);
int pcie_mmap_bar_phys(u64 start, u64 length, u32 flags, struct vm_area_struct *vma,
		       bool write_combine);
/* BAR file r/w without claiming the PCI function (enumeration path). */
ssize_t pcie_mmio_rw(u64 phys_start, u64 length, u32 flags, char __user *buf,
		     size_t count, loff_t *ppos, bool is_write);
ssize_t pcie_pio_region_rw(u64 io_start, u64 length, char __user *buf, size_t count,
			   loff_t *ppos, bool is_write);

int pcie_open_owned(struct pcie_dev *tdev, struct file *filp);
void pcie_release_owned(struct pcie_dev *tdev, struct file *filp);

int pciefs_init(void);
void pciefs_exit(void);
int pciefs_bind_owned(struct pcie_dev *tdev);
void pciefs_unbind_owned(struct pcie_dev *tdev);

#endif /* PCIE_INTERNAL_H */

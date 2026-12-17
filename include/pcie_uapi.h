/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 * User/kernel ABI for the pcie demo driver.
 *
 * Simple file tree (pciefs), one directory per PCI function:
 *   /dev/pcie/<bdf>/vendor   text, sysfs-compatible
 *   /dev/pcie/<bdf>/device   text, sysfs-compatible
 *   /dev/pcie/<bdf>/class    text, sysfs-compatible
 *   /dev/pcie/<bdf>/config   binary configuration space (pread/pwrite)
 *   /dev/pcie/<bdf>/barN_mem read/write memory BAR N (no bind required)
 *   /dev/pcie/<bdf>/barN_io  read/write I/O BAR N (no bind required)
 *   /dev/pcie/<bdf>/ctl      ioctl (info, BARs, config, I/O, master; no bind)
 *   /dev/pcie/<bdf>/resourceN        mmap memory BAR N uncached (no bind)
 *   /dev/pcie/<bdf>/resourceN_wc     mmap memory BAR N write-combine (no bind)
 *
 * Optional bind/probe enables IRQ alloc/wait on ctl.
 *
 * Copyright Advanced Micro Devices, Inc. All rights reserved.
 */
#ifndef PCIE_UAPI_H
#define PCIE_UAPI_H

#ifdef __KERNEL__
#include <linux/ioctl.h>
#include <linux/types.h>
#else
#include <linux/types.h>
#include <sys/ioctl.h>
#endif

#define PCIE_DEV_ROOT "/dev/pcie"

/*
 * Legacy mmap page-offset encoding used when mmap'ing through ctl was still
 * the only path. resourceN files use a normal byte/page offset within the BAR
 * (sysfs-compatible): pass 0 to map from the BAR start.
 */
#define PCIE_MMAP_BAR_MASK 0x7u
#define PCIE_MMAP_WC_BIT   0x8u
#define PCIE_MMAP_PAGE_SHIFT 4

static inline __u64 pcie_mmap_pgoff(__u32 bar, int write_combine, __u64 page_index)
{
    return (page_index << PCIE_MMAP_PAGE_SHIFT) |
           (write_combine ? PCIE_MMAP_WC_BIT : 0u) |
           (bar & PCIE_MMAP_BAR_MASK);
}

#define PCIE_BAR_IO            (1u << 0)
#define PCIE_BAR_MEM           (1u << 1)
#define PCIE_BAR_64            (1u << 2)
#define PCIE_BAR_PREFETCH      (1u << 3)
#define PCIE_BAR_READONLY      (1u << 4)
#define PCIE_BAR_UNIMPLEMENTED (1u << 5)
/* This slot is the high half of the previous 64-bit memory BAR. */
#define PCIE_BAR_UPPER         (1u << 6)

#define PCIE_IRQ_MSIX   (1u << 0)
#define PCIE_IRQ_MSI    (1u << 1)
#define PCIE_IRQ_LEGACY (1u << 2)
#define PCIE_IRQ_F_SHARED (1u << 0)

#define PCIE_MAX_IRQ 32
#define PCIE_BAR_COUNT 6

struct pcie_info {
    __u16 domain;
    __u8 bus;
    __u8 dev;
    __u8 func;
    __u8 header_type;
    __u8 secondary_bus;
    __u8 subordinate_bus;
    __u16 vendor;
    __u16 device_id;
    __u8 revision;
    __u8 reserved0;
    __u16 reserved1;
    __u32 class_code;
    __s32 numa_node;
    __u32 config_size;
    __u32 reserved2;
};

struct pcie_bar {
    __u32 flags;
    __u32 reserved;
    __u64 start;
    __u64 length;
};

struct pcie_bars {
    struct pcie_bar bar[PCIE_BAR_COUNT];
};

struct pcie_cfg {
    __u32 offset;
    __u32 width;
    __u32 value;
    __u32 reserved;
};

struct pcie_port {
    __u32 bar;
    __u32 width;
    __u64 offset;
    __u32 value;
    __u32 reserved;
};

struct pcie_irq_alloc {
    __u32 count;
    __u32 mode;
    __u32 flags;
    __u32 reserved;
    __u32 vector[PCIE_MAX_IRQ];
};

struct pcie_irq_wait {
    __u32 vector;
    __u32 timeout_ms;
    __u32 reserved0;
    __u32 reserved1;
    __u64 last_seen;
    __u64 count;
};

struct pcie_master {
    __u32 enable;
    __u32 reserved;
};

/* AMD GPU framebuffer size / DMA helpers (bound display/accelerator). */
#define PCIE_GPU_MEM_SDMA_READY (1u << 0)

#define PCIE_GPU_FB_H2D 0u
#define PCIE_GPU_FB_D2H 1u

struct pcie_gpu_mem_info {
    __u64 size_bytes; /* CONFIG_MEMSIZE * 1 MiB */
    __u32 memsize_mib;
    __u32 flags; /* PCIE_GPU_MEM_* */
};

struct pcie_gpu_fb_xfer {
    __u64 fb_offset; /* byte offset within device FB */
    __u64 host_ptr;  /* user virtual address */
    __u64 length;
    __u32 direction; /* PCIE_GPU_FB_H2D or PCIE_GPU_FB_D2H */
    __u32 reserved;
};

#define PCIE_IOCTL_MAGIC 'T'

#define PCIE_GET_INFO   _IOR(PCIE_IOCTL_MAGIC, 0x01, struct pcie_info)
#define PCIE_GET_BARS   _IOR(PCIE_IOCTL_MAGIC, 0x02, struct pcie_bars)
#define PCIE_CFG_READ   _IOWR(PCIE_IOCTL_MAGIC, 0x03, struct pcie_cfg)
#define PCIE_CFG_WRITE  _IOW(PCIE_IOCTL_MAGIC, 0x04, struct pcie_cfg)
#define PCIE_IO_READ    _IOWR(PCIE_IOCTL_MAGIC, 0x05, struct pcie_port)
#define PCIE_IO_WRITE   _IOW(PCIE_IOCTL_MAGIC, 0x06, struct pcie_port)
#define PCIE_IRQ_ALLOC  _IOWR(PCIE_IOCTL_MAGIC, 0x07, struct pcie_irq_alloc)
#define PCIE_IRQ_FREE   _IO(PCIE_IOCTL_MAGIC, 0x08)
#define PCIE_IRQ_WAIT   _IOWR(PCIE_IOCTL_MAGIC, 0x09, struct pcie_irq_wait)
#define PCIE_SET_MASTER _IOW(PCIE_IOCTL_MAGIC, 0x0a, struct pcie_master)
#define PCIE_GET_GPU_MEM_SIZE _IOR(PCIE_IOCTL_MAGIC, 0x0b, struct pcie_gpu_mem_info)
#define PCIE_GPU_FB_XFER      _IOWR(PCIE_IOCTL_MAGIC, 0x0c, struct pcie_gpu_fb_xfer)

#endif /* PCIE_UAPI_H */

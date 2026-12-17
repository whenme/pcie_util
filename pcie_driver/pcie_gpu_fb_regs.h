/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Default AMD GPU MMIO dword offsets and SDMA v6.0 packet bits for pcie_gpu_fb.
 *
 * Absolute dword index = segment_base + register_offset, matching common
 * GFX11 GC/NBIO discovery (GC SEG0=0x1260, SEG1=0xA000, NBIO SEG2=0xD20).
 * Used for AMD display / processing-accelerator functions (vendor 0x1002).
 */
#ifndef PCIE_GPU_FB_REGS_H
#define PCIE_GPU_FB_REGS_H

#define PCIE_GPU_ATI_VENDOR		0x1002
#define PCIE_GPU_CLASS_DISPLAY		0x03
#define PCIE_GPU_CLASS_ACCEL		0x12
#define PCIE_GPU_SUBCLASS_VGA		0x00
#define PCIE_GPU_SUBCLASS_OTHER		0x80

#define PCIE_GPU_GC_SEG0		0x00001260u
#define PCIE_GPU_GC_SEG1		0x0000A000u
#define PCIE_GPU_NBIO_SEG2		0x00000D20u

/* NBIO: RCC_CONFIG_MEMSIZE (reg 0xC3, BASE_IDX 2) */
#define PCIE_GPU_RCC_CONFIG_MEMSIZE_DW	(PCIE_GPU_NBIO_SEG2 + 0x00C3u)
/* Legacy BIF dword index still mapped on some ASICs */
#define PCIE_GPU_LEGACY_CONFIG_MEMSIZE_DW	0x150Au

/* GC: GCMC_VM_FB_LOCATION_BASE (reg 0x1678, BASE_IDX 0) */
#define PCIE_GPU_GCMC_VM_FB_LOCATION_BASE_DW	(PCIE_GPU_GC_SEG0 + 0x1678u)

/* SDMA0 queue0 ring registers (BASE_IDX 0) */
#define PCIE_GPU_SDMA0_Q0_RB_CNTL_DW		(PCIE_GPU_GC_SEG0 + 0x0080u)
#define PCIE_GPU_SDMA0_Q0_RB_BASE_DW		(PCIE_GPU_GC_SEG0 + 0x0081u)
#define PCIE_GPU_SDMA0_Q0_RB_BASE_HI_DW		(PCIE_GPU_GC_SEG0 + 0x0082u)
#define PCIE_GPU_SDMA0_Q0_RB_RPTR_DW		(PCIE_GPU_GC_SEG0 + 0x0083u)
#define PCIE_GPU_SDMA0_Q0_RB_RPTR_HI_DW		(PCIE_GPU_GC_SEG0 + 0x0084u)
#define PCIE_GPU_SDMA0_Q0_RB_WPTR_DW		(PCIE_GPU_GC_SEG0 + 0x0085u)
#define PCIE_GPU_SDMA0_Q0_RB_WPTR_HI_DW		(PCIE_GPU_GC_SEG0 + 0x0086u)
#define PCIE_GPU_SDMA0_Q0_RB_RPTR_ADDR_HI_DW	(PCIE_GPU_GC_SEG0 + 0x0088u)
#define PCIE_GPU_SDMA0_Q0_RB_RPTR_ADDR_LO_DW	(PCIE_GPU_GC_SEG0 + 0x0089u)
#define PCIE_GPU_SDMA0_Q0_DOORBELL_DW		(PCIE_GPU_GC_SEG0 + 0x0092u)
#define PCIE_GPU_SDMA0_Q0_MINOR_PTR_UPDATE_DW	(PCIE_GPU_GC_SEG0 + 0x00B5u)

/* SDMA0_F32_CNTL (reg 0x589A, BASE_IDX 1) */
#define PCIE_GPU_SDMA0_F32_CNTL_DW		(PCIE_GPU_GC_SEG1 + 0x589Au)

#define PCIE_GPU_RB_ENABLE			(1u << 0)
#define PCIE_GPU_RB_SIZE_SHIFT			1
#define PCIE_GPU_RB_PRIV			(1u << 23)
#define PCIE_GPU_RPTR_WRITEBACK_ENABLE		(1u << 12)
#define PCIE_GPU_F32_WPTR_POLL_ENABLE		(1u << 11)
#define PCIE_GPU_F32_HALT			(1u << 0)

#define PCIE_GPU_SDMA_OP_COPY			1u
#define PCIE_GPU_SDMA_OP_FENCE			5u
#define PCIE_GPU_SDMA_SUBOP_COPY_LINEAR		0u

#define PCIE_GPU_PKT_OP(op)			((op) & 0xffu)
#define PCIE_GPU_PKT_SUBOP(sub)			(((sub) & 0xffu) << 8)
#define PCIE_GPU_FENCE_MTYPE(m)			(((m) & 0x7u) << 16)
#define PCIE_GPU_FENCE_SYS			(1u << 20)
#define PCIE_GPU_COPY_DST_SW(x)			(((x) & 0x3u) << 16)
#define PCIE_GPU_COPY_SRC_SW(x)			(((x) & 0x3u) << 24)

#define PCIE_GPU_FB_LOCATION_SHIFT		24
#define PCIE_GPU_FB_BASE_MASK			0x00FFFFFFu

#define PCIE_GPU_RING_SIZE			4096u
#define PCIE_GPU_XFER_CHUNK			(4u * 1024u * 1024u)
#define PCIE_GPU_FENCE_TIMEOUT_MS		5000u

#endif /* PCIE_GPU_FB_REGS_H */

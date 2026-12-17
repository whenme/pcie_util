/* SPDX-License-Identifier: GPL-2.0 */
#ifndef PCIE_GPU_FB_H
#define PCIE_GPU_FB_H

#include "pcie_internal.h"

bool pcie_gpu_fb_is_amd_gpu(struct pci_dev *pdev);

int pcie_gpu_fb_init(struct pcie_dev *tdev);
void pcie_gpu_fb_fini(struct pcie_dev *tdev);

long pcie_gpu_fb_get_mem_size(struct pcie_dev *tdev, void __user *uptr);
long pcie_gpu_fb_xfer(struct pcie_dev *tdev, void __user *uptr);

#endif /* PCIE_GPU_FB_H */

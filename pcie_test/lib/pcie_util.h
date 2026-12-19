// SPDX-License-Identifier: GPL-2.0

#ifndef PCIE_UTIL_H
#define PCIE_UTIL_H

#include <cstdint>
#include <ostream>
#include <string>
#include <vector>

namespace pcie_util {

void list_devices(std::ostream &out);
void show_pci_tree(std::ostream &out);
void show_device(std::ostream &out, const std::string &bdf);
void map_bar(std::ostream &out, const std::string &bdf, const std::string &spec);
void fb_demo(std::ostream &out, const std::vector<std::string> &args);
void gpu_mem_size(std::ostream &out, std::vector<std::string> args);
void gpu_fb_xfer(std::ostream &out, std::vector<std::string> args);

} /* namespace pcie_util */

#endif /* PCIE_UTIL_H */

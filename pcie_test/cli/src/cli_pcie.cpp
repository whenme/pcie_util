// SPDX-License-Identifier: GPL-2.0

#include "cli_pcie.hpp"

#include "pcie_util.h"

#include <memory>
#include <string>
#include <vector>

namespace cli {

CliPcie::CliPcie() : CliCommandGroup("pcie") {}

void CliPcie::initCliCommand(std::unique_ptr<Menu> &rootMenu)
{
    const std::string name = getGroupName();
    auto cliMenu = std::make_unique<Menu>(name);

    cliMenu->Insert(
        "list-device", [](std::ostream &out) { pcie_util::list_devices(out); },
        "list all PCI devices under /dev/pcie");

    cliMenu->Insert(
        "show-pci-tree", [](std::ostream &out) { pcie_util::show_pci_tree(out); },
        "PCI bus tree like lspci -tnnvv (topology, [vend:dev], class/type)");

    cliMenu->Insert(
        "show-device", {"bdf"},
        [](std::ostream &out, const std::string &bdf) { pcie_util::show_device(out, bdf); },
        "show identity, config[0], and BARs for one function");

    cliMenu->Insert(
        "map-bar", {"bdf", "N[:offset[:length]]"},
        [](std::ostream &out, const std::string &bdf, const std::string &spec) {
            pcie_util::map_bar(out, bdf, spec);
        },
        "map a memory BAR window and read the first dword");

    cliMenu->Insert(
        "fb-demo", {"bdf (optional, default 0000:08:00.0)"},
        [](std::ostream &out, std::vector<std::string> args) { pcie_util::fb_demo(out, args); },
        "write/read 16 bytes at framebuffer offset 1GiB");

    cliMenu->Insert(
        "gpu-mem-size", {"bdf", "bar (optional)"},
        [](std::ostream &out, std::vector<std::string> args) { pcie_util::gpu_mem_size(out, args); },
        "AMD GPU: BAR0=FB (CONFIG_MEMSIZE), other BARs=PCI length; optional bar");

    cliMenu->Insert(
        "gpu-fb-xfer", {"bdf", "h2d|d2h", "fb_offset", "bytes|file|hex"},
        [](std::ostream &out, std::vector<std::string> args) { pcie_util::gpu_fb_xfer(out, args); },
        "AMD GPU: SDMA H2D/D2H; payload is byte count, binary file, or hex (H2D)");

    if (rootMenu)
        rootMenu->Insert(std::move(cliMenu));
}

} /* namespace cli */

// SPDX-License-Identifier: GPL-2.0

#include "cli_pcie.hpp"

#include "pcie_lib.h"

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <sstream>
#include <string>
#include <vector>

namespace cli {
namespace {

constexpr const char *kDefaultGpuBdf = "0000:08:00.0";
constexpr uint64_t kFbDemoOffset = 1ull << 30; /* 1 GiB */
constexpr size_t kFbDemoBytes = 16;

std::string hex16(uint16_t value)
{
    std::ostringstream oss;
    oss << std::hex << std::setfill('0') << std::setw(4) << value;
    return oss.str();
}

std::string hex24(uint32_t value)
{
    std::ostringstream oss;
    oss << std::hex << std::setfill('0') << std::setw(6) << (value & 0xffffffu);
    return oss.str();
}

std::string hex8(uint8_t value)
{
    std::ostringstream oss;
    oss << std::hex << std::setfill('0') << std::setw(2) << static_cast<unsigned>(value);
    return oss.str();
}

std::string hex32(uint32_t value)
{
    std::ostringstream oss;
    oss << std::hex << std::setfill('0') << std::setw(8) << value;
    return oss.str();
}

/* diag::gpu::isDisplayDevice: ATI vendor, display controller, VGA or Other subclass.
 * The device-ID allow-list in isSupportedDisplayDevice is per product and is not applied here.
 * MI-class GPUs use isProcessingAccelerator (base class 0x12, subclass VGA).
 */
constexpr uint16_t kAtiVendor = 0x1002;
constexpr uint8_t kClassDisplay = 0x03;
constexpr uint8_t kClassAccelerator = 0x12;
constexpr uint8_t kSubclassVga = 0x00;
constexpr uint8_t kSubclassOther = 0x80;

bool is_display_gpu(uint16_t vendor, uint8_t base, uint8_t subclass)
{
    return vendor == kAtiVendor && base == kClassDisplay &&
           (subclass == kSubclassVga || subclass == kSubclassOther);
}

bool is_accelerator_gpu(uint16_t vendor, uint8_t base, uint8_t subclass)
{
    return vendor == kAtiVendor && base == kClassAccelerator && subclass == kSubclassVga;
}

const char *device_type(uint16_t vendor, uint32_t class_code)
{
    const uint8_t base = static_cast<uint8_t>((class_code >> 16) & 0xffu);
    const uint8_t subclass = static_cast<uint8_t>((class_code >> 8) & 0xffu);

    if (is_display_gpu(vendor, base, subclass) || is_accelerator_gpu(vendor, base, subclass))
        return "gpu";

    switch (base) {
    case 0x00:
        return "unclassified";
    case 0x01:
        return "mass-storage";
    case 0x02:
        return "network";
    case 0x03:
        return "display";
    case 0x04:
        return "multimedia";
    case 0x05:
        return "memory";
    case 0x06:
        return "bridge";
    case 0x07:
        return "communication";
    case 0x08:
        return "system";
    case 0x09:
        return "input";
    case 0x0c:
        return "serial-bus";
    case 0x0d:
        return "wireless";
    case 0x10:
        return "crypto";
    case 0x11:
        return "signal-processor";
    case 0x12:
        return "accelerator";
    case 0x13:
        return "instrumentation";
    default:
        return "other";
    }
}

const char *bar_kind(uint32_t flags)
{
    if (flags & PCIE_BAR_UPPER)
        return "upper-half";
    if (flags & PCIE_BAR_UNIMPLEMENTED)
        return "empty";
    if (flags & PCIE_BAR_IO)
        return "io";
    if (flags & PCIE_BAR_MEM)
        return (flags & PCIE_BAR_PREFETCH) ? "mem-prefetch" : "mem";
    return "unknown";
}

struct map_request {
    bool present = false;
    uint32_t bar = 0;
    uint64_t offset = 0;
    size_t length = 4;
};

bool parse_map_spec(const std::string &spec, map_request *out)
{
    if (!out)
        return false;

    char *end = nullptr;
    const uint64_t bar = std::strtoull(spec.c_str(), &end, 0);
    if (end == spec.c_str() || bar >= PCIE_BAR_COUNT)
        return false;

    out->present = true;
    out->bar = static_cast<uint32_t>(bar);
    out->offset = 0;
    out->length = 4;

    if (*end == '\0')
        return true;
    if (*end != ':')
        return false;

    const char *off_str = end + 1;
    out->offset = std::strtoull(off_str, &end, 0);
    if (end == off_str)
        return false;
    if (*end == '\0')
        return true;
    if (*end != ':')
        return false;

    const char *len_str = end + 1;
    const uint64_t len = std::strtoull(len_str, &end, 0);
    if (end == len_str || *end != '\0' || len == 0)
        return false;
    out->length = static_cast<size_t>(len);
    return true;
}

bool find_framebuffer_bar(const pcie_bars &bars, uint32_t *bar)
{
    bool found = false;
    uint64_t best_len = 0;
    for (uint32_t i = 0; i < PCIE_BAR_COUNT; i++) {
        const uint32_t flags = bars.bar[i].flags;
        if (!(flags & PCIE_BAR_MEM) || (flags & PCIE_BAR_UPPER) ||
            (flags & PCIE_BAR_UNIMPLEMENTED))
            continue;
        if (!(flags & PCIE_BAR_PREFETCH))
            continue;
        if (!found || bars.bar[i].length > best_len) {
            best_len = bars.bar[i].length;
            *bar = i;
            found = true;
        }
    }
    return found;
}

void mmio_write_bytes(volatile uint8_t *dst, const uint8_t *src, size_t n)
{
    for (size_t i = 0; i < n; i++)
        dst[i] = src[i];
}

void mmio_read_bytes(uint8_t *dst, const volatile uint8_t *src, size_t n)
{
    for (size_t i = 0; i < n; i++)
        dst[i] = src[i];
}

void print_bytes_line(std::ostream &out, const char *label, const uint8_t *data, size_t n)
{
    out << label;
    for (size_t i = 0; i < n; i++) {
        if (i)
            out << ' ';
        out << hex8(data[i]);
    }
    out << "\n";
}

void print_device_brief(std::ostream &out, const std::string &bdf)
{
    pcie::Device dev(bdf.c_str());
    if (!dev) {
        out << bdf << ": open failed: " << std::strerror(errno) << "\n";
        return;
    }

    pcie_info info{};
    if (!dev.get_info(&info)) {
        out << bdf << ": get info failed: " << std::strerror(errno) << "\n";
        return;
    }

    out << bdf << " vendor=" << hex16(info.vendor) << " device=" << hex16(info.device_id)
        << " class=" << hex24(info.class_code)
        << " type=" << device_type(info.vendor, info.class_code) << " cfg=" << info.config_size
        << " numa=" << info.numa_node << " header=" << static_cast<unsigned>(info.header_type)
        << "\n";
}

void list_devices(std::ostream &out)
{
    errno = 0;
    const std::vector<std::string> names = pcie::list_devices();
    if (names.empty() && errno) {
        out << "no " << PCIE_DEV_ROOT << " devices: " << std::strerror(errno) << "\n";
        return;
    }
    if (names.empty()) {
        out << "pciefs is mounted but no PCI functions were enumerated\n";
        return;
    }

    out << "PCI devices under " << PCIE_DEV_ROOT << " (" << names.size() << "):\n";
    for (const std::string &name : names)
        print_device_brief(out, name);
}

void show_device(std::ostream &out, const std::string &bdf)
{
    pcie::Device dev(bdf.c_str());
    if (!dev) {
        out << bdf << ": open failed: " << std::strerror(errno) << "\n";
        return;
    }

    pcie_info info{};
    uint32_t id = 0;
    if (!dev.get_info(&info) || !dev.cfg_read(0, &id, sizeof(id))) {
        out << bdf << ": query failed: " << std::strerror(errno) << "\n";
        return;
    }

    out << bdf << " vendor=" << hex16(info.vendor) << " device=" << hex16(info.device_id)
        << " rev=" << hex8(info.revision) << " class=" << hex24(info.class_code)
        << " type=" << device_type(info.vendor, info.class_code) << " cfg=" << info.config_size
        << " numa=" << info.numa_node << " header=" << static_cast<unsigned>(info.header_type)
        << "\n";
    out << "  config[0]=" << hex32(id) << "\n";
    if (info.header_type == 1)
        out << "  bridge secondary=" << static_cast<unsigned>(info.secondary_bus)
            << " subordinate=" << static_cast<unsigned>(info.subordinate_bus) << "\n";

    if (!dev.owned())
        return;

    pcie_bars bars{};
    if (!dev.get_bars(&bars)) {
        out << bdf << ": get bars failed: " << std::strerror(errno) << "\n";
        return;
    }
    for (uint32_t i = 0; i < PCIE_BAR_COUNT; i++) {
        if (bars.bar[i].flags & PCIE_BAR_UNIMPLEMENTED)
            continue;
        out << "  bar" << i << " " << std::left << std::setw(12) << bar_kind(bars.bar[i].flags)
            << std::right << " start=" << std::hex << bars.bar[i].start
            << " length=" << bars.bar[i].length << " flags=" << std::setfill('0') << std::setw(8)
            << bars.bar[i].flags << std::dec << std::setfill(' ') << "\n";
    }
}

void map_bar(std::ostream &out, const std::string &bdf, const std::string &spec)
{
    map_request map_req;
    if (!parse_map_spec(spec, &map_req)) {
        out << "invalid map spec '" << spec << "' (expected N or N:offset:length)\n";
        return;
    }

    pcie::Device dev(bdf.c_str());
    if (!dev) {
        out << bdf << ": open failed: " << std::strerror(errno) << "\n";
        return;
    }
    if (!dev.owned()) {
        out << bdf << ": map-bar needs a bound function (no ctl/resourceN)\n";
        return;
    }

    pcie::MappedBar map = dev.map_bar(map_req.bar, false, map_req.length, map_req.offset);
    if (!map) {
        out << bdf << ": map BAR " << map_req.bar << " offset=" << std::hex << map_req.offset
            << " length=" << map_req.length << std::dec << " failed: " << std::strerror(errno)
            << "\n";
        return;
    }
    if (map.length() < sizeof(uint32_t)) {
        out << bdf << ": mapped window too small to read a dword\n";
        return;
    }
    out << "  bar" << map_req.bar << "[" << std::hex << map.offset() << "]=" << std::setfill('0')
        << std::setw(8) << *map.as<uint32_t>() << std::dec << std::setfill(' ') << "\n";
}

void fb_demo(std::ostream &out, const std::vector<std::string> &args)
{
    if (args.size() > 1) {
        out << "usage: fb-demo [bdf]\n";
        return;
    }

    const char *bdf = args.empty() ? kDefaultGpuBdf : args[0].c_str();
    pcie::Device dev(bdf);
    if (!dev) {
        out << bdf << ": open failed: " << std::strerror(errno) << "\n";
        return;
    }
    if (!dev.owned()) {
        out << bdf << ": fb-demo needs ctl/resourceN (function not owned)\n";
        return;
    }

    pcie_bars bars{};
    if (!dev.get_bars(&bars)) {
        out << bdf << ": get bars failed: " << std::strerror(errno) << "\n";
        return;
    }

    uint32_t bar = 0;
    if (!find_framebuffer_bar(bars, &bar)) {
        out << bdf << ": no prefetchable memory BAR found for framebuffer demo\n";
        return;
    }
    if (bars.bar[bar].length < kFbDemoOffset + kFbDemoBytes) {
        out << bdf << ": bar" << bar << " length=" << std::hex << bars.bar[bar].length
            << std::dec << " too small for offset 1GiB + 16 bytes\n";
        return;
    }

    pcie::MappedBar map = dev.map_bar(bar, true, kFbDemoBytes, kFbDemoOffset);
    if (!map) {
        out << bdf << ": map bar" << bar << " offset=" << std::hex << kFbDemoOffset << std::dec
            << " failed: " << std::strerror(errno) << "\n";
        return;
    }

    const uint8_t pattern[kFbDemoBytes] = {
        0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef,
        0xfe, 0xdc, 0xba, 0x98, 0x76, 0x54, 0x32, 0x10,
    };
    uint8_t readback[kFbDemoBytes] = {};

    out << bdf << ": fb demo bar" << bar << " wc offset=" << std::hex << kFbDemoOffset << std::dec
        << " length=" << kFbDemoBytes << "\n";
    mmio_write_bytes(map.as<uint8_t>(), pattern, kFbDemoBytes);
    __asm__ __volatile__("sfence" ::: "memory");
    mmio_read_bytes(readback, map.as<uint8_t>(), kFbDemoBytes);

    print_bytes_line(out, "  wrote: ", pattern, kFbDemoBytes);
    print_bytes_line(out, "  read:  ", readback, kFbDemoBytes);

    if (std::memcmp(pattern, readback, kFbDemoBytes) != 0) {
        out << bdf << ": fb demo mismatch at bar" << bar << " offset=" << std::hex << kFbDemoOffset
            << std::dec << "\n";
        return;
    }
    out << bdf << ": fb demo OK\n";
}

void gpu_mem_size(std::ostream &out, const std::string &bdf)
{
    pcie::Device dev(bdf.c_str());
    if (!dev) {
        out << bdf << ": open failed: " << std::strerror(errno) << "\n";
        return;
    }

    pcie_gpu_mem_info info{};
    if (!dev.get_gpu_mem_size(&info)) {
        out << bdf << ": get gpu mem size failed: " << std::strerror(errno) << "\n";
        return;
    }

    out << bdf << " fb_size=" << info.size_bytes << " (" << info.memsize_mib << " MiB)"
        << " flags=0x" << std::hex << info.flags << std::dec;
    if (info.flags & PCIE_GPU_MEM_SDMA_READY)
        out << " sdma-ready";
    out << "\n";
}

void gpu_fb_xfer(std::ostream &out, std::vector<std::string> args)
{
    if (args.size() != 4) {
        out << "usage: gpu-fb-xfer <bdf> <h2d|d2h> <fb_offset> <bytes>\n";
        return;
    }

    const std::string &bdf = args[0];
    const std::string &dir_s = args[1];
    uint32_t direction = 0;
    if (dir_s == "h2d")
        direction = PCIE_GPU_FB_H2D;
    else if (dir_s == "d2h")
        direction = PCIE_GPU_FB_D2H;
    else {
        out << "direction must be h2d or d2h\n";
        return;
    }

    char *end = nullptr;
    const uint64_t fb_offset = std::strtoull(args[2].c_str(), &end, 0);
    if (!end || *end != '\0') {
        out << "invalid fb_offset\n";
        return;
    }
    const uint64_t length = std::strtoull(args[3].c_str(), &end, 0);
    if (!end || *end != '\0' || length == 0 || length > (64ull << 20)) {
        out << "invalid bytes (1 .. 64MiB per CLI call)\n";
        return;
    }

    pcie::Device dev(bdf.c_str());
    if (!dev) {
        out << bdf << ": open failed: " << std::strerror(errno) << "\n";
        return;
    }

    std::vector<uint8_t> buf(static_cast<size_t>(length));
    if (direction == PCIE_GPU_FB_H2D) {
        for (size_t i = 0; i < buf.size(); i++)
            buf[i] = static_cast<uint8_t>(i & 0xffu);
    }

    if (!dev.gpu_fb_xfer(fb_offset, buf.data(), buf.size(), direction)) {
        out << bdf << ": gpu-fb-xfer failed: " << std::strerror(errno) << "\n";
        return;
    }

    out << bdf << ": " << dir_s << " fb_offset=0x" << std::hex << fb_offset << std::dec
        << " length=" << length << " OK\n";
    if (direction == PCIE_GPU_FB_D2H && length <= 64)
        print_bytes_line(out, "  data: ", buf.data(), static_cast<size_t>(length));
}

} /* namespace */

CliPcie::CliPcie() : CliCommandGroup("pcie") {}

void CliPcie::initCliCommand(std::unique_ptr<Menu> &rootMenu)
{
    const std::string name = getGroupName();
    auto cliMenu = std::make_unique<Menu>(name);

    cliMenu->Insert(
        "list-device", [](std::ostream &out) { list_devices(out); },
        "list all PCI devices under /dev/pcie");

    cliMenu->Insert(
        "show-device", {"bdf"},
        [](std::ostream &out, const std::string &bdf) { show_device(out, bdf); },
        "show identity, config[0], and BARs for one function");

    cliMenu->Insert(
        "map-bar", {"bdf", "N[:offset[:length]]"},
        [](std::ostream &out, const std::string &bdf, const std::string &spec) {
            map_bar(out, bdf, spec);
        },
        "map a memory BAR window and read the first dword");

    cliMenu->Insert(
        "fb-demo", {"bdf (optional, default 0000:08:00.0)"},
        [](std::ostream &out, std::vector<std::string> args) { fb_demo(out, args); },
        "write/read 16 bytes at framebuffer offset 1GiB");

    cliMenu->Insert(
        "gpu-mem-size", {"bdf"},
        [](std::ostream &out, const std::string &bdf) { gpu_mem_size(out, bdf); },
        "AMD GPU: report FB size from CONFIG_MEMSIZE (auto-binds to pcie_drv)");

    cliMenu->Insert(
        "gpu-fb-xfer", {"bdf", "h2d|d2h", "fb_offset", "bytes"},
        [](std::ostream &out, std::vector<std::string> args) { gpu_fb_xfer(out, args); },
        "AMD GPU: SDMA copy between host buffer and FB offset (auto-binds)");

    if (rootMenu)
        rootMenu->Insert(std::move(cliMenu));
}

} /* namespace cli */

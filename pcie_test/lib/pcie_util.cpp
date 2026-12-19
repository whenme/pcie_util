// SPDX-License-Identifier: GPL-2.0

#include "pcie_util.h"

#include "pcie_lib.h"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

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

/* PCI tree printer modeled on pciutils lspci -tnnvv (topology + numeric IDs).
 * Leaves get [vvvv:dddd] class=... type=... rev=...; bridges show bus ranges.
 */

struct pci_tree_dev {
    std::string bdf;
    uint16_t domain = 0;
    uint8_t bus = 0;
    uint8_t dev = 0;
    uint8_t func = 0;
    uint16_t vendor = 0;
    uint16_t device_id = 0;
    uint32_t class_code = 0;
    uint8_t revision = 0;
    uint8_t header_type = 0;
    uint8_t secondary = 0;
    uint8_t subordinate = 0;
    bool is_bridge = false;
};

struct pci_tree_bridge;

struct pci_tree_bus {
    uint16_t domain = 0;
    uint8_t number = 0;
    std::vector<pci_tree_dev *> devices;
};

struct pci_tree_bridge {
    pci_tree_dev *br_dev = nullptr; /* null for synthetic domain root */
    uint16_t domain = 0;
    uint8_t primary = 0xff;
    uint8_t secondary = 0;
    uint8_t subordinate = 0xff;
    std::vector<pci_tree_bus> buses;
    std::vector<pci_tree_bridge *> children;
};

bool load_pci_tree_dev(const std::string &bdf, pci_tree_dev *node)
{
    pcie::Device dev(bdf.c_str());
    if (!dev)
        return false;

    pcie_info info{};
    if (!dev.get_info(&info))
        return false;

    node->bdf = bdf;
    node->domain = info.domain;
    node->bus = info.bus;
    node->dev = info.dev;
    node->func = info.func;
    node->vendor = info.vendor;
    node->device_id = info.device_id;
    node->class_code = info.class_code;
    node->revision = info.revision;
    node->header_type = info.header_type;
    node->secondary = info.secondary_bus;
    node->subordinate = info.subordinate_bus;

    /* Enumeration-only path may omit header/bus numbers; read config space. */
    uint8_t cfg[64] = {};
    if (dev.cfg_read(0, cfg, sizeof(cfg))) {
        node->revision = cfg[0x08];
        node->header_type = static_cast<uint8_t>(cfg[0x0e] & 0x7fu);
        if (node->class_code == 0)
            node->class_code = (static_cast<uint32_t>(cfg[0x0b]) << 16) |
                               (static_cast<uint32_t>(cfg[0x0a]) << 8) | cfg[0x09];
        if (node->header_type == 1) {
            node->secondary = cfg[0x19];
            node->subordinate = cfg[0x1a];
        } else if (node->header_type == 2) {
            node->secondary = cfg[0x19];
            node->subordinate = cfg[0x1a];
        }
    }

    const uint16_t base_class = static_cast<uint16_t>((node->class_code >> 8) & 0xffffu);
    node->is_bridge = (base_class == 0x0604u || base_class == 0x0607u) &&
                      (node->header_type == 1 || node->header_type == 2);
    return true;
}

pci_tree_bus *find_or_add_bus(pci_tree_bridge *br, uint16_t domain, uint8_t number)
{
    for (pci_tree_bus &bus : br->buses) {
        if (bus.domain == domain && bus.number == number)
            return &bus;
    }
    br->buses.push_back({});
    pci_tree_bus &bus = br->buses.back();
    bus.domain = domain;
    bus.number = number;
    return &bus;
}

pci_tree_bridge *find_bridge_for_bus(pci_tree_bridge *root, uint16_t domain, uint8_t bus)
{
    pci_tree_bridge *best = nullptr;
    std::vector<pci_tree_bridge *> stack = {root};
    while (!stack.empty()) {
        pci_tree_bridge *br = stack.back();
        stack.pop_back();
        if (br != root && br->domain == domain && br->secondary <= bus && bus <= br->subordinate) {
            if (!best || (br->subordinate - br->secondary) < (best->subordinate - best->secondary))
                best = br;
        }
        for (pci_tree_bridge *child : br->children)
            stack.push_back(child);
    }
    return best ? best : root;
}

std::string leaf_verbose(const pci_tree_dev *d)
{
    std::ostringstream oss;
    oss << "  [" << hex16(d->vendor) << ":" << hex16(d->device_id) << "]"
        << " class=" << hex24(d->class_code) << " type=" << device_type(d->vendor, d->class_code)
        << " rev=" << hex8(d->revision);
    return oss.str();
}

/* After printing a tree line, turn connectors into a vertical continuation pad
 * (same idea as pciutils print_it): '+'/'|' -> '|', everything else -> ' '.
 */
void print_tree_line(std::ostream &out, std::string *line)
{
    out << *line << '\n';
    for (char &c : *line) {
        if (c == '+' || c == '|')
            c = '|';
        else
            c = ' ';
    }
}

void show_tree_bridge(std::ostream &out, pci_tree_bridge *br, std::string *line);

void show_tree_dev(std::ostream &out, pci_tree_dev *d, pci_tree_bridge *own_bridge, std::string *line)
{
    {
        std::ostringstream oss;
        oss << std::hex << std::setfill('0') << std::setw(2) << static_cast<unsigned>(d->dev) << '.'
            << static_cast<unsigned>(d->func);
        *line += oss.str();
    }

    if (own_bridge) {
        std::ostringstream oss;
        if (own_bridge->secondary == 0)
            oss << '-';
        else if (own_bridge->secondary == own_bridge->subordinate)
            oss << "-[" << std::hex << std::setfill('0') << std::setw(2)
                << static_cast<unsigned>(own_bridge->secondary) << "]-";
        else
            oss << "-[" << std::hex << std::setfill('0') << std::setw(2)
                << static_cast<unsigned>(own_bridge->secondary) << '-' << std::setw(2)
                << static_cast<unsigned>(own_bridge->subordinate) << "]-";
        *line += oss.str();
        show_tree_bridge(out, own_bridge, line);
        return;
    }

    *line += leaf_verbose(d);
    print_tree_line(out, line);
}

void show_tree_bus(std::ostream &out, pci_tree_bus *bus,
                   const std::map<pci_tree_dev *, pci_tree_bridge *> &bridge_of, std::string *line)
{
    const size_t fork_at = line->size();

    if (bus->devices.empty()) {
        print_tree_line(out, line);
        return;
    }

    if (bus->devices.size() == 1) {
        pci_tree_dev *d = bus->devices[0];
        auto it = bridge_of.find(d);
        line->resize(fork_at);
        *line += "--";
        show_tree_dev(out, d, it == bridge_of.end() ? nullptr : it->second, line);
        return;
    }

    for (size_t i = 0; i < bus->devices.size(); i++) {
        pci_tree_dev *d = bus->devices[i];
        const bool last = (i + 1 == bus->devices.size());
        auto it = bridge_of.find(d);
        line->resize(fork_at);
        *line += last ? "\\-" : "+-";
        show_tree_dev(out, d, it == bridge_of.end() ? nullptr : it->second, line);
    }
}

void show_tree_bridge(std::ostream &out, pci_tree_bridge *br, std::string *line)
{
    line->push_back('-');
    const size_t fork_at = line->size();

    std::map<pci_tree_dev *, pci_tree_bridge *> bridge_of;
    for (pci_tree_bridge *child : br->children) {
        if (child->br_dev)
            bridge_of[child->br_dev] = child;
    }

    if (br->buses.empty()) {
        print_tree_line(out, line);
        return;
    }

    if (br->buses.size() == 1) {
        pci_tree_bus *bus = &br->buses[0];
        if (!br->br_dev) {
            std::ostringstream oss;
            oss << '[' << std::hex << std::setfill('0') << std::setw(4) << bus->domain << ':'
                << std::setw(2) << static_cast<unsigned>(bus->number) << "]-";
            *line += oss.str();
        }
        show_tree_bus(out, bus, bridge_of, line);
        return;
    }

    for (size_t i = 0; i < br->buses.size(); i++) {
        pci_tree_bus *bus = &br->buses[i];
        const bool last = (i + 1 == br->buses.size());
        std::ostringstream oss;
        oss << (last ? "\\-[" : "+-[") << std::hex << std::setfill('0') << std::setw(4)
            << bus->domain << ':' << std::setw(2) << static_cast<unsigned>(bus->number) << "]-";
        line->resize(fork_at);
        *line += oss.str();
        show_tree_bus(out, bus, bridge_of, line);
    }
}

void print_size_bytes(std::ostream &out, uint64_t size)
{
    out << "size=0x" << std::hex << size << std::dec << " (" << size;
    if (size >= (1ull << 20) && (size % (1ull << 20)) == 0)
        out << " / " << (size >> 20) << " MiB";
    out << ")";
}

/*
 * On AMD GPUs only BAR0 is the framebuffer aperture; its useful size is
 * CONFIG_MEMSIZE (may differ from the PCI BAR length without ResBAR).
 * Other BARs report the PCI BAR length.
 */
void print_gpu_bar_size_line(std::ostream &out, uint32_t index, const pcie_bar &bar,
                             const pcie_gpu_mem_info *fb_info)
{
    out << "  bar" << index << " " << std::left << std::setw(12) << bar_kind(bar.flags)
        << std::right << " ";
    if (index == 0 && fb_info) {
        print_size_bytes(out, fb_info->size_bytes);
        out << " framebuffer";
        if (bar.length != fb_info->size_bytes)
            out << " aperture=0x" << std::hex << bar.length << std::dec;
    } else {
        print_size_bytes(out, bar.length);
    }
    out << " start=0x" << std::hex << bar.start << std::dec << "\n";
}

constexpr uint64_t kGpuFbXferMaxBytes = 64ull << 20; /* 64 MiB per CLI call */

bool parse_u64_strict(const std::string &s, uint64_t *value)
{
    if (!value || s.empty())
        return false;
    char *end = nullptr;
    errno = 0;
    const unsigned long long v = std::strtoull(s.c_str(), &end, 0);
    if (errno || !end || *end != '\0')
        return false;
    *value = static_cast<uint64_t>(v);
    return true;
}

int hex_nibble(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

/* Accept contiguous hex (optional 0x), or bytes separated by spaces/commas. */
bool parse_hex_payload(const std::string &s, std::vector<uint8_t> *out)
{
    if (!out)
        return false;

    std::string hex;
    hex.reserve(s.size());
    size_t i = 0;
    if (s.size() >= 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
        i = 2;
    for (; i < s.size(); i++) {
        const char c = s[i];
        if (c == ' ' || c == ',' || c == ':' || c == '-')
            continue;
        if (hex_nibble(c) < 0)
            return false;
        hex.push_back(c);
    }
    if (hex.empty() || (hex.size() % 2) != 0)
        return false;

    out->assign(hex.size() / 2, 0);
    for (size_t b = 0; b < out->size(); b++) {
        const int hi = hex_nibble(hex[2 * b]);
        const int lo = hex_nibble(hex[2 * b + 1]);
        (*out)[b] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return true;
}

bool read_binary_file(const std::string &path, std::vector<uint8_t> *out, std::string *err)
{
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) {
        if (err)
            *err = "open failed: " + path;
        return false;
    }
    const std::streamoff size = in.tellg();
    if (size < 0) {
        if (err)
            *err = "size failed: " + path;
        return false;
    }
    if (static_cast<uint64_t>(size) == 0 || static_cast<uint64_t>(size) > kGpuFbXferMaxBytes) {
        if (err)
            *err = "invalid file size (1 .. 64MiB): " + path;
        return false;
    }
    out->assign(static_cast<size_t>(size), 0);
    in.seekg(0);
    in.read(reinterpret_cast<char *>(out->data()), static_cast<std::streamsize>(out->size()));
    if (!in) {
        if (err)
            *err = "read failed: " + path;
        return false;
    }
    return true;
}

bool write_binary_file(const std::string &path, const uint8_t *data, size_t n, std::string *err)
{
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        if (err)
            *err = "open failed: " + path;
        return false;
    }
    out.write(reinterpret_cast<const char *>(data), static_cast<std::streamsize>(n));
    if (!out) {
        if (err)
            *err = "write failed: " + path;
        return false;
    }
    return true;
}

enum class xfer_payload_kind { length, file, hex };

bool resolve_xfer_payload(const std::string &arg, uint32_t direction, xfer_payload_kind *kind,
                          std::vector<uint8_t> *buf, std::string *file_path, std::string *err)
{
    uint64_t length = 0;
    if (parse_u64_strict(arg, &length)) {
        if (length == 0 || length > kGpuFbXferMaxBytes) {
            if (err)
                *err = "invalid bytes (1 .. 64MiB per CLI call)";
            return false;
        }
        *kind = xfer_payload_kind::length;
        buf->assign(static_cast<size_t>(length), 0);
        if (direction == PCIE_GPU_FB_H2D) {
            for (size_t i = 0; i < buf->size(); i++)
                (*buf)[i] = static_cast<uint8_t>(i & 0xffu);
        }
        return true;
    }

    /* Prefer an existing binary file over hex so paths like "deadbeef" still work. */
    {
        std::ifstream probe(arg, std::ios::binary | std::ios::ate);
        if (probe) {
            const std::streamoff size = probe.tellg();
            probe.close();
            if (size < 0 || static_cast<uint64_t>(size) == 0 ||
                static_cast<uint64_t>(size) > kGpuFbXferMaxBytes) {
                if (err)
                    *err = "invalid file size (1 .. 64MiB): " + arg;
                return false;
            }
            *kind = xfer_payload_kind::file;
            *file_path = arg;
            if (direction == PCIE_GPU_FB_H2D)
                return read_binary_file(arg, buf, err);
            /* D2H: existing file size selects length; contents are overwritten after xfer. */
            buf->assign(static_cast<size_t>(size), 0);
            return true;
        }
    }

    if (direction == PCIE_GPU_FB_H2D && parse_hex_payload(arg, buf)) {
        if (buf->empty() || buf->size() > kGpuFbXferMaxBytes) {
            if (err)
                *err = "invalid hex payload size (1 .. 64MiB)";
            return false;
        }
        *kind = xfer_payload_kind::hex;
        return true;
    }

    if (err) {
        if (direction == PCIE_GPU_FB_D2H)
            *err = "expected <bytes> or existing <binary file path> (size selects length)";
        else
            *err = "expected <bytes>, <binary file path>, or <hex data>";
    }
    return false;
}

} /* namespace */

namespace pcie_util {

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

void show_pci_tree(std::ostream &out)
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

    std::vector<pci_tree_dev> devices;
    devices.reserve(names.size());
    for (const std::string &name : names) {
        pci_tree_dev node;
        if (!load_pci_tree_dev(name, &node)) {
            out << name << ": open/query failed: " << std::strerror(errno) << "\n";
            continue;
        }
        devices.push_back(std::move(node));
    }
    if (devices.empty())
        return;

    std::sort(devices.begin(), devices.end(), [](const pci_tree_dev &a, const pci_tree_dev &b) {
        if (a.domain != b.domain)
            return a.domain < b.domain;
        if (a.bus != b.bus)
            return a.bus < b.bus;
        if (a.dev != b.dev)
            return a.dev < b.dev;
        return a.func < b.func;
    });

    pci_tree_bridge host;
    host.domain = 0xffff;
    host.primary = 0xff;
    host.secondary = 0;
    host.subordinate = 0xff;

    std::vector<std::unique_ptr<pci_tree_bridge>> bridge_storage;
    std::map<uint16_t, pci_tree_bridge *> domain_root;

    /* One synthetic root bridge per domain. */
    for (pci_tree_dev &d : devices) {
        if (domain_root.count(d.domain))
            continue;
        auto br = std::make_unique<pci_tree_bridge>();
        br->domain = d.domain;
        br->primary = 0xff;
        br->secondary = 0;
        br->subordinate = 0xff;
        domain_root[d.domain] = br.get();
        host.children.push_back(br.get());
        bridge_storage.push_back(std::move(br));
    }

    /* Real PCI bridges. */
    for (pci_tree_dev &d : devices) {
        if (!d.is_bridge)
            continue;
        auto br = std::make_unique<pci_tree_bridge>();
        br->br_dev = &d;
        br->domain = d.domain;
        br->primary = d.bus;
        br->secondary = d.secondary;
        br->subordinate = d.subordinate;
        bridge_storage.push_back(std::move(br));
    }

    /* Nest bridges under the tightest enclosing parent. */
    for (auto &owned : bridge_storage) {
        pci_tree_bridge *br = owned.get();
        if (!br->br_dev)
            continue; /* domain roots already under host */

        pci_tree_bridge *parent = domain_root[br->domain];
        for (auto &cand_owned : bridge_storage) {
            pci_tree_bridge *cand = cand_owned.get();
            if (cand == br || !cand->br_dev || cand->domain != br->domain)
                continue;
            if (br->primary >= cand->secondary && br->primary <= cand->subordinate) {
                if (!parent->br_dev ||
                    (cand->subordinate - cand->secondary) < (parent->subordinate - parent->secondary))
                    parent = cand;
            }
        }
        parent->children.push_back(br);
    }

    /* Ensure every bridge has its secondary bus entry before placing devices. */
    for (auto &owned : bridge_storage) {
        pci_tree_bridge *br = owned.get();
        if (br->br_dev)
            find_or_add_bus(br, br->domain, br->secondary);
        else
            find_or_add_bus(br, br->domain, 0);
    }

    /* Place each device on the bus of the tightest enclosing bridge. */
    for (pci_tree_dev &d : devices) {
        pci_tree_bridge *parent = find_bridge_for_bus(domain_root[d.domain], d.domain, d.bus);
        pci_tree_bus *bus = find_or_add_bus(parent, d.domain, d.bus);
        bus->devices.push_back(&d);
    }

    auto sort_devs = [](pci_tree_dev *a, pci_tree_dev *b) {
        if (a->dev != b->dev)
            return a->dev < b->dev;
        return a->func < b->func;
    };
    for (auto &owned : bridge_storage) {
        for (pci_tree_bus &bus : owned->buses)
            std::sort(bus.devices.begin(), bus.devices.end(), sort_devs);
    }

    /* Domain roots are host.children (reversed chain order in lspci; print ascending). */
    std::sort(host.children.begin(), host.children.end(),
              [](const pci_tree_bridge *a, const pci_tree_bridge *b) {
                  return a->domain < b->domain;
              });

    for (pci_tree_bridge *domain_br : host.children) {
        std::string line;
        show_tree_bridge(out, domain_br, &line);
    }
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

void gpu_mem_size(std::ostream &out, std::vector<std::string> args)
{
    if (args.empty() || args.size() > 2) {
        out << "usage: gpu-mem-size <bdf> [bar]\n";
        return;
    }

    const std::string &bdf = args[0];
    int want_bar = -1;
    if (args.size() == 2) {
        char *end = nullptr;
        const unsigned long bar = std::strtoul(args[1].c_str(), &end, 0);
        if (!end || *end != '\0' || bar >= PCIE_BAR_COUNT) {
            out << "invalid bar (0 .. " << (PCIE_BAR_COUNT - 1) << ")\n";
            return;
        }
        want_bar = static_cast<int>(bar);
    }

    pcie::Device dev(bdf.c_str());
    if (!dev) {
        out << bdf << ": open failed: " << std::strerror(errno) << "\n";
        return;
    }

    pcie_gpu_mem_info info{};
    const bool need_fb = (want_bar < 0 || want_bar == 0);
    /* get_gpu_mem_size also auto-binds; needed for BAR0 FB size and for ctl/BARs. */
    if (!dev.get_gpu_mem_size(&info)) {
        out << bdf << ": get gpu mem size failed: " << std::strerror(errno) << "\n";
        return;
    }

    if (need_fb) {
        out << bdf << " fb_size=" << info.size_bytes << " (" << info.memsize_mib << " MiB)"
            << " flags=0x" << std::hex << info.flags << std::dec;
        if (info.flags & PCIE_GPU_MEM_SDMA_READY)
            out << " sdma-ready";
        out << "\n";
    } else {
        out << bdf << "\n";
    }

    if (!dev.owned()) {
        out << bdf << ": bars unavailable (function not owned)\n";
        return;
    }

    pcie_bars bars{};
    if (!dev.get_bars(&bars)) {
        out << bdf << ": get bars failed: " << std::strerror(errno) << "\n";
        return;
    }

    if (want_bar >= 0) {
        const pcie_bar &bar = bars.bar[want_bar];
        if (bar.flags & PCIE_BAR_UNIMPLEMENTED) {
            out << "  bar" << want_bar << " unimplemented\n";
            return;
        }
        /* BAR0 = framebuffer (CONFIG_MEMSIZE); other BARs = PCI BAR length. */
        print_gpu_bar_size_line(out, static_cast<uint32_t>(want_bar), bar,
                                want_bar == 0 ? &info : nullptr);
        return;
    }

    for (uint32_t i = 0; i < PCIE_BAR_COUNT; i++) {
        if (bars.bar[i].flags & PCIE_BAR_UNIMPLEMENTED)
            continue;
        print_gpu_bar_size_line(out, i, bars.bar[i], i == 0 ? &info : nullptr);
    }
}

void gpu_fb_xfer(std::ostream &out, std::vector<std::string> args)
{
    if (args.size() != 4) {
        out << "usage: gpu-fb-xfer <bdf> <h2d|d2h> <fb_offset> <bytes|file|hex>\n";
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

    uint64_t fb_offset = 0;
    if (!parse_u64_strict(args[2], &fb_offset)) {
        out << "invalid fb_offset\n";
        return;
    }

    xfer_payload_kind kind = xfer_payload_kind::length;
    std::vector<uint8_t> buf;
    std::string file_path;
    std::string payload_err;
    if (!resolve_xfer_payload(args[3], direction, &kind, &buf, &file_path, &payload_err)) {
        out << payload_err << "\n";
        return;
    }

    pcie::Device dev(bdf.c_str());
    if (!dev) {
        out << bdf << ": open failed: " << std::strerror(errno) << "\n";
        return;
    }

    const size_t length = buf.size();
    const size_t show_n = length < 64 ? length : 64;
    std::vector<uint8_t> src_show(show_n);
    std::vector<uint8_t> dst_show(show_n);

    if (direction == PCIE_GPU_FB_H2D)
        std::memcpy(src_show.data(), buf.data(), show_n);

    if (!dev.gpu_fb_xfer(fb_offset, buf.data(), buf.size(), direction)) {
        out << bdf << ": gpu-fb-xfer failed: " << std::strerror(errno) << "\n";
        return;
    }

    if (direction == PCIE_GPU_FB_H2D) {
        /* Read back the first show_n bytes from FB as the destination view. */
        if (!dev.gpu_fb_xfer(fb_offset, dst_show.data(), show_n, PCIE_GPU_FB_D2H)) {
            out << bdf << ": gpu-fb-xfer OK, but dst readback failed: " << std::strerror(errno)
                << "\n";
            return;
        }
    } else {
        /* D2H: host buffer is the destination; FB content is the source. */
        std::memcpy(src_show.data(), buf.data(), show_n);
        std::memcpy(dst_show.data(), buf.data(), show_n);
        if (kind == xfer_payload_kind::file) {
            std::string write_err;
            if (!write_binary_file(file_path, buf.data(), buf.size(), &write_err)) {
                out << bdf << ": gpu-fb-xfer OK, but " << write_err << "\n";
                return;
            }
        }
    }

    out << bdf << ": " << dir_s << " fb_offset=0x" << std::hex << fb_offset << std::dec
        << " length=" << length << " OK";
    if (kind == xfer_payload_kind::file)
        out << " file=" << file_path;
    else if (kind == xfer_payload_kind::hex)
        out << " hex";
    out << "\n";
    print_bytes_line(out, "  src: ", src_show.data(), show_n);
    print_bytes_line(out, "  dst: ", dst_show.data(), show_n);
}

} /* namespace pcie_util */

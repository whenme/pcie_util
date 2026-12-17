/*
 * Copyright Advanced Micro Devices, Inc. All rights reserved.
 */
#include "pcie_lib.h"

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <inttypes.h>
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <string>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

static int pcie_fail()
{
    return -1;
}

static int pcie_ctl_fd(pcie_dev *dev)
{
    if (!dev || dev->ctl_fd < 0) {
        errno = ENODEV;
        return -1;
    }
    return 0;
}

int pcie_list(char names[][PCIE_BDF_MAX], int max_names)
{
    if (!names || max_names <= 0) {
        errno = EINVAL;
        return -1;
    }

    DIR *dir = opendir(PCIE_DEV_ROOT);
    if (!dir)
        return -1;

    int count = 0;
    while (dirent *ent = readdir(dir)) {
        char path[PCIE_DEV_PATH_MAX];
        struct stat st{};

        if (ent->d_name[0] == '.')
            continue;
        const size_t namelen = std::strlen(ent->d_name);
        if (namelen == 0 || namelen >= PCIE_BDF_MAX)
            continue;
        if (static_cast<size_t>(std::snprintf(path, sizeof(path), "%s/%s", PCIE_DEV_ROOT,
                                              ent->d_name)) >= sizeof(path))
            continue;
        if (stat(path, &st) < 0 || !S_ISDIR(st.st_mode))
            continue;
        if (count >= max_names) {
            errno = ENOSPC;
            closedir(dir);
            return -1;
        }
        std::memcpy(names[count], ent->d_name, namelen + 1);
        count++;
    }
    closedir(dir);
    return count;
}

std::vector<std::string> pcie::list_devices()
{
    char names[256][PCIE_BDF_MAX];
    errno = 0;
    const int count = pcie_list(names, 256);
    std::vector<std::string> out;
    if (count < 0)
        return out;
    errno = 0;
    out.reserve(static_cast<size_t>(count));
    for (uint32_t i = 0; i < static_cast<uint32_t>(count); i++)
        out.emplace_back(names[i]);
    return out;
}

int pcie_open(pcie_dev *dev, const char *bdf, bool exclusive)
{
    char config_path[PCIE_DEV_PATH_MAX + 16];
    char ctl_path[PCIE_DEV_PATH_MAX + 16];

    if (!dev || !bdf || !bdf[0] || std::strlen(bdf) >= PCIE_BDF_MAX) {
        errno = EINVAL;
        return pcie_fail();
    }

    std::memset(dev, 0, sizeof(*dev));
    dev->config_fd = -1;
    dev->ctl_fd = -1;
    std::snprintf(dev->bdf, sizeof(dev->bdf), "%s", bdf);
    if (static_cast<size_t>(std::snprintf(dev->path, sizeof(dev->path), "%s/%s", PCIE_DEV_ROOT,
                                          bdf)) >= sizeof(dev->path)) {
        errno = ENAMETOOLONG;
        return pcie_fail();
    }
    std::snprintf(config_path, sizeof(config_path), "%s/config", dev->path);
    std::snprintf(ctl_path, sizeof(ctl_path), "%s/ctl", dev->path);

    int flags = O_RDWR | O_CLOEXEC;
    dev->config_fd = ::open(config_path, flags);
    if (dev->config_fd < 0)
        return pcie_fail();

    flags = O_RDWR | O_CLOEXEC;
    if (exclusive)
        flags |= O_EXCL;
    dev->ctl_fd = ::open(ctl_path, flags);
    /* ctl is optional: present only when the driver owns the function. */
    if (dev->ctl_fd < 0 && exclusive) {
        ::close(dev->config_fd);
        dev->config_fd = -1;
        return pcie_fail();
    }
    return 0;
}

void pcie_close(pcie_dev *dev)
{
    if (!dev)
        return;
    if (dev->ctl_fd >= 0)
        ::close(dev->ctl_fd);
    if (dev->config_fd >= 0)
        ::close(dev->config_fd);
    dev->ctl_fd = -1;
    dev->config_fd = -1;
}

static int pcie_read_hex_file(const char *path, uint64_t *value)
{
    const int fd = ::open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;

    char buf[64];
    const ssize_t n = ::read(fd, buf, sizeof(buf) - 1);
    ::close(fd);
    if (n <= 0)
        return -1;
    buf[n] = '\0';

    char *end = nullptr;
    errno = 0;
    *value = std::strtoull(buf, &end, 0);
    if (errno || end == buf)
        return -1;
    return 0;
}

int pcie_get_info(pcie_dev *dev, pcie_info *info)
{
    if (!dev || !info) {
        errno = EINVAL;
        return pcie_fail();
    }

    if (dev->ctl_fd >= 0) {
        if (ioctl(dev->ctl_fd, PCIE_GET_INFO, info) < 0)
            return pcie_fail();
        return 0;
    }

    /* Enumeration-only: synthesize identity from attribute files + BDF. */
    uint64_t vendor = 0;
    uint64_t device = 0;
    uint64_t class_code = 0;
    uint32_t domain = 0;
    uint32_t bus = 0;
    uint32_t d = 0;
    uint32_t f = 0;

    std::memset(info, 0, sizeof(*info));
    if (std::sscanf(dev->bdf, "%" SCNx32 ":%" SCNx32 ":%" SCNx32 ".%" SCNx32, &domain, &bus, &d,
                    &f) != 4) {
        errno = EINVAL;
        return pcie_fail();
    }
    info->domain = static_cast<uint16_t>(domain);
    info->bus = static_cast<uint8_t>(bus);
    info->dev = static_cast<uint8_t>(d);
    info->func = static_cast<uint8_t>(f);

    char attr[PCIE_DEV_PATH_MAX + 16];
    std::snprintf(attr, sizeof(attr), "%s/vendor", dev->path);
    if (pcie_read_hex_file(attr, &vendor) < 0)
        return pcie_fail();
    std::snprintf(attr, sizeof(attr), "%s/device", dev->path);
    if (pcie_read_hex_file(attr, &device) < 0)
        return pcie_fail();
    std::snprintf(attr, sizeof(attr), "%s/class", dev->path);
    if (pcie_read_hex_file(attr, &class_code) < 0)
        return pcie_fail();

    info->vendor = static_cast<uint16_t>(vendor);
    info->device_id = static_cast<uint16_t>(device);
    info->class_code = static_cast<uint32_t>(class_code);
    info->config_size = 256;
    info->numa_node = -1;
    return 0;
}

int pcie_get_bars(pcie_dev *dev, pcie_bars *bars)
{
    if (!dev || !bars) {
        errno = EINVAL;
        return pcie_fail();
    }
    if (pcie_ctl_fd(dev) < 0)
        return pcie_fail();
    if (ioctl(dev->ctl_fd, PCIE_GET_BARS, bars) < 0)
        return pcie_fail();
    return 0;
}

int pcie_cfg_read(pcie_dev *dev, uint32_t offset, void *buf, size_t length)
{
    if (!dev || dev->config_fd < 0 || (!buf && length)) {
        errno = EINVAL;
        return pcie_fail();
    }
    const ssize_t n = pread(dev->config_fd, buf, length, static_cast<off_t>(offset));
    if (n < 0)
        return pcie_fail();
    if (static_cast<size_t>(n) != length) {
        errno = EIO;
        return pcie_fail();
    }
    return 0;
}

int pcie_cfg_write(pcie_dev *dev, uint32_t offset, const void *buf, size_t length)
{
    if (!dev || dev->config_fd < 0 || (!buf && length)) {
        errno = EINVAL;
        return pcie_fail();
    }
    const ssize_t n = pwrite(dev->config_fd, buf, length, static_cast<off_t>(offset));
    if (n < 0)
        return pcie_fail();
    if (static_cast<size_t>(n) != length) {
        errno = EIO;
        return pcie_fail();
    }
    return 0;
}

int pcie_cfg_read_width(pcie_dev *dev, uint32_t offset, uint32_t width, uint32_t *value)
{
    if (!dev || !value) {
        errno = EINVAL;
        return pcie_fail();
    }
    if (dev->ctl_fd >= 0) {
        pcie_cfg cfg{};
        cfg.offset = offset;
        cfg.width = width;
        if (ioctl(dev->ctl_fd, PCIE_CFG_READ, &cfg) < 0)
            return pcie_fail();
        *value = cfg.value;
        return 0;
    }

    if (width != 1 && width != 2 && width != 4) {
        errno = EINVAL;
        return pcie_fail();
    }
    *value = 0;
    return pcie_cfg_read(dev, offset, value, width);
}

int pcie_cfg_write_width(pcie_dev *dev, uint32_t offset, uint32_t width, uint32_t value)
{
    if (!dev) {
        errno = EINVAL;
        return pcie_fail();
    }
    if (dev->ctl_fd >= 0) {
        pcie_cfg cfg{};
        cfg.offset = offset;
        cfg.width = width;
        cfg.value = value;
        if (ioctl(dev->ctl_fd, PCIE_CFG_WRITE, &cfg) < 0)
            return pcie_fail();
        return 0;
    }

    if (width != 1 && width != 2 && width != 4) {
        errno = EINVAL;
        return pcie_fail();
    }
    return pcie_cfg_write(dev, offset, &value, width);
}

int pcie_map_bar(pcie_dev *dev, uint32_t bar, bool write_combine, uint64_t offset, size_t length,
                 pcie_map *map)
{
    if (!dev || !map || length == 0 || bar >= PCIE_BAR_COUNT) {
        errno = EINVAL;
        return pcie_fail();
    }

    pcie_bars bars{};
    if (pcie_get_bars(dev, &bars) < 0)
        return pcie_fail();
    if (!(bars.bar[bar].flags & PCIE_BAR_MEM) || bars.bar[bar].length == 0) {
        errno = ENODEV;
        return pcie_fail();
    }

    const uint64_t bar_len = bars.bar[bar].length;
    if (offset >= bar_len) {
        errno = EINVAL;
        return pcie_fail();
    }
    const uint64_t max_len = bar_len - offset;
    if (static_cast<uint64_t>(length) > max_len)
        length = static_cast<size_t>(max_len);

    const long page = sysconf(_SC_PAGESIZE);
    if (page <= 0) {
        errno = EINVAL;
        return pcie_fail();
    }
    const uint64_t page_mask = static_cast<uint64_t>(page) - 1;
    /* Same rule as sysfs resourceN: mmap file offset must be page-aligned. */
    if ((offset & page_mask) != 0) {
        errno = EINVAL;
        return pcie_fail();
    }

    char path[PCIE_DEV_PATH_MAX + 32];
    if (write_combine)
        std::snprintf(path, sizeof(path), "%s/resource%u_wc", dev->path, bar);
    else
        std::snprintf(path, sizeof(path), "%s/resource%u", dev->path, bar);

    const int fd = ::open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0)
        return pcie_fail();

    /*
     * BAR start may be unaligned; the kernel maps the containing page and
     * the caller advances by the same page skew as for offset 0.
     */
    const uint64_t phys = bars.bar[bar].start + offset;
    const uint64_t delta = phys & page_mask;
    const size_t map_length = static_cast<size_t>(
        (static_cast<uint64_t>(length) + delta + static_cast<uint64_t>(page) - 1) & ~page_mask);

    int prot = PROT_READ;
    if (!(bars.bar[bar].flags & PCIE_BAR_READONLY))
        prot |= PROT_WRITE;

    void *page_ptr =
        mmap(nullptr, map_length, prot, MAP_SHARED, fd, static_cast<off_t>(offset));
    if (page_ptr == MAP_FAILED) {
        const int err = errno;
        ::close(fd);
        errno = err;
        return pcie_fail();
    }

    map->fd = fd;
    map->page = page_ptr;
    map->map_length = map_length;
    map->addr = static_cast<uint8_t *>(page_ptr) + delta;
    map->length = length;
    map->offset = offset;
    return 0;
}

int pcie_unmap_bar(pcie_map *map)
{
    if (!map || !map->page || map->map_length == 0) {
        errno = EINVAL;
        return pcie_fail();
    }
    if (munmap(map->page, map->map_length) < 0)
        return pcie_fail();
    if (map->fd >= 0)
        ::close(map->fd);
    map->fd = -1;
    map->page = nullptr;
    map->addr = nullptr;
    map->length = 0;
    map->map_length = 0;
    map->offset = 0;
    return 0;
}

int pcie_io_read(pcie_dev *dev, uint32_t bar, uint64_t offset, uint32_t width, uint32_t *value)
{
    if (!dev || !value) {
        errno = EINVAL;
        return pcie_fail();
    }
    if (pcie_ctl_fd(dev) < 0)
        return pcie_fail();

    pcie_port port{};
    port.bar = bar;
    port.offset = offset;
    port.width = width;
    if (ioctl(dev->ctl_fd, PCIE_IO_READ, &port) < 0)
        return pcie_fail();
    *value = port.value;
    return 0;
}

int pcie_io_write(pcie_dev *dev, uint32_t bar, uint64_t offset, uint32_t width, uint32_t value)
{
    if (!dev) {
        errno = EINVAL;
        return pcie_fail();
    }
    if (pcie_ctl_fd(dev) < 0)
        return pcie_fail();

    pcie_port port{};
    port.bar = bar;
    port.offset = offset;
    port.width = width;
    port.value = value;
    if (ioctl(dev->ctl_fd, PCIE_IO_WRITE, &port) < 0)
        return pcie_fail();
    return 0;
}

int pcie_irq_alloc(pcie_dev *dev, uint32_t count, uint32_t mode, struct pcie_irq_alloc *out)
{
    if (!dev) {
        errno = EINVAL;
        return pcie_fail();
    }
    if (pcie_ctl_fd(dev) < 0)
        return pcie_fail();

    struct pcie_irq_alloc alloc{};
    alloc.count = count;
    alloc.mode = mode;
    if (ioctl(dev->ctl_fd, PCIE_IRQ_ALLOC, &alloc) < 0)
        return pcie_fail();
    if (out)
        *out = alloc;
    return 0;
}

int pcie_irq_free(pcie_dev *dev)
{
    if (!dev) {
        errno = EINVAL;
        return pcie_fail();
    }
    if (pcie_ctl_fd(dev) < 0)
        return pcie_fail();
    if (ioctl(dev->ctl_fd, PCIE_IRQ_FREE) < 0)
        return pcie_fail();
    return 0;
}

int pcie_irq_wait(pcie_dev *dev, uint32_t vector, uint32_t timeout_ms, uint64_t last_seen,
                  uint64_t *count)
{
    if (!dev || !count) {
        errno = EINVAL;
        return pcie_fail();
    }
    if (pcie_ctl_fd(dev) < 0)
        return pcie_fail();

    struct pcie_irq_wait wait{};
    wait.vector = vector;
    wait.timeout_ms = timeout_ms;
    wait.last_seen = last_seen;
    if (ioctl(dev->ctl_fd, PCIE_IRQ_WAIT, &wait) < 0)
        return pcie_fail();
    *count = wait.count;
    return 0;
}

int pcie_set_master(pcie_dev *dev, bool enable)
{
    if (!dev) {
        errno = EINVAL;
        return pcie_fail();
    }
    if (pcie_ctl_fd(dev) < 0)
        return pcie_fail();

    pcie_master master{};
    master.enable = enable ? 1u : 0u;
    if (ioctl(dev->ctl_fd, PCIE_SET_MASTER, &master) < 0)
        return pcie_fail();
    return 0;
}

static int pcie_sysfs_write(const char *path, const char *text)
{
    const int fd = ::open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    const size_t len = std::strlen(text);
    const ssize_t n = ::write(fd, text, len);
    const int saved = errno;
    ::close(fd);
    if (n < 0 || static_cast<size_t>(n) != len) {
        errno = (n < 0) ? saved : EIO;
        return -1;
    }
    return 0;
}

static int pcie_driver_name(const char *bdf, char *name, size_t name_len)
{
    char link[PCIE_DEV_PATH_MAX];
    char target[PATH_MAX];

    if (!bdf || !name || name_len < 2) {
        errno = EINVAL;
        return -1;
    }

    std::snprintf(link, sizeof(link), "/sys/bus/pci/devices/%s/driver", bdf);
    const ssize_t n = ::readlink(link, target, sizeof(target) - 1);
    if (n < 0)
        return -1;
    target[n] = '\0';

    const char *base = std::strrchr(target, '/');
    base = base ? base + 1 : target;
    if (std::snprintf(name, name_len, "%s", base) >= static_cast<int>(name_len)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    return 0;
}

int pcie_ensure_gpu_bound(const char *bdf)
{
    char driver[64];
    char path[PCIE_DEV_PATH_MAX];
    char id_buf[32];
    uint64_t vendor = 0;
    uint64_t device = 0;
    int saved;

    if (!bdf || !bdf[0] || std::strlen(bdf) >= PCIE_BDF_MAX) {
        errno = EINVAL;
        return pcie_fail();
    }

    if (pcie_driver_name(bdf, driver, sizeof(driver)) == 0) {
        if (std::strcmp(driver, "pcie_drv") == 0)
            return 0;
        errno = EBUSY;
        return pcie_fail();
    }
    if (errno != ENOENT)
        return pcie_fail();

    std::snprintf(path, sizeof(path), "%s/%s/vendor", PCIE_DEV_ROOT, bdf);
    if (pcie_read_hex_file(path, &vendor) < 0)
        return pcie_fail();
    std::snprintf(path, sizeof(path), "%s/%s/device", PCIE_DEV_ROOT, bdf);
    if (pcie_read_hex_file(path, &device) < 0)
        return pcie_fail();
    if (vendor != 0x1002) {
        errno = ENODEV;
        return pcie_fail();
    }

    std::snprintf(id_buf, sizeof(id_buf), "%04x %04x", static_cast<unsigned>(vendor),
                  static_cast<unsigned>(device));
    if (pcie_sysfs_write("/sys/bus/pci/drivers/pcie_drv/new_id", id_buf) < 0) {
        /* -EEXIST from the kernel surfaces as EEXIST or EINVAL; bind may still work. */
        saved = errno;
        if (saved != EEXIST && saved != EINVAL && saved != EBUSY)
            return pcie_fail();
    }

    if (pcie_driver_name(bdf, driver, sizeof(driver)) == 0) {
        if (std::strcmp(driver, "pcie_drv") == 0)
            return 0;
        errno = EBUSY;
        return pcie_fail();
    }

    if (pcie_sysfs_write("/sys/bus/pci/drivers/pcie_drv/bind", bdf) < 0)
        return pcie_fail();

    if (pcie_driver_name(bdf, driver, sizeof(driver)) < 0 ||
        std::strcmp(driver, "pcie_drv") != 0) {
        errno = ENODEV;
        return pcie_fail();
    }
    return 0;
}

int pcie_get_gpu_mem_size(pcie_dev *dev, pcie_gpu_mem_info *info)
{
    if (!dev || !info) {
        errno = EINVAL;
        return pcie_fail();
    }
    if (pcie_ctl_fd(dev) < 0)
        return pcie_fail();
    if (pcie_ensure_gpu_bound(dev->bdf) < 0)
        return pcie_fail();
    if (ioctl(dev->ctl_fd, PCIE_GET_GPU_MEM_SIZE, info) < 0)
        return pcie_fail();
    return 0;
}

int pcie_gpu_fb_xfer(pcie_dev *dev, uint64_t fb_offset, void *host_ptr, size_t length,
                     uint32_t direction)
{
    if (!dev || (!host_ptr && length)) {
        errno = EINVAL;
        return pcie_fail();
    }
    if (pcie_ctl_fd(dev) < 0)
        return pcie_fail();
    if (pcie_ensure_gpu_bound(dev->bdf) < 0)
        return pcie_fail();

    struct pcie_gpu_fb_xfer req {};
    req.fb_offset = fb_offset;
    req.host_ptr = reinterpret_cast<uint64_t>(host_ptr);
    req.length = length;
    req.direction = direction;
    if (ioctl(dev->ctl_fd, PCIE_GPU_FB_XFER, &req) < 0)
        return pcie_fail();
    return 0;
}

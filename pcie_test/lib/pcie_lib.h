/*
 * User-space side of the pcie demo.
 *
 * Opens the /dev/pcie/<bdf>/ tree:
 *   config  - configuration space (always present after enumeration)
 *   ctl     - ioctl surface when the driver owns the function
 *   resourceN[_wc] - BAR mmap (windowed via page-aligned offset)
 *
 * Copyright Advanced Micro Devices, Inc. All rights reserved.
 */
#ifndef PCIE_LIB_H
#define PCIE_LIB_H

#include "pcie_uapi.h"

#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>
#include <string>

#define PCIE_DEV_PATH_MAX 128
#define PCIE_BDF_MAX 32

struct pcie_dev {
    int config_fd;
    int ctl_fd; /* -1 when the function is not owned */
    char bdf[PCIE_BDF_MAX];
    char path[PCIE_DEV_PATH_MAX];
};

struct pcie_map {
    void *addr;
    size_t length;
    void *page;
    size_t map_length;
    int fd;
    uint64_t offset; /* byte offset within the BAR that addr maps */
};

/* Directory names under /dev/pcie. Returns the count, or -1 with errno. */
int pcie_list(char names[][PCIE_BDF_MAX], int max_names);

/* exclusive is O_EXCL on ctl when present. Always opens config. */
int pcie_open(struct pcie_dev *dev, const char *bdf, bool exclusive);
void pcie_close(struct pcie_dev *dev);

int pcie_get_info(struct pcie_dev *dev, struct pcie_info *info);
int pcie_get_bars(struct pcie_dev *dev, struct pcie_bars *bars);

/* pread/pwrite of configuration space via /dev/pcie/<bdf>/config. */
int pcie_cfg_read(struct pcie_dev *dev, uint32_t offset, void *buf, size_t length);
int pcie_cfg_write(struct pcie_dev *dev, uint32_t offset, const void *buf, size_t length);

int pcie_cfg_read_width(struct pcie_dev *dev, uint32_t offset, uint32_t width, uint32_t *value);
int pcie_cfg_write_width(struct pcie_dev *dev, uint32_t offset, uint32_t width, uint32_t value);

/*
 * Map a memory BAR window via /dev/pcie/<bdf>/resourceN[_wc].
 * offset is a page-aligned byte offset within the BAR; addr points at that
 * BAR offset. length may be smaller than the BAR (windowed access to large
 * framebuffer BARs). Pass offset 0 to map from the BAR start.
 */
int pcie_map_bar(struct pcie_dev *dev, uint32_t bar, bool write_combine, uint64_t offset,
                 size_t length, struct pcie_map *map);
int pcie_unmap_bar(struct pcie_map *map);

int pcie_io_read(struct pcie_dev *dev, uint32_t bar, uint64_t offset, uint32_t width,
                 uint32_t *value);
int pcie_io_write(struct pcie_dev *dev, uint32_t bar, uint64_t offset, uint32_t width,
                  uint32_t value);

int pcie_irq_alloc(pcie_dev *dev, uint32_t count, uint32_t mode, struct pcie_irq_alloc *out);
int pcie_irq_free(struct pcie_dev *dev);
int pcie_irq_wait(struct pcie_dev *dev, uint32_t vector, uint32_t timeout_ms, uint64_t last_seen,
                  uint64_t *count);

int pcie_set_master(struct pcie_dev *dev, bool enable);

/*
 * Ensure an AMD GPU function is bound to pcie_drv (sysfs new_id + bind).
 * No-op if already bound. Fails with EBUSY if another driver owns it.
 */
int pcie_ensure_gpu_bound(const char *bdf);

/* AMD GPU FB size / SDMA xfer; auto-binds unbound AMD GPUs to pcie_drv. */
int pcie_get_gpu_mem_size(struct pcie_dev *dev, struct pcie_gpu_mem_info *info);
int pcie_gpu_fb_xfer(struct pcie_dev *dev, uint64_t fb_offset, void *host_ptr, size_t length,
                     uint32_t direction);

namespace pcie {

std::vector<std::string> list_devices();

class MappedBar {
public:
    MappedBar() = default;
    ~MappedBar() { reset(); }

    MappedBar(const MappedBar &) = delete;
    MappedBar &operator=(const MappedBar &) = delete;

    MappedBar(MappedBar &&other) noexcept { *this = std::move(other); }
    MappedBar &operator=(MappedBar &&other) noexcept
    {
        if (this != &other) {
            reset();
            map_ = other.map_;
            active_ = other.active_;
            other.active_ = false;
            other.map_ = {};
        }
        return *this;
    }

    void *addr() const { return active_ ? map_.addr : nullptr; }
    size_t length() const { return active_ ? map_.length : 0; }
    uint64_t offset() const { return active_ ? map_.offset : 0; }
    explicit operator bool() const { return active_; }

    template <typename T>
    volatile T *as() const
    {
        return static_cast<volatile T *>(addr());
    }

    void reset()
    {
        if (active_) {
            pcie_unmap_bar(&map_);
            active_ = false;
            map_ = {};
        }
    }

private:
    friend class Device;
    explicit MappedBar(pcie_map map) : map_(map), active_(true) {}

    pcie_map map_{};
    bool active_ = false;
};

class Device {
public:
    Device() { reset_dev(); }
    explicit Device(const char *bdf, bool exclusive = false)
    {
        reset_dev();
        open(bdf, exclusive);
    }
    ~Device() { close(); }

    Device(const Device &) = delete;
    Device &operator=(const Device &) = delete;

    Device(Device &&other) noexcept { *this = std::move(other); }
    Device &operator=(Device &&other) noexcept
    {
        if (this != &other) {
            close();
            dev_ = other.dev_;
            open_ = other.open_;
            other.open_ = false;
            other.reset_dev();
        }
        return *this;
    }

    bool open(const char *bdf, bool exclusive = false)
    {
        close();
        if (pcie_open(&dev_, bdf, exclusive) < 0)
            return false;
        open_ = true;
        return true;
    }

    void close()
    {
        if (open_) {
            pcie_close(&dev_);
            open_ = false;
            reset_dev();
        }
    }

    explicit operator bool() const { return open_; }
    bool owned() const { return open_ && dev_.ctl_fd >= 0; }
    const char *bdf() const { return open_ ? dev_.bdf : ""; }
    pcie_dev *raw() { return open_ ? &dev_ : nullptr; }
    const pcie_dev *raw() const { return open_ ? &dev_ : nullptr; }

    bool get_info(pcie_info *info) const
    {
        return open_ && pcie_get_info(const_cast<pcie_dev *>(&dev_), info) == 0;
    }

    bool get_bars(pcie_bars *bars) const
    {
        return open_ && pcie_get_bars(const_cast<pcie_dev *>(&dev_), bars) == 0;
    }

    bool cfg_read(uint32_t offset, void *buf, size_t length) const
    {
        return open_ && pcie_cfg_read(const_cast<pcie_dev *>(&dev_), offset, buf, length) == 0;
    }

    bool cfg_write(uint32_t offset, const void *buf, size_t length) const
    {
        return open_ && pcie_cfg_write(const_cast<pcie_dev *>(&dev_), offset, buf, length) == 0;
    }

    MappedBar map_bar(uint32_t bar, bool write_combine, size_t length, uint64_t offset = 0) const
    {
        pcie_map map{};
        if (!open_ || pcie_map_bar(const_cast<pcie_dev *>(&dev_), bar, write_combine, offset,
                                   length, &map) < 0)
            return {};
        return MappedBar(map);
    }

    bool get_gpu_mem_size(pcie_gpu_mem_info *info) const
    {
        return open_ && pcie_get_gpu_mem_size(const_cast<pcie_dev *>(&dev_), info) == 0;
    }

    bool gpu_fb_xfer(uint64_t fb_offset, void *host_ptr, size_t length, uint32_t direction) const
    {
        return open_ && pcie_gpu_fb_xfer(const_cast<pcie_dev *>(&dev_), fb_offset, host_ptr, length,
                                         direction) == 0;
    }

private:
    void reset_dev()
    {
        dev_ = {};
        dev_.config_fd = -1;
        dev_.ctl_fd = -1;
    }

    pcie_dev dev_{};
    bool open_ = false;
};

} /* namespace pcie */

#endif /* PCIE_LIB_H */

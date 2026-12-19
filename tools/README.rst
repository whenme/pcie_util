pcie demo driver
===================

``pcie`` is a Linux PCI driver demo for the PCI interconnect. It hides PCI
enumeration and privileged access behind a simple file tree under
``/dev/pcie``, so a user does not need to understand sysfs layout or
``/dev/mem``.

Build and load it on a Linux machine that has the headers for the running
kernel (``/lib/modules/$(uname -r)/build``). This tree is source only; it is
not built from the Windows checkout.

What stays where
----------------

``executor`` and the tests stay a user-space program. Register definitions,
IP libraries, the HAL, and ``PciInterconnect`` stay in that process. Indirect
index/data sequences, including SMN, stay there too: they are ordinary stores
and loads on a mapped BAR.

The kernel module owns:

* PCI enumeration into ``/dev/pcie/<bdf>/``
* configuration-space read and write (``config``)
* identity attributes (``vendor``, ``device``, ``class``)
* when a function is bound: memory-BAR ``mmap``, I/O-port ioctl, IRQ wait,
  bus-master enable

A test still asks an engine for a register. It does not open sysfs, choose a
BAR page attribute, or map ``/dev/mem``.

Simple user interface
---------------------

After load, every PCI function appears as a directory (same idea as
``/sys/bus/pci/devices/<bdf>``)::

    /dev/pcie/
      0000:00:1f.0/
        vendor      # text: 0x8086
        device      # text: 0x1234
        class       # text: 0x060000
        config      # binary configuration space
      0000:40:00.0/
        vendor
        device
        class
        config
        ctl                 # ioctl (info/BARs/config/I/O/master)
        bar0_mem            # read/write memory BAR 0
        resource0           # mmap uncached memory BAR 0
        resource0_wc        # mmap write-combine BAR 0
        bar2_mem
        resource2
        resource2_wc
        ...

Shell examples (no PCI expertise required)::

    ls /dev/pcie
    cat /dev/pcie/0000:40:00.0/vendor
    cat /dev/pcie/0000:40:00.0/device
    cat /dev/pcie/0000:40:00.0/class
    dd if=/dev/pcie/0000:40:00.0/config bs=4 count=1 status=none | hexdump -C

Architecture
------------

::

    executor                         user process
        |
        IP libraries, register definitions, HAL
        |
        PciInterconnect                  unchanged PCI class
        |
        Linux accessors                  this demo's pcie_executor library
        |   open /dev/pcie/<bdf>/...
        v
    /dev/pcie/<bdf>/{vendor,device,class,config,ctl,barN_*,resourceN*}
        |
        pciefs + pcie_drv.ko
        |   bus walk / notifier (enumerate all functions)
        |   pci_driver probe (optional own)
        |   pci_enable_device, request regions, mmap, IRQ
        v
    Linux PCI core / one pci_dev

Two modes:

* **Enumerate (default)** — every function gets ``vendor`` / ``device`` /
  ``class`` / ``config``. No BAR claim.
* **Own (lab bind)** — optional; enables IRQ alloc/wait on ``ctl``.

Source tree
-----------

=============================== ==========================================
Path                            Role
=============================== ==========================================
``include/pcie_uapi.h``      ioctl structures and path constants
``pcie_driver/pcie_core.c``       pci_driver, config/BAR/IRQ helpers
``pcie_driver/pcie_fs.c``         ``pciefs`` mount and ``/dev/pcie`` tree
``pcie_driver/pcie_gpu_fb.c``     AMD GPU FB size + SDMA xfer (optional)
``pcie_driver/pcie_internal.h``   shared kernel declarations
``pcie_driver/Makefile``             target-board kbuild (not built by CMake)
``pcie_test/pcie_lib.cpp``     open, config, mmap, I/O, IRQ helpers
``pcie_test/pcie_executor.cpp``    list functions and print identity/config
``CMakeLists.txt``              pcie_executor only (configure in build.driver)
=============================== ==========================================

``pcie_test/pcie_lib.cpp`` is the stand-in for these PCI files:

=============================================== ===========================
Library call                                    PCI file it would replace
=============================================== ===========================
``pcie_list``, ``pcie_open``              ``pci_enumeration.cpp``
``pcie_cfg_read``, ``pcie_cfg_write``     configuration accessor
``pcie_map_bar``                             ``pci_device_memory_accessor.cpp``
``pcie_io_read``, ``pcie_io_write``       ``pci_device_io_accessor.cpp``
``pcie_irq_*``                               interrupt requester / receiver
=============================================== ===========================

Build
-----

``pcie_executor`` is built on the host / build server with CMake. The kernel module
is built on the target board with Make (it needs that board's running-kernel
headers).

pcie_executor (host)::

    mkdir -p ../build.driver
    cd ../build.driver
    cmake ../demo_driver
    make

Output: ``../build.driver/pcie_executor``.

Driver (target board)::

    make -C pcie_driver

Output: ``pcie_driver/pcie_drv.ko``. Needs ``gcc`` and
``/lib/modules/$(uname -r)/build`` on the board. ``make -C pcie_driver clean``
removes the module objects.

Load
----

On the target, insert the module::

    sudo insmod pcie_driver/pcie_drv.ko

On success the module registers ``pciefs`` and mounts it at ``/dev/pcie``.
If automount fails, mount manually::

    sudo mkdir -p /dev/pcie
    sudo mount -t pciefs none /dev/pcie

Enumeration does not claim devices. For every PCI function,
``vendor`` / ``device`` / ``class`` / ``config`` / ``ctl`` appear immediately.
Any implemented BAR also gets ``barN_mem`` or ``barN_io`` (read/write) and
memory BARs get ``resourceN`` / ``resourceN_wc`` (mmap), without binding.

Bind one function only when you need IRQ alloc/wait through ``ctl``. If
``amdgpu`` already owns that function, unbind it first::

    echo 1002 744c > /sys/bus/pci/drivers/pcie_drv/new_id
    echo 0000:03:00.0 > /sys/bus/pci/drivers/amdgpu/unbind
    echo 0000:03:00.0 > /sys/bus/pci/drivers/pcie_drv/bind

Or pass ids at load time (``device_id=0xffffffff`` matches every device of
that vendor)::

    sudo insmod pcie_driver/pcie_drv.ko vendor_id=0x1002 device_id=0x744c

A successful probe enables IRQ ioctls on the existing ``ctl`` node. The kernel
log line is ``pcie_drv bound; owned files under /dev/pcie/<bdf>``.

Give the node back when finished::

    echo 0000:03:00.0 > /sys/bus/pci/drivers/pcie_drv/unbind
    echo 0000:03:00.0 > /sys/bus/pci/drivers/amdgpu/bind
    sudo rmmod pcie_drv

``rmmod`` unmounts ``pciefs`` and removes ``/dev/pcie``. Close any open
files under ``/dev/pcie`` first (open handles keep the module busy). A
process blocked in an interrupt wait is woken and the ioctl returns
``ENODEV``.

Module parameters
-----------------

======================= ==================================================
Parameter               Meaning
======================= ==================================================
``vendor_id``           Vendor to bind at load. ``0`` binds nothing.
``device_id``           Device to bind. ``0xffffffff`` is any device of ``vendor_id``.
``bus_master``          ``1`` calls ``pci_set_master`` in probe. Default ``0``.
``auto_bind_gpu``       ``Y`` (default) auto-binds unbound AMD GPU display/accel
                        functions at load for FB size / SDMA ioctls. Skips devices
                        already claimed (e.g. by ``amdgpu``). ``N`` disables.
``allow_bar_cfg_write`` ``1`` allows configuration writes that cover BAR or ROM registers. Default ``0``.
``pcie_gid``             Extra group id allowed to open ``config`` / ``ctl`` / ``resource*``. Root (``CAP_SYS_RAWIO``) is always allowed.
======================= ==================================================

``vendor`` / ``device`` / ``class`` are world-readable. ``config``, ``ctl``,
and ``resource*`` require ``CAP_SYS_RAWIO`` or membership in ``pcie_gid``.

Bus master stays off unless ``bus_master=1`` or the process calls
``PCIE_SET_MASTER``.

Run the demo
------------

``pcie_executor`` is an interactive CLI (no command-line parameters). Start it,
then enter the ``pcie`` menu::

    sudo ../build.driver/pcie_executor

Commands under ``pcie``:

=============================== ===============================================
Command                         Behavior
=============================== ===============================================
``list-device``                 List every function under ``/dev/pcie``.
``show-device <bdf>``           Identity, config dword 0, and BARs for one function.
``map-bar <bdf> <N[:off[:len]]>`` Map a memory BAR window and read the first dword.
``fb-demo [bdf]``               Write/read 16 bytes at framebuffer offset 1GiB
                                (default ``0000:08:00.0``; largest prefetchable BAR).
``gpu-mem-size <bdf> [bar]``    AMD GPU: FB size from ``CONFIG_MEMSIZE``; BAR0
                                uses that FB size, other BARs use PCI BAR length.
``gpu-fb-xfer <bdf> ...``       AMD GPU: SDMA H2D/D2H to an FB offset (bound).
                                Last arg: ``<bytes>``, binary file, or hex (H2D).
=============================== ===============================================

Examples (typed at the ``pcie`` prompt)::

    list-device
    show-device 0000:03:00.0
    map-bar 0000:03:00.0 5
    map-bar 0000:03:00.0 2:0x3f0000000:0x1000
    fb-demo
    fb-demo 0000:08:00.0
    gpu-mem-size 0000:08:00.0
    gpu-mem-size 0000:08:00.0 2
    gpu-fb-xfer 0000:08:00.0 h2d 0x40000000 4096
    gpu-fb-xfer 0000:08:00.0 h2d 0x40000000 payload.bin
    gpu-fb-xfer 0000:08:00.0 h2d 0x40000000 01020304aabbccdd
    gpu-fb-xfer 0000:08:00.0 d2h 0x40000000 64
    gpu-fb-xfer 0000:08:00.0 d2h 0x40000000 out.bin   # file must exist; size = length

Device interface
----------------

====================== =====================================================
Path / call            Behavior
====================== =====================================================
``vendor`` / ``device`` / ``class``  Sysfs-compatible text attributes.
``config`` read/write  Configuration space at the file offset (``pread``/``pwrite``).
``barN_mem`` r/w       Memory BAR N as a binary file (no bind). Offset is within the BAR.
``barN_io`` r/w        I/O BAR N as a binary file (no bind). Offset is within the BAR.
``ctl`` ioctl          Identity, BARs, sized config, I/O ports, bus master (no bind). IRQ needs bind.
``resourceN`` mmap     Uncached memory BAR (no bind). Offset is within the BAR.
``resourceN_wc`` mmap  Write-combine map; only for prefetchable BARs (no bind).
====================== =====================================================

ioctl commands on ``ctl`` are defined in ``include/pcie_uapi.h``.

======================= ====================================================
Command                 Payload
======================= ====================================================
``PCIE_GET_INFO``    Domain, bus, device, function, vendor, device id, revision, class, header type, config size, NUMA node. Bridges also return secondary and subordinate bus.
``PCIE_GET_BARS``    Six BAR entries: flags, start, length.
``PCIE_CFG_READ``    Offset, width 1/2/4, returned value. Offset must be aligned.
``PCIE_CFG_WRITE``   Offset, width 1/2/4, value.
``PCIE_IO_READ``     I/O BAR index, offset, width 1/2/4.
``PCIE_IO_WRITE``    I/O BAR index, offset, width 1/2/4, value.
``PCIE_IRQ_ALLOC``   Requested vector count and preference mask. At most 32 vectors.
``PCIE_IRQ_FREE``    Free the vectors allocated on this device.
``PCIE_IRQ_WAIT``    Vector index, timeout in milliseconds, last seen counter.
``PCIE_SET_MASTER``  ``enable`` 1 or 0.
``PCIE_GET_GPU_MEM_SIZE``  Bound AMD GPU (vendor ``0x1002``, display or
                     processing-accelerator class): FB size from
                     ``CONFIG_MEMSIZE`` and ``PCIE_GPU_MEM_SDMA_READY``.
``PCIE_GPU_FB_XFER`` Bound AMD GPU: SDMA v6.0 copy between a user buffer and
                     an FB byte offset (works past a small BAR). Returns ``ENODEV``
                     on non-GPU devices.
======================= ====================================================

AMD GPU FB-DMA notes: with ``auto_bind_gpu=Y`` (default), unbound AMD GPU
functions are claimed at load. If ``amdgpu`` already owns the function, unbind
it first (or load with a manual ``new_id``/``bind``). ``resourceN_wc`` remains
BAR-sized; full-FB access uses ``PCIE_GPU_FB_XFER``. Register map defaults to
common GFX11/NBIO layout; older ASICs may need offset updates in
``pcie_gpu_fb_regs.h``.

BAR flags in ``PCIE_GET_BARS``:

============================= ==============================================
Flag                          Meaning
============================= ==============================================
``PCIE_BAR_IO``            I/O ports. Use the I/O ioctl, not ``mmap``.
``PCIE_BAR_MEM``           Memory. Use ``resourceN`` mmap.
``PCIE_BAR_64``            64-bit memory BAR. The next slot is the high half.
``PCIE_BAR_PREFETCH``      Prefetchable memory.
``PCIE_BAR_READONLY``      Read-only. A writable ``mmap`` is rejected.
``PCIE_BAR_UNIMPLEMENTED`` Empty slot.
``PCIE_BAR_UPPER``         High half of the previous 64-bit BAR.
============================= ==============================================

Memory BAR mmap
---------------

Open ``/dev/pcie/<bdf>/resourceN`` (or ``resourceN_wc``) and ``mmap`` with
file offset ``0`` for the BAR start, the same pattern as sysfs ``resourceN``.
A non-zero, page-aligned file offset selects a window within the BAR (needed
for multi-gigabyte framebuffer BARs without mapping the entire aperture).

If the BAR start is not page aligned, the mapping begins at the containing
page. Add ``(bar_start + offset) & (PAGE_SIZE - 1)`` to the pointer.
``pcie_map_bar`` does that and returns ``map.addr`` at the requested BAR
offset; ``map.offset`` records that window base.

Configuration writes that overlap the BAR registers or the ROM register are
rejected with ``EPERM`` unless ``allow_bar_cfg_write=1``.

Large framebuffer BAR
---------------------

A GPU may expose MMIO on a small BAR (often BAR0) and device memory on a
separate prefetchable framebuffer BAR. With Resizable BAR enabled, that
framebuffer BAR can be the full VRAM size (for example 16GB).

* Discover BARs with ``PCIE_GET_BARS`` / ``pcie_executor``; do not assume BAR0
  is framebuffer memory. Prefer the largest prefetchable memory BAR.
* Prefer ``resourceN_wc`` (write-combine) for framebuffer access.
* Map a window with ``pcie_map_bar(dev, bar, /*wc=*/1, offset, length, &map)``
  so any byte in the aperture is reachable without a single 16GB ``mmap``.
* Mapping ``length == bar_length`` remains valid on 64-bit hosts when a full
  aperture map is desired.
* ``barN_mem`` ``pread``/``pwrite`` can touch sparse offsets without holding a
  large mapping.

This driver does not resize BARs; platform firmware must already grant the
large aperture before ``resourceN`` reports that size.

Errors
------

========== ================================================================
errno      When
========== ================================================================
``ENODEV`` Function is going away, mmap of a missing resource, or ioctl without ``ctl``.
``EPERM``  Caller lacks ``CAP_SYS_RAWIO`` and is not in ``pcie_gid``, a writable map of a read-only BAR, or a BAR configuration write.
``EINVAL`` Width is not 1, 2, or 4, or the offset is unaligned.
``EFAULT`` Offset plus length runs past configuration space or the BAR's pages.
``EBUSY``  ``O_EXCL`` open while another process holds an owned file.
``ETIMEDOUT`` IRQ wait reached ``timeout_ms``.
``ENOTTY`` Unknown ioctl.
========== ================================================================

What this demo does not do
--------------------------

* It does not move ``main``, the scheduler, or register databases into the kernel.
* It does not replace ``PciInterconnect`` or the HAL.
* It does not serve hKYSY, JTAG, or the Python protobuf server.
* It does not share a function with ``amdgpu``.
* It does not accept a raw physical address. Every offset is relative to a BAR or to configuration space.

Check against the current PCI path
-----------------------------------

1. Load the module and confirm ``ls /dev/pcie`` matches ``ls /sys/bus/pci/devices``.
2. Compare ``vendor`` / ``device`` / ``class`` text with the sysfs files.
3. Compare ``config`` dword 0 with sysfs ``config``.
4. Bind one lab function and compare ``resourceN`` mmap with sysfs ``resourceN``.
5. Run ``pcie_executor`` and try ``show-device <bdf>`` / ``map-bar <bdf> N``.

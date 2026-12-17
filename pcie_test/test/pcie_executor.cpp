/*
 * Interactive PCI demo CLI under /dev/pcie.
 *
 *   pcie_executor
 *
 * Commands (after entering the pcie menu):
 *   list-device
 *   show-device <bdf>
 *   map-bar <bdf> <N[:offset[:length]]>
 *   fb-demo [bdf]
 *   gpu-mem-size <bdf>
 *   gpu-fb-xfer <bdf> <h2d|d2h> <fb_offset> <bytes>
 *
 * Copyright Advanced Micro Devices, Inc. All rights reserved.
 */
#include "cli_impl.h"

int main()
{
    cli::CliImpl cliImpl;
    cliImpl.initCliCommand();
    cliImpl.runCliImpl();
    return 0;
}

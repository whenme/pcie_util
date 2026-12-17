// SPDX-License-Identifier: GPL-2.0

#ifndef PCIE_CLI_IMPL_H
#define PCIE_CLI_IMPL_H

#pragma once

#include "cli_command_group.hpp"

#include "cli/detail/genericasioscheduler.h"
#include "cli/detail/genericasioremotecli.h"
#include "cli/detail/newstandaloneasiolib.h"

#include <memory>
#include <vector>

namespace cli {

using MainScheduler = detail::GenericAsioScheduler<detail::NewStandaloneAsioLib>;
using CliTelnetServer = detail::CliGenericTelnetServer<detail::NewStandaloneAsioLib>;

class CliImpl {
public:
    CliImpl() = default;
    virtual ~CliImpl();

    CliImpl(const CliImpl &) = delete;
    CliImpl &operator=(const CliImpl &) = delete;

    void initCliCommand();
    void runCliImpl();

private:
    std::unique_ptr<Menu> m_rootMenu = std::make_unique<Menu>("cli");
    std::unique_ptr<Cli> m_cli;
    MainScheduler m_scheduler;
    std::vector<CliCommandGroup *> m_cliGroup;

    static constexpr uint16_t kTelnetServerPort = 5000;
    static constexpr std::size_t kLocalHistorySize = 200;
};

} /* namespace cli */

#endif /* PCIE_CLI_IMPL_H */

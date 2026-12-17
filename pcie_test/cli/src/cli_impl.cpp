// SPDX-License-Identifier: GPL-2.0

#include "cli_impl.h"

#include "cli_pcie.hpp"

#include <cli/clilocalsession.h>
#include <cli/filehistorystorage.h>

using namespace cli;

CliImpl::~CliImpl()
{
    m_cliGroup.clear();
}

void CliImpl::initCliCommand()
{
    auto addCommandGroup = [&](CliCommandGroup &cmd) {
        for (auto *it : m_cliGroup) {
            if (it->getGroupName() == cmd.getGroupName())
                return;
        }
        m_cliGroup.push_back(&cmd);
    };

    static CliPcie cliPcie;
    addCommandGroup(cliPcie);

    for (auto *it : m_cliGroup)
        it->initCliCommand(m_rootMenu);
}

void CliImpl::runCliImpl()
{
    m_cli = std::make_unique<Cli>(std::move(m_rootMenu), std::make_unique<FileHistoryStorage>("cli.log"));
    m_cli->ExitAction([](auto &out) { out << "Goodbye.\n"; });
    m_cli->StdExceptionHandler(
        [](std::ostream &out, const std::string &cmd, const std::exception &err) {
            out << "Exception caught in cli handler: " << err.what()
                << " handling command: " << cmd << ".\n";
        });

    CliLocalTerminalSession localSession(*m_cli, m_scheduler, std::cout, kLocalHistorySize);
    localSession.ExitAction([&](auto &out) {
        out << "Closing App...\n";
        m_scheduler.Stop();
    });

    CliTelnetServer server(*m_cli, m_scheduler, kTelnetServerPort);
    server.ExitAction([](auto &out) { out << "Terminating this session...\n"; });

    m_scheduler.Run();
}

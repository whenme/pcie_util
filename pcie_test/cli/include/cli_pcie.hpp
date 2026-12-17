// SPDX-License-Identifier: GPL-2.0

#pragma once

#include "cli_command_group.hpp"

#include <memory>

namespace cli {

class CliPcie : public CliCommandGroup {
public:
    CliPcie();
    ~CliPcie() override = default;

    void initCliCommand(std::unique_ptr<Menu> &rootMenu) override;
};

} /* namespace cli */

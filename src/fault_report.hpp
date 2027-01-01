// Copyright (C) 2008 - 2027 Execute Software. All rights reserved.
// SPDX-License-Identifier: MIT
#pragma once

#include <string>

namespace ny {
struct nil_module;

// Report possible synchronous language faults in generated production NIL.
// This query cannot alter the optimizer's fault facts or the runtime ABI.
std::string fault_report_json(const nil_module &module);
} // namespace ny

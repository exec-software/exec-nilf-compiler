// Copyright (C) 2008 - 2026 Execute Software. All rights reserved.
// SPDX-License-Identifier: MIT
#pragma once
#include <functional>
#include <string>

namespace ny {
struct ast_program;
using authoring_error = std::function<void(int, const std::string &)>;
bool lower_authoring(ast_program &program, const authoring_error &report);
} // namespace ny

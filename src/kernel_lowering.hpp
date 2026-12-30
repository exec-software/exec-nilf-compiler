// Copyright (C) 2008 - 2026 Execute Software. All rights reserved.
// SPDX-License-Identifier: MIT
#pragma once
#include "ast.hpp"
#include "authoring.hpp"

namespace ny::detail {
std::shared_ptr<ast_function_decl>
kernel_builder(const ast_function_decl &fn, const std::string &name,
               const authoring_error &report);
} // namespace ny::detail

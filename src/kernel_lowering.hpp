// Copyright (C) 2008 - 2026 Execute Software. All rights reserved.
// SPDX-License-Identifier: MIT
#pragma once
#include "ast.hpp"
#include "authoring.hpp"
#include <unordered_map>

namespace ny::detail {
// Only uniquely bound, annotated free functions from the current module.
using kernel_scope = std::unordered_map<std::string, const ast_function_decl *>;

std::shared_ptr<ast_function_decl>
kernel_builder(const ast_function_decl &fn, const std::string &name,
               const kernel_scope &helpers, const authoring_error &report);
} // namespace ny::detail

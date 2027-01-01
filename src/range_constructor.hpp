// Copyright (C) 2008 - 2027 Execute Software. All rights reserved.
// SPDX-License-Identifier: MIT
#pragma once

#include "ast.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace ny {

// The caller has validated the single i64 field and inclusive bounds. Emit an
// ordinary function so the argument is evaluated once on every backend.
inline std::shared_ptr<ast_function_decl> make_range_constructor(
    const ast_struct_decl &decl, const std::string &module, const std::string &name,
    std::int64_t minimum, std::int64_t maximum,
    std::set<const ast_struct_literal_expr *> &guarded) {
  const int line = decl.line;
  const auto record = module.empty() ? decl.name : module + "::" + decl.name;
  const std::string option = "nil::std::core::Option";
  auto body = std::make_shared<ast_block_stmt>(line);
  const auto candidate = [line] { return make_identifier_expr("candidate", line); };
  const auto variant = [&](const char *member) {
    return std::make_shared<ast_member_access_expr>(
        make_identifier_expr(option, line), member, line);
  };
  const auto reject = [&](token_kind comparison, std::int64_t bound) {
    auto outside = make_binary_expr(candidate(), comparison,
                                    make_number_literal(std::to_string(bound), line), line);
    auto absent = std::make_shared<ast_return_stmt>(variant("None"), line);
    body->statements.push_back(std::make_shared<ast_if_stmt>(
        std::move(outside), std::move(absent), nullptr, line));
  };
  reject(token_kind::less, minimum);
  reject(token_kind::greater, maximum);

  // Only this exact expression follows both guards. No source spelling can
  // give a user-written construction the same exemption from literal checking.
  auto value = std::make_shared<ast_struct_literal_expr>(
      record, std::vector<std::pair<std::string, ast_expr_ptr>>{
                  {decl.fields.front().name, candidate()}},
      std::vector<std::string>{}, line);
  guarded.insert(value.get());
  body->statements.push_back(std::make_shared<ast_return_stmt>(
      make_call_expr(variant("Some"), {value}, {}, line), line));

  std::vector<ast_param> params;
  params.emplace_back("candidate", "i64", false, line, std::nullopt);
  auto fn = std::make_shared<ast_function_decl>(
      name, std::move(params), option + "<" + record + ">", std::move(body),
      std::vector<ast_generic_param>{}, decl.is_pub, line);
  fn->visibility = decl.visibility;
  fn->source_file = decl.source_file;
  return fn;
}

} // namespace ny

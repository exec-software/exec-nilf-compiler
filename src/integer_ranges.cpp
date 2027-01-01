// Copyright (C) 2008 - 2027 Execute Software. All rights reserved.
// SPDX-License-Identifier: MIT
#include "type_checker.hpp"
#include "range_constructor.hpp"
#include "builtin_call.hpp"
#include "lexer.hpp"
#include "standard_namespace.hpp"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <string_view>

namespace ny {
namespace {

// Compare the exact signed value, including INT64_MIN. Hexadecimal masks
// have a separate i32 width rule and are not decimal source constants.
std::optional<std::int64_t> decimal(std::string_view text) {
  if (text.empty()) return {};
  std::int64_t value{};
  const auto end = text.data() + text.size();
  const auto parsed = std::from_chars(text.data(), end, value);
  if (parsed.ec != std::errc{} || parsed.ptr != end) return {};
  return value;
}

bool helper_name(const std::string &name) {
  if (name.empty() || name.size() > 63 || name == "main" ||
      name.front() < 'a' || name.front() > 'z' ||
      name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_") != name.npos ||
      builtin_writes_line(name) || builtin_writes_text(name) ||
      builtin_call_arity(name) || native_builtin_arity(name)) return false;
  const auto tokens = lexer(name).scan_tokens();
  return tokens.size() == 2 && tokens.front().kind == token_kind::identifier;
}

} // namespace

void type_checker::prepare_integer_ranges(ast_program &program) {
  auto &decls = program.declarations;
  decls.erase(std::remove_if(decls.begin(), decls.end(), [](const auto &d) {
    return d && d->kind == ast_node_kind::function_decl_node &&
           static_cast<const ast_function_decl &>(*d).generated_range_constructor;
  }), decls.end());
  std::string module;
  bool has_option = false;
  for (const auto &d : decls) {
    if (!d) continue;
    if (d->kind == ast_node_kind::module_decl_node)
      module = static_cast<const ast_module_decl &>(*d).name;
    if (d->kind == ast_node_kind::enum_decl_node &&
        static_cast<const ast_enum_decl &>(*d).name == "Option" &&
        canonical_std_namespace(module) == "nil::std::core")
      has_option = true;
    for (const auto &a : d->annotations) {
      if (!a.has_name("range")) continue;
      requires_feature_check_ = true;
      diagnostic_source_file_ = d->source_file;
      const auto line = a.line ? a.line : d->line;
      if (!features_.refinements) {
        add_error(line, "Integer range refinements are disabled by --no-refinements");
        continue;
      }
      const auto *record = dynamic_cast<const ast_struct_decl *>(d.get());
      if (!record || !record->generic_params.empty() || record->fields.size() != 1 ||
          record->fields.front().type_name != "i64") {
        add_error(line, "@range requires a non-generic record with exactly one i64 field");
        continue;
      }
      const auto &args = a.typed_arguments;
      if (!args || (args->size() != 2 && args->size() != 3) ||
          (*args)[0].kind != "integer" || (*args)[1].kind != "integer" ||
          std::any_of(args->begin(), args->end(), [](const auto &arg) { return arg.name.has_value(); })) {
        add_error(line, "Expected @range(minimum, maximum) with an optional quoted constructor name");
        continue;
      }
      const auto minimum = decimal((*args)[0].value);
      const auto maximum = decimal((*args)[1].value);
      if (!minimum || !maximum || *minimum > *maximum) {
        add_error(line, "@range requires ordered decimal i64 bounds, inclusive at both ends");
        continue;
      }
      std::string constructor;
      if (args->size() == 3) {
        constructor = args->back().value;
        if (args->back().kind != "text" || !helper_name(constructor)) {
          add_error(line, "@range constructor must be a quoted, non-reserved lowercase identifier of 1 to 63 bytes");
          continue;
        }
      }
      if (!integer_ranges_.emplace(record, integer_range{*minimum, *maximum, constructor}).second)
        add_error(line, "Use only one @range per record");
    }
  }
  diagnostic_source_file_.clear();
  if (integer_ranges_.empty()) return;

  // Insert before predeclaration, in the record's own module. The normal
  // resolver handles private names, imports, re-exports and name conflicts.
  std::vector<ast_decl_ptr> expanded;
  expanded.reserve(decls.size() + integer_ranges_.size());
  module.clear();
  for (const auto &d : decls) {
    expanded.push_back(d);
    if (!d) continue;
    if (d->kind == ast_node_kind::module_decl_node)
      module = static_cast<const ast_module_decl &>(*d).name;
    if (d->kind != ast_node_kind::struct_decl_node) continue;
    const auto &record = static_cast<const ast_struct_decl &>(*d);
    auto it = integer_ranges_.find(&record);
    if (it == integer_ranges_.end() || it->second.constructor.empty()) continue;
    if (!has_option) {
      diagnostic_source_file_ = d->source_file;
      add_error(d->line, "A fallible @range constructor requires Option, import nil.std.core.option");
      diagnostic_source_file_.clear();
      continue;
    }
    const auto &range = it->second;
    auto fn = make_range_constructor(record, module, range.constructor,
                                     range.minimum, range.maximum, guarded_range_literals_);
    fn->generated_range_constructor = true;
    expanded.push_back(std::move(fn));
  }
  decls.swap(expanded);
}

std::optional<std::int64_t> type_checker::range_constant(const ast_expr *value) {
  if (!value) return {};
  if (value->kind == ast_node_kind::number_literal_node)
    return decimal(static_cast<const ast_number_literal &>(*value).value);
  if (value->kind == ast_node_kind::unary_expr_node) {
    const auto &negation = static_cast<const ast_unary_expr &>(*value);
    if (negation.op == token_kind::minus && negation.operand &&
        negation.operand->kind == ast_node_kind::number_literal_node)
      return decimal("-" + static_cast<const ast_number_literal &>(*negation.operand).value);
  }
  if (value->kind == ast_node_kind::identifier_expr_node) {
    const auto *symbol = symbols_.lookup(static_cast<const ast_identifier_expr &>(*value).name);
    if (symbol && !symbol->is_mut) {
      const auto found = constant_integers_.find(symbol->defining_node);
      if (found != constant_integers_.end()) return found->second;
    }
  }
  return {};
}

void type_checker::check_range_value(const ast_struct_decl &record, const ast_expr *value, int line) {
  const auto &range = integer_ranges_.at(&record);
  const auto constant = range_constant(value);
  if (!constant) {
    add_error(line, "Ranged record '" + record.name + "' requires a decimal integer constant",
              range.constructor.empty() ? "Name a fallible constructor in @range for runtime values"
                                        : "Use " + range.constructor + "(candidate) for runtime values");
  } else if (*constant < range.minimum || *constant > range.maximum) {
    add_error(line, "Value " + std::to_string(*constant) + " is outside the range of '" +
                    record.name + "' [" + std::to_string(range.minimum) + ", " +
                    std::to_string(range.maximum) + "]");
  }
}

// Include type arguments and function signatures. A legacy wildcard in
// a container must never erase a proof carried by a particular record.
bool type_checker::type_contains_refinement(const std::string &written) {
  if (integer_ranges_.empty()) return false;
  const auto type = resolve_type(written).name;
  std::string word;
  for (const char c : type + " ") {
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
        (c >= '0' && c <= '9') || c == '_' || c == ':' || static_cast<unsigned char>(c) >= 128) {
      word += c;
      continue;
    }
    if (word.empty()) continue;
    const auto *symbol = symbols_.lookup_type(word);
    if (symbol && symbol->defining_node &&
        symbol->defining_node->kind == ast_node_kind::struct_decl_node &&
        integer_ranges_.count(static_cast<const ast_struct_decl *>(symbol->defining_node))) return true;
    word.clear();
  }
  return false;
}

} // namespace ny

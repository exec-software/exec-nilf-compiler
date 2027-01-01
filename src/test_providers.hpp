/*
 * Copyright (C) 2008 - 2027 Execute Software.  All rights reserved.
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include "ast.hpp"

#include <algorithm>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace ny {

inline bool valid_service_id(std::string_view id) {
  if (id.empty() || id.size() > 63 || id == "time.now") return false;
  bool start = true;
  for (const char c : id) {
    if (!(c >= 'a' && c <= 'z') &&
        (start || (c != '.' && c != '_' && !(c >= '0' && c <= '9'))))
      return false;
    start = c == '.';
  }
  return !start;
}

struct service_error : std::runtime_error {
  std::string file;
  int line;
  service_error(const ast_node &node, const std::string &message)
      : std::runtime_error(message), file(node.source_file), line(node.line) {}
};

namespace service_detail {

inline bool marker(const ast_annotation &a) {
  return a.has_name("service") || a.has_name("test_provider");
}

inline void reject_member(const std::vector<std::shared_ptr<ast_function_decl>> &methods) {
  for (const auto &fn : methods)
    if (fn && std::any_of(fn->annotations.begin(), fn->annotations.end(), marker))
      throw service_error(*fn, "Service annotations require a module-level function");
}

inline bool value_type(std::string_view name) {
  return name == "text" || name == "String" || name == "bool" || name == "char" ||
         name == "i8" || name == "i16" ||
         name == "i32" || name == "i64" || name == "u8" || name == "u16" ||
         name == "u32" || name == "u64" || name == "f32" || name == "f64";
}

inline std::string validate(const ast_function_decl &fn, const ast_annotation &a) {
  const auto &args = a.typed_arguments;
  if (!args || args->size() != 1 || args->front().name ||
      args->front().kind != "text" || !valid_service_id(args->front().value))
    throw service_error(fn, "Service annotations require one quoted lowercase dotted ID "
                            "(up to 63 bytes, time.now is reserved for --test-clock-ms)");
  const bool provider = a.has_name("test_provider");
  for (const auto &other : fn.annotations) {
    if (&other == &a || other.has_name("doc") || other.has_name("ai_context")) continue;
    if (!provider && other.has_name("effects")) continue;
    throw service_error(fn, "Unexpected annotation @" + other.name +
                            " on " + a.name + " function '" + fn.name + "'");
  }
  if (fn.name == "main" || !fn.body || !fn.generic_params.empty() ||
      fn.is_abstract || fn.is_virtual || fn.is_override ||
      (fn.return_type && *fn.return_type != "void" && !value_type(*fn.return_type)))
    throw service_error(fn, "Services require ordinary non-generic source functions "
                            "returning a scalar, text or void");
  for (const auto &param : fn.params)
    if (!param.type_name || !value_type(*param.type_name) || param.is_mut ||
        param.is_ref || param.default_value || param.is_variadic)
      throw service_error(fn, "Services require explicit, mandatory by-value scalar or text parameters");
  if (provider && (fn.is_pub || fn.visibility != visibility_kind::visibility_private ||
                   fn.has_contract() || !fn.test_blocks.empty() || !fn.example_blocks.empty()))
    throw service_error(fn, "A @test_provider must be private with no separate contracts or attached tests");
  return args->front().value;
}

struct binding {
  ast_function_decl *fn;
  std::string module;
};

inline bool matches(const binding &service, const binding &provider) {
  const auto &left = *service.fn, &right = *provider.fn;
  return service.module == provider.module && left.source_file == right.source_file &&
      left.name != right.name && left.return_type.value_or("void") == right.return_type.value_or("void") &&
      left.params.size() == right.params.size() &&
      std::equal(left.params.begin(), left.params.end(), right.params.begin(),
                 [](const ast_param &a, const ast_param &b) {
                   return a.name == b.name && a.type_name == b.type_name;
                 });
}

} // namespace service_detail

// A provider is an alternate body, never a callable production symbol. Bind
// before checking, so proofs, effects and ownership apply to the actual code.
// The enclosing declaration, contract, parameter bindings and test IDs stay put.
inline std::map<std::string, std::string> prepare_services(
    ast_program &program, const std::set<std::string> &selected) {
  using namespace service_detail;
  std::map<std::string, binding> services, providers;
  std::string module;
  for (const auto &decl : program.declarations) {
    if (!decl) continue;
    switch (decl->kind) {
    case ast_node_kind::module_decl_node:
      module = static_cast<const ast_module_decl &>(*decl).name;
      break;
    case ast_node_kind::class_decl_node:
      reject_member(static_cast<const ast_class_decl &>(*decl).methods);
      break;
    case ast_node_kind::trait_decl_node:
      reject_member(static_cast<const ast_trait_decl &>(*decl).methods);
      break;
    case ast_node_kind::impl_decl_node:
      reject_member(static_cast<const ast_impl_decl &>(*decl).methods);
      break;
    default: break;
    }
    for (const auto &a : decl->annotations) {
      if (!marker(a)) continue;
      if (decl->kind != ast_node_kind::function_decl_node)
        throw service_error(*decl, "Service annotations require a module-level function");
      auto &fn = static_cast<ast_function_decl &>(*decl);
      const auto id = validate(fn, a);
      auto &table = a.has_name("service") ? services : providers;
      if (!table.emplace(id, binding{&fn, module}).second)
        throw service_error(fn, "Duplicate @" + a.name + " for '" + id + "'");
    }
  }

  std::map<std::string, std::string> result;
  for (const auto &id : selected)
    if (!providers.count(id)) throw service_error(program, "No @test_provider for '" + id + "'");
  for (const auto &[id, provider] : providers) {
    const auto found = services.find(id);
    if (found == services.end() || !matches(found->second, provider))
      throw service_error(*provider.fn, "@test_provider for '" + id +
          "' requires a matching @service in the same source and module, "
          "with a different function name and identical parameter names and types and return type");
    if (selected.count(id)) {
      result.emplace(id, provider.fn->name);
      found->second.fn->body = provider.fn->body;
    }
  }
  if (!providers.empty()) {
    auto &decls = program.declarations;
    decls.erase(std::remove_if(decls.begin(), decls.end(), [](const auto &decl) {
      return decl && std::any_of(decl->annotations.begin(), decl->annotations.end(),
          [](const auto &a) { return a.has_name("test_provider"); });
    }), decls.end());
  }
  return result;
}

} // namespace ny

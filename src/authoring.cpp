// Copyright (C) 2008 - 2026 Execute Software. All rights reserved.
// SPDX-License-Identifier: MIT
#include "authoring.hpp"
#include "ast.hpp"
#include "closure_lowering.hpp"
#include "expression_rewriter.hpp"
#include "kernel_lowering.hpp"
#include <algorithm>

namespace ny {
namespace {
using namespace std;

ast_expr_ptr invoke(const string &name, vector<ast_expr_ptr> args, int line) {
  return make_shared<ast_call_expr>(
      make_shared<ast_identifier_expr>(name, line), std::move(args),
      vector<string>{}, line);
}

bool identifier(const string &s) {
  return !s.empty() && !(s[0] >= '0' && s[0] <= '9') &&
         s.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVW"
                             "XYZ0123456789_") == string::npos;
}

// Metadata stays data. Only simple, positional names can select a function.
// In particular a string from a binary frontend never becomes source text.
vector<string> targets(const ast_annotation &a, const authoring_error &report) {
  vector<string> names;
  auto parsed = a.typed_arguments
                    ? annotation_arguments_result{*a.typed_arguments, {}, 0}
                    : parse_annotation_arguments(a.args.value_or(""));
  for (auto &arg : parsed.arguments) {
    if (arg.name || (arg.kind != "symbol" && arg.kind != "text") ||
        !identifier(arg.value)) {
      names.clear();
      break;
    }
    names.push_back(arg.value);
  }
  if (!parsed.error.empty() || names.empty() ||
      names.size() > (a.has_name("decorate") ? 2u : 1u)) {
    report(a.line, a.has_name("decorate")
                       ? "Expected @decorate(result_function) or "
                         "@decorate(result_function, before_function)"
                   : a.has_name("kernel")
                       ? "Expected @kernel(builder_name)"
                       : "Expected @signature(accessor_name)");
    return {};
  }
  return names;
}

// The accessor family has the visibility and module of the inspected function.
// Each call constructs fresh arrays, so editing a result cannot affect
// metadata.
void signature(const ast_function_decl &fn, const string &name, int line,
               vector<ast_decl_ptr> &decls) {
  auto accessor = [&](const string &suffix, string type, ast_expr_ptr value) {
    auto body = make_shared<ast_block_stmt>(line);
    body->statements.push_back(
        make_shared<ast_return_stmt>(std::move(value), line));
    auto f = make_shared<ast_function_decl>(
        name + suffix, vector<ast_param>{}, std::move(type), body,
        vector<ast_generic_param>{}, fn.is_pub, line);
    f->visibility = fn.visibility;
    f->source_file = fn.source_file;
    decls.push_back(std::move(f));
  };
  auto text = [line](const string &s) {
    return make_shared<ast_string_literal>(s, line);
  };
  vector<ast_expr_ptr> names, types;
  string printed = fn.name + "(";
  for (auto &p : fn.params) {
    if (!names.empty())
      printed += ", ";
    if (p.is_ref)
      printed += "ref ";
    if (p.is_mut)
      printed += "mut ";
    if (p.is_variadic)
      printed += "..";
    auto type = p.type_name.value_or("?");
    names.push_back(text(p.name));
    types.push_back(text(type));
    printed += p.name + ": " + type;
  }
  auto result = fn.return_type.value_or("void");
  accessor("", "text", text(printed + ") -> " + result));
  accessor("_result", "text", text(result));
  accessor("_arity", "i64",
           make_shared<ast_number_literal>(to_string(names.size()), line));
  accessor("_names", "array<text>",
           make_shared<ast_array_literal_expr>(std::move(names), line));
  accessor("_types", "array<text>",
           make_shared<ast_array_literal_expr>(std::move(types), line));
}

void decorate(ast_function_decl &fn, const string &internal_name,
              const vector<vector<string>> &hooks, vector<ast_decl_ptr> &decls,
              const authoring_error &report) {
  if (!fn.body || !fn.generic_params.empty() || fn.has_contract() ||
      fn.return_type.value_or("void") == "void" ||
      any_of(fn.params.begin(), fn.params.end(), [](const auto &p) {
        return p.is_ref || p.is_variadic || !p.type_name;
      })) {
    report(fn.line, "@decorate requires a concrete value-returning function "
                    "with typed, positional parameters and no proof contract");
    return;
  }
  for (const auto &hook : hooks)
    for (const auto &name : hook)
      if (name == fn.name ||
          any_of(fn.params.begin(), fn.params.end(),
                 [&](const auto &p) { return p.name == name; })) {
        report(fn.line,
               "Decorator hook '" + name +
                   "' conflicts with the decorated function or a parameter");
        return;
      }
  // The old body runs in its own frame. In particular recover clauses finish
  // before the first result hook. Recursive calls still name the wrapper.
  auto params = fn.params;
  for (auto &p : params)
    p.default_value.reset();
  auto inner = make_shared<ast_function_decl>(
      internal_name, std::move(params), fn.return_type, fn.body,
      vector<ast_generic_param>{}, false, fn.line);
  inner->source_file = fn.source_file;
  inner->declared_effects = fn.declared_effects;
  decls.push_back(inner);
  auto forward = [&](const string &name) {
    vector<ast_expr_ptr> values;
    for (auto &p : fn.params)
      values.push_back(make_shared<ast_identifier_expr>(p.name, fn.line));
    return invoke(name, std::move(values), fn.line);
  };
  auto body = make_shared<ast_block_stmt>(fn.line);
  for (auto &hook : hooks)
    if (hook.size() == 2)
      body->statements.push_back(
          make_shared<ast_expr_stmt>(forward(hook[1]), fn.line));
  auto result = forward(inner->name);
  for (auto i = hooks.rbegin(); i != hooks.rend(); ++i)
    result = invoke(i->front(), {result}, fn.line);
  body->statements.push_back(make_shared<ast_return_stmt>(result, fn.line));
  fn.body = std::move(body);
}

bool intrinsic(const ast_call_expr &call, const char *name) {
  auto id = dynamic_cast<ast_identifier_expr *>(call.callee.get());
  return id && id->name == name;
}

// Split at the first acquisition. The visitor descends into the new protected
// block and thus nests later acquisitions. A failed acquisition is outside its
// own attempt, but inside every earlier one.
bool manage(ast_block_stmt &block, const authoring_error &report) {
  auto &stmts = block.statements;
  for (auto it = stmts.begin(); it != stmts.end(); ++it) {
    auto decl = dynamic_cast<ast_decl_stmt *>(it->get());
    if (!decl)
      continue;
    auto var = dynamic_cast<ast_variable_decl *>(decl->declaration.get());
    if (!var)
      continue;
    auto call = dynamic_cast<ast_call_expr *>(var->initializer.get());
    if (!call || !intrinsic(*call, "managed") || call->args.size() != 2)
      continue;
    auto release = dynamic_cast<ast_identifier_expr *>(call->args[1].get());
    const int line = var->line;
    if (!release || release->name == var->name || var->is_mut ||
        var->scratch_initializer || !var->tuple_bindings.empty() ||
        !call->argument_names.empty() || !call->type_args.empty()) {
      report(line, "managed(value, release) requires an immutable local and a "
                   "named cleanup function");
      auto init = call->args[0];
      var->initializer = std::move(init);
      return true;
    }
    auto cleanup = make_shared<ast_block_stmt>(line);
    auto close =
        invoke(release->name,
               {make_shared<ast_identifier_expr>(var->name, line)}, line);
    cleanup->statements.push_back(make_shared<ast_expr_stmt>(close, line));
    auto body = make_shared<ast_block_stmt>(line);
    body->statements.assign(next(it), stmts.end());
    stmts.erase(next(it), stmts.end());
    auto init = call->args[0];
    var->initializer = std::move(init);
    stmts.push_back(make_shared<ast_attempt_stmt>(
        body, vector<shared_ptr<ast_fault_handler>>{}, cleanup, line));
    return true;
  }
  return false;
}
} // namespace

bool lower_authoring(ast_program &program, const authoring_error &report) {
  bool used = false, closures = false;
  // The checker permits some identical declarations across pages. Generated
  // symbols, on the other hand, must never replace a user declaration.
  unordered_map<string, unordered_set<string>> occupied;
  unordered_set<string> hive_imports;
  unordered_map<string, detail::kernel_scope> helpers;
  string page;
  auto unsupported = [&](const ast_decl &d) {
    for (auto &a : d.annotations) {
      if (a.has_name("signature") || a.has_name("decorate") ||
          a.has_name("kernel")) {
        used = true;
        report(a.line, "@signature, @decorate and @kernel require a free "
                       "function declaration");
      }
    }
  };
  for (auto &d : program.declarations) {
    if (!d)
      continue;
    if (auto mod = dynamic_cast<ast_module_decl *>(d.get()))
      page = mod->name;
    if (auto fn = dynamic_cast<ast_function_decl *>(d.get())) {
      // Collect before consuming annotations so source order is irrelevant.
      // An ordinary overload also prevents unambiguous early expansion.
      if (!occupied[page].insert(fn->name).second)
        helpers[page].erase(fn->name);
      else if (any_of(fn->annotations.begin(), fn->annotations.end(),
                      [](const auto &a) { return a.has_name("kernel"); }))
        helpers[page].emplace(fn->name, fn);
      continue;
    }
    if (auto dependency = dynamic_cast<ast_import_decl *>(d.get()))
      if (dependency->module_path == "nil::std::hive" &&
          dependency->names.empty())
        hive_imports.insert(page);
    unsupported(*d);
    if (auto var = dynamic_cast<ast_variable_decl *>(d.get()))
      if (!occupied[page].insert(var->name).second)
        helpers[page].erase(var->name);
    if (auto cl = dynamic_cast<ast_class_decl *>(d.get()))
      for (auto &m : cl->methods)
        unsupported(*m);
    if (auto impl = dynamic_cast<ast_impl_decl *>(d.get()))
      for (auto &m : impl->methods)
        unsupported(*m);
    if (auto trait = dynamic_cast<ast_trait_decl *>(d.get()))
      for (auto &m : trait->methods)
        unsupported(*m);
  }
  page.clear();
  unordered_map<string, size_t> overloads;
  vector<ast_decl_ptr> decls;
  decls.reserve(program.declarations.size());
  for (auto &d : program.declarations) {
    decls.push_back(d);
    if (auto mod = dynamic_cast<ast_module_decl *>(d.get()))
      page = mod->name;
    const auto first_generated = decls.size();
    auto fn = dynamic_pointer_cast<ast_function_decl>(d);
    if (!fn)
      continue;
    vector<vector<string>> hooks;
    optional<string> kernel;
    auto &annotations = fn->annotations;
    annotations.erase(
        remove_if(annotations.begin(), annotations.end(),
                  [&](const ast_annotation &a) {
                    if (!a.has_name("decorate") && !a.has_name("signature") &&
                        !a.has_name("kernel"))
                      return false;
                    used = true;
                    auto names = targets(a, report);
                    if (!names.empty()) {
                      if (a.has_name("signature"))
                        signature(*fn, names.front(), a.line, decls);
                      else if (a.has_name("kernel")) {
                        if (kernel)
                          report(a.line, "Use only one @kernel per function");
                        kernel = names.front();
                      } else
                        hooks.push_back(std::move(names));
                    }
                    return true;
                  }),
        annotations.end());
    if (kernel) {
      auto valid_name = [](const string &s) {
        return identifier(s) && s.size() <= 255 && s.rfind("__hvb_", 0) != 0;
      };
      if (!valid_name(fn->name) ||
          any_of(fn->params.begin(), fn->params.end(),
                 [&](const ast_param &p) { return !valid_name(p.name); }))
        report(fn->line, "@kernel requires non-reserved ASCII graph names up "
                         "to 255 bytes");
      else if (any_of(
                   annotations.begin(), annotations.end(), [](const auto &a) {
                     return a.has_name("intrinsic") || a.has_name("interop") ||
                            a.has_name("extern") || a.has_name("nil_import");
                   }))
        report(fn->line, "@kernel requires a NIL implementation");
      else if (!hive_imports.count(page))
        report(fn->line, "@kernel requires an explicit import of nil.std.hive");
      else if (!hooks.empty())
        report(fn->line,
               "@kernel cannot omit the behavior of a @decorate hook");
      else if (auto builder =
                   detail::kernel_builder(*fn, *kernel, helpers[page], report))
        decls.push_back(std::move(builder));
    }
    if (!hooks.empty()) {
      const auto index = overloads[page + "::" + fn->name]++;
      decorate(*fn, "$ny.decorated." + fn->name + "." + to_string(index), hooks,
               decls, report);
    }
    for (size_t i = first_generated; i < decls.size(); ++i) {
      auto &generated = static_cast<ast_function_decl &>(*decls[i]);
      if (generated.name == "main" ||
          !occupied[page].insert(generated.name).second)
        report(generated.line, "Generated function name conflicts with '" +
                                   generated.name + "'");
    }
  }
  program.declarations.swap(decls);
  rewrite_expressions(
      program,
      [&](ast_expr_ptr &expr) {
        auto call = dynamic_cast<ast_call_expr *>(expr.get());
        if (!call)
          return;
        if (intrinsic(*call, "close_over"))
          closures = true;
        if (intrinsic(*call, "managed") && call->args.size() == 2) {
          used = true;
          report(call->line, "managed(value, release) is only valid as a local "
                             "binding initializer");
        }
      },
      [&](ast_block_stmt &block) {
        if (manage(block, report))
          used = true;
      });
  if (closures)
    lower_local_closures(program, report);
  return used || closures;
}
} // namespace ny

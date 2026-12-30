/*
 * Copyright (C) 2008 - 2026 Execute Software. All rights reserved.
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include "ast.hpp"
#include "authoring.hpp"
#include "expression_rewriter.hpp"
#include "numeric_literal.hpp"

namespace ny::detail {

// NIL-0266. The only runtime values introduced by close_over are immutable
// snapshots. A callable binding exists in this lexical pass alone. The normal
// checker, ownership pass and both backends see ordinary, direct functions.
class local_closure_lowering final : public expression_rewriter {
  using expression_rewriter::visit;
  struct binding {
    std::string type;
    std::shared_ptr<ast_function_decl> target;
    std::vector<std::string> snapshots;
  };
  using scope = std::unordered_map<std::string, binding>;
  std::vector<scope> scopes_;
  std::size_t boundary_ = 0;
  const authoring_error &report_;
  std::string file_;
  std::vector<ast_decl_ptr> lifted_;
  std::size_t next_ = 0;
  bool discovering_ = true;
  bool uses_closure_ = false;
  // Binary source can spell identifiers outside the textual lexer alphabet.
  std::unordered_set<std::string> reserved_;

  template <class T> void walk(const std::shared_ptr<T> &node) {
    if (node) node->accept(*this);
  }
  template <class T> void walk(const std::vector<std::shared_ptr<T>> &nodes) {
    for (const auto &node : nodes) walk(node);
  }

  void remember(const std::string &name) {
    if (name.rfind("$ny.closure.", 0) == 0) reserved_.insert(name);
  }

  std::string fresh() {
    std::string name;
    do {
      name = "$ny.closure." + std::to_string(next_++);
    } while (reserved_.count(name));
    return name;
  }

  void bind(const std::string &name, int line, binding value = {}) {
    if (discovering_) return remember(name);
    auto &names = scopes_.back();
    auto previous = names.find(name);
    if (previous != names.end() && (previous->second.target || value.target))
      report_(line, "Duplicate local closure binding '" + name + "'");
    names[name] = std::move(value);
  }

  void bind(const ast_param &param) {
    bind(param.name, param.line, {param.is_ref || param.is_variadic
        ? "" : param.type_name.value_or(""), {}, {}});
  }

  const binding *lookup(const ast_identifier_expr &id) const {
    for (auto i = scopes_.size(); i != 0; --i) {
      const auto entry = scopes_[i - 1].find(id.name);
      if (entry == scopes_[i - 1].end()) continue;
      if (i <= boundary_) {
        report_(id.line, "Local '" + id.name + "' is missing from close_over");
        return nullptr;
      }
      return &entry->second;
    }
    return nullptr;
  }

  // Infer only literals whose types are fixed before checking. An expression
  // can depend on overloads or generic inference, so ask for its annotation.
  static std::string source_type(const ast_variable_decl &var) {
    if (var.type_name) return *var.type_name;
    if (!var.initializer) return {};
    switch (var.initializer->kind) {
    case ast_node_kind::number_literal_node: {
      const auto &value = static_cast<ast_number_literal &>(*var.initializer).value;
      if (is_floating_literal_spelling(value)) return "f64";
      integer_literal_info number;
      return parse_integer_literal(value, number) ? "" : number.inferred_type();
    }
    case ast_node_kind::boolean_literal_node: return "bool";
    case ast_node_kind::char_literal_node: return "u8";
    case ast_node_kind::string_literal_node: return "String";
    default: return {};
    }
  }

  static bool copyable(const std::string &type) {
    return type == "i32" || type == "i64" || type == "u8" || type == "u16" ||
           type == "u32" || type == "u64" || type == "f32" || type == "f64" ||
           type == "bool" || type == "boolean" || type == "flag" ||
           type == "String" || type == "text";
  }

  static ast_call_expr *marker(const ast_variable_decl &var) {
    auto *call = dynamic_cast<ast_call_expr *>(var.initializer.get());
    if (!call || call->args.empty() ||
        !dynamic_cast<ast_lambda_expr *>(call->args.back().get())) return nullptr;
    auto *name = dynamic_cast<ast_identifier_expr *>(call->callee.get());
    return name && name->name == "close_over" ? call : nullptr;
  }

  void lift(ast_variable_decl &var, ast_call_expr &call,
            std::vector<ast_stmt_ptr> &out) {
    if (var.is_mut || var.is_const || var.type_name || !var.tuple_bindings.empty() ||
        !call.argument_names.empty() || !call.type_args.empty() || call.args.size() < 2) {
      report_(var.line, "Use close_over with one or more local names and a final "
                        "anonymous function in an immutable, inferred local binding");
      return;
    }
    auto &lambda = static_cast<ast_lambda_expr &>(*call.args.back());
    auto target = std::make_shared<ast_function_decl>(fresh());
    target->line = lambda.line;
    target->source_file = file_;
    target->body = lambda.body;
    target->return_type = lambda.return_type.value_or("void");
    binding closure{{}, target, {}};
    std::unordered_set<std::string> names;
    for (const auto &p : lambda.params) {
      if (p.is_ref || p.is_variadic || p.default_value || !p.type_name) {
        report_(p.line, "Local closures require typed value parameters without defaults");
        return;
      }
      names.insert(p.name);
    }
    std::vector<ast_stmt_ptr> snapshots;
    for (std::size_t i = 0; i + 1 < call.args.size(); ++i) {
      auto *id = dynamic_cast<ast_identifier_expr *>(call.args[i].get());
      if (!id || !names.insert(id->name).second) {
        report_(call.line, "close_over needs distinct local names separate from its parameters");
        return;
      }
      const auto *source = lookup(*id);
      if (!source || !copyable(source->type)) {
        report_(id->line, "close_over requires a scalar or text local or value parameter "
                          "with a known type for '" + id->name + "'");
        return;
      }
      // Preserve the original read and its line for definite assignment and
      // source diagnostics. Calls never re-read a later binding of this name.
      auto snapshot = std::make_shared<ast_variable_decl>(
          fresh(), call.args[i], source->type, false, false, id->line);
      snapshot->source_file = file_;
      snapshots.push_back(std::make_shared<ast_decl_stmt>(snapshot, id->line));
      closure.snapshots.push_back(snapshot->name);
      target->params.emplace_back(id->name, source->type, false, id->line, std::nullopt);
    }
    target->params.insert(target->params.end(), lambda.params.begin(), lambda.params.end());
    const auto saved = boundary_;
    boundary_ = scopes_.size();
    scopes_.emplace_back();
    for (const auto &p : target->params) bind(p);
    walk(target->body);
    scopes_.pop_back();
    boundary_ = saved;
    out.insert(out.end(), snapshots.begin(), snapshots.end());
    lifted_.push_back(target);
    bind(var.name, var.line, std::move(closure));
  }

  void visit(ast_block_stmt &block) override {
    if (discovering_) return walk(block.statements);
    scopes_.emplace_back();
    std::vector<ast_stmt_ptr> out;
    for (auto &stmt : block.statements) {
      auto *decl = dynamic_cast<ast_decl_stmt *>(stmt.get());
      auto *var = decl ? dynamic_cast<ast_variable_decl *>(decl->declaration.get()) : nullptr;
      if (auto *call = var ? marker(*var) : nullptr) {
        lift(*var, *call, out);
      } else {
        walk(stmt);
        out.push_back(stmt);
      }
    }
    block.statements.swap(out);
    scopes_.pop_back();
  }

  void visit(ast_variable_decl &var) override {
    if (discovering_ && marker(var)) uses_closure_ = true;
    walk(var.initializer);
    if (!var.name.empty())
      bind(var.name, var.line, {discovering_ ? "" : source_type(var), {}, {}});
    walk(var.tuple_bindings);
  }

  void visit(ast_identifier_expr &id) override {
    if (discovering_) return remember(id.name);
    const auto *local = lookup(id);
    if (local && local->target)
      report_(id.line, "Local closure '" + id.name + "' can only be called directly");
  }

  void visit(ast_call_expr &call) override {
    walk(call.args);
    auto *id = dynamic_cast<ast_identifier_expr *>(call.callee.get());
    if (discovering_ || !id) return walk(call.callee);
    const auto *local = lookup(*id);
    if (!local || !local->target) return;
    auto callee = std::make_shared<ast_identifier_expr>(local->target->name, id->line);
    callee->source_file = id->source_file;
    call.callee = callee;
    std::vector<ast_expr_ptr> prefix;
    std::vector<std::string> labels;
    for (const auto &name : local->snapshots) {
      if (!call.argument_names.empty())
        labels.push_back(local->target->params[prefix.size()].name);
      prefix.push_back(std::make_shared<ast_identifier_expr>(name, call.line));
    }
    call.args.insert(call.args.begin(), prefix.begin(), prefix.end());
    call.argument_names.insert(call.argument_names.begin(), labels.begin(), labels.end());
  }

  void visit(ast_function_decl &fn) override {
    if (discovering_) remember(fn.name);
    scopes_.emplace_back();
    for (const auto &p : fn.params) bind(p);
    expression_rewriter::visit(fn);
    scopes_.pop_back();
  }

  void visit(ast_lambda_expr &e) override {
    const auto saved = boundary_;
    boundary_ = scopes_.size();
    scopes_.emplace_back();
    for (const auto &p : e.params) {
      if (p.default_value) walk(*p.default_value);
      bind(p);
    }
    walk(e.body);
    scopes_.pop_back();
    boundary_ = saved;
  }

  void visit(ast_for_in_stmt &s) override {
    walk(s.iterable);
    scopes_.emplace_back();
    for (const auto &p : s.get_variables()) bind(p);
    walk(s.body);
    scopes_.pop_back();
  }

  void visit(ast_fault_handler &s) override {
    scopes_.emplace_back();
    bind(s.variable, s.line);
    walk(s.guard);
    walk(s.body);
    scopes_.pop_back();
  }

  void visit(ast_query_expr &e) override {
    walk(e.source); walk(e.skip); walk(e.take);
    scopes_.emplace_back();
    bind(e.binding);
    walk(e.predicate); walk(e.order_key); walk(e.projection);
    scopes_.pop_back();
  }

  void visit(ast_markup_expr &e) override {
    const auto depth = scopes_.size();
    for (const auto &item : e.items) {
      walk(item.expr);
      if (item.kind == ast_markup_item::item_kind::repeat_begin) {
        scopes_.emplace_back();
        bind(item.binding, item.line);
      } else if (item.kind == ast_markup_item::item_kind::end_repeat &&
                 scopes_.size() > depth) {
        scopes_.pop_back();
      }
    }
    scopes_.resize(depth);
  }

  void pattern(const ast_pattern &p) {
    if (p.kind == ast_pattern_kind::variable_pattern && p.name != "_") bind(p.name, 0);
    for (const auto &child : p.subpatterns) pattern(child);
  }

  void visit(ast_match_stmt &s) override {
    walk(s.target);
    for (auto &arm : s.arms) {
      scopes_.emplace_back();
      pattern(arm.pattern);
      walk(arm.guard); walk(arm.body);
      scopes_.pop_back();
    }
  }

  // Expression matches encode the same payload binders using source
  // expression nodes. A constructor name is never a use of a callable.
  void pattern(const ast_expr_ptr &expr) {
    if (auto *id = dynamic_cast<ast_identifier_expr *>(expr.get())) {
      if (id->name != "_" && id->name.find("::") == std::string::npos)
        bind(id->name, id->line);
    } else if (auto *call = dynamic_cast<ast_call_expr *>(expr.get())) {
      for (const auto &arg : call->args) pattern(arg);
    } else if (auto *tuple = dynamic_cast<ast_struct_literal_expr *>(expr.get())) {
      for (const auto &field : tuple->fields) pattern(field.second);
    }
  }

  void visit(ast_match_expr &e) override {
    walk(e.target);
    for (auto &arm : e.cases) {
      scopes_.emplace_back();
      pattern(arm.pattern);
      walk(arm.guard); walk(arm.body);
      scopes_.pop_back();
    }
  }

public:
  explicit local_closure_lowering(const authoring_error &report) : report_(report) {}

  void run(ast_program &program) {
    // Scan before mutating. The common case allocates no lexical binding
    // tables and never rebuilds a block or changes declaration identity.
    std::unordered_set<ast_decl *> affected;
    for (const auto &decl : program.declarations) {
      uses_closure_ = false;
      if (auto *global = dynamic_cast<ast_variable_decl *>(decl.get())) {
        remember(global->name);
        if (marker(*global))
          report_(global->line, "close_over must initialize an immutable local binding");
        walk(global->initializer);
        continue;
      }
      walk(decl);
      if (uses_closure_) affected.insert(decl.get());
    }
    if (affected.empty()) return;
    discovering_ = false;
    std::vector<ast_decl_ptr> output;
    for (const auto &decl : program.declarations) {
      output.push_back(decl);
      if (!affected.count(decl.get())) continue;
      file_ = decl->source_file;
      walk(decl);
      // Keep the same module and imports even in a multi-page program.
      output.insert(output.end(), lifted_.begin(), lifted_.end());
      lifted_.clear();
    }
    program.declarations.swap(output);
  }
};

} // namespace ny::detail

namespace ny {
inline void lower_local_closures(ast_program &program, const authoring_error &report) {
  detail::local_closure_lowering(report).run(program);
}
} // namespace ny

// Copyright (C) 2008 - 2026 Execute Software. All rights reserved.
// SPDX-License-Identifier: MIT
#pragma once

#include "ast.hpp"
#include <functional>

namespace ny {
namespace detail {

// Walk source-owned expression slots, including auxiliary blocks. The visitor
// descends into replacements, never into the node a callback just discarded.
class expression_rewriter : public ast_node::ast_visitor {
  std::function<void(ast_expr_ptr &)> rewrite_;
  std::function<void(ast_block_stmt &)> block_;

  template <typename T> void walk(const std::shared_ptr<T> &node) {
    if (node) node->accept(*this);
  }
  void walk(ast_expr_ptr &node) {
    if (node && rewrite_) rewrite_(node);
    if (node) node->accept(*this);
  }
  template <typename T> void each(std::vector<T> &nodes) {
    for (auto &node : nodes) walk(node);
  }
  void defaults(std::vector<ast_param> &params) {
    for (auto &p : params) if (p.default_value) walk(*p.default_value);
  }
  void arms(std::vector<ast_switch_arm> &cases) {
    for (auto &arm : cases) { walk(arm.label); walk(arm.body); }
  }

public:
  expression_rewriter() = default;
  expression_rewriter(const std::function<void(ast_expr_ptr &)> &rewrite,
                      const std::function<void(ast_block_stmt &)> &block)
      : rewrite_(rewrite), block_(block) {}

  void visit(ast_program &p) override { each(p.declarations); }
  void visit(ast_function_decl &d) override {
    defaults(d.params);
    for (auto &c : d.preconditions) walk(c.predicate);
    for (auto &c : d.proof_clauses) { walk(c.guard); walk(c.predicate); }
    walk(d.body);
    each(d.test_blocks);
    each(d.example_blocks);
  }
  void visit(ast_variable_decl &d) override { walk(d.initializer); }
  void visit(ast_class_decl &d) override { each(d.methods); }
  void visit(ast_trait_decl &d) override { each(d.methods); }
  void visit(ast_impl_decl &d) override { each(d.methods); }
  void visit(ast_test_block &d) override { walk(d.body); }

  void visit(ast_block_stmt &s) override {
    if (block_) block_(s);
    each(s.statements);
  }
  void visit(ast_expr_stmt &s) override { walk(s.expression); }
  void visit(ast_println_stmt &s) override { each(s.args); }
  void visit(ast_asm_stmt &s) override { each(s.inputs); }
  void visit(ast_decl_stmt &s) override { walk(s.declaration); }
  void visit(ast_return_stmt &s) override { walk(s.value); }
  void visit(ast_if_stmt &s) override { walk(s.condition); walk(s.then_branch); walk(s.else_branch); }
  void visit(ast_while_stmt &s) override {
    walk(s.condition);
    for (auto &inv : s.invariants) walk(inv.predicate);
    walk(s.body);
  }
  void visit(ast_for_in_stmt &s) override { walk(s.iterable); walk(s.body); }
  void visit(ast_loop_stmt &s) override { walk(s.body); }
  void visit(ast_break_stmt &s) override { walk(s.value); }
  void visit(ast_deallocate_stmt &s) override { walk(s.ptr); }
  void visit(ast_match_stmt &s) override {
    walk(s.target);
    for (auto &arm : s.arms) { walk(arm.guard); walk(arm.body); }
  }
  void visit(ast_switch_stmt &s) override { walk(s.target); arms(s.arms); }
  void visit(ast_fault_handler &s) override { walk(s.guard); walk(s.body); }
  void visit(ast_attempt_stmt &s) override { walk(s.body); each(s.handlers); walk(s.recover); }
  void visit(ast_raise_stmt &s) override { walk(s.fault_expr); }
  void visit(ast_inline_test_stmt &s) override { walk(s.test); }

  void visit(ast_call_expr &e) override { walk(e.callee); each(e.args); }
  void visit(ast_binary_expr &e) override { walk(e.left); walk(e.right); }
  void visit(ast_unary_expr &e) override { walk(e.operand); }
  void visit(ast_assignment_expr &e) override { walk(e.target); walk(e.value); }
  void visit(ast_match_expr &e) override {
    walk(e.target);
    for (auto &arm : e.cases) { walk(arm.pattern); walk(arm.guard); walk(arm.body); }
  }
  void visit(ast_switch_expr &e) override { walk(e.target); arms(e.arms); }
  void visit(ast_try_expr &e) override { walk(e.inner); }
  void visit(ast_member_access_expr &e) override { walk(e.object); }
  void visit(ast_struct_literal_expr &e) override {
    for (auto &field : e.fields) walk(field.second);
  }
  void visit(ast_array_literal_expr &e) override { each(e.elements); }
  void visit(ast_index_expr &e) override { walk(e.object); walk(e.index); }
  void visit(ast_allocate_expr &e) override { walk(e.size); }
  void visit(ast_ref_expr &e) override { walk(e.operand); }
  void visit(ast_lambda_expr &e) override { defaults(e.params); walk(e.body); }
  void visit(ast_interpolated_string_expr &e) override {
    for (auto &part : e.parts) walk(part.expression);
  }
  void visit(ast_cast_expr &e) override { walk(e.operand); }
  void visit(ast_assert_expr &e) override { each(e.args); }
  void visit(ast_hotreload_expr &e) override { each(e.args); }
  void visit(ast_if_expr &e) override { walk(e.condition); walk(e.then_expr); walk(e.else_expr); }
  void visit(ast_query_expr &e) override {
    walk(e.source); walk(e.predicate); walk(e.order_key);
    walk(e.skip); walk(e.take); walk(e.projection);
  }
  void visit(ast_markup_expr &e) override {
    for (auto &item : e.items) walk(item.expr);
  }
};
} // namespace detail

inline void rewrite_expressions(ast_program &program,
                                const std::function<void(ast_expr_ptr &)> &rewrite,
                                const std::function<void(ast_block_stmt &)> &block = {}) {
  detail::expression_rewriter visitor(rewrite, block);
  program.accept(visitor);
}
} // namespace ny

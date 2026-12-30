// Copyright (C) 2008 - 2026 Execute Software. All rights reserved.
// SPDX-License-Identifier: MIT
#include "kernel_lowering.hpp"
#include "numeric_literal.hpp"
#include <algorithm>

namespace ny::detail {
namespace {
using namespace std;

// A kernel is a second, ordinary NIL function. It constructs handles through
// the SDK and leaves serialization, publication and edits to the caller.
// Building a list of immutable bindings preserves sharing and source order
// independently of argument evaluation in a backend.
class kernel_lowering {
  const ast_function_decl &source;
  const kernel_scope &helpers;
  const authoring_error &report;
  shared_ptr<ast_block_stmt> body;
  struct handle {
    string local;
    string type;
    explicit operator bool() const { return !local.empty(); }
  };
  using bindings = unordered_map<string, handle>;
  bindings values;
  vector<const ast_function_decl *> active;
  size_t calls = 0;
  size_t expressions = 0;
  size_t operations = 0;
  bool failed = false;

  handle error(int line, const string &message) {
    if (!failed)
      report(line, "@kernel " + message);
    failed = true;
    return {};
  }

  static ast_expr_ptr ref(const string &name, int line) {
    return make_shared<ast_identifier_expr>(name, line);
  }
  static ast_expr_ptr number(const string &value, int line) {
    return make_shared<ast_number_literal>(value, line);
  }

  handle bind(const string &function, vector<ast_expr_ptr> args,
              const string &type, int line) {
    if (failed)
      return {};
    if (function != "hive_graph" && function != "hive_graph_i64" &&
        function != "hive_param" && ++operations > 4096)
      return error(line, "exceeds the 4096 instruction limit");
    auto target = ref("nil::std::hive::" + function, line);
    auto call = make_shared<ast_call_expr>(target, std::move(args),
                                           vector<string>{}, line);
    string name = "$ny.kernel." + to_string(body->statements.size());
    auto local =
        make_shared<ast_variable_decl>(name, call, nullopt, false, false, line);
    local->source_file = source.source_file;
    body->statements.push_back(make_shared<ast_decl_stmt>(local, line));
    return {name, type};
  }

  // The textual parsers represent -3 as negation, the graph reader as a
  // signed literal. Give both one editable node. Preserve negation of an
  // existing binding, signed minimum or hexadecimal mask as arithmetic.
  static const ast_number_literal *decimal_operand(const ast_unary_expr &op) {
    auto n = dynamic_cast<const ast_number_literal *>(op.operand.get());
    if (op.op != token_kind::minus || !n || n->value.empty() ||
        n->value.find_first_not_of("0123456789") != string::npos)
      return nullptr;
    return n;
  }

  static bool immediate(const ast_expr_ptr &expr) {
    auto op = dynamic_cast<ast_unary_expr *>(expr.get());
    return dynamic_cast<ast_number_literal *>(expr.get()) ||
           (op && decimal_operand(*op));
  }

  handle binary(const ast_binary_expr &op, bool guarded) {
    const int line = op.line;
    const char *builder = nullptr;
    bool predicate = false;
    switch (op.op) {
    case token_kind::plus:
      builder = "hive_add";
      break;
    case token_kind::minus:
      builder = "hive_sub";
      break;
    case token_kind::star:
      builder = "hive_mul";
      break;
    case token_kind::slash:
    case token_kind::percent:
    case token_kind::mod_kw:
      if (guarded)
        return error(line, "cannot eagerly evaluate division or remainder in a "
                           "conditional arm");
      builder = op.op == token_kind::slash ? "hive_div" : "hive_mod";
      break;
    case token_kind::less:
      builder = "hive_lt";
      predicate = true;
      break;
    case token_kind::less_equal:
      builder = "hive_le";
      predicate = true;
      break;
    case token_kind::greater:
      builder = "hive_gt";
      predicate = true;
      break;
    case token_kind::greater_equal:
      builder = "hive_ge";
      predicate = true;
      break;
    case token_kind::double_equal:
      builder = "hive_eq";
      predicate = true;
      break;
    case token_kind::not_equal:
      builder = "hive_ne";
      predicate = true;
      break;
    default:
      return error(line, "requires arithmetic or integer comparisons");
    }
    handle left, right;
    // Match reflected arithmetic in the host graph builder. The computed
    // operand already exists when a leading literal becomes a graph value.
    if (!predicate && immediate(op.left) && !immediate(op.right)) {
      right = expr(op.right, guarded);
      left = expr(op.left, guarded);
    } else {
      left = expr(op.left, guarded);
      right = expr(op.right, guarded);
    }
    if (!left || !right)
      return {};
    if (left.type == "bool" || right.type == "bool")
      return error(line, "requires integer operands");
    const string type =
        predicate ? "bool"
                  : (left.type == "i64" || right.type == "i64" ? "i64" : "i32");
    return bind(builder, {ref(left.local, line), ref(right.local, line)}, type,
                line);
  }

  handle expand(const ast_call_expr &call, bool guarded) {
    const auto line = call.line;
    if (!call.argument_names.empty() || !call.type_args.empty())
      return error(line,
                   "requires positional arguments without type arguments");
    auto id = dynamic_cast<ast_identifier_expr *>(call.callee.get());
    auto found = id ? helpers.find(id->name) : helpers.end();
    if (found == helpers.end() || values.count(id->name) ||
        id->name.find("::") != string::npos)
      return error(line, "calls require a unique same-module @kernel function");
    const auto &helper = *found->second;
    if (find(active.begin(), active.end(), &helper) != active.end())
      return error(line,
                   "cannot expand a recursive call to '" + id->name + "'");
    if (active.size() >= 32)
      return error(line, "exceeds the nesting limit of 32 kernel bodies");
    if (++calls > 4096)
      return error(line, "exceeds the 4096 call limit");
    if (helper.params.size() != call.args.size())
      return error(line, "argument count does not match '" + id->name + "'");
    if (helper.return_type != source.return_type)
      return error(line, "composed functions must have the same width");

    // Arguments execute once in the caller's environment. In particular,
    // two decoded HVB graphs may use the same internal __hvb_* names.
    bindings frame;
    for (size_t i = 0; i < call.args.size(); ++i) {
      auto value = expr(call.args[i], guarded);
      if (!value)
        return {};
      const auto &param = helper.params[i];
      if (param.type_name != source.return_type ||
          param.type_name != value.type)
        return error(line, "arguments and parameters must have the same width");
      frame.emplace(param.name, std::move(value));
    }
    values.swap(frame);
    active.push_back(&helper);
    auto result = compute(helper, guarded);
    active.pop_back();
    values.swap(frame);
    if (result && result.type != helper.return_type)
      return error(line,
                   "helper expression and result must have the same width");
    return result;
  }

  handle expr(const ast_expr_ptr &e, bool guarded) {
    if (failed)
      return {};
    // Alias-only helpers can do substantial work without emitting a node.
    if (++expressions > 65536)
      return error(source.line, "exceeds the 65536 expression expansion limit");
    if (!e)
      return error(source.line, "requires an initialized expression");
    const int line = e->line;
    if (auto id = dynamic_cast<ast_identifier_expr *>(e.get())) {
      auto it = values.find(id->name);
      if (it == values.end())
        return error(line, "cannot capture '" + id->name +
                               "'. Use a parameter or an immutable local");
      return it->second;
    }
    if (auto call = dynamic_cast<ast_call_expr *>(e.get()))
      return expand(*call, guarded);
    if (auto n = dynamic_cast<ast_number_literal *>(e.get())) {
      integer_literal_info info;
      if (parse_integer_literal(n->value, info) ||
          (source.return_type == "i32" &&
           info.magnitude > uint64_t(INT32_MAX) + info.negative) ||
          (info.hexadecimal && info.magnitude > INT32_MAX &&
           info.magnitude <= UINT32_MAX))
        return error(
            line, "requires a signed integer literal within the graph width");
      return bind("hive_int", {ref(graph.local, line), number(n->value, line)},
                  info.inferred_type(), line);
    }
    if (auto op = dynamic_cast<ast_binary_expr *>(e.get()))
      return binary(*op, guarded);
    if (auto op = dynamic_cast<ast_unary_expr *>(e.get());
        op && op->op == token_kind::minus) {
      if (auto literal = decimal_operand(*op))
        return expr(number("-" + literal->value, line), guarded);
      auto value = expr(op->operand, guarded);
      if (!value || value.type == "bool")
        return error(line, "requires integer negation");
      return bind("hive_neg", {ref(value.local, line)}, value.type, line);
    }
    if (auto choice = dynamic_cast<ast_if_expr *>(e.get())) {
      auto test = expr(choice->condition, guarded);
      auto yes = expr(choice->then_expr, true);
      auto no = expr(choice->else_expr, true);
      if (!test || !yes || !no)
        return {};
      if (test.type != "bool" || yes.type == "bool" || yes.type != no.type)
        return error(line, "requires an integer comparison and equal-width "
                           "integer alternatives");
      return bind(
          "hive_select",
          {ref(test.local, line), ref(yes.local, line), ref(no.local, line)},
          yes.type, line);
    }
    return error(line,
                 "requires pure integer expressions, without effects or casts");
  }

  // A strict selection evaluates both arms. Carry that restriction through
  // every helper binding, including locals created before its return.
  handle compute(const ast_function_decl &fn, bool guarded) {
    const int line = fn.line;
    auto block = dynamic_cast<ast_block_stmt *>(fn.body.get());
    if (!block)
      return error(line, "requires a function body");
    handle result;
    for (const auto &stmt : block->statements) {
      if (auto decl = dynamic_cast<ast_decl_stmt *>(stmt.get())) {
        auto local = dynamic_cast<ast_variable_decl *>(decl->declaration.get());
        if (!local || local->is_mut || !local->initializer ||
            !local->tuple_bindings.empty() || values.count(local->name)) {
          error(stmt->line, "requires distinct immutable initialized locals");
          return {};
        }
        auto value = expr(local->initializer, guarded);
        if (!value)
          return {};
        if (local->type_name && *local->type_name != value.type) {
          error(local->line,
                "cannot change the width of a local. Use the inferred type");
          return {};
        }
        values[local->name] = std::move(value);
      } else if (auto ret = dynamic_cast<ast_return_stmt *>(stmt.get());
                 ret && stmt == block->statements.back()) {
        result = expr(ret->value, guarded);
      } else {
        error(stmt->line,
              "requires straight-line bindings followed by one return");
        return {};
      }
    }
    if (!result || result.type == "bool") {
      error(line, "requires a final integer return");
      return {};
    }
    return result;
  }

  handle graph;

public:
  kernel_lowering(const ast_function_decl &fn, const kernel_scope &scope,
                  const authoring_error &diagnose)
      : source(fn), helpers(scope), report(diagnose),
        body(make_shared<ast_block_stmt>(fn.line)) {}

  shared_ptr<ast_function_decl> lower(const string &name) {
    const int line = source.line;
    auto block = dynamic_cast<ast_block_stmt *>(source.body.get());
    if (!block || block->statements.empty() || !source.generic_params.empty() ||
        source.has_contract() || source.params.size() > 128 ||
        (source.return_type != "i32" && source.return_type != "i64")) {
      error(line, "requires an i32 or i64 function with a body, up to 128 "
                  "inputs and no generics or contracts");
      return {};
    }
    vector<ast_expr_ptr> labels;
    for (const auto &p : source.params) {
      if (p.type_name != source.return_type || p.is_mut || p.is_ref ||
          p.is_variadic || p.default_value) {
        error(line, "requires immutable value parameters of the result width, "
                    "without defaults");
        return {};
      }
      labels.push_back(make_shared<ast_string_literal>(p.name, line));
    }
    graph = bind(source.return_type == "i64" ? "hive_graph_i64" : "hive_graph",
                 {ref("unit_name", line),
                  make_shared<ast_string_literal>(source.name, line),
                  make_shared<ast_array_literal_expr>(std::move(labels), line)},
                 "graph", line);
    for (size_t i = 0; i < source.params.size(); ++i) {
      const auto &p = source.params[i];
      values[p.name] = bind(
          "hive_param", {ref(graph.local, line), number(to_string(i), line)},
          *source.return_type, line);
    }
    active.push_back(&source);
    auto result = compute(source, false);
    if (!result)
      return {};
    body->statements.push_back(
        make_shared<ast_return_stmt>(ref(result.local, line), line));
    vector<ast_param> params{
        ast_param("unit_name", "text", false, line, nullopt)};
    auto builder = make_shared<ast_function_decl>(
        name, std::move(params), "nil::std::hive::HiveValue", body,
        vector<ast_generic_param>{}, source.is_pub, line);
    builder->visibility = source.visibility;
    builder->source_file = source.source_file;
    return builder;
  }
};
} // namespace

shared_ptr<ast_function_decl> kernel_builder(const ast_function_decl &fn,
                                             const string &name,
                                             const kernel_scope &helpers,
                                             const authoring_error &report) {
  return kernel_lowering(fn, helpers, report).lower(name);
}
} // namespace ny::detail

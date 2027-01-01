// Copyright (C) 2008 - 2027 Execute Software. All rights reserved.
// SPDX-License-Identifier: MIT
#include "fault_report.hpp"
#include "nil_contract.hpp"
#include "service_report.hpp"

#include <algorithm>
#include <deque>
#include <map>
#include <set>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <vector>

namespace ny {
namespace {
using name = std::string_view;
using site = std::pair<name, int>;
constexpr name unknown_type = "<unknown>";
constexpr std::size_t maximum_output = 16 * 1024 * 1024;

[[noreturn]] void limit() {
  throw std::runtime_error("fault report limit reached, analyze a smaller module");
}

// All views refer to the immutable input module or literals. A site is a
// witness for a possible escape, not a list of every way to raise the type.
struct summary {
  std::map<name, site> escapes;
  std::map<name, site> unknown;
  bool may_return = false;
  bool may_escape_unknown = false;

  auto shape() const {
    return std::make_tuple(escapes.size(), unknown.size(), may_return, may_escape_unknown);
  }
};

struct function {
  const nil_function *body = nullptr;
  std::map<name, std::size_t> labels;
  std::set<name> callers;
  summary result;
  bool queued = true;
  bool imported = false;
  bool has_handlers = false;
};

// Keep one token per live slot and split at each possible exception. This
// preserves the identity of the first fault through an inner attempt, even
// when the inner handler throws another type or cleanup replaces an exit.
struct frame {
  std::size_t pc = 0;
  name pending;
  std::map<name, name> saved;
  bool operator<(const frame &other) const {
    return std::tie(pc, pending, saved) < std::tie(other.pc, other.pending, other.saved);
  }
};

class analysis {
  const nil_module &module_;
  std::map<name, function> functions_;
  std::deque<function *> queue_;
  std::size_t remaining_ = 4 * 1024 * 1024;

  void charge(std::size_t amount) {
    if (amount > remaining_) limit();
    remaining_ -= amount;
  }

  void visit(function &current) {
    const auto &fn = *current.body;
    auto &out = current.result;
    if (current.imported) {
      out.unknown.emplace("unbound NIL import", site{fn.name, fn.source_line});
      out.may_return = out.may_escape_unknown = true;
      return;
    }
    // Reuse the loader's validated region boundaries. Its synthetic landing
    // edges validate dead handlers too, so only follow actual fault sources.
    nil_fault_analysis layout;
    if (current.has_handlers) {
      charge(fn.body.size());
      layout = analyze_nil_fault_function(fn, module_);
    }
    std::set<frame> seen;
    std::deque<const frame *> work;
    std::size_t cells = 0;
    const auto enqueue = [&](frame next, std::size_t pc) {
      charge(next.saved.size() + 1);
      if (pc == fn.body.size()) { out.may_return = true; return; }
      if (pc > fn.body.size()) throw std::runtime_error("invalid fault successor");
      next.pc = pc;
      auto [position, fresh] = seen.insert(std::move(next));
      if (!fresh) return;
      cells += 1 + position->saved.size();
      if (cells > 262144) limit();
      work.push_back(&*position);
    };
    enqueue({}, 0);
    while (!work.empty()) {
      auto state = *work.front();
      work.pop_front();
      const auto pc = state.pc;
      const auto &ins = fn.body[pc];
      const auto &op = ins.opname;
      const auto &args = ins.args;
      const site here{fn.name, ins.debug_line};
      const auto propagate = [&](name type) {
        if (type.empty()) throw std::runtime_error("missing pending fault type");
        if (current.has_handlers) {
          const auto &shape = layout.instructions.at(pc);
          if (!shape.reachable) throw std::runtime_error("fault edge outside validated body");
          if (!shape.regions.empty()) {
            const auto &region = shape.regions.back();
            frame landing;
            landing.pending = type;
            for (const auto &slot : region.saved_slots)
              landing.saved.emplace(slot, state.saved.at(slot));
            enqueue(std::move(landing), region.dispatch_pc);
            return;
          }
        }
        if (type == unknown_type) out.may_escape_unknown = true;
        else out.escapes.emplace(type, here);
      };
      const auto unresolved = [&](name reason) {
        out.unknown.emplace(reason, here);
        propagate(unknown_type);
      };
      if (op == "FAULT_RAISE") {
        propagate(args.at(0));
        continue;
      }
      if (op == "FAULT_RESUME" || op == "FAULT_RETHROW") {
        const auto type = state.saved.at(args.at(0));
        if (op == "FAULT_RESUME") state.saved.erase(args.at(0));
        propagate(type);
        continue;
      }
      if (op == "FAULT_SAVE") {
        state.saved[args.at(0)] = state.pending;
        state.pending = {};
      } else if (op == "FAULT_DROP") {
        state.saved.erase(args.at(0));
      } else if (op == "RET") {
        out.may_return = true;
        continue;
      } else if (op == "JMP") {
        enqueue(state, current.labels.at(args.at(0)));
        continue;
      } else if (op == "JMP_IF" || op == "JMP_IF_NOT") {
        const auto branch = current.labels.at(args.at(0));
        const auto on_true = op == "JMP_IF" ? branch : pc + 1;
        const auto on_false = op == "JMP_IF" ? pc + 1 : branch;
        // Every jump lands at a LABEL, never between these adjacent pairs.
        if (pc && fn.body[pc - 1].opname == "FAULT_MATCH") {
          const auto &match = fn.body[pc - 1].args;
          const auto actual = state.saved.at(match.at(0));
          if (actual != match.at(1)) enqueue(state, on_false);
          if (actual == match.at(1) || actual == unknown_type) {
            state.saved[match[0]] = match[1];
            enqueue(state, on_true);
          }
          continue;
        }
        if (pc && fn.body[pc - 1].opname == "PUSH_CONST") {
          const auto &literal = fn.body[pc - 1].args.at(0);
          if (literal == "0" || literal == "1") {
            enqueue(state, literal == "1" ? on_true : on_false);
            continue;
          }
        }
        enqueue(state, branch);
      } else if (op == "CALL") {
        const auto &target = args.at(0);
        auto callee = functions_.find(target);
        if (callee != functions_.end()) {
          const auto &called = callee->second.result;
          charge(called.escapes.size() + called.unknown.size());
          if (&out != &called) out.unknown.insert(called.unknown.begin(), called.unknown.end());
          for (const auto &fault : called.escapes) propagate(fault.first);
          if (called.may_escape_unknown) propagate(unknown_type);
          if (!called.may_return) continue;
        } else if (target == "panic" || target == "ny__lang__core__panic") {
          continue;
        } else if (!builtin_writes_line(target) && !builtin_writes_text(target) &&
                   !builtin_call_arity(target) && !native_builtin_arity(target)) {
          unresolved("indirect or unresolved call");
        }
      } else if (op == "CALL_METHOD") {
        unresolved("dynamic method dispatch");
      } else if (op == "INLINE_ASM") {
        unresolved("inline assembly");
      } else if (op == "INTEROP_CALL") {
        if (args.at(0) == "std_sys" && args.at(1) == "exit") continue;
        if (args[0] != "intrinsic" && !(args[0] == "nilaix" &&
            args.at(1) == "register_ai_context_internal")) unresolved("foreign call");
      }
      // PARALLEL_MAP has a separate worker contract. Worker failures do not
      // propagate as synchronous language faults in the calling frame.
      enqueue(std::move(state), pc + 1);
    }
  }

public:
  explicit analysis(const nil_module &module) : module_(module) {
    if (module.functions.size() > 65536) limit();
    for (const auto &fn : module.functions) {
      auto &entry = functions_[fn.name];
      if (entry.body) throw std::runtime_error("ambiguous function '" + fn.name + "'");
      entry.body = &fn;
      for (const auto &a : fn.annotations)
        if (annotation_name_matches(a, "nil_import")) entry.imported = true;
    }
    for (auto &[id, entry] : functions_) {
      const auto &body = entry.body->body;
      charge(body.size());
      for (std::size_t pc = 0; pc < body.size(); ++pc) {
        const auto &ins = body[pc];
        if (ins.opname == "LABEL") entry.labels.emplace(ins.args.at(0), pc);
        if (ins.opname == "FAULT_ENTER") entry.has_handlers = true;
        if (ins.opname != "CALL") continue;
        const auto target = functions_.find(ins.args.at(0));
        if (target != functions_.end()) target->second.callers.insert(id);
      }
      queue_.push_back(&entry);
    }
    // Least fixed point, including recursive groups. A non-returning callee
    // never activates the rest of a cleanup or the body after a failed init.
    while (!queue_.empty()) {
      auto *entry = queue_.front();
      queue_.pop_front();
      entry->queued = false;
      const auto before = entry->result.shape();
      visit(*entry);
      if (entry->result.shape() == before) continue;
      for (const auto id : entry->callers) {
        auto *caller = &functions_.at(id);
        if (caller->queued) continue;
        caller->queued = true;
        queue_.push_back(caller);
      }
    }
  }

  std::string json() const {
    std::string report = R"({"schema":"nil.faults.v1","functions":[)";
    const auto quote = [](name value) { return test_json_string(std::string(value)); };
    const auto append = [&](const std::string &value) {
      if (value.size() > maximum_output - report.size()) limit();
      report += value;
    };
    bool first = true;
    for (const auto &[id, entry] : functions_) {
      const auto &result = entry.result;
      if (!first) append(",");
      first = false;
      append(R"({"name":)" + quote(id) + R"(,"complete":)" +
             (result.unknown.empty() ? "true" : "false") + R"(,"escapes":[)");
      bool comma = false;
      for (const auto &fault : result.escapes) {
        if (comma) append(",");
        comma = true;
        append(quote(fault.first));
      }
      const auto sites = [&](const auto &rows, const char *key) {
        bool more = false;
        for (const auto &[label, location] : rows) {
          if (more) append(",");
          more = true;
          append(std::string("{\"") + key + "\":" + quote(label) +
                 ",\"function\":" + quote(location.first) +
                 ",\"line\":" + std::to_string(location.second) + "}");
        }
      };
      append(R"(],"exitSites":[)");
      sites(result.escapes, "type");
      append(R"(],"unknownCalls":[)");
      sites(result.unknown, "reason");
      append("]}");
    }
    append("]}");
    return report;
  }
};
} // namespace

std::string fault_report_json(const nil_module &module) {
  return analysis(module).json();
}
} // namespace ny

/*
 * Copyright (C) 2008 - 2027 Execute Software.  All rights reserved.
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include "annotation_arguments.hpp"
#include "builtin_call.hpp"
#include "codegen.hpp"

#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace ny {

inline std::string test_json_string(const std::string &value) {
  static constexpr char hex[] = "0123456789abcdef";
  std::string result = "\"";
  for (const unsigned char byte : value) {
    if (byte == '"' || byte == '\\') {
      result += '\\'; result += static_cast<char>(byte);
    } else if (byte < 0x20) {
      result += "\\u00"; result += hex[byte >> 4]; result += hex[byte & 15];
    } else result += static_cast<char>(byte);
  }
  return result + '"';
}

// Inspect the checked program before the test harness and fixed clock rewrite.
// The module must outlive this index. One manifest can reuse it for every test.
// Paths witness potential calls in generated NIL, including untaken branches.
// This describes named services only, never host permissions or purity.
class service_report_index {
  std::map<std::string_view, const nil_function *> functions_;
  std::map<std::string, std::string> providers_;
  bool fixed_clock_;
  bool index_limited_;
  static constexpr std::size_t max_functions = 65536;
  static constexpr std::size_t max_steps = 1024 * 1024;
  static constexpr std::size_t max_path = 128;
  static constexpr std::size_t max_bytes = 64 * 1024;

public:
  service_report_index(const nil_module &module,
                       const std::map<std::string, std::string> &services,
                       bool fixed_clock)
      : providers_(services), fixed_clock_(fixed_clock),
        index_limited_(module.functions.size() > max_functions) {
    if (index_limited_) return;
    for (const auto &fn : module.functions) {
      auto inserted = functions_.emplace(fn.name, &fn);
      if (!inserted.second) inserted.first->second = nullptr; // Ambiguous.
    }
  }

  std::string json(const std::string &root) const {
    std::string entries, unknown;
    const auto root_path = "[" + test_json_string(
        root.empty() || root.size() > 1024 ? "<entry>" : root) + "]";
    const auto finish = [&](const std::string &failure) {
      if (!failure.empty()) {
        if (!unknown.empty()) unknown += ',';
        unknown += "{\"reason\":" + test_json_string(failure) + ",\"path\":" + root_path + "}";
      }
      return std::string("{\"complete\":") + (unknown.empty() ? "true" : "false") +
          ",\"services\":[" + entries + "],\"unknownCalls\":[" + unknown + "]}";
    };
    if (index_limited_) return finish("service report limit reached");
    const auto entry = functions_.find(root);
    if (entry == functions_.end() || !entry->second)
      return finish("missing or ambiguous entry point");

    // Keep only the first BFS predecessor, including through recursive groups.
    // Materialize a path only for a reported service or unknown call.
    struct visit {
      const nil_function *fn;
      std::size_t parent;
    };
    std::vector<visit> work{{entry->second, 0}};
    std::set<const nil_function *> seen{entry->second};
    std::set<std::string> named;
    std::size_t steps = 0;
    bool limited = false;
    for (std::size_t i = 0; i < work.size() && !limited; ++i) {
      const auto &fn = *work[i].fn;
      const auto append = [&](std::string &out, std::string fields) {
        std::vector<const std::string *> path;
        for (auto j = i;; j = work[j].parent) {
          const auto &name = work[j].fn->name;
          if (path.size() == max_path || name.empty() || name.size() > 1024) {
            limited = true;
            return;
          }
          path.push_back(&name);
          if (!j) break;
        }
        fields += ",\"path\":[";
        for (auto it = path.rbegin(); it != path.rend(); ++it) {
          if (it != path.rbegin()) fields += ',';
          fields += test_json_string(**it);
        }
        fields += "]}";
        if (entries.size() + unknown.size() + fields.size() + 1 > max_bytes) {
          limited = true;
          return;
        }
        if (!out.empty()) out += ',';
        out += fields;
      };
      const auto service = [&](const std::string &name) {
        if (!named.insert(name).second) return;
        const auto selected = providers_.find(name);
        std::string provider = "default";
        if (name == "time.now" && fixed_clock_) provider = "fixed";
        else if (selected != providers_.end() && !selected->second.empty()) {
          if (selected->second.size() > 1024) { limited = true; return; }
          provider = selected->second;
        }
        append(entries, "{\"name\":" + test_json_string(name) +
                            ",\"provider\":" + test_json_string(provider));
      };
      std::set<std::string_view> reasons;
      const auto uncertain = [&](const char *reason) {
        if (reasons.insert(reason).second)
          append(unknown, "{\"reason\":" + test_json_string(reason));
      };
      const auto follow = [&](const std::string &name, bool allow_builtin) {
        const auto target = functions_.find(name);
        if (target == functions_.end()) {
          if (allow_builtin && (builtin_writes_line(name) || builtin_writes_text(name) ||
                                builtin_call_arity(name) || native_builtin_arity(name)))
            return;
          uncertain("indirect or unresolved call");
        } else if (!target->second) {
          uncertain("ambiguous call");
        } else if (seen.insert(target->second).second) {
          work.push_back({target->second, i});
        }
      };

      // Global initialization is injected into main, but the test harness
      // invokes it separately before entering the selected test function.
      if (!i && functions_.count("__globals_init__")) follow("__globals_init__", false);
      for (const auto &annotation : fn.annotations) {
        if (limited || ++steps > max_steps) { limited = true; break; }
        if (annotation_name_matches(annotation, "nil_import")) {
          uncertain("unbound NIL import");
        } else if (annotation_name_matches(annotation, "service")) {
          const auto open = annotation.find('(');
          if (open == std::string::npos || annotation.back() != ')') {
            uncertain("invalid service metadata");
            continue;
          }
          const auto args = parse_annotation_arguments(
              annotation.substr(open + 1, annotation.size() - open - 2));
          if (!args.error.empty() || args.arguments.size() != 1 || args.arguments[0].name ||
              args.arguments[0].kind != "text" || args.arguments[0].value.empty() || args.arguments[0].value.size() > 63)
            uncertain("invalid service metadata");
          else service(args.arguments[0].value);
        }
      }
      for (const auto &instruction : fn.body) {
        if (limited || ++steps > max_steps) { limited = true; break; }
        const auto &op = instruction.opname;
        const auto &args = instruction.args;
        if (op == "CALL" || op == "PARALLEL_MAP") {
          if (args.empty()) uncertain("missing call target");
          else follow(args.front(), op == "CALL");
        } else if (op == "CALL_METHOD") {
          uncertain("dynamic method dispatch");
        } else if (op == "INLINE_ASM") {
          uncertain("inline assembly");
        } else if (op == "TIME_NOW") {
          service("time.now");
        } else if (op == "INTEROP_CALL") {
          if (args.size() < 2) uncertain("missing interop target");
          else if ((args[0] == "intrinsic" && args[1] == "time.now") ||
                   (args[0] == "std_time" && args[1] == "now"))
            service("time.now");
          else if (args[0] != "intrinsic") uncertain("foreign call");
        }
      }
    }
    return finish(limited ? "service report limit reached" : "");
  }
};

} // namespace ny

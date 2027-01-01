/*
 * Copyright (C) 2008 - 2026 Execute Software.  All rights reserved.
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include "codegen.hpp"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

namespace ny {

inline std::optional<std::int64_t> parse_test_clock_ms(std::string_view input) {
  if (input.empty() || input.front() < '0' || input.front() > '9' ||
      (input.size() > 1 && input.front() == '0'))
    return std::nullopt;
  std::int64_t value = 0;
  const auto end = input.data() + input.size();
  const auto result = std::from_chars(input.data(), end, value);
  if (result.ec != std::errc{} || result.ptr != end) return std::nullopt;
  return value;
}

// Run only on the checked, compiler-generated test module, before selecting
// an output backend. Each replacement keeps the original instruction's debug
// state, instruction index and stack effect (zero operands to one i64).
inline void apply_test_clock(nil_module &module, std::int64_t milliseconds) {
  const auto literal = std::to_string(milliseconds);
  for (auto &fn : module.functions) {
    for (auto &instruction : fn.body) {
      const auto &args = instruction.args;
      if (instruction.opname == "TIME_NOW") {
        if (!args.empty())
          throw std::runtime_error("--test-clock-ms requires operand-free TIME_NOW");
      } else if (instruction.opname == "INTEROP_CALL" && args.size() >= 2) {
        const bool intrinsic = args[0] == "intrinsic" && args[1] == "time.now";
        const bool legacy = args[0] == "std_time" && args[1] == "now";
        if (!intrinsic && !legacy) continue;
        if (args.size() != 4 || args[2] != "0" || args[3] != "i64")
          throw std::runtime_error("--test-clock-ms requires a () -> i64 clock call in " + fn.name);

        // LLVM dispatches annotated wrappers before reading their body.
        // Check the original return type too: interop widens small scalars
        // to i64. Leave ordinary callers and unrelated annotations alone.
        const auto dispatch = [intrinsic](const std::string &annotation) {
          return intrinsic
              ? annotation == "@intrinsic(\"time.now\")" || annotation == "@intrinsic(time.now)"
              : annotation == "@interop(\"std_time\")" || annotation == "@interop(std_time)";
        };
        auto &annotations = fn.annotations;
        if (std::any_of(annotations.begin(), annotations.end(), dispatch)) {
          if (!fn.params.empty() || !fn.generic_params.empty() || fn.return_type != "i64")
            throw std::runtime_error("--test-clock-ms requires a () -> i64 clock declaration for " + fn.name);
          annotations.erase(std::remove_if(annotations.begin(), annotations.end(), dispatch),
                            annotations.end());
        }
      } else {
        continue;
      }
      instruction.opname = "PUSH_CONST";
      instruction.args = {literal};
    }
  }
}

} // namespace ny

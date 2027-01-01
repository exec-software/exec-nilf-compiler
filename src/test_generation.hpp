/*
 * Copyright (C) 2008 - 2026 Execute Software.  All rights reserved.
 * SPDX-License-Identifier: MIT
 * See the LICENSE file in the project root for license terms.
 */
#pragma once

#include "ast.hpp"
#include <charconv>
#include <cstdint>
#include <optional>
#include <vector>

namespace ny {

// All three frontends retain literal kinds. Parsing the rendered annotation
// instead would, for example, turn Matrix text "10" into an integer bound.
// An empty vector means an ordinary test. No value means malformed metadata.
inline std::optional<std::vector<std::int64_t>>
test_generation_bounds(const std::vector<ast_annotation> &annotations) {
  std::vector<std::int64_t> bounds;
  for (const auto &annotation : annotations) {
    if (!annotation.has_name("generate")) continue;
    if (!bounds.empty() || !annotation.typed_arguments ||
        annotation.typed_arguments->empty() || annotation.typed_arguments->size() > 8)
      return std::nullopt;
    for (const auto &argument : *annotation.typed_arguments) {
      if (argument.name || argument.kind != "integer") return std::nullopt;
      const auto &raw = argument.value;
      std::int64_t bound = 0;
      const auto *end = raw.data() + raw.size();
      const auto result = std::from_chars(raw.data(), end, bound);
      if (result.ec != std::errc{} || result.ptr != end || bound < 1 || bound > 2147483647)
        return std::nullopt;
      bounds.push_back(bound);
    }
  }
  return bounds;
}

} // namespace ny

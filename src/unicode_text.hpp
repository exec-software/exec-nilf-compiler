#pragma once

#include "unicode_text_data.hpp"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace nil::detail {

template <std::size_t N>
inline int unicode_property(const UnicodeSpan (&ranges)[N], std::uint32_t scalar) {
  const auto found = std::lower_bound(ranges, ranges + N, scalar,
      [](const auto &range, auto target) { return range.last < target; });
  return found != ranges + N && found->first <= scalar ? found->value : 0;
}

// The interpreter validates the complete UTF-8 input before these scans.
inline std::uint32_t unicode_scalar(std::string_view source, std::size_t &cursor) {
  const auto head = static_cast<unsigned char>(source[cursor++]);
  if (head < 0x80) return head;
  const unsigned width = head < 0xe0 ? 2 : head < 0xf0 ? 3 : 4;
  std::uint32_t scalar = head & ((1U << (7U - width)) - 1U);
  for (unsigned index = 1; index < width; ++index)
    scalar = (scalar << 6U) | (static_cast<unsigned char>(source[cursor++]) & 0x3fU);
  return scalar;
}

inline void append_unicode_scalar(std::string &target, std::uint32_t scalar) {
  if (scalar < 0x80) {
    target.push_back(static_cast<char>(scalar));
    return;
  }
  const unsigned width = scalar < 0x800 ? 2 : scalar < 0x10000 ? 3 : 4;
  const unsigned shift = (width - 1U) * 6U;
  const unsigned prefix = (0xffU << (8U - width)) & 0xffU;
  target.push_back(static_cast<char>(prefix | (scalar >> shift)));
  for (unsigned offset = shift; offset > 0;) {
    offset -= 6;
    target.push_back(static_cast<char>(0x80U | ((scalar >> offset) & 0x3fU)));
  }
}

inline int unicode_sigma_category(std::uint32_t scalar) {
  if (scalar < 0x80) {
    if ((scalar >= 'A' && scalar <= 'Z') || (scalar >= 'a' && scalar <= 'z')) return 1;
    return scalar == '\'' || scalar == '.' || scalar == ':' || scalar == '^' || scalar == '`' ? 2 : 0;
  }
  return unicode_property(unicode_sigma_categories, scalar);
}

inline bool next_significant_scalar_is_cased(std::string_view source, std::size_t cursor) {
  while (cursor < source.size()) {
    const auto category = unicode_sigma_category(unicode_scalar(source, cursor));
    if (category != 2) return category == 1;
  }
  return false;
}

inline std::string lowercase_unicode(std::string_view source) {
  std::string lowered;
  lowered.reserve(source.size());
  bool previous_cased = false;
  for (std::size_t cursor = 0; cursor < source.size();) {
    const auto scalar = unicode_scalar(source, cursor);
    if (scalar == 0x130) {
      lowered.append("i\xcc\x87");
    } else if (scalar == 0x3a3) {
      const auto final = previous_cased && !next_significant_scalar_is_cased(source, cursor);
      append_unicode_scalar(lowered, final ? 0x3c2 : 0x3c3);
    } else {
      const int delta = scalar < 0x80 ? (scalar >= 'A' && scalar <= 'Z' ? 32 : 0)
          : unicode_property(unicode_lowercase_deltas, scalar);
      append_unicode_scalar(lowered, static_cast<std::uint32_t>(static_cast<std::int32_t>(scalar) + delta));
    }
    const int category = unicode_sigma_category(scalar);
    if (category != 2) previous_cased = category == 1;
  }
  return lowered;
}

inline bool unicode_word_character(std::uint32_t scalar) {
  if (scalar < 0x80) return scalar == '_' || (scalar >= '0' && scalar <= '9') ||
      (scalar >= 'A' && scalar <= 'Z') || (scalar >= 'a' && scalar <= 'z');
  return unicode_property(unicode_word_characters, scalar) != 0;
}

inline std::vector<std::string> unicode_words(std::string_view source, std::size_t minimum_scalars) {
  std::vector<std::string> result;
  std::size_t begin = 0, count = 0;
  for (std::size_t cursor = 0; cursor < source.size();) {
    const auto start = cursor;
    if (unicode_word_character(unicode_scalar(source, cursor))) {
      if (count++ == 0) begin = start;
    } else {
      if (count >= minimum_scalars) result.emplace_back(source.substr(begin, start - begin));
      count = 0;
    }
  }
  if (count >= minimum_scalars) result.emplace_back(source.substr(begin));
  return result;
}

} // namespace nil::detail

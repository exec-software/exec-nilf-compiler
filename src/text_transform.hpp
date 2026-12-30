#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace nil::detail {

struct LiteralReplacement {
  std::string content;
  std::size_t matches = 0;
  bool exceeds_limit = false;
};

inline LiteralReplacement replace_literal(std::string_view source, std::string_view needle,
    std::string_view replacement, bool all, std::size_t limit) {
  LiteralReplacement result;
  if (needle.empty()) return result;
  for (auto offset = source.find(needle); offset != source.npos;
       offset = source.find(needle, offset + needle.size()))
    ++result.matches;
  const std::size_t count = all || result.matches == 0 ? result.matches : 1;
  const auto unchanged_bytes = source.size() - count * needle.size();
  if (unchanged_bytes > limit || (count != 0 && replacement.size() > (limit - unchanged_bytes) / count)) {
    result.exceeds_limit = true;
    return result;
  }
  result.content.reserve(unchanged_bytes + count * replacement.size());
  std::size_t cursor = 0;
  for (std::size_t i = 0; i < count; ++i) {
    const auto match = source.find(needle, cursor);
    result.content.append(source.substr(cursor, match - cursor));
    result.content.append(replacement);
    cursor = match + needle.size();
  }
  result.content.append(source.substr(cursor));
  return result;
}

// Language whitespace used in source text, including the Unicode spaces and
// byte-order mark recognized as separators by ECMAScript-style text clients.
inline bool text_whitespace(std::uint32_t codepoint) {
  return (codepoint >= 0x09 && codepoint <= 0x0d) || codepoint == 0x20 ||
      codepoint == 0xa0 || codepoint == 0x1680 || (codepoint >= 0x2000 && codepoint <= 0x200a) ||
      codepoint == 0x2028 || codepoint == 0x2029 || codepoint == 0x202f || codepoint == 0x205f ||
      codepoint == 0x3000 || codepoint == 0xfeff;
}

inline std::string fold_text_whitespace(std::string_view source, bool lower_ascii) {
  std::string folded;
  folded.reserve(source.size());
  bool in_space = false;
  for (std::size_t cursor = 0; cursor < source.size();) {
    const auto start = cursor;
    const auto head = static_cast<unsigned char>(source[cursor++]);
    std::uint32_t scalar = head;
    const std::size_t width = head < 0x80 ? 1 : head < 0xe0 ? 2 : head < 0xf0 ? 3 : 4;
    if (width > 1) {
      scalar &= (1U << (7U - width)) - 1U;
      for (std::size_t i = 1; i < width; ++i)
        scalar = (scalar << 6U) | (static_cast<unsigned char>(source[cursor++]) & 0x3fU);
    }
    if (text_whitespace(scalar)) {
      if (!in_space) folded.push_back(' ');
      in_space = true;
    } else {
      in_space = false;
      if (lower_ascii && scalar >= 'A' && scalar <= 'Z') folded.push_back(static_cast<char>(scalar + 'a' - 'A'));
      else folded.append(source.substr(start, width));
    }
  }
  return folded;
}

} // namespace nil::detail

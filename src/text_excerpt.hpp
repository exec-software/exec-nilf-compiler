#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace nil::detail {

inline constexpr std::int64_t maximum_excerpt_units = 262144;

inline bool append_excerpt_fragment(std::string &out, std::string_view fragment, std::int64_t &remaining) {
  std::size_t bytes = 0;
  while (bytes < fragment.size()) {
    const auto lead = static_cast<unsigned char>(fragment[bytes]);
    std::size_t width = lead < 0x80 ? 1 : lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : 4;
    if (width > fragment.size() - bytes) width = 1;
    const int units = width == 4 ? 2 : 1;
    if (units > remaining) break;
    remaining -= units;
    bytes += width;
  }
  out.append(fragment.substr(0, bytes));
  return bytes == fragment.size();
}

inline std::string text_excerpt(std::string_view input, std::int64_t first_line,
    std::int64_t last_line, std::int64_t limit) {
  std::string output;
  auto append = [&](std::string_view part) {
    return append_excerpt_fragment(output, part, limit);
  };
  constexpr std::string_view truncated = "\n… [truncated]";
  if (first_line == 0 && last_line == 0) {
    if (!append(input)) output += truncated;
    return output;
  }
  if (first_line == 0) first_line = 1;
  for (std::size_t position = 0, number = 1; position <= input.size(); ++number) {
    const auto line = static_cast<std::int64_t>(number);
    if (last_line > 0 && line > last_line) break;
    const auto newline = input.find('\n', position);
    if (line >= first_line) {
      const auto label = std::to_string(line) + '\t';
      if ((!output.empty() && !append("\n")) || !append(label) ||
          !append(input.substr(position, newline == input.npos ? input.npos : newline - position))) {
        output += truncated;
        break;
      }
    }
    if (newline == input.npos) break;
    position = newline + 1;
  }
  return output;
}

} // namespace nil::detail

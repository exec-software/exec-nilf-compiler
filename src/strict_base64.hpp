#pragma once

#include <cstddef>
#include <string_view>
#include <vector>

namespace nil::detail {

struct Base64DecodeResult {
  std::vector<char> bytes;
  const char *error = nullptr;
};

inline int base64_sextet(unsigned char octet) {
  if (octet >= 'A' && octet <= 'Z') return octet - 'A';
  if (octet >= 'a' && octet <= 'z') return octet - 'a' + 26;
  if (octet >= '0' && octet <= '9') return octet - '0' + 52;
  if (octet == '+') return 62;
  if (octet == '/') return 63;
  return -1;
}

inline Base64DecodeResult decode_base64(std::string_view encoded) {
  if (encoded.empty()) return {};
  if (encoded.size() % 4 != 0)
    return {{}, "Base64 length must be a multiple of four"};

  const auto padding = encoded.back() == '='
      ? (encoded[encoded.size() - 2] == '=' ? 2U : 1U)
      : 0U;
  Base64DecodeResult result;
  result.bytes.resize(encoded.size() / 4 * 3 - padding);

  std::size_t written = 0;
  for (std::size_t offset = 0; offset < encoded.size(); offset += 4) {
    const int first = base64_sextet(encoded[offset]);
    const int second = base64_sextet(encoded[offset + 1]);
    if (first < 0 || second < 0)
      return {{}, "Base64 contains an invalid character"};
    result.bytes[written++] = static_cast<char>(first << 2 | second >> 4);

    const auto third_octet = encoded[offset + 2];
    const auto fourth_octet = encoded[offset + 3];
    const bool last = offset + 4 == encoded.size();
    if (third_octet == '=') {
      if (fourth_octet != '=' || !last)
        return {{}, "Base64 padding is misplaced"};
      if ((second & 15) != 0)
        return {{}, "Base64 has non-canonical pad bits"};
      break;
    }
    const int third = base64_sextet(third_octet);
    if (third < 0)
      return {{}, "Base64 contains an invalid character"};
    result.bytes[written++] = static_cast<char>((second & 15) << 4 | third >> 2);
    if (fourth_octet == '=') {
      if (!last)
        return {{}, "Base64 padding is misplaced"};
      if ((third & 3) != 0)
        return {{}, "Base64 has non-canonical pad bits"};
      break;
    }
    const int fourth = base64_sextet(fourth_octet);
    if (fourth < 0)
      return {{}, "Base64 contains an invalid character"};
    result.bytes[written++] = static_cast<char>((third & 3) << 6 | fourth);
  }
  return result;
}

} // namespace nil::detail

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace ny::byte_xor {

constexpr std::size_t maximum_bytes = 32u * 1024u * 1024u;

inline const char *invalid_sizes(std::uint64_t data, std::uint64_t key,
                                 std::uint64_t prefix) noexcept {
  if (key == 0) return "key must contain at least one byte";
  if (key > maximum_bytes) return "key exceeds 32 MiB";
  if (prefix > maximum_bytes || data > maximum_bytes - prefix)
    return "output exceeds 32 MiB";
  return nullptr;
}

inline void apply(void *output, const void *data, std::size_t data_size,
                  const void *key, std::size_t key_size, const void *prefix,
                  std::size_t prefix_size) noexcept {
  if (prefix_size != 0) std::memcpy(output, prefix, prefix_size);
  if (data_size == 0) return;
  auto *masked = static_cast<unsigned char *>(output) + prefix_size;
  const auto *source = static_cast<const unsigned char *>(data);
  const auto *mask = static_cast<const unsigned char *>(key);
  std::size_t key_index = 0;
  for (std::size_t index = 0; index < data_size; ++index) {
    masked[index] = source[index] ^ mask[key_index];
    if (++key_index == key_size) key_index = 0;
  }
}

} // namespace ny::byte_xor

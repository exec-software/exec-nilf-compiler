#ifndef NY_COMPILER_ARRAY_WINDOW_HPP
#define NY_COMPILER_ARRAY_WINDOW_HPP

#include <cstdint>

namespace ny {

// A zero-length window may start at the end. Subtract only after validating
// the offset, so an overflowing sum cannot authorize any partial write.
inline bool valid_array_window(std::uint64_t length, std::int64_t offset,
                               std::int64_t count) noexcept {
  return offset >= 0 && count >= 0 &&
         static_cast<std::uint64_t>(offset) <= length &&
         static_cast<std::uint64_t>(count) <= length - static_cast<std::uint64_t>(offset);
}

} // namespace ny
#endif

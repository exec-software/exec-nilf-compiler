#ifndef NIL_SCALAR_TEXT_HPP
#define NIL_SCALAR_TEXT_HPP

#include "scalar_types.hpp"

#include <charconv>
#include <cmath>
#include <cstdint>
#include <limits>
#include <locale>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>

namespace ny {

inline std::string scalar_text_type(std::string_view type) {
  if (type == "int") return "i32";
  if (type == "String" || type == "string") return "text";
  return std::string(type);
}

inline bool supports_scalar_text(std::string_view type) {
  return type == "bool" || type == "i32" || type == "int" ||
         type == "i64" || unsigned_scalar_width(type) ||
         type == "f32" || type == "f64" ||
         type == "text" || type == "String" || type == "string";
}

// Explicit casts consume every byte. Parse as a finite double first,
// including when the target is f32, then round at the binary32 boundary.
inline std::optional<double> parse_finite_f64(const std::string &text) {
  if (text.empty())
    return std::nullopt;
  std::istringstream input(text);
  input.imbue(std::locale::classic());
  input >> std::noskipws;
  double value = 0.0;
  if (!(input >> value) || !input.eof() || !std::isfinite(value))
    return std::nullopt;
  return value;
}

// CAST retains the six-place decimal spelling used by ordinary conversions.
// Keep it separate from the shortest round-trip text used in interpolation.
inline std::string cast_text_f64(double value) {
  if (std::isnan(value)) return std::signbit(value) ? "-nan" : "nan";
  if (std::isinf(value)) return std::signbit(value) ? "-inf" : "inf";
  // Allow for the leading sign, max_exponent10 + 1 digits, point and fraction.
  char buffer[std::numeric_limits<double>::max_exponent10 + 9];
  const auto result = std::to_chars(buffer, buffer + sizeof(buffer), value,
                                    std::chars_format::fixed, 6);
  if (result.ec != std::errc{}) throw std::runtime_error("floating-point formatting failed");
  return std::string(buffer, result.ptr);
}

// Both execution engines use the same locale-independent, shortest round-trip
// representation. In particular, formatting preserves the sign of zero.
inline std::string scalar_text(std::int64_t value) {
  char buffer[32];
  const auto result = std::to_chars(buffer, buffer + sizeof(buffer), value);
  if (result.ec != std::errc{}) throw std::runtime_error("integer formatting failed");
  return std::string(buffer, result.ptr);
}

// Unsigned formatting.  The value is carried in an int64_t word, so a u64 at
// or above 2^63 arrives as a negative signed number; masking to the width and
// reinterpreting as uint64 recovers the intended magnitude.  width is 8, 16,
// 32 or 64.
inline std::string scalar_text_unsigned(std::int64_t value, unsigned width) {
  std::uint64_t bits = static_cast<std::uint64_t>(value);
  if (width < 64)
    bits &= (std::uint64_t(1) << width) - 1;
  char buffer[32];
  const auto result = std::to_chars(buffer, buffer + sizeof(buffer), bits);
  if (result.ec != std::errc{}) throw std::runtime_error("integer formatting failed");
  return std::string(buffer, result.ptr);
}

inline std::string scalar_text(double value) {
  if (std::isnan(value)) return "nan";
  if (std::isinf(value)) return std::signbit(value) ? "-inf" : "inf";
  char buffer[128];
  const auto result = std::to_chars(buffer, buffer + sizeof(buffer), value,
                                   std::chars_format::general);
  if (result.ec != std::errc{}) throw std::runtime_error("floating-point formatting failed");
  return std::string(buffer, result.ptr);
}

} // namespace ny
#endif

#include "vm.hpp"
#include "submission_profile.hpp"
#include "../../common/strict_json.hpp"
#include "concurrency_contract.hpp"
#include "owned_contract.hpp"
#include "parallel_support.hpp"
#include "pattern_engine.hpp"
#include "nildata.hpp"
#include "codegen.hpp"
#include "nil_import.hpp"
#include "builtin_call.hpp"
#include "image_bgr24.hpp"
#include "array_intrinsic.hpp"
#include "array_window.hpp"
#include "binary32.hpp"
#include "binding_reference.hpp"
#include "matrix_hag_bridge.hpp"
#include "nil_contract.hpp"
#include "dynamic_type.hpp"
#include "ui_intrinsic.hpp"
#include "game_intrinsic.hpp"
#include "ordinary_io_intrinsic.hpp"
#include "byte_xor.hpp"
#include "webview_intrinsic.hpp"
#include "display_intrinsic.hpp"
#include "numeric_literal.hpp"
#include "scalar_text.hpp"
#include "text_excerpt.hpp"
#include "text_transform.hpp"
#include "unicode_text.hpp"
#include "strict_base64.hpp"
#include "zlib_stream.hpp"
#include "integer_conversion.hpp"
#include "entropy_support.hpp"
#include "terminal_support.hpp"
#include "keyring_support.hpp"
#include "desktop_inhibit.hpp"
#include "process_support.hpp"
#include "net_interfaces.hpp"
#include "net_idna.hpp"
#include "net_resolve.hpp"
#include "net_local.hpp"
#include "net_support.hpp"
#ifdef NIL_ENABLE_OPENSSL_TLS
#include "net_tls.hpp"
#include <openssl/crypto.h>
#include <openssl/evp.h>
#endif
#include "secure_file_io.hpp"
#include "rooted_text_search.hpp"
#include "qr_png.hpp"
#include "../../common/strict_json.hpp"
#include "secure_workspace_mutation.hpp"
#include "../../common/content_digest.hpp"
#include "time_support.hpp"
#include "file_time_support.hpp"
#include "../../common/windows_environment.hpp"
#include "../../common/content_digest.hpp"
#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem> // Added by instruction
#include <fstream>
#include <iomanip>
#include <string_view>
#include <iostream>
#include <limits>
#include <locale>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <type_traits>
#ifndef _WIN32
#include <pwd.h>
#include <unistd.h>
#include <sys/wait.h>
#include <spawn.h>
#include <poll.h>
#include <signal.h>
#else
#include <io.h>
#define ssize_t SSIZE_T
#endif
#include <unordered_map>
#include <unordered_set>

#ifndef _WIN32
extern char **environ;
#endif

#ifdef _WIN32
// <windows.h> defines min/max as macros, which breaks
// std::numeric_limits<...>::max() and std::min/std::max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "../../nilbuild/process.hpp" // UTF-16 argv quoting for foreground processes
#else
#include <dlfcn.h>
#endif

#ifdef NY_HAS_POSTGRESQL
#include <libpq-fe.h>
#endif

namespace ny {

namespace {

constexpr std::uint64_t max_intrinsic_file_bytes = 512ULL * 1024ULL * 1024ULL;
constexpr std::size_t max_environment_entries = 4096;
constexpr std::size_t max_environment_entry_bytes = 1024 * 1024;
constexpr std::size_t max_environment_total_bytes = 8 * 1024 * 1024;
constexpr std::uint64_t heap_allocation_guard_bytes = 8;

// Public path operations accept either separator on every host. Do not use
// this for ordinary file opens: a backslash can be a literal POSIX filename.
std::filesystem::path portable_path(std::string value) {
  std::replace(value.begin(), value.end(), '\\', '/');
  return std::filesystem::path(value);
}

bool is_byte_heap_type(const std::string &type_name) {
  return type_name == "bytes" || type_name == "u8";
}

bool is_array_storage_type(const std::string &type_name) {
  return (type_name.rfind("array<", 0) == 0 && type_name.back() == '>') ||
         (type_name.size() >= 2 &&
          type_name.compare(type_name.size() - 2, 2, "[]") == 0);
}

std::uint64_t heap_element_stride(const std::string &type_name) {
  if (type_name == "bytes" || type_name == "u8" || type_name == "bool")
    return 1;
  if (type_name == "i32")
    return 4;
  if (type_name == "i64")
    return 8;
  return 8;
}

void account_heap_allocation(std::uint64_t &total, std::uint64_t bytes) {
  const auto observable_limit =
      static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
  const auto increment = std::min(bytes, observable_limit);
  if (total > observable_limit - increment)
    total = observable_limit;
  else
    total += increment;
}

using detail::IntegerParseResult;
using detail::parse_signed_integer;

std::string format_signed_integer(std::int64_t value, int base,
                                  bool uppercase) {
  static constexpr char lower_digits[] = "0123456789abcdefghijklmnopqrstuvwxyz";
  static constexpr char upper_digits[] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ";
  const char *digits = uppercase ? upper_digits : lower_digits;
  const bool negative = value < 0;
  std::uint64_t magnitude = negative
                                ? static_cast<std::uint64_t>(-(value + 1)) + 1U
                                : static_cast<std::uint64_t>(value);
  std::string result;
  do {
    result.push_back(digits[magnitude % static_cast<std::uint64_t>(base)]);
    magnitude /= static_cast<std::uint64_t>(base);
  } while (magnitude != 0);
  if (negative)
    result.push_back('-');
  std::reverse(result.begin(), result.end());
  return result;
}

std::optional<double> parse_finite_f64(const std::string &text) {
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

std::optional<bool> parse_bool_text(const std::string &text) {
  std::string normalized;
  normalized.reserve(text.size());
  for (const unsigned char byte : text)
    normalized.push_back(static_cast<char>(std::tolower(byte)));
  if (normalized == "true" || normalized == "1" || normalized == "yes" ||
      normalized == "on")
    return true;
  if (normalized == "false" || normalized == "0" || normalized == "no" ||
      normalized == "off")
    return false;
  return std::nullopt;
}

std::optional<std::int32_t> decode_single_utf8_scalar(const std::string &text) {
  if (text.empty() || text.size() > 4)
    return std::nullopt;
  const auto byte = [&](std::size_t index) {
    return static_cast<unsigned char>(text[index]);
  };
  const unsigned char first = byte(0);
  std::size_t length = 0;
  std::uint32_t value = 0;
  std::uint32_t minimum = 0;
  if (first <= 0x7f) {
    length = 1;
    value = first;
  } else if ((first & 0xe0U) == 0xc0U) {
    length = 2;
    value = first & 0x1fU;
    minimum = 0x80;
  } else if ((first & 0xf0U) == 0xe0U) {
    length = 3;
    value = first & 0x0fU;
    minimum = 0x800;
  } else if ((first & 0xf8U) == 0xf0U) {
    length = 4;
    value = first & 0x07U;
    minimum = 0x10000;
  } else {
    return std::nullopt;
  }
  if (text.size() != length)
    return std::nullopt;
  for (std::size_t index = 1; index < length; ++index) {
    const unsigned char continuation = byte(index);
    if ((continuation & 0xc0U) != 0x80U)
      return std::nullopt;
    value = (value << 6U) | (continuation & 0x3fU);
  }
  if (value < minimum || value > 0x10ffffU ||
      (value >= 0xd800U && value <= 0xdfffU))
    return std::nullopt;
  return static_cast<std::int32_t>(value);
}

std::optional<std::string> encode_utf8_scalar(std::int64_t value) {
  if (value < 0 || value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff))
    return std::nullopt;
  std::string result;
  if (value <= 0x7f) {
    result.push_back(static_cast<char>(value));
  } else if (value <= 0x7ff) {
    result.push_back(static_cast<char>(0xc0 | (value >> 6)));
    result.push_back(static_cast<char>(0x80 | (value & 0x3f)));
  } else if (value <= 0xffff) {
    result.push_back(static_cast<char>(0xe0 | (value >> 12)));
    result.push_back(static_cast<char>(0x80 | ((value >> 6) & 0x3f)));
    result.push_back(static_cast<char>(0x80 | (value & 0x3f)));
  } else {
    result.push_back(static_cast<char>(0xf0 | (value >> 18)));
    result.push_back(static_cast<char>(0x80 | ((value >> 12) & 0x3f)));
    result.push_back(static_cast<char>(0x80 | ((value >> 6) & 0x3f)));
    result.push_back(static_cast<char>(0x80 | (value & 0x3f)));
  }
  return result;
}

bool valid_environment_name(const std::string &name) {
  return !name.empty() && name.size() <= 32767 &&
         name.find('=') == std::string::npos &&
         name.find('\0') == std::string::npos;
}
} // namespace

// Free function implementation for invoking a NyForeignFunc. Defined here to
// avoid circular dependencies in the header (Value depends on NyForeignFunc
// and vice-versa).
Value callNyForeignFunc(const ny::NyForeignFunc &ff, const std::vector<Value> &args, VM *vm) {
  if (!ff.fn_ptr) {
    throw std::runtime_error("NyForeignFunc: null function pointer");
  }
  using BridgeFn = Value(*)(const std::vector<Value>&, VM*);
  BridgeFn bridge = reinterpret_cast<BridgeFn>(ff.fn_ptr);
  try {
    return bridge(args, vm);
  } catch (const std::exception &e) {
    std::cerr << "[NyForeignFunc] call exception: " << e.what() << std::endl;
    throw;
  } catch (...) {
    std::cerr << "[NyForeignFunc] call unknown exception" << std::endl;
    throw;
  }
}

// Helper: convert ArrayValue element (narrow variant without NyForeignFunc) to Value
using ArrayElem = std::variant<std::string, int64_t, double, StructValue, ArrayValue, EnumValue, ArrayHandle, BoxedValue>;
static inline Value array_elem_to_value(const ArrayElem &e) {
  return std::visit([](auto &&v) -> Value { return v; }, e);
}
static bool numeric_value(const Value &value, double &result) {
  if (const auto *integer = std::get_if<int64_t>(&value)) {
    result = static_cast<double>(*integer);
    return true;
  }
  if (const auto *floating = std::get_if<double>(&value)) {
    result = *floating;
    return true;
  }
  return false;
}

// Interpret unsigned bits without an overflowing signed operation or an
// implementation-defined unsigned-to-signed conversion.
static std::int64_t scalar_integer_bits(std::uint64_t bits, unsigned width,
                                        bool is_unsigned) {
  if (width < 64)
    bits &= (std::uint64_t(1) << width) - 1;
  if (is_unsigned && width < 64)
    return static_cast<std::int64_t>(bits);
  if (width == 64)
    return bits <= std::uint64_t(INT64_MAX)
        ? static_cast<std::int64_t>(bits)
        : -1 - static_cast<std::int64_t>(~bits);
  const auto value = static_cast<std::int64_t>(bits);
  return bits & (std::uint64_t(1) << (width - 1))
      ? value - (std::int64_t(1) << width) : value;
}

static Value scalar_arithmetic(const Instruction &instruction,
                               const Value &left, const Value &right) {
  const auto op = instruction.op;
  const bool unary = op == Opcode::NEG;
  const bool bitwise = op == Opcode::BIT_AND || op == Opcode::BIT_OR ||
      op == Opcode::BIT_XOR || op == Opcode::SHL || op == Opcode::SHR;
  if (instruction.args.size() > 1)
    throw std::runtime_error("Arithmetic requires at most one scalar type operand");
  std::string type = instruction.args.empty() ? "" : instruction.args.front();
  if (type.empty() && instruction.args.empty())
    type = std::holds_alternative<double>(left) ||
               (!unary && std::holds_alternative<double>(right)) ? "f64" : "i64";
  if (type != "i32" && type != "i64" && type != "u8" &&
      type != "u16" && type != "u32" && type != "u64" &&
      !((type == "f64" || type == "f32") && !bitwise))
    throw std::runtime_error("Unsupported scalar arithmetic type '" + type + "'");
  if (type == "f64" || type == "f32") {
    const auto operand = [&](const Value &value, double &result) {
      if (type != "f32") return numeric_value(value, result);
      if (const auto *integer = std::get_if<int64_t>(&value)) {
        result = binary32_round_i64(*integer);
        return true;
      }
      if (const auto *floating = std::get_if<double>(&value)) {
        result = binary32_round(*floating);
        return true;
      }
      return false;
    };
    double a = 0.0, b = 0.0;
    if (!operand(left, a) || (!unary && !operand(right, b)))
      throw std::runtime_error("Arithmetic operands must be numeric scalars");
    if ((op == Opcode::DIV || op == Opcode::MOD) && b == 0.0)
      throw std::runtime_error(op == Opcode::DIV ? "Division by zero" : "Modulo by zero");
    double result = 0.0;
    switch (op) {
    case Opcode::ADD: result = a + b; break;
    case Opcode::SUB: result = a - b; break;
    case Opcode::MUL: result = a * b; break;
    case Opcode::DIV: result = a / b; break;
    case Opcode::MOD: result = std::fmod(a, b); break;
    case Opcode::NEG: result = -a; break;
    default: throw std::runtime_error("Invalid floating arithmetic operation");
    }
    return type == "f32" ? binary32_round(result) : result;
  }
  if (!std::holds_alternative<int64_t>(left) ||
      (!unary && !std::holds_alternative<int64_t>(right)))
    throw std::runtime_error("Integer arithmetic operands must be integers");
  const unsigned width = type == "i32" ? 32 : type == "u8" ? 8 :
                         type == "u16" ? 16 : type == "u32" ? 32 : 64;
  const bool is_unsigned = type == "u8" || type == "u16" ||
                           type == "u32" || type == "u64";
  const auto a = scalar_integer_bits(std::uint64_t(std::get<int64_t>(left)),
                                     width, is_unsigned);
  const auto raw_b = unary ? int64_t(0) : std::get<int64_t>(right);
  const auto b = scalar_integer_bits(std::uint64_t(raw_b), width, is_unsigned);
  const auto ua = std::uint64_t(a), ub = std::uint64_t(b);
  std::uint64_t result = 0;
  switch (op) {
  case Opcode::ADD: result = ua + ub; break;
  case Opcode::SUB: result = ua - ub; break;
  case Opcode::MUL: result = ua * ub; break;
  case Opcode::NEG: result = std::uint64_t(0) - ua; break;
  case Opcode::BIT_AND: result = ua & ub; break;
  case Opcode::BIT_OR: result = ua | ub; break;
  case Opcode::BIT_XOR: result = ua ^ ub; break;
  case Opcode::DIV:
  case Opcode::MOD: {
    if (b == 0)
      throw std::runtime_error(op == Opcode::DIV ? "Division by zero" : "Modulo by zero");
    const auto minimum = width == 64 ? std::numeric_limits<int64_t>::min()
                                    : -(int64_t(1) << (width - 1));
    if (!is_unsigned && a == minimum && b == -1)
      throw std::runtime_error(op == Opcode::DIV ? "Integer division overflow"
                                                : "Integer modulo overflow");
    if (is_unsigned)
      result = op == Opcode::DIV ? ua / ub : ua % ub;
    else
      result = std::uint64_t(op == Opcode::DIV ? a / b : a % b);
    break;
  }
  case Opcode::SHL:
  case Opcode::SHR: {
    // Validate the full count before narrowing it to the left operand width.
    if (raw_b < 0 || std::uint64_t(raw_b) >= width)
      throw std::runtime_error("Shift count out of range");
    const auto count = static_cast<unsigned>(raw_b);
    if (op == Opcode::SHL) result = ua << count;
    else {
      result = ua >> count;
      if (!is_unsigned && a < 0 && count != 0)
        result |= ~std::uint64_t(0) << (64 - count);
    }
    break;
  }
  default: throw std::runtime_error("Invalid integer arithmetic operation");
  }
  return scalar_integer_bits(result, width, is_unsigned);
}

static void validate_builtin_call_arity(const std::string &name,
                                        int argument_count) {
  const auto arity = builtin_call_arity(name);
  if (!arity ||
      (argument_count >= 0 &&
       static_cast<std::size_t>(argument_count) >= arity->minimum &&
       static_cast<std::size_t>(argument_count) <= arity->maximum)) {
    return;
  }

  std::string expectation;
  if (arity->minimum == arity->maximum) {
    expectation = std::to_string(arity->minimum) + " argument";
    if (arity->minimum != 1)
      expectation += "s";
  } else {
    expectation = std::to_string(arity->minimum) + " to " +
                  std::to_string(arity->maximum) + " arguments";
  }
  throw std::runtime_error("CALL: builtin '" + name + "' expects " +
                           expectation + ", got " +
                           std::to_string(argument_count));
}

static std::string canonical_variant_name(std::string name) {
  // The parser accepts both Enum.Variant and Enum::Variant. NIL uses one
  // spelling so construction and matching remain representation-independent.
  for (std::size_t dot = name.find('.'); dot != std::string::npos;
       dot = name.find('.', dot + 2)) {
    name.replace(dot, 1, "::");
  }

  const auto variant_separator = name.rfind("::");
  if (variant_separator == std::string::npos)
    return name;
  const auto enum_separator =
      variant_separator == 0
          ? std::string::npos
          : name.rfind("::", variant_separator - 1);
  const std::size_t enum_start =
      enum_separator == std::string::npos ? 0 : enum_separator + 2;

  std::string enum_name =
      name.substr(enum_start, variant_separator - enum_start);
  std::string variant_name = name.substr(variant_separator + 2);
  std::transform(enum_name.begin(), enum_name.end(), enum_name.begin(),
                 [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
  std::transform(variant_name.begin(), variant_name.end(), variant_name.begin(),
                 [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });

  std::string canonical_enum;
  std::string canonical_variant;
  if (enum_name == "option") {
    canonical_enum = "Option";
    if (variant_name == "some")
      canonical_variant = "Some";
    else if (variant_name == "none")
      canonical_variant = "None";
  } else if (enum_name == "result") {
    canonical_enum = "Result";
    if (variant_name == "ok")
      canonical_variant = "Ok";
    else if (variant_name == "error" || variant_name == "err")
      canonical_variant = "Error";
  }

  if (canonical_variant.empty())
    return name;
  name.replace(enum_start, variant_separator - enum_start, canonical_enum);
  const auto new_variant_separator = name.rfind("::");
  name.replace(new_variant_separator + 2, std::string::npos,
               canonical_variant);
  return name;
}

// FFI Infrastructure
namespace ffi {

// DLL/shared library handle cache
static std::unordered_map<std::string, void *> dll_cache;

// Function pointer cache: "lib::func" -> pointer
static std::unordered_map<std::string, void *> func_cache;

// Hot-reload tracking
struct HotDllInfo {
  std::string source_path;
  std::string current_shadow;
  std::filesystem::file_time_type source_mtime;
  int shadow_idx{0};
};
static std::unordered_map<std::string, HotDllInfo> hot_dll_info;
static std::chrono::steady_clock::time_point last_hot_check{};
static bool hot_check_initialized = false;

static std::string make_shadow_path(const std::string &source, int idx) {
  namespace fs = std::filesystem;
  fs::path p(source);
  return (p.parent_path() / (p.stem().string() + ".hot" + std::to_string(idx) + p.extension().string())).string();
}

static void *load_with_shadow(const std::string &name, const std::string &source_path) {
  namespace fs = std::filesystem;
  std::string shadow = make_shadow_path(source_path, 0);
  std::error_code ec;
  fs::copy_file(source_path, shadow, fs::copy_options::overwrite_existing, ec);
  if (ec) {
    // Shadow copy failed — load directly (no hot-reload for this lib)
    std::cerr << "[FFI] Shadow copy failed (" << ec.message() << "), loading directly\n";
#ifdef _WIN32
    void *h = LoadLibraryA(source_path.c_str());
#else
    void *h = dlopen(source_path.c_str(), RTLD_LAZY);
#endif
    return h;
  }
#ifdef _WIN32
  void *handle = LoadLibraryA(shadow.c_str());
#else
  void *handle = dlopen(shadow.c_str(), RTLD_LAZY);
#endif
  if (handle) {
    hot_dll_info[name] = {source_path, shadow, fs::last_write_time(source_path), 0};
  }
  return handle;
}

// Forward-declare so maybe_hot_reload_all can call it
void *get_function(const std::string &lib_name, const std::string &fn_name);

static void maybe_hot_reload_all() {
  namespace fs = std::filesystem;
  if (!hot_check_initialized) {
    last_hot_check = std::chrono::steady_clock::now();
    hot_check_initialized = true;
    return;
  }
  auto now = std::chrono::steady_clock::now();
  if (now - last_hot_check < std::chrono::seconds(2)) return;
  last_hot_check = now;

  for (auto &[name, info] : hot_dll_info) {
    std::error_code ec;
    if (!fs::exists(info.source_path, ec)) continue;
    auto current_mtime = fs::last_write_time(info.source_path, ec);
    if (ec || current_mtime <= info.source_mtime) continue;

    int new_idx = 1 - info.shadow_idx;
    std::string new_shadow = make_shadow_path(info.source_path, new_idx);
    fs::copy_file(info.source_path, new_shadow, fs::copy_options::overwrite_existing, ec);
    if (ec) { std::cerr << "[HotReload] Copy failed: " << ec.message() << "\n"; continue; }

#ifdef _WIN32
    void *new_handle = LoadLibraryA(new_shadow.c_str());
#else
    void *new_handle = dlopen(new_shadow.c_str(), RTLD_LAZY);
#endif
    if (!new_handle) { std::cerr << "[HotReload] Load failed: " << new_shadow << "\n"; continue; }

    // Evict function cache entries for this lib
    std::string prefix = name + "::";
    for (auto fit = func_cache.begin(); fit != func_cache.end();) {
      if (fit->first.compare(0, prefix.size(), prefix) == 0) fit = func_cache.erase(fit);
      else ++fit;
    }

    // Free old shadow
    void *old_handle = dll_cache[name];
#ifdef _WIN32
    if (old_handle) FreeLibrary((HMODULE)old_handle);
#else
    if (old_handle) dlclose(old_handle);
#endif

    dll_cache[name] = new_handle;
    info.current_shadow = new_shadow;
    info.source_mtime = current_mtime;
    info.shadow_idx = new_idx;
    std::cerr << "[HotReload] Reloaded " << name << "\n";

  }
}

// Load a library (with .dll extension on Windows), shadow-copied for hot-reload
void *load_library(const std::string &name) {
  auto it = dll_cache.find(name);
  if (it != dll_cache.end())
    return it->second;

  std::string lib_path = name;
#ifdef _WIN32
  lib_path += ".dll";
#else
  lib_path = "lib" + name + ".so";
#endif

  void *handle = nullptr;

#ifdef _WIN32
  // Load once to discover the real on-disk path via GetModuleFileNameA
  HMODULE probe = LoadLibraryA(lib_path.c_str());
  if (!probe) {
    std::cerr << "[FFI] Failed to load library: " << lib_path << std::endl;
    return nullptr;
  }
  char real_buf[MAX_PATH];
  GetModuleFileNameA(probe, real_buf, MAX_PATH);
  std::string source_path = real_buf;
  FreeLibrary(probe);

  // Shadow-copy so the original file is never locked by us
  handle = load_with_shadow(name, source_path);
  if (!handle) {
    // Shadow failed; fall back to direct load (no hot-reload)
    handle = LoadLibraryA(source_path.c_str());
  }
#else
  void *probe = dlopen(lib_path.c_str(), RTLD_LAZY);
  if (!probe) {
    std::cerr << "[FFI] Failed to load library: " << lib_path << std::endl;
    return nullptr;
  }
  // On Linux dlinfo could give us the path; skip shadow for now
  handle = probe;
#endif

  if (!handle) {
    std::cerr << "[FFI] Failed to load library: " << lib_path << std::endl;
    return nullptr;
  }

  std::cerr << "[FFI] Loaded library: " << lib_path << std::endl;
  dll_cache[name] = handle;
  return handle;
}

// Get function pointer from library
void *get_function(const std::string &lib_name, const std::string &fn_name) {
  std::string key = lib_name + "::" + fn_name;
  auto it = func_cache.find(key);
  if (it != func_cache.end())
    return it->second;

  void *lib = load_library(lib_name);
  if (!lib)
    return nullptr;

#ifdef _WIN32
  void *fn = (void *)GetProcAddress((HMODULE)(dll_cache[lib_name]), fn_name.c_str());
#else
  void *fn = dlsym(dll_cache[lib_name], fn_name.c_str());
#endif

  if (!fn) {
    std::cerr << "[FFI] Function not found: " << fn_name << " in " << lib_name
              << std::endl;
    return nullptr;
  }

  func_cache[key] = fn;
  return fn;
}

} // namespace ffi

// --- FFI Dispatch Helpers ---
// Generic bit cast for same-size types (double, int64_t)
template <typename T> T bit_cast_from_i64(int64_t bits) {
  T val;
  std::memcpy(&val, &bits, sizeof(T));
  return val;
}

// Specialization for float - extract from lower 32 bits
template <> inline float bit_cast_from_i64<float>(int64_t bits) {
  float val;
  int32_t lower_bits = static_cast<int32_t>(bits);
  std::memcpy(&val, &lower_bits, sizeof(float));
  return val;
}

// Helper to pack a float into an int64_t (in the lower 32 bits)
inline int64_t pack_float_bits(float f) {
  int32_t bits;
  std::memcpy(&bits, &f, sizeof(float));
  return static_cast<int64_t>(bits);
}

// Helper to pack a double into an int64_t
inline int64_t pack_double_bits(double d) {
  int64_t bits;
  std::memcpy(&bits, &d, sizeof(double));
  return bits;
}

template <int Mask>
int64_t invoke_native(void *fn_ptr, const std::vector<int64_t> &args) {
  using T0 = std::conditional_t<((Mask & 1) != 0), double, int64_t>;
  using T1 = std::conditional_t<((Mask & 2) != 0), double, int64_t>;
  using T2 = std::conditional_t<((Mask & 4) != 0), double, int64_t>;
  using T3 = std::conditional_t<((Mask & 8) != 0), double, int64_t>;

  using Fn = int64_t (*)(T0, T1, T2, T3, int64_t, int64_t, int64_t, int64_t,
                         int64_t, int64_t, int64_t, int64_t);
  auto fn = reinterpret_cast<Fn>(fn_ptr);

  return fn(bit_cast_from_i64<T0>(args[0]), bit_cast_from_i64<T1>(args[1]),
            bit_cast_from_i64<T2>(args[2]), bit_cast_from_i64<T3>(args[3]),
            args[4], args[5], args[6], args[7], args[8], args[9], args[10],
            args[11]);
}
// ----------------------------

namespace {
[[noreturn]] void pure_budget(const std::string &message) {
  throw pure_execution_error(pure_execution_error::kind::budget,
                             "pure execution budget: " + message);
}
[[noreturn]] void pure_invalid(const std::string &message) {
  throw std::runtime_error("pure execution: " + message);
}
const char *pure_operation(Opcode opcode) {
#define PURE_OP(name) case Opcode::name: return #name
  switch (opcode) {
  PURE_OP(PUSH_CONST); PURE_OP(PUSH_CONST_STR); PURE_OP(LOAD_LOCAL);
  PURE_OP(STORE_LOCAL); PURE_OP(POP); PURE_OP(RET); PURE_OP(LABEL);
  PURE_OP(JMP); PURE_OP(JMP_IF); PURE_OP(JMP_IF_NOT);
  PURE_OP(CMP_EQ); PURE_OP(CMP_NE); PURE_OP(CMP_LT); PURE_OP(CMP_LE);
  PURE_OP(CMP_GT); PURE_OP(CMP_GE); PURE_OP(NOT); PURE_OP(ADD);
  PURE_OP(SUB); PURE_OP(MUL); PURE_OP(DIV); PURE_OP(MOD); PURE_OP(NEG);
  PURE_OP(BIT_AND); PURE_OP(BIT_OR); PURE_OP(BIT_XOR); PURE_OP(SHL);
  PURE_OP(SHR); PURE_OP(NEW_STRUCT); PURE_OP(GET_FIELD); PURE_OP(SET_FIELD);
  PURE_OP(NEW_ARRAY_LITERAL); PURE_OP(GET_INDEX); PURE_OP(STR_CONCAT);
  PURE_OP(TO_STRING); PURE_OP(CAST);
  default: pure_invalid("forbidden opcode");
  }
#undef PURE_OP
}
void pure_cancel(const pure_execution_limits &limits) {
  if (limits.cancelled && limits.cancelled())
    throw pure_execution_error(pure_execution_error::kind::cancelled,
                               "pure execution cancelled");
}
} // namespace

void VM::configurePureExecution(pure_execution_limits limits) {
  if (!program_.empty() || memory_profile_started_ || pure_limits_)
    pure_invalid("configure limits on a fresh VM before loading a program");
  if (!limits.max_instructions || !limits.max_work_bytes || !limits.max_text_bytes ||
      !limits.max_snapshot_nodes || !limits.max_snapshot_depth || !limits.max_snapshot_bytes)
    throw std::invalid_argument("pure execution limits must be positive");
  // Hosts may lower or moderately raise limits, but cannot accidentally remove
  // structural recursion/size guards or overflow the accounting arithmetic.
  if (limits.max_instructions > 1024 * 1024 ||
      limits.max_work_bytes > 1024ULL * 1024 * 1024 ||
      limits.max_text_bytes > 16 * 1024 * 1024 ||
      limits.max_snapshot_nodes > 65536 || limits.max_snapshot_depth > 64 ||
      limits.max_snapshot_bytes > 16 * 1024 * 1024)
    throw std::invalid_argument("pure execution limits exceed supported maximums");
  pure_limits_ = std::move(limits);
  memory_profile_allowed_ = false;
  memory_mode_ = MemoryMode::UNSAFE_MANUAL;
  trap_process_exit_ = true;
}

void VM::validatePureProgram(const std::vector<Instruction> &program,
    const std::unordered_map<std::string, Value> &constants) const {
  if (program.size() < 4 || program.size() > 4099)
    pure_invalid("expected one bounded synthetic function");
  const auto &skip = program.front(), &entry = program[1], &end = program.back();
  if (skip.op != Opcode::JMP || skip.args.size() != 1 ||
      entry.op != Opcode::LABEL || !entry.is_function_entry || entry.is_function_end ||
      entry.args != std::vector<std::string>{"__nil_submission"} ||
      entry.function_param_count || !entry.function_parameter_types.empty() ||
      !entry.function_annotations.empty() || end.op != Opcode::LABEL ||
      !end.is_function_end || end.is_function_entry || end.args != skip.args ||
      skip.is_function_entry || skip.is_function_end)
    pure_invalid("invalid synthetic function boundaries");
  nil_module module;
  if (skip.module_metadata) module = *skip.module_metadata;
  module.module_name = "root"; // Flattened VM metadata omits the module header.
  module.functions.clear();
  module.string_constants.clear();
  nil_function function;
  function.name = entry.args.front();
  function.return_type = entry.function_return_type;
  for (std::size_t i = 2; i + 1 < program.size(); ++i) {
    const auto &instruction = program[i];
    if (instruction.is_function_entry || instruction.is_function_end ||
        instruction.function_param_count || !instruction.function_return_type.empty() ||
        !instruction.function_parameter_types.empty() || !instruction.function_annotations.empty() ||
        instruction.module_metadata)
      pure_invalid("unexpected function or module metadata");
    nil_instruction copied;
    copied.opname = pure_operation(instruction.op);
    copied.args = instruction.args;
    copied.debug_line = instruction.line;
    copied.source_file = instruction.source_file;
    copied.debug_locals = instruction.debug_locals;
    function.body.push_back(std::move(copied));
  }
  module.functions.push_back(std::move(function));
  for (const auto &[name, value] : constants) {
    const auto *text = std::get_if<std::string>(&value);
    if (!text) pure_invalid("only text constants are admitted");
    if (text->size() > pure_limits_->max_text_bytes) pure_budget("text limit exceeded");
    module.string_constants.emplace_back(name, *text);
  }
  validate_nil_submission_profile(module);
}

void VM::chargePureWork(std::size_t bytes) {
  if (bytes > pure_limits_->max_work_bytes - pure_work_bytes_)
    pure_budget("work byte limit exceeded");
  pure_work_bytes_ += bytes;
}

void VM::chargePureValue(const Value &value, unsigned depth, std::size_t &nodes) {
  // Charge before descending or copying. Repeated aliases deliberately count
  // repeatedly: their later materialization must fit the same logical budget.
  if (depth > pure_limits_->max_snapshot_depth ||
      ++nodes > pure_limits_->max_snapshot_nodes)
    pure_budget("value shape limit exceeded");
  chargePureWork(8 * sizeof(Value));
  const auto copy_cost = [&](const std::string &text) {
    if (text.size() > pure_limits_->max_work_bytes / 8) pure_budget("work byte limit exceeded");
    chargePureWork(8 * text.size());
  };
  const auto text_cost = [&](const std::string &text) {
    if (text.size() > pure_limits_->max_text_bytes) pure_budget("text limit exceeded");
    copy_cost(text);
  };
  if (const auto *text = std::get_if<std::string>(&value)) text_cost(*text);
  else if (const auto *tuple = std::get_if<StructValue>(&value)) {
    if (!tuple->data || !tuple->static_class_view.empty() ||
        tuple->type_name.rfind("tuple<", 0) != 0 || !tuple->enum_fields().empty())
      pure_invalid("unsupported aggregate value");
    copy_cost(tuple->type_name);
    const auto &data = *tuple->data;
    for (const auto &[name, scalar] : data.fields) { (void)scalar; copy_cost(name); chargePureWork(64); }
    for (const auto &[name, scalar] : data.double_fields) { (void)scalar; copy_cost(name); chargePureWork(64); }
    for (const auto &[name, text] : data.string_fields) { copy_cost(name); text_cost(text); }
    for (const auto &[name, nested] : data.struct_fields) {
      copy_cost(name);
      if (!nested) pure_invalid("null tuple field");
      chargePureValue(*nested, depth + 1, nodes);
    }
    for (const auto &[name, array] : data.array_fields) {
      copy_cost(name); chargePureValue(array, depth + 1, nodes);
    }
  } else if (const auto *array = std::get_if<ArrayHandle>(&value)) {
    const auto found = heap_.find(array->address);
    if (found == heap_.end() || found->second.type_name != "array")
      pure_invalid("invalid array handle");
    copy_cost(found->second.element_type);
    for (const auto &element : found->second.data)
      chargePureValue(element, depth + 1, nodes);
  } else if (!std::holds_alternative<int64_t>(value) && !std::holds_alternative<double>(value))
    pure_invalid("unsupported runtime value");
}

void VM::preflightPureInstruction(const Instruction &instruction) {
  (void)pure_operation(instruction.op); // Defense in depth after whole-artifact admission.
  pure_cancel(*pure_limits_);
  if (pure_instructions_ == pure_limits_->max_instructions)
    pure_budget("instruction limit exceeded");
  // Reserve fixed instruction/container overhead and charge all dynamic work
  // before the ordinary interpreter can copy values or allocate a result.
  chargePureWork(256);
  std::size_t nodes = 0;
  const auto operand = [&](std::size_t from_top) -> const Value & {
    requireStackValues(from_top + 1, "pure preflight");
    return stack_[stack_.size() - 1 - from_top];
  };
  const auto charge = [&](const Value &value) { chargePureValue(value, 0, nodes); };
  for (const auto &arg : instruction.args) chargePureWork(8 * arg.size());
  switch (instruction.op) {
  case Opcode::PUSH_CONST_STR: charge(constants_.at(instruction.args.at(0))); break;
  case Opcode::LOAD_LOCAL: {
    if (call_stack_.empty()) pure_invalid("local load without frame");
    const auto found = call_stack_.back().locals.find(instruction.args.at(0));
    if (found == call_stack_.back().locals.end()) pure_invalid("uninitialized local");
    charge(found->second); break;
  }
  case Opcode::STR_CONCAT: {
    const auto *right = std::get_if<std::string>(&operand(0));
    const auto *left = std::get_if<std::string>(&operand(1));
    if (!left || !right) pure_invalid("concatenation requires text");
    if (right->size() > pure_limits_->max_text_bytes ||
        left->size() > pure_limits_->max_text_bytes - right->size())
      pure_budget("concatenated text limit exceeded");
    charge(operand(1)); charge(operand(0)); break;
  }
  case Opcode::NEW_ARRAY_LITERAL: {
    const auto count = static_cast<std::size_t>(std::stoull(instruction.args.at(0)));
    requireStackValues(count, "pure array construction");
    if (count > 256) pure_budget("array element limit exceeded");
    chargePureWork(256 + count * sizeof(Value));
    for (std::size_t i = 0; i < count; ++i) charge(operand(i));
    break;
  }
  case Opcode::NEW_STRUCT: chargePureWork(512); break;
  case Opcode::GET_FIELD: charge(operand(0)); break;
  case Opcode::SET_FIELD: charge(operand(0)); chargePureWork(256); break;
  case Opcode::GET_INDEX: charge(operand(0)); charge(operand(1)); break;
  case Opcode::TO_STRING: {
    charge(operand(0));
    // Probe the same bounded scalar formatter before the VM consumes its
    // operand. Its fixed scratch/output capacity is covered even when a host
    // chooses a text limit smaller than one formatted scalar.
    chargePureWork(512);
    std::size_t length = 0;
    const auto &source = operand(0);
    if (const auto *integer = std::get_if<int64_t>(&source))
      length = instruction.args.at(0) == "bool" ? (*integer ? 4 : 5)
                                                : scalar_text(*integer).size();
    else if (const auto *floating = std::get_if<double>(&source))
      length = scalar_text(*floating).size();
    else pure_invalid("formatting requires a scalar operand");
    if (length > pure_limits_->max_text_bytes) pure_budget("formatted text limit exceeded");
    break;
  }
  case Opcode::STORE_LOCAL: case Opcode::POP: case Opcode::NOT:
  case Opcode::NEG: case Opcode::JMP_IF: case Opcode::JMP_IF_NOT:
  case Opcode::CAST:
    charge(operand(0)); chargePureWork(512); break;
  case Opcode::RET:
    if (availableStackValues()) charge(operand(0));
    break;
  case Opcode::CMP_EQ: case Opcode::CMP_NE: case Opcode::CMP_LT:
  case Opcode::CMP_LE: case Opcode::CMP_GT: case Opcode::CMP_GE:
  case Opcode::ADD: case Opcode::SUB: case Opcode::MUL: case Opcode::DIV:
  case Opcode::MOD: case Opcode::BIT_AND: case Opcode::BIT_OR: case Opcode::BIT_XOR:
  case Opcode::SHL: case Opcode::SHR:
    charge(operand(0)); charge(operand(1)); break;
  case Opcode::PUSH_CONST: case Opcode::LABEL: case Opcode::JMP: break;
  default: pure_invalid("forbidden opcode");
  }
  ++pure_instructions_;
}

submission_value VM::snapshotPureValue(const Value &value, const std::string &type) const {
  if (!pure_limits_) pure_invalid("snapshot requires pure execution mode");
  const auto &limits = *pure_limits_;
  std::size_t nodes = 0, bytes = 0;
  const auto reserve = [&](std::size_t count) {
    if (count > limits.max_snapshot_bytes - bytes) pure_budget("snapshot byte limit exceeded");
    bytes += count;
  };
  const auto text_check = [&](const std::string &text) {
    if (text.size() > limits.max_text_bytes) pure_budget("text limit exceeded");
    nil::detail::valid_utf8(text);
  };
  const auto visit = [&](const auto &self, const Value &current,
                         const std::string &expected, unsigned depth) -> submission_value {
    pure_cancel(limits);
    if (depth > limits.max_snapshot_depth || ++nodes > limits.max_snapshot_nodes)
      pure_budget("snapshot shape limit exceeded");
    if (expected.empty() || expected.size() > 4096) pure_invalid("invalid snapshot type");
    reserve(64 + expected.size());
    submission_value out;
    out.type = expected;
    if (expected == "text") {
      const auto *text = std::get_if<std::string>(&current);
      if (!text) pure_invalid("text snapshot type mismatch");
      text_check(*text); reserve(text->size()); out.scalar = *text;
    } else if (expected == "bool" || expected == "i32" || expected == "i64" || expected == "u8") {
      const auto *integer = std::get_if<int64_t>(&current);
      if (!integer || (expected == "bool" && *integer != 0 && *integer != 1) ||
          (expected == "u8" && (*integer < 0 || *integer > 255)) ||
          (expected == "i32" && (*integer < INT32_MIN || *integer > INT32_MAX)))
        pure_invalid("integer snapshot type mismatch");
      out.scalar = expected == "bool" ? (*integer ? "true" : "false") : std::to_string(*integer);
      reserve(out.scalar.size());
    } else if (expected == "f64") {
      const auto *floating = std::get_if<double>(&current);
      if (!floating || !std::isfinite(*floating))
        pure_invalid("snapshot requires a finite f64 value");
      std::ostringstream text;
      text.imbue(std::locale::classic());
      text << std::setprecision(std::numeric_limits<double>::max_digits10) << *floating;
      out.scalar = text.str();
      if (out.scalar.find_first_of(".eE") == std::string::npos) out.scalar += ".0";
      reserve(out.scalar.size());
    } else if (expected.rfind("array<", 0) == 0 && expected.back() == '>') {
      const auto *handle = std::get_if<ArrayHandle>(&current);
      if (!handle) pure_invalid("array snapshot type mismatch");
      const auto found = heap_.find(handle->address);
      if (found == heap_.end() || found->second.type_name != "array" ||
          "array<" + found->second.element_type + ">" != expected ||
          found->second.element_count != found->second.data.size())
        pure_invalid("array snapshot metadata mismatch");
      const auto &block = found->second;
      if (block.data.size() > limits.max_snapshot_nodes - nodes)
        pure_budget("snapshot node limit exceeded");
      out.elements.reserve(block.data.size());
      for (const auto &element : block.data)
        out.elements.push_back(self(self, element, block.element_type, depth + 1));
    } else if (expected.rfind("tuple<", 0) == 0) {
      const auto *tuple = std::get_if<StructValue>(&current);
      if (!tuple || !tuple->data || tuple->type_name != expected ||
          !tuple->static_class_view.empty() || !class_metadata_)
        pure_invalid("tuple snapshot type mismatch");
      const auto fields = array_tuple_elements(expected);
      const nil_struct_def *schema = nullptr;
      for (const auto &candidate : class_metadata_->structs)
        if (candidate.name == expected) {
          if (schema) pure_invalid("duplicate tuple schema");
          schema = &candidate;
        }
      if (!fields || !schema || schema->annotations != std::vector<std::string>{"@nil_tuple"} ||
          schema->fields.size() != fields->size()) pure_invalid("invalid tuple schema");
      const auto &data = *tuple->data;
      if (data.fields.size() + data.string_fields.size() + data.double_fields.size() +
          data.array_fields.size() + data.struct_fields.size() != fields->size() ||
          !data.enum_fields.empty()) pure_invalid("incomplete tuple snapshot");
      if (fields->size() > limits.max_snapshot_nodes - nodes)
        pure_budget("snapshot node limit exceeded");
      out.elements.reserve(fields->size());
      for (std::size_t i = 0; i < fields->size(); ++i) {
        const auto name = std::to_string(i);
        if (schema->fields[i] != std::make_pair(name, (*fields)[i]))
          pure_invalid("tuple schema does not match its structural type");
        std::optional<Value> field;
        const auto take = [&](const auto &map) {
          const auto found = map.find(name);
          if (found == map.end()) return;
          if (field) pure_invalid("duplicate tuple field");
          using Stored = std::decay_t<decltype(found->second)>;
          if constexpr (std::is_same_v<Stored, std::shared_ptr<StructValue>>) {
            if (!found->second) pure_invalid("null tuple field");
            field = *found->second;
          } else if constexpr (std::is_same_v<Stored, std::string>) {
            text_check(found->second);
            // The temporary VM Value copy must also fit before it allocates.
            if (found->second.size() > limits.max_snapshot_bytes - bytes)
              pure_budget("snapshot byte limit exceeded");
            field = found->second;
          } else field = found->second;
        };
        take(data.fields); take(data.string_fields); take(data.double_fields);
        take(data.array_fields); take(data.struct_fields);
        if (!field) pure_invalid("missing tuple field");
        out.elements.push_back(self(self, *field, (*fields)[i], depth + 1));
      }
    } else pure_invalid("unsupported snapshot type");
    return out;
  };
  return visit(visit, value, type, 0);
}

// These indexes refer only to immutable declarations owned by class_metadata_.
// A null entry represents an ambiguous spelling. Preserve that distinction
// from an absent name and never fall through to a suffix after an exact hit.
struct VM::StorageSchemas {
  template <typename Definition> struct Index {
    using Map = std::unordered_map<std::string, const Definition *>;
    std::optional<Map> names;
    Map suffixes;

    const Map &exact(const std::vector<Definition> &definitions) {
      if (!names) {
        Map built;
        for (const auto &candidate : definitions) {
          auto inserted = built.emplace(canonical_array_type(candidate.name), &candidate);
          if (!inserted.second) inserted.first->second = nullptr;
        }
        names.emplace(std::move(built));
      }
      return *names;
    }

    const Definition *resolve(const std::vector<Definition> &definitions,
                              const std::string &type) {
      const auto expected = canonical_array_type(type);
      const auto &all = exact(definitions);
      const auto hit = all.find(expected);
      if (hit != all.end()) return hit->second;
      const auto prior = suffixes.find(expected);
      if (prior != suffixes.end()) return prior->second;
      const auto suffix = "::" + expected;
      const Definition *match = nullptr;
      for (const auto &[actual, candidate] : all) {
        if (actual.size() <= suffix.size() ||
            actual.compare(actual.size() - suffix.size(), suffix.size(), suffix) != 0) continue;
        if (match || !candidate) { match = nullptr; break; }
        match = candidate;
      }
      if (suffixes.size() < 4096 && expected.size() <= 4096)
        suffixes.emplace(expected, match);
      return match;
    }
  };
  Index<nil_struct_def> records;
  Index<nil_enum_def> enums;
};

VM::VM() : pc_(0) {}

VM::~VM() noexcept {
  file_locks_.clear();
  rooted_file_stages_.clear();
  cancelKeyringOperations();
  releaseDesktopInhibitors();
  cancelProcesses();
  closeOpenSockets();
}

void VM::beginMemoryProfile() {
  if (memory_profile_started_ || !memory_profile_allowed_)
    return;
  memory_profile_started_ = true;
  if (!memory_profile_.begin("vm"))
    throw std::runtime_error("Could not start Aperture memory profile");
}

bool VM::finishMemoryProfile(const char *status, bool completed) noexcept {
  // This hook runs at every invocation terminal, even without profiling.
  // Paused debugger steps retain their UI until completion/reset.
  ui_.clear();
  game_.reset();
  file_locks_.clear();
  rooted_file_stages_.clear();
  webview_.clear();
  display_.clear();
  cancelKeyringOperations();
  releaseDesktopInhibitors();
  cancelProcesses();
  closeOpenSockets();
  resolutions_.clear();
  if (!memory_profile_started_ || memory_profile_finished_)
    return true;
  memory_profile_finished_ = true;
  return memory_profile_.finish(status, completed);
}

std::istream &VM::inputStream() {
  return input_stream_ ? *input_stream_ : std::cin;
}

std::ostream &VM::outputStream() {
  return output_stream_ ? *output_stream_ : std::cout;
}

void VM::cancelKeyringOperations() noexcept {
  for (auto &entry : keyring_operations_)
    keyring_support::cancel(*entry.second);
  keyring_operations_.clear();
}

void VM::releaseDesktopInhibitors() noexcept {
  for (auto &entry : desktop_inhibitors_)
    desktop_inhibit::release(*entry.second);
  desktop_inhibitors_.clear();
}

void VM::cancelProcesses() noexcept {
  for (auto &entry : process_jobs_)
    process_support::cancel(*entry.second);
  process_jobs_.clear();
  detached_processes_.clear();
  for (auto &entry : logged_detached_processes_)
    process_support::abandon_logged_detached(*entry.second);
  logged_detached_processes_.clear();
}

/**
 * Closes every socket a run still holds.
 *
 * A NIL program is not required to close its listener before it exits, and a
 * program that crashes certainly will not. Leaving the descriptor open would
 * leave the port bound against the next run, which during development means
 * every second start of a server fails for a reason that has nothing to do
 * with the code just changed.
 */
void VM::closeOpenSockets() noexcept {
  for (auto &entry : socket_handles_) {
    entry.second.tls.reset();
    net_support::close_descriptor(entry.second.descriptor);
  }
  socket_handles_.clear();
  output_pipes_.clear();
  // Tokens remain monotonic across resets so an old program value cannot name
  // a new socket. Readiness and receive buffers belong to this invocation.
  watch_order_.clear();
  watch_wanted_.clear();
  ready_.clear();
  ready_cursor_ = 0;
  last_received_.clear();
}

void VM::resetRuntimeState(const std::string &root_function) {
  // Configuration belongs to the host and survives a restart. Everything that
  // can be observed or owned by the Ny program belongs to one invocation.
  // A restart abandons a paused invocation; it must not combine its allocation
  // history with the next run or count teardown as program releases.
  if (!finishMemoryProfile("abandoned", false))
    throw std::runtime_error("Could not finish Aperture memory profile");
  unwindOwned(0);
  databases_.clear();
  file_handles_.clear();
  next_file_handle_ = 1;
  closeOpenSockets();
  stack_.clear();
  pure_instructions_ = 0;
  pure_work_bytes_ = 0;
  globals_.clear();
  gc_marked_structs_.clear();
  gc_marked_boxes_.clear();
  heap_.clear();
  next_ptr_ = 0x400000000LL;
  alloc_count_ = 0;
  total_collections_ = 0;
  total_allocated_bytes_ = 0;
  gc_critical_depth_ = 0;
  requested_exit_code_.reset();
  call_stack_.clear();
  pending_fault_.reset();
  saved_faults_.clear();
  fault_regions_.clear();
  pushFrame(root_function, program_.size());
  pc_ = 0;
  debug_state_ = DebugState::PAUSED;
}

void VM::loadProgram(const std::vector<Instruction> &program,
                     const std::unordered_map<std::string, Value> &constants) {
  for (const auto &ins : program) {
    if (ins.is_function_entry && has_nil_import(ins.function_annotations))
      throw std::runtime_error(unresolved_nil_import(
          ins.args.empty() ? "<unnamed>" : ins.args.front()));
  }
  if (pure_limits_) validatePureProgram(program, constants);
  validate_nil_parallel_contract(program);
  validate_nil_owned_contract(program);
  validate_nil_fault_contract(program);
  validate_nil_class_contract(program);
  if (checkpoint_generation_ == std::numeric_limits<std::uint64_t>::max())
    throw std::runtime_error("VM program generation exhausted");
  ++checkpoint_generation_;
  endLiveSession();
  program_ = program;
  class_metadata_ = program.empty() ? nullptr : program.front().module_metadata;
  storage_schemas_ = std::make_unique<StorageSchemas>();
  provenance_type_cache_.clear();
  ordinary_io_result_schemas_.clear();
  constants_ = constants;
  labels_.clear();
  functions_.clear();
  breakpoints_.clear();
  std::string open_function;
  for (size_t i = 0; i < program_.size(); ++i) {
    if (program_[i].op == Opcode::LABEL) {
      if (program_[i].args.empty()) {
        throw std::runtime_error("LABEL instruction has no name at program index " +
                                 std::to_string(i));
      }
      const auto [ignored, inserted] = labels_.emplace(program_[i].args[0], i);
      (void)ignored;
      if (!inserted) {
        throw std::runtime_error("Duplicate NIL label '" +
                                 program_[i].args[0] + "'");
      }
      if (program_[i].is_function_entry) {
        if (!open_function.empty())
          functions_.at(open_function).end_pc = i;
        open_function = program_[i].args[0];
        functions_.emplace(
            program_[i].args[0],
            FunctionInfo{i, program_[i].function_param_count,
                         program_[i].function_return_type, program_.size(),
                         program_[i].function_parameter_types});
      } else if (program_[i].is_function_end && !open_function.empty()) {
        functions_.at(open_function).end_pc = i;
        open_function.clear();
      }
    }
  }

  resetRuntimeState("<root>");
}

void VM::resetExecution(const std::string &entry_point) {
  const auto function = functions_.find(entry_point);
  if (function == functions_.end()) {
    throw std::runtime_error("Entry function '" + entry_point +
                             "' was not found");
  }
  if (function->second.param_count != 0) {
    throw std::runtime_error(
        "Entry function '" + entry_point + "' must declare 0 parameters, found " +
        std::to_string(function->second.param_count));
  }

  resetRuntimeState(entry_point);
  pc_ = function->second.entry_pc;
}

bool VM::stepInstruction() try {
  if (control_callback_)
    control_callback_(*this);
  validateInstructionLocation();
  if (pc_ >= program_.size())
    return false;
  beginMemoryProfile();
  executeInstruction(program_[pc_]);
  ++pc_;
  validateInstructionLocation();
  debug_state_ = DebugState::PAUSED;
  if (pc_ >= program_.size() &&
      !finishMemoryProfile("completed", true))
    throw std::runtime_error("Could not finish Aperture memory profile");
  return pc_ < program_.size();
} catch (...) {
  (void)finishMemoryProfile("failed", false);
  unwindOwned(0);
  throw;
}

std::vector<VM::DebugFrameSnapshot> VM::getDebugFrames() const {
  std::vector<DebugFrameSnapshot> frames;
  frames.reserve(call_stack_.size());
  for (const auto &frame : call_stack_) {
    frames.push_back(
        DebugFrameSnapshot{frame.fn_name, frame.return_pc, frame.locals});
  }
  return frames;
}

std::vector<VM::DebugFrameSnapshot> VM::getDebugFrames(
    size_t max_frames, size_t max_total_locals) const {
  std::vector<DebugFrameSnapshot> frames;
  visitDebugFrames(max_frames, max_total_locals,
      [&](const std::string &name, size_t return_pc, const auto &locals) {
        frames.push_back(DebugFrameSnapshot{name, return_pc, locals});
      });
  return frames;
}

void VM::visitDebugFrames(size_t max_frames, size_t max_total_locals,
                          const DebugFrameVisitor &visitor) const {
  if (call_stack_.size() > max_frames)
    throw std::runtime_error("VM inspection frame limit exceeded");
  size_t total_locals = 0;
  for (const auto &frame : call_stack_) {
    if (frame.locals.size() > max_total_locals - total_locals)
      throw std::runtime_error("VM inspection local limit exceeded");
    total_locals += frame.locals.size();
  }
  for (const auto &frame : call_stack_)
    visitor(frame.fn_name, frame.return_pc, frame.locals);
}

namespace {

// Checkpoint accounting bounds logical retained storage and traversal, not an
// allocator-specific RSS measurement. Count container entries conservatively,
// before reserve/copy, and reject graph cycles before linking copied objects.
class CheckpointCloner {
  // Define the template before std::visit instantiates its callers below.
  template <typename T> T typed(const T &source, size_t depth) {
    node(depth);
    if constexpr (std::is_same_v<T, std::string>) {
      return text(source);
    } else if constexpr (std::is_same_v<T, StructValue>) {
      return structure(source, depth);
    } else if constexpr (std::is_same_v<T, EnumValue>) {
      return enumeration(source, depth);
    } else if constexpr (std::is_same_v<T, ArrayValue>) {
      charge(sizeof(ArrayValue));
      ArrayValue result;
      using Element = typename decltype(result.elements)::value_type;
      items(source.elements.size(), sizeof(Element));
      result.elements.reserve(source.elements.size());
      for (const auto &element : source.elements)
        result.elements.push_back(std::visit([&](const auto &item) -> Element {
          return typed(item, depth + 1);
        }, element));
      return result;
    } else if constexpr (std::is_same_v<T, std::shared_ptr<StructValue>>) {
      if (!source) return {};
      charge(sizeof(StructValue));
      return std::make_shared<StructValue>(structure(*source, depth + 1));
    } else if constexpr (std::is_same_v<T, std::shared_ptr<EnumValue>>) {
      if (!source) return {};
      if (active_enums_.count(source.get()))
        throw std::runtime_error("VM checkpoint cyclic aggregates are unsupported");
      if (const auto found = enums_.find(source.get()); found != enums_.end()) {
        markDepth(depth + found->second.height);
        return found->second.data;
      }
      active_enums_.insert(source.get());
      DepthScope scope{depth, depth};
      depth_scopes_.push_back(&scope);
      auto result = std::make_shared<EnumValue>(enumeration(*source, depth + 1));
      depth_scopes_.pop_back();
      active_enums_.erase(source.get());
      enums_.emplace(source.get(), CopiedEnum{result, scope.maximum - scope.start});
      return result;
    } else if constexpr (std::is_same_v<T, BoxedValue>) {
      throw std::runtime_error("VM checkpoint boxed values are unsupported");
    } else if constexpr (std::is_same_v<T, ny::NyForeignFunc>) {
      throw std::runtime_error("VM checkpoint foreign functions are unsupported");
    } else {
      charge(sizeof(T));
      return source;
    }
  }
public:
  explicit CheckpointCloner(size_t limit) : limit_(limit) {
    if (limit == 0 || limit > 16 * 1024 * 1024)
      throw std::runtime_error("VM checkpoint byte limit must be 1..16777216");
  }

  void charge(size_t bytes) {
    if (bytes > limit_ - bytes_)
      throw std::runtime_error("VM checkpoint byte limit exceeded");
    bytes_ += bytes;
  }
  void items(size_t count, size_t width) {
    if (width && count > (limit_ - bytes_) / width)
      throw std::runtime_error("VM checkpoint byte limit exceeded");
    charge(count * width);
  }
  size_t bytes() const { return bytes_; }
  std::string text(const std::string &source) {
    charge(sizeof(std::string));
    charge(source.size());
    return source;
  }
  Value value(const Value &source, size_t depth = 0) {
    return std::visit([&](const auto &item) -> Value {
      return typed(item, depth);
    }, source);
  }
  StructValue structure(const StructValue &source, size_t depth = 0) {
    node(depth);
    if (!source.data)
      throw std::runtime_error("VM checkpoint contains an invalid struct");
    if (active_structs_.count(source.data.get()))
      throw std::runtime_error("VM checkpoint cyclic aggregates are unsupported");
    charge(sizeof(StructValue));
    StructValue result;
    result.type_name = text(source.type_name);
    result.static_class_view = text(source.static_class_view);
    if (const auto found = structs_.find(source.data.get()); found != structs_.end()) {
      markDepth(depth + found->second.height);
      result.data = found->second.data;
      return result;
    }
    charge(sizeof(StructData));
    active_structs_.insert(source.data.get());
    DepthScope scope{depth, depth};
    depth_scopes_.push_back(&scope);
    const auto fields = [&](const auto &input, auto &output) {
      using Entry = typename std::decay_t<decltype(input)>::value_type;
      items(input.size(), sizeof(Entry) + 3 * sizeof(void *));
      output.reserve(input.size());
      for (const auto &[name, item] : input)
        output.emplace(text(name), typed(item, depth + 1));
    };
    fields(source.fields(), result.fields());
    fields(source.array_fields(), result.array_fields());
    fields(source.string_fields(), result.string_fields());
    fields(source.double_fields(), result.double_fields());
    fields(source.struct_fields(), result.struct_fields());
    fields(source.enum_fields(), result.enum_fields());
    fields(source.anything_fields(), result.anything_fields());
    depth_scopes_.pop_back();
    active_structs_.erase(source.data.get());
    structs_.emplace(source.data.get(), CopiedStruct{result.data, scope.maximum - scope.start});
    return result;
  }

private:
  size_t limit_, bytes_ = 0, nodes_ = 0;
  struct CopiedStruct { std::shared_ptr<StructData> data; size_t height; };
  struct CopiedEnum { std::shared_ptr<EnumValue> data; size_t height; };
  struct DepthScope { size_t start, maximum; };
  std::vector<DepthScope *> depth_scopes_;
  std::unordered_map<const StructData *, CopiedStruct> structs_;
  std::unordered_map<const EnumValue *, CopiedEnum> enums_;
  std::unordered_set<const StructData *> active_structs_;
  std::unordered_set<const EnumValue *> active_enums_;

  void markDepth(size_t depth) {
    if (depth > 64)
      throw std::runtime_error("VM checkpoint value depth/node limit exceeded");
    for (auto *scope : depth_scopes_)
      scope->maximum = std::max(scope->maximum, depth);
  }
  void node(size_t depth) {
    markDepth(depth);
    if (nodes_ == 65536)
      throw std::runtime_error("VM checkpoint value depth/node limit exceeded");
    ++nodes_;
  }
  EnumValue enumeration(const EnumValue &source, size_t depth) {
    node(depth);
    charge(sizeof(EnumValue));
    EnumValue result;
    result.variant_name = text(source.variant_name);
    result.type_name = text(source.type_name);
    items(source.payloads.size(), sizeof(EnumPayload));
    result.payloads.reserve(source.payloads.size());
    for (const auto &payload : source.payloads)
      result.payloads.push_back(std::visit([&](const auto &item) -> EnumPayload {
        return typed(item, depth + 1);
      }, payload));
    return result;
  }

};

} // namespace

struct VM::CheckpointState {
  std::shared_ptr<const int> checkpoint_identity_;
  std::uint64_t checkpoint_generation_ = 0;
  size_t bytes = 0, max_bytes = 0;
  MemoryMode memory_mode_ = MemoryMode::UNSAFE_MANUAL;
  bool strict_bounds_ = false;
  std::vector<std::string> args_;
  DebugState debug_state_ = DebugState::PAUSED;
  std::optional<int> requested_exit_code_;
  std::unordered_map<std::string, Value> constants_, globals_;
  std::vector<CallFrame> call_stack_;
  std::vector<OwnedScope> owned_scopes_;
  std::optional<FaultValue> pending_fault_;
  std::vector<SavedFault> saved_faults_;
  std::vector<FaultRegion> fault_regions_;
  std::unordered_map<int64_t, HeapBlock> heap_;
  int64_t next_ptr_ = 0, next_file_handle_ = 1;
  size_t gc_threshold_ = 0, alloc_count_ = 0;
  std::uint64_t total_collections_ = 0, total_allocated_bytes_ = 0,
                gc_critical_depth_ = 0;
  std::vector<Value> stack_;
  size_t pc_ = 0;
};

size_t VM::Checkpoint::retainedBytes() const noexcept {
  return state_ ? state_->bytes : 0;
}

void VM::validateCheckpointAdmission() const {
  const char *profile = std::getenv("NIL_MEMORY_PROFILE");
  if (memory_profile_.enabled() ||
      (memory_profile_allowed_ && profile && *profile))
    throw std::runtime_error("VM checkpoints do not support memory profiling");
  if (!file_handles_.empty())
    throw std::runtime_error("VM checkpoints do not support open file handles");
  if (!file_locks_.empty())
    throw std::runtime_error("VM checkpoints do not support open file locks");
  if (!rooted_file_stages_.empty())
    throw std::runtime_error("VM checkpoints do not support open staged files");
  if (!resolutions_.empty())
    throw std::runtime_error("VM checkpoints do not support outstanding hostname lookups");
  if (!process_jobs_.empty() || !detached_processes_.empty() || !logged_detached_processes_.empty())
    throw std::runtime_error("VM checkpoints do not support open process jobs");
  if (!socket_handles_.empty())
    throw std::runtime_error("VM checkpoints do not support open sockets");
  for (const auto &instruction : program_) {
    switch (instruction.op) {
    case Opcode::INTEROP_CALL:
    case Opcode::CONSOLE_WRITE:
    case Opcode::CONSOLE_WRITELN:
    case Opcode::TIME_NOW:
    case Opcode::TIME_SLEEP:
    case Opcode::INLINE_ASM:
    case Opcode::PARALLEL_MAP:
      throw std::runtime_error(
          "VM checkpoint profile excludes interop, console, time, native and parallel instructions");
    case Opcode::CALL:
      // These two builtins only inspect/change VM-owned array storage, which
      // is copied below. Other builtins still require an explicit effect review.
      if (instruction.args.empty() ||
          (!hasFunction(instruction.args.front()) &&
           instruction.args.front() != "array__capacity" &&
           instruction.args.front() != "array__reserve"))
        throw std::runtime_error(
            "VM checkpoint profile excludes builtin and dynamic CALL targets");
      break;
    case Opcode::PUSH_CONST_STR:
    case Opcode::PUSH_CONST:
    case Opcode::PUSH_FN_PTR:
    case Opcode::POP:
    case Opcode::LOAD_LOCAL:
    case Opcode::STORE_LOCAL:
    case Opcode::REF_LOCAL:
    case Opcode::LOAD_GLOBAL:
    case Opcode::STORE_GLOBAL:
    case Opcode::RET:
    case Opcode::NOP:
    case Opcode::JMP_IF_NOT:
    case Opcode::JMP:
    case Opcode::JMP_IF:
    case Opcode::LABEL:
    case Opcode::CMP_EQ:
    case Opcode::CMP_NE:
    case Opcode::CMP_LT:
    case Opcode::CMP_LE:
    case Opcode::CMP_GT:
    case Opcode::CMP_GE:
    case Opcode::NOT:
    case Opcode::ADD:
    case Opcode::SUB:
    case Opcode::MUL:
    case Opcode::DIV:
    case Opcode::MOD:
    case Opcode::NEG:
    case Opcode::BIT_AND:
    case Opcode::BIT_OR:
    case Opcode::BIT_XOR:
    case Opcode::SHL:
    case Opcode::SHR:
    case Opcode::ALLOC:
    case Opcode::FREE:
    case Opcode::READ_PTR:
    case Opcode::WRITE_PTR:
    case Opcode::NEW_STRUCT:
    case Opcode::GET_FIELD:
    case Opcode::SET_FIELD:
    case Opcode::SET_FIELD_PTR:
    case Opcode::NEW_ARRAY:
    case Opcode::GET_INDEX:
    case Opcode::SET_INDEX:
    case Opcode::LEN:
    case Opcode::NEW_VARIANT:
    case Opcode::IS_VARIANT:
    case Opcode::UNWRAP_VARIANT:
    case Opcode::NEW_ARRAY_LITERAL:
    case Opcode::STR_CONCAT:
    case Opcode::TO_STRING:
    case Opcode::CAST:
    case Opcode::STRLEN:
    case Opcode::MATH_SIN:
    case Opcode::MATH_COS:
    case Opcode::MATH_TAN:
    case Opcode::MATH_ASIN:
    case Opcode::MATH_ACOS:
    case Opcode::MATH_ATAN:
    case Opcode::MATH_ATAN2:
    case Opcode::MATH_SQRT:
    case Opcode::MATH_POW:
    case Opcode::MATH_EXP:
    case Opcode::MATH_LOG:
    case Opcode::MATH_LOG10:
    case Opcode::MATH_ABS:
    case Opcode::MATH_FLOOR:
    case Opcode::MATH_CEIL:
    case Opcode::MATH_ROUND:
    case Opcode::MATH_TRUNC:
    case Opcode::MATH_CBRT:
    case Opcode::MATH_MIN:
    case Opcode::MATH_MAX:
    case Opcode::PTR_ADD:
    case Opcode::PTR_SUB:
    case Opcode::FAULT_ENTER:
    case Opcode::FAULT_LEAVE:
    case Opcode::FAULT_RAISE:
    case Opcode::FAULT_SAVE:
    case Opcode::FAULT_MATCH:
    case Opcode::FAULT_BIND:
    case Opcode::FAULT_DROP:
    case Opcode::FAULT_RESUME:
    case Opcode::FAULT_RETHROW:
    case Opcode::CLASS_UPCAST:
    case Opcode::CALL_METHOD:
    case Opcode::OWN_ENTER:
    case Opcode::OWN_LEAVE:
    case Opcode::OWN_BIND:
    case Opcode::OWN_MOVE:
    case Opcode::OWN_ALLOC:
    case Opcode::BOX_ANY:
    case Opcode::UNBOX_ANY:
    case Opcode::IS_ANY_TYPE:
      break;
    default:
      // New opcodes need an explicit effect review before checkpoints admit
      // them; adding a host-effecting instruction must not silently opt it in.
      throw std::runtime_error("VM checkpoint profile excludes unknown instructions");
    }
  }
}

template <typename State>
std::shared_ptr<VM::CheckpointState> VM::cloneCheckpointState(
    const State &source, size_t max_bytes) {
  CheckpointCloner clone(max_bytes);
  clone.charge(sizeof(CheckpointState));
  auto result = std::make_shared<CheckpointState>();
  result->checkpoint_identity_ = source.checkpoint_identity_;
  result->checkpoint_generation_ = source.checkpoint_generation_;
  result->max_bytes = max_bytes;
  result->memory_mode_ = source.memory_mode_;
  result->strict_bounds_ = source.strict_bounds_;
  result->debug_state_ = source.debug_state_;
  result->requested_exit_code_ = source.requested_exit_code_;
  result->pc_ = source.pc_;
  result->next_ptr_ = source.next_ptr_;
  result->next_file_handle_ = source.next_file_handle_;
  result->gc_threshold_ = source.gc_threshold_;
  result->alloc_count_ = source.alloc_count_;
  result->total_collections_ = source.total_collections_;
  result->total_allocated_bytes_ = source.total_allocated_bytes_;
  result->gc_critical_depth_ = source.gc_critical_depth_;
  clone.items(source.args_.size(), sizeof(std::string));
  for (const auto &argument : source.args_)
    result->args_.push_back(clone.text(argument));
  const auto values = [&](const auto &input, auto &output) {
    using Entry = typename std::decay_t<decltype(input)>::value_type;
    clone.items(input.size(), sizeof(Entry) + 3 * sizeof(void *));
    output.reserve(input.size());
    for (const auto &[name, value] : input)
      output.emplace(clone.text(name), clone.value(value));
  };
  values(source.constants_, result->constants_);
  values(source.globals_, result->globals_);
  clone.items(source.stack_.size(), sizeof(Value));
  result->stack_.reserve(source.stack_.size());
  for (const auto &value : source.stack_)
    result->stack_.push_back(clone.value(value));
  clone.items(source.call_stack_.size(), sizeof(CallFrame));
  result->call_stack_.reserve(source.call_stack_.size());
  for (const auto &frame : source.call_stack_) {
    CallFrame copied;
    copied.return_pc = frame.return_pc;
    copied.stack_base = frame.stack_base;
    copied.return_type = clone.text(frame.return_type);
    copied.entry_pc = frame.entry_pc;
    copied.end_pc = frame.end_pc;
    copied.returned = frame.returned;
    copied.owned_depth = frame.owned_depth;
    copied.fn_name = clone.text(frame.fn_name);
    values(frame.locals, copied.locals);
    result->call_stack_.push_back(std::move(copied));
  }
  clone.items(source.owned_scopes_.size(), sizeof(OwnedScope));
  result->owned_scopes_.reserve(source.owned_scopes_.size());
  for (const auto &scope : source.owned_scopes_) {
    OwnedScope copied;
    copied.frame_depth = scope.frame_depth;
    clone.items(scope.slots.size(), sizeof(typename decltype(scope.slots)::value_type) + 3 * sizeof(void *));
    copied.slots.reserve(scope.slots.size());
    for (const auto &[name, pointer] : scope.slots)
      copied.slots.emplace(clone.text(name), pointer);
    result->owned_scopes_.push_back(std::move(copied));
  }
  const auto fault = [&](const FaultValue &source_fault) {
    FaultValue copied;
    copied.type_name = clone.text(source_fault.type_name);
    copied.payload = clone.structure(source_fault.payload);
    copied.source_line = source_fault.source_line;
    return copied;
  };
  if (source.pending_fault_)
    result->pending_fault_ = fault(*source.pending_fault_);
  clone.items(source.saved_faults_.size(), sizeof(SavedFault));
  result->saved_faults_.reserve(source.saved_faults_.size());
  for (const auto &saved : source.saved_faults_)
    result->saved_faults_.push_back(
        {saved.frame_depth, clone.text(saved.slot), fault(saved.fault)});
  clone.items(source.fault_regions_.size(), sizeof(FaultRegion));
  result->fault_regions_.reserve(source.fault_regions_.size());
  for (const auto &region : source.fault_regions_) {
    FaultRegion copied;
    copied.frame_depth = region.frame_depth;
    copied.stack_height = region.stack_height;
    copied.id = clone.text(region.id);
    copied.dispatch_pc = region.dispatch_pc;
    copied.owned_depth = region.owned_depth;
    clone.items(region.saved_slots.size(), sizeof(std::string));
    for (const auto &slot : region.saved_slots)
      copied.saved_slots.push_back(clone.text(slot));
    result->fault_regions_.push_back(std::move(copied));
  }
  clone.items(source.heap_.size(), sizeof(typename decltype(source.heap_)::value_type) + 3 * sizeof(void *));
  result->heap_.reserve(source.heap_.size());
  for (const auto &[pointer, block] : source.heap_) {
    HeapBlock copied;
    copied.type_name = clone.text(block.type_name);
    copied.element_type = clone.text(block.element_type);
    copied.element_count = block.element_count;
    copied.marked = block.marked;
    // Array capacity is observable language state. Preserve reservations when
    // snapshotting/restoring, and charge their storage before allocating it.
    const auto copied_capacity = block.type_name == "array"
        ? block.data.capacity() : block.data.size();
    clone.items(copied_capacity, sizeof(Value));
    copied.data.reserve(copied_capacity);
    for (const auto &value : block.data)
      copied.data.push_back(clone.value(value));
    const auto byte_capacity = block.compact_bytes()
        ? block.byte_data.capacity() : block.byte_data.size();
    clone.charge(byte_capacity);
    copied.byte_data.reserve(byte_capacity);
    copied.byte_data = block.byte_data;
    result->heap_.emplace(pointer, std::move(copied));
  }
  result->bytes = clone.bytes();
  return result;
}

std::shared_ptr<const VM::CheckpointState> VM::saveNotebookBindings() {
  // Only an empty operand stack at a top-level cell boundary is resumable.
  // No return PC, pending exception or handler may point into the old code.
  if (call_stack_.size() != 1 || call_stack_.front().fn_name != "main" ||
      !stack_.empty() || pending_fault_ || !saved_faults_.empty() ||
      !fault_regions_.empty() || gc_critical_depth_ || requested_exit_code_)
    throw std::runtime_error("Notebook cell did not finish at a clean main boundary");
  if (!databases_.empty() || !file_handles_.empty() || !file_locks_.empty() || !resolutions_.empty() ||
      !socket_handles_.empty() || !keyring_operations_.empty() || !directory_listings_.empty())
    throw std::runtime_error("Close open resources before the cell ends or run with --fresh");
  gcCollect();
  // The candidate will never run again. Exclude the module's constants and
  // this request's arguments from the retained data budget.
  constants_.clear();
  args_.clear();
  return cloneCheckpointState(*this, 16 * 1024 * 1024);
}

void VM::loadNotebookBindings(const CheckpointState &saved) {
  // Clone all roots together. Mutating any alias in a failed cell must not
  // touch committed values. The new main owns its own instruction range.
  auto copy = cloneCheckpointState(saved, saved.max_bytes);
  call_stack_.front().locals.swap(copy->call_stack_.front().locals);
  globals_.swap(copy->globals_);
  owned_scopes_.swap(copy->owned_scopes_);
  heap_.swap(copy->heap_);
  next_ptr_ = copy->next_ptr_;
  next_file_handle_ = copy->next_file_handle_;
  gc_threshold_ = copy->gc_threshold_;
  alloc_count_ = copy->alloc_count_;
  total_collections_ = copy->total_collections_;
  total_allocated_bytes_ = copy->total_allocated_bytes_;
}

VM::Checkpoint VM::createCheckpoint(size_t max_bytes) const {
  validateCheckpointAdmission();
  return Checkpoint(cloneCheckpointState(*this, max_bytes));
}

void VM::restoreCheckpoint(const Checkpoint &checkpoint) {
  static_assert(std::is_nothrow_swappable_v<decltype(pending_fault_)>,
                "checkpoint publication requires a nonthrowing optional fault swap");
  static_assert(std::is_nothrow_swappable_v<decltype(globals_)> &&
                std::is_nothrow_swappable_v<decltype(heap_)>,
                "checkpoint publication requires nonthrowing container swaps");
  if (!checkpoint.state_)
    throw std::runtime_error("VM checkpoint is empty");
  if (checkpoint.state_->checkpoint_identity_ != checkpoint_identity_)
    throw std::runtime_error("VM checkpoint belongs to a different VM");
  if (checkpoint.state_->checkpoint_generation_ != checkpoint_generation_)
    throw std::runtime_error("VM checkpoint belongs to a different loaded program");
  validateCheckpointAdmission();
  // No mutation occurs until every allocation, graph clone and budget check
  // succeeds. Every swap/assignment below is nonthrowing. The immutable saved
  // copy is never installed directly, so subsequent execution cannot edit it.
  auto restored = cloneCheckpointState(*checkpoint.state_, checkpoint.state_->max_bytes);
  memory_mode_ = restored->memory_mode_;
  strict_bounds_ = restored->strict_bounds_;
  args_.swap(restored->args_);
  debug_state_ = restored->debug_state_;
  requested_exit_code_ = restored->requested_exit_code_;
  constants_.swap(restored->constants_);
  globals_.swap(restored->globals_);
  call_stack_.swap(restored->call_stack_);
  owned_scopes_.swap(restored->owned_scopes_);
  pending_fault_.swap(restored->pending_fault_);
  saved_faults_.swap(restored->saved_faults_);
  fault_regions_.swap(restored->fault_regions_);
  heap_.swap(restored->heap_);
  stack_.swap(restored->stack_);
  pc_ = restored->pc_;
  next_ptr_ = restored->next_ptr_;
  next_file_handle_ = restored->next_file_handle_;
  gc_threshold_ = restored->gc_threshold_;
  alloc_count_ = restored->alloc_count_;
  total_collections_ = restored->total_collections_;
  total_allocated_bytes_ = restored->total_allocated_bytes_;
  gc_critical_depth_ = restored->gc_critical_depth_;
  // These are traversal scratch sets, rebuilt by each collection. Pointer
  // identities from the abandoned graph must never survive a restoration.
  gc_marked_structs_.clear();
  gc_marked_boxes_.clear();
}

void VM::execute(bool reset) try {
  beginMemoryProfile();
  if (reset) {
    // Preserve the historical embedding contract: callers may load a program,
    // inject globals with setGlobal(), and then use execute(true).  A debugger
    // that needs a pristine process-style restart uses resetExecution().
    auto main_it = functions_.find("main");
    if (main_it != functions_.end()) {
      if (main_it->second.param_count != 0) {
        throw std::runtime_error(
            "Entry function 'main' must declare 0 parameters, found " +
            std::to_string(main_it->second.param_count));
      }
      pc_ = main_it->second.entry_pc;
      if (!call_stack_.empty()) {
        call_stack_.back().fn_name = "main";
        call_stack_.back().return_type = main_it->second.return_type;
        call_stack_.back().entry_pc = main_it->second.entry_pc;
        call_stack_.back().end_pc = main_it->second.end_pc;
        call_stack_.back().returned = false;
      }
    } else {
      pc_ = 0;
    }
    debug_state_ = DebugState::RUNNING;
  }

  while (pc_ < program_.size()) {
    if (control_callback_)
      control_callback_(*this);
    validateInstructionLocation();
    // A control request may replace/reset the program, including replacing it
    // with an empty program. Do not retain an instruction across that callback.
    if (pc_ >= program_.size())
      break;
    // 1. Check Breakpoints
    // If we are RUNNING and hit a breakpoint, pause.
    // Logic for "continue" from a breakpoint must be handled by caller (step
    // over then run)
    if (debug_state_ == DebugState::RUNNING && hasBreakpoint(pc_)) {
      debug_state_ = DebugState::PAUSED;
      bool should_continue = false;
      if (debug_callback_) {
        should_continue = debug_callback_(*this, program_[pc_], pc_);
      }
      if (!should_continue)
        return;
      debug_state_ = DebugState::RUNNING;
    }

    // 2. Step Mode
    if (debug_state_ == DebugState::STEPPING) {
      executeInstruction(program_[pc_]);
      ++pc_;
      validateInstructionLocation();
      debug_state_ = DebugState::PAUSED;
      if (pc_ >= program_.size()) {
        if (!finishMemoryProfile("completed", true))
          throw std::runtime_error("Could not finish Aperture memory profile");
        return;
      }
      bool should_continue = false;
      if (debug_callback_) {
        // Callback with NEXT instruction (if valid)
        if (pc_ < program_.size()) {
          should_continue = debug_callback_(*this, program_[pc_], pc_);
        }
      }
      if (!should_continue)
        return;
      debug_state_ = DebugState::RUNNING;
      // The historical stepping callback can request immediate continuation.
      // That executes the following instruction in this same loop iteration,
      // so service host control at this second boundary as well. Do not add an
      // extra breakpoint check or otherwise change debugger stepping policy.
      if (control_callback_)
        control_callback_(*this);
      validateInstructionLocation();
      if (pc_ >= program_.size())
        break;
    }

    executeInstruction(program_[pc_]);
    ++pc_;
    validateInstructionLocation();
  }
  if (!finishMemoryProfile("completed", true))
    throw std::runtime_error("Could not finish Aperture memory profile");
}

catch (...) {
  (void)finishMemoryProfile("failed", false);
  unwindOwned(0);
  throw;
}

void VM::executeInstruction(const Instruction &instr) {
  if (pure_limits_) preflightPureInstruction(instr);
  if (memory_profile_.enabled())
    memory_profile_.site(instr.source_file,
                         call_stack_.empty() ? "" : call_stack_.back().fn_name,
                         instr.line > 0 ? static_cast<std::uint64_t>(instr.line) : 0);
  if (pending_fault_ && instr.op != Opcode::LABEL && instr.op != Opcode::FAULT_SAVE)
    throw std::runtime_error("pending fault must be saved before ordinary execution");
  const auto is_array_value = [](const Value &value) {
    return std::holds_alternative<ArrayHandle>(value) ||
           std::holds_alternative<ArrayValue>(value);
  };
  // Reading or writing past the end of an array used to be silent: a read
  // yielded 0 and a write was dropped, so a program carried on with a value
  // nobody wrote and the first visible symptom appeared somewhere unrelated.
  // That is the worst failure a runtime can have -- worse than a crash, which
  // at least points at itself. Say exactly what happened, where, and what
  // would have been valid.
  //
  // Opt-in, because the silence is a SPECIFIED contract, not an oversight:
  // tests/language/array-bounds-consistency.ny pins it deliberately (a write
  // past the end is dropped, a read past the end is the element default, the
  // length never changes). Changing that by default would alter the meaning of
  // every NIL program ever written, which is not a decision this helper gets
  // to make. So the default path is untouched and NIL_STRICT_BOUNDS=1 turns
  // the silence into a diagnostic -- which is exactly the mode you want while
  // hunting a fault that presents as "it just stops working".
  const auto strict_bounds = [this]() -> bool {
    // The project's edition decides (NIL-0026). NIL_STRICT_BOUNDS is a
    // diagnostic override for a single run, so it can turn the check on in an
    // original-edition project while hunting a fault -- it reports more, it
    // never computes differently.
    if (strict_bounds_) return true;
    static const bool overridden = [] {
      const char *value = std::getenv("NIL_STRICT_BOUNDS");
      return value && *value && std::string(value) != "0";
    }();
    return overridden;
  };
  const auto bounds_fault = [&instr, &strict_bounds](const char *action, std::int64_t index,
                                                     std::size_t length) -> void {
    if (!strict_bounds()) return;
    std::ostringstream message;
    message << "array index " << index << " is out of bounds";
    if (instr.line > 0) message << " at line " << instr.line;
    message << ": cannot " << action << " an array of " << length
            << (length == 1 ? " element" : " elements");
    if (length == 0)
      message << ", because it is empty";
    else
      message << ", so the valid indices are 0 to " << (length - 1);
    throw std::runtime_error(message.str());
  };
  const auto record_array_schema = [&](const std::string &type) -> const nil_struct_def * {
    if (!class_metadata_ || type == "$integer" || type.rfind("fn(", 0) == 0 ||
        is_array_storage_type(type) ||
        is_array_tuple_type(type)) return nullptr;
    const auto expected = canonical_array_type(type);
    const auto scalar = canonical_array_scalar(expected);
    if (scalar == "i8" || scalar == "i16" || scalar == "i32" || scalar == "i64" ||
        scalar == "u8" || scalar == "u16" || scalar == "u32" || scalar == "u64" ||
        scalar == "f32" || scalar == "f64" || scalar == "bool" || scalar == "char" ||
        scalar == "text" || scalar == "anything" || scalar == "any" ||
        expected.rfind("array<", 0) == 0 || expected.rfind("ptr<", 0) == 0 ||
        expected.rfind("ref<", 0) == 0)
      return nullptr;
    if (find_nil_class(*class_metadata_, expected)) return nullptr;
    const auto &records = storage_schemas_->records.exact(class_metadata_->structs);
    const auto found = records.find(expected);
    if (found == records.end()) return nullptr;
    if (!found->second)
      throw std::runtime_error("record array requires one exact declared element schema");
    return found->second;
  };
  const auto enum_array_schema = [&](const std::string &type) -> const nil_enum_def * {
    if (!class_metadata_ || type == "$integer" || type.rfind("fn(", 0) == 0 ||
        is_array_storage_type(type) || is_array_tuple_type(type)) return nullptr;
    const auto expected = canonical_array_type(type);
    const auto scalar = canonical_array_scalar(expected);
    if (scalar == "i8" || scalar == "i16" || scalar == "i32" || scalar == "i64" ||
        scalar == "u8" || scalar == "u16" || scalar == "u32" || scalar == "u64" ||
        scalar == "f32" || scalar == "f64" || scalar == "bool" || scalar == "char" ||
        scalar == "text" || scalar == "anything" || scalar == "any" ||
        expected.rfind("ptr<", 0) == 0 || expected.rfind("ref<", 0) == 0)
      return nullptr;
    const auto &enums = storage_schemas_->enums.exact(class_metadata_->enums);
    const auto found = enums.find(expected);
    if (found == enums.end()) return nullptr;
    if (!found->second || storage_schemas_->records.exact(class_metadata_->structs).count(expected))
      throw std::runtime_error("enum array requires one exact declared element schema");
    return found->second;
  };
  const auto object_array_schema = [&](const std::string &type) -> const nil_struct_def * {
    if (!class_metadata_ || contains_binding_cell_type(type)) return nullptr;
    const auto expected = canonical_array_type(type);
    const bool reference = expected.rfind("ref<", 0) == 0 && expected.back() == '>';
    const auto nominal = reference ? expected.substr(4, expected.size() - 5) : expected;
    if (is_array_tuple_type(nominal) ||
        (!reference && !find_nil_class(*class_metadata_, nominal))) return nullptr;
    const auto &records = storage_schemas_->records.exact(class_metadata_->structs);
    const auto found = records.find(nominal);
    if (found == records.end()) return nullptr;
    if (!found->second || storage_schemas_->enums.exact(class_metadata_->enums).count(nominal))
      throw std::runtime_error("object array requires one exact declared element schema");
    return found->second;
  };
  const auto array_default_value = [&](const HeapBlock &block) -> Value {
    if (block.element_type == "anything")
      throw std::runtime_error("anything array read is out of bounds or uninitialized");
    if (is_array_tuple_type(block.element_type))
      throw std::runtime_error("tuple array read is out of bounds or has an invalid handle");
    if (record_array_schema(block.element_type))
      throw std::runtime_error("record array read is out of bounds or uninitialized");
    if (enum_array_schema(block.element_type))
      throw std::runtime_error("enum array read is out of bounds or uninitialized");
    if (object_array_schema(block.element_type))
      throw std::runtime_error("object array read is out of bounds or uninitialized");
    if (is_array_storage_type(block.element_type))
      throw std::runtime_error("nested array read is out of bounds or uninitialized");
    // Match intrinsic metadata normalization for supported scalar types.
    // Keep the original block metadata intact: nominal aggregate names are
    // case-sensitive even though built-in scalar aliases are normalized here.
    const auto element = canonical_array_scalar(block.element_type);
    if (element == "text")
      return std::string{};
    if (element == "f64" || element == "f32")
      return 0.0;
    return int64_t(0);
  };
  const auto validate_tuple_schema = [&](const auto &self, const std::string &type,
                                          const std::string &operation,
                                          unsigned depth) -> const nil_struct_def * {
    const auto shape = array_tuple_elements(type);
    const auto reject = [&]() {
      throw std::runtime_error(operation + ": requires an exact declared tuple schema for '" + type + "'");
    };
    if (!shape || depth >= 64 || !class_metadata_)
      reject();
    const auto &records = storage_schemas_->records.exact(class_metadata_->structs);
    const auto found = records.find(canonical_array_type(type));
    const auto *schema = found == records.end() ? nullptr : found->second;
    if (!schema || schema->fields.size() != shape->size() ||
        std::find(schema->annotations.begin(), schema->annotations.end(), "@nil_tuple") == schema->annotations.end())
      reject();
    for (std::size_t index = 0; index < shape->size(); ++index) {
      if (schema->fields[index].first != std::to_string(index) ||
          canonical_array_type(schema->fields[index].second) != (*shape)[index])
        reject();
      if (is_array_tuple_type((*shape)[index]))
        (void)self(self, (*shape)[index], operation, depth + 1);
    }
    return schema;
  };
  // A zero-length literal still establishes a typed mutable array. Prove its
  // declared element schema without requiring a fabricated record value. Keep
  // the interpreter's wider reference/class surface independent from the
  // native element ABI; enums and nested arrays share exact metadata checks.
  const auto validate_array_element_schema = [&](const auto &self,
      const std::string &written, const std::string &operation, unsigned depth) -> void {
    const auto reject = [&]() {
      throw std::runtime_error(operation +
          ": array element requires one exact declared schema for '" + written + "'");
    };
    if (depth >= 64) reject();
    const auto compact = canonical_dynamic_type(written);
    if (compact == "$integer" || compact == "any") return;
    if (compact.size() > 2 && compact.compare(compact.size() - 2, 2, "[]") == 0) {
      self(self, compact.substr(0, compact.size() - 2), operation, depth + 1);
      return;
    }
    // Callable storage retains its existing signature/provenance validation.
    if (compact.rfind("fn(", 0) == 0) return;
    const auto type = canonical_array_type(compact);
    const auto scalar = canonical_array_scalar(type);
    if (scalar == "i8" || scalar == "i16" || scalar == "i32" || scalar == "i64" ||
        scalar == "u8" || scalar == "u16" || scalar == "u32" || scalar == "u64" ||
        scalar == "isize" || scalar == "usize" || scalar == "f32" || scalar == "f64" ||
        scalar == "bool" || scalar == "char" || scalar == "text" || scalar == "anything")
      return;
    if (const auto elements = array_tuple_elements(type)) {
      (void)validate_tuple_schema(validate_tuple_schema, type, operation, depth);
      for (const auto &element : *elements)
        self(self, element, operation + " tuple element", depth + 1);
      return;
    }
    const auto open = type.find('<');
    if (open != std::string::npos) {
      const auto container = type.substr(0, open);
      if (container == "array" || container == "ptr" || container == "ref" ||
          container == "mut_ref" || container == "slice" || container == "owned") {
        const auto arguments = array_tuple_elements("tuple<" +
            type.substr(open + 1, type.size() - open - 2) + ">");
        if (!arguments || arguments->size() != 1) reject();
        if (container == "ref") {
          if (!object_array_schema(type)) reject();
          return;
        }
        if (container != "ptr" || arguments->front() != "void")
          self(self, arguments->front(), operation, depth + 1);
        return;
      }
    }
    if (!class_metadata_) reject();
    const auto &records = storage_schemas_->records.exact(class_metadata_->structs);
    const auto &enums = storage_schemas_->enums.exact(class_metadata_->enums);
    const auto record = records.find(type);
    const auto enumeration = enums.find(type);
    if ((record == records.end()) == (enumeration == enums.end()) ||
        (record != records.end() && !record->second) ||
        (enumeration != enums.end() && !enumeration->second)) reject();
  };
  std::unordered_map<const StructData *, std::unordered_set<const nil_struct_def *>>
      validated_storage_objects;
  const auto validate_tuple_value = [&](const auto &self, const Value &value,
                                         const std::string &type,
                                         const std::string &operation,
                                         unsigned depth) -> void {
    const auto expected = canonical_dynamic_type(type);
    const auto reject = [&]() {
      throw std::runtime_error(operation + ": expected a fully initialized value of exact type '" + type + "'");
    };
    if (depth >= 64) reject();
    if (expected == "anything") {
      const auto *boxed = std::get_if<BoxedValue>(&value);
      if (!boxed || !boxed->box || !class_metadata_) reject();
      validate_nil_dynamic_type(*class_metadata_, boxed->box->type_name);
      self(self, boxed->box->value, boxed->box->type_name, operation, depth + 1);
      return;
    }
    if (expected.rfind("fn(", 0) == 0) {
      const auto *name = std::get_if<std::string>(&value);
      const auto function = name ? functions_.find(*name) : functions_.end();
      if (function == functions_.end()) reject();
      std::string actual = "fn(";
      for (const auto &parameter : function->second.parameter_types) {
        if (actual.size() != 3) actual += ',';
        actual += canonical_dynamic_type(parameter);
      }
      actual += ")->" + canonical_dynamic_type(function->second.return_type);
      if (actual != canonical_dynamic_type(type)) reject();
      return;
    }
    if (expected == "text") {
      if (!std::holds_alternative<std::string>(value)) reject();
      return;
    }
    if (expected == "f64" || expected == "f32") {
      const auto *floating = std::get_if<double>(&value);
      if (!floating || (expected == "f32" && !binary32_is_canonical(*floating))) reject();
      return;
    }
    if (expected == "i32" || expected == "i64" || expected == "u8" || expected == "bool") {
      const auto *integer = std::get_if<int64_t>(&value);
      if (!integer || (expected == "i32" && (*integer < INT32_MIN || *integer > INT32_MAX)) ||
          (expected == "u8" && (*integer < 0 || *integer > 255)) ||
          (expected == "bool" && *integer != 0 && *integer != 1)) reject();
      return;
    }
    if (expected.rfind("ptr<", 0) == 0) {
      const auto *pointer = std::get_if<int64_t>(&value);
      if (!pointer) reject();
      if (*pointer == 0) return; // A null raw pointer remains a valid stored value.
      const auto location = findHeapPointer(*pointer, true);
      const auto element = expected.substr(4, expected.size() - 5);
      if (!location || canonical_array_type(location->block->type_name) != element) reject();
      for (const auto &scope : owned_scopes_)
        for (const auto &slot : scope.slots)
          if (slot.second == location->base)
            throw std::runtime_error(operation + ": affine owned pointers cannot escape through anything");
      return;
    }
    if (expected.rfind("array<", 0) == 0) {
      const auto *handle = std::get_if<ArrayHandle>(&value);
      if (!handle) reject();
      const auto found = heap_.find(handle->address);
      // File/random byte arrays use compact byte storage instead of scalar
      // Value slots. They retain the same exact array<u8> language identity.
      // Do not admit raw u8 pointer allocations or any other array element.
      if (found != heap_.end() && expected == "array<u8>" &&
          found->second.compact_bytes() && found->second.data.empty() &&
          found->second.element_count == found->second.byte_data.size())
        return;
      if (found == heap_.end() || found->second.type_name != "array" ||
          "array<" + canonical_array_type(found->second.element_type) + ">" != expected) reject();
      return;
    }
    if (!class_metadata_) reject();
    if (const auto *enumeration = storage_schemas_->enums.resolve(class_metadata_->enums, expected)) {
      const auto *item = std::get_if<EnumValue>(&value);
      if (!item) reject();
      const auto tag = canonical_variant_name(item->variant_name);
      const auto separator = tag.rfind("::");
      const auto owner = separator == std::string::npos ? std::string{} : tag.substr(0, separator);
      const auto concrete = item->type_name.empty() ? owner : item->type_name;
      if (concrete.empty() || storage_schemas_->enums.resolve(class_metadata_->enums, concrete) != enumeration) reject();
      auto schema_owner = canonical_array_type(enumeration->name);
      if (owner.find('<') == std::string::npos) {
        const auto generic = schema_owner.find('<');
        if (generic != std::string::npos) schema_owner.resize(generic);
      }
      const auto suffix = "::" + owner;
      if (!owner.empty() && owner != schema_owner &&
          (schema_owner.size() <= suffix.size() ||
           schema_owner.compare(schema_owner.size() - suffix.size(), suffix.size(), suffix) != 0)) reject();
      const auto variant_name = separator == std::string::npos ? tag : tag.substr(separator + 2);
      const auto variant = std::find_if(enumeration->variants.begin(), enumeration->variants.end(),
          [&](const auto &candidate) { return candidate.name == variant_name; });
      if (variant == enumeration->variants.end()) reject();
      std::vector<std::string> payload_types;
      const auto &payload = variant->associated_type;
      if (!payload.empty()) {
        if (payload.front() == '(' && payload.back() == ')') {
          const auto parts = array_tuple_elements("tuple<" + payload.substr(1, payload.size() - 2) + ">");
          if (!parts) reject();
          payload_types = *parts;
        } else payload_types.push_back(payload);
      }
      if (payload_types.size() != item->payloads.size()) reject();
      for (std::size_t index = 0; index < payload_types.size(); ++index)
        std::visit([&](const auto &stored) {
          using Payload = std::decay_t<decltype(stored)>;
          if constexpr (std::is_same_v<Payload, std::shared_ptr<EnumValue>>) {
            if (!stored) reject();
            self(self, Value(*stored), payload_types[index], operation, depth + 1);
          } else self(self, Value(stored), payload_types[index], operation, depth + 1);
        }, item->payloads[index]);
      return;
    }
    auto nominal = expected;
    if (nominal.rfind("ref<", 0) == 0 && nominal.back() == '>')
      nominal = nominal.substr(4, nominal.size() - 5);
    const auto *schema = is_array_tuple_type(nominal)
        ? validate_tuple_schema(validate_tuple_schema, nominal, operation, depth)
        : storage_schemas_->records.resolve(class_metadata_->structs, nominal);
    const auto *object = std::get_if<StructValue>(&value);
    if (!schema || !object || !object->data) reject();
    const auto *actual_schema = storage_schemas_->records.resolve(class_metadata_->structs, object->type_name);
    if (find_nil_class(*class_metadata_, nominal)) {
      validateClassValue(value, expected);
      if (!actual_schema) reject();
      schema = actual_schema;
    } else if (actual_schema != schema) reject();
    // Repeated references to the same object and schema preserve aliasing and
    // terminate recursion. An embedding caller can present the same backing
    // data through different nominal wrappers; each schema must be checked.
    // Class ancestor views resolve to the actual schema above.
    if (!validated_storage_objects[object->data.get()].insert(schema).second) return;
    const auto &data = *object->data;
    if (data.fields.size() + data.array_fields.size() + data.string_fields.size() +
        data.double_fields.size() + data.struct_fields.size() + data.enum_fields.size() +
        data.anything_fields.size() != schema->fields.size()) reject();
    for (const auto &[field, field_type] : schema->fields) {
      std::optional<Value> stored;
      const auto take = [&](const auto &fields) {
        if (const auto found = fields.find(field); found != fields.end()) {
          if (stored) reject();
          using Stored = std::decay_t<decltype(found->second)>;
          if constexpr (std::is_same_v<Stored, std::shared_ptr<StructValue>>) {
            if (!found->second) reject();
            stored = Value(*found->second);
          } else stored = Value(found->second);
        }
      };
      take(data.fields); take(data.array_fields); take(data.string_fields);
      take(data.double_fields); take(data.struct_fields); take(data.enum_fields); take(data.anything_fields);
      if (!stored) reject();
      self(self, *stored, field_type, operation, depth + 1);
    }
  };
  const auto canonical_pointer_value =
      [&](const HeapBlock &block, const Value &value,
         const std::string &operation) -> Value {
    const auto *record_schema = block.type_name == "array"
        ? record_array_schema(block.element_type) : nullptr;
    const auto *enum_schema = block.type_name == "array"
        ? enum_array_schema(block.element_type) : nullptr;
    const auto *object_schema = block.type_name == "array"
        ? object_array_schema(block.element_type) : nullptr;
    const bool nested = block.type_name == "array" && is_array_storage_type(block.element_type);
    if (block.type_name == "array" && (is_array_tuple_type(block.element_type) ||
        block.element_type == "anything" || record_schema || enum_schema || object_schema || nested)) {
      if (record_schema) {
        const auto *object = std::get_if<StructValue>(&value);
        if (!object || record_array_schema(object->type_name) != record_schema)
          throw std::runtime_error(operation + ": record array requires its exact declared element type");
      }
      if (enum_schema) {
        const auto *variant = std::get_if<EnumValue>(&value);
        auto actual = variant ? variant->type_name : std::string{};
        if (variant && actual.empty()) {
          const auto tag = canonical_variant_name(variant->variant_name);
          const auto separator = tag.rfind("::");
          if (separator != std::string::npos) actual = tag.substr(0, separator);
        }
        if (!variant || actual.empty() || enum_array_schema(actual) != enum_schema)
          throw std::runtime_error(operation + ": enum array requires its exact declared element type");
      }
      auto expected = block.element_type;
      // Preserve legacy postfix metadata while storing a checked ArrayHandle.
      if (nested && expected.size() > 2 && expected.compare(expected.size() - 2, 2, "[]") == 0)
        expected = "array<" + expected.substr(0, expected.size() - 2) + ">";
      validate_tuple_value(validate_tuple_value, value, expected, operation, 0);
      return value;
    }
    const std::string storage_type = canonical_array_scalar(
        block.type_name == "array" ? block.element_type : block.type_name);
    if (storage_type == "f64" || storage_type == "f32") {
      const auto *floating = std::get_if<double>(&value);
      if (!floating || (storage_type == "f32" && !binary32_is_canonical(*floating)))
        throw std::runtime_error(operation + (storage_type == "f64"
            ? ": expected an f64 value" : ": expected an exact f32 value"));
      return value;
    }
    if (storage_type == "text") {
      if (!std::holds_alternative<std::string>(value))
        throw std::runtime_error(operation + ": expected a text value");
      return value;
    }
    if (storage_type != "bytes" && storage_type != "u8" &&
        storage_type != "bool" && storage_type != "i32" &&
        storage_type != "i64")
      return value;

    const auto *integer = std::get_if<int64_t>(&value);
    if (!integer)
      throw std::runtime_error(operation + ": expected an integer value");
    if (storage_type == "bytes" || storage_type == "u8")
      return static_cast<int64_t>(static_cast<std::uint8_t>(*integer));
    if (storage_type == "bool") {
      if (*integer != 0 && *integer != 1)
        throw std::runtime_error(operation + ": boolean values must be exactly 0 or 1");
      return *integer;
    }
    if (storage_type == "i32") {
      const std::uint64_t low_word =
          static_cast<std::uint64_t>(*integer) & 0xffff'ffffULL;
      return low_word >= 0x8000'0000ULL
                 ? static_cast<int64_t>(low_word) - 0x1'0000'0000LL
                 : static_cast<int64_t>(low_word);
    }
    return *integer;
  };
  const auto validate_global_value = [&](const Value &value) {
    if (instr.args.size() != 2)
      return;
    const auto &type = instr.args[1];
    if (type == "anything" || is_scalar_array_global_storage_type(type) ||
        has_nominal_global_storage_syntax(type)) {
      if (has_nominal_global_storage_syntax(type)) {
        if (!class_metadata_)
          throw std::runtime_error("global storage requires exact module type metadata");
        // Nominal globals are an interpreter contract. Their serialized
        // spelling must identify a declared schema, never infer one from a
        // suffix, an opaque integer, or a borrowed storage handle.
        validate_nil_dynamic_type(*class_metadata_, type, true);
        const auto exact = canonical_dynamic_type(type);
        const auto structures = std::count_if(class_metadata_->structs.begin(), class_metadata_->structs.end(),
            [&](const auto &schema) { return canonical_dynamic_type(schema.name) == exact; });
        const auto enumerations = std::count_if(class_metadata_->enums.begin(), class_metadata_->enums.end(),
            [&](const auto &schema) { return canonical_dynamic_type(schema.name) == exact; });
        if (structures + enumerations != 1)
          throw std::runtime_error("global storage requires one exact declared nominal schema");
      }
      validate_tuple_value(validate_tuple_value, value, type, "global storage", 0);
      return;
    }
    const auto *integer = std::get_if<int64_t>(&value);
    bool valid = type == "text" ? std::holds_alternative<std::string>(value)
                 : type == "f64" ? std::holds_alternative<double>(value)
                 : type == "f32" ? (std::holds_alternative<double>(value) &&
                                      binary32_is_canonical(std::get<double>(value)))
                 : integer != nullptr;
    if (valid && integer) {
      valid = (type != "bool" || (*integer == 0 || *integer == 1)) &&
          (type != "u8" || (*integer >= 0 && *integer <= 255)) &&
          (type != "i32" || (*integer >= INT32_MIN && *integer <= INT32_MAX));
    }
    if (!valid)
      throw std::runtime_error("Global '" + instr.args[0] +
                               "' value does not match storage type '" + type + "'");
  };
  const auto enum_payload_types = [](const std::string &raw) {
    const auto type = canonical_dynamic_type(raw);
    if (type.empty() || type == "void") return std::vector<std::string>{};
    if (type.front() == '(' && type.back() == ')') {
      const auto parts = array_tuple_elements("tuple<" + type.substr(1, type.size() - 2) + ">");
      if (!parts) throw std::runtime_error("enum operation has malformed payload metadata");
      return *parts;
    }
    return std::vector<std::string>{type};
  };
  const auto requires_provenance = [&](const std::string &type) {
    if (!class_metadata_) return false;
    const auto known = provenance_type_cache_.find(type);
    if (known != provenance_type_cache_.end()) return known->second;
    const bool required = nil_type_requires_provenance(*class_metadata_, type);
    provenance_type_cache_.emplace(type, required);
    return required;
  };
  const auto validate_provenance_enum = [&](const Value &value, const std::string &type,
                                           const std::string &payload, std::size_t count,
                                           const std::string &operation) {
    const auto reject = [&]() {
      throw std::runtime_error(operation + ": requires its exact declared enum, live variant and payload types");
    };
    if (!class_metadata_) reject();
    const auto exact = canonical_dynamic_type(type);
    const nil_enum_def *schema = nullptr;
    for (const auto &candidate : class_metadata_->enums) {
      if (canonical_dynamic_type(candidate.name) != exact) continue;
      if (schema) reject();
      schema = &candidate;
    }
    const auto *item = std::get_if<EnumValue>(&value);
    if (!schema || !item || canonical_dynamic_type(item->type_name) != exact) reject();
    validate_nil_dynamic_type(*class_metadata_, exact, true);
    const auto tag = canonical_variant_name(item->variant_name);
    const auto separator = tag.rfind("::");
    const auto name = separator == std::string::npos ? tag : tag.substr(separator + 2);
    const nil_enum_def::variant *variant = nullptr;
    for (const auto &candidate : schema->variants) {
      if (candidate.name != name) continue;
      if (variant) reject();
      variant = &candidate;
    }
    if (!variant || item->payloads.size() != count) reject();
    const auto requested = enum_payload_types(payload);
    const auto declared = enum_payload_types(variant->associated_type);
    if (requested.size() != count || requested != declared) reject();
    // The actual tag selects the payload layout. Metadata for another variant
    // must never turn a scalar or another class into a checked receiver.
    validate_tuple_value(validate_tuple_value, value, exact, operation, 0);
  };
  switch (instr.op) {
  case Opcode::PUSH_CONST_STR:
    pushStack(constants_.at(instr.args[0]));
    break;
  case Opcode::PUSH_CONST:
    // A hexadecimal integer may contain e/E as a digit, so determine its
    // radix before treating exponent characters as a floating-point marker.
    if (is_floating_literal_spelling(instr.args[0])) {
      double value = 0.0;
      if (const auto *message = parse_floating_literal(instr.args[0], value))
        throw std::runtime_error(std::string(message) + ": " + instr.args[0]);
      pushStack(value);
    } else {
      const std::string &literal = instr.args[0];
      const bool hexadecimal = has_hexadecimal_integer_prefix(literal);
      std::size_t consumed = 0;
      const auto value = std::stoll(literal, &consumed, hexadecimal ? 0 : 10);
      if (consumed != literal.size())
        throw std::runtime_error("Invalid numeric literal: " + literal);
      pushStack(static_cast<int64_t>(value));
    }
    break;
  case Opcode::LOAD_LOCAL:
    // Look up locals in the current call frame. If the local doesn't
    // exist a runtime error will be thrown by `getLocal`.
    pushStack(getLocal(instr.args[0]));
    break;
  case Opcode::STORE_LOCAL:
    // Store into the current frame's local mapping.
    setLocal(instr.args[0], popStack());
    break;
  case Opcode::LOAD_GLOBAL:
    // Load from global storage
    {
      auto it = globals_.find(instr.args[0]);
      if (it != globals_.end()) {
        validate_global_value(it->second);
        pushStack(it->second);
      } else {
        throw std::runtime_error("Global not found: " + instr.args[0]);
      }
    }
    break;
  case Opcode::STORE_GLOBAL: {
    auto value = popStack();
    validate_global_value(value);
    globals_[instr.args[0]] = std::move(value);
    break;
  }
  case Opcode::BOX_ANY: {
    if (instr.args.size() != 1 || !class_metadata_)
      throw std::runtime_error("BOX_ANY requires exact module type metadata");
    validate_nil_dynamic_type(*class_metadata_, instr.args[0]);
    const auto value = popStack();
    validate_tuple_value(validate_tuple_value, value, instr.args[0], "BOX_ANY", 0);
    pushStack(BoxedValue{std::make_shared<const DynamicBox>(instr.args[0], value)});
    break;
  }
  case Opcode::UNBOX_ANY:
  case Opcode::IS_ANY_TYPE: {
    if (instr.args.size() != 1 || !class_metadata_)
      throw std::runtime_error("dynamic extraction requires exact module type metadata");
    validate_nil_dynamic_type(*class_metadata_, instr.args[0]);
    const auto value = popStack();
    const auto *boxed = std::get_if<BoxedValue>(&value);
    if (!boxed || !boxed->box)
      throw std::runtime_error("dynamic operation requires an initialized anything value");
    validate_tuple_value(validate_tuple_value, value, "anything", "dynamic operation", 0);
    const bool matches = boxed->box->type_name == instr.args[0];
    if (instr.op == Opcode::IS_ANY_TYPE) pushStack(int64_t(matches));
    else {
      if (!matches)
        throw std::runtime_error("anything contains '" + boxed->box->type_name +
                                 "', cannot extract '" + instr.args[0] + "'");
      pushStack(boxed->box->value);
    }
    break;
  }
  case Opcode::CLASS_UPCAST: {
    if (!class_metadata_ || instr.args.size() != 1)
      throw std::runtime_error("CLASS_UPCAST requires explicit class metadata");
    auto value = popStack();
    auto *object = std::get_if<StructValue>(&value);
    if (!object || !nil_class_assignable(*class_metadata_, instr.args[0], object->static_class_view) ||
        !nil_class_assignable(*class_metadata_, object->static_class_view, object->type_name))
      throw std::runtime_error("CLASS_UPCAST requires a valid ancestor view of a class handle");
    object->static_class_view = instr.args[0];
    pushStack(value);
    break;
  }
  case Opcode::CALL_METHOD: {
    if (!class_metadata_ || instr.args.size() != 3)
      throw std::runtime_error("CALL_METHOD requires explicit class metadata");
    const auto count = static_cast<std::size_t>(std::stoull(instr.args[2]));
    requireStackValues(count, "CALL_METHOD");
    const auto slot = resolve_nil_class_method(*class_metadata_, instr.args[0], instr.args[1]);
    if (!slot.method || count != slot.method->parameter_types.size() + 1)
      throw std::runtime_error("CALL_METHOD has an invalid virtual slot or signature");
    const bool reference = slot.method->receiver_type.rfind("ref<", 0) == 0;
    auto &receiver = stack_[stack_.size() - count];
    validateClassValue(receiver, reference ? "ref<" + instr.args[0] + ">" : instr.args[0]);
    auto *object = std::get_if<StructValue>(&receiver);
    if (!object) throw std::runtime_error("CALL_METHOD receiver is not a class handle");
    const auto target = slot.method->is_virtual
        ? resolve_nil_class_method(*class_metadata_, object->type_name, instr.args[1]) : slot;
    if (!target.method || target.method->is_abstract || target.method->implementation.empty())
      throw std::runtime_error("CALL_METHOD dynamic class has no concrete implementation");
    const auto function = functions_.find(target.method->implementation);
    if (function == functions_.end() || function->second.param_count != count)
      throw std::runtime_error("CALL_METHOD implementation is unavailable");
    // Internal dispatch changes the callee's view to its declaring owner only;
    // the original alias and immutable dynamic identity remain untouched.
    object->static_class_view = target.method->receiver_type;
    pushFrame(target.method->implementation, pc_, count);
    pc_ = function->second.entry_pc;
    break;
  }
  case Opcode::CALL: {
    std::string fn_name = instr.args[0];
    int arg_count = std::stoi(instr.args[1]);

    // Source callbacks use a dedicated scratch slot. An unrelated local
    // whose spelling matches a mangled direct target cannot redirect it.
    std::string actual_fn_name = fn_name;
    auto function = functions_.find(fn_name);
    if (function == functions_.end() && hasLocal(fn_name)) {
      const Value fn_value = getLocal(fn_name);
      if (const auto *name = std::get_if<std::string>(&fn_value)) {
        actual_fn_name = *name;
        function = functions_.find(actual_fn_name);
        if (function != functions_.end()) {
          const auto &annotations = program_[function->second.entry_pc].function_annotations;
          if (std::find(annotations.begin(), annotations.end(), nil_direct_only_annotation) !=
              annotations.end())
            throw std::runtime_error("CALL: function '" + actual_fn_name +
                                     "' requires a checked direct call");
        }
      }
    }
    if (function != functions_.end()) {
      if (arg_count < 0 ||
          static_cast<size_t>(arg_count) != function->second.param_count) {
        throw std::runtime_error(
            "CALL: function '" + actual_fn_name + "' expects " +
            std::to_string(function->second.param_count) + " arguments, got " +
            std::to_string(arg_count));
      }
      pushFrame(actual_fn_name, pc_, static_cast<size_t>(arg_count));
      pc_ = function->second.entry_pc;
      break;
    }
    if (actual_fn_name != fn_name)
      throw std::runtime_error("CALL: unknown function " + actual_fn_name);

    // Legacy builtins have no parsed-function metadata, so validate their
    // operand counts before any handler indexes or pops the argument list.
    validate_builtin_call_arity(fn_name, arg_count);
    if (arg_count < 0)
      throw std::runtime_error("CALL: argument count must not be negative");
    requireStackValues(static_cast<size_t>(arg_count), "CALL " + fn_name);

    if (live_builtin(fn_name)) {
      auto result = live_generation_;
      if (fn_name == "__nil_live_run") result = live_run_;
      if (fn_name == "__nil_live_is_enabled") result = live_generation_ != 0;
      pushStack(std::int64_t(result));
      break;
    }

    const bool is_println = builtin_writes_line(fn_name);
    const bool is_write = builtin_writes_text(fn_name);
    if (fn_name == "panic" || fn_name == "ny__lang__core__panic") {
      const Value message_value = popStack();
      const auto *message = std::get_if<std::string>(&message_value);
      if (message == nullptr)
        throw std::runtime_error("panic: message must be text");
      throw std::runtime_error("panic: " + *message);
    }
    if (is_println || is_write) {
      auto &output = outputStream();
      for (int i = 0; i < arg_count; ++i) {
        Value v = popStack();
        if (std::holds_alternative<std::string>(v)) {
          output << std::get<std::string>(v);
          if (is_println)
            output << std::endl;
        } else if (std::holds_alternative<int64_t>(v)) {
          output << std::get<int64_t>(v);
          if (is_println)
            output << std::endl;
        } else if (std::holds_alternative<double>(v)) {
          output << std::get<double>(v);
          if (is_println)
            output << std::endl;
        } else {
          if (std::holds_alternative<StructValue>(v)) {
            output << "[Struct]";
          } else {
            output << "[Value]";
          }
          if (is_println)
            output << std::endl;
        }
      }
      break;
    }

    // Built-in: core stdlib interpreted mode builtins
    // core__to_string(n: i32) -> text
    if (fn_name == "core__to_string") {
      Value v = popStack();
      std::string result;
      if (std::holds_alternative<int64_t>(v))
        result = std::to_string(std::get<int64_t>(v));
      else if (std::holds_alternative<double>(v))
        result = std::to_string(std::get<double>(v));
      else if (std::holds_alternative<std::string>(v))
        result = std::get<std::string>(v);
      else
        result = "[value]";
      pushStack(result);
      break;
    }
    // core__to_string overloads: i64, f64
    // NY-003: use ostringstream for f64 to avoid std::to_string's fixed 6
    // decimal places ("0.850000" → "0.85"). Also handles f64_to_str alias.
    if (fn_name == "core__to_string_i64" || fn_name == "core__to_string_f64" ||
        fn_name == "f64_to_str" || fn_name.find("__f64_to_str") != std::string::npos) {
      Value v = popStack();
      std::string result;
      if (std::holds_alternative<int64_t>(v))
        result = std::to_string(std::get<int64_t>(v));
      else if (std::holds_alternative<double>(v)) {
        std::ostringstream oss;
        oss << std::get<double>(v);
        result = oss.str();
      } else
        result = "[value]";
      pushStack(result);
      break;
    }

    // Built-in: vm__get_address (Unsafe pointer resolution)
    // Note: The function is defined in engine_vulkan, so it is mangled.
    if (fn_name.find("vm__get_address") != std::string::npos) {
      Value v = popStack();
      int64_t result = 0;
      if (std::holds_alternative<int64_t>(v) || std::holds_alternative<ArrayHandle>(v)) {
        const auto *array = std::get_if<ArrayHandle>(&v);
        int64_t handle = array ? array->address : std::get<int64_t>(v);
        if (handle != 0) {
          auto it = heap_.find(handle);
          if (it != heap_.end() && (array || it->second.type_name != "array")) {
            if (it->second.type_name == "string") {
              result = reinterpret_cast<int64_t>(it->second.byte_data.data());
            } else {
              result = reinterpret_cast<int64_t>(it->second.data.data());
            }
          } else {
            // Not found in heap? Maybe it is already a pointer? or invalid
            // For now return handle (consistent with resolve behavior)
            result = handle;
          }
        }
      }
      pushStack(result);
      break;
    }

    // Note: Mimic and other stdlib functions are now handled via INTEROP_CALL
    // opcode The hardcoded handlers have been removed in favor of the generic
    // FFI system

    // Built-in: String method dispatch
    // String__len(self: text) -> i64
    if (fn_name == "String__len") {
      std::vector<Value> args;
      for (int i = 0; i < arg_count; ++i) args.push_back(popStack());
      std::reverse(args.begin(), args.end());
      std::string s = std::holds_alternative<std::string>(args[0])
                          ? std::get<std::string>(args[0])
                          : "";
      pushStack((int64_t)s.size());
      break;
    }
    // String__length(self: text) -> i64  [alias for String__len]
    if (fn_name == "String__length") {
      std::vector<Value> args;
      for (int i = 0; i < arg_count; ++i) args.push_back(popStack());
      std::reverse(args.begin(), args.end());
      std::string s = std::holds_alternative<std::string>(args[0])
                          ? std::get<std::string>(args[0])
                          : "";
      pushStack((int64_t)s.size());
      break;
    }
    // String__substr(self: text, start: i64, len: i64) -> text
    if (fn_name == "String__substr") {
      std::vector<Value> args;
      for (int i = 0; i < arg_count; ++i) args.push_back(popStack());
      std::reverse(args.begin(), args.end());
      std::string s = std::holds_alternative<std::string>(args[0])
                          ? std::get<std::string>(args[0])
                          : "";
      int64_t start = std::holds_alternative<int64_t>(args[1])
                          ? std::get<int64_t>(args[1])
                          : 0;
      int64_t len = std::holds_alternative<int64_t>(args[2])
                        ? std::get<int64_t>(args[2])
                        : 0;
      if (start < 0) start = 0;
      if (start >= (int64_t)s.size()) {
        pushStack(std::string(""));
        break;
      }
      if (len < 0) len = 0;
      if (len > (int64_t)s.size() - start) len = (int64_t)s.size() - start;
      pushStack(s.substr((size_t)start, (size_t)len));
      break;
    }
    // String__contains(self: text, needle: text) -> bool (i64 0/1)
    if (fn_name == "String__contains") {
      std::vector<Value> args;
      for (int i = 0; i < arg_count; ++i) args.push_back(popStack());
      std::reverse(args.begin(), args.end());
      std::string s = std::holds_alternative<std::string>(args[0])
                          ? std::get<std::string>(args[0])
                          : "";
      std::string needle = std::holds_alternative<std::string>(args[1])
                               ? std::get<std::string>(args[1])
                               : "";
      pushStack((int64_t)(s.find(needle) != std::string::npos ? 1 : 0));
      break;
    }
    // String__starts_with(self: text, prefix: text) -> bool (i64 0/1)
    if (fn_name == "String__starts_with") {
      std::vector<Value> args;
      for (int i = 0; i < arg_count; ++i) args.push_back(popStack());
      std::reverse(args.begin(), args.end());
      std::string s = std::holds_alternative<std::string>(args[0])
                          ? std::get<std::string>(args[0])
                          : "";
      std::string prefix = std::holds_alternative<std::string>(args[1])
                               ? std::get<std::string>(args[1])
                               : "";
      bool result = s.size() >= prefix.size() &&
                    s.substr(0, prefix.size()) == prefix;
      pushStack((int64_t)(result ? 1 : 0));
      break;
    }
    // String__ends_with(self: text, suffix: text) -> bool (i64 0/1)
    if (fn_name == "String__ends_with") {
      std::vector<Value> args;
      for (int i = 0; i < arg_count; ++i) args.push_back(popStack());
      std::reverse(args.begin(), args.end());
      std::string s = std::holds_alternative<std::string>(args[0])
                          ? std::get<std::string>(args[0])
                          : "";
      std::string suffix = std::holds_alternative<std::string>(args[1])
                               ? std::get<std::string>(args[1])
                               : "";
      bool result = s.size() >= suffix.size() &&
                    s.substr(s.size() - suffix.size()) == suffix;
      pushStack((int64_t)(result ? 1 : 0));
      break;
    }

    // String__find(self: text, needle: text, from_pos: i64) -> i64
    if (fn_name == "String__find") {
      std::vector<Value> args;
      for (int i = 0; i < arg_count; ++i) args.push_back(popStack());
      std::reverse(args.begin(), args.end());
      std::string s = std::holds_alternative<std::string>(args[0]) ? std::get<std::string>(args[0]) : "";
      std::string needle = args.size() > 1 && std::holds_alternative<std::string>(args[1]) ? std::get<std::string>(args[1]) : "";
      int64_t from = args.size() > 2 && std::holds_alternative<int64_t>(args[2]) ? std::get<int64_t>(args[2]) : 0;
      if (from < 0) from = 0;
      auto pos = s.find(needle, (size_t)from);
      pushStack(pos == std::string::npos ? (int64_t)-1 : (int64_t)pos);
      break;
    }
    // String__substring(self: text, start: i64, len: i64) -> text
    if (fn_name == "String__substring") {
      std::vector<Value> args;
      for (int i = 0; i < arg_count; ++i) args.push_back(popStack());
      std::reverse(args.begin(), args.end());
      std::string s = std::holds_alternative<std::string>(args[0]) ? std::get<std::string>(args[0]) : "";
      int64_t start = args.size() > 1 && std::holds_alternative<int64_t>(args[1]) ? std::get<int64_t>(args[1]) : 0;
      int64_t len   = args.size() > 2 && std::holds_alternative<int64_t>(args[2]) ? std::get<int64_t>(args[2]) : (int64_t)s.size();
      if (start < 0) start = 0;
      if (start >= (int64_t)s.size()) { pushStack(std::string("")); break; }
      if (len < 0) len = 0;
      if (len > (int64_t)s.size() - start) len = (int64_t)s.size() - start;
      pushStack(s.substr((size_t)start, (size_t)len));
      break;
    }
    // String__to_uppercase / String__to_lowercase
    if (fn_name == "String__to_uppercase" || fn_name == "String__to_upper") {
      std::vector<Value> args;
      for (int i = 0; i < arg_count; ++i) args.push_back(popStack());
      std::string s = std::holds_alternative<std::string>(args[0]) ? std::get<std::string>(args[0]) : "";
      std::transform(s.begin(), s.end(), s.begin(), ::toupper);
      pushStack(s);
      break;
    }
    if (fn_name == "String__to_lowercase" || fn_name == "String__to_lower") {
      std::vector<Value> args;
      for (int i = 0; i < arg_count; ++i) args.push_back(popStack());
      std::string s = std::holds_alternative<std::string>(args[0]) ? std::get<std::string>(args[0]) : "";
      std::transform(s.begin(), s.end(), s.begin(), ::tolower);
      pushStack(s);
      break;
    }
    // String__trim / String__trim_start / String__trim_end
    if (fn_name == "String__trim") {
      std::vector<Value> args;
      for (int i = 0; i < arg_count; ++i) args.push_back(popStack());
      std::string s = std::holds_alternative<std::string>(args[0]) ? std::get<std::string>(args[0]) : "";
      size_t st = s.find_first_not_of(" \t\r\n");
      size_t en = s.find_last_not_of(" \t\r\n");
      pushStack(st == std::string::npos ? std::string("") : s.substr(st, en - st + 1));
      break;
    }
    // String__replace(self: text, from: text, to: text) -> text
    if (fn_name == "String__replace") {
      std::vector<Value> args;
      for (int i = 0; i < arg_count; ++i) args.push_back(popStack());
      std::reverse(args.begin(), args.end());
      std::string s = std::holds_alternative<std::string>(args[0]) ? std::get<std::string>(args[0]) : "";
      std::string from = args.size() > 1 && std::holds_alternative<std::string>(args[1]) ? std::get<std::string>(args[1]) : "";
      std::string to = args.size() > 2 && std::holds_alternative<std::string>(args[2]) ? std::get<std::string>(args[2]) : "";
      if (!from.empty()) {
        size_t pos = 0;
        while ((pos = s.find(from, pos)) != std::string::npos) {
          s.replace(pos, from.size(), to);
          pos += to.size();
        }
      }
      pushStack(s);
      break;
    }
    // Capacity never materializes elements, changes length, or replaces a
    // stable array handle. Unlike legacy adapters, malformed inputs fail.
    if (fn_name == "array__reserve" || fn_name == "array__capacity") {
      std::vector<Value> args;
      for (int i = 0; i < arg_count; ++i) args.push_back(popStack());
      std::reverse(args.begin(), args.end());
      const auto *handle = std::get_if<ArrayHandle>(&args.at(0));
      const auto found = handle ? heap_.find(handle->address) : heap_.end();
      if (found == heap_.end() || !found->second.is_array())
        throw std::runtime_error("array capacity operation requires a typed array handle");
      auto &block = found->second;
      if (fn_name == "array__reserve") {
        const auto *minimum = std::get_if<std::int64_t>(&args.at(1));
        if (!minimum || *minimum < 0 ||
            *minimum > std::numeric_limits<std::int32_t>::max())
          throw std::runtime_error("array.reserve capacity must be between 0 and 2147483647");
        if (block.compact_bytes())
          block.byte_data.reserve(static_cast<std::size_t>(*minimum));
        else
          block.data.reserve(static_cast<std::size_t>(*minimum));
      } else {
        const auto capacity = block.compact_bytes() ? block.byte_data.capacity()
                                                    : block.data.capacity();
        if (capacity > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max()))
          throw std::runtime_error("array capacity exceeds the i32 range");
        pushStack(static_cast<std::int64_t>(capacity));
      }
      break;
    }
    // array__push(self: array<T> handle, elem: T) -> void
    if (fn_name == "array__push") {
      std::vector<Value> args;
      for (int i = 0; i < arg_count; ++i) args.push_back(popStack());
      std::reverse(args.begin(), args.end());
      if (args.size() >= 2 && std::holds_alternative<ArrayHandle>(args[0])) {
        int64_t handle = std::get<ArrayHandle>(args[0]).address;
        auto it = heap_.find(handle);
        if (it != heap_.end() && it->second.is_array()) {
          const auto prior = live_profile_ ? profileHeapBlockBytes(it->second) : 0;
          it->second.array_push(
              canonical_pointer_value(it->second, args[1], "array__push"));
          // Match the GC statistics' logical heap slots, independently of
          // Aperture's typed payload bytes. Charge only a successful append.
          account_heap_allocation(total_allocated_bytes_,
                                  heap_element_stride(it->second.type_name));
          if (live_profile_) {
            const auto current = profileHeapBlockBytes(it->second);
            if (current > prior)
              account_heap_allocation(live_allocations_.bytes, current - prior);
          }
          if (memory_profile_.enabled())
            memory_profile_.resize(
                reinterpret_cast<const void *>(static_cast<std::uintptr_t>(handle)),
                profileHeapBlockBytes(it->second));
        }
      }
      // A void call has no operand-stack result.
      break;
    }
    // array__get(self: array<T> handle, index: i64) -> T
    if (fn_name == "array__get") {
      std::vector<Value> args;
      for (int i = 0; i < arg_count; ++i) args.push_back(popStack());
      std::reverse(args.begin(), args.end());
      if (args.size() >= 2 && std::holds_alternative<ArrayHandle>(args[0])) {
        int64_t handle = std::get<ArrayHandle>(args[0]).address;
        int64_t idx = std::holds_alternative<int64_t>(args[1]) ? std::get<int64_t>(args[1]) : 0;
        auto it = heap_.find(handle);
        if (it != heap_.end() && it->second.is_array() &&
            idx >= 0 && idx < (int64_t)it->second.array_size()) {
          pushStack(canonical_pointer_value(it->second, it->second.array_get((size_t)idx), "array__get"));
        } else {
          pushStack(it != heap_.end() && it->second.is_array()
                        ? array_default_value(it->second) : Value(int64_t(0)));
        }
      } else {
        pushStack((int64_t)0);
      }
      break;
    }
    // array__len(self: array<T> handle) -> i64
    if (fn_name == "array__len") {
      std::vector<Value> args;
      for (int i = 0; i < arg_count; ++i) args.push_back(popStack());
      std::reverse(args.begin(), args.end());
      if (!args.empty() && std::holds_alternative<ArrayHandle>(args[0])) {
        int64_t handle = std::get<ArrayHandle>(args[0]).address;
        auto it = heap_.find(handle);
        if (it != heap_.end() && it->second.is_array()) {
          pushStack((int64_t)it->second.element_count);
        } else {
          pushStack((int64_t)0);
        }
      } else {
        pushStack((int64_t)0);
      }
      break;
    }
    // array__length(self: array<T> handle) -> i64  [alias for array__len]
    if (fn_name == "array__length") {
      std::vector<Value> args;
      for (int i = 0; i < arg_count; ++i) args.push_back(popStack());
      std::reverse(args.begin(), args.end());
      if (!args.empty() && std::holds_alternative<ArrayHandle>(args[0])) {
        int64_t handle = std::get<ArrayHandle>(args[0]).address;
        auto it = heap_.find(handle);
        if (it != heap_.end() && it->second.is_array()) {
          pushStack((int64_t)it->second.element_count);
        } else {
          pushStack((int64_t)0);
        }
      } else {
        pushStack((int64_t)0);
      }
      break;
    }
    // array__set(self: array<T> handle, index: i64, value: T) -> void
    if (fn_name == "array__set") {
      std::vector<Value> args;
      for (int i = 0; i < arg_count; ++i) args.push_back(popStack());
      std::reverse(args.begin(), args.end());
      if (args.size() >= 3 && std::holds_alternative<ArrayHandle>(args[0])) {
        int64_t handle = std::get<ArrayHandle>(args[0]).address;
        int64_t idx = std::holds_alternative<int64_t>(args[1]) ? std::get<int64_t>(args[1]) : 0;
        auto it = heap_.find(handle);
        if (it != heap_.end() && it->second.is_array() &&
            idx >= 0 && idx < (int64_t)it->second.array_size()) {
          it->second.array_set((size_t)idx,
              canonical_pointer_value(it->second, args[2], "array__set"));
        }
      }
      // A void call has no operand-stack result.
      break;
    }

    // __ritual_len(collection) -> i64: get length of array/string for for-in loops
    if (fn_name == "__ritual_len") {
      std::vector<Value> args;
      for (int i = 0; i < arg_count; ++i) args.push_back(popStack());
      std::reverse(args.begin(), args.end());
      if (!args.empty()) {
        Value &v = args[0];
        if (std::holds_alternative<ArrayValue>(v)) {
          pushStack((int64_t)std::get<ArrayValue>(v).elements.size());
        } else if (std::holds_alternative<std::string>(v)) {
          pushStack((int64_t)std::get<std::string>(v).size());
        } else if (std::holds_alternative<ArrayHandle>(v)) {
          int64_t handle = std::get<ArrayHandle>(v).address;
          auto it = heap_.find(handle);
          if (it != heap_.end() && it->second.is_array()) {
            pushStack((int64_t)it->second.element_count);
          } else {
            pushStack((int64_t)0);
          }
        } else {
          pushStack((int64_t)0);
        }
      } else {
        pushStack((int64_t)0);
      }
      break;
    }

    // NY-020: __ritual_iter / __ritual_next / __ritual_is_done / __ritual_value
    // Iterator protocol for for-in loops.
    // State is a HeapBlock {type="__iter", data=[collection, int64_t(idx)]}.
    // __ritual_next mutates the heap block in place and returns the same handle
    // so that the loop body can reload tmp_iter each iteration and still see
    // the updated index.
    if (fn_name == "__ritual_iter") {
      Value coll = popStack();
      if (!std::holds_alternative<ArrayHandle>(coll) &&
          !std::holds_alternative<ArrayValue>(coll)) {
        throw std::runtime_error(
            "Cannot iterate this value. Use an array, a standard vector, or indexed access.");
      }
      // Allocate iterator state on the heap
      int64_t handle = ++next_ptr_;
      HeapBlock b;
      b.type_name = "__iter";
      b.data.resize(2);
      b.data[0] = coll;       // the collection (ArrayHandle or ArrayValue)
      b.data[1] = (int64_t)-1; // index starts at -1; __ritual_next increments to 0 first
      storeHeapBlock(handle, std::move(b));
      pushStack(handle);
      break;
    }
    if (fn_name == "__ritual_next") {
      Value h = popStack();
      if (std::holds_alternative<int64_t>(h)) {
        int64_t handle = std::get<int64_t>(h);
        auto it = heap_.find(handle);
        if (it != heap_.end() && it->second.type_name == "__iter") {
          // Advance index
          int64_t idx = std::get<int64_t>(it->second.data[1]);
          it->second.data[1] = idx + 1;
        }
        pushStack(handle); // return same handle
      } else {
        pushStack(h); // pass through if not a handle
      }
      break;
    }
    if (fn_name == "__ritual_is_done") {
      Value h = popStack();
      if (!std::holds_alternative<int64_t>(h)) { pushStack((int64_t)1); break; }
      int64_t handle = std::get<int64_t>(h);
      auto it = heap_.find(handle);
      if (it == heap_.end() || it->second.type_name != "__iter") {
        pushStack((int64_t)1); break;
      }
      int64_t idx = std::get<int64_t>(it->second.data[1]);
      const Value &coll = it->second.data[0];
      int64_t len = 0;
      if (std::holds_alternative<ArrayHandle>(coll)) {
        int64_t ch = std::get<ArrayHandle>(coll).address;
        auto cit = heap_.find(ch);
        if (cit != heap_.end()) {
          len = (int64_t)cit->second.array_size();
        }
      } else if (std::holds_alternative<ArrayValue>(coll)) {
        len = (int64_t)std::get<ArrayValue>(coll).elements.size();
      }
      pushStack((int64_t)(idx >= len ? 1 : 0)); // 1 = done
      break;
    }
    if (fn_name == "__ritual_value") {
      Value h = popStack();
      if (!std::holds_alternative<int64_t>(h)) { pushStack((int64_t)0); break; }
      int64_t handle = std::get<int64_t>(h);
      auto it = heap_.find(handle);
      if (it == heap_.end() || it->second.type_name != "__iter") {
        pushStack((int64_t)0); break;
      }
      int64_t idx = std::get<int64_t>(it->second.data[1]);
      const Value &coll = it->second.data[0];
      if (std::holds_alternative<ArrayHandle>(coll)) {
        int64_t ch = std::get<ArrayHandle>(coll).address;
        auto cit = heap_.find(ch);
        if (cit != heap_.end() && idx >= 0 && idx < (int64_t)cit->second.array_size()) {
          pushStack(cit->second.array_get(idx));
        } else {
          pushStack((int64_t)0);
        }
      } else if (std::holds_alternative<ArrayValue>(coll)) {
        const auto &arr = std::get<ArrayValue>(coll).elements;
        if (idx >= 0 && idx < (int64_t)arr.size())
          pushStack(array_elem_to_value(arr[idx]));
        else
          pushStack((int64_t)0);
      } else {
        pushStack((int64_t)0);
      }
      break;
    }
    // __ritual_index(container, idx) -> element: direct index into array/heap for for-in loops
    if (fn_name == "__ritual_index") {
      std::vector<Value> args;
      for (int i = 0; i < arg_count; ++i) args.push_back(popStack());
      std::reverse(args.begin(), args.end());
      if (args.size() < 2) { pushStack((int64_t)0); break; }
      Value &coll = args[0];
      int64_t idx = std::holds_alternative<int64_t>(args[1]) ? std::get<int64_t>(args[1]) : 0;
      if (std::holds_alternative<ArrayValue>(coll)) {
        const auto &arr = std::get<ArrayValue>(coll).elements;
        if (idx >= 0 && idx < (int64_t)arr.size())
          pushStack(array_elem_to_value(arr[idx]));
        else
          pushStack((int64_t)0);
      } else if (std::holds_alternative<ArrayHandle>(coll)) {
        int64_t handle = std::get<ArrayHandle>(coll).address;
        auto it = heap_.find(handle);
        if (it != heap_.end() && idx >= 0 && idx < (int64_t)it->second.array_size())
          pushStack(it->second.array_get(idx));
        else
          pushStack((int64_t)0);
      } else if (std::holds_alternative<std::string>(coll)) {
        // String indexing — return single char as string
        const std::string &s = std::get<std::string>(coll);
        if (idx >= 0 && idx < (int64_t)s.size())
          pushStack(std::string(1, s[idx]));
        else
          pushStack(std::string(""));
      } else {
        pushStack((int64_t)0);
      }
      break;
    }

    // __ritual_tuple_get: extract element N from a tuple/array value
    if (fn_name == "__ritual_tuple_get") {
      Value idx_v = popStack();
      Value tup = popStack();
      int64_t idx = std::holds_alternative<int64_t>(idx_v) ? std::get<int64_t>(idx_v) : 0;
      if (std::holds_alternative<ArrayHandle>(tup)) {
        int64_t ch = std::get<ArrayHandle>(tup).address;
        auto cit = heap_.find(ch);
        if (cit != heap_.end() && idx >= 0 && idx < (int64_t)cit->second.data.size())
          pushStack(cit->second.data[idx]);
        else
          pushStack((int64_t)0);
      } else if (std::holds_alternative<ArrayValue>(tup)) {
        const auto &arr = std::get<ArrayValue>(tup).elements;
        if (idx >= 0 && idx < (int64_t)arr.size())
          pushStack(array_elem_to_value(arr[idx]));
        else
          pushStack((int64_t)0);
      } else {
        pushStack((int64_t)0);
      }
      break;
    }

    std::cerr << "NIL interpreter error: CALL: unknown function '" << actual_fn_name << "'"
              << std::endl;
    std::cerr << "Available functions (" << functions_.size()
              << "):" << std::endl;
    int count = 0;
    for (const auto &kv : functions_) {
      std::cerr << "  " << kv.first << std::endl;
      if (++count > 2000) {
        std::cerr << "  ... (truncated)" << std::endl;
        break;
      }
    }
    throw std::runtime_error("CALL: unknown function " + actual_fn_name);
  } break;
  case Opcode::RET: {
    if (pending_fault_ ||
        (!fault_regions_.empty() &&
         fault_regions_.back().frame_depth == call_stack_.size()) ||
        std::any_of(saved_faults_.begin(), saved_faults_.end(), [&](const auto &saved) {
          return saved.frame_depth == call_stack_.size();
        }))
      throw std::runtime_error("RET bypasses live fault state");
    if (!instr.args.empty() &&
        instr.args.front() == nil_nonvoid_fallthrough_operand) {
      std::string where = "unknown";
      if (!call_stack_.empty())
        where = call_stack_.back().fn_name;
      throw std::runtime_error(
          "non-void function reached compiler-generated fallthrough in '" +
          where + "'");
    }
    if (!instr.args.empty())
      throw std::runtime_error("invalid RET operand");
    if (!call_stack_.empty() && !call_stack_.back().return_type.empty()) {
      const auto &frame = call_stack_.back();
      const size_t expected = frame.return_type == "void" ? 0 : 1;
      const size_t actual = availableStackValues();
      if (actual != expected)
        throw std::runtime_error(
            "invalid RET stack in function '" + frame.fn_name +
            "': expected " + std::to_string(expected) + " value(s), found " +
            std::to_string(actual));
      if (expected == 1) validateClassValue(stack_.back(), frame.return_type);
    }
    // If we're in the root frame or call stack is empty/has only root, exit
    if (call_stack_.size() <= 1) {
      unwindOwned(call_stack_.empty() ? 0 : call_stack_.back().owned_depth);
      if (!call_stack_.empty())
        call_stack_.back().returned = true;
      pc_ = program_.size(); // exit
    } else {
      // Pop call frame and return to caller
      size_t ret_pc = call_stack_.back().return_pc;
      popFrame();
      pc_ = ret_pc; // Resume after the CALL instruction
    }
  } break;
  case Opcode::NOP:
    break;
  case Opcode::OWN_ENTER:
    if (!instr.args.empty() || call_stack_.empty())
      throw std::runtime_error("OWN_ENTER: invalid affine scope");
    owned_scopes_.push_back({call_stack_.size(), {}});
    break;
  case Opcode::OWN_LEAVE:
    if (!instr.args.empty() || owned_scopes_.empty() ||
        owned_scopes_.back().frame_depth != call_stack_.size())
      throw std::runtime_error("OWN_LEAVE: no current affine scope");
    unwindOwned(owned_scopes_.size() - 1);
    break;
  case Opcode::OWN_BIND: {
    if (instr.args.size() != 1 || owned_scopes_.empty() ||
        owned_scopes_.back().frame_depth != call_stack_.size() || !hasLocal(instr.args[0]))
      throw std::runtime_error("OWN_BIND: missing affine scope or local");
    const auto value = getLocal(instr.args[0]);
    const auto *pointer = std::get_if<int64_t>(&value);
    if (!pointer) throw std::runtime_error("OWN_BIND: expected allocation pointer");
    const auto allocation = heap_.find(*pointer);
    if (allocation == heap_.end() ||
        (allocation->second.type_name != "i32" && allocation->second.type_name != "i64" && allocation->second.type_name != "u8"))
      throw std::runtime_error("OWN_BIND: expected exact scalar buffer allocation");
    for (const auto &scope : owned_scopes_)
      for (const auto &slot : scope.slots)
        if (slot.second == *pointer ||
            (scope.frame_depth == call_stack_.size() && slot.first == instr.args[0]))
          throw std::runtime_error("OWN_BIND: allocation or slot already owned");
    owned_scopes_.back().slots.emplace(instr.args[0], *pointer);
    break;
  }
  case Opcode::OWN_MOVE: {
    if (instr.args.size() != 1 || !hasLocal(instr.args[0]))
      throw std::runtime_error("OWN_MOVE: expected owned local");
    bool moved = false;
    for (auto scope = owned_scopes_.rbegin(); scope != owned_scopes_.rend(); ++scope) {
      if (scope->frame_depth != call_stack_.size()) break;
      const auto slot = scope->slots.find(instr.args[0]);
      if (slot == scope->slots.end()) continue;
      pushStack(slot->second);
      scope->slots.erase(slot);
      setLocal(instr.args[0], int64_t(0));
      moved = true;
      break;
    }
    if (!moved) throw std::runtime_error("OWN_MOVE: local has already moved or was not owned");
    break;
  }
  case Opcode::FAULT_ENTER: {
    if (instr.args.size() != 2 || instr.args[0].empty() || pending_fault_ ||
        call_stack_.empty())
      throw std::runtime_error("invalid FAULT_ENTER state or operands");
    const auto label = labels_.find(instr.args[1]);
    const auto &frame = call_stack_.back();
    if (label == labels_.end() || label->second <= frame.entry_pc ||
        label->second >= frame.end_pc)
      throw std::runtime_error("FAULT_ENTER dispatch must be inside its function");
    for (const auto &region : fault_regions_)
      if (region.frame_depth == call_stack_.size() && region.id == instr.args[0])
        throw std::runtime_error("duplicate live fault region '" + instr.args[0] + "'");
    FaultRegion region;
    region.frame_depth = call_stack_.size();
    region.stack_height = stack_.size();
    region.id = instr.args[0];
    region.dispatch_pc = label->second;
    region.owned_depth = owned_scopes_.size();
    for (const auto &saved : saved_faults_)
      if (saved.frame_depth == region.frame_depth)
        region.saved_slots.push_back(saved.slot);
    fault_regions_.push_back(std::move(region));
    break;
  }
  case Opcode::FAULT_LEAVE:
    if (instr.args.size() != 1 || pending_fault_ || fault_regions_.empty() ||
        fault_regions_.back().frame_depth != call_stack_.size() ||
        fault_regions_.back().id != instr.args[0])
      throw std::runtime_error("FAULT_LEAVE does not match the innermost region");
    fault_regions_.pop_back();
    break;
  case Opcode::FAULT_RAISE: {
    if (instr.args.size() != 1 || instr.args[0].empty() || pending_fault_)
      throw std::runtime_error("invalid FAULT_RAISE state or operands");
    const Value value = popStack();
    const auto *payload = std::get_if<StructValue>(&value);
    if (!payload || !payload->data || payload->type_name != instr.args[0])
      throw std::runtime_error("FAULT_RAISE requires the exact concrete struct payload '" +
                               instr.args[0] + "'");
    pending_fault_ = FaultValue{instr.args[0], *payload, instr.line};
    propagateFault();
    break;
  }
  case Opcode::FAULT_SAVE:
    if (instr.args.size() != 1 || instr.args[0].empty() || !pending_fault_)
      throw std::runtime_error("FAULT_SAVE requires a pending fault and one slot");
    if (std::any_of(saved_faults_.begin(), saved_faults_.end(), [&](const auto &saved) {
          return saved.frame_depth == call_stack_.size() && saved.slot == instr.args[0];
        }))
      throw std::runtime_error("FAULT_SAVE would overwrite live saved fault");
    saved_faults_.push_back({call_stack_.size(), instr.args[0], *pending_fault_});
    pending_fault_.reset();
    break;
  case Opcode::FAULT_MATCH:
  case Opcode::FAULT_BIND: {
    if (instr.args.size() != 2 || instr.args[1].empty() || pending_fault_)
      throw std::runtime_error("invalid fault match/bind state or operands");
    const auto &saved = savedFault(instr.args[0]);
    const bool matched = saved.fault.type_name == instr.args[1];
    if (instr.op == Opcode::FAULT_MATCH)
      pushStack(static_cast<std::int64_t>(matched));
    else if (matched)
      pushStack(saved.fault.payload);
    else
      throw std::runtime_error("FAULT_BIND payload does not match exact type '" + instr.args[1] + "'");
    break;
  }
  case Opcode::FAULT_DROP:
  case Opcode::FAULT_RESUME:
  case Opcode::FAULT_RETHROW: {
    if (instr.args.size() != 1 || pending_fault_)
      throw std::runtime_error("invalid saved-fault operation state or operands");
    auto &saved = savedFault(instr.args[0]);
    if (instr.op != Opcode::FAULT_DROP)
      pending_fault_ = saved.fault;
    if (instr.op != Opcode::FAULT_RETHROW)
      saved_faults_.erase(std::remove_if(saved_faults_.begin(), saved_faults_.end(),
                         [&](const auto &item) {
                           return item.frame_depth == call_stack_.size() && item.slot == instr.args[0];
                         }), saved_faults_.end());
    if (instr.op != Opcode::FAULT_DROP)
      propagateFault();
    break;
  }
  case Opcode::INLINE_ASM:
    throw std::runtime_error(
        "INLINE_ASM requires a matching LLVM native route; nilinterpreter "
        "does not execute machine assembly");
  case Opcode::POP:
    (void)popStack();
    break;
  case Opcode::INTEROP_CALL: {
    // INTEROP_CALL lib_name fn_name arg_count
    // Dynamically dispatch to native function
    std::string lib_name = instr.args[0];
    if (lib_name != "intrinsic" && instr.args.size() >= 4 &&
        (contains_binary32_type(instr.args[3]) ||
         (instr.args.size() >= 5 && contains_binary32_type(instr.args[4]))))
      throw std::runtime_error("INTEROP_CALL: f32 foreign-call ABI is unsupported");
    std::string fn_name = instr.args[1];
    // `host` means a symbol the consumer supplies at link time, which exists
    // only in a native object. Refuse it here rather than letting the dynamic
    // loader look for a library called `host`: a machine that happened to have
    // one would bind an unrelated symbol, and this route cannot satisfy the
    // contract in any case.
    if (lib_name == "host") {
      throw std::runtime_error(
          "INTEROP_CALL: '" + fn_name +
          "' is a host-supplied symbol, which only a native object can "
          "resolve; this route has no host to supply it");
    }
    int arg_count = std::stoi(instr.args[2]);
    if (arg_count < 0)
      throw std::runtime_error("INTEROP_CALL: argument count must not be negative");
    requireStackValues(static_cast<size_t>(arg_count),
                       "INTEROP_CALL " + lib_name + "::" + fn_name);
    const size_t result_base = stack_.size() - static_cast<size_t>(arg_count);
    const bool returns_void = instr.args.size() > 3 && instr.args[3] == "void";
    constexpr auto tls_identity_type = "nil::std::net::TlsServerIdentity";
    const bool create_tls_identity = fn_name == "net.make_self_signed_server_identity";
    const bool certificate_pin = fn_name == "net.tls_certificate_pin";
    const bool validated_pin = fn_name == "net.validated_tls_server_pin";
    if (lib_name == "intrinsic" && (fn_name == "net.local_interface_addresses" ||
        fn_name == "net.listen_tls" || fn_name == "net.tls_interest" || fn_name == "net.shutdown_tls" ||
        create_tls_identity || certificate_pin || validated_pin)) {
      const bool interfaces = fn_name == "net.local_interface_addresses";
      const auto *payload = interfaces ? "array<nil::std::net::NetworkInterfaceAddress>" :
          create_tls_identity ? tls_identity_type : certificate_pin || validated_pin ? "text" : "i64";
      const int arity = interfaces ? 0 : fn_name == "net.listen_tls" ? 5 : create_tls_identity || validated_pin ? 2 : 1;
      const auto expected = std::string("nil::std::core::Result<") + payload + ",text>";
      std::size_t schemas = 0;
      bool valid = arg_count == arity && instr.args.size() == 4 && ui::abi_type(instr.args[3]) == expected;
      if (valid && class_metadata_) {
        for (const auto &definition : class_metadata_->enums) {
          if (ui::abi_type(definition.name) != expected) continue;
          const auto member_matches = [&](const char *name, const char *type) {
            return std::count_if(definition.variants.begin(), definition.variants.end(), [&](const auto &variant) {
              return variant.name == name && ui::abi_type(variant.associated_type) == type;
            }) == 1;
          };
          if (definition.variants.size() != 2 || !member_matches("Ok", payload) ||
              !member_matches("Error", "text"))
            valid = false;
          ++schemas;
        }
      }
      if (!valid || schemas != 1)
        throw std::runtime_error(fn_name + ": requires its checked result type and enum schema");
    }
    constexpr std::string_view stage_prefix = "file.rooted_stage_";
    const std::string_view stage_operation = lib_name == "intrinsic" && fn_name.compare(0, stage_prefix.size(), stage_prefix) == 0
        ? std::string_view(fn_name).substr(stage_prefix.size()) : std::string_view{};
    const bool staged_io = stage_operation == "open" || stage_operation == "size" || stage_operation == "verify" ||
        stage_operation == "append" || stage_operation == "append_text" ||
        stage_operation == "reset" || stage_operation == "publish" || stage_operation == "close" ||
        stage_operation == "check_open" || stage_operation == "artifact_check_open" ||
        stage_operation == "linked_check_open" || stage_operation == "check_read" ||
        stage_operation == "copy_check" || stage_operation == "check_finish" || stage_operation == "check_witness" ||
        stage_operation == "anonymous_open" ||
        stage_operation == "publish_link" || stage_operation == "reader_open" || stage_operation == "check_read_text" ||
        stage_operation == "stream_open" || stage_operation == "stream_seal" ||
        stage_operation == "removal_open" || stage_operation == "unlink_file" ||
        stage_operation == "owned_digest_open" || stage_operation == "owned_witness";
    constexpr auto stream_seal_type = "nil::std::io::RootedStreamSeal";
    constexpr auto owned_witness_type = "nil::std::io::RootedOwnedFileWitness";
    const bool versioned_lock = fn_name == "file.acquire_versioned_rooted_file_lock";
    if (staged_io || fn_name == "file.write_bytes_durable" || fn_name == "file.sync_directory" ||
         fn_name == "file.acquire_file_lock" || fn_name == "file.release_file_lock" || versioned_lock ||
         fn_name == "file.file_lock_is_held" ||
         fn_name == "file.create_private_directory" ||
         fn_name == "file.is_private_regular_file" ||
         fn_name == "file.is_private_directory" ||
         fn_name == "checksum.sha256_hex" || fn_name == "bytes.xor_repeating") {
      // These handlers dispatch by operation name below. Check the library
      // before dispatch so a foreign operand cannot bypass their Result ABI
      // contract or perform a host operation under a different library name.
      if (lib_name != "intrinsic")
        throw std::runtime_error(fn_name + ": requires the intrinsic library");
      std::string payload;
      int expected_args = 1;
      if (staged_io) {
        payload = stage_operation == "open" || stage_operation == "size" || stage_operation == "verify" ||
            stage_operation == "check_open" || stage_operation == "artifact_check_open" ||
            stage_operation == "linked_check_open" || stage_operation == "copy_check" ||
            stage_operation == "anonymous_open" || stage_operation == "reader_open" || stage_operation == "stream_open" ||
            stage_operation == "removal_open" || stage_operation == "owned_digest_open" ||
            stage_operation == "append" || stage_operation == "append_text" ? "i64" : "bool";
        if (stage_operation == "open" || stage_operation == "linked_check_open") expected_args = 6;
        if (stage_operation == "check_open" || stage_operation == "artifact_check_open" ||
            stage_operation == "anonymous_open") expected_args = 5;
        if (stage_operation == "copy_check" || stage_operation == "reader_open" ||
            stage_operation == "stream_open" || stage_operation == "removal_open" || stage_operation == "owned_digest_open") expected_args = 4;
        if (stage_operation == "append" || stage_operation == "append_text" || stage_operation == "check_read" ||
            stage_operation == "check_read_text") expected_args = 3;
        if (stage_operation == "check_read") payload = "array<u8>";
        if (stage_operation == "check_read_text") payload = "text";
        if (stage_operation == "stream_seal") payload = stream_seal_type;
        if (stage_operation == "owned_witness") payload = owned_witness_type;
        if (stage_operation == "verify" || stage_operation == "close" || stage_operation == "publish_link") expected_args = 2;
      } else if (versioned_lock) {
        payload = "i64";
        expected_args = 4;
      } else {
        const auto contract = ordinary_io::intrinsic(fn_name);
        payload = contract->payload;
        expected_args = static_cast<int>(contract->parameters.size());
      }
      const auto expected = "nil::std::core::Result<" + payload + ",text>";
      if (arg_count != expected_args || instr.args.size() != 4 || ui::abi_type(instr.args[3]) != expected)
        throw std::runtime_error(fn_name + ": requires its checked result type and enum schema");

      // The module's enum table stays immutable until loadProgram. The
      // instruction's arity and result type are still checked on every call.
      const auto [schema, first_check] = ordinary_io_result_schemas_.try_emplace(expected, false);
      if (first_check && class_metadata_) {
        std::size_t matches = 0;
        bool valid = true;
        for (const auto &definition : class_metadata_->enums) {
          if (ui::abi_type(definition.name) != expected) continue;
          bool ok = false, error = false;
          if (definition.variants.size() == 2) {
            for (const auto &variant : definition.variants) {
              if (variant.name == "Ok") ok = ui::abi_type(variant.associated_type) == payload;
              else if (variant.name == "Error") error = ui::abi_type(variant.associated_type) == "text";
            }
          }
          if (ok && error) ++matches;
          else valid = false;
        }
        schema->second = valid && matches == 1;
      }
      if (!schema->second)
        throw std::runtime_error(fn_name + ": requires its checked result type and enum schema");
    }

    // Existing intrinsic handlers use both return and break. Funnel their
    // successful exits through one boundary so host status values cannot leak
    // from a declared-void call, including calls nested in larger expressions.
    const auto dispatch_interop = [&]() {
    do {

    // Check for hot-reloadable DLL changes (throttled to every 2 seconds)
    ffi::maybe_hot_reload_all();

    // Prepare std::filesystem alias
    namespace fs = std::filesystem;

    // Collect arguments
    std::vector<Value> args;
    for (int i = 0; i < arg_count; ++i) {
      args.push_back(popStack());
    }
    std::reverse(args.begin(), args.end());

    // Helper to get string from Value
    auto get_str = [](const Value &v) -> std::string {
      if (std::holds_alternative<std::string>(v))
        return std::get<std::string>(v);
      return "";
    };

    // ---- HAG: GPU compute through the dynamically loaded C ABI ----------
    //
    // The VM owns every buffer. A Matrix `pointer to byte` is a VM-virtual
    // address into heap_, not a host pointer, so each region is resolved and
    // bounds-checked here before its host address is lent to HAG for the
    // duration of one call. Nothing HAG sees outlives the call, and HAG never
    // allocates anything the VM must free.
    if (lib_name == "intrinsic" && fn_name.rfind("hag.", 0) == 0) {
      const auto integer_at = [&](std::size_t index) -> std::int64_t {
        if (index >= args.size())
          return 0;
        if (const auto *value = std::get_if<std::int64_t>(&args[index]))
          return *value;
        if (const auto *value = std::get_if<double>(&args[index]))
          return static_cast<std::int64_t>(*value);
        return 0;
      };

      // A buffer argument arrives either as a raw pointer -- an integer
      // virtual address from 'allocate' -- or as an array handle, which is
      // what ny.lang.io.file.read_bytes returns. Accepting both is what lets
      // a shader be loaded from a file and handed straight to the GPU
      // instead of being rebuilt byte by byte in source.
      const auto pointer_at = [&](std::size_t index) -> std::int64_t {
        if (index >= args.size())
          return 0;
        if (const auto *handle = std::get_if<ArrayHandle>(&args[index]))
          return handle->address;
        if (const auto *value = std::get_if<std::int64_t>(&args[index]))
          return *value;
        return 0;
      };

      // Resolve a VM byte-buffer pointer to a host region, refusing anything
      // that is not a live allocation or does not wholly contain the span.
      struct host_region {
        unsigned char *data = nullptr;
        int status = matrix_hag::hag_ok;
      };
      const auto resolve = [&](std::int64_t pointer, std::uint64_t offset,
                               std::uint64_t length) -> host_region {
        auto found = heap_.find(pointer);
        if (found == heap_.end())
          return {nullptr, matrix_hag::bridge_bad_pointer};
        if (found->second.byte_data.empty())
          return {nullptr, found->second.data.empty()
                               ? matrix_hag::bridge_bad_pointer
                               : matrix_hag::bridge_not_byte_backed};
        auto &bytes = found->second.byte_data;
        const auto capacity = static_cast<std::uint64_t>(bytes.size());
        if (offset > capacity || length > capacity - offset)
          return {nullptr, matrix_hag::bridge_out_of_bounds};
        return {reinterpret_cast<unsigned char *>(bytes.data()) + offset,
                matrix_hag::hag_ok};
      };

      if (fn_name == "hag.available") {
        stack_.push_back(static_cast<std::int64_t>(matrix_hag::available() ? 1 : 0));
        return;
      }
      if (fn_name == "hag.status.text") {
        stack_.push_back(matrix_hag::status_text(static_cast<int>(integer_at(0))));
        return;
      }
      if (fn_name == "hag.min.vgprs") {
        stack_.push_back(static_cast<std::int64_t>(matrix_hag::min_kernel_vgprs()));
        return;
      }
      if (fn_name == "hag.max.vgprs") {
        stack_.push_back(static_cast<std::int64_t>(matrix_hag::max_kernel_vgprs()));
        return;
      }
      if (fn_name == "hag.max.groups") {
        stack_.push_back(static_cast<std::int64_t>(matrix_hag::max_dispatch_groups()));
        return;
      }
      if (fn_name == "hag.open") {
        // (device, program_ptr, program_bytes, slot0, slot1, slot2, vgprs,
        //  max_groups, budget)
        const auto program = resolve(pointer_at(1), 0,
                                     static_cast<std::uint64_t>(integer_at(2)));
        if (program.status != matrix_hag::hag_ok) {
          stack_.push_back(static_cast<std::int64_t>(program.status));
          return;
        }
        std::int64_t handle = 0;
        const int status = matrix_hag::queue_open(
            get_str(args.empty() ? Value{std::string()} : args[0]), program.data,
            static_cast<std::uint32_t>(integer_at(2)),
            static_cast<std::uint32_t>(integer_at(3)),
            static_cast<std::uint32_t>(integer_at(4)),
            static_cast<std::uint32_t>(integer_at(5)),
            static_cast<std::uint32_t>(integer_at(6)),
            static_cast<std::uint32_t>(integer_at(7)),
            static_cast<std::uint64_t>(integer_at(8)), &handle);
        // A handle is positive; a failure is the negative status, so one
        // value carries both without a second out-parameter.
        stack_.push_back(status == matrix_hag::hag_ok
                             ? handle
                             : static_cast<std::int64_t>(status));
        return;
      }
      if (fn_name == "hag.write" || fn_name == "hag.read") {
        // (handle, slot, slot_offset, buffer_ptr, buffer_offset, length)
        const auto length = static_cast<std::uint64_t>(integer_at(5));
        const auto region = resolve(pointer_at(3),
                                    static_cast<std::uint64_t>(integer_at(4)),
                                    length);
        if (region.status != matrix_hag::hag_ok) {
          stack_.push_back(static_cast<std::int64_t>(region.status));
          return;
        }
        const int status =
            fn_name == "hag.write"
                ? matrix_hag::queue_write(integer_at(0),
                                          static_cast<std::uint32_t>(integer_at(1)),
                                          static_cast<std::uint64_t>(integer_at(2)),
                                          region.data, length)
                : matrix_hag::queue_read(integer_at(0),
                                         static_cast<std::uint32_t>(integer_at(1)),
                                         static_cast<std::uint64_t>(integer_at(2)),
                                         region.data, length);
        stack_.push_back(static_cast<std::int64_t>(status));
        return;
      }
      if (fn_name == "hag.dispatch") {
        // (handle, program, off0..2, len0..2, scalar0, scalar1, groups)
        const std::uint64_t offsets[3] = {
            static_cast<std::uint64_t>(integer_at(2)),
            static_cast<std::uint64_t>(integer_at(3)),
            static_cast<std::uint64_t>(integer_at(4))};
        const std::uint32_t lengths[3] = {
            static_cast<std::uint32_t>(integer_at(5)),
            static_cast<std::uint32_t>(integer_at(6)),
            static_cast<std::uint32_t>(integer_at(7))};
        const std::uint32_t scalars[2] = {
            static_cast<std::uint32_t>(integer_at(8)),
            static_cast<std::uint32_t>(integer_at(9))};
        const int status = matrix_hag::queue_dispatch(
            integer_at(0), static_cast<std::uint32_t>(integer_at(1)), offsets,
            lengths, scalars, static_cast<std::uint32_t>(integer_at(10)));
        stack_.push_back(static_cast<std::int64_t>(status));
        return;
      }
      if (fn_name == "hag.allocation.bytes") {
        stack_.push_back(static_cast<std::int64_t>(
            matrix_hag::queue_allocation_bytes(integer_at(0))));
        return;
      }
      if (fn_name == "hag.poisoned") {
        stack_.push_back(
            static_cast<std::int64_t>(matrix_hag::queue_is_poisoned(integer_at(0))));
        return;
      }
      if (fn_name == "hag.close") {
        stack_.push_back(
            static_cast<std::int64_t>(matrix_hag::queue_close(integer_at(0))));
        return;
      }
      throw std::runtime_error("INTEROP_CALL: unknown HAG operation '" + fn_name +
                               "'");
    }

    if (lib_name == "intrinsic" && fn_name.rfind("array.", 0) == 0) {
      auto metadata = instr.args;
      // Legacy NIL encoded array.length as a word result without an element
      // operand. Recover that proof only from a real typed heap array.
      if (metadata.size() == 4 && metadata[1] == "array.length" &&
          metadata[2] == "1" && metadata[3] == "i64" && args.size() == 1) {
        const auto *handle = std::get_if<ArrayHandle>(&args[0]);
        const auto found = handle ? heap_.find(handle->address) : heap_.end();
        if (found != heap_.end() && found->second.is_array()) {
          metadata[3] = "i32";
          metadata.push_back(found->second.element_type);
        }
      }
      bool validated_element = false;
      if (metadata.size() == 5) {
        validated_element = record_array_schema(metadata[4]) || enum_array_schema(metadata[4]) || object_array_schema(metadata[4]) ||
                            is_array_storage_type(metadata[4]);
        if (validated_element)
          validate_array_element_schema(validate_array_element_schema, metadata[4], fn_name, 0);
      }
      const auto contract = parse_array_intrinsic(metadata, validated_element);
      if (is_array_tuple_type(contract.element))
        (void)validate_tuple_schema(validate_tuple_schema, contract.element, fn_name, 0);
      if (args.size() != contract.argument_count)
        throw std::runtime_error("array intrinsic argument count mismatch");
      const auto integer = [&](std::size_t index) {
        const auto *value = std::get_if<std::int64_t>(&args.at(index));
        if (!value)
          throw std::runtime_error("array intrinsic requires an integer size/index");
        return *value;
      };
      if (contract.operation == array_intrinsic_operation::create) {
        const auto size = integer(0);
        if (size < 0 || size > std::numeric_limits<std::int32_t>::max())
          throw std::runtime_error("array size must be between 0 and 2147483647");
        const auto count = static_cast<std::uint64_t>(size);
        const auto extent = std::max<std::uint64_t>(count, 1) * 8U;
        if (count > std::numeric_limits<std::size_t>::max() / sizeof(Value) ||
            next_ptr_ < 0 || extent > static_cast<std::uint64_t>(
                std::numeric_limits<std::int64_t>::max() - next_ptr_))
          throw std::runtime_error("array requested allocation is too large");
        HeapBlock block;
        block.type_name = "array";
        block.element_type = contract.element;
        block.element_count = static_cast<std::size_t>(count);
        const Value initial = canonical_pointer_value(block, args[1], fn_name);
        block.data.assign(static_cast<std::size_t>(count), initial);
        const auto handle = next_ptr_;
        next_ptr_ += static_cast<std::int64_t>(extent);
        storeHeapBlock(handle, std::move(block));
        pushStack(ArrayHandle{handle});
        // The result now roots the initializer's nested array handles. The
        // popped intrinsic arguments alone are not roots during collection.
        if (memory_mode_ == MemoryMode::SAFE_GC && gc_critical_depth_ == 0 &&
            ++alloc_count_ >= gc_threshold_)
          gcCollect();
        return;
      }
      const auto *handle = std::get_if<ArrayHandle>(&args[0]);
      const auto found = handle ? heap_.find(handle->address) : heap_.end();
      if (found == heap_.end() || !found->second.is_array() ||
          canonical_array_type(found->second.element_type) != contract.element)
        throw std::runtime_error("array intrinsic requires a matching typed array handle");
      auto &block = found->second;
      if (contract.operation == array_intrinsic_operation::length) {
        if (block.array_size() > static_cast<std::size_t>(
                std::numeric_limits<std::int32_t>::max()))
          throw std::runtime_error("array length exceeds the i32 range");
        pushStack(static_cast<std::int64_t>(block.array_size()));
        return;
      }
      const auto index = integer(1);
      if (index < std::numeric_limits<std::int32_t>::min() ||
          index > std::numeric_limits<std::int32_t>::max())
        throw std::runtime_error("array index is outside the i32 range");
      if (is_array_fill(contract.operation)) {
        const auto dimension = [&](std::size_t i) {
          const auto n = integer(i);
          if (n < std::numeric_limits<std::int32_t>::min() ||
              n > std::numeric_limits<std::int32_t>::max())
            throw std::runtime_error(std::string(array_fill_dimension(contract.operation, i)) +
                                     " is outside the i32 range");
          return n;
        };
        const bool range = contract.operation == array_intrinsic_operation::try_fill_range;
        const auto width = dimension(2);
        const auto rows = range ? 1 : dimension(3);
        const auto stride = range ? width : dimension(4);
        const auto value = canonical_pointer_value(block, args.back(), fn_name);
        const bool valid = try_fill_array_rows(block.array_size(), index, width, rows, stride,
            [&](std::size_t start, std::size_t count) {
              if (block.compact_bytes())
                std::fill_n(block.byte_data.begin() + start, count,
                            static_cast<char>(std::get<std::int64_t>(value)));
              else
                std::fill_n(block.data.begin() + start, count, value);
            });
        pushStack(static_cast<std::int64_t>(valid));
        return;
      }
      const bool in_bounds = index >= 0 &&
          static_cast<std::uint64_t>(index) < block.array_size();
      if (contract.operation == array_intrinsic_operation::get) {
        const auto value = in_bounds ? block.array_get(static_cast<std::size_t>(index))
                                     : array_default_value(block);
        pushStack(canonical_pointer_value(block, value, fn_name));
      } else {
        const auto value = canonical_pointer_value(block, args[2], fn_name);
        if (in_bounds)
          block.array_set(static_cast<std::size_t>(index), value);
      }
      return;
    }

    // --- Core conversion intrinsics ---
    if (lib_name == "intrinsic" && fn_name.rfind("convert.", 0) == 0) {
      auto require_count = [&](std::size_t expected) {
        if (args.size() != expected)
          throw std::runtime_error(fn_name + ": expected " +
                                   std::to_string(expected) + " argument(s)");
      };
      auto require_text = [&](std::size_t index) -> const std::string & {
        if (index >= args.size() ||
            !std::holds_alternative<std::string>(args[index]))
          throw std::runtime_error(fn_name + ": expected a text argument");
        return std::get<std::string>(args[index]);
      };
      auto require_integer = [&](std::size_t index) -> std::int64_t {
        if (index >= args.size() ||
            !std::holds_alternative<std::int64_t>(args[index]))
          throw std::runtime_error(fn_name + ": expected an integer argument");
        return std::get<std::int64_t>(args[index]);
      };
      auto require_number = [&](std::size_t index) -> double {
        if (index < args.size()) {
          if (const auto *floating = std::get_if<double>(&args[index]))
            return *floating;
          if (const auto *integer = std::get_if<std::int64_t>(&args[index]))
            return static_cast<double>(*integer);
        }
        throw std::runtime_error(fn_name + ": expected a numeric argument");
      };
      auto push_ok = [&](const EnumPayload &payload) {
        EnumValue result;
        result.variant_name = "Result::Ok";
        result.payloads.push_back(payload);
        pushStack(result);
      };
      auto push_error = [&](const std::string &message) {
        EnumValue result;
        result.variant_name = "Result::Error";
        result.payloads.push_back(message);
        pushStack(result);
      };

      if (fn_name == "convert.to_i32" ||
          fn_name == "convert.try_to_i32") {
        require_count(1);
        IntegerParseResult parsed =
            parse_signed_integer(require_text(0), 10, false);
        if (parsed.ok &&
            (parsed.value < std::numeric_limits<std::int32_t>::min() ||
             parsed.value > std::numeric_limits<std::int32_t>::max())) {
          parsed.ok = false;
          parsed.error = "value is outside the i32 range";
        }
        if (fn_name == "convert.try_to_i32") {
          if (parsed.ok)
            push_ok(parsed.value);
          else
            push_error(std::string("convert.try_to_i32: ") + parsed.error);
        } else if (parsed.ok) {
          pushStack(parsed.value);
        } else {
          throw std::runtime_error(std::string("convert.to_i32: ") + parsed.error);
        }
        return;
      }
      if (fn_name == "convert.to_i64" ||
          fn_name == "convert.try_to_i64") {
        require_count(1);
        const IntegerParseResult parsed =
            parse_signed_integer(require_text(0), 10, false);
        if (fn_name == "convert.try_to_i64") {
          if (parsed.ok)
            push_ok(parsed.value);
          else
            push_error(std::string("convert.try_to_i64: ") + parsed.error);
        } else if (parsed.ok) {
          pushStack(parsed.value);
        } else {
          throw std::runtime_error(std::string("convert.to_i64: ") + parsed.error);
        }
        return;
      }
      if (fn_name == "convert.to_f64" ||
          fn_name == "convert.try_to_f64") {
        require_count(1);
        const auto parsed = parse_finite_f64(require_text(0));
        if (fn_name == "convert.try_to_f64") {
          if (parsed)
            push_ok(*parsed);
          else
            push_error("convert.try_to_f64: expected a finite decimal number");
        } else if (parsed) {
          pushStack(*parsed);
        } else {
          throw std::runtime_error(
              "convert.to_f64: expected a finite decimal number");
        }
        return;
      }
      if (fn_name == "convert.to_bool" ||
          fn_name == "convert.try_to_bool") {
        require_count(1);
        const auto parsed = parse_bool_text(require_text(0));
        if (fn_name == "convert.try_to_bool") {
          if (parsed)
            push_ok(std::int64_t(*parsed ? 1 : 0));
          else
            push_error("convert.try_to_bool: expected true/false, yes/no, on/off, or 1/0");
        } else if (parsed) {
          pushStack(std::int64_t(*parsed ? 1 : 0));
        } else {
          throw std::runtime_error(
              "convert.to_bool: expected true/false, yes/no, on/off, or 1/0");
        }
        return;
      }
      if (fn_name == "convert.i32_to_text" ||
          fn_name == "convert.i64_to_text") {
        require_count(1);
        const std::int64_t value = require_integer(0);
        if (fn_name == "convert.i32_to_text" &&
            (value < std::numeric_limits<std::int32_t>::min() ||
             value > std::numeric_limits<std::int32_t>::max()))
          throw std::runtime_error(
              "convert.i32_to_text: value is outside the i32 range");
        pushStack(std::to_string(value));
        return;
      }
      if (fn_name == "convert.f64_to_text") {
        require_count(1);
        const double value = require_number(0);
        if (!std::isfinite(value))
          throw std::runtime_error("convert.f64_to_text: value must be finite");
        std::ostringstream output;
        output.imbue(std::locale::classic());
        output << std::setprecision(std::numeric_limits<double>::max_digits10)
               << value;
        pushStack(output.str());
        return;
      }
      if (fn_name == "convert.f64_to_text_precision") {
        require_count(2);
        const double value = require_number(0);
        const std::int64_t decimals = require_integer(1);
        if (!std::isfinite(value))
          throw std::runtime_error(
              "convert.f64_to_text_precision: value must be finite");
        if (decimals < 0 || decimals > 100)
          throw std::runtime_error(
              "convert.f64_to_text_precision: decimals must be between 0 and 100");
        std::ostringstream output;
        output.imbue(std::locale::classic());
        output << std::fixed << std::setprecision(static_cast<int>(decimals))
               << value;
        pushStack(output.str());
        return;
      }
      if (fn_name == "convert.to_hex" ||
          fn_name == "convert.to_hex_upper" ||
          fn_name == "convert.to_hex_padded" ||
          fn_name == "convert.to_binary" ||
          fn_name == "convert.to_octal") {
        const bool padded = fn_name == "convert.to_hex_padded";
        require_count(padded ? 2 : 1);
        const std::int64_t value = require_integer(0);
        if (value < std::numeric_limits<std::int32_t>::min() ||
            value > std::numeric_limits<std::int32_t>::max())
          throw std::runtime_error(fn_name + ": value is outside the i32 range");
        const int base = fn_name == "convert.to_binary"
                             ? 2
                             : (fn_name == "convert.to_octal" ? 8 : 16);
        std::string formatted = format_signed_integer(
            value, base, fn_name == "convert.to_hex_upper");
        if (padded) {
          const std::int64_t width = require_integer(1);
          if (width < 0 || width > 1024)
            throw std::runtime_error(
                "convert.to_hex_padded: width must be between 0 and 1024");
          const bool negative = !formatted.empty() && formatted.front() == '-';
          const std::size_t digits = formatted.size() - (negative ? 1U : 0U);
          if (digits < static_cast<std::size_t>(width))
            formatted.insert(negative ? 1U : 0U,
                             static_cast<std::size_t>(width) - digits, '0');
        }
        pushStack(formatted);
        return;
      }
      if (fn_name == "convert.from_hex" ||
          fn_name == "convert.from_hex_i64" ||
          fn_name == "convert.from_binary" ||
          fn_name == "convert.from_octal" ||
          fn_name == "convert.from_base") {
        require_count(fn_name == "convert.from_base" ? 2 : 1);
        const int base = fn_name == "convert.from_binary"
                             ? 2
                             : (fn_name == "convert.from_octal"
                                    ? 8
                                    : (fn_name == "convert.from_base"
                                           ? static_cast<int>(require_integer(1))
                                           : 16));
        const IntegerParseResult parsed =
            parse_signed_integer(require_text(0), base, true);
        if (!parsed.ok)
          throw std::runtime_error(fn_name + ": " + parsed.error);
        if (fn_name != "convert.from_hex_i64" &&
            fn_name != "convert.from_base" &&
            (parsed.value < std::numeric_limits<std::int32_t>::min() ||
             parsed.value > std::numeric_limits<std::int32_t>::max()))
          throw std::runtime_error(fn_name + ": value is outside the i32 range");
        pushStack(parsed.value);
        return;
      }
      if (fn_name == "convert.char_to_i32") {
        require_count(1);
        const auto scalar = decode_single_utf8_scalar(require_text(0));
        if (!scalar)
          throw std::runtime_error(
              "convert.char_to_i32: expected exactly one valid Unicode scalar");
        pushStack(static_cast<std::int64_t>(*scalar));
        return;
      }
      if (fn_name == "convert.i32_to_char") {
        require_count(1);
        const auto encoded = encode_utf8_scalar(require_integer(0));
        if (!encoded)
          throw std::runtime_error(
              "convert.i32_to_char: value is not a Unicode scalar");
        pushStack(*encoded);
        return;
      }
      throw std::runtime_error("unsupported core conversion intrinsic: " +
                               fn_name);
    }

    // --- Runtime garbage-collector intrinsics ---
    if (lib_name == "intrinsic" && fn_name.rfind("gc.", 0) == 0) {
      const auto counter_value = [&](std::uint64_t value) -> std::int64_t {
        if (value > static_cast<std::uint64_t>(
                        std::numeric_limits<std::int64_t>::max()))
          throw std::runtime_error(fn_name + ": counter exceeds i64 range");
        return static_cast<std::int64_t>(value);
      };
      if (fn_name == "gc.collect") {
        if (args.size() != 1 ||
            !std::holds_alternative<std::int64_t>(args[0]))
          throw std::runtime_error("gc.collect: expected one integer generation");
        const std::int64_t generation = std::get<std::int64_t>(args[0]);
        if (generation < 0 || generation > 2)
          throw std::runtime_error(
              "gc.collect: generation must be 0, 1, or 2");
        if (memory_mode_ != MemoryMode::SAFE_GC)
          throw std::runtime_error(
              "gc.collect: nilinterpreter must use --memory-mode=safe");
        if (gc_critical_depth_ != 0)
          throw std::runtime_error(
              "gc.collect: collection is disabled inside a critical section");
        gcCollect();
        return;
      }
      if (fn_name == "gc.allocated_bytes") {
        if (!args.empty())
          throw std::runtime_error("gc.allocated_bytes: expected no arguments");
        pushStack(counter_value(currentHeapBytes()));
        return;
      }
      if (fn_name == "gc.stats") {
        if (!args.empty())
          throw std::runtime_error("gc.stats: expected no arguments");
        StructValue stats;
        stats.type_name = "GCStats";
        stats.fields()["total_collections"] =
            counter_value(total_collections_);
        stats.fields()["total_allocated"] =
            counter_value(total_allocated_bytes_);
        stats.fields()["current_heap_usage"] =
            counter_value(currentHeapBytes());
        stats.fields()["live_allocations"] =
            counter_value(heap_.size());
        stats.fields()["critical_section_depth"] =
            counter_value(gc_critical_depth_);
        pushStack(stats);
        return;
      }
      if (fn_name == "gc.enter_critical") {
        if (!args.empty())
          throw std::runtime_error("gc.enter_critical: expected no arguments");
        if (gc_critical_depth_ == std::numeric_limits<std::uint64_t>::max())
          throw std::runtime_error("gc.enter_critical: nesting limit exceeded");
        ++gc_critical_depth_;
        return;
      }
      if (fn_name == "gc.leave_critical") {
        if (!args.empty())
          throw std::runtime_error("gc.leave_critical: expected no arguments");
        if (gc_critical_depth_ == 0)
          throw std::runtime_error(
              "gc.leave_critical: no critical section is active");
        --gc_critical_depth_;
        return;
      }
      throw std::runtime_error("unsupported garbage-collector intrinsic: " +
                               fn_name);
    }

    // --- Process environment intrinsics ---
    if (lib_name == "intrinsic" &&
        fn_name.rfind("environment.", 0) == 0) {
      auto require_count = [&](std::size_t expected) {
        if (args.size() != expected)
          throw std::runtime_error(fn_name + ": expected " +
                                   std::to_string(expected) + " argument(s)");
      };
      auto require_text = [&](std::size_t index) -> const std::string & {
        if (index >= args.size() ||
            !std::holds_alternative<std::string>(args[index]))
          throw std::runtime_error(fn_name + ": expected a text argument");
        return std::get<std::string>(args[index]);
      };
      auto push_result = [&](bool ok, const std::string &message) {
        EnumValue result;
        result.variant_name = ok ? "Result::Ok" : "Result::Error";
        if (ok)
          result.payloads.push_back(std::int64_t(1));
        else
          result.payloads.push_back(message);
        pushStack(result);
      };

      if (fn_name == "environment.get") {
        require_count(1);
        const std::string &name = require_text(0);
        if (!valid_environment_name(name))
          throw std::runtime_error("environment.get: invalid variable name");
        EnumValue result;
#ifdef _WIN32
        const auto host_value = nil::detail::windows_environment_get(name);
        const char *value = host_value ? host_value->c_str() : nullptr;
#else
        const char *value = std::getenv(name.c_str());
#endif
        if (value == nullptr) {
          result.variant_name = "Option::None";
        } else {
          const std::size_t length = std::strlen(value);
          if (length > max_environment_entry_bytes)
            throw std::runtime_error(
                "environment.get: value exceeds the 1 MiB safety limit");
          result.variant_name = "Option::Some";
          result.payloads.push_back(std::string(value, length));
        }
        pushStack(result);
        return;
      }
      if (fn_name == "environment.set") {
        require_count(2);
        const std::string &name = require_text(0);
        const std::string &value = require_text(1);
        if (!valid_environment_name(name)) {
          push_result(false, "environment.set: invalid variable name");
          return;
        }
        if (value.size() > max_environment_entry_bytes) {
          push_result(false,
                      "environment.set: value exceeds the 1 MiB safety limit");
          return;
        }
        if (value.find('\0') != std::string::npos) {
          push_result(false,
                      "environment.set: value must not contain a NUL byte");
          return;
        }
#ifdef _WIN32
        const int status = nil::detail::windows_environment_set(name, value) ? 0 : -1;
#else
        const int status = setenv(name.c_str(), value.c_str(), 1);
#endif
        if (status == 0)
          push_result(true, {});
        else
          push_result(false, "environment.set: host rejected the update");
        return;
      }
      if (fn_name == "environment.unset") {
        require_count(1);
        const std::string &name = require_text(0);
        if (!valid_environment_name(name)) {
          push_result(false, "environment.unset: invalid variable name");
          return;
        }
#ifdef _WIN32
        const int status = nil::detail::windows_environment_set(name, std::nullopt) ? 0 : -1;
#else
        const int status = unsetenv(name.c_str());
#endif
        if (status == 0)
          push_result(true, {});
        else
          push_result(false, "environment.unset: host rejected the update");
        return;
      }
      if (fn_name == "environment.list") {
        require_count(0);
        std::vector<std::pair<std::string, std::string>> entries;
        std::size_t total_bytes = 0;
        auto append_entry = [&](const std::string &entry) {
          const std::size_t separator = entry.find('=');
          if (separator == std::string::npos || separator == 0)
            return;
          if (entries.size() >= max_environment_entries)
            throw std::runtime_error(
                "environment.list: environment exceeds the 4096 item safety limit");
          if (entry.size() > max_environment_entry_bytes ||
              total_bytes > max_environment_total_bytes - entry.size())
            throw std::runtime_error(
                "environment.list: environment exceeds the 8 MiB safety limit");
          total_bytes += entry.size();
          entries.emplace_back(entry.substr(0, separator),
                               entry.substr(separator + 1));
        };
#ifdef _WIN32
        LPWCH block = GetEnvironmentStringsW();
        if (block == nullptr)
          throw std::runtime_error(
              "environment.list: host environment is unavailable");
        try {
          for (const wchar_t *entry = block; *entry != L'\0';) {
            const auto length = std::wcslen(entry);
            if (length > max_environment_entry_bytes)
              throw std::runtime_error(
                  "environment.list: environment exceeds the 8 MiB safety limit");
            append_entry(nil::detail::environment_utf8(entry, length));
            entry += length + 1;
          }
        } catch (...) {
          FreeEnvironmentStringsW(block);
          throw;
        }
        FreeEnvironmentStringsW(block);
#else
        if (::environ == nullptr)
          throw std::runtime_error(
              "environment.list: host environment is unavailable");
        for (char **entry = ::environ; *entry != nullptr; ++entry)
          append_entry(*entry);
#endif
        std::sort(entries.begin(), entries.end());
        HeapBlock result;
        result.type_name = "array";
        result.element_type = "environment_variable";
        result.element_count = entries.size();
        result.data.reserve(entries.size());
        for (const auto &[name, value] : entries) {
          StructValue item;
          item.type_name = "environment_variable";
          item.string_fields()["name"] = name;
          item.string_fields()["value"] = value;
          result.data.push_back(item);
        }
        const int64_t handle = next_ptr_;
        const std::size_t storage_bytes =
            std::max<std::size_t>(entries.size(), 1U) * 8U;
        next_ptr_ +=
            static_cast<int64_t>((storage_bytes + 7U) & ~std::size_t(7U));
        storeHeapBlock(handle, std::move(result));
        pushStack(ArrayHandle{handle});
        return;
      }
      if (fn_name == "environment.current_directory") {
        require_count(0);
        std::error_code error;
        const fs::path current = fs::current_path(error);
        if (error)
          throw std::runtime_error(
              "environment.current_directory: " + error.message());
        pushStack(current.string());
        return;
      }
      if (fn_name == "environment.set_current_directory") {
        require_count(1);
        std::error_code error;
        fs::current_path(require_text(0), error);
        if (error)
          push_result(false,
                      "environment.set_current_directory: " + error.message());
        else
          push_result(true, {});
        return;
      }
      if (fn_name == "environment.newline") {
        require_count(0);
        // Deliberately the only place in the runtime that knows the host's
        // line terminator. Everything else writes '\n' untranslated; see
        // common/standard_streams.hpp.
#ifdef _WIN32
        pushStack(std::string("\r\n"));
#else
        pushStack(std::string("\n"));
#endif
        return;
      }
      if (fn_name == "environment.machine_name") {
        require_count(0);
#ifdef _WIN32
        char buffer[MAX_COMPUTERNAME_LENGTH + 1] = {};
        DWORD size = sizeof(buffer);
        if (!GetComputerNameA(buffer, &size))
          throw std::runtime_error(
              "environment.machine_name: host name is unavailable");
        pushStack(std::string(buffer, size));
#else
        char buffer[256] = {};
        if (gethostname(buffer, sizeof(buffer) - 1) != 0)
          throw std::runtime_error(
              "environment.machine_name: host name is unavailable");
        buffer[sizeof(buffer) - 1] = '\0';
        pushStack(std::string(buffer));
#endif
        return;
      }
      if (fn_name == "environment.user_name") {
        require_count(0);
#ifdef _WIN32
        char buffer[256] = {};
        DWORD size = static_cast<DWORD>(sizeof(buffer));
        if (!GetUserNameA(buffer, &size) || size <= 1)
          throw std::runtime_error(
              "environment.user_name: user name is unavailable");
        pushStack(std::string(buffer, static_cast<std::size_t>(size - 1)));
#else
        long buffer_size = sysconf(_SC_GETPW_R_SIZE_MAX);
        if (buffer_size < 1024 || buffer_size > 1024 * 1024)
          buffer_size = 16384;
        std::vector<char> buffer(static_cast<std::size_t>(buffer_size));
        struct passwd record {};
        struct passwd *resolved = nullptr;
        if (getpwuid_r(geteuid(), &record, buffer.data(), buffer.size(),
                       &resolved) != 0 ||
            resolved == nullptr || resolved->pw_name == nullptr ||
            *resolved->pw_name == '\0')
          throw std::runtime_error(
              "environment.user_name: user name is unavailable");
        pushStack(std::string(resolved->pw_name));
#endif
        return;
      }
      throw std::runtime_error("unsupported environment intrinsic: " +
                               fn_name);
    }

    // --- Process execution intrinsic --------------------------------------
    //
    // process.run(program, args) -> Result<process_result, text>
    //
    // Run a program directly — no shell, so an argument is never interpreted as
    // syntax — wait for it, and return its exit code and captured output.  The
    // output of each stream is capped so a runaway child cannot exhaust memory;
    // a program that cannot be started is a Result error, distinct from one that
    // ran and exited non-zero.
    if (lib_name == "intrinsic" &&
        (fn_name == "process.run" || fn_name == "process.run_foreground")) {
      // Two shapes reach the captured intrinsic: run(program, args, timeout)
      // and run_wait(program, args) — the latter is the no-timeout
      // convenience. Accept both; a missing timeout means wait forever.
      // Only the captured variant accepts a timeout at all: a foreground
      // application keeps the caller's standard streams and terminal process
      // group, so there is nothing to drain and nothing to bound.
      const bool foreground = fn_name == "process.run_foreground";
      if (foreground && args.size() != 2)
        throw std::runtime_error("process.run_foreground: expected 2 arguments");
      if (args.size() != 2 && args.size() != 3)
        throw std::runtime_error("process.run: expected 2 or 3 argument(s)");
      if (!std::holds_alternative<std::string>(args[0]))
        throw std::runtime_error("process.run: expected a text program");
      const std::string program = std::get<std::string>(args[0]);
      // The timeout in milliseconds; zero means no timeout (wait forever).
      std::int64_t timeout_ms = 0;
      if (args.size() == 3) {
        if (std::holds_alternative<std::int64_t>(args[2]))
          timeout_ms = std::get<std::int64_t>(args[2]);
        else if (std::holds_alternative<double>(args[2]))
          timeout_ms = (std::int64_t)std::get<double>(args[2]);
        else
          throw std::runtime_error("process.run: timeout must be a number");
      }

      // The args arrive as an array of text.  Read them into a vector; a non-text
      // element is a contract violation, reported rather than guessed at.
      std::vector<std::string> argv;
      if (std::holds_alternative<ArrayValue>(args[1])) {
        for (const auto &element : std::get<ArrayValue>(args[1]).elements) {
          if (!std::holds_alternative<std::string>(element))
            throw std::runtime_error("process.run: every argument must be text");
          argv.push_back(std::get<std::string>(element));
        }
      } else if (std::holds_alternative<ArrayHandle>(args[1])) {
        const int64_t handle = std::get<ArrayHandle>(args[1]).address;
        auto it = heap_.find(handle);
        if (it == heap_.end() || it->second.type_name != "array")
          throw std::runtime_error("process.run: args must be an array of text");
        for (const auto &element : it->second.data) {
          if (!std::holds_alternative<std::string>(element))
            throw std::runtime_error("process.run: every argument must be text");
          argv.push_back(std::get<std::string>(element));
        }
      } else {
        throw std::runtime_error("process.run: args must be an array of text");
      }

      // The output ceiling: each stream is capped so a chatty child cannot grow
      // the runtime's memory without bound.  16 MiB per stream is generous for a
      // build's output and small enough to be safe.
      const std::size_t output_cap = 16u * 1024u * 1024u;

      auto push_error = [&](const std::string &message) {
        EnumValue result;
        result.variant_name = "Result::Error";
        result.payloads.push_back(message);
        pushStack(result);
      };
      if (foreground) {
        argv.insert(argv.begin(), program);
        if (program.empty() || std::any_of(argv.begin(), argv.end(),
            [](const std::string &s) { return s.find('\0') != std::string::npos; })) {
          push_error("process.run_foreground: invalid program or argument");
          return;
        }
        std::cout.flush();
        std::cerr.flush();
        std::int64_t code = 0;
#ifdef _WIN32
        std::wstring command;
        try {
          command = nilbuild::detail::command_line(argv);
        } catch (const std::exception &err) {
          push_error(err.what());
          return;
        }
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION child{};
        if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE,
                            0, nullptr, nullptr, &startup, &child)) {
          const DWORD error = GetLastError();
          push_error("process.run_foreground: cannot start '" + program +
                     "': " + nilbuild::detail::last_error_message(error));
          return;
        }
        CloseHandle(child.hThread);
        DWORD status = 0;
        const bool ok = WaitForSingleObject(child.hProcess, INFINITE) == WAIT_OBJECT_0 &&
                        GetExitCodeProcess(child.hProcess, &status);
        CloseHandle(child.hProcess);
        if (!ok) {
          push_error("process.run_foreground: cannot read child exit status");
          return;
        }
        code = status;
#else
        std::vector<char *> raw;
        for (auto &arg : argv) raw.push_back(arg.data());
        raw.push_back(nullptr);
        pid_t child = 0;
        const int error = posix_spawnp(&child, raw.front(), nullptr, nullptr,
                                       raw.data(), environ);
        if (error != 0) {
          push_error("process.run_foreground: cannot start '" + program +
                     "': " + std::strerror(error));
          return;
        }
        int status = 0;
        pid_t done;
        do {
          done = waitpid(child, &status, 0);
        } while (done < 0 && errno == EINTR);
        if (done < 0 || (!WIFEXITED(status) && !WIFSIGNALED(status))) {
          push_error("process.run_foreground: cannot read child exit status");
          return;
        }
        code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
#endif
        EnumValue result;
        result.variant_name = "Result::Ok";
        result.payloads.push_back(code);
        pushStack(result);
        return;
      }
      auto push_result = [&](std::int64_t exit_code, const std::string &out,
                             const std::string &err) {
        StructValue record;
        record.type_name = "process_result";
        record.fields()["exit_code"] = exit_code;
        record.string_fields()["stdout"] = out;
        record.string_fields()["stderr"] = err;
        EnumValue result;
        result.variant_name = "Result::Ok";
        result.payloads.push_back(record);
        pushStack(result);
      };

#ifdef _WIN32
      // Windows: CreateProcess with redirected, capped stdout/stderr pipes.
      std::string command_line;
      {
        // Build a command line: the program quoted, then each argument quoted.
        auto quote = [](const std::string &s) {
          std::string q = "\"";
          for (char c : s) {
            if (c == '"') q += "\\\"";
            else q += c;
          }
          q += "\"";
          return q;
        };
        command_line = quote(program);
        for (const auto &a : argv) {
          command_line += " ";
          command_line += quote(a);
        }
      }
      // A blocking read of just one pipe can prevent the child from ever
      // finishing its write to the other. Probe both on every turn and
      // keep draining after each independent retention limit is reached.
      struct capture_pipe {
        HANDLE reader = nullptr, writer = nullptr;
        std::string bytes;

        ~capture_pipe() {
          if (reader) CloseHandle(reader);
          if (writer) CloseHandle(writer);
        }
        bool open(SECURITY_ATTRIBUTES &sa) {
          // Absorb bursts even when the Windows scheduler rounds idle waits up.
          return CreatePipe(&reader, &writer, &sa, 64 * 1024) &&
                 SetHandleInformation(reader, HANDLE_FLAG_INHERIT, 0);
        }
        void close_writer() {
          CloseHandle(writer);
          writer = nullptr;
        }
        bool drain(std::size_t cap, bool &progress) {
          if (!reader) return true;
          DWORD available = 0;
          if (PeekNamedPipe(reader, nullptr, 0, nullptr, &available, nullptr)) {
            if (!available) return true;
            char buffer[8192];
            DWORD count = 0;
            const DWORD request = std::min<DWORD>(available, sizeof(buffer));
            if (ReadFile(reader, buffer, request, &count, nullptr)) {
              bytes.append(buffer, std::min<std::size_t>(count, cap - bytes.size()));
              progress = progress || count != 0;
              return true;
            }
          }
          if (GetLastError() != ERROR_BROKEN_PIPE) return false;
          CloseHandle(reader);
          reader = nullptr;
          return true;
        }
      } out, err;

      SECURITY_ATTRIBUTES sa{};
      sa.nLength = sizeof(sa);
      sa.bInheritHandle = TRUE;
      if (!out.open(sa) || !err.open(sa)) {
        push_error("process.run: could not create output pipes");
        return;
      }
      STARTUPINFOA si{};
      si.cb = sizeof(si);
      si.dwFlags = STARTF_USESTDHANDLES;
      si.hStdOutput = out.writer;
      si.hStdError = err.writer;
      si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
      PROCESS_INFORMATION pi{};
      std::vector<char> mutable_command(command_line.begin(), command_line.end());
      mutable_command.push_back('\0');
      if (!CreateProcessA(nullptr, mutable_command.data(), nullptr, nullptr, TRUE,
                          0, nullptr, nullptr, &si, &pi)) {
        push_error("process.run: could not start '" + program + "' (error " +
                   std::to_string(GetLastError()) + ")");
        return;
      }
      CloseHandle(pi.hThread);
      out.close_writer();
      err.close_writer();
      const auto start = std::chrono::steady_clock::now();
      bool exited = false, timed_out = false, failed = false;
      for (;;) {
        bool progress = false;
        if (!out.drain(output_cap, progress) || !err.drain(output_cap, progress)) {
          failed = true;
          break;
        }
        // Recheck both pipes after the process signals, including a final
        // write between a peek and the wait. Descendants may keep a writer.
        if (exited && !progress) break;
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start).count();
        if (timeout_ms > 0 && elapsed >= timeout_ms) {
          timed_out = true;
          break;
        }
        const DWORD wait = WaitForSingleObject(pi.hProcess, progress ? 0 : 1);
        if (wait == WAIT_OBJECT_0) exited = true;
        else if (wait != WAIT_TIMEOUT) {
          failed = true;
          break;
        }
      }
      if (!exited) {
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 5000);
      }
      DWORD exit_code = 0;
      if (!GetExitCodeProcess(pi.hProcess, &exit_code)) failed = true;
      CloseHandle(pi.hProcess);
      if (timed_out) {
        push_error("process.run: '" + program + "' exceeded its " +
                   std::to_string(timeout_ms) + "ms timeout");
        return;
      }
      if (failed) {
        push_error("process.run: could not capture child output or exit status");
        return;
      }
      push_result((std::int64_t)exit_code, out.bytes, err.bytes);
#else
      // POSIX: fork, exec with redirected capped pipes, waitpid.
      int out_pipe[2], err_pipe[2];
      if (pipe(out_pipe) != 0 || pipe(err_pipe) != 0) {
        push_error("process.run: could not create output pipes");
        return;
      }
      // A start-failure pipe: the child writes one byte if execvp fails, so the
      // parent can tell "never started" from "started and exited 127".
      int start_pipe[2];
      if (pipe(start_pipe) != 0) {
        close(out_pipe[0]); close(out_pipe[1]);
        close(err_pipe[0]); close(err_pipe[1]);
        push_error("process.run: could not create the start pipe");
        return;
      }
      pid_t child = fork();
      if (child < 0) {
        close(start_pipe[0]); close(start_pipe[1]);
        push_error("process.run: could not fork");
        return;
      }
      if (child == 0) {
        // Child: redirect stdout/stderr to the pipes, exec the program.
        dup2(out_pipe[1], STDOUT_FILENO);
        dup2(err_pipe[1], STDERR_FILENO);
        close(out_pipe[0]); close(out_pipe[1]);
        close(err_pipe[0]); close(err_pipe[1]);
        close(start_pipe[0]);
        std::vector<char *> cargv;
        cargv.push_back(const_cast<char *>(program.c_str()));
        for (auto &a : argv) cargv.push_back(const_cast<char *>(a.c_str()));
        cargv.push_back(nullptr);
        execvp(cargv[0], cargv.data());
        // execvp only returns on failure: tell the parent, then exit.
        const char failed = 1;
        ssize_t ignored = write(start_pipe[1], &failed, 1);
        (void)ignored;
        close(start_pipe[1]);
        _exit(127);
      }
      close(out_pipe[1]); close(err_pipe[1]);
      close(start_pipe[1]);
      // Drain BOTH pipes concurrently with poll, so a child writing heavily to
      // one stream never blocks on a full pipe while we read the other — which
      // would deadlock waitpid.  Each stream is captured up to the cap; anything
      // past the cap is read and discarded so the child can finish and exit.
      std::string out;
      std::string err;
      // The drain is bounded by the same deadline as the wait: a child that
      // produces no output and runs long must not block the drain forever.
      auto drain_deadline = std::chrono::steady_clock::now() +
                            std::chrono::milliseconds(timeout_ms > 0 ? timeout_ms : (1 << 30));
      bool drain_timed_out = false;
      {
        int fds[2] = {out_pipe[0], err_pipe[0]};
        bool out_open = true, err_open = true;
        char buffer[4096];
        while (out_open || err_open) {
          // Keep the stream indices stable when one pipe closes first.
          // poll ignores a negative descriptor. Compacting this array would
          // route remaining stderr to stdout and never retire the stderr fd.
          constexpr int nfds = 2;
          struct pollfd pfds[nfds] = {
            {out_open ? fds[0] : -1, POLLIN, 0},
            {err_open ? fds[1] : -1, POLLIN, 0},
          };
          auto now = std::chrono::steady_clock::now();
          if (now >= drain_deadline) { drain_timed_out = true; break; }
          auto wait_ms = std::chrono::duration_cast<std::chrono::milliseconds>(drain_deadline - now).count();
          if (wait_ms < 0) wait_ms = 0;
          int ready = poll(pfds, (nfds_t)nfds, (int)wait_ms);
          if (ready < 0) break;
          if (ready == 0) { drain_timed_out = true; break; }
          for (int idx = 0; idx < nfds; ) {
            if (pfds[idx].revents & (POLLIN | POLLHUP | POLLERR)) {
              ssize_t got = read(pfds[idx].fd, buffer, sizeof(buffer));
              if (got > 0) {
                std::string &sink = (idx == 0) ? out : err;
                std::size_t room = output_cap > sink.size() ? output_cap - sink.size() : 0;
                std::size_t take = (std::size_t)got < room ? (std::size_t)got : room;
                if (take > 0) sink.append(buffer, take);
                // Past the cap: the bytes are read and discarded (not stored),
                // so the child is never blocked on a full pipe.
              } else {
                // EOF or error: this stream is done.
                if (idx == 0) { out_open = false; close(fds[0]); }
                else { err_open = false; close(fds[1]); }
              }
            }
            idx++;
          }
        }
        if (out_open) close(fds[0]);
        if (err_open) close(fds[1]);
      }
      // Wait for the child, bounded by the timeout.  Zero timeout means wait
      // forever (the child is known to finish); a positive timeout kills the
      // child on expiry so a hung child cannot block the caller forever.  The
      // pipes are already drained by the poll loop above, so the child is not
      // blocked on output when we wait.
      int status = 0;
      bool timed_out = false;
      if (drain_timed_out) {
        // The drain hit the deadline with the child still running: kill it.
        kill(child, SIGKILL);
        waitpid(child, &status, 0);
        timed_out = true;
      } else if (timeout_ms <= 0) {
        waitpid(child, &status, 0);
      } else {
        auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(timeout_ms);
        while (true) {
          pid_t done = waitpid(child, &status, WNOHANG);
          if (done == child) break;
          if (done < 0) break;
          if (std::chrono::steady_clock::now() >= deadline) {
            kill(child, SIGKILL);
            waitpid(child, &status, 0);
            timed_out = true;
            break;
          }
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
      }

      // Did the child report that it never started?  A byte on the start pipe
      // means execvp failed: the program was never run, which is a start
      // failure, not a non-zero exit.
      char start_failed = 0;
      ssize_t start_read = read(start_pipe[0], &start_failed, 1);
      close(start_pipe[0]);
      if (start_read == 1 && start_failed != 0) {
        push_error("process.run: could not start '" + program + "'");
        return;
      }
      if (timed_out) {
        push_error("process.run: '" + program + "' exceeded its " +
                   std::to_string(timeout_ms) + "ms timeout");
        return;
      }
      int exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
      push_result((std::int64_t)exit_code, out, err);
#endif
      return;
    }


    // --- Runtime Intrinsics ---
    if (lib_name == "runtime") {
      if (fn_name == "_char_code") {
        std::string s = get_str(args[0]);
        pushStack((int64_t)(s.empty() ? 0 : (unsigned char)s[0]));
        return;
      }
      if (fn_name == "_char_from_code") {
        int32_t code = (int32_t)std::get<int64_t>(args[0]);
        std::string s(1, (char)code);
        pushStack(s);
        return;
      }
      if (fn_name == "_int_to_string" || fn_name == "_int64_to_string") {
        int64_t n = std::get<int64_t>(args[0]);
        pushStack(std::to_string(n));
        return;
      }
      if (fn_name == "_f64_to_string") {
        double d = std::get<double>(args[0]);
        pushStack(std::to_string(d));
        return;
      }
      if (fn_name == "_text_to_f64") {
        std::string s = get_str(args[0]);
        try {
          pushStack(std::stod(s));
        } catch (...) {
          pushStack(0.0);
        }
        return;
      }
    }
    if (lib_name == "intrinsic" && fn_name.rfind("nildata.", 0) == 0) {
      if (fn_name != "nildata.request" || args.size() != 4 || instr.args.size() != 4 || instr.args[3] != "array<text>")
        throw std::runtime_error("nildata.request has an invalid ABI");
      const auto *operation = std::get_if<std::string>(&args[0]);
      const auto *source = std::get_if<std::string>(&args[1]);
      const auto *argument = std::get_if<std::string>(&args[2]);
      const auto *index = std::get_if<std::int64_t>(&args[3]);
      if (!operation || !source || !argument || !index)
        throw std::runtime_error("nildata.request requires (text, text, text, i64)");
      auto result = nil::data::request(*operation, *source, *argument, *index);
      HeapBlock block;
      block.type_name = "array";
      block.element_type = "text";
      block.element_count = result.size();
      // The ordinary object-count trigger understates large JSON strings kept
      // behind a small result array. In managed mode, collect before another
      // large reply can accumulate; manual mode keeps its ownership contract.
      constexpr std::size_t largeReplyBytes = 1024 * 1024;
      std::size_t replyBytes = 0;
      block.data.reserve(result.size());
      for (auto &item : result) {
        replyBytes += std::min(item.size(), largeReplyBytes - replyBytes);
        block.data.emplace_back(std::move(item));
      }
      const auto extent = block.element_count * 8U;
      if (next_ptr_ < 0 || extent > static_cast<std::uint64_t>(
              std::numeric_limits<std::int64_t>::max() - next_ptr_))
        throw std::runtime_error("NILData result allocation is too large");
      const auto handle = next_ptr_;
      next_ptr_ += static_cast<std::int64_t>(extent);
      storeHeapBlock(handle, std::move(block));
      pushStack(ArrayHandle{handle});
      if (memory_mode_ == MemoryMode::SAFE_GC && gc_critical_depth_ == 0 &&
          (++alloc_count_ >= gc_threshold_ || replyBytes == largeReplyBytes)) gcCollect();
      return;
    }
    if (lib_name == "intrinsic" && fn_name.rfind("regex.", 0) == 0) {
      const bool validation = fn_name == "regex.validate";
      const bool searching = fn_name == "regex.search";
      const bool group = fn_name == "regex.group_index";
      const std::size_t count = validation ? 1 : searching ? 4 : 2;
      const std::string result_type = validation ? "text" : searching ? "array<i64>" : "i64";
      if ((!validation && !searching && !group) || args.size() != count ||
          instr.args.size() != 4 || instr.args[3] != result_type)
        throw std::runtime_error("regex intrinsic has an invalid ABI");
      const auto text = [&](std::size_t index) -> const std::string & {
        const auto *value = std::get_if<std::string>(&args[index]);
        if (!value) throw std::runtime_error("regex intrinsic requires text arguments");
        return *value;
      };
      if (validation) { pushStack(patterns::validate(text(0))); return; }
      if (group) { pushStack(patterns::group_index(text(0), text(1))); return; }
      const auto *start = std::get_if<std::int64_t>(&args[2]);
      const auto *full = std::get_if<std::int64_t>(&args[3]);
      if (!start || !full || (*full != 0 && *full != 1))
        throw std::runtime_error("regex.search requires an i64 offset and boolean full-match flag");
      const auto found = patterns::search(text(0), text(1), *start, *full != 0);
      HeapBlock block;
      block.type_name = "array";
      block.element_type = "i64";
      block.element_count = 1 + found.spans.size() * 2;
      block.data.reserve(block.element_count);
      block.data.push_back(static_cast<std::int64_t>(found.code));
      for (const auto &[begin, length] : found.spans) {
        block.data.push_back(begin);
        block.data.push_back(length);
      }
      const auto extent = block.element_count * 8U;
      if (next_ptr_ < 0 || extent > static_cast<std::uint64_t>(
              std::numeric_limits<std::int64_t>::max() - next_ptr_))
        throw std::runtime_error("regex result allocation is too large");
      const auto handle = next_ptr_;
      next_ptr_ += static_cast<std::int64_t>(extent);
      storeHeapBlock(handle, std::move(block));
      pushStack(ArrayHandle{handle});
      if (memory_mode_ == MemoryMode::SAFE_GC && gc_critical_depth_ == 0 &&
          ++alloc_count_ >= gc_threshold_) gcCollect();
      return;
    }
    // --- Console Intrinsics ---
    if (lib_name == "intrinsic" && (fn_name == "console.writeln" || fn_name == "console.write")) {
      if (!args.empty()) {
        const Value &v = args[0];
        std::string s = "";
        if (std::holds_alternative<std::string>(v))
          s = std::get<std::string>(v);
        else if (std::holds_alternative<int64_t>(v))
          s = std::to_string(std::get<int64_t>(v));
        else if (std::holds_alternative<double>(v))
          s = std::to_string(std::get<double>(v));
        auto &output = outputStream();
        output << s;
        if (fn_name == "console.writeln") output << std::endl;
        else output << std::flush;
      }
      if (instr.args.size() > 3 && instr.args[3] != "void") {
        pushStack((int64_t)0);
      }
      return;
    }
    if (lib_name == "intrinsic" && fn_name == "console.error") {
      if (args.size() == 1 &&
          std::holds_alternative<std::string>(args[0])) {
        std::cerr << std::get<std::string>(args[0]) << std::flush;
      }
      if (instr.args.size() > 3 && instr.args[3] != "void") {
        pushStack((int64_t)0);
      }
      return;
    }
    if (lib_name == "intrinsic" && fn_name == "console.read_line") {
      std::string line;
      if (!std::getline(inputStream(), line)) {
        throw std::runtime_error(
            "console.read_line: input is unavailable or reached EOF");
      }
      pushStack(line);
      return;
    }
    if (lib_name == "intrinsic" && fn_name == "console.read_line_option") {
      std::string line;
      EnumValue result;
      auto &input = inputStream();
      // Some host read errors set errno while leaving an EOF-looking stream
      // state. Conversely, an embedded stream can fail without setting errno.
      // Only a clean EOF is None; both witnesses must permit that answer.
      errno = 0;
      if (std::getline(input, line)) {
        result.variant_name = "Option::Some";
        result.payloads.push_back(line);
      } else if (errno != 0 || !input.eof() || input.bad()) {
        throw std::runtime_error("console.read_line_option: input is unavailable");
      } else {
        // End of input is an answer, not a failure: a reader can stop cleanly.
        result.variant_name = "Option::None";
      }
      pushStack(result);
      return;
    }
    if (lib_name == "intrinsic" && fn_name == "console.flush") {
      outputStream() << std::flush;
      return;
    }
    // --- Standard Intrinsics (std_sys, std_time) ---
    if (lib_name == "std_time") {
      if (fn_name == "now") {
        if (!args.empty())
          throw std::runtime_error("std_time.now: expected no arguments");
        pushStack(time_support::now_ms());
        return;
      }
      if (fn_name == "monotonic_milliseconds") {
        if (!args.empty())
          throw std::runtime_error("std_time.monotonic_milliseconds: expected no arguments");
        pushStack(time_support::monotonic_ms());
        return;
      }
      if (const auto *calendar_type = time_support::calendar_result_type(fn_name)) {
        const bool fields = fn_name == "calendar_fields";
        const auto *stamp = args.size() == (fields ? 2U : 1U)
                                ? std::get_if<std::int64_t>(&args[0]) : nullptr;
        const auto *local = fields && stamp ? std::get_if<std::int64_t>(&args[1]) : nullptr;
        EnumValue result;
        result.type_name = calendar_type;
        auto finish = [&](bool ok, EnumPayload payload) {
          result.variant_name = ok ? "Result::Ok" : "Result::Error";
          result.payloads.push_back(std::move(payload));
          pushStack(std::move(result));
        };
        if (!stamp || (fields && (!local || (*local != 0 && *local != 1)))) {
          finish(false, std::string("Invalid calendar conversion arguments"));
          return;
        }
        if (!time_support::calendar_milliseconds(*stamp)) {
          finish(false, std::string("Calendar timestamp is outside years 0001 through 9999"));
          return;
        }
#if defined(__linux__)
        if (fields) {
          const auto converted = time_support::calendar_fields(*stamp, *local != 0);
          if (!converted) {
            finish(false, std::string("Calendar timestamp is unavailable on this host"));
            return;
          }
          StructValue record;
          record.type_name = "nil::std::datetime::CalendarFields";
          record.fields() = {
              {"year", converted->year}, {"month", converted->month}, {"day", converted->day},
              {"weekday", converted->weekday}, {"hour", converted->hour}, {"minute", converted->minute},
              {"second", converted->second}, {"millisecond", converted->millisecond},
              {"utc_offset_seconds", converted->utc_offset_seconds}};
          finish(true, std::move(record));
        } else {
          auto instant = std::make_shared<EnumValue>();
          const auto resolved = time_support::first_utc_for_local_time(*stamp);
          instant->type_name = "nil::std::core::Option<i64>";
          instant->variant_name = resolved ? "Option::Some" : "Option::None";
          if (resolved) instant->payloads.emplace_back(*resolved);
          finish(true, std::move(instant));
        }
#else
        finish(false, std::string("Calendar conversion is unavailable on this platform"));
#endif
        return;
      }
      if (fn_name == "sleep") {
        if (args.size() != 1 || !std::holds_alternative<int64_t>(args[0]))
          throw std::runtime_error("std_time.sleep: expected one integer duration");
        time_support::sleep_ms(std::get<int64_t>(args[0]));
        pushStack((int64_t)0);
        return;
      }
    }

    if (lib_name == "std_sys" || (lib_name == "default" && fn_name == "sys_write")) {
      if (fn_name == "sys_write") {
        if (!args.empty()) {
          const Value &v = args[0];
          std::string s = "";
          if (std::holds_alternative<std::string>(v))
            s = std::get<std::string>(v);
          else if (std::holds_alternative<int64_t>(v))
            s = std::to_string(std::get<int64_t>(v));
          else if (std::holds_alternative<double>(v))
            s = std::to_string(std::get<double>(v));
          outputStream() << s << std::flush;
        }
        return;
      }
      if (fn_name == "exit") {
        if (args.size() != 1 ||
            !std::holds_alternative<std::int64_t>(args[0]))
          throw std::runtime_error("std_sys.exit: expected one integer code");
        const std::int64_t requested = std::get<std::int64_t>(args[0]);
        if (requested < 0 || requested > 255)
          throw std::runtime_error(
              "std_sys.exit: code must be between 0 and 255");
        const int code = static_cast<int>(requested);
        if (trap_process_exit_) {
          requested_exit_code_ = code;
          pc_ = program_.size();
          return;
        }
        // std::exit bypasses VM destruction. Preserve the retained heap before
        // leaving, while keeping the program's requested status on success.
        std::exit(finishMemoryProfile("completed", true) ? code : 1);
      } else if (fn_name == "arg_count") {
        if (!args.empty())
          throw std::runtime_error("std_sys.arg_count: expected no arguments");
        pushStack((int64_t)args_.size());
        return;
      } else if (fn_name == "arg") {
        if (args.size() != 1 ||
            !std::holds_alternative<std::int64_t>(args[0]))
          throw std::runtime_error("std_sys.arg: expected one integer index");
        const std::int64_t index = std::get<std::int64_t>(args[0]);
        if (index < 0 || index >= static_cast<std::int64_t>(args_.size()))
          throw std::runtime_error("std_sys.arg: index is outside the argument list");
        pushStack(args_[static_cast<std::size_t>(index)]);
        return;
      }
    }

    if (fn_name == "process.start_detached_verified" || fn_name == "process.poll_detached" ||
        fn_name == "process.start_logged_detached_verified" || fn_name == "process.poll_logged_detached" ||
        fn_name == "process.cancel_logged_detached") {
      auto finish = [&](bool ok, EnumPayload payload) {
        EnumValue reply;
        reply.variant_name = ok ? "Result::Ok" : "Result::Error";
        reply.payloads.push_back(std::move(payload));
        pushStack(std::move(reply));
      };
      auto fail = [&](std::string message) {
        finish(false, fn_name + ": " + std::move(message));
      };
      const bool start_logged = fn_name == "process.start_logged_detached_verified";
      const bool poll_logged = fn_name == "process.poll_logged_detached";
      const bool cancel_logged = fn_name == "process.cancel_logged_detached";
      if (start_logged || poll_logged || cancel_logged) {
        for (auto it = logged_detached_processes_.begin(); it != logged_detached_processes_.end();) {
          if (process_support::logged_detached_observation_expired(*it->second)) {
            process_support::abandon_logged_detached(*it->second);
            it = logged_detached_processes_.erase(it);
          } else {
            ++it;
          }
        }
      }
      if (poll_logged || cancel_logged) {
        const auto *token = args.size() == 1 ? std::get_if<std::int64_t>(&args.front()) : nullptr;
        if (!token) {
          fail("expected a logged detached startup handle");
          return;
        }
        const auto found = logged_detached_processes_.find(*token);
        if (found == logged_detached_processes_.end()) {
          fail("that logged detached startup handle is not open");
          return;
        }
        if (cancel_logged) {
          finish(true, static_cast<std::int64_t>(process_support::cancel_logged_detached(*found->second)));
          return;
        }
        auto completion = std::make_shared<EnumValue>();
        completion->variant_name = "Option::None";
        if (const auto observed = process_support::poll_logged_detached(*found->second)) {
          logged_detached_processes_.erase(found);
          if (observed->error) {
            fail(observed->error);
            return;
          }
          StructValue record;
          record.type_name = "nil::std::process::DetachedStartup";
          record.fields()["running"] = observed->running;
          record.fields()["exit_code"] = observed->exit_code;
          record.fields()["signal"] = observed->signal;
          record.fields()["cancelled"] = observed->cancelled;
          completion->variant_name = "Option::Some";
          completion->payloads.emplace_back(std::move(record));
        }
        finish(true, std::move(completion));
        return;
      }

      for (auto it = detached_processes_.begin(); it != detached_processes_.end();) {
        if (process_support::detached_observation_expired(*it->second))
          it = detached_processes_.erase(it);
        else
          ++it;
      }
      if (fn_name == "process.poll_detached") {
        const auto *token = args.size() == 1 ? std::get_if<std::int64_t>(&args.front()) : nullptr;
        if (!token) {
          fail("expected a detached startup handle");
          return;
        }
        const auto found = detached_processes_.find(*token);
        if (found == detached_processes_.end()) {
          fail("that detached startup handle is not open");
          return;
        }
        const auto observed = process_support::poll_detached(*found->second);
        auto completion = std::make_shared<EnumValue>();
        completion->variant_name = observed ? "Option::Some" : "Option::None";
        if (observed) {
          detached_processes_.erase(found);
          completion->payloads.emplace_back(static_cast<std::int64_t>(*observed));
        }
        finish(true, std::move(completion));
        return;
      }
      if (args.size() != (start_logged ? 9 : 6)) {
        fail(start_logged ? "expected verified directories, executable, arguments, environment, log name and startup time" :
                            "expected root, identity, executable, arguments, omitted environment names, and startup time");
        return;
      }
      const auto *root = std::get_if<std::string>(&args[0]);
      const auto *identity = std::get_if<std::string>(&args[1]);
      const auto *executable = std::get_if<std::string>(&args[2]);
      const auto *startup_ms = std::get_if<std::int64_t>(&args.back());
      auto strings = [&](const Value &value, std::size_t limit)
          -> std::optional<std::vector<std::string_view>> {
        const auto *array = std::get_if<ArrayHandle>(&value);
        if (!array)
          return std::nullopt;
        const auto values = heap_.find(array->address);
        if (values == heap_.end() || values->second.type_name != "array" ||
            values->second.data.size() > limit)
          return std::nullopt;
        std::vector<std::string_view> items;
        items.reserve(values->second.data.size());
        for (const auto &item : values->second.data) {
          const auto *text = std::get_if<std::string>(&item);
          if (!text)
            return std::nullopt;
          items.emplace_back(*text);
        }
        return items;
      };
      const auto argv = strings(args[3], process_support::maximum_arguments);
      if (start_logged) {
        const auto environment = strings(args[4], process_support::maximum_environment_entries);
        const auto *log_root = std::get_if<std::string>(&args[5]);
        const auto *log_identity = std::get_if<std::string>(&args[6]);
        const auto *log_name = std::get_if<std::string>(&args[7]);
        if (!root || !identity || !executable || !argv || !environment || !log_root || !log_identity || !log_name || !startup_ms) {
          fail("invalid argument types or array limit exceeded");
          return;
        }
        if (logged_detached_processes_.size() >= process_support::maximum_detached_observations_per_vm ||
            next_process_job_ > (std::numeric_limits<std::int64_t>::max)() / 8) {
          fail("no logged detached startup handles are available");
          return;
        }
        auto started = process_support::start_logged_detached_verified(*root, *identity, *executable, *argv,
                                                                        *environment, *log_root, *log_identity,
                                                                        *log_name, *startup_ms);
        if (!started.observation) {
          fail(std::move(started.error));
          return;
        }
        const auto token = next_process_job_++;
        try {
          logged_detached_processes_.emplace(token, started.observation);
        } catch (...) {
          process_support::abandon_logged_detached(*started.observation);
          throw;
        }
        StructValue record;
        record.type_name = "nil::std::process::DetachedLaunch";
        record.fields()["handle"] = token;
        record.fields()["pid"] = started.pid;
        finish(true, std::move(record));
        return;
      }
      const auto omissions = strings(args[4], process_support::maximum_environment_omissions);
      if (!root || !identity || !executable || !argv || !omissions || !startup_ms) {
        fail("invalid argument types or array limit exceeded");
        return;
      }
      if (detached_processes_.size() >= process_support::maximum_detached_observations_per_vm ||
          next_process_job_ > (std::numeric_limits<std::int64_t>::max)() / 8) {
        fail("no detached startup handles are available");
        return;
      }
      auto started = process_support::start_detached_verified(*root, *identity, *executable, *argv,
                                                             *omissions, *startup_ms);
      if (!started.observation) {
        fail(std::move(started.error));
        return;
      }
      const auto token = next_process_job_++;
      detached_processes_.emplace(token, std::move(started.observation));
      finish(true, token);
      return;
    }

    if (fn_name == "process.inspect_owned_ipv4_loopback_listener") {
      EnumValue reply;
      reply.variant_name = "Result::Error";
      const auto *pid = args.size() == 2 ? std::get_if<std::int64_t>(&args[0]) : nullptr;
      const auto *port = args.size() == 2 ? std::get_if<std::int64_t>(&args[1]) : nullptr;
      if (!pid || !port) {
        reply.payloads.emplace_back("expected a process ID and an IPv4 port");
      } else {
        try {
          auto inspected = process_support::inspect_owned_ipv4_loopback_listener(*pid, *port);
          if (inspected.error) {
            reply.payloads.emplace_back(std::string(inspected.error));
          } else {
            StructValue proof;
            proof.type_name = "nil::std::process::OwnedLoopbackProcess";
            proof.string_fields()["generation"] = std::move(inspected.generation);
            proof.string_fields()["executable"] = std::move(inspected.executable);
            proof.string_fields()["executable_identity"] = std::move(inspected.executable_identity);
            proof.string_fields()["arguments"] = std::move(inspected.arguments);
            proof.string_fields()["listener"] = std::move(inspected.listener);
            reply.payloads.push_back(std::move(proof));
            reply.variant_name = "Result::Ok";
          }
        } catch (...) {
          reply.payloads.emplace_back("unable to inspect the owned loopback listener");
        }
      }
      pushStack(std::move(reply));
      return;
    }

    if (fn_name == "process.start_verified" || fn_name == "process.start_with_directory_verified" ||
        fn_name == "process.start_terminal_verified" ||
        fn_name == "process.start_streaming_terminal_verified" ||
        fn_name == "process.start_streaming_terminal_environment_verified" || fn_name == "process.start_duplex_verified" ||
        fn_name == "process.start_duplex_environment_verified" || fn_name == "process.start_background_verified" || fn_name == "process.owns_ipv4_loopback_listener" ||
        fn_name == "process.write_input" ||
        fn_name == "process.close_input" || fn_name == "process.write_terminal" || fn_name == "process.resize_terminal" ||
        fn_name == "process.read_output" || fn_name == "process.read_streaming_terminal" || fn_name == "process.read_background" ||
        fn_name == "process.poll" || fn_name == "process.cancel" || fn_name == "process.force_close_streaming_terminal") {
      auto finish = [&](bool ok, EnumPayload payload) {
        EnumValue reply;
        reply.variant_name = ok ? "Result::Ok" : "Result::Error";
        reply.payloads.push_back(std::move(payload));
        pushStack(std::move(reply));
      };
      auto fail = [&](std::string message) {
        finish(false, fn_name + ": " + std::move(message));
      };

      const bool start_terminal = fn_name == "process.start_terminal_verified";
      const bool streaming_environment = fn_name == "process.start_streaming_terminal_environment_verified";
      const bool start_streaming = fn_name == "process.start_streaming_terminal_verified" || streaming_environment;
      const bool duplex_environment = fn_name == "process.start_duplex_environment_verified";
      const bool with_environment = streaming_environment || duplex_environment;
      const bool start_duplex = fn_name == "process.start_duplex_verified" || duplex_environment;
      const bool start_background = fn_name == "process.start_background_verified";
      const bool with_directory = fn_name == "process.start_with_directory_verified";
      if (fn_name == "process.start_verified" || with_directory || start_terminal || start_streaming ||
          start_duplex || start_background) {
        const std::size_t extra = with_directory ? 2 : 0;
        const std::size_t expected = streaming_environment ? 9U : start_terminal ? 8U :
            start_duplex ? (duplex_environment ? 7U : 6U) : start_background ? 5U : 7U + extra;
        if (args.size() != expected) {
          if (with_directory)
            fail("expected both root paths and identities, executable, arguments, input, timeout, and capture limit");
          else if (start_terminal)
            fail("expected root, identity, executable, arguments, columns, rows, timeout, and capture limit");
          else if (streaming_environment)
            fail("expected root, identity, executable, arguments, explicit environment, columns, rows, timeout, and history limit");
          else if (start_streaming)
            fail("expected root, identity, executable, arguments, columns, rows, and history limit");
          else if (with_environment)
            fail("expected root, identity, executable, arguments, explicit environment, timeout, and capture limit");
          else if (start_duplex)
            fail("expected root, identity, executable, arguments, timeout, and capture limit");
          else if (start_background)
            fail("expected root, identity, executable, arguments, and history limit");
          else
            fail("expected root, identity, executable, arguments, input, timeout, and capture limit");
          return;
        }
        const auto *root = std::get_if<std::string>(&args[0]);
        const auto *identity = std::get_if<std::string>(&args[1]);
        const auto *extra_path = with_directory ? std::get_if<std::string>(&args[2]) : nullptr;
        const auto *extra_identity = with_directory ? std::get_if<std::string>(&args[3]) : nullptr;
        const auto *executable = std::get_if<std::string>(&args[2 + extra]);
        const bool terminal = start_terminal || start_streaming;
        const bool fixed = !terminal && !start_duplex && !start_background;
        const auto *input = fixed ? std::get_if<std::string>(&args[4 + extra]) : nullptr;
        const std::size_t geometry = streaming_environment ? 5 : 4;
        const auto *columns = terminal ? std::get_if<std::int64_t>(&args[geometry]) : nullptr;
        const auto *rows = terminal ? std::get_if<std::int64_t>(&args[geometry + 1]) : nullptr;
        const bool time_limited = streaming_environment || (!start_streaming && !start_background);
        const auto *timeout = time_limited ? std::get_if<std::int64_t>(&args[args.size() - 2]) : nullptr;
        const auto *limit = std::get_if<std::int64_t>(&args.back());
        if (!root || !identity || !executable || (time_limited && !timeout) || !limit ||
            (terminal && (!columns || !rows)) || (fixed && !input) ||
            (with_directory && (!extra_path || !extra_identity))) {
          fail("invalid argument types");
          return;
        }
        auto strings = [&](const Value &value, std::size_t maximum)
            -> std::optional<std::vector<std::string_view>> {
          const auto *array = std::get_if<ArrayHandle>(&value);
          if (!array) return std::nullopt;
          const auto values = heap_.find(array->address);
          if (values == heap_.end() || values->second.type_name != "array" ||
              values->second.data.size() > maximum)
            return std::nullopt;
          std::vector<std::string_view> items;
          items.reserve(values->second.data.size());
          for (const auto &item : values->second.data) {
            const auto *text = std::get_if<std::string>(&item);
            if (!text) return std::nullopt;
            items.emplace_back(*text);
          }
          return items;
        };
        const auto argv = strings(args[3 + extra], process_support::maximum_arguments);
        if (!argv) {
          fail("expected a text array with at most 256 arguments");
          return;
        }
        const auto environment = with_environment ? strings(args[4], process_support::maximum_environment_entries)
                                                  : std::nullopt;
        if (with_environment && !environment) {
          fail("expected a text array with at most 256 environment entries");
          return;
        }
        std::size_t streaming = 0, active_streaming = 0, background = 0;
        for (const auto &entry : process_jobs_) {
          if (process_support::is_streaming_terminal(*entry.second)) {
            ++streaming;
            if (!process_support::is_finished(*entry.second)) ++active_streaming;
          } else if (process_support::is_background(*entry.second)) ++background;
        }
        const bool at_capacity = start_streaming
            ? streaming >= process_support::maximum_streaming_terminals_per_vm ||
                active_streaming >= process_support::maximum_live_streaming_terminals_per_vm
            : start_background ? background >= process_support::maximum_background_jobs_per_vm
            : process_jobs_.size() - streaming - background >= process_support::maximum_jobs_per_vm;
        if (at_capacity || next_process_job_ > (std::numeric_limits<std::int64_t>::max)() / 8) {
          fail("no process job handles are available");
          return;
        }
        process_support::Start started;
        if (streaming_environment)
          started = process_support::start_streaming_terminal_environment_verified(*root, *identity, *executable, *argv,
                                                                                    *environment, *columns, *rows,
                                                                                    *timeout, *limit);
        else if (start_streaming)
          started = process_support::start_streaming_terminal_verified(*root, *identity, *executable, *argv,
                                                                        *columns, *rows, *limit);
        else if (start_terminal)
          started = process_support::start_terminal_verified(*root, *identity, *executable, *argv,
                                                              *columns, *rows, *timeout, *limit);
        else if (duplex_environment)
          started = process_support::start_duplex_environment_verified(*root, *identity, *executable,
                                                                        *argv, *environment, *timeout, *limit);
        else if (start_duplex)
          started = process_support::start_duplex_verified(*root, *identity, *executable, *argv, *timeout, *limit);
        else if (start_background)
          started = process_support::start_background_verified(*root, *identity, *executable, *argv, *limit);
        else if (with_directory)
          started = process_support::start_with_directory_verified(*root, *identity, *extra_path, *extra_identity,
                                                                  *executable, *argv, *input, *timeout, *limit);
        else
          started = process_support::start_verified(*root, *identity, *executable, *argv, *input, *timeout, *limit);
        if (!started.job) {
          finish(false, std::move(started.error));
          return;
        }
        const auto token = next_process_job_++;
        if (start_background) {
          StructValue record;
          record.type_name = "nil::std::process::BackgroundProcess";
          record.fields()["job"] = token;
          record.fields()["pid"] = process_support::background_pid(*started.job);
          process_jobs_.emplace(token, std::move(started.job));
          finish(true, std::move(record));
          return;
        }
        process_jobs_.emplace(token, std::move(started.job));
        finish(true, token);
        return;
      }

      const bool read_output = fn_name == "process.read_output";
      const bool read_streaming = fn_name == "process.read_streaming_terminal";
      const bool read_background = fn_name == "process.read_background";
      const bool check_listener = fn_name == "process.owns_ipv4_loopback_listener";
      const bool write_terminal = fn_name == "process.write_terminal";
      const bool write_input = fn_name == "process.write_input";
      const bool resize_terminal = fn_name == "process.resize_terminal";
      const std::size_t arity = read_output ? 4 : read_streaming || read_background || resize_terminal ? 3
                                         : (write_terminal || write_input || check_listener) ? 2 : 1;
      const auto *token = args.size() == arity ? std::get_if<std::int64_t>(&args.front()) : nullptr;
      if (!token) {
        if (read_output)
          fail("expected a process job handle, two offsets, and a read limit");
        else if (read_streaming || read_background)
          fail("expected a process job handle, an offset, and a read limit");
        else if (write_terminal || write_input)
          fail(write_terminal ? "expected a process job handle and terminal input"
                              : "expected a process job handle and input text");
        else if (resize_terminal)
          fail("expected a process job handle, columns, and rows");
        else
          fail("expected a process job handle");
        return;
      }
      const auto found = process_jobs_.find(*token);
      if (fn_name == "process.cancel") {
        const bool requested = found != process_jobs_.end() && process_support::cancel(*found->second);
        finish(true, static_cast<std::int64_t>(requested));
        return;
      }
      if (found == process_jobs_.end()) {
        fail("that process job is not open");
        return;
      }

      if (fn_name == "process.force_close_streaming_terminal") {
        const auto update = process_support::force_close_streaming_terminal(*found->second);
        if (update.error)
          fail(update.error);
        else
          finish(true, update.accepted);
        return;
      }

      if (check_listener) {
        const auto *port = std::get_if<std::int64_t>(&args[1]);
        if (!port) {
          fail("expected an integer IPv4 port");
          return;
        }
        try {
          const auto checked = process_support::owns_ipv4_loopback_listener(*found->second, *port);
          if (checked.error)
            fail(checked.error);
          else
            finish(true, checked.accepted);
        } catch (...) {
          fail("could not inspect listener ownership");
        }
        return;
      }

      if (write_terminal || write_input) {
        const auto *input = std::get_if<std::string>(&args[1]);
        if (!input) {
          fail(write_terminal ? "expected terminal input text" : "expected input text");
          return;
        }
        const auto update = write_terminal ? process_support::write_terminal(*found->second, *input)
                                           : process_support::write_input(*found->second, *input);
        if (update.error)
          fail(update.error);
        else
          finish(true, update.accepted);
        return;
      }
      if (fn_name == "process.close_input") {
        const auto update = process_support::close_input(*found->second);
        if (update.error)
          fail(update.error);
        else
          finish(true, update.accepted);
        return;
      }
      if (resize_terminal) {
        const auto *columns = std::get_if<std::int64_t>(&args[1]);
        const auto *rows = std::get_if<std::int64_t>(&args[2]);
        if (!columns || !rows) {
          fail("expected terminal columns and rows as integers");
          return;
        }
        const auto update = process_support::resize_terminal(*found->second, *columns, *rows);
        if (update.error)
          fail(update.error);
        else
          finish(true, update.accepted);
        return;
      }

      if (read_output) {
        const auto *stdout_offset = std::get_if<std::int64_t>(&args[1]);
        const auto *stderr_offset = std::get_if<std::int64_t>(&args[2]);
        const auto *limit = std::get_if<std::int64_t>(&args[3]);
        if (!stdout_offset || !stderr_offset || !limit) {
          fail("expected integer offsets and read limit");
          return;
        }
        auto output = process_support::read_output(*found->second, *stdout_offset, *stderr_offset, *limit);
        if (output.error) {
          fail(output.error);
          return;
        }
        StructValue record;
        record.type_name = "nil::std::process::ProcessOutput";
        record.string_fields()["stdout"] = std::move(output.standard_output);
        record.string_fields()["stderr"] = std::move(output.standard_error);
        record.fields()["stdout_next"] = static_cast<std::int64_t>(output.stdout_next);
        record.fields()["stderr_next"] = static_cast<std::int64_t>(output.stderr_next);
        record.fields()["finished"] = output.finished;
        record.fields()["drained"] = output.drained;
        finish(true, std::move(record));
        return;
      }

      if (read_streaming || read_background) {
        const auto *offset = std::get_if<std::int64_t>(&args[1]);
        const auto *limit = std::get_if<std::int64_t>(&args[2]);
        if (!offset || !limit) {
          fail("expected an integer offset and read limit");
          return;
        }
        auto output = read_background ? process_support::read_background(*found->second, *offset, *limit)
                                      : process_support::read_streaming_terminal(*found->second, *offset, *limit);
        if (output.error) {
          fail(output.error);
          return;
        }
        StructValue record;
        record.type_name = read_background ? "nil::std::process::BackgroundOutput" : "nil::std::process::TerminalOutput";
        record.string_fields()["data"] = std::move(output.data);
        record.fields()["start"] = static_cast<std::int64_t>(output.start);
        record.fields()["next"] = static_cast<std::int64_t>(output.next);
        record.fields()["finished"] = output.finished;
        record.fields()["drained"] = output.drained;
        record.fields()["exit_code"] = static_cast<std::int64_t>(output.exit_code);
        record.fields()["signal"] = static_cast<std::int64_t>(output.signal);
        record.fields()["cancelled"] = output.cancelled;
        finish(true, std::move(record));
        return;
      }

      auto result = process_support::collect(*found->second);
      auto completion = std::make_shared<EnumValue>();
      completion->variant_name = result ? "Option::Some" : "Option::None";
      if (result) {
        process_jobs_.erase(found);
        if (result->error) {
          fail(result->error);
          return;
        }
        StructValue record;
        record.type_name = "nil::std::process::ProcessResult";
        record.string_fields()["stdout"] = std::move(result->standard_output);
        record.string_fields()["stderr"] = std::move(result->standard_error);
        record.fields()["exit_code"] = result->exit_code;
        record.fields()["signal"] = result->signal;
        record.fields()["timed_out"] = result->timed_out;
        record.fields()["cancelled"] = result->cancelled;
        record.fields()["output_limited"] = result->output_limited;
        completion->payloads.emplace_back(std::move(record));
      }
      finish(true, std::move(completion));
      return;
    }

    if (fn_name.rfind("keyring.", 0) == 0) {
      auto push_result = [&](bool success, EnumPayload payload) {
        EnumValue reply;
        reply.variant_name = success ? "Result::Ok" : "Result::Error";
        reply.payloads.push_back(std::move(payload));
        pushStack(std::move(reply));
      };
      auto push_error = [&](const char *message) { push_result(false, std::string(message)); };

      if (fn_name == "keyring.poll" || fn_name == "keyring.cancel") {
        const auto *ticket = args.size() == 1 ? std::get_if<std::int64_t>(&args[0]) : nullptr;
        if (!ticket) {
          push_error("keyring: expected an operation ticket");
          return;
        }
        auto found = keyring_operations_.find(*ticket);
        if (fn_name == "keyring.cancel") {
          const bool active = found != keyring_operations_.end();
          if (active) {
            keyring_support::cancel(*found->second);
            keyring_operations_.erase(found);
          }
          push_result(true, static_cast<std::int64_t>(active));
          return;
        }
        if (found == keyring_operations_.end()) {
          push_error("keyring: that operation ticket is not open");
          return;
        }
        auto polled = keyring_support::poll(*found->second);
        if (polled.complete) keyring_operations_.erase(found);
        StructValue record;
        record.type_name = "nil::std::security::KeyringReply";
        record.string_fields()["status"] = polled.status;
        record.string_fields()["secret"] = std::move(polled.secret);
        record.string_fields()["complaint"] = polled.complaint;
        push_result(true, std::move(record));
        return;
      }

      using Action = keyring_support::Action;
      Action action;
      if (fn_name == "keyring.available_begin") action = Action::available;
      else if (fn_name == "keyring.lookup_begin") action = Action::lookup;
      else if (fn_name == "keyring.store_begin") action = Action::store;
      else if (fn_name == "keyring.remove_begin") action = Action::remove;
      else {
        push_error("keyring: unsupported operation");
        return;
      }
      const auto expected = action == Action::available ? 0U : action == Action::store ? 3U : 2U;
      if (args.size() != expected ||
          std::any_of(args.begin(), args.end(), [](const Value &arg) {
            return !std::holds_alternative<std::string>(arg);
          })) {
        push_error("keyring: invalid operation arguments");
        return;
      }
      if (keyring_operations_.size() >= keyring_support::maximum_operations_per_vm) {
        push_error("keyring: too many open operation tickets");
        return;
      }
      const auto ticket = keyring_support::next_ticket();
      if (!ticket) {
        push_error("keyring: no more operation tickets are available");
        return;
      }
      auto text_at = [&](std::size_t index) -> std::string_view {
        return index < args.size() ? std::string_view(std::get<std::string>(args[index])) : std::string_view{};
      };
      auto started = keyring_support::begin(action, text_at(0), text_at(1), text_at(2));
      if (!started.operation) {
        push_result(false, std::move(started.error));
        return;
      }
      try {
        keyring_operations_.emplace(ticket, started.operation);
      } catch (...) {
        keyring_support::cancel(*started.operation);
        throw;
      }
      push_result(true, ticket);
      return;
    }

    if (fn_name.rfind("desktop_inhibit.", 0) == 0) {
      auto push_result = [&](bool success, EnumPayload payload) {
        EnumValue reply;
        reply.variant_name = success ? "Result::Ok" : "Result::Error";
        reply.payloads.push_back(std::move(payload));
        pushStack(std::move(reply));
      };
      auto push_error = [&](const char *message) { push_result(false, std::string(message)); };
      if (fn_name == "desktop_inhibit.begin") {
        const auto *application = args.size() == 2 ? std::get_if<std::string>(&args[0]) : nullptr;
        const auto *reason = args.size() == 2 ? std::get_if<std::string>(&args[1]) : nullptr;
        if (!application || !reason) {
          push_error("Desktop sleep inhibitor expects an application name and reason.");
          return;
        }
        if (desktop_inhibitors_.size() >= desktop_inhibit::maximum_leases) {
          push_error("Too many desktop sleep inhibitors are open.");
          return;
        }
        const auto ticket = desktop_inhibit::next_ticket();
        if (!ticket) {
          push_error("No more desktop sleep inhibitor tickets are available.");
          return;
        }
        auto started = desktop_inhibit::begin(*application, *reason);
        if (!started.lease) {
          push_result(false, std::move(started.error));
          return;
        }
        try {
          desktop_inhibitors_.emplace(ticket, started.lease);
        } catch (...) {
          desktop_inhibit::release(*started.lease);
          throw;
        }
        push_result(true, ticket);
        return;
      }
      const auto *ticket = args.size() == 1 ? std::get_if<std::int64_t>(&args[0]) : nullptr;
      if (!ticket) {
        push_error("Expected a desktop sleep inhibitor ticket.");
        return;
      }
      const auto found = desktop_inhibitors_.find(*ticket);
      if (fn_name == "desktop_inhibit.release") {
        const bool open = found != desktop_inhibitors_.end();
        if (open) {
          desktop_inhibit::release(*found->second);
          desktop_inhibitors_.erase(found);
        }
        push_result(true, static_cast<std::int64_t>(open));
      } else if (fn_name == "desktop_inhibit.status" && found != desktop_inhibitors_.end()) {
        push_result(true, std::string(desktop_inhibit::status(*found->second)));
      } else {
        push_error("That desktop sleep inhibitor ticket is no longer open.");
      }
      return;
    }

    // --- Network intrinsics ---
    //
    // The standard library has described sockets and an HTTP server for a
    // while with nothing underneath them. This is that floor. Each call gives
    // back a Result, because every one of these fails for reasons outside the
    // program and a server has to answer all of them on an ordinary day.
    //
    // A program never sees a descriptor. It is handed a token into
    // socket_handles_, which is what stops it reading from a descriptor the
    // host opened and what lets the runtime close whatever is still open when
    // the run ends.
    if (fn_name.rfind("net.", 0) == 0) {
      auto push_ok_text = [&](const std::string &text) {
        EnumValue ok; ok.variant_name = "Result::Ok"; ok.payloads.push_back(text);
        pushStack(ok);
      };
      auto push_ok_number = [&](std::int64_t number) {
        EnumValue ok; ok.variant_name = "Result::Ok"; ok.payloads.push_back(number);
        pushStack(ok);
      };
      auto push_error = [&](const std::string &message) {
        EnumValue bad; bad.variant_name = "Result::Error"; bad.payloads.push_back(message);
        pushStack(bad);
      };
      if (fn_name == "net.local_interface_addresses") {
        auto listed = net_support::local_interface_addresses();
        if (!listed.error.empty()) {
          push_error(listed.error);
          return;
        }
        constexpr auto element_type = "nil::std::net::NetworkInterfaceAddress";
        HeapBlock block;
        block.type_name = "array";
        block.element_type = element_type;
        block.element_count = listed.addresses.size();
        block.data.reserve(listed.addresses.size());
        for (auto &item : listed.addresses) {
          StructValue address;
          address.type_name = element_type;
          address.string_fields()["name"] = std::move(item.name);
          address.string_fields()["address"] = std::move(item.address);
          address.string_fields()["family"] = item.family == 4 ? "IPv4" : "IPv6";
          address.fields()["up"] = static_cast<std::int64_t>(item.up);
          address.fields()["loopback"] = static_cast<std::int64_t>(item.loopback);
          address.fields()["scope_id"] = static_cast<std::int64_t>(item.scope_id);
          block.data.emplace_back(std::move(address));
        }
        const auto extent = std::max<std::uint64_t>(1, block.element_count) * 8;
        if (next_ptr_ < 0 || extent > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max() - next_ptr_)) {
          push_error("net.local_interface_addresses: could not allocate the interface list");
          return;
        }
        const auto handle = next_ptr_;
        next_ptr_ += static_cast<std::int64_t>(extent);
        storeHeapBlock(handle, std::move(block));
        EnumValue reply;
        reply.variant_name = "Result::Ok";
        reply.payloads.emplace_back(ArrayHandle{handle});
        pushStack(std::move(reply));
        return;
      }
      auto text_at = [&](std::size_t index, std::string &into) -> bool {
        if (index >= args.size() || !std::holds_alternative<std::string>(args[index]))
          return false;
        into = std::get<std::string>(args[index]);
        return true;
      };
      auto number_at = [&](std::size_t index, std::int64_t &into) -> bool {
        if (index >= args.size()) return false;
        if (const auto *wide = std::get_if<int64_t>(&args[index])) { into = *wide; return true; }
        return false;
      };
      // Resolves a token to a live socket. Every failure here is the program
      // using a token it was never given or has already closed, so the
      // message says that rather than reporting a system error it did not
      // cause.
      auto socket_at = [&](std::size_t index, VM::SocketHandle *&into,
                           std::string &complaint) -> bool {
        std::int64_t token = 0;
        if (!number_at(index, token)) {
          complaint = fn_name + ": expected a socket handle";
          return false;
        }
        auto found = socket_handles_.find(token);
        if (found == socket_handles_.end()) {
          complaint = fn_name + ": that socket is not open";
          return false;
        }
        into = &found->second;
        return true;
      };

      auto retain_socket = [&](net_support::socket_descriptor descriptor, bool listening,
                               bool connecting = false, std::shared_ptr<net_support::LocalSocketPath> local_path = {},
                               std::shared_ptr<tls_support::Session> tls = {},
                               std::shared_ptr<tls_support::ServerContext> tls_server = {}, bool verified_unix_peer = false) {
        if (next_socket_handle_ > (std::numeric_limits<std::int64_t>::max)() / 8) {
          net_support::close_descriptor(descriptor);
          push_error("net: socket handle space is exhausted");
          return;
        }
        const auto token = next_socket_handle_;
        try {
          socket_handles_.emplace(token, VM::SocketHandle{descriptor, listening, connecting,
              std::move(tls), std::move(local_path), std::move(tls_server), verified_unix_peer});
        } catch (...) {
          net_support::close_descriptor(descriptor);
          throw;
        }
        ++next_socket_handle_;
        push_ok_number(token);
      };

      if (fn_name == "net.idna_to_ascii" || fn_name == "net.idna_to_unicode") {
        const auto* domain = args.size() == 1 ? std::get_if<std::string>(&args.front()) : nullptr;
        if (!domain) {
          push_error("Expected an internationalized domain name.");
          return;
        }
        const auto converted = net_idna::convert_domain(*domain, fn_name == "net.idna_to_unicode");
        if (converted.error) push_error(converted.error);
        else push_ok_text(converted.domain);
        return;
      }

      if (fn_name == "net.resolve_async") {
        std::string host;
        if (args.size() != 1 || !text_at(0, host)) {
          push_error("net.resolve_async: expected a host name");
          return;
        }
        if (resolutions_.size() >= net_support::max_resolutions_per_vm ||
            next_socket_handle_ > (std::numeric_limits<std::int64_t>::max)() / 8) {
          push_error("net.resolve_async: no hostname lookup handles are available");
          return;
        }
        auto started = net_support::begin_resolution(host);
        if (!started.job) {
          push_error(started.error);
          return;
        }
        const auto token = next_socket_handle_++;
        resolutions_.emplace(token, std::move(started.job));
        push_ok_number(token);
        return;
      }

      if (fn_name == "net.poll_resolve" || fn_name == "net.cancel_resolve") {
        std::int64_t token = 0;
        if (args.size() != 1 || !number_at(0, token)) {
          push_error(fn_name + ": expected a hostname lookup handle");
          return;
        }
        if (fn_name == "net.cancel_resolve") {
          push_ok_number(static_cast<std::int64_t>(resolutions_.erase(token)));
          return;
        }
        const auto found = resolutions_.find(token);
        if (found == resolutions_.end()) {
          push_error("net.poll_resolve: that hostname lookup is not open");
          return;
        }

        const auto progress = found->second->progress.load(std::memory_order_acquire);
        std::vector<std::string> addresses;
        if (progress != net_support::ResolutionProgress::pending) {
          addresses = std::move(found->second->addresses);
          resolutions_.erase(found);
          if (progress == net_support::ResolutionProgress::failed) {
            push_error("net.poll_resolve: the host could not be resolved");
            return;
          }
        }
        HeapBlock block;
        block.type_name = "array";
        block.element_type = "text";
        block.element_count = addresses.size();
        block.data.reserve(addresses.size());
        for (auto &address : addresses) block.data.emplace_back(std::move(address));
        const auto extent = std::max<std::uint64_t>(1, block.element_count) * 8;
        if (next_ptr_ < 0 || extent > static_cast<std::uint64_t>(
                std::numeric_limits<std::int64_t>::max() - next_ptr_))
          throw std::runtime_error("Hostname lookup result allocation is too large");
        const auto handle = next_ptr_;
        next_ptr_ += static_cast<std::int64_t>(extent);
        storeHeapBlock(handle, std::move(block));
        EnumValue ok;
        ok.variant_name = "Result::Ok";
        ok.payloads.push_back(ArrayHandle{handle});
        pushStack(ok);
        if (memory_mode_ == MemoryMode::SAFE_GC && gc_critical_depth_ == 0 &&
            ++alloc_count_ >= gc_threshold_) gcCollect();
        return;
      }

      auto close_socket = [&](std::int64_t token) {
        auto found = socket_handles_.find(token);
        if (found == socket_handles_.end()) return false;
        found->second.tls.reset();
        net_support::close_descriptor(found->second.descriptor);
        socket_handles_.erase(found);
        return true;
      };

      if (fn_name == "net.ipv4_loopback_port_available") {
        std::int64_t port = 0;
        if (args.size() != 1 || !number_at(0, port)) {
          push_error("net.ipv4_loopback_port_available: expected one port");
          return;
        }
        const auto result = net_support::ipv4_loopback_port_available(port);
        if (!result.error.empty()) push_error(result.error);
        else push_ok_number(result.available ? 1 : 0);
        return;
      }

      if (fn_name == "net.listen" || fn_name == "net.listen_reuse_port") {
        std::string host;
        std::int64_t port = 0;
        std::int64_t backlog = 0;
        if (!text_at(0, host) || !number_at(1, port) || !number_at(2, backlog)) {
          push_error("net.listen: expected a host, a port and a backlog");
          return;
        }
        const auto opened = net_support::listen_on(host, port, backlog, fn_name == "net.listen_reuse_port");
        if (!opened.ok()) {
          push_error(opened.error);
          return;
        }
        retain_socket(opened.descriptor, true);
        return;
      }

      if (fn_name == "net.listen_tls") {
#ifdef NIL_ENABLE_OPENSSL_TLS
        std::string host;
        std::int64_t port = 0, backlog = 0;
        const auto *chain = args.size() == 5 ? std::get_if<std::string>(&args[3]) : nullptr;
        const auto *key = args.size() == 5 ? std::get_if<std::string>(&args[4]) : nullptr;
        if (!text_at(0, host) || !number_at(1, port) || !number_at(2, backlog) || !chain || !key) {
          push_error("net.listen_tls: expected a numeric address, port, backlog, certificate chain PEM and private key PEM");
          return;
        }
        in_addr ipv4 {};
        in6_addr ipv6 {};
        const bool numeric_v4 = ::inet_pton(AF_INET, host.c_str(), &ipv4) == 1;
        const bool numeric_v6 = ::inet_pton(AF_INET6, host.c_str(), &ipv6) == 1;
        const bool explicit_address = (numeric_v4 && ipv4.s_addr != INADDR_ANY) ||
            (numeric_v6 && !IN6_IS_ADDR_UNSPECIFIED(&ipv6) && !IN6_IS_ADDR_V4MAPPED(&ipv6));
        if (host.find('\0') != std::string::npos || !explicit_address) {
          push_error("net.listen_tls: expected a numeric non-wildcard bind address without IPv4 mapping");
          return;
        }
        auto identity = tls_support::configure_server(*chain, *key);
        if (!identity.context) {
          push_error(identity.error);
          return;
        }
        const auto opened = net_support::listen_on(host, port, backlog, false);
        if (!opened.ok()) {
          push_error(opened.error);
          return;
        }
        retain_socket(opened.descriptor, true, false, {}, {}, std::move(identity.context));
#else
        push_error("net: TLS is unavailable in this interpreter build");
#endif
        return;
      }

      if (create_tls_identity || certificate_pin || validated_pin) {
#ifdef NIL_ENABLE_OPENSSL_TLS
        const auto *provided = std::get_if<std::string>(&args[0]);
        if (!provided) {
          push_error(fn_name + ": expected an identity name or PEM certificate");
          return;
        }
        if (create_tls_identity) {
          std::int64_t days = 0;
          if (!number_at(1, days)) {
            push_error(fn_name + ": expected a validity in days");
            return;
          }
          auto generated = tls_support::make_self_signed_server_identity(*provided, days);
          if (!generated.error.empty()) {
            push_error(generated.error);
            return;
          }
          StructValue identity;
          identity.type_name = tls_identity_type;
          identity.string_fields()["certificate_pem"] = std::move(generated.certificate);
          identity.string_fields()["private_key_pem"] = std::move(generated.private_key);
          identity.string_fields()["certificate_pin"] = std::move(generated.pin);
          EnumValue reply;
          reply.variant_name = "Result::Ok";
          reply.payloads.emplace_back(std::move(identity));
          pushStack(std::move(reply));
          return;
        }
        tls_support::CertificatePin result;
        if (validated_pin) {
          const auto *key = std::get_if<std::string>(&args[1]);
          if (!key) {
            push_error(fn_name + ": expected a PEM private key");
            return;
          }
          result = tls_support::validated_server_pin(*provided, *key);
        } else {
          result = tls_support::certificate_pin(*provided);
        }
        if (!result.error.empty()) push_error(result.error);
        else push_ok_text(result.pin);
#else
        push_error("net: TLS is unavailable in this interpreter build");
#endif
        return;
      }

      if (fn_name == "net.listen_private_unix") {
        std::string directory, identity, name;
        std::int64_t backlog = 0;
        if (args.size() != 4 || !text_at(0, directory) || !text_at(1, identity) || !text_at(2, name) || !number_at(3, backlog)) {
          push_error("net.listen_private_unix: expected a directory, identity, filename and backlog");
          return;
        }
        auto opened = net_support::listen_private_unix(directory, identity, name, backlog);
        if (!opened.socket.ok()) {
          push_error(opened.socket.error);
          return;
        }
        retain_socket(opened.socket.descriptor, true, false, std::move(opened.path));
        return;
      }

      if (fn_name == "net.connect_private_unix") {
        std::string directory, identity, name;
        if (args.size() != 3 || !text_at(0, directory) || !text_at(1, identity) || !text_at(2, name)) {
          push_error("net.connect_private_unix: expected a directory, identity and filename");
          return;
        }
        const auto opened = net_support::connect_private_unix(directory, identity, name);
        if (!opened.ok()) {
          push_error(opened.error);
          return;
        }
        retain_socket(opened.descriptor, false, false);
        return;
      }

      if (fn_name == "net.inspect_protected_unix_peer") {
        std::string directory, identity, relative;
        if (args.size() != 3 || !text_at(0, directory) || !text_at(1, identity) || !text_at(2, relative)) {
          push_error("net.inspect_protected_unix_peer: expected a directory, identity and relative path");
          return;
        }
        auto inspected = net_support::inspect_protected_unix_peer(directory, identity, relative);
        if (!inspected.error.empty()) {
          push_error(inspected.error);
          return;
        }
        StructValue peer;
        peer.type_name = "nil::std::net::ProtectedUnixPeer";
        peer.fields()["pid"] = inspected.pid;
        peer.fields()["uid"] = inspected.uid;
        peer.string_fields()["endpoint_identity"] = std::move(inspected.endpoint_identity);
        peer.string_fields()["endpoint_revision"] = std::move(inspected.endpoint_revision);
        EnumValue reply;
        reply.variant_name = "Result::Ok";
        reply.payloads.emplace_back(std::move(peer));
        pushStack(std::move(reply));
        return;
      }

      if (fn_name == "net.connect_verified_unix_peer") {
        std::string directory, identity, relative;
        net_support::ProtectedUnixPeer expected;
        if (args.size() != 7 || !text_at(0, directory) || !text_at(1, identity) || !text_at(2, relative) ||
            !number_at(3, expected.pid) || !number_at(4, expected.uid) ||
            !text_at(5, expected.endpoint_identity) || !text_at(6, expected.endpoint_revision)) {
          push_error("net.connect_verified_unix_peer: expected a verified path and peer receipt");
          return;
        }
        const auto opened = net_support::connect_verified_unix_peer(directory, identity, relative, expected);
        if (!opened.ok()) {
          push_error(opened.error);
          return;
        }
        retain_socket(opened.descriptor, false, false, {}, {}, {}, true);
        return;
      }

      if (fn_name == "net.open_verified_output_pipe") {
        std::int64_t stream = 0;
        if (args.size() != 1 || !number_at(0, stream) || !socket_handles_.count(stream) ||
            !socket_handles_.at(stream).verified_unix_peer) {
          push_error("net.open_verified_output_pipe: expected a verified Unix peer");
          return;
        }
        if (output_pipes_.size() >= 16 || next_socket_handle_ > (std::numeric_limits<std::int64_t>::max)() / 8) {
          push_error("net.open_verified_output_pipe: output pipe limit exceeded");
          return;
        }
        std::string error;
        auto pipe = net_support::open_verified_output_pipe(stream, error);
        if (!pipe) {
          push_error(error);
          return;
        }
        const auto token = next_socket_handle_++;
        output_pipes_.emplace(token, std::move(pipe));
        push_ok_number(token);
        return;
      }

      if (fn_name == "net.send_with_output_pipe") {
        std::int64_t stream = 0, token = 0;
        std::string data;
        if (args.size() != 3 || !number_at(0, stream) || !number_at(1, token) || !text_at(2, data) ||
            !socket_handles_.count(stream) || !output_pipes_.count(token) || output_pipes_.at(token)->stream != stream) {
          push_error("net.send_with_output_pipe: expected a pipe belonging to this verified peer");
          return;
        }
        const auto sent = net_support::send_with_output_pipe(socket_handles_.at(stream).descriptor, *output_pipes_.at(token), data);
        if (!sent.ok()) push_error(sent.error);
        else push_ok_number(sent.would_block ? -1 : sent.count);
        return;
      }

      if (fn_name == "net.receive_output_pipe") {
        std::int64_t token = 0, maximum = 0;
        last_received_.clear();
        if (args.size() != 2 || !number_at(0, token) || !number_at(1, maximum) || !output_pipes_.count(token)) {
          push_error("net.receive_output_pipe: expected an open output pipe and a byte limit");
          return;
        }
        auto got = net_support::receive_output_pipe(*output_pipes_.at(token), maximum);
        if (!got.ok()) push_error(got.error);
        else {
          last_received_ = std::move(got.data);
          push_ok_number(got.would_block ? -1 : got.count);
        }
        return;
      }

      if (fn_name == "net.close_output_pipe") {
        std::int64_t token = 0;
        if (args.size() != 1 || !number_at(0, token)) push_error("net.close_output_pipe: expected an output pipe handle");
        else push_ok_number(static_cast<std::int64_t>(output_pipes_.erase(token)));
        return;
      }

      if (fn_name == "net.accept") {
        VM::SocketHandle *held = nullptr;
        std::string complaint;
        if (!socket_at(0, held, complaint)) {
          push_error(complaint);
          return;
        }
        if (!held->listening) {
          push_error("net.accept: that socket is a connection, not a listener");
          return;
        }
        const auto opened = net_support::accept_on(held->descriptor);
        // Zero means "nothing pending" on a listener that was asked not to
        // block. Handles start at one, so it cannot be mistaken for one.
        if (opened.would_block) {
          push_ok_number(0);
          return;
        }
        if (!opened.ok()) {
          push_error(opened.error);
          return;
        }
        std::shared_ptr<tls_support::Session> session;
#ifdef NIL_ENABLE_OPENSSL_TLS
        if (held->tls_server) {
          try {
            complaint = net_support::set_blocking(opened.descriptor, false);
            if (complaint.empty()) {
              auto initialized = tls_support::begin_server(opened.descriptor, *held->tls_server);
              session = std::move(initialized.session);
              complaint = std::move(initialized.error);
            }
          } catch (...) {
            net_support::close_descriptor(opened.descriptor);
            throw;
          }
          if (!session) {
            net_support::close_descriptor(opened.descriptor);
            push_error(complaint);
            return;
          }
        }
#endif
        retain_socket(opened.descriptor, false, false, {}, std::move(session));
        return;
      }

      if (fn_name == "net.connect") {
        std::string host;
        std::int64_t port = 0;
        if (!text_at(0, host) || !number_at(1, port)) {
          push_error("net.connect: expected a host and a port");
          return;
        }
        const auto opened = net_support::connect_to(host, port);
        if (!opened.ok()) {
          push_error(opened.error);
          return;
        }
        retain_socket(opened.descriptor, false);
        return;
      }

      if (fn_name == "net.begin_numeric_connect") {
        std::string host;
        std::int64_t port = 0;
        if (!text_at(0, host) || !number_at(1, port)) {
          push_error("net.begin_numeric_connect: expected a numeric host and a port");
          return;
        }
        auto opened = net_support::begin_numeric_connect(host, port);
        if (!opened.ok()) {
          push_error(opened.error);
          return;
        }
        retain_socket(opened.descriptor, false, true);
        return;
      }

      if (fn_name == "net.poll_connect") {
        VM::SocketHandle *held = nullptr;
        std::string complaint;
        if (!socket_at(0, held, complaint)) {
          push_error(complaint);
          return;
        }
        if (held->listening) {
          push_error("net.poll_connect: that socket is a listener, not a connection");
          return;
        }
        if (held->connecting) {
          const auto progress = net_support::poll_connect(held->descriptor);
          if (!progress.error.empty()) {
            std::int64_t token = 0;
            number_at(0, token);
            close_socket(token);
            push_error(progress.error);
            return;
          }
          if (!progress.complete) {
            push_ok_number(0);
            return;
          }
          held->connecting = false;
        }
        push_ok_number(1);
        return;
      }

      if (fn_name == "net.begin_tls" || fn_name == "net.begin_tls_pinned") {
        VM::SocketHandle *held = nullptr;
        std::string complaint, peer, credential;
        if (!socket_at(0, held, complaint)) {
          push_error(complaint);
          return;
        }
        const bool pinned = fn_name == "net.begin_tls_pinned";
        if (!text_at(1, peer) || !text_at(2, credential)) {
          push_error(pinned ? "net.begin_tls_pinned: expected a peer name and leaf pin" :
                              "net.begin_tls: expected a peer name and trust file");
          return;
        }
        if (held->listening || held->connecting || held->tls) {
          push_error(pinned ? "net.begin_tls_pinned: expected a connected plaintext socket" :
                              "net.begin_tls: expected a connected plaintext socket");
          return;
        }
        std::int64_t token = 0;
        number_at(0, token);
#ifdef NIL_ENABLE_OPENSSL_TLS
        complaint = net_support::set_blocking(held->descriptor, false);
        if (complaint.empty()) {
          auto opened = pinned ? tls_support::begin_pinned(held->descriptor, peer, credential) :
                                 tls_support::begin(held->descriptor, peer, credential);
          if (opened.session) {
            held->tls = std::move(opened.session);
            push_ok_number(token);
            return;
          }
          complaint = std::move(opened.error);
        }
#else
        complaint = "net: TLS is unavailable in this interpreter build";
#endif
        close_socket(token);
        push_error(complaint);
        return;
      }

      if (fn_name == "net.poll_tls") {
        VM::SocketHandle *held = nullptr;
        std::string complaint;
        if (!socket_at(0, held, complaint)) {
          push_error(complaint);
          return;
        }
        if (!held->tls) {
          push_error("net.poll_tls: that socket has no TLS session");
          return;
        }
#ifdef NIL_ENABLE_OPENSSL_TLS
        const auto progress = tls_support::poll(*held->tls);
        if (progress.error.empty()) {
          push_ok_number(progress.complete ? 1 : 0);
        } else {
          std::int64_t token = 0;
          number_at(0, token);
          close_socket(token);
          push_error(progress.error);
        }
#else
        push_error("net: TLS is unavailable in this interpreter build");
#endif
        return;
      }

      if (fn_name == "net.tls_interest" || fn_name == "net.shutdown_tls") {
        VM::SocketHandle *held = nullptr;
        std::string complaint;
        if (!socket_at(0, held, complaint)) {
          push_error(complaint);
          return;
        }
        if (!held->tls) {
          push_error(fn_name + ": that socket has no TLS session");
          return;
        }
#ifdef NIL_ENABLE_OPENSSL_TLS
        if (fn_name == "net.tls_interest") {
          push_ok_number(tls_support::interest(*held->tls));
          return;
        }
        const auto progress = tls_support::shutdown(*held->tls);
        if (progress.error.empty()) {
          push_ok_number(progress.complete ? 1 : 0);
        } else {
          std::int64_t token = 0;
          number_at(0, token);
          close_socket(token);
          push_error(progress.error);
        }
#else
        push_error("net: TLS is unavailable in this interpreter build");
#endif
        return;
      }

      // Reads what has arrived, which may be less than asked for. An orderly
      // close comes back as empty text and not as an error, so a caller
      // reading to the end of a request sees the same shape either way;
      // net.is_open tells them which it was when it matters.
      if (fn_name == "net.read") {
        VM::SocketHandle *held = nullptr;
        std::string complaint;
        std::int64_t wanted = 0;
        if (!socket_at(0, held, complaint)) {
          push_error(complaint);
          return;
        }
        if (!number_at(1, wanted)) {
          push_error("net.read: expected a socket handle and a byte count");
          return;
        }
        if (held->listening) {
          push_error("net.read: that socket is a listener, not a connection");
          return;
        }
        if (held->connecting) {
          push_error("net.read: poll the pending connection before using it");
          return;
        }
        if (held->tls) {
          push_error("net.read: use net.receive on a TLS socket");
          return;
        }
        auto taken = net_support::read_some(held->descriptor, wanted);
        if (!taken.ok()) {
          push_error(taken.error);
          return;
        }
        if (taken.would_block) {
          push_error("net.read: no bytes arrived before the socket deadline or the socket would block");
          return;
        }
        push_ok_text(taken.data);
        return;
      }

      if (fn_name == "net.write") {
        VM::SocketHandle *held = nullptr;
        std::string complaint;
        std::string data;
        if (!socket_at(0, held, complaint)) {
          push_error(complaint);
          return;
        }
        if (!text_at(1, data)) {
          push_error("net.write: expected a socket handle and text to send");
          return;
        }
        if (held->listening) {
          push_error("net.write: that socket is a listener, not a connection");
          return;
        }
        if (held->connecting) {
          push_error("net.write: poll the pending connection before using it");
          return;
        }
        if (held->tls) {
          push_error("net.write: use net.send_some on a TLS socket");
          return;
        }
        auto sent = net_support::write_all(held->descriptor, data);
        if (!sent.ok()) {
          push_error(sent.error);
          return;
        }
        push_ok_number(sent.count);
        return;
      }

      if (fn_name == "net.close") {
        std::int64_t token = 0;
        if (!number_at(0, token)) {
          push_error("net.close: expected a socket handle");
          return;
        }
        // Closing something already closed succeeds for idempotent cleanup.
        push_ok_number(close_socket(token) ? 1 : 0);
        return;
      }

      if (fn_name == "net.set_timeout") {
        VM::SocketHandle *held = nullptr;
        std::string complaint;
        std::int64_t milliseconds = 0;
        if (!socket_at(0, held, complaint)) {
          push_error(complaint);
          return;
        }
        if (!number_at(1, milliseconds)) {
          push_error("net.set_timeout: expected a socket handle and milliseconds");
          return;
        }
        const auto error = net_support::set_timeout(held->descriptor, milliseconds);
        if (!error.empty()) {
          push_error(error);
          return;
        }
        push_ok_number(milliseconds);
        return;
      }

      if (fn_name == "net.set_no_delay") {
        VM::SocketHandle *held = nullptr;
        std::string complaint;
        std::int64_t enabled = 1;
        if (!socket_at(0, held, complaint)) {
          push_error(complaint);
          return;
        }
        number_at(1, enabled);
        const auto error = net_support::set_no_delay(held->descriptor, enabled != 0);
        if (!error.empty()) {
          push_error(error);
          return;
        }
        push_ok_number(enabled != 0 ? 1 : 0);
        return;
      }

      // Reading and writing without blocking.
      //
      // Two calls rather than one, because a single Result<text, text> has no
      // room for the three answers a non-blocking read has to give: bytes
      // arrived, the peer closed, or nothing is available yet. Conflating the
      // last two is the classic event-loop bug -- a spurious wakeup then
      // looks like a hangup and the connection is dropped mid-request. So
      // `receive` reports which happened and `received` hands over the bytes.
      if (fn_name == "net.receive") {
        VM::SocketHandle *held = nullptr;
        std::string complaint;
        std::int64_t wanted = 0;
        if (!socket_at(0, held, complaint)) {
          push_error(complaint);
          return;
        }
        if (!number_at(1, wanted)) {
          push_error("net.receive: expected a socket handle and a byte count");
          return;
        }
        if (held->listening) {
          push_error("net.receive: that socket is a listener, not a connection");
          return;
        }
        if (held->connecting) {
          push_error("net.receive: poll the pending connection before using it");
          return;
        }
#ifdef NIL_ENABLE_OPENSSL_TLS
        auto taken = held->tls ? tls_support::receive(*held->tls, wanted)
                               : net_support::read_some(held->descriptor, wanted);
#else
        auto taken = net_support::read_some(held->descriptor, wanted);
#endif
        if (!taken.ok()) {
          last_received_.clear();
          if (held->tls) {
            std::int64_t token = 0;
            number_at(0, token);
            close_socket(token);
          }
          push_error(taken.error);
          return;
        }
        if (taken.would_block) {
          last_received_.clear();
          push_ok_number(-1);
          return;
        }
        if (taken.closed) {
          last_received_.clear();
          push_ok_number(0);
          return;
        }
        last_received_ = std::move(taken.data);
        push_ok_number(static_cast<std::int64_t>(last_received_.size()));
        return;
      }

      if (fn_name == "net.received") {
        push_ok_text(last_received_);
        return;
      }

      // Sends what the socket will take now, from an offset into the data.
      // Minus one means it would block: the buffer is full and poll will say
      // when it is not. Zero bytes sent with no block is possible for an
      // empty remainder and is not an error.
      if (fn_name == "net.send_some") {
        VM::SocketHandle *held = nullptr;
        std::string complaint;
        std::string data;
        std::int64_t offset = 0;
        if (!socket_at(0, held, complaint)) {
          push_error(complaint);
          return;
        }
        if (!text_at(1, data) || !number_at(2, offset)) {
          push_error("net.send_some: expected a socket handle, text, and an offset");
          return;
        }
        if (held->listening) {
          push_error("net.send_some: that socket is a listener, not a connection");
          return;
        }
        if (held->connecting) {
          push_error("net.send_some: poll the pending connection before using it");
          return;
        }
        if (offset < 0) {
          push_error("net.send_some: an offset cannot be negative");
          return;
        }
        const auto start = static_cast<std::size_t>(offset);
#ifdef NIL_ENABLE_OPENSSL_TLS
        auto sent = held->tls ? tls_support::send_some(*held->tls, data, start)
                              : net_support::write_some(held->descriptor, data, start);
#else
        auto sent = net_support::write_some(held->descriptor, data, start);
#endif
        if (!sent.ok()) {
          if (held->tls) {
            std::int64_t token = 0;
            number_at(0, token);
            close_socket(token);
          }
          push_error(sent.error);
          return;
        }
        if (sent.would_block) {
          push_ok_number(-1);
          return;
        }
        push_ok_number(sent.count);
        return;
      }

      if (fn_name == "net.set_blocking") {
        VM::SocketHandle *held = nullptr;
        std::string complaint;
        std::int64_t blocking = 1;
        if (!socket_at(0, held, complaint)) {
          push_error(complaint);
          return;
        }
        number_at(1, blocking);
        if (blocking != 0 && held->tls) {
          push_error("net.set_blocking: a TLS socket must remain nonblocking");
          return;
        }
        const auto error = net_support::set_blocking(held->descriptor, blocking != 0);
        if (!error.empty()) {
          push_error(error);
          return;
        }
        push_ok_number(blocking != 0 ? 1 : 0);
        return;
      }

      if (fn_name == "net.set_reuse_port") {
        VM::SocketHandle *held = nullptr;
        std::string complaint;
        std::int64_t enabled = 1;
        if (!socket_at(0, held, complaint)) {
          push_error(complaint);
          return;
        }
        number_at(1, enabled);
        const auto error = net_support::set_reuse_port(held->descriptor, enabled != 0);
        if (!error.empty()) {
          push_error(error);
          return;
        }
        push_ok_number(enabled != 0 ? 1 : 0);
        return;
      }

      // Watching, waiting and draining. The set lives in the VM so that no
      // array crosses this boundary; see the fields on VM for why.
      if (fn_name == "net.watch") {
        VM::SocketHandle *held = nullptr;
        std::string complaint;
        std::int64_t wanted = net_support::ready_readable;
        if (!socket_at(0, held, complaint)) {
          push_error(complaint);
          return;
        }
        std::int64_t token = 0;
        number_at(0, token);
        if (args.size() > 1)
          number_at(1, wanted);
        if (wanted == 0)
          wanted = net_support::ready_readable;
        if (watch_wanted_.find(token) == watch_wanted_.end())
          watch_order_.push_back(token);
        watch_wanted_[token] = wanted;
        push_ok_number(static_cast<std::int64_t>(watch_order_.size()));
        return;
      }

      if (fn_name == "net.unwatch") {
        std::int64_t token = 0;
        if (!number_at(0, token)) {
          push_error("net.unwatch: expected a socket handle");
          return;
        }
        // Unwatching something not watched is not a failure: it is what a
        // close path does when it does not track whether it registered.
        if (watch_wanted_.erase(token) != 0)
          watch_order_.erase(std::remove(watch_order_.begin(), watch_order_.end(), token),
                             watch_order_.end());
        push_ok_number(static_cast<std::int64_t>(watch_order_.size()));
        return;
      }

      if (fn_name == "net.watch_count") {
        pushStack((int64_t)static_cast<std::int64_t>(watch_order_.size()));
        return;
      }

      // Waits, then replaces the ready set. A wait discards whatever the
      // previous one found: a program that did not drain it has moved on, and
      // keeping stale readiness would hand it a handle that may since have
      // been closed and reissued.
      if (fn_name == "net.wait") {
        std::int64_t timeout = 0;
        if (!number_at(0, timeout)) {
          push_error("net.wait: expected a timeout in milliseconds");
          return;
        }
        ready_.clear();
        ready_cursor_ = 0;

        std::vector<net_support::Watched> watching;
        watching.reserve(watch_order_.size());
#ifdef NIL_ENABLE_OPENSSL_TLS
        std::unordered_set<std::int64_t> buffered_tls;
#endif
        // Rebuilt per wait from the live handle table, so a socket closed
        // since the last wait is simply not watched rather than polled on a
        // descriptor number that now means something else.
        std::vector<std::int64_t> still_open;
        still_open.reserve(watch_order_.size());
        for (const auto token : watch_order_) {
          auto found = socket_handles_.find(token);
          if (found == socket_handles_.end()) {
            watch_wanted_.erase(token);
            continue;
          }
          still_open.push_back(token);
          const auto flags = watch_wanted_[token];
          watching.push_back(net_support::Watched{token, found->second.descriptor,
                                                 flags});
#ifdef NIL_ENABLE_OPENSSL_TLS
          // A short application read may leave an already-decrypted TLS
          // record even though the underlying socket is no longer readable.
          if ((flags & net_support::ready_readable) && found->second.tls &&
              tls_support::buffered_read(*found->second.tls)) buffered_tls.insert(token);
#endif
        }
        watch_order_ = std::move(still_open);

        if (watching.empty()) {
          // Nothing to wait for. Sleeping for the timeout would be the honest
          // reading, but a loop that watched nothing by mistake would then be
          // an invisible stall; zero ready and an immediate return lets the
          // caller notice.
          push_ok_number(0);
          return;
        }

        std::vector<net_support::Ready> found;
        auto delay = timeout;
#ifdef NIL_ENABLE_OPENSSL_TLS
        if (!buffered_tls.empty() && delay <= net_support::max_timeout_ms) delay = 0;
#endif
        const auto error = net_support::poll_wait(watching, delay, found);
        if (!error.empty()) {
          push_error(error);
          return;
        }
        ready_.reserve(found.size());
        for (const auto &one : found) {
          auto flags = one.flags;
#ifdef NIL_ENABLE_OPENSSL_TLS
          if (buffered_tls.erase(one.token)) flags |= net_support::ready_readable;
#endif
          ready_.emplace_back(one.token, flags);
        }
#ifdef NIL_ENABLE_OPENSSL_TLS
        if (!buffered_tls.empty()) {
          for (const auto token : watch_order_)
            if (buffered_tls.count(token)) ready_.emplace_back(token, net_support::ready_readable);
        }
#endif
        push_ok_number(static_cast<std::int64_t>(ready_.size()));
        return;
      }

      // One ready socket per call, packed as handle * 8 + flags, and zero when
      // the set is drained.
      //
      // Packed rather than returned as a pair because an intrinsic gives back
      // one value, and two calls whose meaning depended on being made in
      // order would be worse than arithmetic the caller can see. The Ny
      // declarations carry ready_handle and ready_flags so no caller has to
      // write the division.
      if (fn_name == "net.next_ready") {
        while (ready_cursor_ < ready_.size()) {
          const auto &one = ready_[ready_cursor_++];
          if (socket_handles_.count(one.first) == 0) continue;
          push_ok_number(one.first * 8 + one.second);
          return;
        }
        push_ok_number(0);
        return;
      }

      if (fn_name == "net.peer_address") {
        VM::SocketHandle *held = nullptr;
        std::string complaint;
        if (!socket_at(0, held, complaint)) {
          push_error(complaint);
          return;
        }
        auto found = net_support::peer_address(held->descriptor);
        if (!found.ok()) {
          push_error(found.error);
          return;
        }
        push_ok_text(found.data);
        return;
      }

      // Whether the runtime still holds this token. Not whether the peer is
      // reachable -- nothing short of a write can tell you that.
      if (fn_name == "net.is_open") {
        std::int64_t token = 0;
        if (!number_at(0, token)) {
          pushStack((int64_t)0);
          return;
        }
        pushStack((int64_t)(socket_handles_.count(token) != 0 ? 1 : 0));
        return;
      }

      throw std::runtime_error("unsupported network intrinsic: " + fn_name);
    }

    // --- Terminal intrinsics ---
    //
    // nil.std.io's console is line-oriented: it cannot read a key until
    // Return is pressed and cannot measure the window it writes into, so
    // nothing that draws is expressible through it. These five ask the
    // operating system the questions only it can answer -- is a terminal
    // there, how big is it, take it out of line mode, read what was typed,
    // give it back -- and everything above them is escape sequences a caller
    // writes as ordinary text.
    if (fn_name.rfind("terminal.", 0) == 0) {
      auto push_ok_number = [&](std::int64_t number) {
        EnumValue ok; ok.variant_name = "Result::Ok"; ok.payloads.push_back(number);
        pushStack(ok);
      };
      auto push_ok_text = [&](std::string text) {
        EnumValue ok; ok.variant_name = "Result::Ok"; ok.payloads.push_back(std::move(text));
        pushStack(ok);
      };
      auto push_error = [&](const std::string &message) {
        EnumValue bad; bad.variant_name = "Result::Error"; bad.payloads.push_back(message);
        pushStack(bad);
      };
      auto number_at = [&](std::size_t index, std::int64_t &into) -> bool {
        if (index >= args.size()) return false;
        if (const auto *wide = std::get_if<int64_t>(&args[index])) { into = *wide; return true; }
        return false;
      };

      if (fn_name == "terminal.is_input_terminal") {
        push_ok_number(terminal_support::is_input_terminal() ? 1 : 0);
        return;
      }
      if (fn_name == "terminal.is_output_terminal") {
        push_ok_number(terminal_support::is_output_terminal() ? 1 : 0);
        return;
      }
      if (fn_name == "terminal.columns" || fn_name == "terminal.rows") {
        const auto measured = fn_name == "terminal.columns" ? terminal_support::columns()
                                                            : terminal_support::rows();
        if (!measured.ok()) { push_error(measured.error); return; }
        push_ok_number(measured.value);
        return;
      }
      if (fn_name == "terminal.begin_raw") {
        std::int64_t mode = 0;
        if (!number_at(0, mode)) { push_error("terminal.begin_raw: expected an interrupt mode"); return; }
        // Pending output is published first. A caller that has written a
        // prompt expects it on screen before the terminal stops echoing.
        outputStream() << std::flush;
        const auto taken = terminal_support::begin_raw(mode);
        if (!taken.ok()) { push_error(taken.error); return; }
        push_ok_number(1);
        return;
      }
      if (fn_name == "terminal.end_raw") {
        outputStream() << std::flush;
        const auto given_back = terminal_support::end_raw();
        if (!given_back.ok()) { push_error(given_back.error); return; }
        push_ok_number(1);
        return;
      }
      if (fn_name == "terminal.read_available") {
        std::int64_t timeout_ms = 0;
        if (!number_at(0, timeout_ms)) { push_error("terminal.read_available: expected a timeout"); return; }
        // Anything drawn for this frame reaches the screen before the wait,
        // not after it: a frame published late is a frame the person sees
        // late, however quickly it was composed.
        outputStream() << std::flush;
        auto taken = terminal_support::read_available(timeout_ms);
        if (!taken.ok()) { push_error(taken.error); return; }
        // Bytes as text, which is what crosses into Matrix. An escape
        // sequence is not valid UTF-8 as a whole: read it with
        // nil.std.text's byte_at, never as characters.
        push_ok_text(std::move(taken.bytes));
        return;
      }

      throw std::runtime_error("unsupported terminal intrinsic: " + fn_name);
    }

    if (fn_name == "security.hmac_sha256_hex" || fn_name == "security.matches_hmac_sha256_hex") {
      EnumValue answer;
      answer.variant_name = "Result::Error";
#ifdef NIL_ENABLE_OPENSSL_TLS
      const bool verifying = fn_name == "security.matches_hmac_sha256_hex";
      const auto *key = args.size() == (verifying ? 3u : 2u) ? std::get_if<std::string>(&args[0]) : nullptr;
      const auto *message = key ? std::get_if<std::string>(&args[1]) : nullptr;
      const auto *expected = verifying && message ? std::get_if<std::string>(&args[2]) : nullptr;
      if (!key || key->size() > 1024 || !message || message->size() > (1u << 20) || (verifying && !expected)) {
        answer.payloads.emplace_back("security: HMAC requires a key up to 1024 bytes and a message up to 1 MiB");
      } else {
        std::array<unsigned char, 32> digest{};
        std::size_t size = 0;
        const auto *data = reinterpret_cast<const unsigned char *>(message->data());
        if (!EVP_Q_mac(nullptr, "HMAC", nullptr, "SHA256", nullptr, key->data(), key->size(),
                       data, message->size(), digest.data(), digest.size(), &size) || size != digest.size()) {
          answer.payloads.emplace_back("security: HMAC-SHA-256 is unavailable");
        } else {
          constexpr char hex[] = "0123456789abcdef";
          std::string tag;
          tag.reserve(digest.size() * 2);
          for (const auto octet : digest) {
            tag.push_back(hex[octet >> 4]);
            tag.push_back(hex[octet & 15]);
          }
          answer.variant_name = "Result::Ok";
          if (verifying) {
            const bool matches = expected->size() == tag.size() && CRYPTO_memcmp(expected->data(), tag.data(), tag.size()) == 0;
            answer.payloads.emplace_back(std::int64_t(matches));
          } else {
            answer.payloads.emplace_back(std::move(tag));
          }
        }
      }
#else
      answer.payloads.emplace_back("security: HMAC-SHA-256 is unavailable");
#endif
      pushStack(std::move(answer));
      return;
    }

    // --- Entropy intrinsics ---
    //
    // The only unpredictable source in the standard library. nil.std.math is
    // MINSTD and says itself that it is not cryptographic, so anything
    // drawing a credential has to come here. There is no seeding and no
    // state: these ask the kernel, and if the kernel cannot answer they fail
    // rather than returning something a caller might mistake for a secret.
    if (fn_name.rfind("random.", 0) == 0) {
      auto push_ok_text = [&](const std::string &text) {
        EnumValue ok; ok.variant_name = "Result::Ok"; ok.payloads.push_back(text);
        pushStack(ok);
      };
      auto push_ok_number = [&](std::int64_t number) {
        EnumValue ok; ok.variant_name = "Result::Ok"; ok.payloads.push_back(number);
        pushStack(ok);
      };
      auto push_error = [&](const std::string &message) {
        EnumValue bad; bad.variant_name = "Result::Error"; bad.payloads.push_back(message);
        pushStack(bad);
      };
      auto number_at = [&](std::size_t index, std::int64_t &into) -> bool {
        if (index >= args.size()) return false;
        if (const auto *wide = std::get_if<int64_t>(&args[index])) { into = *wide; return true; }
        return false;
      };

      if (fn_name == "random.hex") {
        std::int64_t count = 0;
        if (!number_at(0, count)) {
          push_error("random.hex: expected a byte count");
          return;
        }
        auto drawn = entropy_support::random_hex(count);
        if (!drawn.ok()) {
          push_error(drawn.error);
          return;
        }
        push_ok_text(drawn.bytes);
        return;
      }

      if (fn_name == "random.bytes") {
        std::int64_t count = 0;
        if (!number_at(0, count)) {
          push_error("random.bytes: expected a byte count");
          return;
        }
        auto drawn = entropy_support::random_bytes(count);
        if (!drawn.ok()) {
          push_error(drawn.error);
          return;
        }
        // As text, so a byte string crosses into Matrix, which cannot index
        // an Ny byte array. The bytes are arbitrary and are not valid UTF-8
        // in general: read them with text.byte_at, not with substring.
        push_ok_text(drawn.bytes);
        return;
      }

      if (fn_name == "random.below") {
        std::int64_t bound = 0;
        if (!number_at(0, bound)) {
          push_error("random.below: expected an upper bound");
          return;
        }
        auto chosen = entropy_support::random_below(bound);
        if (!chosen.ok()) {
          push_error(chosen.error);
          return;
        }
        push_ok_number(chosen.value);
        return;
      }

      throw std::runtime_error("unsupported entropy intrinsic: " + fn_name);
    }

    // --- Byte access to text ---
    //
    // nil.std.text measures and slices by byte but had no way to read a byte
    // as a number, and the one conversion that looked like it would --
    // convert.char_to_i32 -- takes a whole Unicode scalar and raises on a
    // partial one, which no `attempt` can catch. So a byte in the middle of a
    // multi-byte character could not be inspected, and the character could
    // not be isolated to inspect whole, because isolating it needed the same
    // test. Percent-encoding anything non-ASCII was unreachable because of it.
    //
    // These two are deliberately about bytes and say so in their names. They
    // do not know what UTF-8 is: that is the caller's to assemble, and now it
    // can be.
    if (fn_name == "text.byte_at") {
      if (args.size() != 2 || !std::holds_alternative<std::string>(args[0])) {
        pushStack((int64_t)-1);
        return;
      }
      const std::string &subject = std::get<std::string>(args[0]);
      std::int64_t index = -1;
      if (const auto *wide = std::get_if<int64_t>(&args[1])) index = *wide;
      // Out of range is minus one rather than a raise: reading past the end
      // is how a scan over bytes discovers it has finished, and a loop that
      // has to check the length first is a loop that will sometimes forget.
      if (index < 0 || static_cast<std::size_t>(index) >= subject.size()) {
        pushStack((int64_t)-1);
        return;
      }
      pushStack((int64_t)static_cast<unsigned char>(
          subject[static_cast<std::size_t>(index)]));
      return;
    }

    if (fn_name == "text.line_count") {
      const auto *source = args.size() == 1 ? std::get_if<std::string>(&args[0]) : nullptr;
      if (!source) throw std::runtime_error("text.line_count: expected text");
      pushStack(static_cast<std::int64_t>(std::count(source->begin(), source->end(), '\n')) + 1);
      return;
    }

    if (fn_name == "text.replace_literal") {
      auto finish = [&](bool ok, EnumPayload value) {
        EnumValue reply;
        reply.variant_name = ok ? "Result::Ok" : "Result::Error";
        reply.payloads.push_back(std::move(value));
        pushStack(std::move(reply));
      };
      const auto *source = args.size() == 5 ? std::get_if<std::string>(&args[0]) : nullptr;
      const auto *needle = source ? std::get_if<std::string>(&args[1]) : nullptr;
      const auto *replacement = source ? std::get_if<std::string>(&args[2]) : nullptr;
      const auto *all = source ? std::get_if<std::int64_t>(&args[3]) : nullptr;
      const auto *limit = source ? std::get_if<std::int64_t>(&args[4]) : nullptr;
      if (!needle || !replacement || !all || (*all != 0 && *all != 1) || !limit ||
          *limit < 0 || static_cast<std::uint64_t>(*limit) > max_intrinsic_file_bytes ||
          source->size() > max_intrinsic_file_bytes || needle->size() > max_intrinsic_file_bytes) {
        finish(false, std::string("text.replace_literal: invalid arguments"));
        return;
      }
      if (needle->empty()) {
        finish(false, std::string("text.replace_literal: the search text must not be empty"));
        return;
      }
      try {
        auto changed = nil::detail::replace_literal(*source, *needle, *replacement, *all != 0, *limit);
        if (changed.exceeds_limit) {
          finish(false, std::string("text.replace_literal: replacement exceeds the byte limit"));
          return;
        }
        StructValue result;
        result.type_name = "nil::std::text::LiteralReplacement";
        result.string_fields()["content"] = std::move(changed.content);
        result.fields()["matches"] = static_cast<std::int64_t>(changed.matches);
        finish(true, std::move(result));
      } catch (...) {
        finish(false, std::string("text.replace_literal: could not prepare replacement"));
      }
      return;
    }

    if (fn_name == "text.fold_whitespace") {
      const auto *source = args.size() == 2 ? std::get_if<std::string>(&args[0]) : nullptr;
      const auto *lower = source ? std::get_if<std::int64_t>(&args[1]) : nullptr;
      if (!lower || (*lower != 0 && *lower != 1))
        throw std::runtime_error("text.fold_whitespace: expected text and a boolean");
      try {
        nil::detail::valid_utf8(*source);
      } catch (const std::runtime_error &) {
        throw std::runtime_error("text.fold_whitespace: expected well-formed UTF-8");
      }
      pushStack(nil::detail::fold_text_whitespace(*source, *lower != 0));
      return;
    }

    if (fn_name == "text.utf16_length") {
      const auto *source = args.size() == 1 ? std::get_if<std::string>(&args[0]) : nullptr;
      if (!source) throw std::runtime_error("text.utf16_length: expected text");
      try {
        nil::detail::valid_utf8(*source);
      } catch (const std::runtime_error &) {
        throw std::runtime_error("text.utf16_length: expected well-formed UTF-8");
      }
      std::int64_t units = 0;
      for (unsigned char byte : *source) {
        if ((byte & 0xc0U) != 0x80U)
          units += byte >= 0xf0U ? 2 : 1;
      }
      pushStack(units);
      return;
    }

    if (fn_name == "text.lowercase_unicode") {
      const auto *source = args.size() == 1 ? std::get_if<std::string>(&args[0]) : nullptr;
      if (!source || source->size() > 16U * 1024U * 1024U)
        throw std::runtime_error("text.lowercase_unicode: expected at most 16 MiB of text");
      nil::detail::valid_utf8(*source);
      pushStack(nil::detail::lowercase_unicode(*source));
      return;
    }

    if (fn_name == "text.unicode_words") {
      const auto *source = args.size() == 2 ? std::get_if<std::string>(&args[0]) : nullptr;
      const auto *minimum = source ? std::get_if<std::int64_t>(&args[1]) : nullptr;
      if (!minimum || *minimum < 1 || *minimum > 1048576 || source->size() > 1048576)
        throw std::runtime_error("text.unicode_words: expected at most 1 MiB and a positive scalar limit");
      nil::detail::valid_utf8(*source);
      auto words = nil::detail::unicode_words(*source, static_cast<std::size_t>(*minimum));
      HeapBlock block;
      block.type_name = "array";
      block.element_type = "text";
      block.element_count = words.size();
      block.data.reserve(words.size());
      for (auto &word : words) block.data.emplace_back(std::move(word));
      const auto extent = std::max<std::uint64_t>(1, block.element_count) * 8;
      if (next_ptr_ < 0 || extent > static_cast<std::uint64_t>(
              std::numeric_limits<std::int64_t>::max() - next_ptr_))
        throw std::runtime_error("text.unicode_words: result allocation is too large");
      const auto handle = next_ptr_;
      next_ptr_ += static_cast<std::int64_t>(extent);
      storeHeapBlock(handle, std::move(block));
      pushStack(ArrayHandle{handle});
      if (memory_mode_ == MemoryMode::SAFE_GC && gc_critical_depth_ == 0 &&
          ++alloc_count_ >= gc_threshold_) gcCollect();
      return;
    }

    if (fn_name == "text.contains_literal") {
      const auto *source = args.size() == 2 ? std::get_if<std::string>(&args[0]) : nullptr;
      const auto *needle = source ? std::get_if<std::string>(&args[1]) : nullptr;
      if (!needle) throw std::runtime_error("text.contains_literal: expected two texts");
      pushStack(static_cast<std::int64_t>(source->find(*needle) != std::string::npos));
      return;
    }

    if (fn_name == "text.index_of_literal_from") {
      const auto *source = args.size() == 3 ? std::get_if<std::string>(&args[0]) : nullptr;
      const auto *needle = source ? std::get_if<std::string>(&args[1]) : nullptr;
      const auto *offset = needle ? std::get_if<std::int64_t>(&args[2]) : nullptr;
      if (!offset || source->size() > max_intrinsic_file_bytes ||
          needle->size() > max_intrinsic_file_bytes)
        throw std::runtime_error("text.index_of_literal_from: expected texts up to 512 MiB and a byte offset");
      const auto start = std::clamp(*offset, std::int64_t{0}, static_cast<std::int64_t>(source->size()));
      const auto found = source->find(*needle, static_cast<std::size_t>(start));
      pushStack(found == std::string::npos ? std::int64_t{-1} : static_cast<std::int64_t>(found));
      return;
    }

    if (fn_name == "text.trim_ascii") {
      const auto *source = args.size() == 1 ? std::get_if<std::string>(&args[0]) : nullptr;
      if (!source || source->size() > max_intrinsic_file_bytes)
        throw std::runtime_error("text.trim_ascii: expected text up to 512 MiB");
      constexpr auto whitespace = " \t\n\r\f\v";
      const auto first = source->find_first_not_of(whitespace);
      pushStack(first == std::string::npos ? std::string() :
                source->substr(first, source->find_last_not_of(whitespace) - first + 1));
      return;
    }

    if (fn_name == "text.excerpt") {
      const auto *subject = args.size() == 4 ? std::get_if<std::string>(&args[0]) : nullptr;
      const auto *first = subject ? std::get_if<std::int64_t>(&args[1]) : nullptr;
      const auto *last = subject ? std::get_if<std::int64_t>(&args[2]) : nullptr;
      const auto *limit = subject ? std::get_if<std::int64_t>(&args[3]) : nullptr;
      if (!first || !last || !limit || *first < 0 || *last < 0 ||
          *limit < 1 || *limit > nil::detail::maximum_excerpt_units)
        throw std::runtime_error("text.excerpt: expected nonnegative line numbers and a UTF-16 limit from 1 through 262144");
      pushStack(nil::detail::text_excerpt(*subject, *first, *last, *limit));
      return;
    }

    if (fn_name == "text.from_bytes" || fn_name == "text.decode_utf8") {
      const bool decode = fn_name == "text.decode_utf8";
      if (args.size() != (decode ? 2 : 1) ||
          !std::holds_alternative<ArrayHandle>(args[0]) ||
          (decode && !std::holds_alternative<std::int64_t>(args[1])))
        throw std::runtime_error(fn_name + ": expected a live byte array and the declared arguments");
      const auto found = heap_.find(std::get<ArrayHandle>(args[0]).address);
      if (found == heap_.end())
        throw std::runtime_error(fn_name + ": expected a live byte array and the declared arguments");
      const auto &block = found->second;
      std::string result;
      if (block.compact_bytes() && block.data.empty() &&
          block.element_count == block.byte_data.size()) {
        if (block.byte_data.size() > max_intrinsic_file_bytes)
          throw std::runtime_error(fn_name + ": input exceeds size limit");
        result.assign(block.byte_data.begin(), block.byte_data.end());
      } else if (block.type_name == "array" &&
                 canonical_array_scalar(block.element_type) == "u8") {
        if (block.data.size() > max_intrinsic_file_bytes)
          throw std::runtime_error(fn_name + ": input exceeds size limit");
        result.reserve(block.data.size());
        for (const auto &item : block.data) {
          const auto *byte = std::get_if<std::int64_t>(&item);
          if (!byte || *byte < 0 || *byte > 255)
            throw std::runtime_error(fn_name + ": invalid byte element");
          result.push_back(static_cast<char>(static_cast<unsigned char>(*byte)));
        }
      } else {
        throw std::runtime_error(fn_name + ": expected a live byte array and the declared arguments");
      }
      if (!decode) {
        pushStack(std::move(result));
        return;
      }
      EnumValue decoded;
      try {
        nil::detail::valid_utf8(result);
        const bool allow_nul = std::get<std::int64_t>(args[1]) != 0;
        if (!allow_nul && result.find(char(0)) != std::string::npos) {
          decoded.variant_name = "Result::Error";
          decoded.payloads.emplace_back("UTF-8 text contains a NUL byte");
        } else {
          decoded.variant_name = "Result::Ok";
          decoded.payloads.emplace_back(std::move(result));
        }
      } catch (const std::runtime_error &) {
        decoded.variant_name = "Result::Error";
        decoded.payloads.emplace_back("Invalid UTF-8 byte sequence");
      }
      pushStack(decoded);
      return;
    }

    if (fn_name == "security.decode_base64_bytes") {
      const auto *encoded = args.size() == 1 ? std::get_if<std::string>(&args[0]) : nullptr;
      EnumValue result;
      result.variant_name = "Result::Error";
      if (!encoded || encoded->size() > max_intrinsic_file_bytes) {
        result.payloads.emplace_back("Base64 input must be text of at most 512 MiB");
        pushStack(std::move(result));
        return;
      }
      try {
        auto decoded = nil::detail::decode_base64(*encoded);
        if (decoded.error) {
          result.payloads.emplace_back(decoded.error);
        } else {
          HeapBlock block;
          block.type_name = "bytes";
          block.element_type = "u8";
          block.element_count = decoded.bytes.size();
          block.byte_data = std::move(decoded.bytes);
          const auto handle = next_ptr_;
          const auto storage = std::max<std::size_t>(block.element_count, 1U);
          next_ptr_ += static_cast<int64_t>((storage + 7U) & ~std::size_t(7U));
          storeHeapBlock(handle, std::move(block));
          result.variant_name = "Result::Ok";
          result.payloads.emplace_back(ArrayHandle{handle});
        }
      } catch (const std::bad_alloc &) {
        result.variant_name = "Result::Error";
        result.payloads.clear();
        result.payloads.emplace_back("Could not allocate decoded Base64 bytes");
      }
      pushStack(std::move(result));
      return;
    }

    if (fn_name == "text.to_bytes") {
      if (args.size() != 1 || !std::holds_alternative<std::string>(args[0]))
        throw std::runtime_error("text.to_bytes: expected text");
      const auto &subject = std::get<std::string>(args[0]);
      if (subject.size() > max_intrinsic_file_bytes)
        throw std::runtime_error("text.to_bytes: input exceeds size limit");

      HeapBlock block;
      block.type_name = "bytes";
      block.element_type = "u8";
      block.element_count = subject.size();
      block.byte_data.assign(subject.begin(), subject.end());
      const int64_t handle = next_ptr_;
      const std::size_t storage = std::max<std::size_t>(subject.size(), 1U);
      next_ptr_ += static_cast<int64_t>((storage + 7U) & ~std::size_t(7U));
      storeHeapBlock(handle, std::move(block));
      pushStack(ArrayHandle{handle});
      return;
    }

    if (fn_name == "text.from_byte") {
      std::int64_t code = -1;
      if (!args.empty()) {
        if (const auto *wide = std::get_if<int64_t>(&args[0])) code = *wide;
      }
      if (code < 0 || code > 255) {
        pushStack(std::string());
        return;
      }
      // One byte, not one character. 195 gives the single byte 0xC3, where
      // convert.i32_to_char would give the two bytes that encode U+00C3.
      pushStack(std::string(1, static_cast<char>(static_cast<unsigned char>(code))));
      return;
    }

    // --- Path Intrinsics ---
    if (fn_name == "path.combine") {
      if (args.size() == 2) {
        fs::path p1 = portable_path(get_str(args[0]));
        fs::path p2 = portable_path(get_str(args[1]));
        pushStack((p1 / p2).generic_string());
      } else {
        pushStack(std::string(""));
      }
      return;
    }
    if (fn_name == "path.basename") {
      if (args.size() == 1)
        pushStack(portable_path(get_str(args[0])).filename().generic_string());
      else
        pushStack(std::string(""));
      return;
    }
    if (fn_name == "path.dirname") {
      if (args.size() == 1)
        pushStack(portable_path(get_str(args[0])).parent_path().generic_string());
      else
        pushStack(std::string(""));
      return;
    }
    if (fn_name == "path.extension") {
      if (args.size() == 1)
        pushStack(portable_path(get_str(args[0])).extension().generic_string());
      else
        pushStack(std::string(""));
      return;
    }
    if (fn_name == "path.extension_no_dot") {
      if (args.size() == 1 &&
          std::holds_alternative<std::string>(args[0])) {
        std::string extension =
            portable_path(std::get<std::string>(args[0])).extension().generic_string();
        if (!extension.empty() && extension.front() == '.')
          extension.erase(extension.begin());
        pushStack(std::move(extension));
      } else {
        pushStack(std::string(""));
      }
      return;
    }
    if (fn_name == "path.stem") {
      if (args.size() == 1)
        pushStack(portable_path(get_str(args[0])).stem().generic_string());
      else
        pushStack(std::string(""));
      return;
    }
    if (fn_name == "path.absolute") {
      if (args.size() == 1) {
        try {
          pushStack(fs::absolute(portable_path(get_str(args[0]))).generic_string());
        } catch (...) {
          pushStack(std::string(""));
        }
      } else
        pushStack(std::string(""));
      return;
    }
    if (fn_name == "path.is_absolute") {
      if (args.size() == 1) {
        pushStack((int64_t)(portable_path(get_str(args[0])).is_absolute() ? 1 : 0));
      } else
        pushStack((int64_t)0);
      return;
    }

    // --- Dir Intrinsics ---
    if (fn_name == "dir.exists") {
      if (args.size() == 1) {
        std::string p = get_str(args[0]);
        std::error_code ec;
        bool exists = fs::exists(p, ec) && fs::is_directory(p, ec);
        pushStack((int64_t)(exists ? 1 : 0));
      } else
        pushStack((int64_t)0);
      return;
    }
    if (fn_name == "dir.create") {
      if (args.size() == 1) {
        std::error_code ec;
        pushStack(
            (int64_t)(fs::create_directories(get_str(args[0]), ec) ? 1 : 0));
      } else
        pushStack((int64_t)0);
      return;
    }
    if (fn_name == "dir.delete") {
      if (args.size() == 1) {
        std::error_code ec;
        pushStack((int64_t)fs::remove_all(get_str(args[0]), ec));
      } else
        pushStack((int64_t)0);
      return;
    }
    // --- Directory listing as a snapshot -----------------------------------
    //
    // dir.list returns an array of structs, which cannot cross the native
    // boundary. These five carry only numbers and text, so one stdlib API
    // works on both routes. See DirectoryListing in vm.hpp for why the
    // snapshot is taken once and sorted.
    if (fn_name == "dir.open_listing") {
      if (args.size() != 1 || !std::holds_alternative<std::string>(args[0])) {
        pushStack((int64_t)-1);
        return;
      }
      const std::string target = get_str(args[0]);
      std::error_code ec;
      if (!fs::exists(target, ec) || ec || !fs::is_directory(target, ec) || ec) {
        pushStack((int64_t)-1);
        return;
      }
      DirectoryListing listing;
      fs::directory_iterator cursor(target, ec);
      if (ec) {
        pushStack((int64_t)-1);
        return;
      }
      for (const auto &entry : cursor) {
        DirectoryListing::Entry row;
        row.name = entry.path().filename().string();
        std::error_code kind;
        row.is_directory = entry.is_directory(kind) && !kind;
        listing.entries.push_back(std::move(row));
      }
      std::sort(listing.entries.begin(), listing.entries.end(),
                [](const DirectoryListing::Entry &left,
                   const DirectoryListing::Entry &right) {
                  return left.name < right.name;
                });
      if (next_directory_listing_ >= INT64_MAX) {
        pushStack((int64_t)-1);
        return;
      }
      const int64_t token = next_directory_listing_++;
      directory_listings_.emplace(token, std::move(listing));
      pushStack(token);
      return;
    }
    if (fn_name == "dir.listing_count") {
      if (args.size() != 1 || !std::holds_alternative<int64_t>(args[0])) {
        pushStack((int64_t)-1);
        return;
      }
      auto found = directory_listings_.find(std::get<int64_t>(args[0]));
      if (found == directory_listings_.end()) {
        pushStack((int64_t)-1);
        return;
      }
      pushStack((int64_t)found->second.entries.size());
      return;
    }
    if (fn_name == "dir.listing_name" ||
        fn_name == "dir.listing_is_directory") {
      const bool wants_name = fn_name == "dir.listing_name";
      if (args.size() != 2 || !std::holds_alternative<int64_t>(args[0]) ||
          !std::holds_alternative<int64_t>(args[1])) {
        if (wants_name) pushStack(std::string(""));
        else pushStack((int64_t)0);
        return;
      }
      auto found = directory_listings_.find(std::get<int64_t>(args[0]));
      const int64_t index = std::get<int64_t>(args[1]);
      if (found == directory_listings_.end() || index < 0 ||
          index >= (int64_t)found->second.entries.size()) {
        if (wants_name) pushStack(std::string(""));
        else pushStack((int64_t)0);
        return;
      }
      const auto &row = found->second.entries[(size_t)index];
      if (wants_name) pushStack(row.name);
      else pushStack((int64_t)(row.is_directory ? 1 : 0));
      return;
    }
    if (fn_name == "dir.close_listing") {
      if (args.size() != 1 || !std::holds_alternative<int64_t>(args[0])) {
        pushStack((int64_t)0);
        return;
      }
      pushStack((int64_t)(directory_listings_.erase(
                              std::get<int64_t>(args[0])) > 0
                              ? 1
                              : 0));
      return;
    }
    if (fn_name == "dir.list") {
      if (args.size() == 1) {
        std::string p = get_str(args[0]);
        ArrayValue arr;
        std::error_code ec;
        if (fs::exists(p, ec) && fs::is_directory(p, ec)) {
          for (const auto &entry : fs::directory_iterator(p, ec)) {
            StructValue sv;
            sv.type_name = "dir_entry";
            sv.string_fields()["name"] = entry.path().filename().string();
            sv.string_fields()["path"] = entry.path().string();
            sv.fields()["is_file"] = entry.is_regular_file() ? 1 : 0;
            sv.fields()["is_directory"] = entry.is_directory() ? 1 : 0;
            arr.elements.push_back(sv);
          }
        }
        pushStack(arr);
      } else {
        ArrayValue arr;
        pushStack(arr);
      }
      return;
    }

    // --- Additional Path Intrinsics ---
    //
    // Path-producing operations fold both separator spellings and emit '/'.
    // Root/drive semantics remain host-specific. Ordinary file APIs preserve
    // their input spelling, and path.ends_with stays an exact byte predicate.
    if (fn_name == "path.separator") {
      pushStack(std::string("/"));
      return;
    }
    if (fn_name == "path.normalize") {
      if (args.size() == 1 &&
          std::holds_alternative<std::string>(args[0])) {
        pushStack(portable_path(std::get<std::string>(args[0]))
                      .lexically_normal()
                      .generic_string());
      } else {
        pushStack(std::string(""));
      }
      return;
    }
    if (fn_name == "path.relative") {
      if (args.size() == 2 &&
          std::holds_alternative<std::string>(args[0]) &&
          std::holds_alternative<std::string>(args[1])) {
        pushStack(portable_path(std::get<std::string>(args[1]))
                      .lexically_relative(portable_path(std::get<std::string>(args[0])))
                      .generic_string());
      } else {
        pushStack(std::string(""));
      }
      return;
    }
    if (fn_name == "path.ends_with") {
      if (args.size() == 2 &&
          std::holds_alternative<std::string>(args[0]) &&
          std::holds_alternative<std::string>(args[1])) {
        const std::string &path = std::get<std::string>(args[0]);
        const std::string &suffix = std::get<std::string>(args[1]);
        const bool matches = suffix.size() <= path.size() &&
                             path.compare(path.size() - suffix.size(),
                                          suffix.size(), suffix) == 0;
        pushStack(int64_t(matches ? 1 : 0));
      } else {
        pushStack(int64_t(0));
      }
      return;
    }
    if (fn_name == "path.with_extension") {
      if (args.size() == 2 &&
          std::holds_alternative<std::string>(args[0]) &&
          std::holds_alternative<std::string>(args[1])) {
        fs::path path = portable_path(std::get<std::string>(args[0]));
        path.replace_extension(portable_path(std::get<std::string>(args[1])));
        pushStack(path.generic_string());
      } else {
        pushStack(std::string(""));
      }
      return;
    }

    // --- Additional Dir Intrinsics ---
    if (fn_name == "dir.create_all") {
      // Declared Result<bool, text> (ordinary_io contract, Output::result):
      // the payload must be an EnumValue, not a raw integer.  Pushing a bare
      // int64 here left IS_VARIANT matching no variant when a caller asked
      // .is_error, which fell through to the compiler-generated nonvoid
      // return trap — the "non-void function reached compiler-generated
      // fallthrough" runtime error.  Ok carries 1 when the directory is
      // present afterwards (it may have been there already; "present" is the
      // question a caller is asking); Error carries why it is not.
      auto reply = [&](bool ok, bool present, const std::string &error) {
        EnumValue result;
        result.variant_name = ok ? "Result::Ok" : "Result::Error";
        if (ok) result.payloads.push_back(static_cast<int64_t>(present ? 1 : 0));
        else result.payloads.push_back(error);
        pushStack(result);
      };
      if (args.size() != 1 || !std::holds_alternative<std::string>(args[0])) {
        reply(false, false, "dir.create_all: expected a text path");
        return;
      }
      const std::string &path = std::get<std::string>(args[0]);
      std::error_code ec;
      const bool created = fs::create_directories(path, ec);
      if (ec) {
        reply(false, false, "dir.create_all: " + ec.message());
        return;
      }
      // create_directories returns false when the directory already existed,
      // which is still success for the caller's question.
      reply(true, created || fs::is_directory(path, ec), ec ? "" : "");
      return;
    }
    if (fn_name == "dir.delete_all") {
      if (args.size() == 1) {
        std::error_code ec;
        pushStack((int64_t)fs::remove_all(get_str(args[0]), ec));
      } else
        pushStack((int64_t)0);
      return;
    }
    if (fn_name == "dir.move") {
      if (args.size() == 2) {
        std::error_code ec;
        fs::rename(get_str(args[0]), get_str(args[1]), ec);
        pushStack((int64_t)(ec ? 0 : 1));
      } else
        pushStack((int64_t)0);
      return;
    }
    if (fn_name == "dir.current") {
      std::error_code ec;
      pushStack(fs::current_path(ec).string());
      return;
    }
    if (fn_name == "dir.set_current") {
      if (args.size() == 1) {
        std::error_code ec;
        fs::current_path(get_str(args[0]), ec);
        pushStack((int64_t)(ec ? 0 : 1));
      } else
        pushStack((int64_t)0);
      return;
    }
    if (fn_name == "dir.home") {
#ifdef _WIN32
      const char *home = std::getenv("USERPROFILE");
#else
      const char *home = std::getenv("HOME");
#endif
      pushStack(std::string(home ? home : ""));
      return;
    }
    if (fn_name == "dir.temp") {
      std::error_code ec;
      pushStack(fs::temp_directory_path(ec).string());
      return;
    }

    // --- File Intrinsics ---
    auto file_byte_span = [&](int64_t pointer, int64_t length)
        -> std::optional<std::pair<char *, std::size_t>> {
      if (length < 0 ||
          static_cast<std::uint64_t>(length) > max_intrinsic_file_bytes) {
        return std::nullopt;
      }

      for (auto &[base, block] : heap_) {
        if (!is_byte_heap_type(block.type_name))
          continue;
        if (pointer < base)
          continue;
        const auto offset = static_cast<std::uint64_t>(pointer) -
                            static_cast<std::uint64_t>(base);
        const auto block_size =
            static_cast<std::uint64_t>(block.byte_data.size());
        const bool points_into_block = offset < block_size;
        const bool points_to_empty_end = length == 0 && offset == block_size;
        if (!points_into_block && !points_to_empty_end)
          continue;

        const auto byte_offset = static_cast<std::size_t>(offset);
        const auto requested = static_cast<std::size_t>(length);
        if (byte_offset > block.byte_data.size() ||
            requested > block.byte_data.size() - byte_offset) {
          return std::nullopt;
        }
        char *data = block.byte_data.empty()
                         ? nullptr
                         : block.byte_data.data() + byte_offset;
        return std::make_pair(data, requested);
      }
      return std::nullopt;
    };

    if (fn_name == "file.handle_open") {
      if (args.size() != 2 ||
          !std::holds_alternative<std::string>(args[0]) ||
          !std::holds_alternative<int64_t>(args[1])) {
        pushStack(int64_t(-1));
        return;
      }

      const std::string &path = std::get<std::string>(args[0]);
      const int64_t mode = std::get<int64_t>(args[1]);
      auto stream = std::make_unique<std::fstream>();
      bool readable = false;
      bool writable = false;
      std::ios::openmode open_mode = std::ios::binary;
      switch (mode) {
      case 0: // read an existing file
        readable = true;
        open_mode |= std::ios::in;
        break;
      case 1: // create/truncate for writing
        writable = true;
        open_mode |= std::ios::out | std::ios::trunc;
        break;
      case 2: // create/append for writing
        writable = true;
        open_mode |= std::ios::out | std::ios::app;
        break;
      case 3: // read/write, creating the file when absent
        readable = true;
        writable = true;
        open_mode |= std::ios::in | std::ios::out;
        break;
      default:
        pushStack(int64_t(-1));
        return;
      }

      stream->open(path, open_mode);
      if (!*stream && mode == 3) {
        // std::fstream(in|out) does not create a missing file. Create it
        // without truncating an existing file, then retry the requested mode.
        stream->clear();
        std::ofstream create(path, std::ios::binary | std::ios::app);
        if (create) {
          create.close();
          stream->open(path, open_mode);
        }
      }
      if (!*stream) {
        pushStack(int64_t(-1));
        return;
      }

      if (next_file_handle_ <= 0 || next_file_handle_ >= next_ptr_) {
        pushStack(int64_t(-1));
        return;
      }
      const int64_t handle = next_file_handle_++;
      FileHandle owned;
      owned.stream = std::move(stream);
      owned.readable = readable;
      owned.writable = writable;
      file_handles_.emplace(handle, std::move(owned));
      pushStack(handle);
      return;
    }
    if (fn_name == "file.handle_read") {
      if (args.size() != 3 || !std::holds_alternative<int64_t>(args[0]) ||
          !std::holds_alternative<int64_t>(args[1]) ||
          !std::holds_alternative<int64_t>(args[2])) {
        pushStack(int64_t(-1));
        return;
      }

      const int64_t handle = std::get<int64_t>(args[0]);
      const int64_t pointer = std::get<int64_t>(args[1]);
      const int64_t length = std::get<int64_t>(args[2]);
      auto file = file_handles_.find(handle);
      const auto span = file_byte_span(pointer, length);
      if (file == file_handles_.end() || !file->second.readable || !span) {
        pushStack(int64_t(-1));
        return;
      }
      if (span->second == 0) {
        pushStack(int64_t(0));
        return;
      }

      std::fstream &stream = *file->second.stream;
      stream.read(span->first, static_cast<std::streamsize>(span->second));
      const std::streamsize count = stream.gcount();
      if (stream.bad() || (!stream && !stream.eof())) {
        pushStack(int64_t(-1));
      } else {
        pushStack(static_cast<int64_t>(count));
      }
      return;
    }
    if (fn_name == "file.handle_write") {
      if (args.size() != 3 || !std::holds_alternative<int64_t>(args[0]) ||
          !std::holds_alternative<int64_t>(args[1]) ||
          !std::holds_alternative<int64_t>(args[2])) {
        pushStack(int64_t(-1));
        return;
      }

      const int64_t handle = std::get<int64_t>(args[0]);
      const int64_t pointer = std::get<int64_t>(args[1]);
      const int64_t length = std::get<int64_t>(args[2]);
      auto file = file_handles_.find(handle);
      const auto span = file_byte_span(pointer, length);
      if (file == file_handles_.end() || !file->second.writable || !span) {
        pushStack(int64_t(-1));
        return;
      }
      if (span->second == 0) {
        pushStack(int64_t(0));
        return;
      }

      std::fstream &stream = *file->second.stream;
      stream.write(span->first, static_cast<std::streamsize>(span->second));
      if (!stream) {
        pushStack(int64_t(-1));
      } else {
        pushStack(static_cast<int64_t>(span->second));
      }
      return;
    }
    if (fn_name == "file.handle_flush") {
      if (args.size() != 1 || !std::holds_alternative<int64_t>(args[0])) {
        pushStack(int64_t(-1));
        return;
      }
      auto file = file_handles_.find(std::get<int64_t>(args[0]));
      if (file == file_handles_.end() || !file->second.writable) {
        pushStack(int64_t(-1));
        return;
      }
      file->second.stream->flush();
      pushStack(*file->second.stream ? int64_t(0) : int64_t(-1));
      return;
    }
    if (fn_name == "file.handle_close") {
      if (args.size() != 1 || !std::holds_alternative<int64_t>(args[0])) {
        pushStack(int64_t(-1));
        return;
      }
      auto file = file_handles_.find(std::get<int64_t>(args[0]));
      if (file == file_handles_.end()) {
        pushStack(int64_t(-1));
        return;
      }
      // EOF is a normal read condition and leaves failbit set. Clear logical
      // I/O state before close so it cannot be mistaken for a close failure.
      file->second.stream->clear();
      file->second.stream->close();
      const bool closed_cleanly = !file->second.stream->fail();
      file_handles_.erase(file);
      pushStack(closed_cleanly ? int64_t(0) : int64_t(-1));
      return;
    }
    if (fn_name == "file.handle_seek") {
      if (args.size() != 3 || !std::holds_alternative<int64_t>(args[0]) ||
          !std::holds_alternative<int64_t>(args[1]) ||
          !std::holds_alternative<int64_t>(args[2])) {
        pushStack(int64_t(-1));
        return;
      }

      auto file = file_handles_.find(std::get<int64_t>(args[0]));
      const int64_t offset = std::get<int64_t>(args[1]);
      const int64_t origin = std::get<int64_t>(args[2]);
      if (file == file_handles_.end() || origin < 0 || origin > 2) {
        pushStack(int64_t(-1));
        return;
      }

      std::fstream &stream = *file->second.stream;
      auto tell = [&]() -> std::streampos {
        std::streampos position = std::streampos(-1);
        if (file->second.readable)
          position = stream.tellg();
        if (position == std::streampos(-1) && file->second.writable)
          position = stream.tellp();
        return position;
      };
      auto seek_absolute = [&](int64_t position) -> bool {
        stream.clear();
        if (file->second.readable)
          stream.seekg(static_cast<std::streamoff>(position), std::ios::beg);
        if (file->second.writable)
          stream.seekp(static_cast<std::streamoff>(position), std::ios::beg);
        return static_cast<bool>(stream);
      };

      stream.clear();
      const std::streampos saved_position = tell();
      int64_t base = 0;
      if (origin == 1) {
        if (saved_position == std::streampos(-1)) {
          pushStack(int64_t(-1));
          return;
        }
        base = static_cast<int64_t>(
            static_cast<std::streamoff>(saved_position));
      } else if (origin == 2) {
        stream.clear();
        if (file->second.readable)
          stream.seekg(0, std::ios::end);
        else
          stream.seekp(0, std::ios::end);
        const std::streampos end_position = tell();
        if (end_position == std::streampos(-1)) {
          pushStack(int64_t(-1));
          return;
        }
        base = static_cast<int64_t>(static_cast<std::streamoff>(end_position));
        if (saved_position != std::streampos(-1) &&
            !seek_absolute(static_cast<int64_t>(
                static_cast<std::streamoff>(saved_position)))) {
          pushStack(int64_t(-1));
          return;
        }
      }

      if ((offset > 0 && base > std::numeric_limits<int64_t>::max() - offset) ||
          (offset < 0 &&
           (offset == std::numeric_limits<int64_t>::min() || base < -offset))) {
        pushStack(int64_t(-1));
        return;
      }
      const int64_t target = base + offset;
      if (target < 0 || !seek_absolute(target)) {
        pushStack(int64_t(-1));
        return;
      }
      pushStack(target);
      return;
    }

    // file.modified_at(path) -> Result<i64, text>, in milliseconds since the
    // epoch.
    //
    // There was a size and no time, which left two ordinary jobs unreachable.
    // A cache cannot tell whether what it holds is still current without
    // re-reading the file, which defeats the cache; and an HTTP server cannot
    // send Last-Modified or answer If-Modified-Since, so every client fetches
    // every unchanged file in full, forever.
    //
    // Milliseconds rather than the host's native resolution: a filesystem
    // timestamp is not reliably finer than that across platforms, and a
    // caller comparing two of them should not be comparing precision it does
    // not have.
    if (fn_name == "file.modified_at") {
      auto push_ok_number = [&](std::int64_t number) {
        EnumValue ok; ok.variant_name = "Result::Ok"; ok.payloads.push_back(number);
        pushStack(ok);
      };
      auto push_error = [&](const std::string &message) {
        EnumValue bad; bad.variant_name = "Result::Error"; bad.payloads.push_back(message);
        pushStack(bad);
      };
      if (args.size() != 1 || !std::holds_alternative<std::string>(args[0])) {
        push_error("file.modified_at: expected one text path");
        return;
      }
      const std::string &path = std::get<std::string>(args[0]);
      const auto written = file_time_support::modified_at(path);
      if (!written) {
        // The path and the reason are both left out: a caller that needs to
        // tell "absent" from "unreadable" asks file.exists, and an error
        // carrying a path puts it into whatever log the caller keeps.
        push_error("file.modified_at: the file has no readable timestamp");
        return;
      }
      push_ok_number(*written);
      return;
    }

    if (fn_name == "file.exists") {
      if (args.size() == 1 &&
          std::holds_alternative<std::string>(args[0])) {
        std::error_code ec;
        const std::string &path = std::get<std::string>(args[0]);
        bool exists = fs::exists(path, ec) && fs::is_regular_file(path, ec);
        pushStack((int64_t)(exists ? 1 : 0));
      } else
        pushStack((int64_t)0);
      return;
    }
    if (fn_name == "file.same_regular_file") {
      const auto *left = args.size() == 2 ? std::get_if<std::string>(&args[0]) : nullptr;
      const auto *right = args.size() == 2 ? std::get_if<std::string>(&args[1]) : nullptr;
      bool same = false;
      if (left && right && detail::valid_file_path(*left) && detail::valid_file_path(*right)) {
        try {
          const auto lhs = fs::u8path(*left);
          const auto rhs = fs::u8path(*right);
          std::error_code error;
          same = fs::is_regular_file(lhs, error) && !error && fs::is_regular_file(rhs, error) && !error &&
                 fs::equivalent(lhs, rhs, error) && !error;
        } catch (...) {
          same = false;
        }
      }
      pushStack(static_cast<std::int64_t>(same));
      return;
    }
    if (fn_name == "file.is_executable") {
      bool executable = false;
#if defined(__linux__)
      if (args.size() == 1 && std::holds_alternative<std::string>(args[0])) {
        const auto &path = std::get<std::string>(args[0]);
        std::error_code ec;
        executable = detail::valid_file_path(path) && fs::is_regular_file(path, ec) &&
                     ::faccessat(AT_FDCWD, path.c_str(), X_OK, AT_EACCESS) == 0;
      }
#endif
      pushStack(static_cast<int64_t>(executable));
      return;
    }
    // file.read_text(path) -> result<text, text>
    if (fn_name == "file.read_text") {
      auto push_ok_str = [&](const std::string &s) {
        EnumValue ev; ev.variant_name = "Result::Ok"; ev.payloads.push_back(s); pushStack(ev);
      };
      auto push_err_str = [&](const std::string &s) {
        EnumValue ev; ev.variant_name = "Result::Error"; ev.payloads.push_back(s); pushStack(ev);
      };
      if (args.size() != 1 ||
          !std::holds_alternative<std::string>(args[0])) {
        push_err_str("file.read_text: expected one text path");
        return;
      }

      const std::string &path = std::get<std::string>(args[0]);
      std::ifstream input(path, std::ios::binary | std::ios::ate);
      if (!input) {
        push_err_str("File not found or unreadable: " + path);
        return;
      }
      const std::streampos end = input.tellg();
      if (end < 0 || static_cast<std::uint64_t>(end) >
                         max_intrinsic_file_bytes) {
        push_err_str("file.read_text: file exceeds the 512 MiB safety limit");
        return;
      }
      const auto byte_count = static_cast<std::size_t>(end);
      std::string contents(byte_count, '\0');
      input.seekg(0, std::ios::beg);
      if (byte_count != 0 &&
          !input.read(contents.data(),
                      static_cast<std::streamsize>(byte_count))) {
        push_err_str("file.read_text: short read from " + path);
        return;
      }
      push_ok_str(contents);
      return;
    }
    if (lib_name == "intrinsic" && fn_name == bgr24::name) {
      if (!bgr24::valid_call(instr.args))
        throw std::runtime_error(bgr24::invalid_call);
      const auto array = [&](std::size_t i, const char *element) -> HeapBlock & {
        const auto *handle = std::get_if<ArrayHandle>(&args[i]);
        const auto found = handle ? heap_.find(handle->address) : heap_.end();
        if (found == heap_.end() || !found->second.is_array() ||
            canonical_array_type(found->second.element_type) != element)
          throw std::runtime_error(fn_name + " requires " + bgr24::parameters[i]);
        return found->second;
      };
      const auto integer = [&](std::size_t i) {
        const auto *n = std::get_if<std::int64_t>(&args[i]);
        if (!n || *n < std::numeric_limits<std::int32_t>::min() ||
            *n > std::numeric_limits<std::int32_t>::max())
          throw std::runtime_error(fn_name + " requires signed i32 dimensions and offset");
        return *n;
      };
      const auto &source = array(0, "i32");
      auto &destination = array(4, "u8");
      const bool ok = bgr24::pack(source.array_size(), integer(1), integer(2), integer(3),
          destination.array_size(), integer(5),
          [&](std::size_t i) { return std::get<std::int64_t>(source.data[i]); },
          [&](std::size_t i, std::uint8_t b) { destination.array_set(i, std::int64_t{b}); });
      pushStack(std::int64_t{ok});
      return;
    }
    if (fn_name == "image.qr_png_available" && lib_name == "intrinsic") {
      if (!args.empty()) throw std::runtime_error("image.qr_png_available takes no arguments");
      pushStack(std::int64_t(detail::qr_png_available()));
      return;
    }
    if (fn_name == "image.encode_qr_png" && lib_name == "intrinsic") {
      auto finish = [&](bool ok, EnumPayload payload) {
        EnumValue result;
        result.variant_name = ok ? "Result::Ok" : "Result::Error";
        result.payloads.push_back(std::move(payload));
        pushStack(std::move(result));
      };
      if (args.size() != 5 || !std::holds_alternative<std::string>(args[0]) ||
          !std::holds_alternative<std::int64_t>(args[1]) || !std::holds_alternative<std::int64_t>(args[2]) ||
          !std::holds_alternative<std::int64_t>(args[3]) || !std::holds_alternative<std::int64_t>(args[4])) {
        finish(false, std::string("invalid QR PNG encoding arguments"));
        return;
      }
      detail::QrPngResult encoded;
      try {
        encoded = detail::encode_qr_png(std::get<std::string>(args[0]), std::get<std::int64_t>(args[1]),
            std::get<std::int64_t>(args[2]), std::get<std::int64_t>(args[3]), std::get<std::int64_t>(args[4]));
      } catch (...) {
        finish(false, std::string("could not allocate QR PNG encoding"));
        return;
      }
      if (!encoded.error.empty()) {
        finish(false, std::move(encoded.error));
        return;
      }
      const auto extent = (std::max<std::size_t>(encoded.bytes.size(), 1U) + 7U) & ~std::size_t(7U);
      if (next_ptr_ < 0 || extent > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max() - next_ptr_)) {
        finish(false, std::string("could not allocate QR PNG output"));
        return;
      }
      HeapBlock block;
      block.type_name = "bytes";
      block.element_type = "u8";
      block.element_count = encoded.bytes.size();
      block.byte_data.assign(encoded.bytes.begin(), encoded.bytes.end());
      const auto address = next_ptr_;
      next_ptr_ += static_cast<std::int64_t>(extent);
      storeHeapBlock(address, std::move(block));
      finish(true, ArrayHandle{address});
      return;
    }

    // file.read_bytes(path) -> result<array<u8>, text>
    if (fn_name == "file.read_bytes") {
      auto push_error = [&](const std::string &message) {
        EnumValue result;
        result.variant_name = "Result::Error";
        result.payloads.push_back(message);
        pushStack(result);
      };
      if (args.size() != 1 || !std::holds_alternative<std::string>(args[0])) {
        push_error("file.read_bytes: expected one text path");
        return;
      }

      const std::string path = std::get<std::string>(args[0]);
      std::ifstream input(path, std::ios::binary | std::ios::ate);
      if (!input) {
        push_error("File not found: " + path);
        return;
      }
      const std::streampos end = input.tellg();
      if (end < 0 || static_cast<std::uint64_t>(end) > max_intrinsic_file_bytes) {
        push_error("file.read_bytes: file exceeds the 512 MiB safety limit");
        return;
      }
      const auto byte_count = static_cast<std::size_t>(end);
      input.seekg(0, std::ios::beg);

      HeapBlock block;
      block.type_name = "bytes";
      block.element_type = "u8";
      block.element_count = byte_count;
      block.byte_data.resize(byte_count);
      if (byte_count != 0 &&
          !input.read(block.byte_data.data(),
                      static_cast<std::streamsize>(byte_count))) {
        push_error("file.read_bytes: short read from " + path);
        return;
      }

      const int64_t handle = next_ptr_;
      const std::size_t storage_bytes = std::max<std::size_t>(byte_count, 1U);
      next_ptr_ += static_cast<int64_t>((storage_bytes + 7U) & ~std::size_t(7U));
      storeHeapBlock(handle, std::move(block));

      EnumValue result;
      result.variant_name = "Result::Ok";
      result.payloads.push_back(ArrayHandle{handle});
      pushStack(result);
      return;
    }
    const auto bounded_file_bytes = [&](ArrayHandle array, std::uint64_t maximum,
                                         std::vector<char> &converted) -> const std::vector<char> * {
      const auto found = heap_.find(array.address);
      if (found == heap_.end()) return nullptr;
      const auto &block = found->second;
      if (is_byte_heap_type(block.type_name))
        return block.byte_data.size() <= maximum ? &block.byte_data : nullptr;
      if (block.type_name != "array" || canonical_array_scalar(block.element_type) != "u8" ||
          block.data.size() > maximum) return nullptr;
      converted.reserve(block.data.size());
      for (const auto &value : block.data) {
        const auto *octet = std::get_if<std::int64_t>(&value);
        if (!octet || *octet < 0 || *octet > 255) return nullptr;
        converted.push_back(static_cast<char>(static_cast<unsigned char>(*octet)));
      }
      return &converted;
    };

    if (fn_name == "bytes.xor_repeating") {
      EnumValue reply;
      reply.variant_name = "Result::Error";
      const auto error = [&](const char *message) {
        reply.payloads.emplace_back(fn_name + ": " + message);
        pushStack(std::move(reply));
      };
      const auto byte_count = [&](const Value &value) -> std::optional<std::size_t> {
        const auto *handle = std::get_if<ArrayHandle>(&value);
        const auto found = handle ? heap_.find(handle->address) : heap_.end();
        if (found == heap_.end()) return std::nullopt;
        const auto &block = found->second;
        if (is_byte_heap_type(block.type_name)) return block.byte_data.size();
        if (block.type_name == "array" && canonical_array_scalar(block.element_type) == "u8")
          return block.data.size();
        return std::nullopt;
      };
      const auto data_size = byte_count(args[0]);
      const auto key_size = byte_count(args[1]);
      const auto prefix_size = byte_count(args[2]);
      if (!data_size || !key_size || !prefix_size) {
        error("expected three byte arrays");
        return;
      }
      if (const char *invalid = byte_xor::invalid_sizes(*data_size, *key_size, *prefix_size)) {
        error(invalid);
        return;
      }
      try {
        std::vector<char> data_conversion, key_conversion, prefix_conversion;
        const auto *data = bounded_file_bytes(std::get<ArrayHandle>(args[0]),
                                             *data_size, data_conversion);
        const auto *key = bounded_file_bytes(std::get<ArrayHandle>(args[1]),
                                            *key_size, key_conversion);
        const auto *prefix = bounded_file_bytes(std::get<ArrayHandle>(args[2]),
                                               *prefix_size, prefix_conversion);
        if (!data || !key || !prefix) {
          error("expected three byte arrays");
          return;
        }

        HeapBlock block;
        block.type_name = "bytes";
        block.element_type = "u8";
        block.element_count = *prefix_size + *data_size;
        const auto storage = std::max<std::size_t>(block.element_count, 1U);
        const auto stride = (storage + 7U) & ~std::size_t(7U);
        if (next_ptr_ < 0 || stride > static_cast<std::uint64_t>(INT64_MAX - next_ptr_)) {
          error("virtual address space exhausted");
          return;
        }
        block.byte_data.resize(block.element_count);
        byte_xor::apply(block.byte_data.data(), data->data(), *data_size,
                        key->data(), *key_size, prefix->data(), *prefix_size);
        const auto handle = next_ptr_;
        next_ptr_ += static_cast<std::int64_t>(stride);
        storeHeapBlock(handle, std::move(block));
        reply.payloads.emplace_back(ArrayHandle{handle});
        reply.variant_name = "Result::Ok";
      } catch (const std::bad_alloc &) {
        reply.payloads.clear();
        error("allocation failed");
        return;
      }
      pushStack(std::move(reply));
      return;
    }

    if (fn_name == "security.verify_ed25519") {
      EnumValue reply;
      reply.variant_name = "Result::Error";
#ifdef NIL_ENABLE_OPENSSL_TLS
      try {
        constexpr std::size_t key_size = 32;
        constexpr std::size_t signature_size = 64;
        constexpr std::size_t message_limit = 16u * 1024u * 1024u;
        const auto *key_arg = args.size() == 3 ? std::get_if<ArrayHandle>(&args[0]) : nullptr;
        const auto *message_arg = key_arg ? std::get_if<ArrayHandle>(&args[1]) : nullptr;
        const auto *signature_arg = key_arg ? std::get_if<ArrayHandle>(&args[2]) : nullptr;
        std::vector<char> converted_key, converted_message, converted_signature;
        const auto *key = key_arg ? bounded_file_bytes(*key_arg, key_size, converted_key) : nullptr;
        const auto *message = message_arg ? bounded_file_bytes(*message_arg, message_limit, converted_message) : nullptr;
        const auto *signature = signature_arg ? bounded_file_bytes(*signature_arg, signature_size, converted_signature) : nullptr;
        if (!key || !message || !signature || key->size() != key_size || signature->size() != signature_size) {
          reply.payloads.emplace_back("Ed25519 requires a 32-byte public key, a message up to 16 MiB, and a 64-byte signature");
        } else {
          const std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> public_key(
              EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, nullptr,
                                          reinterpret_cast<const unsigned char *>(key->data()), key->size()),
              EVP_PKEY_free);
          const std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(EVP_MD_CTX_new(), EVP_MD_CTX_free);
          if (!public_key || !context ||
              EVP_DigestVerifyInit(context.get(), nullptr, nullptr, nullptr, public_key.get()) != 1) {
            reply.payloads.emplace_back("Ed25519 verification is unavailable");
          } else {
            const unsigned char empty = 0;
            const auto *material = message->empty() ? &empty : reinterpret_cast<const unsigned char *>(message->data());
            const int verified = EVP_DigestVerify(context.get(),
                reinterpret_cast<const unsigned char *>(signature->data()), signature->size(), material, message->size());
            if (verified < 0) {
              reply.payloads.emplace_back("Ed25519 verification failed");
            } else {
              reply.variant_name = "Result::Ok";
              reply.payloads.emplace_back(std::int64_t(verified == 1));
            }
          }
        }
      } catch (const std::bad_alloc &) {
        reply.payloads.emplace_back("Ed25519 verification allocation failed");
      }
#else
      reply.payloads.emplace_back("Ed25519 verification is unavailable");
#endif
      pushStack(std::move(reply));
      return;
    }

    if (fn_name == "zlib.available") {
      if (!args.empty()) throw std::runtime_error("zlib.available: expected no arguments");
#ifdef NIL_ENABLE_ZLIB
      pushStack(std::int64_t{1});
#else
      pushStack(std::int64_t{0});
#endif
      return;
    }
    if (fn_name == "zlib.compress" || fn_name == "zlib.decompress") {
      EnumValue reply;
      reply.variant_name = "Result::Error";
#ifdef NIL_ENABLE_ZLIB
      try {
        constexpr std::uint64_t ceiling = 64ULL * 1024 * 1024;
        const auto *source = args.size() == 2 ? std::get_if<ArrayHandle>(&args[0]) : nullptr;
        const auto *limit = source ? std::get_if<std::int64_t>(&args[1]) : nullptr;
        std::vector<char> converted;
        const auto *bytes = source ? bounded_file_bytes(*source, ceiling, converted) : nullptr;
        if (!bytes || !limit || *limit < 0 || static_cast<std::uint64_t>(*limit) > ceiling)
          throw std::runtime_error("expected bytes and an output limit from 0 through 64 MiB");
        auto output = detail::bounded_zlib(*bytes, static_cast<std::size_t>(*limit), fn_name == "zlib.compress");
        HeapBlock block;
        block.type_name = "bytes";
        block.element_type = "u8";
        block.element_count = output.size();
        block.byte_data = std::move(output);
        const auto handle = next_ptr_;
        const auto size = std::max<std::size_t>(block.element_count, 1U);
        next_ptr_ += static_cast<std::int64_t>((size + 7U) & ~std::size_t(7U));
        storeHeapBlock(handle, std::move(block));
        reply.variant_name = "Result::Ok";
        reply.payloads.emplace_back(ArrayHandle{handle});
      } catch (const std::exception &error) {
        reply.variant_name = "Result::Error";
        reply.payloads.clear();
        reply.payloads.emplace_back(fn_name + ": " + error.what());
      }
#else
      reply.payloads.emplace_back(fn_name + ": zlib is unavailable in this interpreter");
#endif
      pushStack(std::move(reply));
      return;
    }

    if (staged_io) {
      if (stage_operation == "stream_seal") {
        detail::RootedStreamSeal sealed;
        const auto *token = std::get_if<std::int64_t>(&args[0]);
        if (!token) {
          sealed.error = "expected an i64 staged file token";
        } else {
          try {
            sealed = rooted_file_stages_.seal_stream(*token);
          } catch (...) {
            sealed.error = "staged file host operation failed";
          }
        }
        EnumValue reply;
        reply.variant_name = sealed.ok ? "Result::Ok" : "Result::Error";
        if (sealed.ok) {
          StructValue record;
          record.type_name = stream_seal_type;
          record.fields()["size_bytes"] = sealed.size_bytes;
          record.string_fields()["sha256"] = std::move(sealed.sha256);
          reply.payloads.push_back(std::move(record));
        } else {
          reply.payloads.push_back(fn_name + ": " + sealed.error);
        }
        pushStack(std::move(reply));
        return;
      }
      if (stage_operation == "owned_witness") {
        detail::RootedOwnedFileWitness measured;
        const auto *token = std::get_if<std::int64_t>(&args[0]);
        if (!token) {
          measured.error = "expected an i64 staged file token";
        } else {
          try {
            measured = rooted_file_stages_.owned_witness(*token);
          } catch (...) {
            measured.error = "rooted file witness failed";
          }
        }
        EnumValue reply;
        reply.variant_name = measured.ok ? "Result::Ok" : "Result::Error";
        if (measured.ok) {
          StructValue record;
          record.type_name = owned_witness_type;
          record.fields()["size_bytes"] = measured.size_bytes;
          record.string_fields()["revision"] = std::move(measured.revision);
          record.string_fields()["sha256"] = std::move(measured.sha256);
          reply.payloads.push_back(std::move(record));
        } else {
          reply.payloads.push_back(fn_name + ": " + measured.error);
        }
        pushStack(std::move(reply));
        return;
      }
      if (stage_operation == "check_read" || stage_operation == "check_read_text") {
        detail::RootedStageWindow result;
        const auto *token = std::get_if<std::int64_t>(&args[0]);
        const auto *offset = std::get_if<std::int64_t>(&args[1]);
        const auto *limit = std::get_if<std::int64_t>(&args[2]);
        if (!token || !offset || !limit) {
          result.error = "invalid published file read arguments";
        } else {
          try {
            result = rooted_file_stages_.read_check(*token, *offset, *limit);
          } catch (...) {
            result.error = "published file read failed";
          }
        }
        EnumValue reply;
        reply.variant_name = result.ok ? "Result::Ok" : "Result::Error";
        if (result.ok && stage_operation == "check_read_text") {
          reply.payloads.push_back(std::string(result.bytes.begin(), result.bytes.end()));
        } else if (result.ok) {
          HeapBlock block;
          block.type_name = "bytes";
          block.element_type = "u8";
          block.element_count = result.bytes.size();
          block.byte_data = std::move(result.bytes);
          const std::int64_t handle = next_ptr_;
          const std::size_t storage_bytes = std::max<std::size_t>(block.byte_data.size(), 1U);
          next_ptr_ += static_cast<std::int64_t>((storage_bytes + 7U) & ~std::size_t(7U));
          storeHeapBlock(handle, std::move(block));
          reply.payloads.push_back(ArrayHandle{handle});
        } else {
          reply.payloads.push_back(fn_name + ": " + result.error);
        }
        pushStack(std::move(reply));
        return;
      }
      const auto append_bytes = [&](std::int64_t token, std::int64_t offset) -> detail::RootedStageResult {
        const auto *array = std::get_if<ArrayHandle>(&args[2]);
        std::vector<char> converted;
        const auto *bytes = array ? bounded_file_bytes(*array, detail::maximum_rooted_stage_chunk, converted) : nullptr;
        if (!bytes) return {false, 0, "expected a staged file byte array of at most 1 MiB"};
        return rooted_file_stages_.append(token, offset, bytes->data(), bytes->size());
      };
      auto run_stage = [&]() -> detail::RootedStageResult {
        if (stage_operation == "reader_open" || stage_operation == "stream_open" || stage_operation == "removal_open" ||
            stage_operation == "owned_digest_open") {
          const auto *root = std::get_if<std::string>(&args[0]);
          const auto *identity = std::get_if<std::string>(&args[1]);
          const auto *relative = std::get_if<std::string>(&args[2]);
          const auto *limit = std::get_if<std::int64_t>(&args[3]);
          if (!root || !identity || !relative || !limit) return {false, 0, "invalid rooted file arguments"};
          if (stage_operation == "owned_digest_open")
            return rooted_file_stages_.open_owned_digest(*root, *identity, *relative, *limit);
          if (stage_operation == "removal_open")
            return rooted_file_stages_.open_removal(*root, *identity, *relative, *limit);
          return stage_operation == "reader_open"
              ? rooted_file_stages_.open_reader(*root, *identity, *relative, *limit)
              : rooted_file_stages_.open_stream(*root, *identity, *relative, *limit);
        }
        if (stage_operation == "open" || stage_operation == "check_open" || stage_operation == "artifact_check_open" ||
            stage_operation == "linked_check_open" || stage_operation == "anonymous_open") {
          const bool short_signature = stage_operation == "check_open" || stage_operation == "artifact_check_open" ||
              stage_operation == "anonymous_open";
          const auto *root = std::get_if<std::string>(&args[0]);
          const auto *identity = std::get_if<std::string>(&args[1]);
          const auto *relative = std::get_if<std::string>(&args[2]);
          const auto *count = std::get_if<std::int64_t>(&args[short_signature ? 3 : 4]);
          const auto *digest = std::get_if<std::string>(&args[short_signature ? 4 : 5]);
          if (!root || !identity || !relative || !count || !digest)
            return {false, 0, "invalid staged file arguments"};
          if (stage_operation == "check_open") return rooted_file_stages_.open_check(*root, *identity, *relative, *count, *digest);
          if (stage_operation == "artifact_check_open")
            return rooted_file_stages_.open_artifact_check(*root, *identity, *relative, *count, *digest);
          if (stage_operation == "anonymous_open")
            return rooted_file_stages_.open_anonymous(*root, *identity, *relative, *count, *digest);
          const auto *destination = std::get_if<std::string>(&args[3]);
          if (destination && stage_operation == "linked_check_open")
            return rooted_file_stages_.open_linked_check(*root, *identity, *relative, *destination, *count, *digest);
          if (destination) return rooted_file_stages_.open(*root, *identity, *relative, *destination, *count, *digest);
          return {false, 0, "invalid staged file arguments"};
        }
        const auto *token = std::get_if<std::int64_t>(&args[0]);
        if (!token) return {false, 0, "expected an i64 staged file token"};
        if (stage_operation == "size") return rooted_file_stages_.size(*token);
        if (stage_operation == "reset") return rooted_file_stages_.reset(*token);
        if (stage_operation == "publish") return rooted_file_stages_.publish(*token);
        if (stage_operation == "unlink_file") return rooted_file_stages_.unlink_file(*token);
        if (stage_operation == "check_finish") return rooted_file_stages_.finish_check(*token);
        if (stage_operation == "check_witness") return rooted_file_stages_.check_witness(*token);
        if (stage_operation == "publish_link") {
          const auto *relative = std::get_if<std::string>(&args[1]);
          if (!relative) return {false, 0, "invalid rooted symbolic link path"};
          return rooted_file_stages_.publish_link(*token, *relative);
        }
        const auto *argument = std::get_if<std::int64_t>(&args[1]);
        if (!argument) return {false, 0, "invalid staged file arguments"};
        if (stage_operation == "copy_check") {
          const auto *offset = std::get_if<std::int64_t>(&args[2]);
          const auto *limit = std::get_if<std::int64_t>(&args[3]);
          if (!offset || !limit) return {false, 0, "invalid staged file copy window"};
          return rooted_file_stages_.copy_check(*token, *argument, *offset, *limit);
        }
        if (stage_operation == "verify") return rooted_file_stages_.verify(*token, *argument);
        if (stage_operation == "append") return append_bytes(*token, *argument);
        if (stage_operation == "append_text") {
          const auto *bytes = std::get_if<std::string>(&args[2]);
          if (!bytes) return {false, 0, "expected binary text for the staged file"};
          return rooted_file_stages_.append(*token, *argument, bytes->data(), bytes->size());
        }
        if (*argument != 0 && *argument != 1) return {false, 0, "expected a staged file discard boolean"};
        return rooted_file_stages_.close(*token, *argument != 0);
      };
      detail::RootedStageResult result;
      try {
        result = run_stage();
      } catch (...) {
        result.error = "staged file host operation failed";
      }
      EnumValue reply;
      reply.variant_name = result.ok ? "Result::Ok" : "Result::Error";
      if (result.ok) reply.payloads.push_back(result.value);
      else reply.payloads.push_back(fn_name + ": " + result.error);
      pushStack(std::move(reply));
      return;
    }

    if (fn_name == "file.probe_verified_rooted_path" || fn_name == "file.stat_verified_rooted_path" ||
        fn_name == "file.stat_verified_rooted_character_device" || fn_name == "file.inspect_verified_rooted_read_write" ||
        fn_name == "file.inspect_rooted_directory" || fn_name == "file.inspect_verified_rooted_directory" ||
        fn_name == "file.list_rooted_directory" ||
        fn_name == "file.list_verified_rooted_directory" || fn_name == "file.discover_verified_rooted_files" ||
        fn_name == "file.search_verified_rooted_text" ||
        fn_name == "file.replace_rooted_snapshot" ||
        fn_name == "file.replace_verified_rooted_snapshot" || fn_name == "file.replace_versioned_rooted_snapshot" ||
        fn_name == "file.replace_versioned_owned_rooted_file" ||
        fn_name == "file.capture_rooted_missing_revision" || fn_name == "file.create_versioned_rooted_file" ||
        fn_name == "file.capture_owned_rooted_missing_revision" || fn_name == "file.create_versioned_owned_rooted_file" ||
        fn_name == "file.unlink_versioned_owned_rooted_file" ||
        fn_name == "file.create_verified_rooted_file" ||
        fn_name == "file.create_verified_rooted_tree" ||
        fn_name == "file.create_verified_rooted_private_directory" ||
        fn_name == "file.create_verified_rooted_entry" ||
        fn_name == "file.rename_verified_rooted_entry" ||
        fn_name == "file.remove_verified_rooted_entry" || fn_name == "file.remove_owned_rooted_directory" ||
        fn_name == "file.remove_owned_rooted_directory_resumable") {
      auto finish = [&](bool ok, EnumPayload value) {
        EnumValue reply;
        reply.variant_name = ok ? "Result::Ok" : "Result::Error";
        reply.payloads.push_back(std::move(value));
        pushStack(std::move(reply));
      };
      auto invalid = [&]() { finish(false, fn_name + ": invalid arguments"); };
      auto text_at = [&](std::size_t index) -> const std::string * {
        return index < args.size() ? std::get_if<std::string>(&args[index]) : nullptr;
      };
      auto number_at = [&](std::size_t index) -> const std::int64_t * {
        return index < args.size() ? std::get_if<std::int64_t>(&args[index]) : nullptr;
      };
      auto names_at = [&](std::size_t position, std::vector<std::string> &names) {
        if (position >= args.size()) return false;
        const auto *handle = std::get_if<ArrayHandle>(&args[position]);
        if (!handle) return false;
        const auto found = heap_.find(handle->address);
        if (found == heap_.end() || found->second.type_name != "array" ||
            (found->second.element_count != 0 && found->second.element_type != "text") ||
            found->second.data.size() != found->second.element_count ||
            found->second.element_count > detail::rooted_glob_option_limit) return false;
        names.reserve(found->second.element_count);
        for (const auto &value : found->second.data) {
          const auto *name = std::get_if<std::string>(&value);
          if (!name || name->size() > detail::rooted_glob_name_limit) return false;
          names.push_back(*name);
        }
        return true;
      };
      auto entry_value = [](detail::RootedDirectoryEntry item) {
        StructValue entry;
        entry.type_name = "nil::std::io::RootedDirectoryEntry";
        entry.string_fields()["name"] = std::move(item.name);
        entry.string_fields()["kind"] = std::move(item.kind);
        entry.fields()["size"] = item.size;
        entry.fields()["modified_ms"] = item.modified_ms;
        return entry;
      };
      auto finish_directory = [&](detail::RootedDirectory opened) {
        if (!opened.ok) {
          finish(false, std::move(opened.error));
          return;
        }
        StructValue directory;
        directory.type_name = "nil::std::io::RootedDirectory";
        directory.string_fields()["path"] = std::move(opened.path);
        directory.string_fields()["identity"] = std::move(opened.identity);
        finish(true, std::move(directory));
      };
      const auto *root = text_at(0);
      if (!root) {
        invalid();
        return;
      }
      try {
        if (fn_name == "file.unlink_versioned_owned_rooted_file") {
          const auto *identity = text_at(1);
          const auto *relative = text_at(2);
          const auto *digest = text_at(3);
          const auto *revision = text_at(4);
          const auto *limit = number_at(5);
          if (args.size() != 6 || !identity || !relative || !digest || !revision || !limit || *limit < 0) {
            invalid();
            return;
          }
          auto removed = detail::unlink_versioned_owned_rooted_file_utf8(*root, *identity, *relative, *digest,
                                                                        *revision, *limit);
          if (removed.error.empty()) finish(true, std::move(removed.revision));
          else finish(false, std::move(removed.error));
          return;
        }
        if (fn_name == "file.capture_rooted_missing_revision" || fn_name == "file.create_versioned_rooted_file" ||
            fn_name == "file.capture_owned_rooted_missing_revision" || fn_name == "file.create_versioned_owned_rooted_file") {
          const bool owned = fn_name == "file.capture_owned_rooted_missing_revision" ||
                             fn_name == "file.create_versioned_owned_rooted_file";
          const bool create = fn_name == "file.create_versioned_rooted_file" || fn_name == "file.create_versioned_owned_rooted_file";
          const auto *identity = text_at(1);
          const auto *relative = text_at(2);
          if (args.size() != (create ? 6 : 3) || !identity || identity->empty() || !relative) {
            invalid();
            return;
          }
          if (!create) {
            auto missing = owned ? detail::capture_owned_rooted_missing_revision_utf8(*root, *identity, *relative)
                                 : detail::capture_rooted_missing_revision_utf8(*root, *identity, *relative);
            if (missing.error.empty()) finish(true, std::move(missing.revision));
            else finish(false, std::move(missing.error));
            return;
          }
          const auto *revision = text_at(3);
          const auto *array = std::get_if<ArrayHandle>(&args[4]);
          const auto *limit = number_at(5);
          if (!revision || !array || !limit || *limit < 0 ||
              static_cast<std::uint64_t>(*limit) > detail::maximum_workspace_tree_content_bytes) {
            invalid();
            return;
          }
          std::vector<char> converted;
          const auto *bytes = bounded_file_bytes(*array, static_cast<std::uint64_t>(*limit), converted);
          if (!bytes) {
            invalid();
            return;
          }
          if (owned) {
            auto created = detail::create_versioned_owned_rooted_file_utf8(*root, *identity, *relative, *revision, *bytes, *limit);
            if (created.error.empty()) finish(true, std::move(created.revision));
            else finish(false, std::move(created.error));
          } else {
            auto created = detail::create_versioned_rooted_file_utf8(*root, *identity, *relative, *revision, *bytes, *limit);
            if (created.ok) finish(true, std::int64_t{1});
            else finish(false, std::move(created.error));
          }
          return;
        }
        if (fn_name == "file.probe_verified_rooted_path" || fn_name == "file.stat_verified_rooted_path") {
          const bool metadata = fn_name == "file.stat_verified_rooted_path";
          const auto *identity = text_at(1);
          const auto *relative = text_at(2);
          if (args.size() != 3 || !identity || identity->empty() || !relative) {
            invalid();
            return;
          }
          auto outcome = detail::probe_verified_rooted_path_utf8(*root, *identity, *relative, metadata);
          if (!outcome.ok) finish(false, std::move(outcome.error));
          else if (metadata) finish(true, entry_value(std::move(outcome.entry)));
          else finish(true, std::move(outcome.kind));
          return;
        }
        if (fn_name == "file.stat_verified_rooted_character_device") {
          const auto *identity = text_at(1);
          const auto *relative = text_at(2);
          if (args.size() != 3 || !identity || identity->empty() || !relative) {
            invalid();
            return;
          }
          auto result = detail::stat_verified_rooted_character_device_utf8(*root, *identity, *relative);
          if (result.error.empty()) finish(true, std::move(result.identifier));
          else finish(false, std::move(result.error));
          return;
        }
        if (fn_name == "file.inspect_verified_rooted_read_write") {
          const auto *identity = text_at(1);
          const auto *relative = text_at(2);
          if (args.size() != 3 || !identity || identity->empty() || !relative) {
            invalid();
            return;
          }
          auto access = detail::inspect_verified_rooted_read_write_utf8(*root, *identity, *relative);
          if (!access.error.empty()) {
            finish(false, std::move(access.error));
            return;
          }
          StructValue receipt;
          receipt.type_name = "nil::std::io::RootedEntryAccess";
          receipt.string_fields()["kind"] = std::move(access.kind);
          receipt.string_fields()["identity"] = std::move(access.identity);
          receipt.string_fields()["device"] = std::move(access.device);
          finish(true, std::move(receipt));
          return;
        }
        if (fn_name == "file.inspect_verified_rooted_directory") {
          const auto *identity = text_at(1);
          const auto *relative = text_at(2);
          if (args.size() != 3 || !identity || identity->empty() || !relative) {
            invalid();
            return;
          }
          finish_directory(detail::inspect_verified_rooted_directory_utf8(*root, *identity, *relative));
          return;
        }
        if (fn_name == "file.inspect_rooted_directory") {
          if (args.size() != 1) {
            invalid();
            return;
          }
          finish_directory(detail::inspect_rooted_directory_utf8(*root));
          return;
        }

        if (fn_name == "file.discover_verified_rooted_files") {
          const auto *identity = text_at(1);
          const auto *pattern = text_at(2);
          const auto *ignore_case = number_at(5);
          const auto *match_basename = number_at(6);
          const auto *maximum_matches = number_at(7);
          const auto *maximum_entries = number_at(8);
          if (args.size() != 9 || !identity || !pattern ||
              !ignore_case || (*ignore_case != 0 && *ignore_case != 1) ||
              !match_basename || (*match_basename != 0 && *match_basename != 1) ||
              !maximum_matches || *maximum_matches <= 0 || !maximum_entries || *maximum_entries <= 0) {
            invalid();
            return;
          }
          std::vector<std::string> excluded, hidden;
          if (!names_at(3, excluded) || !names_at(4, hidden)) {
            invalid();
            return;
          }
          auto discovered = detail::discover_verified_rooted_files_utf8(
              *root, *identity, *pattern, excluded, hidden, *ignore_case != 0, *match_basename != 0,
              *maximum_matches, *maximum_entries);
          if (!discovered.ok) {
            finish(false, std::move(discovered.error));
            return;
          }
          HeapBlock block;
          block.type_name = "array";
          block.element_type = "text";
          block.element_count = discovered.paths.size();
          block.data.reserve(discovered.paths.size());
          for (auto &path : discovered.paths) block.data.push_back(std::move(path));
          const auto extent = std::max<std::size_t>(discovered.paths.size(), 1U) * 8U;
          if (next_ptr_ < 0 || extent > static_cast<std::uint64_t>(
                    std::numeric_limits<std::int64_t>::max() - next_ptr_)) {
            finish(false, fn_name + ": could not allocate matched paths");
            return;
          }
          const auto address = next_ptr_;
          next_ptr_ += static_cast<std::int64_t>(extent);
          storeHeapBlock(address, std::move(block));
          StructValue result;
          result.type_name = "nil::std::io::RootedFileMatches";
          result.array_fields()["paths"] = ArrayHandle{address};
          result.fields()["truncated"] = std::int64_t(discovered.truncated);
          finish(true, std::move(result));
          return;
        }

        if (fn_name == "file.search_verified_rooted_text") {
          const auto *identity = text_at(1);
          const auto *relative = text_at(2);
          const auto *query = text_at(3);
          const auto *ignore_case = number_at(6);
          const auto *maximum_matches = number_at(7);
          const auto *maximum_entries = number_at(8);
          std::vector<std::string> excluded, hidden;
          if (args.size() != 9 || !identity || !relative || !query ||
              !ignore_case || (*ignore_case != 0 && *ignore_case != 1) ||
              !maximum_matches || *maximum_matches < 1 || !maximum_entries || *maximum_entries < 1 ||
              !names_at(4, excluded) || !names_at(5, hidden)) {
            invalid();
            return;
          }
          auto found = detail::search_verified_rooted_text_utf8(
              *root, *identity, *relative, *query, excluded, hidden,
              *ignore_case != 0, *maximum_matches, *maximum_entries);
          if (!found.ok) {
            finish(false, std::move(found.error));
            return;
          }

          HeapBlock block;
          block.type_name = "array";
          block.element_type = "nil::std::io::RootedTextMatch";
          block.element_count = found.matches.size();
          block.data.reserve(found.matches.size());
          for (auto &match : found.matches) {
            StructValue row;
            row.type_name = block.element_type;
            row.string_fields()["path"] = std::move(match.path);
            row.fields()["line"] = match.line;
            row.string_fields()["excerpt"] = std::move(match.excerpt);
            block.data.push_back(std::move(row));
          }
          const auto extent = std::max<std::size_t>(block.data.size(), 1U) * 8U;
          if (next_ptr_ < 0 || extent > static_cast<std::uint64_t>(
                    std::numeric_limits<std::int64_t>::max() - next_ptr_)) {
            finish(false, fn_name + ": could not allocate matching lines");
            return;
          }
          const auto address = next_ptr_;
          next_ptr_ += static_cast<std::int64_t>(extent);
          storeHeapBlock(address, std::move(block));
          StructValue result;
          result.type_name = "nil::std::io::RootedTextMatches";
          result.array_fields()["matches"] = ArrayHandle{address};
          result.fields()["truncated"] = std::int64_t(found.truncated);
          finish(true, std::move(result));
          return;
        }

        if (fn_name == "file.create_verified_rooted_private_directory") {
          const auto *identity = text_at(1);
          const auto *child = text_at(2);
          if (args.size() != 3 || !identity || !child) {
            invalid();
            return;
          }
          finish_directory(detail::create_verified_rooted_private_directory_utf8(*root, *identity, *child));
          return;
        }

        if (fn_name == "file.create_verified_rooted_tree") {
          const auto *identity = text_at(1);
          const auto *destination = text_at(2);
          const auto *array = args.size() == 4 ? std::get_if<ArrayHandle>(&args[3]) : nullptr;
          if (!identity || identity->empty() || !destination || !array) {
            invalid();
            return;
          }
          const auto stored = heap_.find(array->address);
          if (stored == heap_.end() || stored->second.type_name != "array") {
            invalid();
            return;
          }
          const auto &records = stored->second.data;
          if (records.size() > detail::maximum_workspace_tree_files ||
              destination->size() > detail::maximum_workspace_tree_path_bytes) {
            finish(false, fn_name + ": tree exceeds file count or path size limit");
            return;
          }
          std::vector<std::pair<std::string, std::string>> files;
          files.reserve(records.size());
          auto remaining_bytes = detail::maximum_workspace_tree_content_bytes;
          for (const auto &record : records) {
            const auto *item = std::get_if<StructValue>(&record);
            if (!item || item->type_name != "nil::std::io::WorkspaceTreeFile") {
              invalid();
              return;
            }
            const auto &fields = item->string_fields();
            const auto path = fields.find("path");
            const auto content = fields.find("content");
            if (path == fields.end() || content == fields.end()) {
              invalid();
              return;
            }
            if (path->second.size() > detail::maximum_workspace_tree_path_bytes ||
                content->second.size() > remaining_bytes) {
              finish(false, fn_name + ": tree exceeds path or content size limit");
              return;
            }
            remaining_bytes -= content->second.size();
            files.emplace_back(path->second, content->second);
          }
          finish_directory(detail::create_verified_rooted_tree_utf8(*root, *identity, *destination, files));
          return;
        }

        if (fn_name == "file.create_verified_rooted_entry" ||
            fn_name == "file.rename_verified_rooted_entry" ||
            fn_name == "file.remove_verified_rooted_entry" || fn_name == "file.remove_owned_rooted_directory" ||
            fn_name == "file.remove_owned_rooted_directory_resumable") {
          const auto *identity = text_at(1);
          const auto *relative = text_at(2);
          if (!identity || identity->empty() || !relative) {
            invalid();
            return;
          }
          if (fn_name == "file.remove_owned_rooted_directory_resumable") {
            const auto *expected = text_at(3);
            const auto *stage = text_at(4);
            const auto *stage_identity = text_at(5);
            if (args.size() != 6 || !expected || expected->empty() || !stage || !stage_identity || stage_identity->empty()) {
              invalid();
              return;
            }
            auto removed = detail::remove_owned_rooted_directory_resumable_utf8(
                *root, *identity, *relative, *expected, *stage, *stage_identity);
            if (removed.ok) finish(true, std::int64_t{1});
            else finish(false, std::move(removed.error));
            return;
          }
          if (fn_name == "file.remove_verified_rooted_entry" || fn_name == "file.remove_owned_rooted_directory") {
            const bool directory = fn_name == "file.remove_owned_rooted_directory";
            const auto *expected = directory ? text_at(3) : nullptr;
            if (args.size() != (directory ? 4 : 3) || (directory && (!expected || expected->empty()))) {
              invalid();
              return;
            }
            auto removed = directory ? detail::remove_owned_rooted_directory_utf8(*root, *identity, *relative, *expected) :
                                       detail::remove_verified_rooted_entry_utf8(*root, *identity, *relative);
            if (removed.ok) finish(true, std::int64_t{1});
            else finish(false, std::move(removed.error));
            return;
          }
          const auto *kind_or_destination = text_at(3);
          const auto *create_parents = number_at(4);
          if (args.size() != 5 || !kind_or_destination || !create_parents ||
              (*create_parents != 0 && *create_parents != 1)) {
            invalid();
            return;
          }
          auto changed = fn_name == "file.create_verified_rooted_entry"
              ? detail::create_verified_rooted_entry_utf8(
                    *root, *identity, *relative, *kind_or_destination, *create_parents != 0)
              : detail::rename_verified_rooted_entry_utf8(
                    *root, *identity, *relative, *kind_or_destination, *create_parents != 0);
          if (changed.ok) finish(true, entry_value(std::move(changed.entry)));
          else finish(false, std::move(changed.error));
          return;
        }

        const bool creating = fn_name == "file.create_verified_rooted_file";
        const bool owned_replacement = fn_name == "file.replace_versioned_owned_rooted_file";
        const bool versioned = fn_name == "file.replace_versioned_rooted_snapshot" || owned_replacement;
        const bool verified = creating || versioned || fn_name == "file.list_verified_rooted_directory" ||
                              fn_name == "file.replace_verified_rooted_snapshot";
        const bool listing = fn_name == "file.list_rooted_directory" ||
                             fn_name == "file.list_verified_rooted_directory";
        const std::size_t relative_at = verified ? 2 : 1;
        const auto *relative = text_at(relative_at);
        const std::string empty;
        const auto *identity = verified ? text_at(1) : &empty;
        const std::size_t limit_at = relative_at + (listing ? 1 : versioned ? 4 : 3);
        const auto *limit = creating ? nullptr : number_at(limit_at);
        const auto *create_parents = creating ? number_at(4) : nullptr;
        const auto count = creating ? std::size_t{5} : limit_at + 1;
        if (args.size() != count || !relative || !identity ||
            (verified && identity->empty()) ||
            (creating ? (!create_parents || (*create_parents != 0 && *create_parents != 1))
                      : (!limit || *limit < 0))) {
          invalid();
          return;
        }
        if (listing) {
          auto listed = detail::list_rooted_directory_utf8(*root, *relative, *limit, *identity);
          if (!listed.ok) {
            finish(false, std::move(listed.error));
            return;
          }
          constexpr const char *element_type = "nil::std::io::RootedDirectoryEntry";
          HeapBlock block;
          block.type_name = "array";
          block.element_type = element_type;
          block.element_count = listed.entries.size();
          block.data.reserve(listed.entries.size());
          for (auto &item : listed.entries) block.data.push_back(entry_value(std::move(item)));
          const auto extent = std::max<std::size_t>(listed.entries.size(), 1U) * 8U;
          if (next_ptr_ < 0 || extent > static_cast<std::uint64_t>(
                    std::numeric_limits<std::int64_t>::max() - next_ptr_)) {
            finish(false, fn_name + ": could not allocate the directory list");
            return;
          }
          const auto address = next_ptr_;
          next_ptr_ += static_cast<std::int64_t>(extent);
          storeHeapBlock(address, std::move(block));
          finish(true, ArrayHandle{address});
          return;
        }

        const auto *digest = creating ? nullptr : text_at(relative_at + 1);
        const auto *revision = versioned ? text_at(relative_at + 2) : &empty;
        const auto *array = std::get_if<ArrayHandle>(&args[relative_at + (creating ? 1 : versioned ? 3 : 2)]);
        const auto maximum = creating ? max_intrinsic_file_bytes : static_cast<std::uint64_t>(*limit);
        if ((!creating && !digest) || !revision || (versioned && revision->empty()) ||
            !array || maximum > max_intrinsic_file_bytes) {
          invalid();
          return;
        }
        std::vector<char> converted;
        const auto *bytes = bounded_file_bytes(*array, maximum, converted);
        if (!bytes) {
          invalid();
          return;
        }
        if (creating) {
          auto written = detail::create_verified_rooted_file_utf8(
              *root, *identity, *relative, *bytes, *create_parents != 0);
          if (written.ok) finish(true, std::int64_t{1});
          else finish(false, std::move(written.error));
          return;
        }
        auto written = detail::replace_rooted_snapshot_utf8(
            *root, *relative, *digest, *bytes, maximum, *identity, *revision, owned_replacement);
        if (!written.ok) finish(false, std::move(written.error));
        else finish(true, owned_replacement ? std::move(written.revision) : std::move(written.sha256));
      } catch (...) {
        finish(false, fn_name + ": host operation failed");
      }
      return;
    }

    // Return bytes, timestamp and content identity from one anchored read.
    if (fn_name == "file.read_rooted_snapshot" || fn_name == "file.read_verified_rooted_snapshot" || fn_name == "file.read_owned_rooted_snapshot" ||
        fn_name == "file.read_verified_rooted_snapshot_with_permissions" || fn_name == "file.read_versioned_rooted_snapshot") {
      const bool verified = fn_name != "file.read_rooted_snapshot";
      const bool versioned = fn_name == "file.read_versioned_rooted_snapshot";
      const bool include_permissions = fn_name == "file.read_verified_rooted_snapshot_with_permissions";
      const bool require_owner = fn_name == "file.read_owned_rooted_snapshot";
      const std::size_t relative_at = verified ? 2 : 1;
      const std::size_t limit_at = relative_at + 1;
      auto push_error = [&](const std::string &message) {
        EnumValue result;
        result.variant_name = "Result::Error";
        result.payloads.push_back(message);
        pushStack(result);
      };
      if (args.size() != limit_at + 1 || !std::holds_alternative<std::string>(args[0]) ||
          !std::holds_alternative<std::string>(args[1]) ||
          !std::holds_alternative<std::string>(args[relative_at]) ||
          !std::holds_alternative<std::int64_t>(args[limit_at])) {
        push_error(fn_name + ": invalid arguments");
        return;
      }
      const auto limit = std::get<std::int64_t>(args[limit_at]);
      if (limit < 0 || static_cast<std::uint64_t>(limit) > max_intrinsic_file_bytes) {
        push_error(fn_name + ": invalid arguments");
        return;
      }
      try {
        const auto &root = std::get<std::string>(args[0]);
        const auto &relative = std::get<std::string>(args[relative_at]);
        auto loaded = verified
            ? detail::read_verified_rooted_snapshot_utf8(root, std::get<std::string>(args[1]), relative, limit, versioned, require_owner)
            : detail::read_rooted_file_snapshot_utf8(root, relative, limit);
        if (!loaded.ok) {
          push_error(loaded.error);
          return;
        }
        nil::detail::sha256 hash;
        hash.update(loaded.bytes.data(), loaded.bytes.size());
        StructValue snapshot;
        snapshot.type_name = versioned ? "nil::std::io::VersionedFileSnapshot"
            : include_permissions ? "nil::std::io::FileSnapshotWithPermissions" : "nil::std::io::FileSnapshot";
        if (versioned)
          snapshot.string_fields()["revision"] = std::move(loaded.revision);
        snapshot.fields()["modified_ms"] = loaded.modified_ms;
        if (include_permissions)
          snapshot.fields()["permissions"] = loaded.permissions;
        snapshot.string_fields()["sha256"] = hash.finish();
        HeapBlock block;
        block.type_name = "bytes";
        block.element_type = "u8";
        block.element_count = loaded.bytes.size();
        block.byte_data = std::move(loaded.bytes);
        const std::int64_t handle = next_ptr_;
        const std::size_t storage_bytes =
            std::max<std::size_t>(block.byte_data.size(), 1U);
        next_ptr_ += static_cast<std::int64_t>(
            (storage_bytes + 7U) & ~std::size_t(7U));
        storeHeapBlock(handle, std::move(block));
        snapshot.array_fields()["content"] = ArrayHandle{handle};
        EnumValue result;
        result.variant_name = "Result::Ok";
        result.payloads.push_back(std::move(snapshot));
        pushStack(result);
      } catch (...) {
        push_error(fn_name + ": host operation failed");
      }
      return;
    }
    if (fn_name == "file.directory_names") {
      auto fail = [&](std::string message) {
        EnumValue result;
        result.variant_name = "Result::Error";
        result.payloads.emplace_back(std::move(message));
        pushStack(result);
      };
      const auto *path = args.size() == 2 ? std::get_if<std::string>(&args[0]) : nullptr;
      const auto *limit = args.size() == 2 ? std::get_if<std::int64_t>(&args[1]) : nullptr;
      if (!path || !limit || *limit < 0 || *limit > 100000) {
        fail("file.directory_names: expected a path and a maximum_entries between 0 and 100000");
        return;
      }
      auto listed = detail::directory_names_utf8(*path, static_cast<std::uint64_t>(*limit));
      if (!listed.ok) {
        fail(std::move(listed.error));
        return;
      }
      HeapBlock block;
      block.type_name = "array";
      block.element_type = "text";
      block.element_count = listed.names.size();
      block.data.reserve(block.element_count);
      for (auto &name : listed.names) block.data.emplace_back(std::move(name));
      const auto extent = std::max<std::size_t>(block.element_count, 1U) * 8U;
      if (next_ptr_ < 0 || extent > static_cast<std::uint64_t>(
              std::numeric_limits<std::int64_t>::max() - next_ptr_)) {
        fail("file.directory_names: result allocation is too large");
        return;
      }
      const auto handle = next_ptr_;
      next_ptr_ += static_cast<std::int64_t>(extent);
      storeHeapBlock(handle, std::move(block));
      EnumValue result;
      result.variant_name = "Result::Ok";
      result.payloads.emplace_back(ArrayHandle{handle});
      pushStack(result);
      if (memory_mode_ == MemoryMode::SAFE_GC && gc_critical_depth_ == 0 &&
          ++alloc_count_ >= gc_threshold_) gcCollect();
      return;
    }

    if (fn_name == "file.read_symbolic_link") {
      const auto *path = args.size() == 1 ? std::get_if<std::string>(&args[0]) : nullptr;
      detail::SymbolicLinkRead loaded = path
          ? detail::read_symbolic_link_utf8(*path)
          : detail::SymbolicLinkRead{false, {}, "file.read_symbolic_link: expected a text path"};
      EnumValue result;
      result.variant_name = loaded.ok ? "Result::Ok" : "Result::Error";
      result.payloads.emplace_back(loaded.ok ? std::move(loaded.target) : std::move(loaded.error));
      pushStack(std::move(result));
      return;
    }

    if (fn_name == "file.filesystem_space") {
      auto finish = [&](bool ok, EnumPayload payload) {
        EnumValue result;
        result.variant_name = ok ? "Result::Ok" : "Result::Error";
        result.payloads.push_back(std::move(payload));
        pushStack(std::move(result));
      };
      const auto *path = args.size() == 1 ? std::get_if<std::string>(&args[0]) : nullptr;
      if (!path) {
        finish(false, std::string("file.filesystem_space: expected one text path"));
        return;
      }
      try {
        auto space = detail::filesystem_space_utf8(*path);
        if (!space.ok) {
          finish(false, std::move(space.error));
          return;
        }
        StructValue record;
        record.type_name = "nil::std::io::FilesystemSpace";
        record.fields()["total_bytes"] = space.total_bytes;
        record.fields()["free_bytes"] = space.free_bytes;
        record.fields()["available_bytes"] = space.available_bytes;
        finish(true, std::move(record));
      } catch (...) {
        finish(false, std::string("file.filesystem_space: host operation failed"));
      }
      return;
    }

    // file.read_regular_bytes(path, maximum_bytes)
    //     -> result<array<u8>, text>
    if (fn_name == "file.read_regular_bytes" || fn_name == "file.read_regular_stream" ||
        fn_name == "file.read_verified_rooted_stream") {
      const bool rooted = fn_name == "file.read_verified_rooted_stream";
      const std::size_t limit_at = rooted ? 3 : 1;
      auto push_error = [&](const std::string &message) {
        EnumValue result;
        result.variant_name = "Result::Error";
        result.payloads.push_back(message);
        pushStack(result);
      };
      if (args.size() != limit_at + 1 || !std::holds_alternative<std::string>(args[0]) ||
          !std::holds_alternative<int64_t>(args[limit_at]) ||
          (rooted && (!std::holds_alternative<std::string>(args[1]) || !std::holds_alternative<std::string>(args[2])))) {
        push_error(rooted ? fn_name + ": expected a root, identity, relative path and i64 maximum_bytes"
                         : fn_name + ": expected a text path and i64 maximum_bytes");
        return;
      }
      const std::string &path = std::get<std::string>(args[0]);
      const int64_t requested_limit = std::get<int64_t>(args[limit_at]);
      if (!detail::valid_file_path(path)) {
        push_error(fn_name + ": path must be non-empty and contain no NUL byte");
        return;
      }
      if (requested_limit < 0 ||
          static_cast<std::uint64_t>(requested_limit) >
              max_intrinsic_file_bytes) {
        push_error(fn_name + ": maximum_bytes must be between 0 and 536870912");
        return;
      }

      detail::BoundedFileRead loaded;
      try {
        const auto limit = static_cast<std::uint64_t>(requested_limit);
        if (rooted) {
          loaded = detail::read_verified_rooted_stream_utf8(path, std::get<std::string>(args[1]),
                                                            std::get<std::string>(args[2]), limit);
        } else {
          const auto reader = fn_name == "file.read_regular_stream"
              ? detail::read_regular_stream_bounded_utf8 : detail::read_regular_file_bounded_utf8;
          loaded = reader(path, limit);
        }
      } catch (const std::bad_alloc &) {
        push_error(fn_name + ": allocation failed");
        return;
      } catch (...) {
        push_error(fn_name + ": host operation failed");
        return;
      }
      if (!loaded.ok) {
        push_error(loaded.error);
        return;
      }

      HeapBlock block;
      block.type_name = "bytes";
      block.element_type = "u8";
      block.element_count = loaded.bytes.size();
      block.byte_data = std::move(loaded.bytes);
      const int64_t handle = next_ptr_;
      const std::size_t storage_bytes =
          std::max<std::size_t>(block.byte_data.size(), 1U);
      next_ptr_ +=
          static_cast<int64_t>((storage_bytes + 7U) & ~std::size_t(7U));
      storeHeapBlock(handle, std::move(block));

      EnumValue result;
      result.variant_name = "Result::Ok";
      result.payloads.push_back(ArrayHandle{handle});
      pushStack(result);
      return;
    }
    // file.write_text(path, content) -> result<bool, text>
    if (fn_name == "file.write_text") {
      auto push_ok_b = [&](bool b) {
        EnumValue ev; ev.variant_name = "Result::Ok"; ev.payloads.push_back((int64_t)(b ? 1 : 0)); pushStack(ev);
      };
      auto push_err_s = [&](const std::string &s) {
        EnumValue ev; ev.variant_name = "Result::Error"; ev.payloads.push_back(s); pushStack(ev);
      };
      if (args.size() != 2 ||
          !std::holds_alternative<std::string>(args[0]) ||
          !std::holds_alternative<std::string>(args[1])) {
        push_err_s("file.write_text: expected a text path and text content");
        return;
      }
      const std::string &path = std::get<std::string>(args[0]);
      const std::string &contents = std::get<std::string>(args[1]);
      if (contents.size() > max_intrinsic_file_bytes) {
        push_err_s("file.write_text: content exceeds the 512 MiB safety limit");
        return;
      }
      std::ofstream output(path, std::ios::binary | std::ios::trunc);
      if (!output) {
        push_err_s("Cannot write: " + path);
        return;
      }
      if (!contents.empty())
        output.write(contents.data(),
                     static_cast<std::streamsize>(contents.size()));
      output.flush();
      if (!output) {
        push_err_s("Write failed: " + path);
        return;
      }
      push_ok_b(true);
      return;
    }
    // file.write_bytes(path, content) -> result<bool, text>
    if (fn_name == "file.write_bytes") {
      auto push_ok = [&]() {
        EnumValue result;
        result.variant_name = "Result::Ok";
        result.payloads.push_back(int64_t(1));
        pushStack(result);
      };
      auto push_error = [&](const std::string &message) {
        EnumValue result;
        result.variant_name = "Result::Error";
        result.payloads.push_back(message);
        pushStack(result);
      };
      if (args.size() != 2 || !std::holds_alternative<std::string>(args[0]) ||
          !std::holds_alternative<ArrayHandle>(args[1])) {
        push_error("file.write_bytes: expected a text path and byte array");
        return;
      }

      const int64_t handle = std::get<ArrayHandle>(args[1]).address;
      const auto block = heap_.find(handle);
      if (block == heap_.end()) {
        push_error("file.write_bytes: invalid byte array");
        return;
      }

      std::vector<char> bytes;
      if (is_byte_heap_type(block->second.type_name)) {
        if (block->second.byte_data.size() > max_intrinsic_file_bytes) {
          push_error("file.write_bytes: byte array exceeds the 512 MiB safety limit");
          return;
        }
        bytes = block->second.byte_data;
      } else if (block->second.type_name == "array") {
        if (block->second.data.size() > max_intrinsic_file_bytes) {
          push_error("file.write_bytes: array exceeds the 512 MiB safety limit");
          return;
        }
        bytes.reserve(block->second.data.size());
        for (const Value &value : block->second.data) {
          const auto *integer = std::get_if<int64_t>(&value);
          if (integer == nullptr || *integer < 0 || *integer > 255) {
            push_error("file.write_bytes: array contains a value outside u8");
            return;
          }
          bytes.push_back(static_cast<char>(static_cast<unsigned char>(*integer)));
        }
      } else {
        push_error("file.write_bytes: value is not a byte array");
        return;
      }

      std::ofstream output(std::get<std::string>(args[0]),
                           std::ios::binary | std::ios::trunc);
      if (!output) {
        push_error("Cannot write: " + std::get<std::string>(args[0]));
        return;
      }
      if (!bytes.empty())
        output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
      output.flush();
      if (!output) {
        push_error("file.write_bytes: write failed");
        return;
      }
      push_ok();
      return;
    }
    if (fn_name == "file.sync_directory" || fn_name == "file.acquire_file_lock" || versioned_lock ||
        fn_name == "file.release_file_lock" || fn_name == "file.file_lock_is_held") {
      auto result = [&](bool ok, int64_t value, const std::string &error) {
        EnumValue reply;
        reply.variant_name = ok ? "Result::Ok" : "Result::Error";
        if (ok) reply.payloads.push_back(value);
        else reply.payloads.push_back(error);
        pushStack(reply);
      };
      try {
        if (versioned_lock) {
          if (args.size() != 4 ||
              !std::all_of(args.begin(), args.end(), [](const auto &arg) { return std::holds_alternative<std::string>(arg); })) {
            result(false, 0, fn_name + ": expected root, identity, relative path, and revision");
            return;
          }
          const auto locked = file_locks_.acquire_versioned_rooted(std::get<std::string>(args[0]),
              std::get<std::string>(args[1]), std::get<std::string>(args[2]), std::get<std::string>(args[3]));
          result(locked.ok, locked.token, locked.error);
          return;
        }
        if (fn_name == "file.release_file_lock" || fn_name == "file.file_lock_is_held") {
          if (args.size() != 1 || !std::holds_alternative<int64_t>(args[0])) {
            result(false, 0, fn_name + ": expected an i64 token");
            return;
          }
          if (fn_name == "file.file_lock_is_held") {
            const auto held = file_locks_.is_held(std::get<int64_t>(args[0]));
            result(held.ok, held.value ? 1 : 0, held.error);
          } else {
            const auto released = file_locks_.release(std::get<int64_t>(args[0]));
            result(released.ok, 1, released.error);
          }
          return;
        }
        const bool acquire = fn_name == "file.acquire_file_lock";
        if (args.size() != (acquire ? 2 : 1) || !std::holds_alternative<std::string>(args[0]) ||
            (acquire && (!std::holds_alternative<int64_t>(args[1]) ||
                         (std::get<int64_t>(args[1]) != 0 && std::get<int64_t>(args[1]) != 1)))) {
          result(false, 0, fn_name + ": invalid arguments");
          return;
        }
        if (acquire) {
          const auto locked = file_locks_.acquire(std::get<std::string>(args[0]), std::get<int64_t>(args[1]) != 0);
          result(locked.ok, locked.token, locked.error);
        } else {
          const auto synced = detail::sync_directory_utf8(std::get<std::string>(args[0]));
          result(synced.ok, 1, synced.error);
        }
      } catch (...) {
        result(false, 0, fn_name + ": host operation failed");
      }
      return;
    }
    if (fn_name == "file.create_private_directory" ||
        fn_name == "file.is_private_regular_file" ||
        fn_name == "file.is_private_directory") {
      auto reply = [&](bool ok, bool value, const std::string &error) {
        EnumValue result;
        result.variant_name = ok ? "Result::Ok" : "Result::Error";
        if (ok) result.payloads.push_back(static_cast<int64_t>(value ? 1 : 0));
        else result.payloads.push_back(error);
        pushStack(result);
      };
      if (args.size() != 1 || !std::holds_alternative<std::string>(args[0])) {
        reply(false, false, fn_name + ": expected a text path");
        return;
      }
      const std::string &path = std::get<std::string>(args[0]);
      try {
        if (fn_name == "file.create_private_directory") {
          const auto created = detail::create_private_directory_utf8(path);
          reply(created.ok, true, created.error);
        } else if (fn_name == "file.is_private_regular_file") {
          const auto checked = detail::private_regular_file_utf8(path);
          reply(checked.ok, checked.value, checked.error);
        } else {
          const auto checked = detail::private_directory_utf8(path);
          reply(checked.ok, checked.value, checked.error);
        }
      } catch (...) {
        reply(false, false, fn_name + ": host operation failed");
      }
      return;
    }
    if (fn_name == "checksum.sha256_hex") {
      auto push_digest = [&](const std::string &digest) {
        EnumValue result;
        result.variant_name = "Result::Ok";
        result.payloads.push_back(digest);
        pushStack(result);
      };
      auto push_error = [&](const std::string &message) {
        EnumValue result;
        result.variant_name = "Result::Error";
        result.payloads.push_back(message);
        pushStack(result);
      };
      if (args.size() != 1 || !std::holds_alternative<ArrayHandle>(args[0])) {
        push_error(fn_name + ": expected a byte array");
        return;
      }
      const auto block = heap_.find(std::get<ArrayHandle>(args[0]).address);
      if (block == heap_.end()) {
        push_error(fn_name + ": invalid byte array");
        return;
      }
      std::vector<char> bytes;
      try {
        if (is_byte_heap_type(block->second.type_name)) {
          if (block->second.byte_data.size() > max_intrinsic_file_bytes) {
            push_error(fn_name + ": byte array exceeds the 512 MiB safety limit");
            return;
          }
          bytes = block->second.byte_data;
        } else if (block->second.type_name == "array") {
          if (block->second.data.size() > max_intrinsic_file_bytes) {
            push_error(fn_name + ": array exceeds the 512 MiB safety limit");
            return;
          }
          bytes.reserve(block->second.data.size());
          for (const Value &value : block->second.data) {
            const auto *integer = std::get_if<int64_t>(&value);
            if (integer == nullptr || *integer < 0 || *integer > 255) {
              push_error(fn_name + ": array contains a value outside u8");
              return;
            }
            bytes.push_back(static_cast<char>(static_cast<unsigned char>(*integer)));
          }
        } else {
          push_error(fn_name + ": value is not a byte array");
          return;
        }
        nil::detail::sha256 hash;
        if (!bytes.empty()) hash.update(bytes.data(), bytes.size());
        push_digest(hash.finish());
      } catch (const std::bad_alloc &) {
        push_error(fn_name + ": allocation failed");
      } catch (...) {
        push_error(fn_name + ": host operation failed");
      }
      return;
    }
    // file.write_bytes_atomic(path, content, replace) -> result<bool, text>
    if (fn_name == "file.write_bytes_atomic" || fn_name == "file.write_bytes_durable") {
      auto push_ok = [&]() {
        EnumValue result;
        result.variant_name = "Result::Ok";
        result.payloads.push_back(int64_t(1));
        pushStack(result);
      };
      auto push_error = [&](const std::string &message) {
        EnumValue result;
        result.variant_name = "Result::Error";
        result.payloads.push_back(message);
        pushStack(result);
      };
      if (args.size() != 3 || !std::holds_alternative<std::string>(args[0]) ||
          !std::holds_alternative<ArrayHandle>(args[1]) ||
          !std::holds_alternative<int64_t>(args[2])) {
        push_error(
            fn_name + ": expected a text path, byte array, and bool replace");
        return;
      }
      const std::string &path = std::get<std::string>(args[0]);
      if (!detail::valid_file_path(path)) {
        push_error(
            fn_name + ": path must be non-empty and contain no NUL byte");
        return;
      }
      const int64_t replace_value = std::get<int64_t>(args[2]);
      if (replace_value != 0 && replace_value != 1) {
        push_error(fn_name + ": replace must be a bool");
        return;
      }

      const int64_t handle = std::get<ArrayHandle>(args[1]).address;
      const auto block = heap_.find(handle);
      if (block == heap_.end()) {
        push_error(fn_name + ": invalid byte array");
        return;
      }
      std::vector<char> bytes;
      try {
        if (is_byte_heap_type(block->second.type_name)) {
          if (block->second.byte_data.size() > max_intrinsic_file_bytes) {
            push_error(
                fn_name + ": byte array exceeds the 512 MiB safety limit");
            return;
          }
          bytes = block->second.byte_data;
        } else if (block->second.type_name == "array") {
          if (block->second.data.size() > max_intrinsic_file_bytes) {
            push_error(
                fn_name + ": array exceeds the 512 MiB safety limit");
            return;
          }
          bytes.reserve(block->second.data.size());
          for (const Value &value : block->second.data) {
            const auto *integer = std::get_if<int64_t>(&value);
            if (integer == nullptr || *integer < 0 || *integer > 255) {
              push_error(
                  fn_name + ": array contains a value outside u8");
              return;
            }
            bytes.push_back(
                static_cast<char>(static_cast<unsigned char>(*integer)));
          }
        } else {
          push_error(fn_name + ": value is not a byte array");
          return;
        }
      } catch (const std::bad_alloc &) {
        push_error(fn_name + ": allocation failed");
        return;
      }

      detail::AtomicFileWrite written;
      try {
        written = fn_name == "file.write_bytes_durable"
                      ? detail::write_file_durable_utf8(path, bytes, replace_value != 0)
                      : detail::write_file_atomic_utf8(path, bytes, replace_value != 0);
      } catch (...) {
        push_error(fn_name + ": host operation failed");
        return;
      }
      if (!written.ok) {
        push_error(written.error);
        return;
      }
      push_ok();
      return;
    }
    // file.append_text(path, content) -> result<bool, text>
    if (fn_name == "file.append_text") {
      auto push_ok_b = [&](bool b) {
        EnumValue ev; ev.variant_name = "Result::Ok"; ev.payloads.push_back((int64_t)(b ? 1 : 0)); pushStack(ev);
      };
      auto push_err_s = [&](const std::string &s) {
        EnumValue ev; ev.variant_name = "Result::Error"; ev.payloads.push_back(s); pushStack(ev);
      };
      if (args.size() != 2 ||
          !std::holds_alternative<std::string>(args[0]) ||
          !std::holds_alternative<std::string>(args[1])) {
        push_err_s("file.append_text: expected a text path and text content");
        return;
      }
      const std::string &path = std::get<std::string>(args[0]);
      const std::string &contents = std::get<std::string>(args[1]);
      if (contents.size() > max_intrinsic_file_bytes) {
        push_err_s("file.append_text: content exceeds the 512 MiB safety limit");
        return;
      }
      std::ofstream output(path, std::ios::binary | std::ios::app);
      if (!output) {
        push_err_s("Cannot append: " + path);
        return;
      }
      if (!contents.empty())
        output.write(contents.data(),
                     static_cast<std::streamsize>(contents.size()));
      output.flush();
      if (!output) {
        push_err_s("Append failed: " + path);
        return;
      }
      push_ok_b(true);
      return;
    }
    // file.size(path) -> result<i64, text>
    if (fn_name == "file.size") {
      if (args.size() == 1 &&
          std::holds_alternative<std::string>(args[0])) {
        std::error_code ec;
        auto sz = fs::file_size(std::get<std::string>(args[0]), ec);
        if (!ec && sz <= static_cast<std::uintmax_t>(
                             std::numeric_limits<int64_t>::max())) {
          EnumValue ev; ev.variant_name = "Result::Ok"; ev.payloads.push_back((int64_t)sz); pushStack(ev);
        } else {
          EnumValue ev; ev.variant_name = "Result::Error";
          ev.payloads.push_back(ec ? ec.message()
                                   : std::string("file.size: size exceeds i64"));
          pushStack(ev);
        }
      } else { EnumValue ev; ev.variant_name = "Result::Error"; ev.payloads.push_back(std::string("file.size: expected one text path")); pushStack(ev); }
      return;
    }
    if (fn_name == "file.delete") {
      if (args.size() == 1 &&
          std::holds_alternative<std::string>(args[0])) {
        std::error_code ec;
        const bool removed = fs::remove(std::get<std::string>(args[0]), ec);
        EnumValue result;
        result.variant_name = ec ? "Result::Error" : "Result::Ok";
        if (ec)
          result.payloads.push_back(ec.message());
        else
          result.payloads.push_back(int64_t(removed ? 1 : 0));
        pushStack(result);
      } else {
        EnumValue result;
        result.variant_name = "Result::Error";
        result.payloads.push_back(std::string("file.delete: expected one text path"));
        pushStack(result);
      }
      return;
    }
    if (fn_name == "file.move") {
      if (args.size() == 2 &&
          std::holds_alternative<std::string>(args[0]) &&
          std::holds_alternative<std::string>(args[1])) {
        std::error_code ec;
        fs::rename(std::get<std::string>(args[0]),
                   std::get<std::string>(args[1]), ec);
        EnumValue result;
        result.variant_name = ec ? "Result::Error" : "Result::Ok";
        if (ec)
          result.payloads.push_back(ec.message());
        else
          result.payloads.push_back(int64_t(1));
        pushStack(result);
      } else {
        EnumValue result;
        result.variant_name = "Result::Error";
        result.payloads.push_back(
            std::string("file.move: expected source and destination paths"));
        pushStack(result);
      }
      return;
    }
    if (fn_name == "file.copy") {
      if (args.size() == 2 &&
          std::holds_alternative<std::string>(args[0]) &&
          std::holds_alternative<std::string>(args[1])) {
        std::error_code ec;
        const bool copied = fs::copy_file(
            std::get<std::string>(args[0]),
            std::get<std::string>(args[1]),
            fs::copy_options::overwrite_existing, ec);
        EnumValue result;
        result.variant_name = ec ? "Result::Error" : "Result::Ok";
        if (ec)
          result.payloads.push_back(ec.message());
        else
          result.payloads.push_back(int64_t(copied ? 1 : 0));
        pushStack(result);
      } else {
        EnumValue result;
        result.variant_name = "Result::Error";
        result.payloads.push_back(
            std::string("file.copy: expected source and destination paths"));
        pushStack(result);
      }
      return;
    }

    if (lib_name == "intrinsic" &&
        (fn_name.rfind("webview.v1.", 0) == 0 || fn_name.rfind("display.v1.", 0) == 0)) {
      const bool is_display = fn_name.rfind("display.v1.", 0) == 0;
      const auto contract = is_display ? display::intrinsic(fn_name) : webview::intrinsic(fn_name);
      const std::string family = is_display ? "display" : "WebView";
      if (!contract) throw std::runtime_error(family + ": unknown intrinsic '" + fn_name + "'");
      const auto declared = call_stack_.empty() ? functions_.end()
          : functions_.find(call_stack_.back().fn_name);
      if (declared == functions_.end() ||
          !ui::signature_matches(*contract, declared->second.parameter_types,
                                 declared->second.return_type) ||
          instr.args.size() != 4 || ui::abi_type(instr.args[3]) != contract->return_type() ||
          args.size() != contract->parameters.size())
        throw std::runtime_error(fn_name + " requires the exact " + family + " ABI " + ui::signature(*contract));
      if (contract->output != ui::Output::capability) {
        std::size_t schemas = 0;
        if (class_metadata_)
          for (const auto &definition : class_metadata_->enums)
            if (ui::result_schema_matches(*contract, definition)) ++schemas;
        if (schemas != 1)
          throw std::runtime_error(fn_name + " requires the standard Result schema with exact Ok and Error payloads");
      }
      for (std::size_t index = 0; index < args.size(); ++index) {
        const bool valid = contract->parameters[index] == "text"
            ? std::holds_alternative<std::string>(args[index])
            : std::holds_alternative<int64_t>(args[index]);
        if (!valid) throw std::runtime_error(fn_name + " argument " +
            std::to_string(index + 1) + " requires " + contract->parameters[index]);
      }
      auto text_arg = [&](std::size_t index) -> const std::string & {
        return std::get<std::string>(args[index]);
      };
      auto word_arg = [&](std::size_t index) { return std::get<int64_t>(args[index]); };
      if (is_display) {
        display::Arguments words{};
        std::string text;
        for (std::size_t i = 0; i < args.size(); ++i) {
          if (contract->parameters[i] == "text") text = text_arg(i);
          else words.at(i) = word_arg(i);
        }
        auto result = display_.invoke(contract->operation, words, text);
        EnumValue value;
        value.variant_name = result.error.empty() ? "Result::Ok" : "Result::Error";
        if (result.error.empty()) value.payloads.push_back(result.number);
        else value.payloads.push_back(std::move(result.error));
        pushStack(std::move(value));
        return;
      }
      webview::Result result;
      const auto &op = contract->operation;
      if (op == "configure") result = webview_.configure(text_arg(0));
      else if (op == "disable_graphics_acceleration") result = webview_.disable_graphics_acceleration();
      else if (op == "window") result = webview_.window(text_arg(0), word_arg(1), word_arg(2));
      else if (op == "mount") result = webview_.mount(ui_, word_arg(0));
      else if (op == "browser") result = webview_.browser(word_arg(0), word_arg(1));
      else if (op == "show") result = webview_.show(word_arg(0));
      else if (op == "window_control") result = webview_.window_control(word_arg(0), word_arg(1));
      else if (op == "configure_modal") result = webview_.configure_modal(word_arg(0), word_arg(1));
      else if (op == "configure_chrome") result = webview_.configure_chrome(word_arg(0), text_arg(1));
      else if (op == "configure_spelling") result = webview_.configure_spelling(word_arg(0), text_arg(1));
      else if (op == "configure_inspector") result = webview_.configure_inspector(word_arg(0), word_arg(1), text_arg(2));
      else if (op == "window_bounds") result = webview_.window_bounds(word_arg(0), word_arg(1), word_arg(2), word_arg(3), word_arg(4));
      else if (op == "set_minimum_window_size") result = webview_.set_minimum_window_size(word_arg(0), word_arg(1), word_arg(2));
      else if (op == "preview") result = webview_.preview(word_arg(0), word_arg(1), text_arg(2));
      else if (op == "screenshot") result = webview_.screenshot(word_arg(0), word_arg(1), text_arg(2));
      else if (op == "named_screenshot") result = webview_.named_screenshot(word_arg(0), word_arg(1), text_arg(2));
      else if (op == "spelling_words") result = webview_.spelling_words(word_arg(0), word_arg(1), text_arg(2));
      else if (op == "clipboard") result = webview_.clipboard(word_arg(0), word_arg(1), text_arg(2));
      else if (op == "tray") result = webview_.tray(word_arg(0), word_arg(1), text_arg(2));
      else if (op == "navigate") result = webview_.navigate(word_arg(0), text_arg(1));
      else if (op == "load_html") result = webview_.load_html(word_arg(0), text_arg(1));
      else if (op == "evaluate_function") result = webview_.evaluate_function(word_arg(0), text_arg(1));
      else if (op == "select_folder") result = webview_.select_folder(word_arg(0), text_arg(1));
      else if (op == "select_file") result = webview_.select_file(word_arg(0), text_arg(1), text_arg(2));
      else if (op == "save_file") result = webview_.save_file(word_arg(0), text_arg(1), text_arg(2), text_arg(3));
      else if (op == "microphone") result = webview_.microphone(word_arg(0), word_arg(1), text_arg(2));
      else if (op == "poll") result = webview_.poll(word_arg(0));
      else if (op == "event_number") result = webview_.event_number(word_arg(0), text_arg(1));
      else if (op == "event_text") result = webview_.event_text(word_arg(0), text_arg(1));
      else if (op == "release_event") result = webview_.release_event(word_arg(0));
      else if (op == "close") result = webview_.close(word_arg(0));
      EnumValue value;
      value.variant_name = result ? "Result::Ok" : "Result::Error";
      if (!result) value.payloads.push_back(std::move(result.error));
      else if (contract->output == webview::Output::text) value.payloads.push_back(std::move(result.text));
      else value.payloads.push_back(result.number);
      pushStack(std::move(value));
      return;
    }
    if (lib_name == "intrinsic" && fn_name.rfind("ui.v1.", 0) == 0) {
      const auto contract = ui::intrinsic(fn_name);
      if (!contract) throw std::runtime_error("ui: unknown intrinsic '" + fn_name + "'");
      const auto declared = call_stack_.empty() ? functions_.end()
          : functions_.find(call_stack_.back().fn_name);
      if (declared == functions_.end() ||
          !ui::signature_matches(*contract, declared->second.parameter_types,
                                 declared->second.return_type) ||
          instr.args.size() != 4 || ui::abi_type(instr.args[3]) != contract->return_type() ||
          args.size() != contract->parameters.size())
        throw std::runtime_error(fn_name + " requires the exact UI ABI " + ui::signature(*contract));
      if (contract->output != ui::Output::capability) {
        std::size_t schemas = 0;
        if (class_metadata_)
          for (const auto &definition : class_metadata_->enums)
            if (ui::result_schema_matches(*contract, definition)) ++schemas;
        if (schemas != 1)
          throw std::runtime_error(fn_name + " requires the standard Result schema with exact Ok and Error payloads");
      }
      for (std::size_t index = 0; index < args.size(); ++index) {
        const bool valid = contract->parameters[index] == "text"
            ? std::holds_alternative<std::string>(args[index])
            : std::holds_alternative<int64_t>(args[index]);
        if (!valid) throw std::runtime_error(fn_name + " argument " +
            std::to_string(index + 1) + " requires " + contract->parameters[index]);
      }
      auto text_arg = [&](std::size_t index) -> const std::string & {
        return std::get<std::string>(args[index]);
      };
      auto word_arg = [&](std::size_t index) { return std::get<int64_t>(args[index]); };
      if (contract->output == ui::Output::capability) {
        pushStack(int64_t(ui::available())); return;
      }
      ui::Result result;
      const auto &op = contract->operation;
      if (op == "window") result = ui_.window(text_arg(0), word_arg(1), word_arg(2));
      else if (op == "widget") result = ui_.widget(text_arg(0), word_arg(1), text_arg(2));
      else if (op == "grid_attach") result = ui_.grid_attach(word_arg(0), word_arg(1), word_arg(2), word_arg(3), word_arg(4), word_arg(5));
      else if (op == "place_widget") result = ui_.place_widget(word_arg(0), word_arg(1), word_arg(2), word_arg(3), word_arg(4), word_arg(5));
      else if (op == "raise_widget") result = ui_.raise_widget(word_arg(0));
      else if (op == "set_text") result = ui_.set_text(word_arg(0), text_arg(1));
      else if (op == "set_image") result = ui_.set_image(word_arg(0), text_arg(1));
      else if (op == "set_string") result = ui_.set_string(word_arg(0), text_arg(1), text_arg(2));
      else if (op == "dialog") result = ui_.dialog(word_arg(0), text_arg(1), text_arg(2), text_arg(3));
      else if (op == "dismiss_dialog") result = ui_.dismiss_dialog(word_arg(0));
      else if (op == "set_clipboard") result = ui_.set_clipboard(word_arg(0), text_arg(1));
      else if (op == "request_clipboard") result = ui_.request_clipboard(word_arg(0));
      else if (op == "open_link") result = ui_.open_link(word_arg(0), text_arg(1));
      else if (op == "read_text") result = ui_.read_text(word_arg(0));
      else if (op == "set_number") result = ui_.set_number(word_arg(0), text_arg(1), word_arg(2));
      else if (op == "read_number") result = ui_.read_number(word_arg(0), text_arg(1));
      else if (op == "activate") result = ui_.activate(word_arg(0));
      else if (op == "poll") result = ui_.poll(word_arg(0));
      else if (op == "event_number") result = ui_.event_number(word_arg(0), text_arg(1));
      else if (op == "event_text") result = ui_.event_text(word_arg(0));
      else if (op == "release_event") result = ui_.release_event(word_arg(0));
      else if (op == "destroy_widget") result = ui_.destroy_widget(word_arg(0));
      else if (op == "close") result = ui_.close(word_arg(0));
      EnumValue value;
      value.variant_name = result ? "Result::Ok" : "Result::Error";
      if (!result) value.payloads.push_back(std::move(result.error));
      else if (contract->output == ui::Output::text) value.payloads.push_back(std::move(result.text));
      else value.payloads.push_back(result.number);
      pushStack(std::move(value));
      return;
    }

    if (lib_name == "intrinsic" && fn_name.rfind("game.v1.", 0) == 0) {
      const auto contract = game::intrinsic(fn_name);
      if (!contract) throw std::runtime_error("game: unknown intrinsic '" + fn_name + "'");
      const auto declared = call_stack_.empty() ? functions_.end() : functions_.find(call_stack_.back().fn_name);
      if (declared == functions_.end() ||
          !game::signature_matches(*contract, declared->second.parameter_types, declared->second.return_type) ||
          instr.args.size() != 4 || ui::abi_type(instr.args[3]) != contract->return_type() ||
          args.size() != contract->parameters.size())
        throw std::runtime_error(fn_name + " requires the exact game ABI " + game::signature(*contract));
      if (contract->output == game::Output::capability) { pushStack(int64_t(game::available())); return; }
      // Games call this many times per frame, so each schema is checked once.
      if (!game_schemas_.count(fn_name)) {
        std::size_t schemas = 0;
        if (class_metadata_)
          for (const auto &definition : class_metadata_->enums)
            if (game::result_schema_matches(*contract, definition)) ++schemas;
        if (schemas != 1)
          throw std::runtime_error(fn_name + " requires the standard Result schema with exact Ok and Error payloads");
        game_schemas_.insert(fn_name);
      }
      for (std::size_t index = 0; index < args.size(); ++index) {
        const auto &type = contract->parameters[index];
        const bool valid = type == "text" ? std::holds_alternative<std::string>(args[index])
            : type == "f64" ? std::holds_alternative<double>(args[index]) : std::holds_alternative<int64_t>(args[index]);
        if (!valid) throw std::runtime_error(fn_name + " argument " + std::to_string(index + 1) + " requires " + type);
      }
      auto text_arg = [&](std::size_t index) -> const std::string & { return std::get<std::string>(args[index]); };
      auto word_arg = [&](std::size_t index) { return std::get<int64_t>(args[index]); };
      auto real_arg = [&](std::size_t index) { return std::get<double>(args[index]); };
      game::Result result;
      const auto &op = contract->operation;
      if (op == "open") result = game_.open(text_arg(0), word_arg(1), word_arg(2));
      else if (op == "open_canvas") result = game_.open(text_arg(0), word_arg(1), word_arg(2), true);
      else if (op == "load") result = game_.load(word_arg(0), text_arg(1), text_arg(2));
      else if (op == "begin_frame") result = game_.begin_frame(word_arg(0), word_arg(1));
      else if (op == "wait_frame") result = game_.begin_frame(word_arg(0), word_arg(1), true);
      else if (op == "end_frame") result = game_.end_frame(word_arg(0));
      else if (op == "close") result = game_.close(word_arg(0));
      else if (op == "release") result = game_.release(word_arg(0));
      else if (op == "camera") result = game_.camera(word_arg(0), real_arg(1), real_arg(2), real_arg(3), real_arg(4));
      else if (op == "push_clip") result = game_.push_clip(word_arg(0), real_arg(1), real_arg(2), real_arg(3), real_arg(4));
      else if (op == "pop_clip") result = game_.pop_clip(word_arg(0));
      else if (op == "sprite") result = game_.sprite(word_arg(0), word_arg(1), real_arg(2), real_arg(3), real_arg(4), real_arg(5), real_arg(6), word_arg(7));
      else if (op == "region") result = game_.region(word_arg(0), word_arg(1), word_arg(2), word_arg(3), word_arg(4));
      else if (op == "shape") result = game_.shape(word_arg(0), text_arg(1), real_arg(2), real_arg(3), real_arg(4), real_arg(5), real_arg(6), word_arg(7));
      else if (op == "text") result = game_.text(word_arg(0), word_arg(1), text_arg(2), real_arg(3), real_arg(4), real_arg(5), word_arg(6), word_arg(7));
      else if (op == "text_width") result = game_.text_width(word_arg(0), word_arg(1), text_arg(2), real_arg(3));
      else if (op == "read") result = game_.read(word_arg(0), text_arg(1), word_arg(2));
      else if (op == "key") result = game_.key(word_arg(0), text_arg(1), word_arg(2));
      else if (op == "event_text") result = game_.event_text(word_arg(0), word_arg(1));
      else if (op == "set_text_input") result = game_.set_text_input(word_arg(0), word_arg(1));
      else if (op == "write_clipboard") result = game_.write_clipboard(word_arg(0), text_arg(1));
      else if (op == "read_clipboard") result = game_.read_clipboard(word_arg(0));
      else if (op == "play") result = game_.play(word_arg(0), real_arg(1), word_arg(2));
      else if (op == "set_volume") result = game_.set_volume(word_arg(0), real_arg(1));
      else if (op == "stop") result = game_.stop(word_arg(0));
      EnumValue value;
      value.variant_name = result ? "Result::Ok" : "Result::Error";
      if (!result) value.payloads.push_back(std::move(result.error));
      else if (contract->output == game::Output::real) value.payloads.push_back(result.real);
      else if (contract->output == game::Output::text) value.payloads.push_back(std::move(result.text));
      else value.payloads.push_back(result.number);
      pushStack(std::move(value));
      return;
    }

    if (lib_name == "intrinsic" && fn_name.rfind("db2.", 0) == 0) {
      auto text_arg = [&](std::size_t i) -> const std::string & {
        if (i >= args.size() || !std::holds_alternative<std::string>(args[i]))
          throw std::runtime_error("database: expected text argument");
        return std::get<std::string>(args[i]);
      };
      auto word_arg = [&](std::size_t i) -> int64_t {
        if (i >= args.size() || !std::holds_alternative<int64_t>(args[i]))
          throw std::runtime_error("database: expected i64 argument");
        return std::get<int64_t>(args[i]);
      };
      auto arity = [&](std::size_t count) {
        if (args.size() != count) throw std::runtime_error("database: invalid argument count");
      };
      if (fn_name == "db2.available") {
        arity(1); pushStack(int64_t(database::available(text_arg(0)))); return;
      }
      database::Result result;
      bool text_result = false;
      if (fn_name == "db2.open") {
        arity(3); result = databases_.open(text_arg(0), text_arg(1), word_arg(2));
      } else if (fn_name == "db2.execute") {
        arity(5);
        auto array_arg = [&](std::size_t i, const char *kind) -> const HeapBlock & {
          const auto *handle = std::get_if<ArrayHandle>(&args[i]);
          if (!handle) throw std::runtime_error("database: expected typed array bindings");
          auto found = heap_.find(handle->address);
          if (found == heap_.end() || found->second.type_name != "array" ||
              found->second.element_type != kind ||
              found->second.data.size() != found->second.element_count)
            throw std::runtime_error("database: invalid binding array");
          return found->second;
        };
        const auto &values = array_arg(2, "text");
        const auto &flags = array_arg(3, "bool");
        if (values.element_count != flags.element_count || values.element_count > 256) {
          result.error = "database: parameter and NULL arrays must have equal lengths up to 256";
        } else {
          std::vector<std::string> parameters; std::vector<bool> nulls;
          for (const auto &value : values.data) {
            if (!std::holds_alternative<std::string>(value)) throw std::runtime_error("database: invalid text binding");
            parameters.push_back(std::get<std::string>(value));
          }
          for (const auto &value : flags.data) {
            if (!std::holds_alternative<int64_t>(value)) throw std::runtime_error("database: invalid NULL binding flag");
            nulls.push_back(std::get<int64_t>(value) != 0);
          }
          result = databases_.execute(word_arg(0), text_arg(1), parameters, nulls, word_arg(4));
        }
      } else {
        database::Read operation;
        int64_t row = 0, column = 0;
        if (fn_name == "db2.rows") operation = database::Read::rows;
        else if (fn_name == "db2.columns") operation = database::Read::columns;
        else if (fn_name == "db2.affected") operation = database::Read::affected;
        else if (fn_name == "db2.release") operation = database::Read::release;
        else if (fn_name == "db2.close") operation = database::Read::close;
        else if (fn_name == "db2.column_name") { operation = database::Read::column_name; text_result = true; }
        else if (fn_name == "db2.cell") { operation = database::Read::cell; text_result = true; }
        else if (fn_name == "db2.is_null") operation = database::Read::is_null;
        else throw std::runtime_error("database: unknown intrinsic");
        if (operation == database::Read::column_name) { arity(2); column = word_arg(1); }
        else if (operation == database::Read::cell || operation == database::Read::is_null) { arity(3); row = word_arg(1); column = word_arg(2); }
        else arity(1);
        result = databases_.read(operation, word_arg(0), row, column);
      }
      EnumValue value;
      value.variant_name = result ? "Result::Ok" : "Result::Error";
      if (!result) value.payloads.push_back(result.error);
      else if (text_result) value.payloads.push_back(result.text);
      else value.payloads.push_back(result.number);
      pushStack(value); return;
    }

    // --- PostgreSQL Database Intrinsics ---
#ifdef NY_HAS_POSTGRESQL
    if (lib_name == "intrinsic" && fn_name.size() > 3 &&
        fn_name.compare(0, 3, "db.") == 0) {
      // Static registries for connection/result handles
      static std::unordered_map<int64_t, PGconn *> db_conns;
      static std::unordered_map<int64_t, PGresult *> db_results;
      static int64_t db_next_handle = 1;

      // Extract handle from int64 or StructValue._handle
      auto get_handle = [&](const Value &v) -> int64_t {
        if (std::holds_alternative<int64_t>(v))
          return std::get<int64_t>(v);
        if (std::holds_alternative<StructValue>(v)) {
          const auto &sv = std::get<StructValue>(v);
          auto it = sv.fields().find("_handle");
          if (it != sv.fields().end())
            return it->second;
        }
        return 0;
      };

      // Push result::ok(int64)
      auto push_ok = [&](int64_t val) {
        EnumValue ev;
        ev.variant_name = "Result::Ok";
        ev.payloads.push_back(val);
        pushStack(ev);
      };

      // Push result::error(string)
      auto push_dberr = [&](const std::string &msg) {
        EnumValue ev;
        ev.variant_name = "Result::Error";
        ev.payloads.push_back(msg);
        pushStack(ev);
      };

      // Extract strings from a vec<text> StructValue
      auto extract_vec_text = [&](const Value &v) -> std::vector<std::string> {
        std::vector<std::string> result;
        if (!std::holds_alternative<StructValue>(v))
          return result;
        const auto &sv = std::get<StructValue>(v);
        auto it_data = sv.fields().find("data");
        auto it_array = sv.array_fields().find("data");
        auto it_len = sv.fields().find("len");
        if ((it_data == sv.fields().end() && it_array == sv.array_fields().end()) ||
            it_len == sv.fields().end())
          return result;
        int64_t len = it_len->second;
        int64_t data_handle = it_array != sv.array_fields().end()
                                  ? it_array->second.address : it_data->second;
        if (data_handle == 0 || len <= 0)
          return result;
        auto heap_it = heap_.find(data_handle);
        if (heap_it == heap_.end())
          return result;
        for (int64_t i = 0; i < len &&
             i < static_cast<int64_t>(heap_it->second.data.size()); ++i) {
          const auto &elem = heap_it->second.data[i];
          if (std::holds_alternative<std::string>(elem)) {
            result.push_back(std::get<std::string>(elem));
          } else if (std::holds_alternative<int64_t>(elem)) {
            // might be a pointer to a heap-allocated string block
            int64_t ptr = std::get<int64_t>(elem);
            auto sit = heap_.find(ptr);
            if (sit != heap_.end() && !sit->second.byte_data.empty())
              result.push_back(std::string(sit->second.byte_data.data()));
            else
              result.push_back("");
          } else {
            result.push_back("");
          }
        }
        return result;
      };

      if (fn_name == "db.connect") {
        std::string conninfo = args.empty() ? "" : get_str(args[0]);
        PGconn *conn = PQconnectdb(conninfo.c_str());
        if (PQstatus(conn) != CONNECTION_OK) {
          std::string err = PQerrorMessage(conn);
          PQfinish(conn);
          push_dberr(err);
        } else {
          int64_t h = db_next_handle++;
          db_conns[h] = conn;
          push_ok(h);
        }
        return;
      }

      if (fn_name == "db.is_valid") {
        int64_t h = get_handle(args.empty() ? Value((int64_t)0) : args[0]);
        auto it = db_conns.find(h);
        bool valid = (it != db_conns.end()) &&
                     PQstatus(it->second) == CONNECTION_OK;
        pushStack((int64_t)(valid ? 1 : 0));
        return;
      }

      if (fn_name == "db.status_message") {
        int64_t h = get_handle(args.empty() ? Value((int64_t)0) : args[0]);
        auto it = db_conns.find(h);
        pushStack(std::string(it != db_conns.end()
                                  ? PQerrorMessage(it->second)
                                  : "invalid connection"));
        return;
      }

      if (fn_name == "db.close") {
        int64_t h = get_handle(args.empty() ? Value((int64_t)0) : args[0]);
        auto it = db_conns.find(h);
        if (it != db_conns.end()) {
          PQfinish(it->second);
          db_conns.erase(it);
        }
        pushStack((int64_t)0);
        return;
      }

      if (fn_name == "db.exec") {
        int64_t h =
            get_handle(args.size() > 0 ? args[0] : Value((int64_t)0));
        std::string query = args.size() > 1 ? get_str(args[1]) : "";
        auto cit = db_conns.find(h);
        if (cit == db_conns.end()) {
          push_dberr("db.exec: invalid connection handle");
          return;
        }
        PGresult *res = PQexec(cit->second, query.c_str());
        ExecStatusType st = PQresultStatus(res);
        if (st == PGRES_COMMAND_OK || st == PGRES_TUPLES_OK) {
          int64_t rh = db_next_handle++;
          db_results[rh] = res;
          push_ok(rh);
        } else {
          std::string err = PQresultErrorMessage(res);
          PQclear(res);
          push_dberr(err);
        }
        return;
      }

      if (fn_name == "db.exec_params") {
        int64_t h =
            get_handle(args.size() > 0 ? args[0] : Value((int64_t)0));
        std::string query = args.size() > 1 ? get_str(args[1]) : "";
        std::vector<std::string> pstrs =
            args.size() > 2 ? extract_vec_text(args[2])
                            : std::vector<std::string>{};
        auto cit = db_conns.find(h);
        if (cit == db_conns.end()) {
          push_dberr("db.exec_params: invalid connection handle");
          return;
        }
        std::vector<const char *> pvals;
        pvals.reserve(pstrs.size());
        for (const auto &s : pstrs)
          pvals.push_back(s.c_str());
        PGresult *res =
            PQexecParams(cit->second, query.c_str(), (int)pvals.size(),
                         nullptr, pvals.empty() ? nullptr : pvals.data(),
                         nullptr, nullptr, 0);
        ExecStatusType st = PQresultStatus(res);
        if (st == PGRES_COMMAND_OK || st == PGRES_TUPLES_OK) {
          int64_t rh = db_next_handle++;
          db_results[rh] = res;
          push_ok(rh);
        } else {
          std::string err = PQresultErrorMessage(res);
          PQclear(res);
          push_dberr(err);
        }
        return;
      }

      if (fn_name == "db.ntuples") {
        int64_t rh = get_handle(args.empty() ? Value((int64_t)0) : args[0]);
        auto it = db_results.find(rh);
        pushStack((int64_t)(it != db_results.end()
                                ? PQntuples(it->second)
                                : 0));
        return;
      }

      if (fn_name == "db.nfields") {
        int64_t rh = get_handle(args.empty() ? Value((int64_t)0) : args[0]);
        auto it = db_results.find(rh);
        pushStack((int64_t)(it != db_results.end()
                                ? PQnfields(it->second)
                                : 0));
        return;
      }

      if (fn_name == "db.fname") {
        int64_t rh = get_handle(args.size() > 0 ? args[0] : Value((int64_t)0));
        int col = args.size() > 1 && std::holds_alternative<int64_t>(args[1])
                      ? (int)std::get<int64_t>(args[1])
                      : 0;
        auto it = db_results.find(rh);
        if (it != db_results.end()) {
          const char *name = PQfname(it->second, col);
          pushStack(std::string(name ? name : ""));
        } else {
          pushStack(std::string(""));
        }
        return;
      }

      if (fn_name == "db.ftype") {
        int64_t rh = get_handle(args.size() > 0 ? args[0] : Value((int64_t)0));
        int col = args.size() > 1 && std::holds_alternative<int64_t>(args[1])
                      ? (int)std::get<int64_t>(args[1])
                      : 0;
        auto it = db_results.find(rh);
        pushStack((int64_t)(it != db_results.end()
                                ? (int64_t)PQftype(it->second, col)
                                : 0));
        return;
      }

      if (fn_name == "db.get_value") {
        int64_t rh = get_handle(args.size() > 0 ? args[0] : Value((int64_t)0));
        int row = args.size() > 1 && std::holds_alternative<int64_t>(args[1])
                      ? (int)std::get<int64_t>(args[1])
                      : 0;
        int col = args.size() > 2 && std::holds_alternative<int64_t>(args[2])
                      ? (int)std::get<int64_t>(args[2])
                      : 0;
        auto it = db_results.find(rh);
        if (it != db_results.end()) {
          if (PQgetisnull(it->second, row, col))
            pushStack(std::string(""));
          else
            pushStack(std::string(PQgetvalue(it->second, row, col)));
        } else {
          pushStack(std::string(""));
        }
        return;
      }

      if (fn_name == "db.get_is_null") {
        int64_t rh = get_handle(args.size() > 0 ? args[0] : Value((int64_t)0));
        int row = args.size() > 1 && std::holds_alternative<int64_t>(args[1])
                      ? (int)std::get<int64_t>(args[1])
                      : 0;
        int col = args.size() > 2 && std::holds_alternative<int64_t>(args[2])
                      ? (int)std::get<int64_t>(args[2])
                      : 0;
        auto it = db_results.find(rh);
        pushStack((int64_t)(it != db_results.end()
                                ? (PQgetisnull(it->second, row, col) ? 1 : 0)
                                : 1));
        return;
      }

      if (fn_name == "db.affected_rows") {
        int64_t rh = get_handle(args.empty() ? Value((int64_t)0) : args[0]);
        auto it = db_results.find(rh);
        int64_t count = 0;
        if (it != db_results.end()) {
          const char *s = PQcmdTuples(it->second);
          if (s && s[0] != '\0') {
            try { count = std::stoll(s); } catch (...) {}
          }
        }
        pushStack(count);
        return;
      }

      if (fn_name == "db.res_status") {
        int64_t rh = get_handle(args.empty() ? Value((int64_t)0) : args[0]);
        auto it = db_results.find(rh);
        pushStack(std::string(it != db_results.end()
                                  ? PQresStatus(PQresultStatus(it->second))
                                  : "INVALID"));
        return;
      }

      if (fn_name == "db.error_message") {
        int64_t rh = get_handle(args.empty() ? Value((int64_t)0) : args[0]);
        auto it = db_results.find(rh);
        pushStack(std::string(it != db_results.end()
                                  ? PQresultErrorMessage(it->second)
                                  : "invalid result handle"));
        return;
      }

      if (fn_name == "db.clear") {
        int64_t rh = get_handle(args.empty() ? Value((int64_t)0) : args[0]);
        auto it = db_results.find(rh);
        if (it != db_results.end()) {
          PQclear(it->second);
          db_results.erase(it);
        }
        pushStack((int64_t)0);
        return;
      }

      if (fn_name == "db.escape_literal") {
        int64_t h = get_handle(args.size() > 0 ? args[0] : Value((int64_t)0));
        std::string s = args.size() > 1 ? get_str(args[1]) : "";
        auto cit = db_conns.find(h);
        if (cit != db_conns.end()) {
          char *esc = PQescapeLiteral(cit->second, s.c_str(), s.size());
          std::string r = esc ? std::string(esc) : "''";
          if (esc) PQfreemem(esc);
          pushStack(r);
        } else {
          pushStack(std::string("''"));
        }
        return;
      }

      if (fn_name == "db.escape_identifier") {
        int64_t h = get_handle(args.size() > 0 ? args[0] : Value((int64_t)0));
        std::string s = args.size() > 1 ? get_str(args[1]) : "";
        auto cit = db_conns.find(h);
        if (cit != db_conns.end()) {
          char *esc = PQescapeIdentifier(cit->second, s.c_str(), s.size());
          std::string r = esc ? std::string(esc) : "\"\"";
          if (esc) PQfreemem(esc);
          pushStack(r);
        } else {
          pushStack(std::string("\"\""));
        }
        return;
      }

      std::cerr << "[DB] Unknown db intrinsic: " << fn_name << std::endl;
      pushStack((int64_t)0);
      return;
    }
#endif // NY_HAS_POSTGRESQL

    // Legacy Fallback (vm__*)
    // We already popped args! Legacy code below EXPECTS args on VM stack
    // relative to something? No, legacy code below (lines 334+) constructs
    // `vm_args` AGAIN by popping stack. IF I popped stack above, legacy code
    // will fail (empty stack). So if NOT handled above, I must RE-PUSH args or
    // adjust legacy code?

    // ADJUSTMENT: The legacy code below (which I didn't delete yet) handles
    // `std_env`. It does: `std::vector<Value> vm_args; for(...) push(pop())`.
    // Since I ALREADY popped, I should inject my logic BEFORE popping?
    // OR I should start a new block?

    // Strategy: My intrinsics RETURN.
    // If we fall through, we must RESTORE stack?
    // Or simpler: Don't pop until I know it's my function?
    // But `dir.exists` needs args.

    // Better: Since the legacy code is localized in the `std_env` block below,
    // I can just replace the logic inside `INTEROP_CALL` to use my `args`
    // vector for EVERYTHING and delete the legacy arg parsing?

    // Let's look at legacy code.
    // It is `if (lib_name == "std_env") { ... std::vector<Value> vm_args; ...
    // }` If I use my `args` vector, I can just replace `vm_args` with `args`.

    // So:
    // 1. Parse args into `args`.
    // 2. My intrinsics (use `args`).
    // 3. Fallthrough to Legacy (std_env).
    // 4. Update legacy code to use `args` instead of popping again.

    // BUT replace_file_content logic needs to match exact block.
    // I am targeting lines 326-334 + ...
    // Internal Modules
    if (lib_name == "std_env") {
      // Use args already collected above — do NOT re-pop from stack.
      std::vector<Value> vm_args = args;

      if (fn_name == "vm__alloc_bytes") {
        // arg: size (int)
        // ret: handle (access to byte_data)
        if (vm_args.size() != 1 ||
            !std::holds_alternative<int64_t>(vm_args[0])) {
          pushStack((int64_t)0);
          return;
        }
        int64_t size = std::get<int64_t>(vm_args[0]);
        int64_t handle = ++next_ptr_;

        HeapBlock block;
        block.type_name = "bytes"; // Special type
        block.element_type = "u8";
        block.element_count = size;
        block.byte_data.resize(size);
        std::memset(block.byte_data.data(), 0, size);

        storeHeapBlock(handle, std::move(block));
        pushStack(handle);
        return;
      }

      if (fn_name == "vm__write_bytes") {
        // args: handle, offset, data (string)
        if (vm_args.size() != 3) {
          pushStack((int64_t)0);
          return;
        }
        // Extract args
        // Arg order in vm_args is reversed? No, vm_args is [arg0, arg1...]
        int64_t handle = 0;
        int64_t offset = 0;
        std::string data;

        if (std::holds_alternative<int64_t>(vm_args[0]))
          handle = std::get<int64_t>(vm_args[0]);
        if (std::holds_alternative<int64_t>(vm_args[1]))
          offset = std::get<int64_t>(vm_args[1]);
        if (std::holds_alternative<std::string>(vm_args[2]))
          data = std::get<std::string>(vm_args[2]);

        auto it = heap_.find(handle);
        if (it != heap_.end()) {
          if (offset >= 0 &&
              offset + data.size() <= it->second.byte_data.size()) {
            std::memcpy(it->second.byte_data.data() + offset, data.c_str(),
                        data.size());
            pushStack((int64_t)1); // Success
          } else {
            pushStack((int64_t)0); // Out of bounds
          }
        } else {
          pushStack((int64_t)0); // Invalid handle
        }
        return;
      }

      if (fn_name == "vm__get_address") {
        if (vm_args.size() != 1) {
          pushStack((int64_t)0);
          return;
        }
        Value v = vm_args[0];
        int64_t result = 0;
        if (std::holds_alternative<int64_t>(v) || std::holds_alternative<ArrayHandle>(v)) {
          const auto *array = std::get_if<ArrayHandle>(&v);
          int64_t handle = array ? array->address : std::get<int64_t>(v);
          if (handle != 0) {
            auto it = heap_.find(handle);
            if (it != heap_.end() && (array || it->second.type_name != "array")) {
              // Check for byte_data first (strings/bytes)
              if (!it->second.byte_data.empty()) {
                result = reinterpret_cast<int64_t>(it->second.byte_data.data());
              } else {
                result = reinterpret_cast<int64_t>(it->second.data.data());
              }
            } else {
              result = handle;
            }
          }
        }
        pushStack(result);
        return;
      }

      if (fn_name == "vm__get_cstr") {
        // Convert a Ny text value to a null-terminated C-string pointer
        // Returns a heap pointer to the string data
        if (vm_args.size() != 1) {
          pushStack((int64_t)0);
          return;
        }
        Value v = vm_args[0];
        int64_t result = 0;

        if (std::holds_alternative<std::string>(v)) {
          std::string s = std::get<std::string>(v);
          size_t bytes = s.size() + 1; // +1 for null terminator

          // Allocate heap block for the C-string
          int64_t handle = ++next_ptr_;
          HeapBlock block;
          block.type_name = "cstr";
          block.element_count = bytes;
          block.byte_data.resize(bytes);
          std::memcpy(block.byte_data.data(), s.c_str(), bytes);
          storeHeapBlock(handle, std::move(block));

          // Return pointer to the data
          result = reinterpret_cast<int64_t>(heap_[handle].byte_data.data());
        } else if (std::holds_alternative<int64_t>(v)) {
          // Might be a heap handle to an existing string
          int64_t handle = std::get<int64_t>(v);
          if (handle != 0) {
            auto it = heap_.find(handle);
            if (it != heap_.end() && !it->second.byte_data.empty()) {
              result = reinterpret_cast<int64_t>(it->second.byte_data.data());
            }
          }
        }
        pushStack(result);
        return;
      }
      if (fn_name == "get_arg_count") {
        pushStack((int64_t)args_.size());
        return;
      } else if (fn_name == "get_arg") {
        Value idx_val = vm_args[0]; // Already popped and reversed
        if (std::holds_alternative<int64_t>(idx_val)) {
          int64_t idx = std::get<int64_t>(idx_val);
          if (idx >= 0 && idx < (int64_t)args_.size()) {
            pushStack(args_[idx]);
          } else {
            pushStack(std::string("")); // out of bounds
          }
        } else {
          pushStack(std::string(""));
        }
        return;
      }
    }

    // First, allow engine-registered NyForeignFunc globals to intercept the
    // interop call. This enables engine modules (like the Ny Godot bridge)
    // to register adapter functions as globals rather than relying on FFI.
    auto git = globals_.find(fn_name);
    if (git != globals_.end()) {
      const Value &gv = git->second;
      if (std::holds_alternative<ny::NyForeignFunc>(gv)) {
        const ny::NyForeignFunc &ff = std::get<ny::NyForeignFunc>(gv);
        try {
          Value ret = callNyForeignFunc(ff, args, this);
          pushStack(ret);
          return;
        } catch (...) {
          // If the foreign function failed, fall through to legacy FFI
        }
      }
    }

    // 1. Determine Return Type
    std::string ret_type = (instr.args.size() > 3) ? instr.args[3] : "i64";

    // 2. Resolve Native Function Pointer
    std::string actual_lib = lib_name;
    std::string actual_fn = fn_name;

    void *fn_ptr = ffi::get_function(actual_lib, actual_fn);
    if (!fn_ptr) {
      throw std::runtime_error("INTEROP_CALL: Failed to resolve " + actual_lib +
                               "::" + fn_name);
    }

    // 3. Prepare Arguments - use args already populated at line 371
    // (Previously this was popping again which caused stack underflow)
    std::vector<Value> vm_args = args;

    std::vector<int64_t> native_args;

    // Helper to resolve VM handles to native pointers
    auto resolve = [&](int64_t val, bool array_identity = false) -> int64_t {
      if (val == 0)
        return 0;
      auto it = heap_.find(val);
      if (it != heap_.end()) {
        // Raw-pointer compatibility is separate from semantic array identity.
        // An ordinary integer cannot designate a live array by coincidence.
        if (!array_identity && it->second.type_name == "array")
          return val;
        // Prefer byte_data if available (e.g. strings)
        if (!it->second.byte_data.empty()) {
          return reinterpret_cast<int64_t>(it->second.byte_data.data());
        }
        // Return pointer to int64_t array (HeapBlock.data is vector<int64_t>)
        return reinterpret_cast<int64_t>(it->second.data.data());
      }
      return val;
    };

    // 4. Handle Large Struct Return (Hidden Pointer ABI)
    bool hidden_ptr_ret = false;
    int64_t hidden_handle = 0;

    if (ret_type.rfind("struct:", 0) == 0) {
      int size = std::stoi(ret_type.substr(7));
      if (size > 8) {
        hidden_ptr_ret = true;
        // Allocate buffer for return value
        hidden_handle = ++next_ptr_; // Use the VM's next pointer tracker

        HeapBlock block;
        block.type_name = "struct_bytes";
        block.element_count = size;
        block.byte_data.resize(size);
        // Zero initialize
        std::memset(block.byte_data.data(), 0, size);

        storeHeapBlock(hidden_handle, std::move(block));

        // Pass pointer as first argument (RCX on Windows x64)
        native_args.push_back(
            reinterpret_cast<int64_t>(heap_[hidden_handle].byte_data.data()));
      }
    }

    // 5. Convert VM Args to Native Args
    // Keep string copies alive until after the call
    std::vector<std::string> string_copies;
    string_copies.reserve(vm_args.size());
    int type_mask = 0;

    // Parse parameter types from the NIL annotation if available (arg 4)
    std::vector<std::string> param_types;
    if (instr.args.size() > 4) {
      // Parse comma-separated types: "f32,i32,f64,i64" etc
      std::string types_str = instr.args[4];
      std::istringstream iss(types_str);
      std::string type;
      while (std::getline(iss, type, ',')) {
        param_types.push_back(type);
      }
    }

    for (size_t i = 0; i < vm_args.size(); ++i) {
      const auto &arg = vm_args[i];

      // Determine if this arg should use float register based on type
      // annotation
      bool is_float_param = false;
      if (i < param_types.size()) {
        const std::string &pt = param_types[i];
        is_float_param =
            (pt == "f32" || pt == "f64" || pt == "float" || pt == "double");
      }

      if (std::holds_alternative<int64_t>(arg)) {
        int64_t val = std::get<int64_t>(arg);
        // If annotated as float, interpret the int64 as float bits
        if (is_float_param && i < 4) {
          // The value might be an int that needs conversion to float
          // For now, treat as-is but mark for XMM register
          type_mask |= (1 << i);
        }
        native_args.push_back(resolve(val));
      } else if (const auto *array = std::get_if<ArrayHandle>(&arg)) {
        native_args.push_back(resolve(array->address, true));
      } else if (std::holds_alternative<std::string>(arg)) {
        string_copies.push_back(std::get<std::string>(arg));
        native_args.push_back((int64_t)string_copies.back().c_str());
      } else if (std::holds_alternative<double>(arg)) {
        double d = std::get<double>(arg);
        int64_t bits;
        std::memcpy(&bits, &d, 8);
        native_args.push_back(bits);
        // Use type annotation to decide register - if f32, still use XMM but
        // value is double
        if (i < 4)
          type_mask |= (1 << i);
      } else {
        std::cerr << "[nilinterpreter:ffi] argument " << i << " has an unknown type\n";
        native_args.push_back(0); // Unknown type?
      }
    }

    // Pad to 12 arguments to satisfy the "God Cast" signature safely
    while (native_args.size() < 12)
      native_args.push_back(0);

    // 6. Invoke Native Function with correct register dispatch
    int64_t result = 0;
    switch (type_mask & 0xF) { // Limit to 4 bits
    case 0:
      result = invoke_native<0>(fn_ptr, native_args);
      break;
    case 1:
      result = invoke_native<1>(fn_ptr, native_args);
      break;
    case 2:
      result = invoke_native<2>(fn_ptr, native_args);
      break;
    case 3:
      result = invoke_native<3>(fn_ptr, native_args);
      break;
    case 4:
      result = invoke_native<4>(fn_ptr, native_args);
      break;
    case 5:
      result = invoke_native<5>(fn_ptr, native_args);
      break;
    case 6:
      result = invoke_native<6>(fn_ptr, native_args);
      break;
    case 7:
      result = invoke_native<7>(fn_ptr, native_args);
      break;
    case 8:
      result = invoke_native<8>(fn_ptr, native_args);
      break;
    case 9:
      result = invoke_native<9>(fn_ptr, native_args);
      break;
    case 10:
      result = invoke_native<10>(fn_ptr, native_args);
      break;
    case 11:
      result = invoke_native<11>(fn_ptr, native_args);
      break;
    case 12:
      result = invoke_native<12>(fn_ptr, native_args);
      break;
    case 13:
      result = invoke_native<13>(fn_ptr, native_args);
      break;
    case 14:
      result = invoke_native<14>(fn_ptr, native_args);
      break;
    case 15:
      result = invoke_native<15>(fn_ptr, native_args);
      break;
    }

    // 7. Handle Return Value
    if (hidden_ptr_ret) {
      // If it's a known struct, unpack it into a StructValue.
      if (ret_type.find("core::process::process_result") != std::string::npos) {
          StructValue sv;
          sv.type_name = "core::process::process_result";
          const char* base = reinterpret_cast<const char*>(heap_[hidden_handle].byte_data.data());

          // Layout: stdout (8 bytes), stderr (8 bytes), exit_code (4 bytes)
          const char* stdout_ptr = *reinterpret_cast<const char* const*>(base);
          const char* stderr_ptr = *reinterpret_cast<const char* const*>(base + 8);
          int32_t exit_code = *reinterpret_cast<const int32_t*>(base + 16);

          sv.string_fields()["stdout"] = stdout_ptr ? std::string(stdout_ptr) : "";
          sv.string_fields()["stderr"] = stderr_ptr ? std::string(stderr_ptr) : "";
          sv.fields()["exit_code"] = (int64_t)exit_code;

          // Free the C strings allocated by strdup in FFI
          if (stdout_ptr) std::free((void*)stdout_ptr);
          if (stderr_ptr) std::free((void*)stderr_ptr);

          pushStack(sv);
      } else {
          // Return validity handle to the struct buffer
          pushStack(hidden_handle);
      }
    } else if (ret_type == "text") {
      // The native ABI returned const char*; copy it into a Ny string.
      const char *cstr = reinterpret_cast<const char *>(result);
      pushStack(cstr ? std::string(cstr) : std::string(""));
    } else if (ret_type != "void") {
      pushStack(result); // Return register value
    }
    // If void, push nothing.
    } while (false);
    };
    dispatch_interop();
    // Explicit process termination has no return result. Three-operand legacy
    // interop has no declared result contract and keeps historical behavior.
    if (requested_exit_code_ || instr.args.size() < 4)
      break;
    if (stack_.size() < result_base || stack_.size() > result_base + 1 ||
        (!returns_void && stack_.size() != result_base + 1))
      throw std::runtime_error("invalid INTEROP_CALL result stack for " +
                               lib_name + "::" + fn_name);
    if (returns_void)
      stack_.resize(result_base);
    else if (auto *result = std::get_if<EnumValue>(&stack_.back());
             result && result->type_name.empty()) {
      result->type_name = canonical_array_type(instr.args[3]);
      // Older intrinsic wrappers encoded all enum results using their i64
      // storage representation. Only the matching annotated wrapper may
      // supply its declared concrete enum identity for that legacy encoding.
      if (lib_name == "intrinsic" && result->type_name == "i64" &&
          class_metadata_ && !call_stack_.empty()) {
        const auto &frame = call_stack_.back();
        if (frame.entry_pc < program_.size()) {
          const auto &annotations = program_[frame.entry_pc].function_annotations;
          const auto annotation = "@intrinsic(\"" + fn_name + "\")";
          if (std::find(annotations.begin(), annotations.end(), annotation) != annotations.end() &&
              storage_schemas_->enums.resolve(class_metadata_->enums, frame.return_type))
            result->type_name = canonical_array_type(frame.return_type);
        }
      }
    }
  } break;

  // Math Opcodes
  case Opcode::MATH_SIN: {
    Value v = popStack();
    if (std::holds_alternative<double>(v))
      pushStack(std::sin(std::get<double>(v)));
    else if (std::holds_alternative<int64_t>(v))
      pushStack(std::sin((double)std::get<int64_t>(v)));
    else
      throw std::runtime_error("MATH_SIN expects number");
    break;
  }
  case Opcode::MATH_COS: {
    Value v = popStack();
    if (std::holds_alternative<double>(v))
      pushStack(std::cos(std::get<double>(v)));
    else if (std::holds_alternative<int64_t>(v))
      pushStack(std::cos((double)std::get<int64_t>(v)));
    else
      throw std::runtime_error("MATH_COS expects number");
    break;
  }
  case Opcode::MATH_TAN: {
    Value v = popStack();
    if (std::holds_alternative<double>(v))
      pushStack(std::tan(std::get<double>(v)));
    else if (std::holds_alternative<int64_t>(v))
      pushStack(std::tan((double)std::get<int64_t>(v)));
    else
      throw std::runtime_error("MATH_TAN expects number");
    break;
  }
  case Opcode::MATH_ASIN: {
    Value v = popStack();
    if (std::holds_alternative<double>(v))
      pushStack(std::asin(std::get<double>(v)));
    else
      throw std::runtime_error("MATH_ASIN expects number");
    break;
  }
  case Opcode::MATH_ACOS: {
    Value v = popStack();
    if (std::holds_alternative<double>(v))
      pushStack(std::acos(std::get<double>(v)));
    else
      throw std::runtime_error("MATH_ACOS expects number");
    break;
  }
  case Opcode::MATH_ATAN: {
    Value v = popStack();
    if (std::holds_alternative<double>(v))
      pushStack(std::atan(std::get<double>(v)));
    else
      throw std::runtime_error("MATH_ATAN expects number");
    break;
  }
  case Opcode::MATH_ATAN2: {
    Value x = popStack();
    Value y = popStack();
    double dx = std::holds_alternative<double>(x)
                    ? std::get<double>(x)
                    : (double)std::get<int64_t>(x);
    double dy = std::holds_alternative<double>(y)
                    ? std::get<double>(y)
                    : (double)std::get<int64_t>(y);
    pushStack(std::atan2(dy, dx));
    break;
  }
  case Opcode::MATH_SQRT: {
    Value v = popStack();
    if (std::holds_alternative<double>(v))
      pushStack(std::sqrt(std::get<double>(v)));
    else if (std::holds_alternative<int64_t>(v))
      pushStack(std::sqrt((double)std::get<int64_t>(v)));
    else
      throw std::runtime_error("MATH_SQRT expects number");
    break;
  }
  case Opcode::MATH_POW: {
    Value y = popStack();
    Value x = popStack();
    double dy = std::holds_alternative<double>(y)
                    ? std::get<double>(y)
                    : (double)std::get<int64_t>(y);
    double dx = std::holds_alternative<double>(x)
                    ? std::get<double>(x)
                    : (double)std::get<int64_t>(x);
    pushStack(std::pow(dx, dy));
    break;
  }
  case Opcode::MATH_EXP: {
    Value v = popStack();
    if (std::holds_alternative<double>(v))
      pushStack(std::exp(std::get<double>(v)));
    else
      throw std::runtime_error("MATH_EXP expects number");
    break;
  }
  case Opcode::MATH_LOG: {
    Value v = popStack();
    if (std::holds_alternative<double>(v))
      pushStack(std::log(std::get<double>(v)));
    else
      throw std::runtime_error("MATH_LOG expects number");
    break;
  }
  case Opcode::MATH_LOG10: {
    Value v = popStack();
    if (std::holds_alternative<double>(v))
      pushStack(std::log10(std::get<double>(v)));
    else
      throw std::runtime_error("MATH_LOG10 expects number");
    break;
  }
  case Opcode::MATH_ABS: {
    Value v = popStack();
    if (std::holds_alternative<double>(v))
      pushStack(std::abs(std::get<double>(v)));
    else if (std::holds_alternative<int64_t>(v))
      pushStack(std::abs(std::get<int64_t>(v)));
    else
      throw std::runtime_error("MATH_ABS expects number");
    break;
  }
  case Opcode::MATH_FLOOR: {
    Value v = popStack();
    double d = std::holds_alternative<double>(v) ? std::get<double>(v)
                                                 : (double)std::get<int64_t>(v);
    pushStack(std::floor(d));
    break;
  }
  case Opcode::MATH_CEIL: {
    Value v = popStack();
    double d = std::holds_alternative<double>(v) ? std::get<double>(v)
                                                 : (double)std::get<int64_t>(v);
    pushStack(std::ceil(d));
    break;
  }
  case Opcode::MATH_ROUND: {
    Value v = popStack();
    double d = std::holds_alternative<double>(v) ? std::get<double>(v)
                                                 : (double)std::get<int64_t>(v);
    pushStack(std::round(d));
    break;
  }
  case Opcode::MATH_TRUNC: {
    Value v = popStack();
    double d = std::holds_alternative<double>(v) ? std::get<double>(v)
                                                 : (double)std::get<int64_t>(v);
    pushStack(std::trunc(d));
    break;
  }
  case Opcode::MATH_CBRT: {
    Value v = popStack();
    double d = std::holds_alternative<double>(v) ? std::get<double>(v)
                                                 : (double)std::get<int64_t>(v);
    pushStack(std::cbrt(d));
    break;
  }
  case Opcode::MATH_MIN: {
    Value b = popStack();
    Value a = popStack();
    double da = std::holds_alternative<double>(a)
                    ? std::get<double>(a)
                    : (double)std::get<int64_t>(a);
    double db = std::holds_alternative<double>(b)
                    ? std::get<double>(b)
                    : (double)std::get<int64_t>(b);
    pushStack(std::fmin(da, db));
    break;
  }
  case Opcode::MATH_MAX: {
    Value b = popStack();
    Value a = popStack();
    double da = std::holds_alternative<double>(a)
                    ? std::get<double>(a)
                    : (double)std::get<int64_t>(a);
    double db = std::holds_alternative<double>(b)
                    ? std::get<double>(b)
                    : (double)std::get<int64_t>(b);
    pushStack(std::fmax(da, db));
    break;
  }

  // Console Intrinsics
  case Opcode::CONSOLE_WRITE: {
    auto &output = outputStream();
    Value v = popStack();
    if (std::holds_alternative<std::string>(v)) {
      output << std::get<std::string>(v);
    } else if (std::holds_alternative<int64_t>(v)) {
      output << std::get<int64_t>(v);
    } else if (std::holds_alternative<double>(v)) {
      output << std::get<double>(v);
    }
    output.flush();
    break;
  }
  case Opcode::CONSOLE_WRITELN: {
    auto &output = outputStream();
    Value v = popStack();
    if (std::holds_alternative<std::string>(v)) {
      output << std::get<std::string>(v) << std::endl;
    } else if (std::holds_alternative<int64_t>(v)) {
      output << std::get<int64_t>(v) << std::endl;
    } else if (std::holds_alternative<double>(v)) {
      output << std::get<double>(v) << std::endl;
    }
    break;
  }

  // Time Intrinsics
  case Opcode::TIME_NOW: {
    pushStack(time_support::now_ms());
    break;
  }
  case Opcode::TIME_SLEEP: {
    Value v = popStack();
    if (!std::holds_alternative<int64_t>(v))
      throw std::runtime_error("TIME_SLEEP: expected an integer duration");
    time_support::sleep_ms(std::get<int64_t>(v));
    break;
  }

  case Opcode::CMP_EQ: {
    Value b = popStack();
    Value a = popStack();
    if (is_array_value(a) || is_array_value(b))
      throw std::runtime_error("CMP_EQ: comparison is not defined for array values");
    bool res = false;
    double numeric_a = 0.0;
    double numeric_b = 0.0;
    if (std::holds_alternative<int64_t>(a) &&
        std::holds_alternative<int64_t>(b)) {
      const std::int64_t left = std::get<int64_t>(a);
      const std::int64_t right = std::get<int64_t>(b);
      res = left == right;
    } else if (numeric_value(a, numeric_a) && numeric_value(b, numeric_b)) {
      res = numeric_a == numeric_b;
    } else if (std::holds_alternative<std::string>(a) &&
               std::holds_alternative<std::string>(b)) {
      res = std::get<std::string>(a) == std::get<std::string>(b);
    } else {
      throw std::runtime_error(
          "CMP_EQ: comparison is not defined for these runtime values");
    }
    pushStack(res ? 1 : 0);
  } break;
  case Opcode::CMP_NE: {
    Value b = popStack();
    Value a = popStack();
    if (is_array_value(a) || is_array_value(b))
      throw std::runtime_error("CMP_NE: comparison is not defined for array values");
    bool res = false;
    double numeric_a = 0.0;
    double numeric_b = 0.0;
    if (std::holds_alternative<int64_t>(a) &&
        std::holds_alternative<int64_t>(b)) {
      const std::int64_t left = std::get<int64_t>(a);
      const std::int64_t right = std::get<int64_t>(b);
      res = left != right;
    } else if (numeric_value(a, numeric_a) && numeric_value(b, numeric_b)) {
      res = numeric_a != numeric_b;
    } else if (std::holds_alternative<std::string>(a) &&
               std::holds_alternative<std::string>(b)) {
      res = std::get<std::string>(a) != std::get<std::string>(b);
    } else {
      throw std::runtime_error(
          "CMP_NE: comparison is not defined for these runtime values");
    }
    pushStack(res ? 1 : 0);
  } break;
  case Opcode::CMP_LT: {
    Value b = popStack();
    Value a = popStack();
    if (is_array_value(a) || is_array_value(b))
      throw std::runtime_error("CMP_LT: comparison is not defined for array values");
    bool res = false;
    double numeric_a = 0.0;
    double numeric_b = 0.0;
    if (std::holds_alternative<int64_t>(a) &&
        std::holds_alternative<int64_t>(b)) {
      const std::int64_t left = std::get<int64_t>(a);
      const std::int64_t right = std::get<int64_t>(b);
      res = left < right;
    } else if (numeric_value(a, numeric_a) && numeric_value(b, numeric_b)) {
      res = numeric_a < numeric_b;
    } else if (std::holds_alternative<std::string>(a) &&
               std::holds_alternative<std::string>(b)) {
      res = std::get<std::string>(a) < std::get<std::string>(b);
    } else {
      throw std::runtime_error(
          "CMP_LT: comparison is not defined for these runtime values");
    }
    pushStack(res ? 1 : 0);
  } break;
  case Opcode::CMP_LE: {
    Value b = popStack();
    Value a = popStack();
    if (is_array_value(a) || is_array_value(b))
      throw std::runtime_error("CMP_LE: comparison is not defined for array values");
    bool res = false;
    double numeric_a = 0.0;
    double numeric_b = 0.0;
    if (std::holds_alternative<int64_t>(a) &&
        std::holds_alternative<int64_t>(b)) {
      const std::int64_t left = std::get<int64_t>(a);
      const std::int64_t right = std::get<int64_t>(b);
      res = left <= right;
    } else if (numeric_value(a, numeric_a) && numeric_value(b, numeric_b)) {
      res = numeric_a <= numeric_b;
    } else if (std::holds_alternative<std::string>(a) &&
               std::holds_alternative<std::string>(b)) {
      res = std::get<std::string>(a) <= std::get<std::string>(b);
    } else {
      throw std::runtime_error(
          "CMP_LE: comparison is not defined for these runtime values");
    }
    pushStack(res ? 1 : 0);
  } break;
  case Opcode::CMP_GT: {
    Value b = popStack();
    Value a = popStack();
    if (is_array_value(a) || is_array_value(b))
      throw std::runtime_error("CMP_GT: comparison is not defined for array values");
    bool res = false;
    double numeric_a = 0.0;
    double numeric_b = 0.0;
    if (std::holds_alternative<int64_t>(a) &&
        std::holds_alternative<int64_t>(b)) {
      const std::int64_t left = std::get<int64_t>(a);
      const std::int64_t right = std::get<int64_t>(b);
      res = left > right;
    } else if (numeric_value(a, numeric_a) && numeric_value(b, numeric_b)) {
      res = numeric_a > numeric_b;
    } else if (std::holds_alternative<std::string>(a) &&
               std::holds_alternative<std::string>(b)) {
      res = std::get<std::string>(a) > std::get<std::string>(b);
    } else {
      throw std::runtime_error(
          "CMP_GT: comparison is not defined for these runtime values");
    }
    pushStack(res ? 1 : 0);
  } break;
  case Opcode::CMP_GE: {
    Value b = popStack();
    Value a = popStack();
    if (is_array_value(a) || is_array_value(b))
      throw std::runtime_error("CMP_GE: comparison is not defined for array values");
    bool res = false;
    double numeric_a = 0.0;
    double numeric_b = 0.0;
    if (std::holds_alternative<int64_t>(a) &&
        std::holds_alternative<int64_t>(b)) {
      const std::int64_t left = std::get<int64_t>(a);
      const std::int64_t right = std::get<int64_t>(b);
      res = left >= right;
    } else if (numeric_value(a, numeric_a) && numeric_value(b, numeric_b)) {
      res = numeric_a >= numeric_b;
    } else if (std::holds_alternative<std::string>(a) &&
               std::holds_alternative<std::string>(b)) {
      res = std::get<std::string>(a) >= std::get<std::string>(b);
    } else {
      throw std::runtime_error(
          "CMP_GE: comparison is not defined for these runtime values");
    }
    pushStack(res ? 1 : 0);
  } break;
  case Opcode::JMP_IF_NOT: {
    Value cond = popStack();
    if (std::holds_alternative<int64_t>(cond) && std::get<int64_t>(cond) == 0) {
      pc_ = labels_.at(instr.args[0]) - 1; // since ++pc_ after
    }
  } break;
  case Opcode::JMP_IF: {
    Value cond = popStack();
    if (std::holds_alternative<int64_t>(cond) && std::get<int64_t>(cond) != 0) {
      pc_ = labels_.at(instr.args[0]) - 1;
    }
  } break;
  case Opcode::ADD:
  case Opcode::SUB:
  case Opcode::MUL:
  case Opcode::DIV:
  case Opcode::MOD:
  case Opcode::NEG:
  case Opcode::BIT_AND:
  case Opcode::BIT_OR:
  case Opcode::BIT_XOR:
  case Opcode::SHL:
  case Opcode::SHR: {
    Value b = instr.op == Opcode::NEG ? Value(int64_t(0)) : popStack();
    Value a = popStack();
    // Only untyped historical ADD can denote array concatenation. Typed
    // integer arithmetic must never mistake an integer for a heap handle.
    if (instr.op == Opcode::ADD && instr.args.empty() &&
        std::holds_alternative<ArrayHandle>(a) &&
        std::holds_alternative<ArrayHandle>(b)) {
      const auto left = heap_.find(std::get<ArrayHandle>(a).address);
      const auto right = heap_.find(std::get<ArrayHandle>(b).address);
      if (left != heap_.end() && right != heap_.end() &&
          left->second.type_name == "array" && right->second.type_name == "array") {
        HeapBlock result;
        result.type_name = "array";
        result.element_type = left->second.element_type == right->second.element_type
                                  ? left->second.element_type : std::string{};
        result.data = left->second.data;
        result.data.insert(result.data.end(), right->second.data.begin(),
                           right->second.data.end());
        result.element_count = result.data.size();
        const auto pointer = next_ptr_;
        next_ptr_ += result.element_count == 0 ? 8 : result.element_count * 8;
        storeHeapBlock(pointer, std::move(result));
        pushStack(ArrayHandle{pointer});
        break;
      }
    }
    pushStack(scalar_arithmetic(instr, a, b));
  } break;
  case Opcode::JMP:
    pc_ = labels_.at(instr.args[0]) - 1;
    break;
  case Opcode::LABEL:
    if (instr.is_function_end && !call_stack_.empty() &&
        !call_stack_.back().return_type.empty())
      throw std::runtime_error("function '" + call_stack_.back().fn_name +
                               "' falls through without RET");
    break;
  // Arithmetic
  case Opcode::PTR_ADD:
  case Opcode::PTR_SUB: {
    Value offset_value = popStack();
    Value pointer_value = popStack();
    if (!std::holds_alternative<int64_t>(pointer_value) ||
        !std::holds_alternative<int64_t>(offset_value)) {
      throw std::runtime_error(
          instr.op == Opcode::PTR_ADD
              ? "PTR_ADD requires an integer pointer and offset"
              : "PTR_SUB requires an integer pointer and offset");
    }

    const auto pointer = std::get<int64_t>(pointer_value);
    const auto offset = std::get<int64_t>(offset_value);
    const auto location = findHeapPointer(pointer, true);
    if (!location) {
      pushStack(int64_t(0));
      break;
    }

    const auto moved =
        moveHeapPointer(*location, offset, instr.op == Opcode::PTR_SUB);
    pushStack(moved.value_or(0));
  } break;
  case Opcode::NOT: {
    Value a = popStack();
    if (std::holds_alternative<int64_t>(a)) {
      pushStack(std::get<int64_t>(a) == 0 ? (int64_t)1 : (int64_t)0);
    } else {
      throw std::runtime_error("NOT requires bool/int operand");
    }
  } break;
  case Opcode::REF_LOCAL: {
    // REF_LOCAL var_name - Create a reference to a local variable
    const std::string var_name = instr.args.empty() ? "" : instr.args[0];
    // Resolve like LOAD_LOCAL: lexical local or module global, never a local
    // in an unrelated caller frame. This retains existing shared StructValue
    // behavior; primitive references are still value copies, not typed loans.
    if (!hasLocal(var_name) && !hasGlobal(var_name))
      throw std::runtime_error(
          "REF_LOCAL: variable not found in current frame or globals: " +
          var_name);
    auto value = getLocal(var_name);
    if (auto *object = std::get_if<StructValue>(&value); object && class_metadata_ &&
        find_nil_class(*class_metadata_, object->static_class_view))
      object->static_class_view = "ref<" + object->static_class_view + ">";
    pushStack(value);
  } break;
  case Opcode::PUSH_FN_PTR:
    // Stub: push function name as string
    pushStack(instr.args[0]);
    break;
  // Struct operations
  case Opcode::NEW_STRUCT: {
    StructValue sv;
    sv.type_name = instr.args[0];
    if (class_metadata_) if (const auto *klass = find_nil_class(*class_metadata_, sv.type_name)) {
      if (klass->is_abstract) throw std::runtime_error("NEW_STRUCT cannot construct an abstract class");
      sv.static_class_view = sv.type_name;
    }
    pushStack(sv);
  } break;
  case Opcode::GET_FIELD: {
    std::string field_name = instr.args[0];
    Value sv = popStack();
    if (std::holds_alternative<StructValue>(sv)) {
      auto &s = std::get<StructValue>(sv);
      const auto field_type = classFieldType(s, field_name);
      if (field_type == "anything") {
        const auto boxed = s.anything_fields().find(field_name);
        if (boxed == s.anything_fields().end() || !boxed->second.box)
          throw std::runtime_error("GET_FIELD: anything field is uninitialized");
        pushStack(boxed->second);
        break;
      }
      if (const auto array = s.array_fields().find(field_name);
          array != s.array_fields().end()) {
        pushStack(array->second);
        break;
      }
      // Check local int fields
      auto it = s.fields().find(field_name);
      if (it != s.fields().end()) {
        pushStack(it->second);
      } else {
        // Check string fields
        auto it2 = s.string_fields().find(field_name);
        if (it2 != s.string_fields().end()) {
          pushStack(it2->second);
        } else {
          // Check f64 fields
          auto it3 = s.double_fields().find(field_name);
          if (it3 != s.double_fields().end()) {
            pushStack(it3->second);
          } else {
            // Check pointer fields
            auto it4 = s.struct_fields().find(field_name);
            if (it4 != s.struct_fields().end()) {
              pushStack(*(it4->second));
            } else {
              // Check enum fields (e.g. option<T>, result<T,E> stored in struct)
              auto it5 = s.enum_fields().find(field_name);
              if (it5 != s.enum_fields().end()) {
                pushStack(it5->second);
              } else {
                pushStack((int64_t)0); // default value
              }
            }
          }
        }
      }
    } else {
      // Debug: print call stack and stack state before throwing
      std::cerr << "[DEBUG] GET_FIELD failed. Field: " << field_name
                << ", Type Index: " << sv.index() << "\n";
      std::cerr << "[DEBUG] Call stack (" << call_stack_.size() << " frames):\n";
      for (int _ci = (int)call_stack_.size() - 1; _ci >= 0; --_ci) {
        std::cerr << "  [" << _ci << "] " << call_stack_[_ci].fn_name << "\n";
      }
      std::cerr << "[DEBUG] Stack size: " << stack_.size() << ". Top 15 values:\n";
      int _show = (int)stack_.size() < 15 ? (int)stack_.size() : 15;
      for (int _si = (int)stack_.size() - 1; _si >= (int)stack_.size() - _show; --_si) {
        const Value &_v = stack_[_si];
        std::cerr << "  [" << _si << "] type=" << _v.index();
        if (std::holds_alternative<int64_t>(_v)) std::cerr << " val=" << std::get<int64_t>(_v);
        else if (std::holds_alternative<std::string>(_v)) std::cerr << " val=\"" << std::get<std::string>(_v) << "\"";
        else if (std::holds_alternative<StructValue>(_v)) std::cerr << " (StructValue:" << std::get<StructValue>(_v).type_name << ")";
        std::cerr << "\n";
      }
      throw std::runtime_error(
          "GET_FIELD on non-struct. Type Index: " + std::to_string(sv.index()) +
          ", Field: " + field_name);
    }
  } break;
  case Opcode::SET_FIELD: {
    std::string field_name = instr.args[0];
    Value val = popStack();
    if (availableStackValues() == 0)
      throw std::runtime_error("SET_FIELD: empty stack");
    Value &sv_ref = stack_.back();

    if (std::holds_alternative<StructValue>(sv_ref)) {
      auto &s = std::get<StructValue>(sv_ref);
      const auto field_type = classFieldType(s, field_name);
      if (!field_type.empty()) validateClassValue(val, field_type);
      if (field_type == "anything")
        validate_tuple_value(validate_tuple_value, val, field_type, "SET_FIELD", 0);
      if (std::holds_alternative<BoxedValue>(val) && field_type != "anything")
        throw std::runtime_error("SET_FIELD: boxed value requires an anything field");
      if (field_type == "anything") {
        s.anything_fields()[field_name] = std::get<BoxedValue>(val);
        break;
      }
      if (!std::holds_alternative<ArrayHandle>(val))
        s.array_fields().erase(field_name);

      if (const auto *array = std::get_if<ArrayHandle>(&val)) {
        s.fields().erase(field_name);
        s.array_fields()[field_name] = *array;
      } else if (std::holds_alternative<int64_t>(val)) {
        s.array_fields().erase(field_name);
        s.fields()[field_name] = std::get<int64_t>(val);
      } else if (std::holds_alternative<std::string>(val)) {
        s.string_fields()[field_name] = std::get<std::string>(val);
      } else if (std::holds_alternative<double>(val)) {
        s.double_fields()[field_name] = std::get<double>(val);
      } else if (std::holds_alternative<StructValue>(val)) {
        s.struct_fields()[field_name] =
            std::make_shared<StructValue>(std::get<StructValue>(val));
      } else if (std::holds_alternative<EnumValue>(val)) {
        s.enum_fields()[field_name] = std::get<EnumValue>(val);
      } else {
        std::cerr << "[nilinterpreter:error] SET_FIELD unsupported value type: "
                  << val.index() << "\n";
        throw std::runtime_error("SET_FIELD: unsupported value type");
      }
    } else {
      throw std::runtime_error("SET_FIELD on non-struct: field=" + field_name +
                               " top_type=" + std::to_string(sv_ref.index()));
    }
  } break;
  case Opcode::SET_FIELD_PTR: {
    // SET_FIELD_PTR: stack = [..., ptr, val] — write val into (*ptr).field
    // ptr is an int64_t heap address pointing to a StructValue
    std::string field_name = instr.args[0];
    Value val = popStack();
    Value ptr_val = popStack();
    if (!std::holds_alternative<int64_t>(ptr_val)) {
      throw std::runtime_error("SET_FIELD_PTR: expected pointer (int64), got type " +
                               std::to_string(ptr_val.index()));
    }
    int64_t ptr = std::get<int64_t>(ptr_val);

    // Find the heap block containing this pointer
    bool found = false;
    for (auto &[base_ptr, block] : heap_) {
      if (block.compact_bytes()) continue;
      const bool byte_block = is_byte_heap_type(block.type_name);
      int64_t end_ptr = base_ptr + static_cast<int64_t>(
                                       byte_block ? block.element_count
                                                  : block.element_count * 8U);
      if (ptr >= base_ptr && ptr < end_ptr) {
        size_t index = static_cast<size_t>((ptr - base_ptr) / 8);
        if (index < block.data.size()) {
          Value &slot = block.data[index];
          if (std::holds_alternative<StructValue>(slot)) {
            auto &s = std::get<StructValue>(slot);
            const auto field_type = classFieldType(s, field_name);
            if (!field_type.empty()) validateClassValue(val, field_type);
            if (field_type == "anything") {
              validate_tuple_value(validate_tuple_value, val, field_type, "SET_FIELD_PTR", 0);
              s.anything_fields()[field_name] = std::get<BoxedValue>(val);
              found = true;
              break;
            }
            if (std::holds_alternative<BoxedValue>(val))
              throw std::runtime_error("SET_FIELD_PTR: boxed value requires an anything field");
            if (!std::holds_alternative<ArrayHandle>(val))
              s.array_fields().erase(field_name);
            if (const auto *array = std::get_if<ArrayHandle>(&val)) {
              s.fields().erase(field_name);
              s.array_fields()[field_name] = *array;
            } else if (std::holds_alternative<int64_t>(val)) {
              s.fields()[field_name] = std::get<int64_t>(val);
            } else if (std::holds_alternative<std::string>(val)) {
              s.string_fields()[field_name] = std::get<std::string>(val);
            } else if (std::holds_alternative<double>(val)) {
              s.double_fields()[field_name] = std::get<double>(val);
            } else if (std::holds_alternative<StructValue>(val)) {
              s.struct_fields()[field_name] =
                  std::make_shared<StructValue>(std::get<StructValue>(val));
            } else if (std::holds_alternative<EnumValue>(val)) {
              s.enum_fields()[field_name] = std::get<EnumValue>(val);
            } else {
              throw std::runtime_error("SET_FIELD_PTR: unsupported value type " +
                                       std::to_string(val.index()));
            }
          } else {
            throw std::runtime_error("SET_FIELD_PTR: heap slot is not a StructValue at ptr " +
                                     std::to_string(ptr));
          }
          found = true;
        }
        break;
      }
    }
    if (!found) {
      std::cerr << "[nilinterpreter] SET_FIELD_PTR: pointer " << ptr
                << " not in any heap block\n";
    }
  } break;
  // Array operations
  case Opcode::PARALLEL_MAP: {
    if (instr.args.size() != 3 || !is_parallel_scalar(instr.args[1]) ||
        !is_parallel_scalar(instr.args[2]))
      throw std::runtime_error("PARALLEL_MAP: invalid scalar worker contract");
    const auto source_value = popStack();
    const auto *source_handle = std::get_if<ArrayHandle>(&source_value);
    if (!source_handle) throw std::runtime_error("PARALLEL_MAP: expected typed input array");
    const auto source = heap_.find(source_handle->address);
    if (source == heap_.end() || source->second.type_name != "array" ||
        canonical_array_scalar(source->second.element_type) != instr.args[1])
      throw std::runtime_error("PARALLEL_MAP: input array type does not match worker");
    const auto count = source->second.data.size();
    (void)parallel_support::worker_count(count);
    // CPU availability can change between allocation and thread creation.
    // Reserve every permitted slot rather than trusting a second hardware
    // concurrency query to equal the first one.
    const auto slots = std::min(count, parallel_support::maximum_threads);
    const auto inputs = source->second.data;
    HeapBlock block;
    block.type_name = "array";
    block.element_type = instr.args[2];
    block.element_count = count;
    block.data.resize(count);
    std::vector<std::unique_ptr<VM>> workers;
    workers.reserve(slots);
    for (std::size_t index = 0; index < slots; ++index) {
      auto worker = std::make_unique<VM>();
      // A scalar worker is part of the parent invocation, never a separate
      // report owner. Worker implementation allocations are outside VM heap
      // block coverage; the parent records the resulting array below.
      worker->memory_profile_allowed_ = false;
      worker->setMemoryMode(memory_mode_);
      worker->setProcessExitTrapping(true);
      worker->loadProgram(program_, constants_);
      workers.push_back(std::move(worker));
    }
    parallel_support::for_each(count, [&](std::size_t slot, std::size_t index) {
      auto &worker = *workers[slot];
      worker.resetRuntimeState("<root>");
      const auto &input = inputs[index];
      if ((instr.args[1] == "f64") != std::holds_alternative<double>(input) ||
          (instr.args[1] != "f64" && !std::holds_alternative<int64_t>(input)))
        throw std::runtime_error("input does not contain the required scalar type");
      worker.pushValue(input);
      worker.callFunction(instr.args[0], 1);
      if (worker.stack_.size() != 1)
        throw std::runtime_error("worker did not return one scalar result");
      block.data[index] = canonical_pointer_value(block, worker.stack_.back(), "PARALLEL_MAP");
    });
    const auto extent = std::max<std::uint64_t>(count, 1) * 8U;
    if (next_ptr_ < 0 || extent > static_cast<std::uint64_t>(
            std::numeric_limits<int64_t>::max() - next_ptr_))
      throw std::runtime_error("PARALLEL_MAP: result allocation is too large");
    const int64_t handle = next_ptr_;
    next_ptr_ += static_cast<int64_t>(extent);
    storeHeapBlock(handle, std::move(block));
    pushStack(ArrayHandle{handle});
    break;
  }
  case Opcode::NEW_ARRAY: {
    int64_t size = 0;
    if (!instr.args.empty()) {
      size = std::stoll(instr.args[0]);
    } else if (availableStackValues() != 0 &&
               std::holds_alternative<int64_t>(stack_.back())) {
      // Size might be on stack
      size = std::get<int64_t>(popStack());
    }
    if (size < 0)
      throw std::runtime_error("NEW_ARRAY: size must not be negative");
    const auto count = static_cast<std::uint64_t>(size);
    const auto extent = std::max<std::uint64_t>(count, 1) * 8U;
    if (count > static_cast<std::uint64_t>(
                    std::numeric_limits<std::size_t>::max()) / sizeof(Value) ||
        count > static_cast<std::uint64_t>(
                    std::numeric_limits<std::int64_t>::max()) / 8U ||
        next_ptr_ < 0 || extent > static_cast<std::uint64_t>(
                                    std::numeric_limits<std::int64_t>::max() -
                                    next_ptr_))
      throw std::runtime_error("NEW_ARRAY: requested allocation is too large");
    if (memory_mode_ == MemoryMode::SAFE_GC && gc_critical_depth_ == 0 &&
        ++alloc_count_ >= gc_threshold_)
      gcCollect();
    // Match native NEW_ARRAY and source array literals: an array is a mutable
    // heap handle, not a value copy whose SET_INDEX update would be discarded.
    HeapBlock block;
    block.type_name = "array";
    block.element_type = "i64";
    block.element_count = static_cast<std::size_t>(size);
    block.data.resize(static_cast<std::size_t>(size), int64_t(0));
    const int64_t ptr = next_ptr_;
    next_ptr_ += static_cast<int64_t>(extent);
    storeHeapBlock(ptr, std::move(block));
    pushStack(ArrayHandle{ptr});
  } break;
  case Opcode::NEW_ARRAY_LITERAL: {
    // NEW_ARRAY_LITERAL count
    int64_t count = 0;
    if (!instr.args.empty())
      count = std::stol(instr.args[0]);

    // Auto-GC check
    if (memory_mode_ == MemoryMode::SAFE_GC && gc_critical_depth_ == 0) {
      alloc_count_++;
      if (alloc_count_ >= gc_threshold_) {
        gcCollect();
      }
    }

    HeapBlock block;
    block.type_name = "array";
    block.element_type = instr.args.size() >= 2 ? instr.args[1] : "any";
    validate_array_element_schema(validate_array_element_schema,
        block.element_type, "NEW_ARRAY_LITERAL", 0);
    block.element_count = count;
    block.data.resize(count);

    // Pop items in reverse order
    for (int64_t i = count - 1; i >= 0; --i) {
      Value v = popStack();
      // Preserve Ny text and floating values, checking concrete element
      // metadata before they can enter mutable typed storage.
      block.data[i] = canonical_pointer_value(block, v, "NEW_ARRAY_LITERAL");
    }

    int64_t ptr = next_ptr_;
    // Always advance by at least 8 bytes so empty arrays get unique handles
    next_ptr_ += (count > 0 ? count : 1) * 8;
    storeHeapBlock(ptr, std::move(block));
    pushStack(ArrayHandle{ptr});
  } break;
  case Opcode::GET_INDEX: {
    Value idx_val = popStack();
    Value arr_val = popStack();
    if (std::holds_alternative<ArrayValue>(arr_val) &&
        std::holds_alternative<int64_t>(idx_val)) {
      auto &arr = std::get<ArrayValue>(arr_val);
      int64_t idx = std::get<int64_t>(idx_val);
      if (idx >= 0 && idx < (int64_t)arr.elements.size()) {
        pushStack(array_elem_to_value(arr.elements[idx]));
      } else {
        bounds_fault("read from", idx, arr.elements.size());
        pushStack((int64_t)0); // specified out-of-bounds default
      }
    } else if ((std::holds_alternative<ArrayHandle>(arr_val) ||
                std::holds_alternative<int64_t>(arr_val)) &&
               std::holds_alternative<int64_t>(idx_val)) {
      const auto *array = std::get_if<ArrayHandle>(&arr_val);
      int64_t ptr = array ? array->address : std::get<int64_t>(arr_val);
      int64_t idx = std::get<int64_t>(idx_val);

      Value value = (int64_t)0;

      const auto exact = heap_.find(ptr);
      if (array && exact != heap_.end() && exact->second.is_array()) {
        if (idx >= 0 &&
            static_cast<std::size_t>(idx) < exact->second.array_size())
          value = canonical_pointer_value(exact->second,
              exact->second.array_get(static_cast<std::size_t>(idx)), "GET_INDEX");
        else {
          bounds_fault("read from", idx, exact->second.array_size());
          value = array_default_value(exact->second);
        }
      } else if (const auto current = findHeapPointer(ptr, true)) {
        const auto moved = moveHeapPointer(*current, idx, false);
        if (moved) {
          const auto target_index = static_cast<std::size_t>(
              (static_cast<std::uint64_t>(*moved) -
               static_cast<std::uint64_t>(current->base)) /
              current->stride);
          HeapBlock &block = *current->block;
          if (is_byte_heap_type(block.type_name) &&
              target_index < block.byte_data.size()) {
            value = static_cast<int64_t>(
                static_cast<unsigned char>(block.byte_data[target_index]));
          } else if (target_index < block.data.size()) {
            value = block.data[target_index];
          }
        }
      }
      pushStack(value);
    } else {
      throw std::runtime_error("GET_INDEX type mismatch");
    }
  } break;
  case Opcode::SET_INDEX: {
    Value val = popStack();
    Value idx_val = popStack();
    // Index assignment consumes all three operands, just like native NIL.
    // Unlike SET_FIELD (which returns its updated value for a store-back),
    // SET_INDEX mutates an array/pointer handle and produces no result.
    Value arr_ref = popStack();
    if (std::holds_alternative<ArrayValue>(arr_ref)) {
      throw std::runtime_error(
          "SET_INDEX: legacy value-array writes are unsupported; use a heap "
          "array handle");
    } else if ((std::holds_alternative<ArrayHandle>(arr_ref) ||
                std::holds_alternative<int64_t>(arr_ref)) &&
               std::holds_alternative<int64_t>(idx_val)) {
      const auto *array = std::get_if<ArrayHandle>(&arr_ref);
      int64_t ptr = array ? array->address : std::get<int64_t>(arr_ref);
      int64_t idx = std::get<int64_t>(idx_val);

      const auto exact = heap_.find(ptr);
      if (array && exact != heap_.end() && exact->second.is_array()) {
        if (idx >= 0 &&
            static_cast<std::size_t>(idx) < exact->second.array_size())
          exact->second.array_set(static_cast<std::size_t>(idx),
              canonical_pointer_value(exact->second, val, "SET_INDEX"));
        else
          bounds_fault("write to", idx, exact->second.array_size()); // then dropped, as specified
      } else if (const auto current = findHeapPointer(ptr, true)) {
        const auto moved = moveHeapPointer(*current, idx, false);
        if (moved) {
          const auto target_index = static_cast<std::size_t>(
              (static_cast<std::uint64_t>(*moved) -
               static_cast<std::uint64_t>(current->base)) /
              current->stride);
          HeapBlock &block = *current->block;
          if (is_byte_heap_type(block.type_name) &&
              target_index < block.byte_data.size()) {
            const auto integer = std::get<int64_t>(
                canonical_pointer_value(block, val, "SET_INDEX"));
            block.byte_data[target_index] =
                static_cast<char>(static_cast<unsigned char>(integer));
          } else if (target_index < block.data.size()) {
            block.data[target_index] =
                canonical_pointer_value(block, val, "SET_INDEX");
          }
        }
      }
    } else {
      throw std::runtime_error("SET_INDEX type mismatch");
    }
  } break;
  case Opcode::LEN: {
    Value arr_val = popStack();
    if (std::holds_alternative<ArrayValue>(arr_val)) {
      pushStack((int64_t)std::get<ArrayValue>(arr_val).elements.size());
    } else if (std::holds_alternative<std::string>(arr_val)) {
      pushStack((int64_t)std::get<std::string>(arr_val).length());
    } else if (std::holds_alternative<ArrayHandle>(arr_val)) {
      int64_t ptr = std::get<ArrayHandle>(arr_val).address;
      int64_t size = 0;
      if (heap_.count(ptr)) {
        size = static_cast<int64_t>(heap_[ptr].element_count);
      }
      pushStack(size);
    } else {
      pushStack((int64_t)0);
    }
  } break;
  // Enum
  case Opcode::NEW_VARIANT: {
    int arg_count = std::stoi(instr.args[1]);
    EnumValue ev;
    ev.variant_name = canonical_variant_name(instr.args[0]);
    if (instr.args.size() >= 3)
      ev.type_name = canonical_array_type(instr.args[2]);

    // Pop payload arguments in reverse order and store them
    std::vector<EnumPayload> payloads;
    for (int i = 0; i < arg_count; ++i) {
      Value v = popStack();
      if (std::holds_alternative<std::string>(v)) {
        payloads.push_back(std::get<std::string>(v));
      } else if (std::holds_alternative<int64_t>(v)) {
        payloads.push_back(std::get<int64_t>(v));
      } else if (const auto *array = std::get_if<ArrayHandle>(&v)) {
        payloads.push_back(*array);
      } else if (std::holds_alternative<double>(v)) {
        payloads.push_back(std::get<double>(v));
      } else if (std::holds_alternative<StructValue>(v)) {
        payloads.push_back(std::get<StructValue>(v));
      } else if (const auto *boxed = std::get_if<BoxedValue>(&v)) {
        validate_tuple_value(validate_tuple_value, v, "anything", "NEW_VARIANT", 0);
        payloads.push_back(*boxed);
      } else if (std::holds_alternative<EnumValue>(v)) {
        payloads.push_back(
            std::make_shared<EnumValue>(std::get<EnumValue>(v)));
      } else {
        payloads.push_back((int64_t)0); // Default for unsupported types
      }
    }
    // Reverse to get correct order (args were popped in reverse)
    std::reverse(payloads.begin(), payloads.end());
    ev.payloads = std::move(payloads);

    if (instr.args.size() == 4 && requires_provenance(instr.args[2]))
      validate_provenance_enum(Value(ev), instr.args[2], instr.args[3],
                               static_cast<std::size_t>(arg_count), "NEW_VARIANT");

    pushStack(ev);
  } break;
  case Opcode::IS_VARIANT: {
    Value v = popStack();

    bool match = false;

    // Check EnumValue type first (new proper enum handling)
    if (std::holds_alternative<EnumValue>(v)) {
      match = canonical_variant_name(std::get<EnumValue>(v).variant_name) ==
              canonical_variant_name(instr.args[0]);
    }
    // Legacy: also check string values for backward compatibility
    else if (std::holds_alternative<std::string>(v)) {
      match = canonical_variant_name(std::get<std::string>(v)) ==
              canonical_variant_name(instr.args[0]);
    }

    pushStack(match ? 1 : 0);
  } break;
  case Opcode::UNWRAP_VARIANT: {
    // UNWRAP_VARIANT count - Pop enum value and push its payloads
    int payload_count = instr.args.empty() ? 0 : std::stoi(instr.args[0]);
    Value v = popStack();

    if (instr.args.size() == 3 &&
        (requires_provenance(instr.args[1]) || requires_provenance(instr.args[2])))
      validate_provenance_enum(v, instr.args[1], instr.args[2],
                               static_cast<std::size_t>(payload_count), "UNWRAP_VARIANT");

    if (std::holds_alternative<EnumValue>(v)) {
      const auto &ev = std::get<EnumValue>(v);
      // Push payloads onto stack (in order, up to payload_count)
      for (int i = 0; i < payload_count && i < (int)ev.payloads.size(); ++i) {
        const auto &p = ev.payloads[i];
        if (std::holds_alternative<std::string>(p)) {
          pushStack(std::get<std::string>(p));
        } else if (std::holds_alternative<int64_t>(p)) {
          pushStack(std::get<int64_t>(p));
        } else if (const auto *array = std::get_if<ArrayHandle>(&p)) {
          pushStack(*array);
        } else if (std::holds_alternative<double>(p)) {
          pushStack(std::get<double>(p));
        } else if (std::holds_alternative<StructValue>(p)) {
          pushStack(std::get<StructValue>(p));
        } else if (const auto *boxed = std::get_if<BoxedValue>(&p)) {
          if (!boxed->box) throw std::runtime_error("UNWRAP_VARIANT: anything payload is uninitialized");
          pushStack(*boxed);
        } else if (std::holds_alternative<std::shared_ptr<EnumValue>>(p)) {
          const auto &nested = std::get<std::shared_ptr<EnumValue>>(p);
          if (!nested)
            throw std::runtime_error(
                "UNWRAP_VARIANT: nested enum payload is null");
          pushStack(*nested);
        }
      }
    }
    // If not EnumValue, do nothing (backward compatible with string-only enums)
  } break;
  // String
  case Opcode::STR_CONCAT: {
    Value b = popStack();
    Value a = popStack();
    std::string sa;
    if (std::holds_alternative<std::string>(a))
      sa = std::get<std::string>(a);
    else if (std::holds_alternative<double>(a))
      sa = std::to_string(std::get<double>(a));
    else if (std::holds_alternative<int64_t>(a))
      sa = std::to_string(std::get<int64_t>(a));
    else
      sa = "<?>";

    std::string sb;
    if (std::holds_alternative<std::string>(b))
      sb = std::get<std::string>(b);
    else if (std::holds_alternative<double>(b))
      sb = std::to_string(std::get<double>(b));
    else if (std::holds_alternative<int64_t>(b))
      sb = std::to_string(std::get<int64_t>(b));
    else
      sb = "<?>";
    pushStack(sa + sb);
  } break;
  case Opcode::TO_STRING: {
    Value a = popStack();
    if (instr.args.size() > 1 ||
        (!instr.args.empty() && !supports_scalar_text(instr.args[0])))
      throw std::runtime_error("TO_STRING requires a supported scalar source type");
    const auto type = instr.args.empty() ? "" : scalar_text_type(instr.args[0]);
    if (const auto *integer = std::get_if<int64_t>(&a);
        integer && (type.empty() || type == "bool" || type == "i32" ||
                    type == "i64" || type == "u8" || type == "u16" ||
                    type == "u32" || type == "u64")) {
      if (type == "bool" && *integer != 0 && *integer != 1)
        throw std::runtime_error("TO_STRING: boolean values must be exactly 0 or 1");
      if (type == "bool")
        pushStack(std::string(*integer ? "true" : "false"));
      else if (type == "u8")
        pushStack(scalar_text_unsigned(*integer, 8));
      else if (type == "u16")
        pushStack(scalar_text_unsigned(*integer, 16));
      else if (type == "u32")
        pushStack(scalar_text_unsigned(*integer, 32));
      else if (type == "u64")
        pushStack(scalar_text_unsigned(*integer, 64));
      else
        pushStack(scalar_text(*integer));
    } else if (const auto *floating = std::get_if<double>(&a);
               floating && (type.empty() || type == "f64" || type == "f32")) {
      if (type == "f32" && !binary32_is_canonical(*floating))
        throw std::runtime_error("TO_STRING operand does not match its f32 source type");
      pushStack(scalar_text(*floating));
    } else if (std::holds_alternative<std::string>(a) &&
               (type.empty() || type == "text")) {
      pushStack(a);
    } else
      throw std::runtime_error("TO_STRING operand does not match its scalar source type");
  } break;
  case Opcode::CAST: {
    if (instr.args.size() != 1 || instr.args[0].empty())
      throw std::runtime_error("CAST: exactly one nonempty target type is required");
    std::string target_type = instr.args[0];
    if (target_type == "int")
      target_type = "i32";
    Value v = popStack();
    if (class_metadata_ && (find_nil_class(*class_metadata_, target_type) ||
        (std::holds_alternative<StructValue>(v) &&
         find_nil_class(*class_metadata_, std::get<StructValue>(v).type_name))))
      throw std::runtime_error("CAST cannot fabricate or erase class provenance");

    if (target_type == "i8" || target_type == "i16" ||
        target_type == "isize" || target_type == "usize" ||
        target_type == "char" ||
        target_type == "float" || target_type == "double") {
      throw std::runtime_error("CAST: unsupported scalar target '" + target_type +
                               "'; supported targets are bool, i32, i64, u8, u16, u32, u64, f32, f64");
    }
    const auto floating_integer_word = [](double value) -> int64_t {
      // INT64_MAX rounds up to 2^63 as a double, so the upper comparison must
      // be exclusive. Ordered bounds also reject NaN and both infinities.
      constexpr double minimum = -9223372036854775808.0;
      constexpr double limit = 9223372036854775808.0;
      if (!std::isfinite(value) || value < minimum || value >= limit)
        throw std::runtime_error(
            "CAST: floating-point value is non-finite or outside i64 range");
      return static_cast<int64_t>(value); // finite, in range, truncates to zero
    };
    const auto signed_low_word = [](int64_t value) -> int64_t {
      const std::uint64_t low = static_cast<std::uint64_t>(value) & 0xffffffffULL;
      return low >= 0x80000000ULL ? static_cast<int64_t>(low) - 0x100000000LL
                                  : static_cast<int64_t>(low);
    };
    const auto integer_word = [&]() -> int64_t {
      if (std::holds_alternative<int64_t>(v))
        return std::get<int64_t>(v);
      if (std::holds_alternative<double>(v))
        return floating_integer_word(std::get<double>(v));
      if (std::holds_alternative<std::string>(v)) {
        const auto parsed = parse_signed_integer(std::get<std::string>(v), 10,
                                                 false);
        if (!parsed.ok)
          throw std::runtime_error(
              "CAST: text is not a complete decimal i64 value");
        return parsed.value;
      }
      throw std::runtime_error("CAST: value cannot be converted to '" +
                               target_type + "'");
    };

    // The unsigned widths are value conversions, not range assertions: retain
    // the low N bits on every route before the value reaches an array, pointer,
    // or file boundary.  This is what makes a u32 word wrap at 2^32 instead of
    // trapping or sign-extending, which is the behaviour fixed-width crypto
    // arithmetic depends on (NIL-0180).
    if (target_type == "u8") {
      pushStack(static_cast<int64_t>(static_cast<std::uint8_t>(integer_word())));
    }
    else if (target_type == "u16") {
      pushStack(static_cast<int64_t>(static_cast<std::uint16_t>(integer_word())));
    }
    else if (target_type == "u32") {
      pushStack(static_cast<int64_t>(static_cast<std::uint32_t>(integer_word())));
    }
    else if (target_type == "u64") {
      pushStack(integer_word());
    }
    // Explicit integer narrowing retains low bits, matching scalar storage.
    // Floating inputs first use the checked signed-i64 intermediate above.
    else if (target_type == "i32" || target_type == "i64") {
      const int64_t integer = integer_word();
      pushStack(target_type == "i32" ? signed_low_word(integer) : integer);
    }
    else if (target_type == "f32") {
      if (const auto *integer = std::get_if<int64_t>(&v))
        pushStack(binary32_round_i64(*integer));
      else if (const auto *floating = std::get_if<double>(&v))
        pushStack(binary32_round(*floating));
      else if (const auto *text = std::get_if<std::string>(&v)) {
        const auto parsed = parse_finite_f64(*text);
        if (!parsed)
          throw std::runtime_error("CAST: text is not a complete finite f32 value");
        pushStack(binary32_round(*parsed));
      } else
        throw std::runtime_error("CAST: value cannot be converted to 'f32'");
    }
    else if (target_type == "f64") {
      if (std::holds_alternative<double>(v)) {
        pushStack(v); // Already double
      } else if (std::holds_alternative<int64_t>(v)) {
        pushStack((double)std::get<int64_t>(v));
      } else if (std::holds_alternative<std::string>(v)) {
        const auto parsed = parse_finite_f64(std::get<std::string>(v));
        if (!parsed)
          throw std::runtime_error(
              "CAST: text is not a complete finite f64 value");
        pushStack(*parsed);
      } else {
        throw std::runtime_error("CAST: value cannot be converted to 'f64'");
      }
    }
    // String/text cast
    else if (target_type == "text" || target_type == "string" ||
             target_type == "String") {
      if (std::holds_alternative<std::string>(v)) {
        pushStack(v);
      } else if (std::holds_alternative<int64_t>(v)) {
        pushStack(std::to_string(std::get<int64_t>(v)));
      } else if (std::holds_alternative<double>(v)) {
        pushStack(std::to_string(std::get<double>(v)));
      } else {
        throw std::runtime_error("CAST: value cannot be converted to '" +
                                 target_type + "'");
      }
    }
    // Bool cast - bools are represented as int64_t (0 or 1)
    else if (target_type == "bool") {
      if (std::holds_alternative<int64_t>(v)) {
        const auto integer = std::get<int64_t>(v);
        if (integer != 0 && integer != 1)
          throw std::runtime_error("CAST: boolean values must be exactly 0 or 1");
        pushStack(integer);
      } else if (std::holds_alternative<double>(v)) {
        const auto number = std::get<double>(v);
        if (number != 0.0 && number != 1.0)
          throw std::runtime_error("CAST: boolean values must be exactly 0 or 1");
        pushStack(int64_t(number));
      } else if (std::holds_alternative<std::string>(v)) {
        const auto parsed = parse_bool_text(std::get<std::string>(v));
        if (!parsed)
          throw std::runtime_error("CAST: text is not a recognized bool value; expected true/false, yes/no, 1/0, or on/off (case-insensitive, no surrounding whitespace)");
        pushStack(static_cast<int64_t>(*parsed));
      } else {
        throw std::runtime_error("CAST: value cannot be converted to 'bool'");
      }
    }
    else {
      // Source-level identity casts are proven and erased by the checker and
      // lowering. A raw CAST cannot establish pointer, array, enum, function,
      // or nominal identity from the VM's partially erased representation.
      throw std::runtime_error("CAST: unsupported target '" + target_type +
                               "'; non-scalar identity requires checked source");
    }
  } break;
  case Opcode::STRLEN: {
    Value a = popStack();
    if (std::holds_alternative<std::string>(a)) {
      pushStack((int64_t)std::get<std::string>(a).length());
    } else {
      pushStack((int64_t)0);
    }
  } break;
  // Memory opcodes
  case Opcode::OWN_ALLOC:
  case Opcode::ALLOC: {
    if (!instr.args.empty() && contains_binary32_type(instr.args[0]))
      throw std::runtime_error("ALLOC: f32 raw-pointer storage is unsupported");
    // ALLOC type_name: pop size from stack, allocate heap block, push pointer
    std::string type_name = instr.args.empty() ? "any" : instr.args[0];
    int64_t count = 1;
    if (availableStackValues() != 0 &&
        std::holds_alternative<int64_t>(stack_.back())) {
      count = std::get<int64_t>(popStack());
    }
    if (count < 1)
      count = 1;

    const auto stride = heap_element_stride(type_name);
    const auto unsigned_count = static_cast<std::uint64_t>(count);
    const auto maximum_size =
        static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max());
    if (unsigned_count > (maximum_size - 7U) / stride)
      throw std::runtime_error("ALLOC: requested allocation is too large");
    const auto raw_size = static_cast<std::size_t>(unsigned_count * stride);
    const auto aligned_size = (raw_size + 7U) & ~std::size_t(7U);
    if (next_ptr_ < 0)
      throw std::runtime_error("ALLOC: virtual address space exhausted");
    const auto available_address_bytes = static_cast<std::uint64_t>(
        std::numeric_limits<std::int64_t>::max() - next_ptr_);
    if (aligned_size > available_address_bytes ||
        heap_allocation_guard_bytes > available_address_bytes - aligned_size) {
      throw std::runtime_error("ALLOC: virtual address space exhausted");
    }
    const auto allocation_extent =
        static_cast<std::uint64_t>(aligned_size) + heap_allocation_guard_bytes;

    // Auto-GC: trigger collection if in safe mode and threshold exceeded
    if (memory_mode_ == MemoryMode::SAFE_GC && gc_critical_depth_ == 0) {
      alloc_count_++;
      if (alloc_count_ >= gc_threshold_) {
        gcCollect();
      }
    }

    HeapBlock block;
    block.type_name = type_name;
    block.element_count = static_cast<size_t>(count);
    if (is_byte_heap_type(type_name))
      block.byte_data.resize(static_cast<size_t>(count), 0);
    else
      block.data.resize(static_cast<size_t>(count), int64_t(0));

    int64_t ptr = next_ptr_;
    // The guard range is deliberately absent from heap_. It keeps every raw
    // allocation's logical one-past address distinct from all later exact
    // allocation bases without changing language-visible element strides.
    next_ptr_ += static_cast<int64_t>(allocation_extent);
    storeHeapBlock(ptr, std::move(block));

    pushStack(ptr);
  } break;
  case Opcode::FREE: {
    // FREE: pop pointer from stack, deallocate heap block
    Value ptr_val = popStack();
    if (std::holds_alternative<int64_t>(ptr_val)) {
      int64_t ptr = std::get<int64_t>(ptr_val);
      auto it = heap_.find(ptr);
      if (it != heap_.end()) {
        releaseHeapBlock(ptr);
      } else {
        std::cerr << "[nilinterpreter] FREE: invalid pointer " << ptr
                  << std::endl;
      }
    } else {
      throw std::runtime_error(
          "FREE: expected pointer (int64), got different type");
    }
  } break;
  case Opcode::READ_PTR: {
    // READ_PTR: pop pointer from stack, read value at pointer, push result
    Value ptr_val = popStack();
    if (std::holds_alternative<int64_t>(ptr_val)) {
      int64_t ptr = std::get<int64_t>(ptr_val);
      Value value = (int64_t)0;
      const auto location = findHeapPointer(ptr, false);
      if (location) {
        const auto index = static_cast<std::size_t>(location->element_index);
        HeapBlock &block = *location->block;
        if (is_byte_heap_type(block.type_name) &&
            index < block.byte_data.size()) {
          value = static_cast<int64_t>(
              static_cast<unsigned char>(block.byte_data[index]));
        } else if (index < block.data.size()) {
          value = block.data[index];
        }
      }
      if (!location) {
        std::cerr << "[nilinterpreter] READ_PTR: pointer " << ptr
                  << " not in any heap block" << std::endl;
      }
      pushStack(value);
    } else {
      throw std::runtime_error("READ_PTR: expected pointer (int64)");
    }
  } break;
  case Opcode::WRITE_PTR: {
    // WRITE_PTR: pop value, pop pointer, write value at pointer
    Value val = popStack();
    Value ptr_val = popStack();
    if (!std::holds_alternative<int64_t>(ptr_val)) {
      throw std::runtime_error("WRITE_PTR: expected pointer (int64)");
    }
    int64_t ptr = std::get<int64_t>(ptr_val);

    bool found = false;
    const auto location = findHeapPointer(ptr, false);
    if (location) {
      const auto index = static_cast<std::size_t>(location->element_index);
      HeapBlock &block = *location->block;
      if (is_byte_heap_type(block.type_name) &&
          index < block.byte_data.size()) {
        const auto integer = std::get<int64_t>(
            canonical_pointer_value(block, val, "WRITE_PTR"));
        block.byte_data[index] =
            static_cast<char>(static_cast<unsigned char>(integer));
        found = true;
      } else if (index < block.data.size()) {
        block.data[index] = canonical_pointer_value(block, val, "WRITE_PTR");
        found = true;
      }
    }
    if (!found) {
      std::cerr << "[nilinterpreter] WRITE_PTR: pointer " << ptr
                << " not in any heap block" << std::endl;
    }
  } break;
  default:
    throw std::runtime_error("Unknown opcode: " +
                             std::to_string(static_cast<int>(instr.op)));
  }
}

Value VM::popStack() {
  requireStackValues(1, "operand pop");
  Value value = std::move(stack_.back());
  stack_.pop_back();
  return value;
}

void VM::pushStack(const Value &val) { stack_.push_back(val); }

void VM::pushStack(Value &&val) { stack_.push_back(std::move(val)); }

size_t VM::availableStackValues() const {
  const size_t base = call_stack_.empty() ? 0 : call_stack_.back().stack_base;
  if (stack_.size() < base)
    throw std::runtime_error("Operand stack crossed its call-frame boundary");
  return stack_.size() - base;
}

void VM::requireStackValues(size_t count, const std::string &operation) const {
  const size_t available = availableStackValues();
  if (available >= count)
    return;
  const std::string context =
      call_stack_.empty() ? "<root>" : call_stack_.back().fn_name;
  // Embedders may call with pc_ at or beyond the end of the loaded program.
  // Reporting underflow must not itself index an invalid instruction.
  throw std::runtime_error(
      "Stack underflow in " + operation + " at pc=" + std::to_string(pc_) +
      " fn=" + context + ": requires " + std::to_string(count) +
      " value(s) in current frame, found " + std::to_string(available));
}

void VM::validateInstructionLocation() const {
  if (call_stack_.empty() || requested_exit_code_)
    return;
  const auto &frame = call_stack_.back();
  if (!frame.return_type.empty() && !frame.returned &&
      (pc_ < frame.entry_pc || pc_ >= frame.end_pc))
    throw std::runtime_error("function '" + frame.fn_name +
                             "' falls through or escapes without RET");
}

// -------------------------------
// Per-frame (call-frame) helpers
// -------------------------------

void VM::pushFrame(const std::string &fn_name, size_t return_pc,
                   size_t argument_count) {
  requireStackValues(argument_count, "call to " + fn_name);
  CallFrame f;
  f.return_pc = return_pc;
  f.owned_depth = owned_scopes_.size();
  f.stack_base = stack_.size() - argument_count;
  if (const auto function = functions_.find(fn_name); function != functions_.end()) {
    for (std::size_t i = 0; i < argument_count && i < function->second.parameter_types.size(); ++i)
      validateClassValue(stack_[stack_.size() - argument_count + i], function->second.parameter_types[i]);
    f.return_type = function->second.return_type;
    f.entry_pc = function->second.entry_pc;
    f.end_pc = function->second.end_pc;
  }
  f.fn_name = fn_name;
  f.locals.clear();
  call_stack_.push_back(std::move(f));
}

void VM::popFrame() {
  if (!call_stack_.empty()) {
    unwindOwned(call_stack_.back().owned_depth);
    const auto depth = call_stack_.size();
    saved_faults_.erase(std::remove_if(saved_faults_.begin(), saved_faults_.end(),
                       [&](const auto &saved) { return saved.frame_depth >= depth; }),
                       saved_faults_.end());
    fault_regions_.erase(std::remove_if(fault_regions_.begin(), fault_regions_.end(),
                        [&](const auto &region) { return region.frame_depth >= depth; }),
                        fault_regions_.end());
    call_stack_.pop_back();
  }
}

VM::SavedFault &VM::savedFault(const std::string &slot) {
  const auto found = std::find_if(saved_faults_.begin(), saved_faults_.end(),
      [&](const auto &saved) {
        return saved.frame_depth == call_stack_.size() && saved.slot == slot;
      });
  if (found == saved_faults_.end())
    throw std::runtime_error("saved fault slot '" + slot + "' is absent or consumed");
  return *found;
}

void VM::propagateFault() {
  if (!pending_fault_)
    throw std::runtime_error("fault propagation requires a pending payload");
  if (fault_regions_.empty()) {
    unwindOwned(0);
    throw UncaughtFault(pending_fault_->type_name, pending_fault_->source_line);
  }
  const auto target = fault_regions_.back();
  fault_regions_.pop_back();
  if (target.frame_depth == 0 || target.frame_depth > call_stack_.size() ||
      target.stack_height > stack_.size())
    throw std::runtime_error("invalid fault unwind frame or operand prefix");
  while (call_stack_.size() > target.frame_depth)
    popFrame();
  unwindOwned(target.owned_depth);
  for (const auto &slot : target.saved_slots)
    (void)savedFault(slot);
  saved_faults_.erase(std::remove_if(saved_faults_.begin(), saved_faults_.end(),
      [&](const auto &saved) {
        return saved.frame_depth == target.frame_depth &&
               std::find(target.saved_slots.begin(), target.saved_slots.end(), saved.slot) ==
                   target.saved_slots.end();
      }), saved_faults_.end());
  stack_.resize(target.stack_height);
  // Both execute() and stepInstruction() advance once after this instruction.
  pc_ = target.dispatch_pc - 1;
}

bool VM::hasLocal(const std::string &name) const {
  if (call_stack_.empty())
    return false;
  const auto &locals = call_stack_.back().locals;
  return locals.find(name) != locals.end();
}

void VM::unwindOwned(std::size_t depth) {
  if (depth > owned_scopes_.size())
    throw std::runtime_error("invalid affine scope unwind depth");
  while (owned_scopes_.size() > depth) {
    const auto &scope = owned_scopes_.back();
    for (const auto &slot : scope.slots) {
      releaseHeapBlock(slot.second);
      if (scope.frame_depth > 0 && scope.frame_depth <= call_stack_.size())
        call_stack_[scope.frame_depth - 1].locals[slot.first] = int64_t(0);
    }
    owned_scopes_.pop_back();
  }
}

Value VM::getLocal(const std::string &name) const {
  if (call_stack_.empty()) {
    throw std::runtime_error("No call frame available for getLocal");
  }
  const auto &locals = call_stack_.back().locals;
  auto it = locals.find(name);
  if (it == locals.end()) {
    // Fall back to globals
    auto git = globals_.find(name);
    if (git != globals_.end()) {
      return git->second;
    }

    // Throw exception with locals dump on failure
    std::cerr << "NIL interpreter local lookup failed: '" << name << "'\n";
    std::cerr << "  Current Frame Depth: " << call_stack_.size() << "\n";
    if (!call_stack_.empty()) {
      std::cerr << "  Available Locals in current frame:\n";
      for (const auto &[k, v] : call_stack_.back().locals) {
        std::cerr << "    " << k << "\n";
      }
    } else {
      std::cerr << "  No active call frame.\n";
    }
    throw std::runtime_error("Local not found: " + name);
  }
  return it->second;
}

void VM::setLocal(const std::string &name, Value value) {
  if (call_stack_.empty()) {
    // Ensure there is a root frame so tests and simple code can set locals
    pushFrame("<root>", 0);
  }
  call_stack_.back().locals[name] = std::move(value);
}

void VM::callFunction(const std::string &name, size_t arg_count) {
  // External call entry point. Args must already be on the stack in forward
  // order (arg0 pushed first, argN pushed last). The function's STORE_LOCAL
  // preamble will pop them in reverse order, binding them to param names.
  //
  // Uses program_.size() as the sentinel return address: when the function's
  // RET fires, pc_ becomes program_.size() and execute(false) exits the loop.
  auto it = functions_.find(name);
  if (it == functions_.end()) {
    throw std::runtime_error("callFunction: unknown function '" + name + "'");
  }
  if (arg_count != it->second.param_count) {
    throw std::runtime_error("callFunction: function '" + name + "' expects " +
                             std::to_string(it->second.param_count) +
                             " arguments, got " + std::to_string(arg_count));
  }
  pushFrame(name, program_.size(), arg_count);
  pc_ = it->second.entry_pc;
  execute(false);
}

void VM::returnFromCall() {
  if (call_stack_.empty())
    return;
  size_t ret_pc = call_stack_.back().return_pc;
  popFrame();
  pc_ = ret_pc;
}

void VM::validateClassValue(const Value &value, const std::string &expected) const {
  if (expected == "anything") {
    const auto *boxed = std::get_if<BoxedValue>(&value);
    if (!boxed || !boxed->box)
      throw std::runtime_error("anything storage requires an initialized boxed value");
    return;
  }
  if (std::holds_alternative<BoxedValue>(value))
    throw std::runtime_error("anything must be explicitly extracted before typed use");
  if (expected == "bool") {
    const auto *integer = std::get_if<int64_t>(&value);
    if (!integer || (*integer != 0 && *integer != 1))
      throw std::runtime_error("boolean values must be exactly 0 or 1");
  }
  if (expected == "f32") {
    const auto *floating = std::get_if<double>(&value);
    if (!floating || !binary32_is_canonical(*floating))
      throw std::runtime_error("f32 value must have its exact canonical binary32 representation");
  }
  if (!class_metadata_) return;
  auto nominal = expected;
  if (nominal.rfind("ref<", 0) == 0 && nominal.back() == '>') nominal = nominal.substr(4, nominal.size() - 5);
  const auto *object = std::get_if<StructValue>(&value);
  const bool expected_class = find_nil_class(*class_metadata_, nominal) != nullptr;
  const bool actual_class = object && find_nil_class(*class_metadata_, object->type_name);
  if (!expected_class && !actual_class) return;
  if (!expected_class || !actual_class || object->static_class_view != expected ||
      !nil_class_assignable(*class_metadata_, nominal, object->type_name))
    throw std::runtime_error("Class value does not have its required checked static view '" + expected + "'");
}

std::string VM::classFieldType(const StructValue &value, const std::string &field) const {
  if (!class_metadata_) return {};
  auto nominal = value.static_class_view.empty() ? value.type_name : value.static_class_view;
  if (nominal.rfind("ref<", 0) == 0 && nominal.back() == '>') nominal = nominal.substr(4, nominal.size() - 5);
  for (const auto &schema : class_metadata_->structs) if (schema.name == nominal)
    for (const auto &candidate : schema.fields) if (candidate.first == field) return candidate.second;
  if (find_nil_class(*class_metadata_, value.type_name))
    throw std::runtime_error("Class field is unavailable through its static receiver view");
  return {};
}

// ---------------------------
// Garbage Collection (Mark-Sweep)
// ---------------------------

std::optional<VM::HeapPointerLocation>
VM::findHeapPointer(int64_t pointer, bool allow_one_past) {
  // An exact allocation base always wins over another allocation's one-past
  // address. This makes lookup deterministic even when logical blocks are
  // adjacent in the VM's virtual address space.
  if (const auto exact = heap_.find(pointer); exact != heap_.end()) {
    HeapBlock &block = exact->second;
    if (block.is_array() || block.type_name == "__iter" ||
        (!allow_one_past && block.element_count == 0))
      return std::nullopt;
    return HeapPointerLocation{pointer, &block, 0,
                               heap_element_stride(block.type_name)};
  }

  if (pointer < 0)
    return std::nullopt;
  const auto address = static_cast<std::uint64_t>(pointer);
  for (auto &[base_pointer, block] : heap_) {
    if (base_pointer < 0 || block.is_array() ||
        block.type_name == "__iter")
      continue;

    const auto base = static_cast<std::uint64_t>(base_pointer);
    const auto stride = heap_element_stride(block.type_name);
    const auto count = static_cast<std::uint64_t>(block.element_count);
    if (count > (std::numeric_limits<std::uint64_t>::max() - base) / stride)
      continue;

    const auto end = base + count * stride;
    if (address <= base || address > end || (!allow_one_past && address == end))
      continue;

    const auto byte_offset = address - base;
    if (byte_offset % stride != 0)
      continue;

    return HeapPointerLocation{base_pointer, &block, byte_offset / stride,
                               stride};
  }
  return std::nullopt;
}

std::optional<int64_t> VM::moveHeapPointer(const HeapPointerLocation &location,
                                           int64_t amount,
                                           bool subtract) const {
  const auto magnitude = amount < 0
                             ? static_cast<std::uint64_t>(-(amount + 1)) + 1U
                             : static_cast<std::uint64_t>(amount);
  const bool move_backward = subtract != (amount < 0);
  const auto count = static_cast<std::uint64_t>(location.block->element_count);

  std::uint64_t target = 0;
  if (move_backward) {
    if (magnitude > location.element_index)
      return std::nullopt;
    target = location.element_index - magnitude;
  } else {
    if (location.element_index > count ||
        magnitude > count - location.element_index)
      return std::nullopt;
    target = location.element_index + magnitude;
  }

  const auto base = static_cast<std::uint64_t>(location.base);
  if (target >
      (static_cast<std::uint64_t>(std::numeric_limits<int64_t>::max()) - base) /
          location.stride)
    return std::nullopt;
  return static_cast<int64_t>(base + target * location.stride);
}

std::uint64_t VM::heapBlockBytes(const HeapBlock &block) const {
  const std::uint64_t value_bytes =
      static_cast<std::uint64_t>(block.data.size()) *
      heap_element_stride(block.type_name);
  const std::uint64_t byte_bytes =
      static_cast<std::uint64_t>(block.byte_data.size());
  if (value_bytes > std::numeric_limits<std::uint64_t>::max() - byte_bytes)
    return std::numeric_limits<std::uint64_t>::max();
  return value_bytes + byte_bytes;
}

std::uint64_t VM::currentHeapBytes() const {
  const std::uint64_t observable_limit =
      static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
  std::uint64_t total = 0;
  for (const auto &[pointer, block] : heap_) {
    (void)pointer;
    const std::uint64_t bytes =
        std::min(heapBlockBytes(block), observable_limit);
    if (total > observable_limit - bytes)
      return observable_limit;
    total += bytes;
  }
  return total;
}

std::uint64_t VM::profileHeapBlockBytes(const HeapBlock &block) const {
  // These are language-visible payload bytes, not the host's sizeof(Value),
  // vector capacity, allocator overhead, or transitive string/record storage.
  // Keep profiling independent of the historical gc.allocated_bytes metric.
  auto stride = heap_element_stride(block.type_name);
  if (block.type_name == "array") {
    const auto element = canonical_array_type(block.element_type);
    stride = element == "i32" || element == "f32" ? 4
             : element == "bool" || element == "u8" ? 1
                                                     : 8;
  }
  const auto maximum = std::numeric_limits<std::uint64_t>::max();
  const auto bytes = static_cast<std::uint64_t>(block.byte_data.size());
  const auto count = static_cast<std::uint64_t>(block.data.size());
  if (count > (maximum - bytes) / stride)
    return maximum;
  return count * stride + bytes;
}

std::uint64_t VM::profileHeapBytes() const {
  const auto maximum = std::numeric_limits<std::uint64_t>::max();
  std::uint64_t total = 0;
  for (const auto &[pointer, block] : heap_) {
    (void)pointer;
    const auto bytes = profileHeapBlockBytes(block);
    if (bytes > maximum - total)
      return maximum;
    total += bytes;
  }
  return total;
}

void VM::releaseHeapBlock(int64_t pointer) {
  if (heap_.erase(pointer))
    memory_profile_.release(
        reinterpret_cast<const void *>(static_cast<std::uintptr_t>(pointer)));
}

void VM::storeHeapBlock(int64_t pointer, HeapBlock block) {
  const std::uint64_t bytes = heapBlockBytes(block);
  account_heap_allocation(total_allocated_bytes_, bytes);
  heap_[pointer] = std::move(block);
  if (live_profile_) {
    account_heap_allocation(live_allocations_.bytes, profileHeapBlockBytes(heap_.at(pointer)));
    account_heap_allocation(live_allocations_.objects, 1);
  }
  if (memory_profile_.enabled()) {
    const auto &stored = heap_.at(pointer);
    const auto kind = stored.is_array()
        ? "array<" + stored.element_type + ">"
        : stored.type_name == "__iter" ? std::string("iterator")
        : (pc_ < program_.size() && program_[pc_].op == Opcode::OWN_ALLOC
               ? "owned_buffer<" : "buffer<") + stored.type_name + ">";
    memory_profile_.allocate(
        reinterpret_cast<const void *>(static_cast<std::uintptr_t>(pointer)),
        profileHeapBlockBytes(stored), kind);
  }
}

void VM::gcCollect() {
  if (memory_mode_ != MemoryMode::SAFE_GC) {
    return; // Only run GC in safe mode
  }

  const bool profiling = memory_profile_.enabled();
  const auto profile_bytes_before = profiling ? profileHeapBytes() : 0;
  const auto profile_objects_before = heap_.size();
  const auto profile_start = profiling ? std::chrono::steady_clock::now()
                                      : std::chrono::steady_clock::time_point{};

  // Reset all marks
  for (auto &[ptr, block] : heap_) {
    (void)ptr;
    block.marked = false;
  }
  gc_marked_structs_.clear();
  gc_marked_boxes_.clear();

  // Mark phase: mark all reachable objects from roots
  gcMarkRoots();

  // Sweep phase: free unmarked objects
  gcSweep();

  // Reset allocation counter
  alloc_count_ = 0;
  if (total_collections_ <
      static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
    ++total_collections_;
  if (profiling) {
    const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - profile_start).count();
    memory_profile_.collection(
        elapsed > 0 ? static_cast<std::uint64_t>(elapsed) : 0,
        profile_bytes_before - std::min(profile_bytes_before, profileHeapBytes()),
        profile_objects_before - heap_.size());
  }
}

void VM::gcMarkRoots() {
  for (const auto &scope : owned_scopes_)
    for (const auto &slot : scope.slots) gcMarkValue(slot.second);
  if (pending_fault_)
    gcMarkValue(pending_fault_->payload);
  for (const auto &saved : saved_faults_)
    gcMarkValue(saved.fault.payload);
  // Mark from stack
  for (const auto &val : stack_) {
    gcMarkValue(val);
  }

  // Mark from call frame locals
  for (const auto &frame : call_stack_) {
    for (const auto &[name, val] : frame.locals) {
      (void)name;
      gcMarkValue(val);
    }
  }

  // Globals survive function returns and therefore must be roots. Omitting
  // them allowed a forced collection to invalidate a live global array.
  for (const auto &[name, value] : globals_) {
    (void)name;
    gcMarkValue(value);
  }

}

void VM::gcMarkValue(const Value &val) {
  if (const auto *boxed = std::get_if<BoxedValue>(&val)) {
    if (boxed->box && gc_marked_boxes_.insert(boxed->box.get()).second)
      gcMarkValue(boxed->box->value);
  } else if (std::holds_alternative<int64_t>(val) || std::holds_alternative<ArrayHandle>(val)) {
    const auto *array = std::get_if<ArrayHandle>(&val);
    int64_t ptr = array ? array->address : std::get<int64_t>(val);
    auto it = heap_.find(ptr);
    if (it == heap_.end()) {
      // A typed raw pointer can be the sole surviving reference to an aligned
      // interior element or its logical one-past address. Raw allocations leave
      // a non-addressable guard range, so one-past identity is unambiguous and
      // must retain the allocation until pointer arithmetic walks back into it.
      if (const auto interior = findHeapPointer(ptr, true))
        it = heap_.find(interior->base);
    }
    if (it != heap_.end() && !it->second.marked) {
      it->second.marked = true;
      // Recursively mark any pointers stored in this block
      // HeapBlock.data is vector<Value>
      for (const auto &stored_val : it->second.data) {
        gcMarkValue(stored_val);
      }
    }
  } else if (std::holds_alternative<StructValue>(val)) {
    // Structs have shared reference semantics and can be cyclic. Visit each
    // backing StructData once per collection.
    const auto &sv = std::get<StructValue>(val);
    if (!sv.data || !gc_marked_structs_.insert(sv.data.get()).second)
      return;
    for (const auto &[name, field_val] : sv.fields()) {
      (void)name;
      gcMarkValue(field_val);
    }
    for (const auto &[name, field_val] : sv.array_fields()) {
      (void)name;
      gcMarkValue(field_val);
    }
    for (const auto &[name, field_value] : sv.struct_fields()) {
      (void)name;
      if (field_value)
        gcMarkValue(*field_value);
    }
    for (const auto &[name, field_value] : sv.anything_fields()) {
      (void)name;
      gcMarkValue(field_value);
    }
    for (const auto &[name, field_value] : sv.enum_fields()) {
      (void)name;
      gcMarkValue(field_value);
    }
  } else if (std::holds_alternative<ArrayValue>(val)) {
    // Mark any pointer elements in arrays
    const auto &av = std::get<ArrayValue>(val);
    for (const auto &elem : av.elements) {
      gcMarkValue(array_elem_to_value(elem));
    }
  } else if (std::holds_alternative<EnumValue>(val)) {
    const auto &enum_value = std::get<EnumValue>(val);
    for (const auto &payload : enum_value.payloads) {
      std::visit(
          [&](const auto &value) {
            using Payload = std::decay_t<decltype(value)>;
            if constexpr (std::is_same_v<Payload,
                                         std::shared_ptr<EnumValue>>) {
              if (value)
                gcMarkValue(*value);
            } else {
              gcMarkValue(Value(value));
            }
          },
          payload);
    }
  }
}

void VM::gcSweep() {
  std::vector<int64_t> to_free;
  for (const auto &[ptr, block] : heap_) {
    if (!block.marked) {
      to_free.push_back(ptr);
    }
  }

  for (int64_t ptr : to_free) {
    releaseHeapBlock(ptr);
  }
}

} // namespace ny

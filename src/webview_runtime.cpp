/* Copyright (C) 2026 Execute Software. SPDX-License-Identifier: MIT */
#include "webview_runtime.hpp"
#include "ui_runtime.hpp"
#include "../../common/webview_provider_v1.h"
#include "../../common/webview_browser_v1.h"
#include "../../common/webview_gtk4_v1.h"
#include "../../common/webview_folder_v1.h"
#include "../../common/webview_graphics_v1.h"
#include "../../common/webview_window_control_v1.h"
#include "../../common/webview_preview_v1.h"
#include "../../common/webview_screenshot_v1.h"
#include "../../common/webview_named_screenshot_v1.h"
#include "../../common/webview_spelling_v1.h"
#include "../../common/webview_clipboard_v1.h"
#include "../../common/webview_tray_v1.h"
#include "../../common/webview_microphone_v1.h"
#include "../../common/webview_json_v1.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <filesystem>
#include <limits>
#include <map>
#include <mutex>
#include <string_view>
#include <thread>
#include <utility>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace ny::webview {
namespace {
Result failure(const std::string &message) { return {0, {}, "webview: " + message}; }
Result success(std::int64_t value = 1) { return {value, {}, {}}; }
bool valid_text(const std::string &value) {
  if (value.size() > NILWV_MAX_TEXT_BYTES || value.find('\0') != std::string::npos) return false;
  return nilwebview::json_v1::valid_utf8(value);
}
nilwv_text_v1 view(const std::string &value) { return {value.data(), value.size()}; }

bool parse_capture_decimal(std::string_view text, std::uint64_t &value) {
  if (text.empty() || text.size() > 19 || (text.size() > 1 && text.front() == '0')) return false;
  const auto end = text.data() + text.size();
  const auto parsed = std::from_chars(text.data(), end, value);
  return parsed.ec == std::errc{} && parsed.ptr == end && value <= std::numeric_limits<std::int64_t>::max();
}

bool capture_ticket_argument(bool read, std::string_view text, std::uint64_t limit) {
  const auto separator = text.find(':');
  std::uint64_t ticket = 0, offset = 0;
  if (!parse_capture_decimal(text.substr(0, separator), ticket) || !ticket) return false;
  return read
    ? separator != std::string_view::npos && parse_capture_decimal(text.substr(separator + 1), offset) &&
      offset < limit
    : separator == std::string_view::npos;
}

constexpr std::size_t named_ticket_size = 40;

bool named_ticket(std::string_view text) {
  if (text.size() != named_ticket_size || text.substr(0, 4) != "x11-") return false;
  for (std::size_t index = 4; index < text.size(); ++index) {
    const auto c = text[index];
    if (index == 12 || index == 17 || index == 22 || index == 27) {
      if (c != '-') return false;
    } else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
  }
  return true;
}

bool named_ticket_argument(bool read, std::string_view text) {
  if (!read) return named_ticket(text);
  std::uint64_t offset = 0;
  return text.size() > named_ticket_size + 1 && text[named_ticket_size] == ':' &&
    named_ticket(text.substr(0, named_ticket_size)) &&
    parse_capture_decimal(text.substr(named_ticket_size + 1), offset) && offset < NILWV_SCREENSHOT_MAX_PNG;
}

bool named_preparation(std::string_view text) {
  constexpr std::string_view start = "{\"ticket\":\"";
  constexpr std::string_view title = "\",\"title\":\"";
  if (text.size() <= start.size() + named_ticket_size + title.size() + 2 ||
      text.substr(0, start.size()) != start) return false;
  text.remove_prefix(start.size());
  if (!named_ticket(text.substr(0, named_ticket_size))) return false;
  text.remove_prefix(named_ticket_size);
  if (text.substr(0, title.size()) != title || text.substr(text.size() - 2) != "\"}") return false;
  text.remove_prefix(title.size());
  text.remove_suffix(2);
  if (text.size() > 2 * NILWV_NAMED_SCREENSHOT_TITLE_MAX) return false;
  for (std::size_t index = 0; index < text.size(); ++index) {
    const auto c = static_cast<unsigned char>(text[index]);
    if (c < 32 || c == '"') return false;
    if (c == '\\' && (++index == text.size() || (text[index] != '"' && text[index] != '\\'))) return false;
  }
  return true;
}

bool take_snapshot_field(std::string_view &text, std::string_view prefix, std::uint64_t &value) {
  if (text.substr(0, prefix.size()) != prefix) return false;
  text.remove_prefix(prefix.size());
  const auto end = text.find_first_of(",}");
  if (end == std::string_view::npos || !parse_capture_decimal(text.substr(0, end), value)) return false;
  text.remove_prefix(end);
  return true;
}

bool snapshot_status(std::string_view text, std::uint64_t max_axis, std::uint64_t max_pixels,
                     std::uint64_t max_png) {
  if (text == "{\"status\":\"pending\"}") return true;
  std::uint64_t width = 0, height = 0, bytes = 0;
  return take_snapshot_field(text, "{\"status\":\"ready\",\"width\":", width) &&
    take_snapshot_field(text, ",\"height\":", height) && take_snapshot_field(text, ",\"bytes\":", bytes) && text == "}" &&
    width > 0 && width <= max_axis && height > 0 && height <= max_axis &&
    width * height <= max_pixels && bytes > 0 && bytes <= max_png;
}

bool snapshot_chunk(std::string_view text, std::uint64_t maximum) {
  if (text.empty() || text.size() % 4 || text.size() > maximum / 3 * 4) return false;
  const auto end = text.find('=');
  const auto data = text.substr(0, end);
  if (end != std::string_view::npos &&
      (text.size() - end > 2 || text.find_first_not_of('=', end) != std::string_view::npos)) return false;
  return std::all_of(data.begin(), data.end(), [](unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '+' || c == '/';
  });
}

bool preview_result(std::int64_t command, const std::string &text) {
  switch (command) {
    case NILWV_PREVIEW_STATE:
      return !text.empty() && text.front() == '{' && nilwebview::json_v1::valid_json(text);
    case NILWV_PREVIEW_SNAPSHOT_BEGIN:
    case NILWV_PREVIEW_INSPECT_BEGIN: {
      std::uint64_t ticket = 0;
      return parse_capture_decimal(text, ticket) && ticket > 0;
    }
    case NILWV_PREVIEW_SNAPSHOT_POLL: return snapshot_status(text, NILWV_PREVIEW_SNAPSHOT_MAX_AXIS,
      NILWV_PREVIEW_SNAPSHOT_MAX_PIXELS, NILWV_PREVIEW_SNAPSHOT_MAX_PNG);
    case NILWV_PREVIEW_SNAPSHOT_READ: return snapshot_chunk(text, NILWV_PREVIEW_SNAPSHOT_CHUNK);
    case NILWV_PREVIEW_INSPECT_POLL:
      return text == "{\"status\":\"pending\"}" ||
        (text.size() <= NILWV_PREVIEW_INSPECT_MAX_REPLY &&
         text.rfind("{\"status\":\"ready\",\"url\":", 0) == 0 && nilwebview::json_v1::valid_json(text));
    default: return text.empty();
  }
}

std::atomic<std::int64_t> next_handle{1};
std::int64_t fresh_handle() {
  auto value = next_handle.load(std::memory_order_relaxed);
  for (;;) {
    if (value <= 0 || value == std::numeric_limits<std::int64_t>::max()) return 0;
    if (next_handle.compare_exchange_weak(value, value + 1, std::memory_order_relaxed)) return value;
  }
}
// Optional entries live on the pinned module. Resolve them once without
// changing the v1 table or requiring any extension from a base provider.
template <typename Function>
Function extension(void *module, const char *symbol) {
#ifdef _WIN32
  return reinterpret_cast<Function>(GetProcAddress(static_cast<HMODULE>(module), symbol));
#else
  return reinterpret_cast<Function>(dlsym(module, symbol));
#endif
}

struct Library {
  const nilwv_api_v1 *api;
  void *module; // Intentionally never unloaded, even after a rejected handshake.
  nilwv_select_folder_v1_fn select_folder =
      extension<decltype(select_folder)>(module, NILWV_SELECT_FOLDER_V1_SYMBOL);
  nilwv_disable_graphics_acceleration_v1_fn disable_graphics_acceleration =
      extension<decltype(disable_graphics_acceleration)>(module, NILWV_DISABLE_GRAPHICS_ACCELERATION_V1_SYMBOL);
  nilwv_select_file_v1_fn select_file =
      extension<decltype(select_file)>(module, NILWV_SELECT_FILE_V1_SYMBOL);
  nilwv_save_file_v1_fn save_file =
      extension<decltype(save_file)>(module, NILWV_SAVE_FILE_V1_SYMBOL);
  nilwv_window_control_v1_fn window_control =
      extension<decltype(window_control)>(module, NILWV_WINDOW_CONTROL_V1_SYMBOL);
  nilwv_configure_modal_v1_fn configure_modal =
      extension<decltype(configure_modal)>(module, NILWV_CONFIGURE_MODAL_V1_SYMBOL);
  nilwv_configure_chrome_v1_fn configure_chrome =
      extension<decltype(configure_chrome)>(module, NILWV_CONFIGURE_CHROME_V1_SYMBOL);
  nilwv_configure_spelling_v1_fn configure_spelling =
      extension<decltype(configure_spelling)>(module, NILWV_CONFIGURE_SPELLING_V1_SYMBOL);
  nilwv_configure_inspector_v1_fn configure_inspector =
      extension<decltype(configure_inspector)>(module, NILWV_CONFIGURE_INSPECTOR_V1_SYMBOL);
  nilwv_window_bounds_v1_fn window_bounds =
      extension<decltype(window_bounds)>(module, NILWV_WINDOW_BOUNDS_V1_SYMBOL);
  nilwv_set_minimum_window_size_v1_fn set_minimum_window_size =
      extension<decltype(set_minimum_window_size)>(module, NILWV_SET_MINIMUM_WINDOW_SIZE_V1_SYMBOL);
  nilwv_preview_v1_fn preview =
      extension<decltype(preview)>(module, NILWV_PREVIEW_V1_SYMBOL);
  nilwv_screenshot_v1_fn screenshot =
      extension<decltype(screenshot)>(module, NILWV_SCREENSHOT_V1_SYMBOL);
  nilwv_named_screenshot_v1_fn named_screenshot =
      extension<decltype(named_screenshot)>(module, NILWV_NAMED_SCREENSHOT_V1_SYMBOL);
  nilwv_spelling_words_v1_fn spelling_words =
      extension<decltype(spelling_words)>(module, NILWV_SPELLING_WORDS_V1_SYMBOL);
  nilwv_clipboard_v1_fn clipboard =
      extension<decltype(clipboard)>(module, NILWV_CLIPBOARD_V1_SYMBOL);
  nilwv_clear_clipboard_text_v1_fn clear_clipboard_text =
      extension<decltype(clear_clipboard_text)>(module, NILWV_CLEAR_CLIPBOARD_TEXT_V1_SYMBOL);
  nilwv_tray_v1_fn tray =
      extension<decltype(tray)>(module, NILWV_TRAY_V1_SYMBOL);
  nilwv_microphone_v1_fn microphone =
      extension<decltype(microphone)>(module, NILWV_MICROPHONE_V1_SYMBOL);
#ifdef __linux__
  nilwv_browser_v1_fn browser =
      extension<decltype(browser)>(module, NILWV_BROWSER_V1_SYMBOL);
  nilwv_mount_gtk4_v1_fn mount_gtk4 =
      extension<decltype(mount_gtk4)>(module, "nilwebview_provider_v1_mount_gtk4");
#endif
};
// Process-lifetime registry: asynchronous engine callbacks can outlive a
// window/context. Do not let static destructor ordering unload their code.
struct Registry { std::mutex mutex; std::map<std::string, Library> libraries; };
Registry &registry() { static auto *value = new Registry; return *value; }
const Library *load_provider(const std::string &path) {
  auto &cache = registry();
  std::lock_guard<std::mutex> lock(cache.mutex);
  auto found = cache.libraries.find(path);
  if (found != cache.libraries.end()) return found->second.api ? &found->second : nullptr;
  if (cache.libraries.size() >= 16) return nullptr;
  void *module = nullptr;
  nilwv_get_api_v1_fn get_api = nullptr;
#ifdef _WIN32
  auto wide = std::filesystem::u8path(path).wstring();
  auto handle = LoadLibraryExW(wide.c_str(), nullptr,
      LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
  module = handle;
  if (handle) get_api = reinterpret_cast<nilwv_get_api_v1_fn>(GetProcAddress(handle, "nilwebview_provider_v1_get_api"));
#else
  module = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (module) get_api = reinterpret_cast<nilwv_get_api_v1_fn>(dlsym(module, "nilwebview_provider_v1_get_api"));
#endif
  if (!module) return nullptr;
  // Insert before calling foreign code so allocation/validation failure cannot
  // make a loaded library eligible for an accidental later unload.
  auto &entry = cache.libraries.emplace(path, Library{nullptr, module}).first->second;
  const nilwv_api_v1 *api = nullptr;
  try { if (get_api) api = get_api(NILWV_ABI_V1, sizeof(nilwv_api_v1)); } catch (...) { return nullptr; }
  if (!api || api->abi_version != NILWV_ABI_V1 || api->size < sizeof(nilwv_api_v1) ||
      (api->capabilities & ~NILWV_CAP_KNOWN_MASK) ||
      !api->probe || !api->context_create || !api->context_destroy ||
      !api->window || !api->show || !api->navigate || !api->load_html ||
      !api->evaluate_function || !api->poll || !api->event_number ||
      !api->event_text || !api->release_event || !api->close) return nullptr;
  entry.api = api;
  return &entry;
}
constexpr std::array<const char *, 8> number_fields{
    "window", "kind", "sequence", "operation", "value_kind", "source_kind", "frame_kind", "failure_kind"};
constexpr std::array<const char *, 4> text_fields{"payload_json", "source_url", "source_origin", "detail"};
template <typename Array> std::size_t field_index(const Array &fields, const std::string &key) {
  return static_cast<std::size_t>(std::find(fields.begin(), fields.end(), key) - fields.begin());
}
} // namespace

struct Context::Impl {
  const std::thread::id thread = std::this_thread::get_id();
  const nilwv_api_v1 *api = nullptr;
  const Library *library = nullptr;
  nilwv_context_v1 *context = nullptr;
  std::string path, fault;
  struct Window {
    std::int64_t native;
    std::shared_ptr<std::function<void()>> on_remove;
  };
  std::map<std::int64_t, Window> windows;
  struct Event { std::array<std::int64_t, 8> numbers{}; std::array<std::string, 4> texts; std::size_t bytes = 0; };
  std::map<std::int64_t, Event> events;
  std::size_t event_bytes = 0;

  Result check(bool configured = true) const {
    if (thread != std::this_thread::get_id()) return failure("context belongs to another thread");
    if (!fault.empty()) return failure(fault);
    if (configured && (!api || !context)) return failure("configure an explicit provider first");
    return success();
  }
  Result protocol() { fault = "provider contract violation; close the execution context"; return failure(fault); }
  template <typename Invoke> Result call(Invoke invoke) {
    nilwv_result_v1 result{};
    result.size = sizeof(result);
    try { invoke(&result); } catch (...) { return protocol(); }
    if (result.size != sizeof(result) || result.code > 0 ||
        result.text.size > NILWV_MAX_TEXT_BYTES || (!result.text.data && result.text.size)) return protocol();
    std::string text;
    if (result.text.size) text.assign(result.text.data, static_cast<std::size_t>(result.text.size));
    if (!valid_text(text)) return protocol();
    if (result.code < 0) return failure(text.empty() ? "provider reported an unspecified failure" : text);
    return {result.number, std::move(text), {}};
  }
  std::int64_t native_window(std::int64_t window) const {
    auto item = windows.find(window); return item == windows.end() ? 0 : item->second.native;
  }
  Result adopt(Result result, std::int64_t handle, std::shared_ptr<std::function<void()>> close = {}) {
    if (!result) return result;
    if (result.number <= 0 || std::any_of(windows.begin(), windows.end(),
        [&](const auto &entry) { return entry.second.native == result.number; })) return protocol();
    try { windows.emplace(handle, Window{result.number, std::move(close)}); }
    catch (...) { call([&](auto *out) { api->close(context, result.number, out); }); throw; }
    return success(handle);
  }
  template <typename Invoke> Result window_call(std::int64_t window, Invoke invoke, bool operation = false) {
    if (auto state = check(); !state) return state;
    const auto native = native_window(window);
    if (!native) return failure("invalid or closed window handle");
    auto result = call([&](auto *out) { invoke(native, out); });
    if (result && (operation ? result.number <= 0 : result.number != 1)) return protocol();
    return result;
  }
};

Context::Context() : impl_(std::make_unique<Impl>()) {}
Context::~Context() { clear(); }
void Context::clear() noexcept {
  if (!impl_) return;
  // Context ownership cannot be transferred. A foreign-thread teardown must
  // not enter a toolkit on the wrong thread; retained provider state remains
  // pinned, rather than risking callbacks into freed objects.
  if (impl_->thread != std::this_thread::get_id()) return;
  try { if (impl_->context && impl_->api) impl_->api->context_destroy(impl_->context); } catch (...) {}
  impl_->context = nullptr; impl_->api = nullptr; impl_->library = nullptr;
  impl_->windows.clear(); impl_->events.clear(); impl_->event_bytes = 0;
  impl_->fault.clear(); impl_->path.clear();
}
Result Context::configure(const std::string &path) {
  if (auto state = impl_->check(false); !state) return state;
  if (!valid_text(path) || path.empty() || !std::filesystem::u8path(path).is_absolute())
    return failure("provider path must be absolute UTF-8 without NUL");
  if (impl_->context)
    return path == impl_->path ? success(static_cast<std::int64_t>(impl_->api->capabilities))
                              : failure("this execution already selected a provider");
  const auto *library = load_provider(path);
  if (!library) return failure("provider could not be loaded or has an incompatible ABI");
  const auto *api = library->api;
  auto probe = impl_->call([&](auto *out) { api->probe(out); });
  if (!probe) return probe;
  if (probe.number != 1) return impl_->protocol();
  nilwv_context_v1 *context = nullptr;
  auto created = impl_->call([&](auto *out) { api->context_create(&context, out); });
  if (!created || !context || created.number != 1) {
    try { if (context) api->context_destroy(context); } catch (...) {}
    return !created ? created : impl_->protocol();
  }
  impl_->api = api; impl_->library = library; impl_->context = context; impl_->path = path;
  return success(static_cast<std::int64_t>(api->capabilities));
}
Result Context::disable_graphics_acceleration() {
  if (auto state = impl_->check(); !state) return state;
  if (!impl_->library->disable_graphics_acceleration) return failure("provider does not support disabling graphics acceleration");
  auto result = impl_->call([&](auto *out) { impl_->library->disable_graphics_acceleration(impl_->context, out); });
  if (result && (!result.text.empty() || result.number != 1)) return impl_->protocol();
  return result;
}
Result Context::window(const std::string &title, std::int64_t width, std::int64_t height) {
  if (auto state = impl_->check(); !state) return state;
  if (!valid_text(title) || width < 1 || width > 16384 || height < 1 || height > 16384)
    return failure("window requires valid text and dimensions from 1 to 16384");
  if (impl_->windows.size() >= NILWV_MAX_WINDOWS) return failure("window limit reached");
  const auto handle = fresh_handle();
  if (!handle) return failure("handle space exhausted");
  auto result = impl_->call([&](auto *out) { impl_->api->window(impl_->context, view(title), width, height, out); });
  return impl_->adopt(std::move(result), handle);
}
Result Context::mount(ui::Context &ui, std::int64_t parent) {
  if (auto state = impl_->check(); !state) return state;
#ifdef __linux__
  if (impl_->windows.size() >= NILWV_MAX_WINDOWS) return failure("window limit reached");
  const auto attach = impl_->library->mount_gtk4;
  if (!attach) return failure("this provider does not support GTK4 child views");
  const auto handle = fresh_handle();
  if (!handle) return failure("handle space exhausted");
  // Only this window retains the hook. Its UI owner keeps a weak reference,
  // so closing the child first or clearing this context retires the hook.
  auto cleanup = std::make_shared<std::function<void()>>([this, handle]() noexcept {
    // A protocol/queue fault forbids ordinary operations. Still retire
    // provider state before GTK detaches this parent, even on a failed close.
    try { if (close(handle)) return; } catch (...) {}
    clear();
  });
  void *box = nullptr;
  auto reserved = ui.reserve_webview(parent, cleanup, box);
  if (!reserved) return failure(reserved.error);
  auto result = impl_->call([&](auto *out) { attach(impl_->context, box, out); });
  return impl_->adopt(std::move(result), handle, std::move(cleanup));
#else
  (void)ui; (void)parent;
  return failure("mounted WebViews are unavailable on this platform");
#endif
}
Result Context::browser(std::int64_t window, std::int64_t command) {
  if (auto state = impl_->check(); !state) return state;
  const auto native = impl_->native_window(window);
  if (!native) return failure("invalid or closed window handle");
  if (command < NILWV_BROWSER_ENABLE || command > NILWV_BROWSER_URI)
    return failure("unknown browser command");
#ifdef __linux__
  const auto invoke = impl_->library->browser;
  if (!invoke) return failure("this provider does not support browser navigation");
  auto result = impl_->call([&](auto *out) { invoke(impl_->context, native, command, out); });
  if (!result) return result;
  const auto number = result.number;
  switch (command) {
  case NILWV_BROWSER_URI:
    // A newly enabled view may not have a current URI yet.
    if (number != 0) return impl_->protocol();
    break;
  case NILWV_BROWSER_POLL:
    if (number == 0 && result.text.empty()) break;
    if (number < NILWV_BROWSER_STARTED || number > NILWV_BROWSER_URI_CHANGED ||
        result.text.empty()) return impl_->protocol();
    result.text.insert(result.text.begin(), static_cast<char>('0' + number));
    break;
  case NILWV_BROWSER_CAN_BACK:
  case NILWV_BROWSER_CAN_FORWARD:
    if ((number != 0 && number != 1) || !result.text.empty()) return impl_->protocol();
    result.text = number ? "1" : "0";
    break;
  default: // ENABLE, BACK, FORWARD, RELOAD, STOP
    if (number != 1 || !result.text.empty()) return impl_->protocol();
    result.text = "1";
    break;
  }
  return {0, std::move(result.text), {}};
#else
  return failure("browser navigation is unavailable on this platform");
#endif
}
Result Context::show(std::int64_t window) {
  return impl_->window_call(window, [&](auto native, auto *out) { impl_->api->show(impl_->context, native, out); });
}
Result Context::window_control(std::int64_t window, std::int64_t command) {
  if (auto state = impl_->check(); !state) return state;
  const auto native = impl_->native_window(window);
  if (!native) return failure("invalid or closed window handle");
  if (command < NILWV_WINDOW_QUERY_STATE || command > NILWV_WINDOW_QUERY_CLIENT_CHROME)
    return failure("invalid window control command");
  if (!impl_->library->window_control) return failure("provider does not support window controls");
  auto result = impl_->call([&](auto *out) {
    impl_->library->window_control(impl_->context, native, command, out);
  });
  if (result) {
    bool valid_number = result.number == 1;
    if (command == NILWV_WINDOW_QUERY_STATE)
      valid_number = (result.number & ~NILWV_WINDOW_STATE_KNOWN_MASK) == 0;
    else if (command == NILWV_WINDOW_QUERY_PRESENTATION)
      valid_number = result.number >= 0;
    else if (command == NILWV_WINDOW_QUERY_CLIENT_CHROME)
      valid_number = result.number == 0 || result.number == 1;
    if (!result.text.empty() || !valid_number) return impl_->protocol();
  }
  return result;
}
Result Context::configure_modal(std::int64_t child, std::int64_t parent) {
  if (auto state = impl_->check(); !state) return state;
  const auto native_child = impl_->native_window(child);
  const auto native_parent = impl_->native_window(parent);
  if (!native_child || !native_parent || child == parent)
    return failure("modal configuration requires two distinct live window handles");
  if (!impl_->library->configure_modal) return failure("provider does not support modal windows");
  auto result = impl_->call([&](auto *out) {
    impl_->library->configure_modal(impl_->context, native_child, native_parent, out);
  });
  if (result && (!result.text.empty() || result.number != 1)) return impl_->protocol();
  return result;
}
Result Context::configure_chrome(std::int64_t window, const std::string &uri) {
  if (auto state = impl_->check(); !state) return state;
  const auto native = impl_->native_window(window);
  if (!native) return failure("invalid or closed window handle");
  if (uri.empty() || !valid_text(uri)) return failure("client chrome requires a valid document URI");
  if (!impl_->library->configure_chrome) return failure("provider does not support client chrome");
  auto result = impl_->call([&](auto *out) {
    impl_->library->configure_chrome(impl_->context, native, view(uri), out);
  });
  if (result && (!result.text.empty() || result.number != 1)) return impl_->protocol();
  return result;
}

Result Context::configure_spelling(std::int64_t window, const std::string &uri) {
  if (auto state = impl_->check(); !state) return state;
  const auto native = impl_->native_window(window);
  if (!native) return failure("invalid or closed window handle");
  if (uri.empty() || !valid_text(uri)) return failure("spelling requires a valid document URI");
  if (!impl_->library->configure_spelling) return failure("provider does not support native spelling suggestions");
  auto result = impl_->call([&](auto *out) {
    impl_->library->configure_spelling(impl_->context, native, view(uri), out);
  });
  if (result && (!result.text.empty() || result.number != 1)) return impl_->protocol();
  return result;
}

Result Context::configure_inspector(std::int64_t window, std::int64_t mode, const std::string &uri) {
  if (auto state = impl_->check(); !state) return state;
  const auto native = impl_->native_window(window);
  if (!native) return failure("invalid or closed window handle");
  if (mode != NILWV_WINDOW_INSPECTOR_TOGGLE && mode != NILWV_WINDOW_INSPECTOR_TOGGLE_AND_DOCK)
    return failure("invalid window inspector mode");
  if (uri.empty() || !valid_text(uri)) return failure("inspector shortcuts require a valid document URI");
  if (!impl_->library->configure_inspector) return failure("provider does not support local window inspector shortcuts");
  auto result = impl_->call([&](auto *out) {
    impl_->library->configure_inspector(impl_->context, native, mode, view(uri), out);
  });
  if (result && (!result.text.empty() || result.number != 1)) return impl_->protocol();
  return result;
}

Result Context::window_bounds(std::int64_t window, std::int64_t x, std::int64_t y,
                              std::int64_t width, std::int64_t height) {
  if (auto state = impl_->check(); !state) return state;
  const auto native = impl_->native_window(window);
  if (!native) return failure("invalid or closed window handle");
  const bool query = !x && !y && ((!width && !height) || (width == -1 && height == -1));
  if (!query && (x < -100000 || x > 100000 || y < -100000 || y > 100000 ||
                width < 1 || width > 16384 || height < 1 || height > 16384))
    return failure("invalid WebView rectangle");
  if (!impl_->library->window_bounds) return failure("provider does not support window bounds");
  auto result = impl_->call([&](auto *out) {
    impl_->library->window_bounds(impl_->context, native, x, y, width, height, out);
  });
  if (result && (result.number != 0 || (query ? result.text.empty() || result.text.size() > 128 ||
                 result.text.front() != '{' || !nilwebview::json_v1::valid_json(result.text) : !result.text.empty())))
    return impl_->protocol();
  return result;
}

Result Context::set_minimum_window_size(std::int64_t window, std::int64_t width, std::int64_t height) {
  if (auto state = impl_->check(); !state) return state;
  const auto native = impl_->native_window(window);
  if (!native) return failure("invalid or closed window handle");
  if (width < 0 || width > 16384 || height < 0 || height > 16384)
    return failure("invalid WebView minimum dimensions");
  if (!impl_->library->set_minimum_window_size) return failure("provider does not support minimum window size");
  auto result = impl_->call([&](auto *out) {
    impl_->library->set_minimum_window_size(impl_->context, native, width, height, out);
  });
  if (result && (result.number != 1 || !result.text.empty())) return impl_->protocol();
  return result;
}

Result Context::preview(std::int64_t window, std::int64_t command, const std::string &argument) {
  if (auto state = impl_->check(); !state) return state;
  const auto native = impl_->native_window(window);
  if (!native) return failure("invalid or closed window handle");
  if (command < NILWV_PREVIEW_OPEN || command > NILWV_PREVIEW_INSPECT_CANCEL || argument.size() > 4096 || !valid_text(argument))
    return failure("invalid isolated WebView command or argument");
  if ((command == NILWV_PREVIEW_OPEN && argument.empty()) ||
      (command == NILWV_PREVIEW_BOUNDS && !argument.empty() && !nilwebview::json_v1::valid_json(argument)) ||
      (command > NILWV_PREVIEW_BOUNDS && command <= NILWV_PREVIEW_STATE && !argument.empty()) ||
      (command >= NILWV_PREVIEW_SNAPSHOT_BEGIN &&
       ((command == NILWV_PREVIEW_SNAPSHOT_BEGIN || command == NILWV_PREVIEW_INSPECT_BEGIN) ? !argument.empty() :
        !capture_ticket_argument(command == NILWV_PREVIEW_SNAPSHOT_READ, argument, NILWV_PREVIEW_SNAPSHOT_MAX_PNG))))
    return failure("invalid isolated WebView command argument");
  if (!impl_->library->preview) return failure("provider does not support isolated loopback previews");
  auto result = impl_->call([&](auto *out) { impl_->library->preview(impl_->context, native, command, view(argument), out); });
  if (result && (result.number != 0 || !preview_result(command, result.text))) return impl_->protocol();
  return result;
}
Result Context::screenshot(std::int64_t window, std::int64_t command, const std::string &argument) {
  if (auto state = impl_->check(); !state) return state;
  const auto native = impl_->native_window(window);
  if (!native) return failure("invalid or closed window handle");
  const bool probe = command == NILWV_SCREENSHOT_PROBE;
  const bool begin = command == NILWV_SCREENSHOT_BEGIN;
  if (command < NILWV_SCREENSHOT_PROBE || command > NILWV_SCREENSHOT_CANCEL ||
      ((probe || begin) ? (!argument.empty() && argument != "screen") :
       !capture_ticket_argument(command == NILWV_SCREENSHOT_READ, argument, NILWV_SCREENSHOT_MAX_PNG)))
    return failure("invalid native screenshot command or argument");
  if (!impl_->library->screenshot)
    return probe ? Result{0, "unavailable", {}} : failure("provider does not support interactive window screenshots");
  auto result = impl_->call([&](auto *out) { impl_->library->screenshot(impl_->context, native, command, view(argument), out); });
  if (!result) return failure("interactive window screenshot failed");
  if (result.number != 0) return impl_->protocol();
  const auto &text = result.text;
  switch (command) {
    case NILWV_SCREENSHOT_PROBE:
      if (text == "pending" || text == "available" || text == "unavailable") return result;
      break;
    case NILWV_SCREENSHOT_BEGIN: {
      std::uint64_t ticket = 0;
      if (parse_capture_decimal(text, ticket) && ticket > 0) return result;
      break;
    }
    case NILWV_SCREENSHOT_POLL:
      if (text == "{\"status\":\"cancelled\"}" ||
          snapshot_status(text, NILWV_SCREENSHOT_MAX_AXIS, NILWV_SCREENSHOT_MAX_PIXELS,
                          NILWV_SCREENSHOT_MAX_PNG)) return result;
      break;
    case NILWV_SCREENSHOT_READ:
      if (snapshot_chunk(text, NILWV_SCREENSHOT_CHUNK)) return result;
      break;
    case NILWV_SCREENSHOT_CANCEL:
      if (text.empty()) return result;
  }
  return impl_->protocol();
}
Result Context::named_screenshot(std::int64_t window, std::int64_t command, const std::string &argument) {
  if (auto state = impl_->check(); !state) return state;
  const auto native = impl_->native_window(window);
  if (!native) return failure("invalid or closed window handle");
  const bool prepare = command == NILWV_NAMED_SCREENSHOT_PREPARE;
  const bool probe = command == NILWV_NAMED_SCREENSHOT_PROBE;
  if (command < NILWV_NAMED_SCREENSHOT_PREPARE || command > NILWV_NAMED_SCREENSHOT_BEGIN_OWNED ||
      (probe ? !argument.empty() :
       prepare ? (argument.empty() || argument.size() > NILWV_NAMED_SCREENSHOT_QUERY_MAX || !valid_text(argument)) :
       !named_ticket_argument(command == NILWV_NAMED_SCREENSHOT_READ, argument)))
    return failure("invalid named screenshot command or argument");
  if (!impl_->library->named_screenshot)
    return command == NILWV_NAMED_SCREENSHOT_CHECK_OWNED ? Result{0, "external", {}} :
           probe ? Result{0, "unavailable", {}} : failure("provider does not support named window screenshots");
  auto result = impl_->call([&](auto *out) { impl_->library->named_screenshot(impl_->context, native, command, view(argument), out); });
  if (!result) return result;
  if (result.number != 0) return impl_->protocol();
  const auto &text = result.text;
  switch (command) {
    case NILWV_NAMED_SCREENSHOT_PROBE:
      if (text == "available" || text == "unavailable") return result;
      break;
    case NILWV_NAMED_SCREENSHOT_PREPARE:
      if (named_preparation(text)) return result;
      break;
    case NILWV_NAMED_SCREENSHOT_CHECK_OWNED:
      if (text == "owned" || text == "external") return result;
      break;
    case NILWV_NAMED_SCREENSHOT_BEGIN:
    case NILWV_NAMED_SCREENSHOT_BEGIN_OWNED:
      if (text == argument) return result;
      break;
    case NILWV_NAMED_SCREENSHOT_POLL:
      if (snapshot_status(text, NILWV_SCREENSHOT_MAX_AXIS, NILWV_SCREENSHOT_MAX_PIXELS,
                          NILWV_SCREENSHOT_MAX_PNG)) return result;
      break;
    case NILWV_NAMED_SCREENSHOT_READ:
      if (snapshot_chunk(text, NILWV_SCREENSHOT_CHUNK)) return result;
      break;
    case NILWV_NAMED_SCREENSHOT_CANCEL:
      if (text.empty()) return result;
  }
  return impl_->protocol();
}
Result Context::clipboard(std::int64_t window, std::int64_t command, const std::string &argument) {
  if (auto state = impl_->check(); !state) return state;
  const auto native = impl_->native_window(window);
  if (!native) return failure("invalid or closed window handle");
  const bool supported = command == NILWV_CLIPBOARD_SUPPORTED;
  const bool clearing = command == NILWV_CLIPBOARD_CLEAR_IF_OWNED;
  if ((!supported && !clearing && command != NILWV_CLIPBOARD_SET_TEXT) || (supported && !argument.empty()) ||
      argument.size() > NILWV_CLIPBOARD_MAX_TEXT_BYTES || !valid_text(argument))
    return failure("clipboard text must be UTF-8 without NUL and at most 65536 bytes");
  if (clearing && !impl_->library->clear_clipboard_text) return success(0);
  if (!clearing && !impl_->library->clipboard)
    return supported ? success(0) : failure("provider does not support native clipboard writes");
  auto result = impl_->call([&](auto *out) {
    if (clearing) impl_->library->clear_clipboard_text(impl_->context, native, view(argument), out);
    else impl_->library->clipboard(impl_->context, native, command, view(argument), out);
  });
  // A provider diagnostic from an operation that receives private text is
  // never suitable for a renderer or log, even if the provider is faulty.
  if (!result) return supported ? result : failure(clearing ? "native clipboard clear failed" : "native clipboard write failed");
  if (!result.text.empty() || (result.number != 1 && (!(supported || clearing) || result.number != 0)))
    return impl_->protocol();
  return result;
}
Result Context::spelling_words(std::int64_t window, std::int64_t command, const std::string &argument) {
  if (auto state = impl_->check(); !state) return state;
  const auto native = impl_->native_window(window);
  if (!native) return failure("invalid or closed window handle");
  if ((command != NILWV_SPELLING_WORDS_REPLACE && command != NILWV_SPELLING_WORDS_TAKE) ||
      (command == NILWV_SPELLING_WORDS_TAKE && !argument.empty()) ||
      argument.size() > NILWV_SPELLING_WORDS_MAX_BYTES || !valid_text(argument))
    return failure("invalid spelling wordlist command or argument");
  if (!impl_->library->spelling_words) return failure("provider does not support private spelling wordlists");
  auto result = impl_->call([&](auto *out) { impl_->library->spelling_words(impl_->context, native, command, view(argument), out); });
  if (result && (result.number != 0 || result.text.size() > NILWV_SPELLING_WORD_MAX_BYTES ||
      result.text.find_first_of("\r\n") != std::string::npos ||
      (command == NILWV_SPELLING_WORDS_REPLACE && !result.text.empty()))) return impl_->protocol();
  return result;
}
Result Context::tray(std::int64_t window, std::int64_t command, const std::string &argument) {
  if (auto state = impl_->check(); !state) return state;
  const auto native = impl_->native_window(window);
  if (!native) return failure("invalid or closed window handle");
  if (command < NILWV_TRAY_CREATE || command > NILWV_TRAY_DESTROY ||
      argument.size() > NILWV_TRAY_MAX_CONFIG_BYTES || !valid_text(argument) ||
      (command == NILWV_TRAY_CREATE ? argument.empty() : !argument.empty()))
    return failure("invalid desktop tray command or configuration");
  if (!impl_->library->tray) return failure("provider does not support a desktop tray");
  auto result = impl_->call([&](auto *out) { impl_->library->tray(impl_->context, native, command, view(argument), out); });
  if (!result) return result;
  if (!result.text.empty() || result.number < 0) return impl_->protocol();
  if (command == NILWV_TRAY_TAKE_ACTION) {
    if (result.number > NILWV_TRAY_MAX_ENTRIES) return impl_->protocol();
  } else if (command == NILWV_TRAY_AVAILABLE) {
    if (result.number > 1) return impl_->protocol();
  } else if (result.number != 1) {
    return impl_->protocol();
  }
  return result;
}
#define NILWV_TEXT_OPERATION(name) \
Result Context::name(std::int64_t window, const std::string &text) { \
  if (!valid_text(text)) return failure("text must be UTF-8 without NUL, at most 1048576 bytes"); \
  return impl_->window_call(window, [&](auto native, auto *out) { impl_->api->name(impl_->context, native, view(text), out); }, true); \
}
NILWV_TEXT_OPERATION(navigate)
NILWV_TEXT_OPERATION(load_html)
NILWV_TEXT_OPERATION(evaluate_function)
#undef NILWV_TEXT_OPERATION

Result Context::select_folder(std::int64_t window, const std::string &title) {
  if (!valid_text(title)) return failure("folder selection title must be bounded UTF-8 without NUL");
  if (auto state = impl_->check(); !state) return state;
  if (!impl_->library->select_folder) return failure("provider does not support folder selection");
  return impl_->window_call(window, [&](auto native, auto *out) {
    impl_->library->select_folder(impl_->context, native, view(title), out);
  }, true);
}

Result Context::select_file(std::int64_t window, const std::string &title, const std::string &filters) {
  if (title.size() > NILWV_FILE_TITLE_MAX_BYTES || !valid_text(title))
    return failure("file selection title must be bounded UTF-8 without NUL");
  if (filters.size() > NILWV_FILE_FILTERS_MAX_BYTES || !nilwebview::json_v1::valid_json(filters))
    return failure("file selection filters must be bounded valid JSON");
  if (auto state = impl_->check(); !state) return state;
  if (!impl_->library->select_file) return failure("provider does not support file selection");
  return impl_->window_call(window, [&](auto native, auto *out) {
    impl_->library->select_file(impl_->context, native, view(title), view(filters), out);
  }, true);
}

Result Context::save_file(std::int64_t window, const std::string &title, const std::string &name, const std::string &filters) {
  if (title.size() > NILWV_FILE_TITLE_MAX_BYTES || !valid_text(title))
    return failure("Save As title must be bounded UTF-8 without NUL");
  if (name.empty() || name.size() > NILWV_FILE_NAME_MAX_BYTES || name == "." || name == ".." ||
      !valid_text(name) || name.find_first_of("/\\:") != std::string::npos ||
      std::any_of(name.begin(), name.end(), [](unsigned char ch) { return ch < 32 || ch == 127; }))
    return failure("Save As requires a suggested basename without separators or control characters");
  if (filters.size() > NILWV_FILE_FILTERS_MAX_BYTES || !nilwebview::json_v1::valid_json(filters))
    return failure("Save As filters must be bounded valid JSON");
  if (auto state = impl_->check(); !state) return state;
  if (!impl_->library->save_file) return failure("provider does not support Save As");
  return impl_->window_call(window, [&](auto native, auto *out) {
    impl_->library->save_file(impl_->context, native, view(title), view(name), view(filters), out);
  }, true);
}

Result Context::microphone(std::int64_t window, std::int64_t command, const std::string &argument) {
  const bool arm = command == NILWV_MICROPHONE_ARM || command == NILWV_MICROPHONE_ARM_SESSION ||
                   command == NILWV_MICROPHONE_ARM_RENEWABLE_SESSION;
  if (command < NILWV_MICROPHONE_REVOKE || command > NILWV_MICROPHONE_RENEWAL_SUPPORTED ||
      (arm ? argument.empty() || argument.size() > NILWV_MICROPHONE_URI_MAX_BYTES || !valid_text(argument) :
             !argument.empty()))
    return failure("invalid WebView microphone command or argument");
  if (auto state = impl_->check(); !state) return state;
  if (!impl_->library->microphone) return failure("provider does not support a microphone lease");
  const auto native = impl_->native_window(window);
  if (!native) return failure("invalid or closed window handle");
  auto result = impl_->call([&](auto *out) {
    impl_->library->microphone(impl_->context, native, command, view(argument), out);
  });
  if (result && (!result.text.empty() || result.number < NILWV_MICROPHONE_IDLE || result.number > NILWV_MICROPHONE_ENDED ||
                 (command == NILWV_MICROPHONE_REVOKE && result.number != NILWV_MICROPHONE_ENDED) ||
                 (arm && result.number != NILWV_MICROPHONE_ARMED) ||
                 (command == NILWV_MICROPHONE_RENEWAL_SUPPORTED && result.number != 1) ||
                 (command == NILWV_MICROPHONE_RENEW_SESSION && result.number != NILWV_MICROPHONE_GRANTED &&
                  result.number != NILWV_MICROPHONE_RENEW_PENDING)))
    return impl_->protocol();
  return result;
}

Result Context::poll(std::int64_t window) {
  if (auto state = impl_->check(); !state) return state;
  const auto native = impl_->native_window(window);
  if (!native) return failure("invalid or closed window handle");
  if (impl_->events.size() >= NILWV_MAX_EVENTS) return failure("release retained event snapshots before polling");
  auto polled = impl_->call([&](auto *out) { impl_->api->poll(impl_->context, native, out); });
  if (!polled || polled.number == 0) return polled;
  if (polled.number < 0) return impl_->protocol();
  struct Release {
    Impl *state; std::int64_t handle; bool active = true;
    Result run() { active = false; return state->call([&](auto *out) { state->api->release_event(state->context, handle, out); }); }
    ~Release() { if (active) { try { run(); } catch (...) {} } }
  } release{impl_.get(), polled.number};
  Impl::Event event;
  for (std::size_t i = 0; i < number_fields.size(); ++i) {
    const std::string key = number_fields[i];
    auto field = impl_->call([&](auto *out) { impl_->api->event_number(impl_->context, polled.number, view(key), out); });
    if (!field) return field;
    event.numbers[i] = field.number;
  }
  for (std::size_t i = 0; i < text_fields.size(); ++i) {
    const std::string key = text_fields[i];
    auto field = impl_->call([&](auto *out) { impl_->api->event_text(impl_->context, polled.number, view(key), out); });
    if (!field) return field;
    event.bytes += field.text.size(); event.texts[i] = std::move(field.text);
  }
  const auto &n = event.numbers;
  const auto kind = n[1];
  const bool folder_event = kind == NILWV_EVENT_FOLDER_SELECTION_COMPLETED || kind == NILWV_EVENT_FOLDER_SELECTION_FAILED;
  const bool file_event = kind == NILWV_EVENT_FILE_SELECTION_COMPLETED || kind == NILWV_EVENT_FILE_SELECTION_FAILED;
  const bool selection_completed = kind == NILWV_EVENT_FOLDER_SELECTION_COMPLETED || kind == NILWV_EVENT_FILE_SELECTION_COMPLETED;
  if (n[0] != native || kind < NILWV_EVENT_READY ||
      (kind > NILWV_EVENT_PROVIDER_FAILED && !(folder_event && impl_->library->select_folder) &&
       !(file_event && (impl_->library->select_file || impl_->library->save_file))) ||
      n[2] <= 0 || n[3] < 0 || n[4] < 0 || n[4] > NILWV_VALUE_UNDEFINED ||
      n[5] < 0 || n[5] > NILWV_SOURCE_NATIVE_ORIGIN || n[6] < 0 || n[6] > NILWV_FRAME_CHILD ||
      n[7] < 0 || n[7] > NILWV_FAILURE_CANCELLED) return impl_->protocol();
  const auto caps = impl_->api->capabilities;
  if ((n[5] == NILWV_SOURCE_UNKNOWN && (!event.texts[1].empty() || !event.texts[2].empty())) ||
      (n[5] == NILWV_SOURCE_NATIVE_URL && (event.texts[1].empty() || !event.texts[2].empty() || !(caps & NILWV_CAP_MESSAGE_URL))) ||
      (n[5] == NILWV_SOURCE_NATIVE_ORIGIN && (event.texts[2].empty() || !(caps & NILWV_CAP_MESSAGE_ORIGIN))) ||
      (!event.texts[1].empty() && !(caps & NILWV_CAP_MESSAGE_URL)) ||
      (!event.texts[2].empty() && !(caps & NILWV_CAP_MESSAGE_ORIGIN)) ||
      (n[6] != NILWV_FRAME_UNKNOWN && !(caps & NILWV_CAP_MESSAGE_FRAME))) return impl_->protocol();
  if (n[4] == NILWV_VALUE_JSON) {
    if (!nilwebview::json_v1::valid_json(event.texts[0])) return impl_->protocol();
  } else if (!event.texts[0].empty()) return impl_->protocol();
  const bool completion = folder_event || file_event ||
      (kind >= NILWV_EVENT_NAVIGATION_COMPLETED && kind <= NILWV_EVENT_SCRIPT_FAILED);
  const bool failed = kind == NILWV_EVENT_INITIALIZATION_FAILED || kind == NILWV_EVENT_NAVIGATION_FAILED ||
                      kind == NILWV_EVENT_SCRIPT_FAILED || kind == NILWV_EVENT_PROVIDER_FAILED ||
                      kind == NILWV_EVENT_FOLDER_SELECTION_FAILED || kind == NILWV_EVENT_FILE_SELECTION_FAILED;
  if ((completion ? n[3] <= 0 : n[3] != 0) || (failed ? n[7] == 0 : n[7] != 0) ||
      (kind != NILWV_EVENT_PAGE_MESSAGE && (n[5] != NILWV_SOURCE_UNKNOWN || n[6] != NILWV_FRAME_UNKNOWN)))
    return impl_->protocol();
  if (kind == NILWV_EVENT_PAGE_MESSAGE || kind == NILWV_EVENT_NAVIGATION_COMPLETED ||
      kind == NILWV_EVENT_NAVIGATION_REQUESTED || selection_completed) {
    if (n[4] != NILWV_VALUE_JSON) return impl_->protocol();
  } else if (kind == NILWV_EVENT_SCRIPT_COMPLETED) {
    if (n[4] != NILWV_VALUE_JSON && n[4] != NILWV_VALUE_UNDEFINED) return impl_->protocol();
  } else if (kind == NILWV_EVENT_NAVIGATION_FAILED) {
    if (n[4] == NILWV_VALUE_UNDEFINED) return impl_->protocol();
  } else if (n[4] != NILWV_VALUE_NONE) return impl_->protocol();
  if ((kind == NILWV_EVENT_NAVIGATION_COMPLETED || kind == NILWV_EVENT_NAVIGATION_REQUESTED ||
       kind == NILWV_EVENT_NAVIGATION_FAILED || selection_completed) &&
       n[4] == NILWV_VALUE_JSON && !(selection_completed && event.texts[0] == "null")) {
    const auto first = event.texts[0].find_first_not_of(" \t\n\r");
    if (first == std::string::npos || event.texts[0][first] != '"') return impl_->protocol();
  }
  auto released = release.run();
  if (!released || released.number != 1) return impl_->protocol();
  if (event.bytes > NILWV_MAX_QUEUED_BYTES - impl_->event_bytes) {
    impl_->fault = "retained event byte limit exceeded; close the execution context";
    return failure(impl_->fault);
  }
  event.numbers[0] = window;
  const auto handle = fresh_handle();
  if (!handle) return failure("handle space exhausted");
  const auto bytes = event.bytes;
  impl_->events.emplace(handle, std::move(event)); impl_->event_bytes += bytes;
  return success(handle);
}
Result Context::event_number(std::int64_t snapshot, const std::string &field) {
  if (auto state = impl_->check(); !state) return state;
  const auto event = impl_->events.find(snapshot);
  const auto index = field_index(number_fields, field);
  if (event == impl_->events.end()) return failure("invalid or released event handle");
  if (index == number_fields.size()) return failure("unknown numeric event field");
  return success(event->second.numbers[index]);
}
Result Context::event_text(std::int64_t snapshot, const std::string &field) {
  if (auto state = impl_->check(); !state) return state;
  const auto event = impl_->events.find(snapshot);
  const auto index = field_index(text_fields, field);
  if (event == impl_->events.end()) return failure("invalid or released event handle");
  if (index == text_fields.size()) return failure("unknown text event field");
  return {0, event->second.texts[index], {}};
}
Result Context::release_event(std::int64_t snapshot) {
  if (auto state = impl_->check(); !state) return state;
  const auto event = impl_->events.find(snapshot);
  if (event == impl_->events.end()) return failure("invalid or released event handle");
  impl_->event_bytes -= event->second.bytes; impl_->events.erase(event);
  return success();
}
Result Context::close(std::int64_t window) {
  auto result = impl_->window_call(window, [&](auto native, auto *out) { impl_->api->close(impl_->context, native, out); });
  if (!result) return result;
  impl_->windows.erase(window);
  for (auto it = impl_->events.begin(); it != impl_->events.end();) {
    if (it->second.numbers[0] == window) { impl_->event_bytes -= it->second.bytes; it = impl_->events.erase(it); }
    else ++it;
  }
  return success();
}
} // namespace ny::webview

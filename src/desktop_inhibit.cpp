#include "desktop_inhibit.hpp"

#include <atomic>
#include <limits>

#ifdef NIL_ENABLE_DESKTOP_INHIBIT
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

#include <gio/gio.h>
#endif

namespace ny::desktop_inhibit {
namespace {
enum class Status { pending, active, unavailable };
std::atomic<std::int64_t> tickets{1};
} // namespace

struct Lease {
  std::atomic<Status> state{Status::pending};
#ifdef NIL_ENABLE_DESKTOP_INHIBIT
  std::mutex mutex;
  std::condition_variable wake;
  bool stopped = false;
  std::unique_ptr<GCancellable, decltype(&g_object_unref)> cancellation{
      g_cancellable_new(), &g_object_unref};
#endif
};

std::int64_t next_ticket() noexcept {
  auto ticket = tickets.load(std::memory_order_relaxed);
  while (ticket < (std::numeric_limits<std::int64_t>::max)()) {
    if (tickets.compare_exchange_weak(ticket, ticket + 1, std::memory_order_relaxed))
      return ticket;
  }
  return 0;
}

const char *status(const Lease &lease) noexcept {
  switch (lease.state.load(std::memory_order_acquire)) {
  case Status::pending: return "pending";
  case Status::active: return "active";
  case Status::unavailable: return "unavailable";
  }
  return "unavailable";
}

void release(Lease &lease) noexcept {
#ifdef NIL_ENABLE_DESKTOP_INHIBIT
  {
    const std::scoped_lock guard(lease.mutex);
    lease.stopped = true;
  }
  g_cancellable_cancel(lease.cancellation.get());
  lease.wake.notify_one();
#else
  (void)lease;
#endif
}

#ifdef NIL_ENABLE_DESKTOP_INHIBIT
namespace {
constexpr int timeout_ms = 600;
constexpr std::size_t max_label = 512;
std::atomic<unsigned> workers{0};

template<class T>
using Object = std::unique_ptr<T, decltype(&g_object_unref)>;
using Variant = std::unique_ptr<GVariant, decltype(&g_variant_unref)>;

struct Service {
  const char *name;
  const char *interface;
  const char *path;
  const char *release;
  bool gnome;
};

constexpr Service services[] = {
    {"org.gnome.SessionManager", "org.gnome.SessionManager", "/org/gnome/SessionManager", "Uninhibit", true},
    {"org.freedesktop.PowerManagement", "org.freedesktop.PowerManagement.Inhibit",
     "/org/freedesktop/PowerManagement/Inhibit", "UnInhibit", false},
};

bool label_valid(std::string_view value) {
  if (value.empty() || value.size() > max_label ||
      !g_utf8_validate(value.data(), value.size(), nullptr))
    return false;
  for (unsigned char ch : value) {
    if (ch < 32 || ch == 127) return false;
  }
  return true;
}

Object<GDBusConnection> open_connection(const std::string &address, Lease &lease) {
  std::unique_ptr<GMainContext, decltype(&g_main_context_unref)> context{
      g_main_context_new(), &g_main_context_unref};
  std::unique_ptr<GMainLoop, decltype(&g_main_loop_unref)> loop{
      g_main_loop_new(context.get(), FALSE), &g_main_loop_unref};
  std::unique_ptr<GSource, decltype(&g_source_unref)> deadline{
      g_timeout_source_new(timeout_ms), &g_source_unref};
  struct Completion {
    GMainLoop *waiting;
    GDBusConnection *connection = nullptr;
  } opened{loop.get()};
  g_main_context_push_thread_default(context.get());
  g_source_set_callback(deadline.get(), [](gpointer cancelled) -> gboolean {
    g_cancellable_cancel(G_CANCELLABLE(cancelled));
    return G_SOURCE_REMOVE;
  }, lease.cancellation.get(), nullptr);
  g_source_attach(deadline.get(), context.get());
  g_dbus_connection_new_for_address(address.c_str(), static_cast<GDBusConnectionFlags>(
      G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION),
      nullptr, lease.cancellation.get(), [](GObject *, GAsyncResult *reply, gpointer data) {
        auto &ready = *static_cast<Completion *>(data);
        ready.connection = g_dbus_connection_new_for_address_finish(reply, nullptr);
        g_main_loop_quit(ready.waiting);
      }, &opened);
  g_main_loop_run(loop.get());
  g_source_destroy(deadline.get());
  g_main_context_pop_thread_default(context.get());
  if (opened.connection) g_dbus_connection_set_exit_on_close(opened.connection, FALSE);
  return {opened.connection, &g_object_unref};
}

std::string owner_of(GDBusConnection *connection, const Service &service, GCancellable *cancel) {
  Variant reply{g_dbus_connection_call_sync(connection, "org.freedesktop.DBus", "/org/freedesktop/DBus",
      "org.freedesktop.DBus", "GetNameOwner", g_variant_new("(s)", service.name), G_VARIANT_TYPE("(s)"),
      G_DBUS_CALL_FLAGS_NO_AUTO_START, timeout_ms, cancel, nullptr), &g_variant_unref};
  if (!reply) return {};
  const gchar *owner = nullptr;
  g_variant_get(reply.get(), "(&s)", &owner);
  return g_dbus_is_unique_name(owner) ? owner : "";
}

void renew_until_released(GDBusConnection *connection, Lease &lease, const Service &service,
                          const std::string &owner, guint32 cookie) {
  {
    std::unique_lock lock(lease.mutex);
    if (!lease.stopped) lease.state.store(Status::active, std::memory_order_release);
    while (!lease.wake.wait_for(lock, std::chrono::seconds(2), [&] { return lease.stopped; })) {
      lock.unlock();
      const bool same_owner = owner_of(connection, service, lease.cancellation.get()) == owner;
      lock.lock();
      if (!same_owner) break;
    }
  }
  Variant reply{g_dbus_connection_call_sync(connection, owner.c_str(), service.path, service.interface,
      service.release, g_variant_new("(u)", cookie), G_VARIANT_TYPE_UNIT, G_DBUS_CALL_FLAGS_NO_AUTO_START,
      timeout_ms, nullptr, nullptr), &g_variant_unref};
}

void hold_lease(Lease &lease, const std::string &address, const std::string &application,
                const std::string &reason) {
  auto connection = open_connection(address, lease);
  if (!connection) return;
  for (const auto &service : services) {
    if (g_cancellable_is_cancelled(lease.cancellation.get())) break;
    const auto owner = owner_of(connection.get(), service, lease.cancellation.get());
    if (owner.empty()) continue;
    // Session suspend only. Flag 8 would also inhibit marking the session
    // idle, which can prevent the display from blanking or locking.
    GVariant *arguments = service.gnome ? g_variant_new("(susu)", application.c_str(),
        0u, reason.c_str(), 4u) : g_variant_new("(ss)", application.c_str(), reason.c_str());
    GError *failure = nullptr;
    Variant reply{g_dbus_connection_call_sync(connection.get(), owner.c_str(), service.path, service.interface,
        "Inhibit", arguments, G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NO_AUTO_START,
        timeout_ms, lease.cancellation.get(), &failure), &g_variant_unref};
    const std::unique_ptr<GError, decltype(&g_error_free)> error{failure, &g_error_free};
    if (reply) {
      guint32 cookie = 0;
      g_variant_get(reply.get(), "(u)", &cookie);
      renew_until_released(connection.get(), lease, service, owner, cookie);
      break;
    }
    // Switch backends only when the first owner could not have taken a lock.
    // In particular, a timeout could arrive after the service applied it.
    if (!error || !(g_error_matches(error.get(), G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD) ||
                    g_error_matches(error.get(), G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_OBJECT) ||
                    g_error_matches(error.get(), G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_INTERFACE) ||
                    g_error_matches(error.get(), G_DBUS_ERROR, G_DBUS_ERROR_NAME_HAS_NO_OWNER) ||
                    g_error_matches(error.get(), G_DBUS_ERROR, G_DBUS_ERROR_SERVICE_UNKNOWN)))
      break;
  }
  // Closing a private bus client also discards leases whose replies were
  // cancelled or lost. A healthy service ties cookies to their D-Bus sender.
  g_dbus_connection_close(connection.get(), nullptr, nullptr, nullptr);
}
} // namespace
#endif

Request begin(std::string_view application, std::string_view reason) {
#ifdef NIL_ENABLE_DESKTOP_INHIBIT
  if (!label_valid(application) || !label_valid(reason))
    return {{}, "Desktop sleep inhibitor needs an application name and reason."};
  const auto *supplied_address = g_getenv("DBUS_SESSION_BUS_ADDRESS");
  const std::string_view address = supplied_address ? supplied_address : "";
  if (address.substr(0, 5) != "unix:" || address.size() > 4096 ||
      address.find(';') != std::string_view::npos || !g_dbus_is_address(supplied_address))
    return {{}, "No supported local desktop session bus is available."};
  auto used = workers.load(std::memory_order_relaxed);
  while (used < maximum_leases) {
    if (!workers.compare_exchange_weak(used, used + 1, std::memory_order_relaxed)) continue;
    try {
      auto lease = std::make_shared<Lease>();
      std::thread([lease, bus = std::string(address), who = std::string(application), why = std::string(reason)] {
        try {
          hold_lease(*lease, bus, who, why);
        } catch (...) {
          // Leave the failed/closed lease observable and release the worker slot.
        }
        lease->state.store(Status::unavailable, std::memory_order_release);
        workers.fetch_sub(1, std::memory_order_relaxed);
      }).detach();
      return {std::move(lease), {}};
    } catch (...) {
      workers.fetch_sub(1, std::memory_order_relaxed);
      return {{}, "Could not start the desktop sleep inhibitor."};
    }
  }
  return {{}, "Too many desktop sleep inhibitors are open."};
#else
  (void)application;
  (void)reason;
  return {{}, "This NIL build has no desktop sleep inhibitor."};
#endif
}

} // namespace ny::desktop_inhibit

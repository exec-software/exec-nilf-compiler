#include "process_support.hpp"

#if defined(__linux__) && defined(__GLIBC__)
#if __GLIBC_PREREQ(2, 34)
#define NIL_HAS_LINUX_PROCESS 1
#endif
#endif

#ifdef NIL_HAS_LINUX_PROCESS
#include "../../common/sealed_file.hpp"
#include "../../common/strict_json.hpp"
#include "secure_workspace_mutation.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <fstream>
#include <limits>
#include <mutex>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <sstream>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <termios.h>
#include <thread>
#include <unistd.h>
#include <unordered_set>

extern char **environ;
#endif

namespace ny::process_support {

#ifdef NIL_HAS_LINUX_PROCESS
namespace {
using detail::workspace::WorkspaceFd;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

constexpr std::size_t input_limit = 8 * 1024 * 1024;
constexpr std::size_t terminal_write_limit = 16 * 1024;
constexpr std::size_t terminal_queue_limit = 64 * 1024;
constexpr std::size_t duplex_input_limit = 1024 * 1024;
constexpr std::int64_t output_limit = 16 * 1024 * 1024;
constexpr std::int64_t timeout_limit_ms = 60 * 60 * 1000;
constexpr std::int64_t minimum_terminal_history = 4 * 1024;
constexpr std::int64_t maximum_terminal_history = 1024 * 1024;
constexpr auto stop_grace = 3s;
enum class InputMode { fixed, terminal, duplex, streaming_terminal, background, detached };

bool terminal_mode(InputMode mode) noexcept {
  return mode == InputMode::terminal || mode == InputMode::streaming_terminal;
}

bool rolling_mode(InputMode mode) noexcept {
  return mode == InputMode::streaming_terminal || mode == InputMode::background;
}

// Leave an incomplete prefix for the next read until the source is exhausted.
// Replace malformed prefixes and raw NULs so the output can travel as NILData text.
std::size_t append_display_text(std::string_view bytes, bool final, std::string &output) {
  output.reserve(bytes.size());
  std::size_t offset = 0;
  while (offset < bytes.size()) {
    constexpr std::string_view replacement = "\xef\xbf\xbd";
    const auto lead = static_cast<unsigned char>(bytes[offset]);
    if (lead < 0x80) {
      if (lead == 0)
        output.append(replacement);
      else
        output.push_back(bytes[offset]);
      ++offset;
      continue;
    }

    int width = 0;
    unsigned char minimum = 0x80, maximum = 0xbf;
    if (lead >= 0xc2 && lead <= 0xdf) {
      width = 2;
    } else if (lead >= 0xe0 && lead <= 0xef) {
      width = 3;
      if (lead == 0xe0) minimum = 0xa0; // Exclude overlong encodings.
      if (lead == 0xed) maximum = 0x9f; // Exclude surrogate scalars.
    } else if (lead >= 0xf0 && lead <= 0xf4) {
      width = 4;
      if (lead == 0xf0) minimum = 0x90;
      if (lead == 0xf4) maximum = 0x8f;
    }

    std::size_t count = 1;
    if (width != 0) {
      while (count < static_cast<std::size_t>(width) && offset + count < bytes.size()) {
        const auto continuation = static_cast<unsigned char>(bytes[offset + count]);
        if (continuation < minimum || continuation > maximum)
          break;
        ++count;
        minimum = 0x80;
        maximum = 0xbf;
      }
      if (count == static_cast<std::size_t>(width)) {
        output.append(bytes.substr(offset, count));
        offset += count;
        continue;
      }
      if (!final && offset + count == bytes.size())
        break;
    }
    output.append(replacement);
    offset += count;
  }
  return offset;
}

WorkspaceFd above_standard_descriptors(WorkspaceFd descriptor) {
  if (!descriptor || descriptor.get() > STDERR_FILENO)
    return descriptor;
  return WorkspaceFd(::fcntl(descriptor.get(), F_DUPFD_CLOEXEC,
                            STDERR_FILENO + 1));
}

bool make_pipe(WorkspaceFd &read_end, WorkspaceFd &write_end, bool nonblocking_reader) {
  int ends[2];
  if (::pipe2(ends, O_CLOEXEC) < 0)
    return false;
  read_end = above_standard_descriptors(WorkspaceFd(ends[0]));
  write_end = above_standard_descriptors(WorkspaceFd(ends[1]));
  return read_end && write_end &&
      ::fcntl(nonblocking_reader ? read_end.get() : write_end.get(), F_SETFL, O_NONBLOCK) == 0;
}

WorkspaceFd prepare_input(const std::string &input) {
  if (input.empty())
    return above_standard_descriptors(WorkspaceFd(::open("/dev/null", O_RDONLY | O_CLOEXEC)));

  return above_standard_descriptors(WorkspaceFd(nil::detail::create_sealed_file("nil-process-input", input)));
}

std::optional<winsize> terminal_size(std::int64_t columns, std::int64_t rows) {
  if (columns < 2 || columns > 4096 || rows < 2 || rows > 4096)
    return std::nullopt;
  winsize geometry{};
  geometry.ws_col = static_cast<unsigned short>(columns);
  geometry.ws_row = static_cast<unsigned short>(rows);
  return geometry;
}

bool prepare_terminal(WorkspaceFd &master, WorkspaceFd &slave, const winsize &geometry) {
  master = above_standard_descriptors(
      WorkspaceFd(::posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC | O_NONBLOCK)));
  if (!master || ::grantpt(master.get()) < 0 || ::unlockpt(master.get()) < 0)
    return false;
  slave = above_standard_descriptors(
      WorkspaceFd(::ioctl(master.get(), TIOCGPTPEER, O_RDWR | O_NOCTTY | O_CLOEXEC)));
  if (!slave)
    return false;
  termios settings{};
  if (::tcgetattr(slave.get(), &settings) < 0)
    return false;
  settings.c_iflag |= IUTF8;
  return ::tcsetattr(slave.get(), TCSANOW, &settings) == 0 &&
      ::ioctl(slave.get(), TIOCSWINSZ, &geometry) == 0;
}

struct SpawnActions {
  posix_spawn_file_actions_t data;
  int error = ::posix_spawn_file_actions_init(&data);
  ~SpawnActions() { if (!error) ::posix_spawn_file_actions_destroy(&data); }
};

struct SpawnAttributes {
  posix_spawnattr_t data;
  int error = ::posix_spawnattr_init(&data);
  ~SpawnAttributes() { if (!error) ::posix_spawnattr_destroy(&data); }
};

int spawn(pid_t &pid, const std::string &executable, std::vector<char *> &argv,
          int directory, int input, int output, int error, InputMode mode,
          char *const *child_environment = environ, int extra_directory = -1) {
  SpawnActions actions;
  SpawnAttributes attributes;
  if (actions.error)
    return actions.error;
  if (attributes.error)
    return attributes.error;

  sigset_t mask, defaults;
  ::sigemptyset(&mask);
  ::sigemptyset(&defaults);
  ::sigaddset(&defaults, SIGINT);
  ::sigaddset(&defaults, SIGTERM);
  ::sigaddset(&defaults, SIGPIPE);
  const bool terminal = terminal_mode(mode);
  const bool own_session = terminal || mode == InputMode::detached;
  if (own_session) {
    for (const int signal : {SIGHUP, SIGQUIT, SIGTSTP, SIGTTIN, SIGTTOU, SIGWINCH})
      ::sigaddset(&defaults, signal);
  }
  const short group = own_session ? POSIX_SPAWN_SETSID : POSIX_SPAWN_SETPGROUP;
  if (const int status = ::posix_spawnattr_setflags(
          &attributes.data, group | POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF))
    return status;
  if (!own_session) {
    if (const int status = ::posix_spawnattr_setpgroup(&attributes.data, 0))
      return status;
  }
  if (const int status = ::posix_spawnattr_setsigmask(&attributes.data, &mask))
    return status;
  if (const int status = ::posix_spawnattr_setsigdefault(&attributes.data, &defaults))
    return status;
  if (terminal) {
    // Spawn creates the session before running its file actions. Open the
    // retained peer without O_NOCTTY so the kernel assigns its controlling
    // terminal and foreground group. Inheritance via dup2 alone cannot do so.
    const auto slave = "/proc/self/fd/" + std::to_string(input);
    if (const int status = ::posix_spawn_file_actions_addopen(
            &actions.data, STDIN_FILENO, slave.c_str(), O_RDWR, 0))
      return status;
    output = error = STDIN_FILENO;
  } else {
    if (const int status = ::posix_spawn_file_actions_adddup2(&actions.data, input, STDIN_FILENO))
      return status;
  }
  if (const int status = ::posix_spawn_file_actions_adddup2(&actions.data, output, STDOUT_FILENO))
    return status;
  if (const int status = ::posix_spawn_file_actions_adddup2(&actions.data, error, STDERR_FILENO))
    return status;
  if (const int status = ::posix_spawn_file_actions_addfchdir_np(&actions.data, directory))
    return status;
  const int extra_descriptor = STDERR_FILENO + 1;
  if (extra_directory >= 0) {
    // Duplicate only after the initial descriptors and cwd have been set. This
    // also clears CLOEXEC if the verified directory already occupies the slot.
    if (const int status = ::posix_spawn_file_actions_adddup2(&actions.data, extra_directory, extra_descriptor))
      return status;
  }
  if (const int status = ::posix_spawn_file_actions_addclosefrom_np(
          &actions.data, extra_descriptor + (extra_directory >= 0 ? 1 : 0)))
    return status;
  char terminal_type[] = "TERM=xterm-256color";
  char terminal_color[] = "COLORTERM=truecolor";
  const bool streaming = mode == InputMode::streaming_terminal;
  std::vector<char *> environment;
  if (terminal) {
    for (auto entry = child_environment; *entry != nullptr; ++entry) {
      const std::string_view setting(*entry);
      if (setting.substr(0, 5) != "TERM=" && (!streaming || setting.substr(0, 10) != "COLORTERM="))
        environment.push_back(*entry);
    }
    environment.push_back(terminal_type);
    if (streaming)
      environment.push_back(terminal_color);
    environment.push_back(nullptr);
  }
  return ::posix_spawn(&pid, executable.c_str(), &actions.data, &attributes.data, argv.data(),
                       terminal ? environment.data() : child_environment);
}

void signal_terminal_session(pid_t leader, int terminal, int signal) noexcept {
  ::kill(-leader, signal);
#if defined(SYS_pidfd_open) && defined(SYS_pidfd_send_signal)
  // Shell job control gives foreground and background commands different
  // groups in the retained leader's session. Signal those members by pidfd.
  const WorkspaceFd probe(static_cast<int>(::syscall(SYS_pidfd_open, leader, 0)));
  if (probe) {
    if (auto *directory = ::opendir("/proc")) {
      while (const auto *entry = ::readdir(directory)) {
        pid_t pid = 0;
        const auto *end = entry->d_name + std::strlen(entry->d_name);
        const auto parsed = std::from_chars(entry->d_name, end, pid);
        if (parsed.ec != std::errc{} || parsed.ptr != end || pid <= 0 || pid == leader ||
            ::getsid(pid) != leader)
          continue;
        const WorkspaceFd member(static_cast<int>(::syscall(SYS_pidfd_open, pid, 0)));
        if (member && ::getsid(pid) == leader)
          (void)::syscall(SYS_pidfd_send_signal, member.get(), signal, nullptr, 0);
      }
      ::closedir(directory);
      return;
    }
  }
#endif
  const auto foreground = terminal < 0 ? -1 : ::tcgetpgrp(terminal);
  if (foreground > 0 && foreground != leader && ::getsid(foreground) == leader)
    ::kill(-foreground, signal);
}

// The caller must still own the unreaped leader. Retaining that identity
// prevents a reused PID from turning the group signal into somebody else's.
void kill_and_reap(pid_t pid, Result &result) noexcept {
  ::kill(-pid, SIGKILL);
  int status = 0;
  pid_t waited;
  do {
    waited = ::waitpid(pid, &status, 0);
  } while (waited < 0 && errno == EINTR);
  if (waited != pid) {
    result.error = "could not collect child exit status";
  } else if (WIFSIGNALED(status)) {
    result.signal = WTERMSIG(status);
    result.exit_code = 128 + result.signal;
  } else if (WIFEXITED(status)) {
    result.exit_code = WEXITSTATUS(status);
  }
}

} // namespace

enum class StopRequest : std::uint8_t { none, cancel, force };

struct Job {
  Job(InputMode mode, std::size_t history_bytes) : terminal_history(history_bytes), input_mode(mode),
      input_open(terminal_mode(mode) || mode == InputMode::duplex) {}

  std::atomic<StopRequest> stop_request{StopRequest::none};
  std::atomic<bool> finished{false};
  std::mutex capture_mutex;
  Result result;
  std::vector<char> terminal_history;
  std::uint64_t terminal_end = 0;
  std::thread worker;
  const InputMode input_mode;
  pid_t rolling_leader = -1;
  WorkspaceFd rolling_pidfd;
  std::mutex input_mutex;
  bool input_open;
  bool input_eof = false;
  std::string queued_input;
  std::optional<winsize> terminal_resize;

  ~Job() {
    if (worker.joinable()) {
      cancel(*this);
      worker.join();
    }
  }

  bool stopping() const noexcept {
    return stop_request.load(std::memory_order_relaxed) != StopRequest::none;
  }

  void run(pid_t pid, Clock::time_point deadline, std::size_t limit,
           std::array<WorkspaceFd, 2> streams, WorkspaceFd duplex_input) noexcept {
    bool owns_child = true;
    try {
      if (duplex_input) {
        // The worker alone writes the child pipe. A broken pipe must not
        // terminate the host or change its process-wide signal handlers.
        sigset_t blocked;
        ::sigemptyset(&blocked);
        ::sigaddset(&blocked, SIGPIPE);
        if (::pthread_sigmask(SIG_BLOCK, &blocked, nullptr) != 0)
          result.error = "could not configure supervisor signal mask";
      }
      if (!result.error)
        capture(pid, deadline, limit, streams, duplex_input, owns_child);
    } catch (...) {
      result.error = "could not retain child output";
    }
    if (owns_child && input_mode == InputMode::streaming_terminal)
      signal_terminal_session(pid, streams[0].get(), SIGKILL);
    if (owns_child)
      kill_and_reap(pid, result);
    for (auto &stream : streams)
      stream = WorkspaceFd{};
    if (terminal_mode(input_mode) || input_mode == InputMode::duplex)
      discard_input();
    finished.store(true, std::memory_order_release);
  }

  void discard_input() {
    std::lock_guard lock(input_mutex);
    input_open = false;
    queued_input.clear();
    terminal_resize.reset();
  }

  bool input_wants_write(int descriptor) {
    std::lock_guard lock(input_mutex);
    if (terminal_resize) {
      if (::ioctl(descriptor, TIOCSWINSZ, &*terminal_resize) < 0 && errno == EINTR)
        return !queued_input.empty();
      terminal_resize.reset();
    }
    return !queued_input.empty();
  }

  bool input_drained_for_close() {
    std::lock_guard lock(input_mutex);
    return input_eof && queued_input.empty();
  }

  void send_input(int descriptor) {
    std::lock_guard lock(input_mutex);
    if (queued_input.empty())
      return;
    const auto count = ::write(descriptor, queued_input.data(), queued_input.size());
    if (count > 0)
      queued_input.erase(0, static_cast<std::size_t>(count));
    else if (count == 0 || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) {
      input_open = false;
      queued_input.clear();
    }
  }

  void retain_terminal_output(std::string_view bytes) {
    std::lock_guard lock(capture_mutex);
    const auto capacity = terminal_history.size();
    const auto skipped = bytes.size() > capacity ? bytes.size() - capacity : 0;
    const auto start = static_cast<std::size_t>((terminal_end + skipped) % capacity);
    terminal_end += bytes.size();
    bytes.remove_prefix(skipped);
    const auto first = std::min(bytes.size(), capacity - start);
    std::copy_n(bytes.begin(), first, terminal_history.begin() + start);
    std::copy(bytes.begin() + first, bytes.end(), terminal_history.begin());
  }

  void capture(pid_t pid, Clock::time_point deadline, std::size_t limit,
               std::array<WorkspaceFd, 2> &streams, WorkspaceFd &duplex_input, bool &owns_child) {
    auto kill_at = Clock::time_point::max();
    bool leader_exited = false;
    const bool terminal = terminal_mode(input_mode);
    const bool streaming = rolling_mode(input_mode);
    for (;;) {
      if (!leader_exited) {
        siginfo_t status{};
        if (::waitid(P_PID, static_cast<id_t>(pid), &status, WEXITED | WNOHANG | WNOWAIT) < 0) {
          if (errno == EINTR)
            continue;
          if (errno == ECHILD)
            owns_child = false;
          result.error = "could not observe child exit status";
          return;
        }
        leader_exited = status.si_pid == pid;
      }
      if (leader_exited && !streams[0] && !streams[1])
        return;

      const auto now = Clock::now();
      const auto stop = stop_request.load(std::memory_order_relaxed);
      if (stop == StopRequest::force) {
        // The worker still owns the unreaped session leader. Its finalizer
        // signals the whole terminal session with SIGKILL before reaping it.
        if (!result.timed_out)
          result.cancelled = true;
        return;
      }
      if (kill_at == Clock::time_point::max()) {
        result.cancelled = stop == StopRequest::cancel;
        result.timed_out = !result.cancelled && now >= deadline;
        if (result.cancelled || result.timed_out || result.output_limited || (streaming && leader_exited)) {
          if (input_mode == InputMode::streaming_terminal)
            signal_terminal_session(pid, streams[0].get(), SIGHUP);
          else
            ::kill(-pid, SIGTERM);
          kill_at = now + stop_grace;
        }
      }
      if (now >= kill_at)
        return;

      short primary_events = POLLIN;
      if (terminal && streams[0] && input_wants_write(streams[0].get()))
        primary_events |= POLLOUT;
      if (duplex_input && input_drained_for_close()) {
        duplex_input = WorkspaceFd{};
        discard_input();
      }
      const short duplex_events = duplex_input && input_wants_write(duplex_input.get()) ? POLLOUT : 0;
      struct pollfd pending[] = {{streams[0].get(), primary_events, 0}, {streams[1].get(), POLLIN, 0},
                                 {duplex_input.get(), duplex_events, 0}};
      if (::poll(pending, 3, 20) < 0) {
        if (errno == EINTR)
          continue;
        result.error = "could not poll child output";
        return;
      }

      for (std::size_t channel = 0; channel < streams.size(); ++channel) {
        if (!(pending[channel].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)))
          continue;
        char buffer[8192];
        const auto count = ::read(streams[channel].get(), buffer, sizeof(buffer));
        if (count > 0) {
          const auto size = static_cast<std::size_t>(count);
          if (streaming) {
            retain_terminal_output(std::string_view(buffer, size));
            continue;
          }
          const auto retained = std::min(limit, size);
          auto &target = channel == 0 ? result.standard_output : result.standard_error;
          if (retained != 0) {
            std::lock_guard lock(capture_mutex);
            target.append(buffer, retained);
          }
          limit -= retained;
          if (retained < size)
            result.output_limited = true;
        } else if (count == 0 || (terminal && errno == EIO)) {
          streams[channel] = WorkspaceFd{};
          if (terminal)
            discard_input();
        } else if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
          result.error = "could not read child output";
          return;
        }
      }
      if (terminal && streams[0] && (pending[0].revents & POLLOUT))
        send_input(streams[0].get());
      if (pending[2].revents & (POLLHUP | POLLERR | POLLNVAL)) {
        duplex_input = WorkspaceFd{};
        discard_input();
      } else if (pending[2].revents & POLLOUT) {
        send_input(duplex_input.get());
      }
    }
  }
};

namespace {
bool environment_name(std::string_view name) {
  const auto name_start = [](char value) {
    return (value >= 'A' && value <= 'Z') || (value >= 'a' && value <= 'z') || value == '_';
  };
  return !name.empty() && name.size() <= 128 && name_start(name.front()) &&
      std::all_of(name.begin() + 1, name.end(), [&](char value) {
        return name_start(value) || (value >= '0' && value <= '9');
      });
}

const char *prepare_environment(const std::vector<std::string_view> &entries,
                                std::vector<std::string> &storage, std::vector<char *> &envp) {
  if (entries.size() > maximum_environment_entries)
    return "too many explicit environment entries";
  storage.reserve(entries.size());
  std::unordered_set<std::string_view> names;
  auto remaining = maximum_environment_bytes;
  for (auto entry : entries) {
    const auto separator = entry.find('=');
    if (separator == std::string_view::npos || !environment_name(entry.substr(0, separator)))
      return "explicit environment entries must use NAME=VALUE";
    if (entry.size() >= remaining || entry.find('\0') != std::string_view::npos)
      return "explicit environment is too large or contains a NUL byte";
    if (!names.insert(entry.substr(0, separator)).second)
      return "explicit environment contains a duplicate name";
    remaining -= entry.size() + 1;
    storage.emplace_back(entry);
  }
  envp.reserve(storage.size() + 1);
  for (auto &entry : storage)
    envp.push_back(entry.data());
  envp.push_back(nullptr);
  return nullptr;
}

const char *prepare_arguments(const std::string &executable,
                              const std::vector<std::string_view> &arguments,
                              std::vector<std::string> &storage, std::vector<char *> &argv) {
  if (executable.empty() || executable.front() != '/' || executable.size() > 4096 ||
      executable.find('\0') != std::string::npos)
    return "executable must be an absolute path of at most 4096 bytes";
  if (arguments.size() > maximum_arguments)
    return "too many arguments";

  storage.reserve(arguments.size() + 1);
  storage.emplace_back(executable);
  auto remaining = maximum_argument_bytes - executable.size() - 1;
  for (const auto argument : arguments) {
    if (argument.size() >= remaining || argument.find('\0') != std::string::npos)
      return "arguments are too large or contain a NUL byte";
    storage.emplace_back(argument);
    remaining -= argument.size() + 1;
  }
  argv.reserve(storage.size() + 1);
  for (auto &argument : storage)
    argv.push_back(argument.data());
  argv.push_back(nullptr);
  return nullptr;
}

Start start_process(const std::string &root, const std::string &identity,
                    const std::string &executable, const std::vector<std::string_view> &arguments,
                    const std::string &input, std::int64_t timeout_ms, std::int64_t capture_bytes,
                    InputMode mode, const std::optional<winsize> &geometry = std::nullopt,
                    const std::pair<std::string, std::string> *extra = nullptr,
                    const std::vector<std::string_view> *environment = nullptr) {
  const bool streaming = rolling_mode(mode);
  const bool timed_streaming = mode == InputMode::streaming_terminal && environment;
  const std::string_view operation = mode == InputMode::terminal ? "process.start_terminal_verified: " :
      timed_streaming ? "process.start_streaming_terminal_environment_verified: " :
      mode == InputMode::streaming_terminal ? "process.start_streaming_terminal_verified: " :
      mode == InputMode::background ? "process.start_background_verified: " :
      environment ? "process.start_duplex_environment_verified: " :
      mode == InputMode::duplex ? "process.start_duplex_verified: " :
      extra ? "process.start_with_directory_verified: " : "process.start_verified: ";
  auto fail = [&](std::string reason) {
    return Start{nullptr, std::string(operation) + std::move(reason)};
  };
  std::vector<std::string> storage;
  std::vector<char *> argv;
  if (const auto *reason = prepare_arguments(executable, arguments, storage, argv))
    return fail(reason);
  std::vector<std::string> environment_storage;
  std::vector<char *> envp;
  if (environment) {
    if (const auto *reason = prepare_environment(*environment, environment_storage, envp))
      return fail(reason);
  }
  if (streaming && (capture_bytes < minimum_terminal_history || capture_bytes > maximum_terminal_history))
    return fail(mode == InputMode::streaming_terminal ?
        "terminal history must retain between 4096 and 1048576 bytes" :
        "background history must retain between 4096 and 1048576 bytes");
  if (timed_streaming && (timeout_ms <= 0 || timeout_ms > timeout_limit_ms))
    return fail("terminal timeout must be between 1 and 3600000 milliseconds");
  if (!streaming && (input.size() > input_limit || timeout_ms <= 0 || timeout_ms > timeout_limit_ms ||
      capture_bytes <= 0 || capture_bytes > output_limit))
    return fail("stdin, timeout, or output limit out of range");

  const char *reason = nullptr;
  auto directory = above_standard_descriptors(detail::workspace::open_verified_root(root, identity, reason));
  if (!directory)
    return fail(reason ? reason : "could not retain verified working directory");
  WorkspaceFd extra_directory;
  if (extra) {
    extra_directory = above_standard_descriptors(
        detail::workspace::open_verified_root(extra->first, extra->second, reason));
    if (!extra_directory)
      return fail(reason ? reason : "could not retain the verified auxiliary directory");
  }
  std::array<WorkspaceFd, 2> readers, writers;
  WorkspaceFd standard_input, duplex_input;
  if (terminal_mode(mode)) {
    if (!prepare_terminal(readers[0], standard_input, *geometry))
      return fail("could not prepare a pseudo-terminal");
  } else {
    if (mode == InputMode::duplex) {
      if (!make_pipe(standard_input, duplex_input, false))
        return fail("could not prepare a stdin pipe");
    } else {
      standard_input = prepare_input(input);
    }
    if (!standard_input)
      return fail("could not prepare stdin");
    const std::size_t count = mode == InputMode::background ? 1 : readers.size();
    for (std::size_t index = 0; index < count; ++index)
      if (!make_pipe(readers[index], writers[index], true))
        return fail("could not prepare output streams");
  }

  auto job = std::make_shared<Job>(mode, streaming ? static_cast<std::size_t>(capture_bytes) : 0);
  pid_t pid = -1;
  const int stderr_writer = mode == InputMode::background ? writers[0].get() : writers[1].get();
  if (const int status = spawn(pid, executable, argv, directory.get(), standard_input.get(),
                              writers[0].get(), stderr_writer, mode,
                              environment ? envp.data() : environ, extra_directory.get()))
    return fail("could not launch executable (OS error " + std::to_string(status) + ")");
  if (streaming) {
    job->rolling_leader = pid;
#ifdef SYS_pidfd_open
    job->rolling_pidfd = WorkspaceFd(static_cast<int>(::syscall(SYS_pidfd_open, pid, 0)));
#endif
  }
  standard_input = WorkspaceFd{};
  for (auto &writer : writers)
    writer = WorkspaceFd{};

  try {
    const auto deadline = !streaming || timed_streaming ? Clock::now() + std::chrono::milliseconds(timeout_ms)
                                                        : Clock::time_point::max();
    job->worker = std::thread([owner = job.get(), pid, deadline, capture_bytes,
                              streams = std::move(readers), stdin_pipe = std::move(duplex_input)]() mutable {
      owner->run(pid, deadline, static_cast<std::size_t>(capture_bytes), std::move(streams), std::move(stdin_pipe));
    });
  } catch (...) {
    if (mode == InputMode::streaming_terminal)
      signal_terminal_session(pid, readers[0].get(), SIGKILL);
    kill_and_reap(pid, job->result);
    return fail("could not start process supervisor");
  }
  return Start{std::move(job), {}};
}
} // namespace

Start start_verified(const std::string &root, const std::string &identity,
                     const std::string &executable, const std::vector<std::string_view> &arguments,
                     const std::string &input, std::int64_t timeout_ms, std::int64_t capture_bytes) {
  return start_process(root, identity, executable, arguments, input, timeout_ms, capture_bytes, InputMode::fixed);
}

Start start_with_directory_verified(const std::string &root, const std::string &identity,
                                    const std::string &extra_path, const std::string &extra_identity,
                                    const std::string &executable, const std::vector<std::string_view> &arguments,
                                    const std::string &input, std::int64_t timeout_ms, std::int64_t capture_bytes) {
  const auto extra = std::make_pair(extra_path, extra_identity);
  return start_process(root, identity, executable, arguments, input, timeout_ms, capture_bytes,
                       InputMode::fixed, std::nullopt, &extra);
}

Start start_terminal_verified(const std::string &root, const std::string &identity,
                              const std::string &executable,
                              const std::vector<std::string_view> &arguments,
                              std::int64_t columns, std::int64_t rows,
                              std::int64_t timeout_ms, std::int64_t capture_bytes) {
  const auto geometry = terminal_size(columns, rows);
  if (!geometry)
    return {nullptr, "process.start_terminal_verified: terminal columns and rows must be between 2 and 4096"};
  return start_process(root, identity, executable, arguments, {}, timeout_ms, capture_bytes,
                       InputMode::terminal, geometry);
}

Start start_streaming_terminal_verified(const std::string &root, const std::string &identity,
                                        const std::string &executable,
                                        const std::vector<std::string_view> &arguments,
                                        std::int64_t columns, std::int64_t rows,
                                        std::int64_t history_bytes) {
  const auto geometry = terminal_size(columns, rows);
  if (!geometry)
    return {nullptr, "process.start_streaming_terminal_verified: terminal columns and rows must be between 2 and 4096"};
  return start_process(root, identity, executable, arguments, {}, 0, history_bytes,
                       InputMode::streaming_terminal, geometry);
}

Start start_streaming_terminal_environment_verified(const std::string &root, const std::string &identity,
                                                    const std::string &executable,
                                                    const std::vector<std::string_view> &arguments,
                                                    const std::vector<std::string_view> &environment,
                                                    std::int64_t columns, std::int64_t rows,
                                                    std::int64_t timeout_ms, std::int64_t history_bytes) {
  const auto geometry = terminal_size(columns, rows);
  if (!geometry)
    return {nullptr, "process.start_streaming_terminal_environment_verified: terminal columns and rows must be between 2 and 4096"};
  return start_process(root, identity, executable, arguments, {}, timeout_ms, history_bytes,
                       InputMode::streaming_terminal, geometry, nullptr, &environment);
}

Start start_duplex_verified(const std::string &root, const std::string &identity,
                            const std::string &executable,
                            const std::vector<std::string_view> &arguments,
                            std::int64_t timeout_ms, std::int64_t capture_bytes) {
  return start_process(root, identity, executable, arguments, {}, timeout_ms, capture_bytes, InputMode::duplex);
}

Start start_duplex_environment_verified(const std::string &root, const std::string &identity,
                                        const std::string &executable, const std::vector<std::string_view> &arguments,
                                        const std::vector<std::string_view> &environment,
                                        std::int64_t timeout_ms, std::int64_t capture_bytes) {
  return start_process(root, identity, executable, arguments, {}, timeout_ms, capture_bytes,
                       InputMode::duplex, std::nullopt, nullptr, &environment);
}

Start start_background_verified(const std::string &root, const std::string &identity,
                                const std::string &executable, const std::vector<std::string_view> &arguments,
                                std::int64_t history_bytes) {
  return start_process(root, identity, executable, arguments, {}, 0, history_bytes, InputMode::background);
}

struct Detached {
  enum class Status { observing, accepted, failed };
  Clock::time_point settled;
  std::atomic<Status> status{Status::observing};
};

namespace {

std::vector<char *> filtered_environment(const std::vector<std::string_view> &omissions) {
  std::vector<char *> environment;
  for (auto item = environ; *item != nullptr; ++item) {
    const std::string_view entry(*item);
    const auto name = entry.substr(0, entry.find('='));
    const bool omit = std::any_of(omissions.begin(), omissions.end(), [&](auto filter) {
      return filter.back() == '*' ? name.substr(0, filter.size() - 1) == filter.substr(0, filter.size() - 1)
                                  : name == filter;
    });
    if (!omit)
      environment.push_back(*item);
  }
  environment.push_back(nullptr);
  return environment;
}

void reap_detached(pid_t pid, const std::shared_ptr<Detached> &observation) {
  int status = 0;
  pid_t waited;
  do {
    waited = ::waitpid(pid, &status, 0);
  } while (waited < 0 && errno == EINTR);
  const bool accepted = Clock::now() >= observation->settled ||
      (waited == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
  observation->status.store(accepted ? Detached::Status::accepted : Detached::Status::failed,
                            std::memory_order_release);
}
} // namespace

StartDetached start_detached_verified(const std::string &root, const std::string &identity,
                                      const std::string &executable,
                                      const std::vector<std::string_view> &arguments,
                                      const std::vector<std::string_view> &omit_environment,
                                      std::int64_t startup_ms) {
  auto fail = [](std::string error) { return StartDetached{nullptr, std::move(error)}; };
  if (startup_ms < 0 || startup_ms > 1000)
    return fail("startup observation must be between 0 and 1000 milliseconds");
  if (omit_environment.size() > maximum_environment_omissions ||
      !std::all_of(omit_environment.begin(), omit_environment.end(), [](std::string_view name) {
        if (!name.empty() && name.back() == '*') name.remove_suffix(1);
        return environment_name(name);
      }))
    return fail("omit at most 32 environment names or prefix patterns ending in '*'");
  std::vector<std::string> storage;
  std::vector<char *> argv;
  if (const auto *reason = prepare_arguments(executable, arguments, storage, argv))
    return fail(reason);
  const char *reason = nullptr;
  auto directory = above_standard_descriptors(detail::workspace::open_verified_root(root, identity, reason));
  if (!directory)
    return fail(reason ? reason : "could not retain verified working directory");
  const auto null_io = above_standard_descriptors(WorkspaceFd(::open("/dev/null", O_RDWR | O_CLOEXEC)));
  if (!null_io)
    return fail("could not prepare detached process I/O");
  auto environment = filtered_environment(omit_environment);
  auto observation = std::make_shared<Detached>();
  pid_t pid = -1;
  if (const int status = spawn(pid, executable, argv, directory.get(), null_io.get(), null_io.get(),
                              null_io.get(), InputMode::detached, environment.data()))
    return fail("could not launch executable (OS error " + std::to_string(status) + ")");
  observation->settled = Clock::now() + std::chrono::milliseconds(startup_ms);
  std::thread reaper;
  try {
    reaper = std::thread(reap_detached, pid, observation);
  } catch (...) {
    Result unused;
    kill_and_reap(pid, unused);
    return fail("could not start detached process reaper");
  }
  // The waiter owns its observation. Dropping a VM observation never signals
  // the child or waits for it to exit.
  reaper.detach();
  return {std::move(observation), {}};
}

bool detached_observation_expired(const Detached &observation) noexcept {
  return Clock::now() >= observation.settled + 60s;
}

std::optional<bool> poll_detached(const Detached &observation) noexcept {
  switch (observation.status.load(std::memory_order_acquire)) {
  case Detached::Status::accepted: return true;
  case Detached::Status::failed: return false;
  case Detached::Status::observing:
    if (Clock::now() >= observation.settled)
      return true;
    return std::nullopt;
  }
  return false;
}

struct LoggedDetached {
  pid_t pid = -1;
  Clock::time_point ready, expires;
  std::optional<Clock::time_point> stop_at;
  bool kill_sent = false;
  std::optional<DetachedStartup> result;
  std::mutex mutex;
  std::condition_variable wake;

  // All ownership changes and observations are serialized. While an unclaimed
  // group can still be signaled, only inspect the leader with WNOWAIT. Even a
  // dead leader then retains its PID and private process-group identity.
  bool retained(siginfo_t &info) noexcept {
    int status;
    do {
      status = ::waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED | WNOHANG | WNOWAIT);
    } while (status < 0 && errno == EINTR);
    if (status == 0) return true;
    result = DetachedStartup{.error = "could not observe the retained startup process"};
    return false;
  }

  void observe() noexcept {
    if (result) return;
    siginfo_t info{};
    if (!retained(info)) return;
    if (stop_at && !kill_sent && Clock::now() >= *stop_at) {
      (void)::kill(-pid, SIGKILL);
      kill_sent = true;
    }
    if (info.si_pid != pid || (stop_at && !kill_sent)) return;
    // Also clear any descendants which stayed in the original group after
    // an early exit. A different session or process group is never signaled.
    if (!kill_sent) (void)::kill(-pid, SIGKILL);
    int status = 0;
    pid_t reaped;
    do {
      reaped = ::waitpid(pid, &status, WNOHANG);
    } while (reaped < 0 && errno == EINTR);
    if (reaped == pid) {
      result = DetachedStartup{WIFEXITED(status) ? WEXITSTATUS(status) : -1,
                                WIFSIGNALED(status) ? WTERMSIG(status) : 0,
                                false, stop_at.has_value(), nullptr};
    } else {
      result = DetachedStartup{.error = "could not collect startup exit status"};
    }
  }

  void abandon() noexcept {
    if (result) return;
    stop_at = Clock::now();
    // Send the signal before returning, even when the interpreter itself is
    // about to exit. The OS can keep the reaper waiting on an uninterruptible child.
    siginfo_t info{};
    if (!kill_sent && retained(info)) {
      (void)::kill(-pid, SIGKILL);
      kill_sent = true;
    }
    wake.notify_one();
  }

  void run() noexcept {
    std::unique_lock lock(mutex);
    for (;;) {
      if (result && result->running) {
        lock.unlock();
        int status = 0;
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        return;
      }
      observe();
      if (result) return;
      const auto now = Clock::now();
      if (!stop_at && now >= expires) {
        abandon();
        continue;
      }
      const auto deadline = kill_sent ? now + 25ms : stop_at.value_or(expires);
      wake.wait_until(lock, std::min(now + 25ms, deadline));
    }
  }
};

namespace {
bool private_log_directory(int fd) noexcept {
  struct stat directory {};
  return ::fstat(fd, &directory) == 0 && S_ISDIR(directory.st_mode) &&
      directory.st_uid == ::geteuid() && (directory.st_mode & 0077) == 0;
}
} // namespace

StartLoggedDetached start_logged_detached_verified(const std::string &root, const std::string &identity,
                                                   const std::string &executable,
                                                   const std::vector<std::string_view> &arguments,
                                                   const std::vector<std::string_view> &environment,
                                                   const std::string &log_root, const std::string &log_identity,
                                                   const std::string &log_name, std::int64_t watch_ms) {
  auto fail = [](std::string error) { return StartLoggedDetached{nullptr, 0, std::move(error)}; };
  if (watch_ms < 250 || watch_ms > 60000)
    return fail("startup observation must be between 250 and 60000 milliseconds");
  const auto name = detail::workspace::path_components(log_name);
  if (!name || name->size() != 1 || name->front() != log_name)
    return fail("log name must be a single relative filename");
  std::vector<std::string> argument_storage, environment_storage;
  std::vector<char *> argv, envp;
  if (const auto *reason = prepare_arguments(executable, arguments, argument_storage, argv))
    return fail(reason);
  if (const auto *reason = prepare_environment(environment, environment_storage, envp))
    return fail(reason);
  const char *reason = nullptr;
  auto directory = above_standard_descriptors(detail::workspace::open_verified_root(root, identity, reason));
  if (!directory)
    return fail(reason ? reason : "could not retain verified working directory");
  auto log_directory = above_standard_descriptors(detail::workspace::open_verified_root(log_root, log_identity, reason));
  if (!log_directory)
    return fail(reason ? reason : "could not retain verified log directory");
  if (!private_log_directory(log_directory.get()))
    return fail("log directory must be privately owned by the executing user");
  struct stat existing {};
  if (::fstatat(log_directory.get(), log_name.c_str(), &existing, AT_SYMLINK_NOFOLLOW) == 0)
    return fail("log destination already exists");
  if (errno != ENOENT)
    return fail("could not inspect log destination");

  const auto input = above_standard_descriptors(WorkspaceFd(::open("/dev/null", O_RDONLY | O_CLOEXEC)));
  if (!input)
    return fail("could not open detached process input");
  // A failed spawn leaves no visible file or competing name to unlink.
  const auto output = above_standard_descriptors(WorkspaceFd(
      ::openat(log_directory.get(), ".", O_TMPFILE | O_WRONLY | O_APPEND | O_CLOEXEC, 0600)));
  if (!output || ::fchmod(output.get(), 0600) != 0)
    return fail("could not create an unnamed private log on this filesystem (requires O_TMPFILE)");
  const auto output_path = "/proc/self/fd/" + std::to_string(output.get());
  auto observation = std::make_shared<LoggedDetached>();
  std::unique_lock lock(observation->mutex);
  if (!detail::workspace::open_verified_root(root, identity, reason))
    return fail(reason);
  if (const int status = spawn(observation->pid, executable, argv, directory.get(), input.get(), output.get(),
                               output.get(), InputMode::detached, envp.data()))
    return fail("could not launch executable (OS error " + std::to_string(status) + ")");
  observation->ready = Clock::now() + std::chrono::milliseconds(watch_ms);
  observation->expires = observation->ready + 60s;
  std::thread reaper;
  try {
    reaper = std::thread([observation] { observation->run(); });
  } catch (...) {
    siginfo_t info{};
    if (observation->retained(info)) {
      Result unused;
      kill_and_reap(observation->pid, unused);
    }
    return fail("could not start detached process reaper");
  }
  reaper.detach();
  const auto current_log_root = detail::workspace::open_verified_root(log_root, log_identity, reason);
  if (!current_log_root || !private_log_directory(current_log_root.get())) {
    observation->abandon();
    return fail("verified private log directory changed during launch");
  }
  if (::linkat(AT_FDCWD, output_path.c_str(), log_directory.get(), log_name.c_str(), AT_SYMLINK_FOLLOW) != 0) {
    const auto status = errno;
    observation->abandon();
    return fail(status == EEXIST ? "log destination already exists" : "could not publish the private log");
  }
  const auto pid = observation->pid;
  return {std::move(observation), pid, {}};
}

bool logged_detached_observation_expired(const LoggedDetached &observation) noexcept {
  return Clock::now() >= observation.expires;
}

std::optional<DetachedStartup> poll_logged_detached(LoggedDetached &observation) noexcept {
  std::lock_guard lock(observation.mutex);
  if (!observation.result && Clock::now() >= observation.expires)
    observation.abandon();
  observation.observe();
  if (!observation.result && !observation.stop_at && Clock::now() >= observation.ready) {
    observation.result = DetachedStartup{.running = true};
    observation.wake.notify_one();
  }
  return observation.result;
}

bool cancel_logged_detached(LoggedDetached &observation) noexcept {
  std::lock_guard lock(observation.mutex);
  observation.observe();
  if (observation.result || observation.stop_at) return false;
  (void)::kill(-observation.pid, SIGTERM);
  observation.stop_at = Clock::now() + 250ms;
  observation.wake.notify_one();
  return true;
}

void abandon_logged_detached(LoggedDetached &observation) noexcept {
  std::lock_guard lock(observation.mutex);
  observation.abandon();
}

Update write_terminal(Job &job, std::string_view input) {
  if (input.size() > terminal_write_limit)
    return {0, "terminal input exceeds 16384 bytes"};
  std::lock_guard lock(job.input_mutex);
  if (!terminal_mode(job.input_mode) || !job.input_open ||
      job.stopping())
    return {0, "the process terminal is closed"};
  if (input.size() > terminal_queue_limit - job.queued_input.size())
    return {0, "terminal input queue is full"};
  job.queued_input.append(input);
  return {static_cast<std::int64_t>(input.size()), nullptr};
}

Update resize_terminal(Job &job, std::int64_t columns, std::int64_t rows) {
  const auto geometry = terminal_size(columns, rows);
  if (!geometry)
    return {0, "terminal columns and rows must be between 2 and 4096"};
  std::lock_guard lock(job.input_mutex);
  if (!terminal_mode(job.input_mode) || !job.input_open ||
      job.stopping())
    return {0, "the process terminal is closed"};
  job.terminal_resize = geometry;
  return {1, nullptr};
}

Update write_input(Job &job, std::string_view input) {
  if (input.size() > duplex_input_limit)
    return {0, "stdin write exceeds 1048576 bytes"};
  std::lock_guard lock(job.input_mutex);
  if (job.input_mode != InputMode::duplex || !job.input_open || job.input_eof ||
      job.stopping())
    return {0, "the process stdin is closed"};
  if (input.size() > duplex_input_limit - job.queued_input.size())
    return {0, "stdin queue is full"};
  job.queued_input.append(input);
  return {static_cast<std::int64_t>(input.size()), nullptr};
}

Update close_input(Job &job) {
  std::lock_guard lock(job.input_mutex);
  if (job.input_mode != InputMode::duplex)
    return {0, "stdin is not writable for this process job"};
  if (!job.input_open || job.input_eof || job.stopping())
    return {0, nullptr};
  job.input_eof = true;
  return {1, nullptr};
}

bool cancel(Job &job) noexcept {
  auto expected = StopRequest::none;
  return !job.finished.load(std::memory_order_acquire) &&
      job.stop_request.compare_exchange_strong(expected, StopRequest::cancel, std::memory_order_relaxed);
}

Update force_close_streaming_terminal(Job &job) noexcept {
  if (!is_streaming_terminal(job))
    return {0, "expected a streaming terminal job"};
  if (job.finished.load(std::memory_order_acquire))
    return {};
  return {job.stop_request.exchange(StopRequest::force, std::memory_order_relaxed) != StopRequest::force};
}

Output read_output(Job &job, std::int64_t stdout_offset, std::int64_t stderr_offset,
                   std::int64_t max_bytes) {
  Output output;
  if (is_streaming_terminal(job)) {
    output.error = "use read_streaming_terminal for rolling terminal history";
    return output;
  }
  if (is_background(job)) {
    output.error = "use read_background for rolling background output";
    return output;
  }
  if (stdout_offset < 0 || stderr_offset < 0 || max_bytes < 4 || max_bytes > 65536) {
    output.error = "expected nonnegative offsets and a read limit between 4 and 65536 bytes";
    return output;
  }

  std::array<std::string, 2> chunks;
  std::array<bool, 2> final;
  const std::array offsets{static_cast<std::uint64_t>(stdout_offset), static_cast<std::uint64_t>(stderr_offset)};
  {
    std::lock_guard lock(job.capture_mutex);
    output.finished = job.finished.load(std::memory_order_acquire);
    const std::array sources{&job.result.standard_output, &job.result.standard_error};
    for (std::size_t index = 0; index < chunks.size(); ++index) {
      if (offsets[index] > sources[index]->size()) {
        output.error = "offset is beyond the retained output";
        return output;
      }
      const auto available = sources[index]->size() - offsets[index];
      chunks[index] = sources[index]->substr(offsets[index], static_cast<std::size_t>(max_bytes));
      final[index] = output.finished && chunks[index].size() == available;
    }
  }

  const auto stdout_count = append_display_text(chunks[0], final[0], output.standard_output);
  const auto stderr_count = append_display_text(chunks[1], final[1], output.standard_error);
  output.stdout_next = offsets[0] + stdout_count;
  output.stderr_next = offsets[1] + stderr_count;
  output.drained = final[0] && final[1];
  return output;
}

namespace {
TerminalOutput read_rolling_output(Job &job, std::int64_t offset, std::int64_t max_bytes) {
  TerminalOutput output;
  if (offset < 0 || max_bytes < 4 || max_bytes > 65536) {
    output.error = "expected a nonnegative offset and a read limit between 4 and 65536 bytes";
    return output;
  }

  std::string chunk;
  bool final;
  {
    std::lock_guard lock(job.capture_mutex);
    output.finished = is_finished(job);
    if (output.finished) {
      output.exit_code = job.result.exit_code;
      output.signal = job.result.signal;
      output.cancelled = job.result.cancelled;
    }
    const auto end = job.terminal_end;
    output.start = static_cast<std::uint64_t>(offset);
    if (output.start > end) {
      output.error = is_streaming_terminal(job) ?
          "offset is beyond the terminal output" : "offset is beyond the background output";
      return output;
    }
    const auto capacity = job.terminal_history.size();
    auto oldest = end - std::min<std::uint64_t>(end, capacity);
    if (oldest != 0 && output.start <= oldest) {
      // A full ring may have dropped the beginning of the oldest UTF-8
      // scalar. A well-formed scalar has at most three continuation bytes.
      for (int trim = 0; trim < 3 && oldest < end; ++trim) {
        const auto byte = static_cast<unsigned char>(job.terminal_history[oldest % capacity]);
        if (byte < 0x80 || byte > 0xbf)
          break;
        ++oldest;
      }
      output.start = oldest;
    }
    const auto start = static_cast<std::size_t>(output.start % capacity);
    const auto available = end - output.start;
    const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(available, max_bytes));
    const auto first = std::min(count, capacity - start);
    chunk.assign(job.terminal_history.data() + start, first);
    chunk.append(job.terminal_history.data(), count - first);
    final = output.finished && count == available;
  }
  output.next = output.start + append_display_text(chunk, final, output.data);
  output.drained = final;
  return output;
}

bool pidfd_is_live(int pidfd) noexcept {
  pollfd pending{pidfd, POLLIN, 0};
  return pidfd >= 0 && ::poll(&pending, 1, 0) == 0;
}

std::vector<std::string> loopback_inodes(std::ifstream &table, std::int64_t port, bool *exclusive = nullptr) {
  std::vector<std::string> sockets;
  std::string entry;
  std::getline(table, entry);
  for (std::size_t row = 0; row < 16384 && std::getline(table, entry); ++row) {
    std::istringstream record(entry);
    std::string slot, local, remote, state;
    if (!(record >> slot >> local >> remote >> state) || state != "0A" ||
        local.size() != 13 || local[8] != ':')
      continue;
    std::uint32_t parsed_address = 0, parsed_port = 0;
    const auto address = std::from_chars(local.data(), local.data() + 8, parsed_address, 16);
    const auto listener = std::from_chars(local.data() + 9, local.data() + 13, parsed_port, 16);
    if (address.ec != std::errc{} || address.ptr != local.data() + 8 ||
        listener.ec != std::errc{} || listener.ptr != local.data() + 13 || parsed_port != port)
      continue;
    if (exclusive && parsed_address == htonl(INADDR_ANY)) *exclusive = false;
    if (parsed_address != htonl(INADDR_LOOPBACK)) continue;
    std::string queues, timer, retries, uid, timeout, inode;
    if (record >> queues >> timer >> retries >> uid >> timeout >> inode)
      sockets.push_back("socket:[" + inode + "]");
  }
  if (exclusive && (table.peek() != std::char_traits<char>::eof() || table.bad())) *exclusive = false;
  return sockets;
}

bool has_listener_descriptor(DIR *descriptors, const std::vector<std::string> &sockets) {
  for (std::size_t inspected = 0; inspected < 4096; ++inspected) {
    const auto *entry = ::readdir(descriptors);
    if (!entry) break;
    std::array<char, 80> target{};
    const auto size = ::readlinkat(::dirfd(descriptors), entry->d_name, target.data(), target.size());
    if (size <= 0 || static_cast<std::size_t>(size) == target.size()) continue;
    const std::string_view destination(target.data(), static_cast<std::size_t>(size));
    if (std::find(sockets.begin(), sockets.end(), destination) != sockets.end()) return true;
  }
  return false;
}

std::optional<std::string> read_process_file(int process_fd, const char *name, std::size_t limit) {
  WorkspaceFd input(::openat(process_fd, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
  if (input.get() < 0) return {};
  std::string bytes(limit + 1, '\0');
  std::size_t offset = 0;
  while (offset < bytes.size()) {
    const auto count = ::read(input.get(), bytes.data() + offset, bytes.size() - offset);
    if (count < 0 && errno == EINTR) continue;
    if (count < 0) return {};
    if (count == 0) {
      bytes.resize(offset);
      return bytes;
    }
    offset += static_cast<std::size_t>(count);
  }
  return {};
}

std::string process_start_time(int process_fd) {
  const auto data = read_process_file(process_fd, "stat", 4096);
  const auto name_end = data ? data->rfind(')') : std::string::npos;
  if (name_end == std::string::npos) return {};
  std::istringstream fields(data->substr(name_end + 1));
  std::string start;
  for (int field = 3; field <= 22; ++field) {
    if (!(fields >> start)) return {};
  }
  if (start.empty() || start.find_first_not_of("0123456789") != std::string::npos) return {};
  return start;
}

std::string executable_revision(const struct stat &file) {
  return std::to_string(file.st_dev) + ":" + std::to_string(file.st_ino) + ":" + std::to_string(file.st_size) + ":" +
    std::to_string(file.st_mtim.tv_sec) + ":" + std::to_string(file.st_mtim.tv_nsec) + ":" +
    std::to_string(file.st_ctim.tv_sec) + ":" + std::to_string(file.st_ctim.tv_nsec);
}
} // namespace

TerminalOutput read_streaming_terminal(Job &job, std::int64_t offset, std::int64_t max_bytes) {
  if (is_streaming_terminal(job))
    return read_rolling_output(job, offset, max_bytes);
  TerminalOutput output;
  output.error = "expected a streaming terminal job";
  return output;
}

TerminalOutput read_background(Job &job, std::int64_t offset, std::int64_t max_bytes) {
  if (is_background(job))
    return read_rolling_output(job, offset, max_bytes);
  TerminalOutput output;
  output.error = "expected a background process job";
  return output;
}

Update owns_ipv4_loopback_listener(Job &job, std::int64_t port) {
  if ((!is_background(job) && !is_streaming_terminal(job)) || port < 1 || port > 65535)
    return {0, "expected a background or streaming terminal job and an IPv4 port"};
  if (!job.rolling_pidfd)
    return {0, "loopback listener ownership requires Linux pidfds"};
  if (!pidfd_is_live(job.rolling_pidfd.get()))
    return {};

  const std::string process = "/proc/" + std::to_string(job.rolling_leader);
  std::ifstream table(process + "/net/tcp");
  if (!table)
    return pidfd_is_live(job.rolling_pidfd.get()) ? Update{0, "could not inspect the IPv4 listener table"} : Update{};
  const auto sockets = loopback_inodes(table, port);
  if (sockets.empty())
    return {};
  const std::unique_ptr<DIR, int (*)(DIR *)> descriptors(::opendir((process + "/fd").c_str()), ::closedir);
  if (!descriptors)
    return pidfd_is_live(job.rolling_pidfd.get()) ? Update{0, "could not inspect process descriptors"} : Update{};
  return {has_listener_descriptor(descriptors.get(), sockets) && pidfd_is_live(job.rolling_pidfd.get()) ? 1 : 0};
}

OwnedLoopbackProcess inspect_owned_ipv4_loopback_listener(std::int64_t pid, std::int64_t port) {
  const auto reject = [](const char *message) { OwnedLoopbackProcess result; result.error = message; return result; };
#ifdef SYS_pidfd_open
  if (pid <= 1 || pid > std::numeric_limits<pid_t>::max() || port < 1 || port > 65535)
    return reject("expected a process ID and an IPv4 port");
  const WorkspaceFd pidfd(static_cast<int>(::syscall(SYS_pidfd_open, static_cast<pid_t>(pid), 0)));
  if (!pidfd_is_live(pidfd.get())) return reject("the process is no longer available");

  const std::string process = "/proc/" + std::to_string(pid);
  const WorkspaceFd directory(::open(process.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
  struct stat identity {};
  if (directory.get() < 0 || ::fstat(directory.get(), &identity) != 0 || identity.st_uid != ::geteuid())
    return reject("the process does not belong to the interpreter user");
  const auto started = process_start_time(directory.get());
  if (started.empty()) return reject("could not inspect process identity");

  // Use this interpreter's TCP table: a similarly named socket in another
  // network namespace cannot prove ownership of our loopback destination.
  std::ifstream table("/proc/net/tcp");
  bool exclusive = true;
  const auto sockets = loopback_inodes(table, port, &exclusive);
  WorkspaceFd descriptor_root(::openat(directory.get(), "fd", O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
  std::unique_ptr<DIR, int (*)(DIR *)> descriptors(::fdopendir(descriptor_root.get()), ::closedir);
  if (descriptors) (void)descriptor_root.release();
  if (!exclusive || sockets.size() != 1 || !descriptors || !has_listener_descriptor(descriptors.get(), sockets))
    return reject("the process does not own an exclusive IPv4 loopback listener");

  const auto command = read_process_file(directory.get(), "cmdline", 65536);
  if (!command || command->empty() || command->back() != '\0' || command->front() != '/' ||
      std::count(command->begin(), command->end(), '\0') > 512)
    return reject("the process command line is not a bounded absolute invocation");
  const std::string argv0 = command->substr(0, command->find('\0'));
  std::array<char, 4096> target{};
  const auto length = ::readlinkat(directory.get(), "exe", target.data(), target.size());
  if (length <= 0 || static_cast<std::size_t>(length) == target.size()) return reject("could not inspect process executable");
  const std::string executable(target.data(), static_cast<std::size_t>(length));
  const WorkspaceFd running(::openat(directory.get(), "exe", O_PATH | O_CLOEXEC));
  const WorkspaceFd selected(::open(argv0.c_str(), O_PATH | O_CLOEXEC));
  struct stat actual {}, named {};
  if (running.get() < 0 || selected.get() < 0 || ::fstat(running.get(), &actual) != 0 ||
      ::fstat(selected.get(), &named) != 0 || !S_ISREG(actual.st_mode) ||
      actual.st_dev != named.st_dev || actual.st_ino != named.st_ino || actual.st_nlink == 0 || executable.front() != '/')
    return reject("the command does not resolve to the running executable");
  const auto revision = executable_revision(actual);
  if (revision != executable_revision(named)) return reject("the process executable changed during inspection");
  try {
    nil::detail::valid_utf8(executable);
    nil::detail::valid_utf8(*command);
  } catch (...) {
    return reject("the process command or executable is not valid UTF-8");
  }

  struct stat final_executable {}, final_argv0 {}, final_process {};
  std::ifstream final_table("/proc/net/tcp");
  bool still_exclusive = true;
  const auto current = loopback_inodes(final_table, port, &still_exclusive);
  ::rewinddir(descriptors.get());
  if (::fstatat(directory.get(), "exe", &final_executable, 0) != 0 || revision != executable_revision(final_executable) ||
      ::stat(argv0.c_str(), &final_argv0) != 0 || revision != executable_revision(final_argv0) ||
      ::fstat(directory.get(), &final_process) != 0 || final_process.st_uid != ::geteuid() ||
      !still_exclusive || current != sockets || !has_listener_descriptor(descriptors.get(), sockets) ||
      read_process_file(directory.get(), "cmdline", 65536) != command || !pidfd_is_live(pidfd.get()))
    return reject("the process, command or listener changed during inspection");
  return {std::to_string(pid) + ":" + std::to_string(identity.st_ino) + ":" + started,
          executable, revision, *command, sockets.front(), nullptr};
#else
  (void)pid;
  (void)port;
  return reject("requires Linux pidfds");
#endif
}

std::int64_t background_pid(const Job &job) noexcept { return job.rolling_leader; }
bool is_background(const Job &job) noexcept { return job.input_mode == InputMode::background; }

bool is_streaming_terminal(const Job &job) noexcept {
  return job.input_mode == InputMode::streaming_terminal;
}

bool is_finished(const Job &job) noexcept {
  return job.finished.load(std::memory_order_acquire);
}

std::optional<Result> collect(Job &job) noexcept {
  if (!job.finished.load(std::memory_order_acquire))
    return std::nullopt;
  std::lock_guard lock(job.capture_mutex);
  return std::move(job.result);
}

#else

Start start_verified(const std::string &, const std::string &, const std::string &,
                     const std::vector<std::string_view> &, const std::string &,
                     std::int64_t, std::int64_t) {
  return Start{nullptr, "process.start_verified: requires Linux with glibc 2.34 or later"};
}
Start start_with_directory_verified(const std::string &, const std::string &, const std::string &,
                                    const std::string &, const std::string &, const std::vector<std::string_view> &,
                                    const std::string &, std::int64_t, std::int64_t) {
  return {nullptr, "process.start_with_directory_verified: requires Linux with glibc 2.34 or later"};
}
Start start_terminal_verified(const std::string &, const std::string &, const std::string &,
                              const std::vector<std::string_view> &, std::int64_t,
                              std::int64_t, std::int64_t, std::int64_t) {
  return Start{nullptr, "process.start_terminal_verified: requires Linux with glibc 2.34 or later"};
}
Start start_streaming_terminal_verified(const std::string &, const std::string &, const std::string &,
                                        const std::vector<std::string_view> &,
                                        std::int64_t, std::int64_t, std::int64_t) {
  return Start{nullptr, "process.start_streaming_terminal_verified: requires Linux with glibc 2.34 or later"};
}
Start start_streaming_terminal_environment_verified(const std::string &, const std::string &, const std::string &,
                                                    const std::vector<std::string_view> &,
                                                    const std::vector<std::string_view> &, std::int64_t,
                                                    std::int64_t, std::int64_t, std::int64_t) {
  return {nullptr, "process.start_streaming_terminal_environment_verified: requires Linux with glibc 2.34 or later"};
}
Start start_duplex_verified(const std::string &, const std::string &, const std::string &,
                            const std::vector<std::string_view> &, std::int64_t, std::int64_t) {
  return Start{nullptr, "process.start_duplex_verified: requires Linux with glibc 2.34 or later"};
}
Start start_duplex_environment_verified(const std::string &, const std::string &, const std::string &,
                                        const std::vector<std::string_view> &,
                                        const std::vector<std::string_view> &, std::int64_t, std::int64_t) {
  return {nullptr, "process.start_duplex_environment_verified: requires Linux with glibc 2.34 or later"};
}
Start start_background_verified(const std::string &, const std::string &, const std::string &,
                                const std::vector<std::string_view> &, std::int64_t) {
  return {nullptr, "process.start_background_verified: requires Linux with glibc 2.34 or later"};
}
StartDetached start_detached_verified(const std::string &, const std::string &, const std::string &,
                                      const std::vector<std::string_view> &,
                                      const std::vector<std::string_view> &, std::int64_t) {
  return {nullptr, "requires Linux with glibc 2.34 or later"};
}
bool detached_observation_expired(const Detached &) noexcept { return true; }
std::optional<bool> poll_detached(const Detached &) noexcept { return std::nullopt; }
StartLoggedDetached start_logged_detached_verified(const std::string &, const std::string &, const std::string &,
                                                   const std::vector<std::string_view> &,
                                                   const std::vector<std::string_view> &, const std::string &,
                                                   const std::string &, const std::string &, std::int64_t) {
  return {nullptr, 0, "requires Linux with glibc 2.34 or later"};
}
bool logged_detached_observation_expired(const LoggedDetached &) noexcept { return true; }
std::optional<DetachedStartup> poll_logged_detached(LoggedDetached &) noexcept { return std::nullopt; }
bool cancel_logged_detached(LoggedDetached &) noexcept { return false; }
void abandon_logged_detached(LoggedDetached &) noexcept {}

Update write_terminal(Job &, std::string_view) {
  return {0, "requires Linux with glibc 2.34 or later"};
}
Update resize_terminal(Job &, std::int64_t, std::int64_t) {
  return {0, "requires Linux with glibc 2.34 or later"};
}

Update write_input(Job &, std::string_view) {
  return {0, "requires Linux with glibc 2.34 or later"};
}

Update close_input(Job &) {
  return {0, "requires Linux with glibc 2.34 or later"};
}
bool cancel(Job &) noexcept { return false; }
Update force_close_streaming_terminal(Job &) noexcept {
  return {0, "streaming terminals are unavailable on this platform"};
}
Output read_output(Job &, std::int64_t, std::int64_t, std::int64_t) {
  Output output;
  output.error = "requires Linux with glibc 2.34 or later";
  return output;
}
TerminalOutput read_streaming_terminal(Job &, std::int64_t, std::int64_t) {
  TerminalOutput output;
  output.error = "requires Linux with glibc 2.34 or later";
  return output;
}
TerminalOutput read_background(Job &, std::int64_t, std::int64_t) {
  TerminalOutput output;
  output.error = "requires Linux with glibc 2.34 or later";
  return output;
}
Update owns_ipv4_loopback_listener(Job &, std::int64_t) { return {0, "requires Linux with glibc 2.34 or later"}; }
OwnedLoopbackProcess inspect_owned_ipv4_loopback_listener(std::int64_t, std::int64_t) {
  OwnedLoopbackProcess result;
  result.error = "requires Linux with glibc 2.34 or later";
  return result;
}
std::int64_t background_pid(const Job &) noexcept { return -1; }
bool is_background(const Job &) noexcept { return false; }
bool is_streaming_terminal(const Job &) noexcept { return false; }
bool is_finished(const Job &) noexcept { return false; }
std::optional<Result> collect(Job &) noexcept { return std::nullopt; }

#endif

} // namespace ny::process_support

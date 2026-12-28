#pragma once

// Hosted process.run and process.run_wait share the same capture semantics.
// Foreground applications use the terminal directly and have no capture pipes.
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <limits>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include "../../common/standard_streams.hpp"
#include "../../nilbuild/process.hpp" // UTF-8 argv to a quoted UTF-16 command line
#else
#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __APPLE__
#include <crt_externs.h>
#else
extern char **environ;
#endif
#endif

namespace ny::process_capture {

struct Result {
  std::int64_t exit_code = 0;
  std::string out, err, error;
};

namespace detail {
inline Result fail(const std::string &message) {
  return {0, {}, {}, "process.run: " + message};
}

inline bool valid_arguments(const std::string &program,
                            const std::vector<std::string> &args) {
  return !program.empty() && program.find('\0') == std::string::npos &&
         std::none_of(args.begin(), args.end(), [](const std::string &arg) {
           return arg.find('\0') != std::string::npos;
         });
}

// Read beyond the limit to let a chatty child finish. Each stream retains
// its own prefix, independent of the order in which the host drains them.
inline void append(std::string &stream, const char *bytes, std::size_t count) {
  constexpr std::size_t limit = 16u * 1024u * 1024u;
  stream.append(bytes, std::min(count, limit - stream.size()));
}

struct Deadline {
  const std::int64_t timeout;
  const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();

  // Subtract elapsed time, rather than adding an arbitrary i64 to a clock.
  // A long wait may need several polls. Zero is the unbounded API sentinel.
  int remaining() const {
    if (!timeout) return -1;
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start).count();
    if (elapsed >= timeout) return 0;
    return static_cast<int>(std::min<std::int64_t>(
        timeout - elapsed, std::numeric_limits<int>::max()));
  }

  Result expired(const std::string &program) const {
    return fail("'" + program + "' exceeded its " + std::to_string(timeout) +
                "ms timeout");
  }
};

#ifndef _WIN32
inline std::vector<char *> raw_arguments(const std::string &program,
                                          const std::vector<std::string> &args) {
  std::vector<char *> argv{const_cast<char *>(program.c_str())};
  for (const auto &arg : args) argv.push_back(const_cast<char *>(arg.c_str()));
  argv.push_back(nullptr);
  return argv;
}

inline char **environment() {
#ifdef __APPLE__
  // Darwin dynamic libraries must get the environment from the C runtime.
  return *_NSGetEnviron();
#else
  return ::environ;
#endif
}

struct Pipe {
  int reader = -1, writer = -1;

  ~Pipe() {
    if (reader >= 0) close(reader);
    if (writer >= 0) close(writer);
  }

  bool open() {
    int pair[2];
#ifdef __linux__
    if (pipe2(pair, O_CLOEXEC) != 0) return false;
#else
    if (pipe(pair) != 0) return false;
#endif
    reader = pair[0];
    writer = pair[1];
    for (auto fd : {&reader, &writer}) {
      // If the host closed one of its standard streams, avoid aliasing
      // either dup2 destination when preparing the child's file actions.
      if (*fd <= STDERR_FILENO) {
        const int moved = fcntl(*fd, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
        if (moved < 0) return false;
        close(*fd);
        *fd = moved;
      }
#ifndef __linux__
      if (fcntl(*fd, F_SETFD, FD_CLOEXEC) < 0) return false;
#endif
    }
    return true;
  }
};

struct Child {
  pid_t pid = -1;

  // Keep exclusive wait ownership until both pipes close. A group that
  // still has a writer can outlive the leader and must observe the deadline.
  ~Child() {
    if (pid <= 0) return;
    kill(-pid, SIGKILL);
    while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
  }
};

inline Result capture(const std::string &program, const std::vector<std::string> &args,
                      const Deadline &deadline) {
  auto argv = raw_arguments(program, args);

  Pipe streams[2];
  if (!streams[0].open() || !streams[1].open())
    return fail("could not create output pipes");
  posix_spawn_file_actions_t actions;
  if (posix_spawn_file_actions_init(&actions) != 0)
    return fail("could not prepare output pipes");
  posix_spawnattr_t attributes;
  if (posix_spawnattr_init(&attributes) != 0) {
    posix_spawn_file_actions_destroy(&actions);
    return fail("could not prepare child attributes");
  }
  // A separate process group lets a timeout stop ordinary descendants as
  // well as the direct child. All original pipe ends are close-on-exec.
  pid_t pid = -1;
  const bool started =
      posix_spawn_file_actions_adddup2(&actions, streams[0].writer, STDOUT_FILENO) == 0 &&
      posix_spawn_file_actions_adddup2(&actions, streams[1].writer, STDERR_FILENO) == 0 &&
      posix_spawnattr_setpgroup(&attributes, 0) == 0 &&
      posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETPGROUP) == 0 &&
      posix_spawnp(&pid, argv.front(), &actions, &attributes, argv.data(), environment()) == 0;
  posix_spawnattr_destroy(&attributes);
  posix_spawn_file_actions_destroy(&actions);
  if (!started) return fail("could not start '" + program + "'");

  Child child{pid};
  for (auto &stream : streams) {
    close(stream.writer);
    stream.writer = -1;
  }
  Result result;
  // poll ignores negative descriptors. Preserve stream indices after EOF.
  pollfd pipes[2] = {{streams[0].reader, POLLIN, 0}, {streams[1].reader, POLLIN, 0}};
  while (pipes[0].fd >= 0 || pipes[1].fd >= 0) {
    const int remaining = deadline.remaining();
    if (remaining == 0) return deadline.expired(program);
    if (poll(pipes, 2, remaining) < 0) {
      if (errno == EINTR) continue;
      return fail("could not poll child output");
    }
    for (int i = 0; i < 2; ++i) {
      if (!pipes[i].revents) continue;
      char buffer[16384];
      const auto count = read(pipes[i].fd, buffer, sizeof(buffer));
      if (count < 0) {
        if (errno == EINTR) continue;
        return fail("could not read child output");
      }
      if (count == 0) {
        close(pipes[i].fd);
        streams[i].reader = pipes[i].fd = -1;
      } else {
        append(i == 0 ? result.out : result.err, buffer, static_cast<std::size_t>(count));
      }
    }
  }

  // EOF is not an exit notification. Spend only the unused drain budget.
  int status = 0;
  for (;;) {
    const pid_t done = waitpid(pid, &status, deadline.timeout ? WNOHANG : 0);
    if (done == pid) {
      child.pid = -1;
      break;
    }
    if (done < 0 && errno != EINTR) {
      if (errno == ECHILD) child.pid = -1;
      return fail("could not wait for child");
    }
    if (deadline.remaining() == 0) return deadline.expired(program);
    if (done == 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  if (WIFEXITED(status)) result.exit_code = WEXITSTATUS(status);
  else if (WIFSIGNALED(status)) result.exit_code = 128 + WTERMSIG(status);
  else return fail("could not read child exit status");
  return result;
}
#else
inline std::wstring command_line(const std::string &program,
                                 const std::vector<std::string> &args) {
  std::vector<std::string> argv{program};
  argv.insert(argv.end(), args.begin(), args.end());
  return nilbuild::detail::command_line(argv);
}

struct Handle {
  HANDLE value = nullptr;

  Handle() = default;
  Handle(const Handle &) = delete;
  Handle &operator=(const Handle &) = delete;
  ~Handle() { close(); }

  void close() {
    if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value);
    value = nullptr;
  }
};

struct Child {
  Handle job, process, thread;
  bool assigned = false;
  bool complete = false;

  ~Child() {
    if (!process.value || complete) return;
    if (!assigned || !TerminateJobObject(job.value, 1))
      TerminateProcess(process.value, 1);
    WaitForSingleObject(process.value, 5000);
  }
};

struct HandleList {
  std::vector<unsigned char> bytes;
  LPPROC_THREAD_ATTRIBUTE_LIST list = nullptr;
  ~HandleList() { if (list) DeleteProcThreadAttributeList(list); }

  bool init(HANDLE (&handles)[3], STARTUPINFOEXW &startup) {
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    if (!size) return false;
    bytes.resize(size);
    auto *attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(bytes.data());
    if (!InitializeProcThreadAttributeList(attributes, 1, 0, &size)) return false;
    list = attributes;
    if (!UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                   handles, sizeof(handles), nullptr, nullptr))
      return false;
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = handles[0];
    startup.StartupInfo.hStdOutput = handles[1];
    startup.StartupInfo.hStdError = handles[2];
    startup.lpAttributeList = list;
    return true;
  }
};

inline Result capture(const std::string &program, const std::vector<std::string> &args,
                      const Deadline &deadline) {
  std::wstring command;
  try {
    command = command_line(program, args);
  } catch (const std::exception &error) {
    return fail(error.what());
  }

  // Explicit inheritance keeps concurrent launches from borrowing one
  // another's write handles, which would delay EOF until unrelated exits.
  Handle readers[2], writers[2], input;
  SECURITY_ATTRIBUTES security{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
  for (int i = 0; i < 2; ++i)
    if (!CreatePipe(&readers[i].value, &writers[i].value, &security, 0) ||
        !SetHandleInformation(readers[i].value, HANDLE_FLAG_INHERIT, 0))
      return fail("could not create output pipes");
  const HANDLE parent_input = GetStdHandle(STD_INPUT_HANDLE);
  if (!parent_input || parent_input == INVALID_HANDLE_VALUE) {
    input.value = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              &security, OPEN_EXISTING, 0, nullptr);
    if (input.value == INVALID_HANDLE_VALUE) return fail("could not open child input");
  } else if (!DuplicateHandle(GetCurrentProcess(), parent_input, GetCurrentProcess(),
                              &input.value, 0, TRUE, DUPLICATE_SAME_ACCESS)) {
    return fail("could not inherit child input");
  }
  HANDLE inherited[] = {input.value, writers[0].value, writers[1].value};
  HandleList attributes;
  STARTUPINFOEXW startup{};
  if (!attributes.init(inherited, startup)) return fail("could not prepare child streams");

  // Assign the job before the child can launch another writer. A timeout
  // then covers the process tree even when the original process has exited.
  Child child;
  child.job.value = CreateJobObjectW(nullptr, nullptr);
  if (!child.job.value) return fail("could not create child job");
  PROCESS_INFORMATION info{};
  if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE,
                      EXTENDED_STARTUPINFO_PRESENT | CREATE_SUSPENDED,
                      nullptr, nullptr, &startup.StartupInfo, &info))
    return fail("could not start '" + program + "' (error " +
                std::to_string(GetLastError()) + ")");
  child.process.value = info.hProcess;
  child.thread.value = info.hThread;
  for (auto &writer : writers) writer.close();
  child.assigned = AssignProcessToJobObject(child.job.value, info.hProcess) != FALSE;
  if (!child.assigned || ResumeThread(info.hThread) == static_cast<DWORD>(-1))
    return fail("could not start '" + program + "'");

  Result result;
  bool exited = false;
  while (!exited || readers[0].value || readers[1].value) {
    if (deadline.remaining() == 0) return deadline.expired(program);
    bool progress = false;
    for (int i = 0; i < 2; ++i) {
      auto &pipe = readers[i];
      if (!pipe.value) continue;
      DWORD available = 0;
      if (!PeekNamedPipe(pipe.value, nullptr, 0, nullptr, &available, nullptr)) {
        if (GetLastError() != ERROR_BROKEN_PIPE) return fail("could not poll child output");
        pipe.close();
      } else if (available) {
        char buffer[16384];
        DWORD count = 0;
        if (!ReadFile(pipe.value, buffer, std::min<DWORD>(available, sizeof(buffer)),
                      &count, nullptr))
          return fail("could not read child output");
        append(i == 0 ? result.out : result.err, buffer, count);
        progress = true;
      }
    }
    if (progress) continue;
    if (exited) {
      if (readers[0].value || readers[1].value) Sleep(1);
      continue;
    }
    // Both streams may close long before the child exits. Wait only for
    // the budget left after draining, without spinning on a silent child.
    const DWORD wait = readers[0].value || readers[1].value
                           ? 1u : static_cast<DWORD>(deadline.remaining());
    const DWORD state = WaitForSingleObject(child.process.value, wait);
    if (state == WAIT_OBJECT_0) exited = true;
    else if (state != WAIT_TIMEOUT) return fail("could not wait for child");
  }
  DWORD status = 0;
  if (!GetExitCodeProcess(child.process.value, &status))
    return fail("could not read child exit status");
  child.complete = true;
  result.exit_code = status;
  return result;
}
#endif
} // namespace detail

inline Result run(const std::string &program, const std::vector<std::string> &args,
                  std::int64_t timeout_ms) {
  if (!detail::valid_arguments(program, args))
    return detail::fail("invalid program or argument");
  if (timeout_ms < 0) return detail::fail("timeout must be nonnegative");
  return detail::capture(program, args, detail::Deadline{timeout_ms});
}

inline Result run_foreground(const std::string &program,
                             const std::vector<std::string> &args) {
  const auto fail = [](const std::string &message) {
    return Result{0, {}, {}, "process.run_foreground: " + message};
  };
  if (!detail::valid_arguments(program, args))
    return fail("invalid program or argument");

  // A child inherits the host's actual streams, including redirected files.
  // Flush both the interpreter's C++ streams and the native runtime's stdio.
  std::cout.flush();
  std::cerr.flush();
  std::fflush(stdout);
  std::fflush(stderr);
#ifdef _WIN32
  std::wstring command;
  try {
    command = detail::command_line(program, args);
  } catch (const std::exception &error) {
    return fail(error.what());
  }

  // Share an attached console by default, with no new process group. For
  // redirection, pass only duplicates of the three active CRT streams. A
  // host can use _dup2 without changing the process's Win32 standard handles.
  STARTUPINFOEXW startup{};
  startup.StartupInfo.cb = sizeof(STARTUPINFOW);
  detail::Handle streams[3];
  HANDLE inherited[3]{};
  detail::HandleList attributes;
  const bool redirected = !::ny::detail::standard_stream_is_console(stdin) ||
                          !::ny::detail::standard_stream_is_console(stdout) ||
                          !::ny::detail::standard_stream_is_console(stderr);
  if (redirected) {
    FILE *files[] = {stdin, stdout, stderr};
    for (int i = 0; i < 3; ++i) {
      const int fd = _fileno(files[i]);
      const auto raw = fd < 0 ? -1 : _get_osfhandle(fd);
      if (raw == -1 || raw == -2) {
        // No console or redirected stream in the host. Give the child an
        // explicit EOF/sink instead of a handle to an unrelated resource.
        SECURITY_ATTRIBUTES security{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
        streams[i].value = CreateFileW(L"NUL", i == 0 ? GENERIC_READ : GENERIC_WRITE,
                                       FILE_SHARE_READ | FILE_SHARE_WRITE, &security,
                                       OPEN_EXISTING, 0, nullptr);
        if (streams[i].value == INVALID_HANDLE_VALUE)
          return fail("cannot open child stream");
      } else if (!DuplicateHandle(GetCurrentProcess(), reinterpret_cast<HANDLE>(raw),
                                  GetCurrentProcess(), &streams[i].value, 0, TRUE,
                                  DUPLICATE_SAME_ACCESS)) {
        return fail("cannot inherit child stream");
      }
      inherited[i] = streams[i].value;
    }
    if (!attributes.init(inherited, startup)) return fail("cannot prepare child streams");
  }
  PROCESS_INFORMATION child{};
  if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, redirected ? TRUE : FALSE,
                      redirected ? EXTENDED_STARTUPINFO_PRESENT : 0, nullptr, nullptr,
                      &startup.StartupInfo, &child)) {
    const DWORD error = GetLastError();
    return fail("cannot start '" + program + "': " + nilbuild::detail::last_error_message(error));
  }
  CloseHandle(child.hThread);
  for (auto &stream : streams) stream.close();
  DWORD status = 0;
  const bool ok = WaitForSingleObject(child.hProcess, INFINITE) == WAIT_OBJECT_0 &&
                  GetExitCodeProcess(child.hProcess, &status);
  CloseHandle(child.hProcess);
  if (!ok) return fail("cannot read child exit status");
  return {status, {}, {}, {}};
#else
  auto argv = detail::raw_arguments(program, args);
  pid_t child = 0;
  // No capture file actions or process group attributes. The child must stay
  // in the terminal's foreground group to read stdin and receive signals.
  const int error = posix_spawnp(&child, argv.front(), nullptr, nullptr,
                                 argv.data(), detail::environment());
  if (error != 0)
    return fail("cannot start '" + program + "': " + std::strerror(error));
  int status = 0;
  pid_t done;
  do {
    done = waitpid(child, &status, 0);
  } while (done < 0 && errno == EINTR);
  if (done < 0 || (!WIFEXITED(status) && !WIFSIGNALED(status)))
    return fail("cannot read child exit status");
  return {WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status), {}, {}, {}};
#endif
}
} // namespace ny::process_capture

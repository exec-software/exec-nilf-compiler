#ifndef NIL_PROCESS_SUPPORT_HPP
#define NIL_PROCESS_SUPPORT_HPP

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ny::process_support {

inline constexpr std::size_t maximum_jobs_per_vm = 4;
inline constexpr std::size_t maximum_live_streaming_terminals_per_vm = 8;
inline constexpr std::size_t maximum_streaming_terminals_per_vm = 16;
inline constexpr std::size_t maximum_background_jobs_per_vm = 4;
inline constexpr std::size_t maximum_detached_observations_per_vm = 16;
inline constexpr std::size_t maximum_arguments = 256;
inline constexpr std::size_t maximum_argument_bytes = 128 * 1024;
inline constexpr std::size_t maximum_environment_omissions = 32;
inline constexpr std::size_t maximum_environment_entries = 256;
inline constexpr std::size_t maximum_environment_bytes = 128 * 1024;

struct Job;
struct Detached;
struct LoggedDetached;

struct Start {
  std::shared_ptr<Job> job;
  std::string error;
};

struct StartDetached {
  std::shared_ptr<Detached> observation;
  std::string error;
};

struct StartLoggedDetached {
  std::shared_ptr<LoggedDetached> observation;
  std::int64_t pid = 0;
  std::string error;
};

struct DetachedStartup {
  int exit_code = -1, signal = 0;
  bool running = false, cancelled = false;
  const char *error = nullptr;
};

struct Result {
  std::string standard_output, standard_error;
  int exit_code = 0, signal = 0;
  bool timed_out = false, cancelled = false, output_limited = false;
  const char *error = nullptr;
};

struct Output {
  std::string standard_output, standard_error;
  std::size_t stdout_next = 0, stderr_next = 0;
  bool finished = false, drained = false;
  const char *error = nullptr;
};

struct TerminalOutput {
  std::string data;
  std::uint64_t start = 0, next = 0;
  int exit_code = 0, signal = 0;
  bool finished = false, drained = false, cancelled = false;
  const char *error = nullptr;
};

struct Update {
  std::int64_t accepted = 0;
  const char *error = nullptr;
};

struct OwnedLoopbackProcess {
  std::string generation, executable, executable_identity, arguments, listener;
  const char *error = nullptr;
};

Start start_verified(const std::string &root, const std::string &identity,
                     const std::string &executable,
                     const std::vector<std::string_view> &arguments,
                     const std::string &input, std::int64_t timeout_ms,
                     std::int64_t capture_bytes);
Start start_with_directory_verified(const std::string &root, const std::string &identity,
                                    const std::string &extra_path, const std::string &extra_identity,
                                    const std::string &executable, const std::vector<std::string_view> &arguments,
                                    const std::string &input, std::int64_t timeout_ms, std::int64_t capture_bytes);
Start start_terminal_verified(const std::string &root, const std::string &identity,
                              const std::string &executable,
                              const std::vector<std::string_view> &arguments,
                              std::int64_t columns, std::int64_t rows,
                              std::int64_t timeout_ms, std::int64_t capture_bytes);
Start start_streaming_terminal_verified(const std::string &root, const std::string &identity,
                                        const std::string &executable,
                                        const std::vector<std::string_view> &arguments,
                                        std::int64_t columns, std::int64_t rows,
                                        std::int64_t history_bytes);
Start start_streaming_terminal_environment_verified(const std::string &root, const std::string &identity,
                                                    const std::string &executable,
                                                    const std::vector<std::string_view> &arguments,
                                                    const std::vector<std::string_view> &environment,
                                                    std::int64_t columns, std::int64_t rows,
                                                    std::int64_t timeout_ms, std::int64_t history_bytes);
Start start_duplex_verified(const std::string &root, const std::string &identity,
                            const std::string &executable,
                            const std::vector<std::string_view> &arguments,
                            std::int64_t timeout_ms, std::int64_t capture_bytes);
Start start_duplex_environment_verified(const std::string &root, const std::string &identity,
                                        const std::string &executable, const std::vector<std::string_view> &arguments,
                                        const std::vector<std::string_view> &environment,
                                        std::int64_t timeout_ms, std::int64_t capture_bytes);
Start start_background_verified(const std::string &root, const std::string &identity,
                                const std::string &executable, const std::vector<std::string_view> &arguments,
                                std::int64_t history_bytes);
StartDetached start_detached_verified(const std::string &root, const std::string &identity,
                                      const std::string &executable,
                                      const std::vector<std::string_view> &arguments,
                                      const std::vector<std::string_view> &omit_environment,
                                      std::int64_t startup_ms);
bool detached_observation_expired(const Detached &observation) noexcept;
std::optional<bool> poll_detached(const Detached &observation) noexcept;
StartLoggedDetached start_logged_detached_verified(const std::string &root, const std::string &identity,
                                                   const std::string &executable,
                                                   const std::vector<std::string_view> &arguments,
                                                   const std::vector<std::string_view> &environment,
                                                   const std::string &log_root, const std::string &log_identity,
                                                   const std::string &log_name, std::int64_t watch_ms);
bool logged_detached_observation_expired(const LoggedDetached &observation) noexcept;
std::optional<DetachedStartup> poll_logged_detached(LoggedDetached &observation) noexcept;
bool cancel_logged_detached(LoggedDetached &observation) noexcept;
void abandon_logged_detached(LoggedDetached &observation) noexcept;
Update write_terminal(Job &job, std::string_view input);
Update resize_terminal(Job &job, std::int64_t columns, std::int64_t rows);
Update write_input(Job &job, std::string_view input);
Update close_input(Job &job);
bool cancel(Job &job) noexcept;
Update force_close_streaming_terminal(Job &job) noexcept;
Output read_output(Job &job, std::int64_t stdout_offset, std::int64_t stderr_offset,
                   std::int64_t max_bytes);
TerminalOutput read_streaming_terminal(Job &job, std::int64_t offset, std::int64_t max_bytes);
TerminalOutput read_background(Job &job, std::int64_t offset, std::int64_t max_bytes);
Update owns_ipv4_loopback_listener(Job &job, std::int64_t port);
OwnedLoopbackProcess inspect_owned_ipv4_loopback_listener(std::int64_t pid, std::int64_t port);
std::int64_t background_pid(const Job &job) noexcept;
bool is_background(const Job &job) noexcept;
bool is_streaming_terminal(const Job &job) noexcept;
bool is_finished(const Job &job) noexcept;
std::optional<Result> collect(Job &job) noexcept;

} // namespace ny::process_support

#endif

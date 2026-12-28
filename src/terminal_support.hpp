/*
 * Copyright (C) 2008 - 2026 Execute Software. All rights reserved.
 * SPDX-License-Identifier: MIT
 */
#ifndef NIL_TERMINAL_SUPPORT_HPP
#define NIL_TERMINAL_SUPPORT_HPP

// Owning the terminal the program was started from.
//
// nil.std.io's console is line-oriented by design: read_line waits for a
// newline, write goes to a buffered stream, and the host terminal keeps
// echoing keys and buffering lines on the program's behalf. That is the right
// shape for a filter and the wrong shape for anything that draws, because a
// program that cannot read a key until Return is pressed cannot respond to one,
// and a program that cannot measure its window cannot lay anything out in it.
//
// This is the smallest set of operations that removes that limit: ask whether
// a terminal is really there, measure it, take it out of line mode, read
// whatever has been typed without waiting for a line, and give it back. Five
// questions the operating system alone can answer.
//
// Everything above them is text. Moving the cursor, clearing a region, the
// alternate screen, colour -- all of it is bytes written to standard output,
// so none of it is here. A framework composes those escape sequences itself
// and this stays at the boundary where the kernel is unavoidable.
//
// Two properties are deliberate:
//
//   * Raw mode is restored on exit, including an exit through a fault. The
//     attributes are captured at each acquisition and restored at release,
//     because a program that dies in raw mode leaves a shell with no echo and
//     no line editing, and the person has to know to type `reset` blind.
//
//   * Reading is refused unless raw mode is active. In line mode the host has
//     buffered input on the program's behalf and these reads would take bytes
//     out from under nil.std.io's console, so the answer is an error rather
//     than two readers quietly splitting one stream.

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>

#if !defined(_WIN32)
#include <cerrno>
#include <chrono>
#include <cstring>
#include <mutex>
#include <poll.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>
#endif

namespace ny::terminal_support {

/** The input a read may take in one call. A key press is a handful of bytes;
 *  a paste is bounded only by the terminal, so reads are chunked rather than
 *  unbounded, and a caller that wants the rest asks again. */
inline constexpr std::size_t MAX_READ_BYTES = 4096U;

/** How long a read may wait. A frame loop passes a frame interval; a program
 *  waiting for a key passes a second or two and asks again. An unbounded wait
 *  is not offered: a loop that cannot time out cannot animate or redraw. */
inline constexpr std::int64_t MAX_TIMEOUT_MS = 60000;

/** Whether an interrupt key reaches the program or the signal handler.
 *  Named rather than passed as a flag, because the two modes differ in who
 *  owns Ctrl-C and that is worth reading at the call site. */
enum class InterruptMode : std::int64_t {
  /** Ctrl-C raises SIGINT as usual: the program can always be stopped. */
  signals_the_process = 0,
  /** Ctrl-C arrives as the byte 0x03. The program is then responsible for
   *  offering a way out, and a program that forgets cannot be interrupted. */
  arrives_as_a_key = 1,
};

/** One answer. `error` empty means the call succeeded; `value` carries a
 *  measurement and `bytes` carries input, each meaningless for the other. */
struct Answer {
  std::int64_t value = 0;
  std::string bytes;
  std::string error;

  bool ok() const { return error.empty(); }

  static Answer failed(std::string message) {
    Answer answer;
    answer.error = std::move(message);
    return answer;
  }
};

#if defined(_WIN32)

// The console API can do all of this -- virtual terminal input, a screen
// buffer query, a waitable input handle -- and none of it is written here yet.
// An untested implementation that reports success would be worse than this: a
// caller can handle a refusal, and cannot handle a window measured as 80x24
// because nobody checked. Recorded in docs/platform-support.md.
inline const char *unsupported_reason() {
  return "terminal: the raw-mode terminal is not implemented on Windows; "
         "nil.std.io's line-oriented console is available there";
}

inline bool is_input_terminal() { return false; }
inline bool is_output_terminal() { return false; }
inline Answer columns() { return Answer::failed(unsupported_reason()); }
inline Answer rows() { return Answer::failed(unsupported_reason()); }
inline Answer begin_raw(std::int64_t, const void *) { return Answer::failed(unsupported_reason()); }
inline Answer end_raw(const void *) { return Answer::failed(unsupported_reason()); }
inline void release_raw(const void *) noexcept {}
inline Answer read_available(std::int64_t, const void *) { return Answer::failed(unsupported_reason()); }

#else

/** One process terminal, shared by the VM and native invocations. Only the
 *  owner that acquired it can read or release it. In particular, ending a
 *  parallel worker's context must leave the calling program's input alone. */
struct SavedState {
  std::mutex mutex;
  termios attributes{};
  const void *owner = nullptr;
};

inline SavedState &saved_state() {
  static SavedState state;
  return state;
}

// Keep the owner until restoration succeeds so cleanup can retry.
inline bool restore(SavedState &state) noexcept {
  if (tcsetattr(STDIN_FILENO, TCSANOW, &state.attributes) != 0)
    return false;
  state.owner = nullptr;
  return true;
}

inline void release_raw(const void *owner) noexcept {
  auto &state = saved_state();
  std::lock_guard<std::mutex> guard(state.mutex);
  if (state.owner && state.owner == owner)
    restore(state);
}

inline bool is_input_terminal() { return isatty(STDIN_FILENO) == 1; }

inline bool is_output_terminal() { return isatty(STDOUT_FILENO) == 1; }

/** Measure the window. Asked of standard output, because that is where the
 *  drawing goes: a program whose input is a pipe and whose output is still a
 *  terminal can be drawn to, and one whose output is redirected cannot be,
 *  whatever its input says. */
inline Answer measure(bool bWantColumns) {
  winsize window{};
  if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &window) != 0) {
    return Answer::failed(std::string("terminal: cannot measure the window: ") + std::strerror(errno));
  }

  const std::uint16_t measurement = bWantColumns ? window.ws_col : window.ws_row;
  if (measurement == 0) {
    // A terminal that reports zero is a terminal whose size is genuinely
    // unknown -- a pty nobody has sized yet. Answering 80x24 here would be
    // inventing a measurement, and a layout built on an invented one is wrong
    // in a way that looks deliberate.
    return Answer::failed("terminal: the window reports no size");
  }
  Answer answer;
  answer.value = static_cast<std::int64_t>(measurement);
  return answer;
}

inline Answer columns() { return measure(true); }

inline Answer rows() { return measure(false); }

/** Take the terminal out of line mode.
 *
 *  Echo off, canonical mode off, and the read timing set so a read returns
 *  whatever is there. Output processing is left alone: a framework that moves
 *  the cursor by hand still wants \n to mean a new line, and turning ONLCR off
 *  here would stagger every line a caller writes with nil.std.io. */
inline Answer begin_raw(std::int64_t mode, const void *owner) {
  if (mode != static_cast<std::int64_t>(InterruptMode::signals_the_process) &&
      mode != static_cast<std::int64_t>(InterruptMode::arrives_as_a_key)) {
    return Answer::failed("terminal: unknown interrupt mode");
  }
  if (!is_input_terminal()) {
    return Answer::failed("terminal: standard input is not a terminal");
  }

  SavedState &state = saved_state();
  std::lock_guard<std::mutex> guard(state.mutex);
  if (state.owner) {
    // Already owned. Answering twice-is-fine would let a caller's second
    // begin/end pair restore line mode under the first.
    return Answer::failed("terminal: raw mode is already active");
  }

  termios current{};
  if (tcgetattr(STDIN_FILENO, &current) != 0) {
    return Answer::failed(std::string("terminal: cannot read the terminal attributes: ") + std::strerror(errno));
  }
  // Process exit can bypass invocation cleanup, for example on a native
  // fault. Register after constructing the state so the hook runs first.
  static const int registered = std::atexit([]() {
    auto &active = saved_state();
    std::lock_guard<std::mutex> lock(active.mutex);
    if (active.owner) restore(active);
  });
  if (registered != 0)
    return Answer::failed("terminal: cannot register terminal cleanup");

  termios raw = current;
  raw.c_lflag &= static_cast<tcflag_t>(~(ECHO | ICANON | IEXTEN));
  if (mode == static_cast<std::int64_t>(InterruptMode::arrives_as_a_key)) {
    raw.c_lflag &= static_cast<tcflag_t>(~ISIG);
  } else {
    raw.c_lflag |= ISIG;
  }
  // Flow control off: Ctrl-S would otherwise freeze a drawing program with no
  // sign of why. CR left untranslated so Return is one known byte.
  raw.c_iflag &= static_cast<tcflag_t>(~(IXON | ICRNL | INPCK | ISTRIP | BRKINT));
  raw.c_cc[VMIN] = 0;
  raw.c_cc[VTIME] = 0;

  if (tcsetattr(STDIN_FILENO, TCSANOW, &raw) != 0) {
    return Answer::failed(std::string("terminal: cannot enter raw mode: ") + std::strerror(errno));
  }
  state.attributes = current;
  state.owner = owner;
  return Answer{};
}

/** Give the terminal back. Safe to call when raw mode is not active, because
 *  that is what a cleanup path wants: it should not have to track whether the
 *  failure happened before or after the mode was taken. */
inline Answer end_raw(const void *owner) {
  SavedState &state = saved_state();
  std::lock_guard<std::mutex> guard(state.mutex);
  if (!state.owner) {
    return Answer{};
  }
  if (state.owner != owner)
    return Answer::failed("terminal: raw mode belongs to another invocation");
  if (!restore(state)) {
    return Answer::failed(std::string("terminal: cannot restore the terminal: ") + std::strerror(errno));
  }
  return Answer{};
}

/** Read whatever has been typed, waiting up to a limit for the first byte.
 *
 *  An empty answer is a timeout, not an end of input: a frame loop asks every
 *  frame and most frames have nothing to report. A genuine end of input --
 *  the terminal closing -- is an error, because a drawing program must not
 *  mistake a closed terminal for a quiet one and keep painting into it. */
inline Answer read_available(std::int64_t timeout_ms, const void *owner) {
  if (timeout_ms < 0 || timeout_ms > MAX_TIMEOUT_MS) {
    return Answer::failed("terminal: the timeout is outside 0 to 60000 milliseconds");
  }
  {
    auto &state = saved_state();
    std::lock_guard<std::mutex> guard(state.mutex);
    // In line mode the host buffers input for nil.std.io's console. Reading
    // the descriptor here would take bytes out from under it.
    if (!state.owner)
      return Answer::failed("terminal: raw mode is not active, so there is no unbuffered input to read");
    if (state.owner != owner)
      return Answer::failed("terminal: raw mode belongs to another invocation");
  }

  pollfd watched{};
  watched.fd = STDIN_FILENO;
  watched.events = POLLIN;

  // Interrupted waits still share the caller's original timeout.
  using clock = std::chrono::steady_clock;
  const auto deadline = clock::now() + std::chrono::milliseconds(timeout_ms);
  int remaining_ms = static_cast<int>(timeout_ms);
  int ready = 0;
  for (;;) {
    ready = poll(&watched, 1, remaining_ms);
    if (ready >= 0 || errno != EINTR) break;
    const auto remaining = deadline - clock::now();
    if (remaining <= clock::duration::zero()) return Answer{};
    remaining_ms = static_cast<int>(std::chrono::ceil<std::chrono::milliseconds>(remaining).count());
  }

  if (ready < 0) {
    return Answer::failed(std::string("terminal: cannot wait for input: ") + std::strerror(errno));
  }
  if (ready == 0) {
    // Nothing typed within the window. The common answer in a frame loop.
    return Answer{};
  }

  char buffer[MAX_READ_BYTES];
  ssize_t taken = 0;
  do {
    taken = read(STDIN_FILENO, buffer, MAX_READ_BYTES);
  } while (taken < 0 && errno == EINTR);

  if (taken < 0) {
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      return Answer{};
    }
    return Answer::failed(std::string("terminal: cannot read input: ") + std::strerror(errno));
  }
  if (taken == 0) {
    return Answer::failed("terminal: standard input has closed");
  }

  Answer answer;
  answer.bytes.assign(buffer, static_cast<std::size_t>(taken));
  answer.value = taken;
  return answer;
}

#endif

} // namespace ny::terminal_support

#endif // NIL_TERMINAL_SUPPORT_HPP

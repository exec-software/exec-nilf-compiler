#include "pattern_engine.hpp"

#include <cstdio>
#include <cstdlib>
#include <new>

namespace {
std::size_t largest_request = 0;
std::size_t allocation_limit = 0;

void check(bool ok, const char *pattern, const std::string &diagnostic) {
  if (ok) return;
  std::fprintf(stderr, "Unexpected result for %s (%s)\n", pattern, diagnostic.c_str());
  std::exit(1);
}
} // namespace

// This executable alone simulates a heap too small for an expanded program.
// Calibrate against a successful compile to avoid assuming an instruction size.
void *operator new(std::size_t bytes) {
  if (bytes > largest_request) largest_request = bytes;
  if (allocation_limit && bytes > allocation_limit) throw std::bad_alloc();
  if (auto *storage = std::malloc(bytes ? bytes : 1)) return storage;
  throw std::bad_alloc();
}
void operator delete(void *storage) noexcept { std::free(storage); }
void operator delete(void *storage, std::size_t) noexcept { std::free(storage); }

int main() {
  using namespace ny::patterns;
  largest_request = 0;
  const auto control = validate("a{1000}");
  check(control.empty() && largest_request, "a{1000}", control);
  allocation_limit = largest_request;

  // One above the instruction budget fails at the final accept instruction.
  // Syntax, lowering order and input checks must retain their precedence.
  constexpr auto instructions = "pattern limit exceeded: compiled instructions";
  constexpr auto loops = "pattern limit exceeded: repetition loop slots";
  constexpr auto steps = "pattern limit exceeded: compile steps";
  const struct {
    const char *pattern;
    status code;
    const char *message;
  } cases[] = {
      {"(a{1000}){1000}", status::limit, instructions},
      {"(?:a{1000}){16}a{382}", status::limit, instructions},
      {"(?:a{1000}){8}(a*){300}(a{1000}){1000}", status::limit, loops},
      {"(?:a{1000}){8}(?:(?:){1000}){1000}", status::limit, steps},
      {"(a{1000}){1000}(a*){300}", status::limit, instructions},
      {"(a{1000}){1000}(?:(?:){1000}){1000}", status::limit, instructions},
      {"(a{1000}){1000}[", status::invalid_pattern, "pattern byte 16: unfinished character class"},
  };
  for (const auto &test : cases) {
    for (const auto start : {0, -1}) {
      const auto found = search(test.pattern, "", start);
      check(found.code == test.code && found.error == test.message && found.spans.empty(),
            test.pattern, found.error);
    }
    const auto diagnostic = validate(test.pattern);
    check(diagnostic == test.message, test.pattern, diagnostic);
  }

  // A legal program can still exhaust the heap. Once storage is available,
  // all 16,381 bytes plus the two group-zero saves and accept must fit.
  constexpr auto exact = "(?:a{1000}){16}a{381}";
  const auto limited = search(exact, "");
  check(limited.code == status::error, exact, limited.error);
  allocation_limit = 0;
  const auto valid = validate(exact);
  check(valid.empty(), exact, valid);
}

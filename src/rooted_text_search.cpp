#include "rooted_text_search.hpp"

#include "../../common/strict_json.hpp"
#include "pattern_engine.hpp"
#include "secure_file_io.hpp"

#include <algorithm>
#include <cstddef>
#include <exception>
#include <string_view>
#include <utility>

namespace ny::detail {
namespace {

constexpr std::uint64_t maximum_file = 1024 * 1024;
constexpr std::uint64_t maximum_input = 64 * maximum_file;
constexpr std::size_t maximum_excerpt = 1024;

std::string excerpt_of(std::string_view line) {
  constexpr std::string_view whitespace = " \t\r\f\v";
  const auto first = line.find_first_not_of(whitespace);
  if (first == std::string_view::npos) return {};
  line = line.substr(first, line.find_last_not_of(whitespace) - first + 1);
  if (line.size() > maximum_excerpt) {
    auto end = maximum_excerpt;
    while ((static_cast<unsigned char>(line[end]) & 0xc0) == 0x80) --end;
    line = line.substr(0, end);
  }
  return std::string(line);
}

} // namespace

RootedTextMatches search_verified_rooted_text_utf8(
    const std::string &root, const std::string &root_identity,
    const std::string &relative, const std::string &query,
    const std::vector<std::string> &skip_directories,
    const std::vector<std::string> &visible_hidden, bool ignore_ascii_case,
    std::uint64_t maximum_matches, std::uint64_t maximum_entries) {
  if (query.empty() || maximum_matches == 0 || maximum_matches > 1000)
    return {false, {}, false, "invalid text query or line result limit"};
  auto error = patterns::validate(query);
  if (!error.empty()) return {false, {}, false, std::move(error)};
  auto remaining_bytes = maximum_input;
  auto remaining_steps = patterns::limits::execution_steps;
  RootedTextMatches output;
  const auto visit = [&](const std::string &path, std::uint64_t size) {
    if (size > maximum_file) return true;
    // Reserve before opening and charge for any increase seen on the held file.
    if (size > remaining_bytes) return false;
    remaining_bytes -= size;
    const auto snapshot = read_verified_rooted_snapshot_utf8(root, root_identity, path, maximum_file);
    if (!snapshot.ok) {
      output.truncated = true;
      return true;
    }
    if (snapshot.bytes.size() > size) {
      const auto additional = snapshot.bytes.size() - size;
      if (additional > remaining_bytes) return false;
      remaining_bytes -= additional;
    }
    const std::string file(snapshot.bytes.begin(), snapshot.bytes.end());
    if (file.find('\0') != std::string::npos) return true;
    try {
      nil::detail::valid_utf8(file);
    } catch (const std::exception &) {
      return true;
    }

    const auto available = static_cast<std::size_t>(maximum_matches - output.matches.size());
    const auto found = patterns::search_lines(
        query, file, ignore_ascii_case, std::max<std::size_t>(available, 1), remaining_steps);
    if (found.code == patterns::status::limit) return false;
    if (found.code != patterns::status::match && found.code != patterns::status::no_match) {
      error = found.error;
      return false;
    }
    for (const auto &line : found.lines) {
      if (output.matches.size() == maximum_matches) return false;
      auto excerpt = excerpt_of(std::string_view(file).substr(line.start, line.length));
      output.matches.push_back({path, static_cast<std::int64_t>(line.number), std::move(excerpt)});
    }
    return !found.truncated;
  };

  const auto walked = walk_verified_rooted_files_utf8(
      root, root_identity, relative, skip_directories, visible_hidden, maximum_entries, visit);
  if (!walked.ok || !error.empty()) return {false, {}, false, walked.ok ? std::move(error) : walked.error};
  output.ok = true;
  output.truncated = output.truncated || walked.truncated;
  return output;
}

} // namespace ny::detail

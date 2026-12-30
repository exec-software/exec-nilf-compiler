#ifndef NIL_ROOTED_TEXT_SEARCH_HPP
#define NIL_ROOTED_TEXT_SEARCH_HPP

#include <cstdint>
#include <string>
#include <vector>

namespace ny::detail {

struct RootedTextMatch {
  std::string path;
  std::int64_t line;
  std::string excerpt;
};

struct RootedTextMatches {
  bool ok = false;
  std::vector<RootedTextMatch> matches;
  bool truncated = false;
  std::string error;
};

RootedTextMatches search_verified_rooted_text_utf8(
    const std::string &root, const std::string &root_identity,
    const std::string &relative, const std::string &query,
    const std::vector<std::string> &skip_directories,
    const std::vector<std::string> &visible_hidden, bool ignore_ascii_case,
    std::uint64_t maximum_matches, std::uint64_t maximum_entries);

} // namespace ny::detail

#endif

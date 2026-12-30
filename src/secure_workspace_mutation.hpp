#ifndef NIL_SECURE_WORKSPACE_MUTATION_HPP
#define NIL_SECURE_WORKSPACE_MUTATION_HPP

#include "secure_file_io.hpp"

#include <functional>
#include <optional>
#include <utility>

#if defined(__linux__)
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace ny::detail {

struct RootedEntryMutation {
  bool ok = false;
  RootedDirectoryEntry entry;
  std::string error;
};

struct RootedPathProbe {
  bool ok = false;
  std::string kind;
  std::string error;
  RootedDirectoryEntry entry{};
};

RootedDirectory inspect_verified_rooted_directory_utf8(const std::string &root,
    const std::string &identity, const std::string &relative);

RootedPathProbe probe_verified_rooted_path_utf8(const std::string &root,
    const std::string &root_identity, const std::string &relative, bool metadata = false);

struct RootedCharacterDevice {
  std::string identifier;
  std::string error;
};

RootedCharacterDevice stat_verified_rooted_character_device_utf8(const std::string &root,
    const std::string &root_identity, const std::string &relative);

struct RootedEntryAccess {
  std::string kind;
  std::string identity;
  std::string device;
  std::string error;
};

RootedEntryAccess inspect_verified_rooted_read_write_utf8(const std::string &root,
    const std::string &root_identity, const std::string &relative);

struct RootedMissingRevision {
  std::string revision;
  std::string error;
};

struct RootedPublishedRevision {
  std::string revision;
  std::string error;
};

RootedMissingRevision capture_rooted_missing_revision_utf8(const std::string &root,
    const std::string &root_identity, const std::string &relative);
RootedMissingRevision capture_owned_rooted_missing_revision_utf8(const std::string &root,
    const std::string &root_identity, const std::string &relative);
RootedMissingRevision unlink_versioned_owned_rooted_file_utf8(const std::string &root,
    const std::string &root_identity, const std::string &relative, const std::string &expected_sha256,
    const std::string &expected_revision, std::uint64_t maximum_bytes);
AtomicFileWrite create_versioned_rooted_file_utf8(const std::string &root,
    const std::string &root_identity, const std::string &relative, const std::string &revision,
    const std::vector<char> &bytes, std::size_t maximum_bytes);
RootedPublishedRevision create_versioned_owned_rooted_file_utf8(const std::string &root,
    const std::string &root_identity, const std::string &relative, const std::string &revision,
    const std::vector<char> &bytes, std::size_t maximum_bytes);

inline constexpr std::size_t maximum_workspace_tree_files = 256;
inline constexpr std::size_t maximum_workspace_tree_path_bytes = 4096;
inline constexpr std::size_t maximum_workspace_tree_content_bytes = 16 * 1024 * 1024;

RootedDirectory create_verified_rooted_tree_utf8(const std::string &root,
    const std::string &root_identity, const std::string &destination,
    const std::vector<std::pair<std::string, std::string>> &files);
RootedDirectory create_verified_rooted_private_directory_utf8(const std::string &root,
    const std::string &root_identity, const std::string &child);
AtomicFileWrite create_verified_rooted_file_utf8(const std::string &root,
    const std::string &root_identity, const std::string &relative,
    const std::vector<char> &bytes, bool create_parents);
RootedEntryMutation create_verified_rooted_entry_utf8(const std::string &root,
    const std::string &root_identity, const std::string &relative, const std::string &kind,
    bool create_parents);
RootedEntryMutation rename_verified_rooted_entry_utf8(const std::string &root,
    const std::string &root_identity, const std::string &source, const std::string &destination,
    bool create_parents);
AtomicFileWrite remove_owned_rooted_directory_utf8(const std::string &root,
    const std::string &root_identity, const std::string &relative, const std::string &directory_identity);
AtomicFileWrite remove_owned_rooted_directory_resumable_utf8(const std::string &root,
    const std::string &root_identity, const std::string &child, const std::string &directory_identity,
    const std::string &stage, const std::string &stage_identity);
AtomicFileWrite remove_verified_rooted_entry_utf8(const std::string &root,
    const std::string &root_identity, const std::string &relative);

#if defined(__linux__)
namespace workspace {
// Internal descriptor-relative operations for rooted workspace paths.
int rename_no_replace(int from, const char *source, int to, const char *target);
bool names_inode(int parent, const char *name, const struct stat &entry);
bool sync_fd(int fd);
bool securely_owned_directory(int descriptor);

class WorkspaceFd {
public:
  WorkspaceFd() = default;
  explicit WorkspaceFd(int fd) : descriptor_(fd) {}
  WorkspaceFd(const WorkspaceFd &) = delete;
  WorkspaceFd &operator=(const WorkspaceFd &) = delete;
  WorkspaceFd(WorkspaceFd &&other) noexcept : descriptor_(other.release()) {}
  WorkspaceFd &operator=(WorkspaceFd &&other) noexcept {
    if (this != &other) {
      reset();
      descriptor_ = other.release();
    }
    return *this;
  }
  ~WorkspaceFd() { reset(); }
  int get() const noexcept { return descriptor_; }
  explicit operator bool() const noexcept { return descriptor_ >= 0; }
  int release() noexcept { return std::exchange(descriptor_, -1); }

private:
  void reset() noexcept {
    if (descriptor_ >= 0) ::close(descriptor_);
  }
  int descriptor_ = -1;
};

WorkspaceFd open_regular_file(int parent, const std::filesystem::path &name,
                              int access, struct stat &entry);

WorkspaceFd open_verified_root(const std::string &root, const std::string &identity, const char *&reason);
using PathComponents = std::vector<std::filesystem::path>;
std::optional<PathComponents> path_components(const std::string &relative, bool allow_colons = false);
AtomicFileWrite remove_pinned_file(int root, const PathComponents &path, int parent,
    const struct stat &expected, const std::function<bool()> &verify_detached = {});
WorkspaceFd walk_directory(int root, const PathComponents &components, std::size_t count);
bool directory_still_reached(int root, const PathComponents &components, std::size_t count, int directory);
bool same_inode(const struct stat &left, const struct stat &right);
std::optional<std::int64_t> modified_milliseconds(const struct stat &entry);
std::string temporary_name();
AtomicFileWrite publish_file_at(const std::string &root, const std::string &root_identity,
    const PathComponents &components, int parent, const std::vector<char> &bytes, bool replace,
    const std::function<bool(int)> &verify_published = {}, bool executable = false,
    const std::function<bool()> &ready_to_publish = {});
std::string owned_published_revision(const std::string &root, const std::string &root_identity,
    const std::string &relative, const PathComponents &components, int file, const std::vector<char> &bytes);

struct NewDirectoryTree {
  std::string identity;
  std::string error;
};

NewDirectoryTree create_verified_rooted_tree(
    const std::string &root, const std::string &root_identity,
    const std::string &destination,
    const std::vector<std::pair<std::string, std::string>> &files,
    const std::function<void()> &before_publish);
} // namespace workspace
#endif

} // namespace ny::detail

#endif

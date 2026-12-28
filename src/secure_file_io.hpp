#ifndef NY_COMPILER_SECURE_FILE_IO_HPP
#define NY_COMPILER_SECURE_FILE_IO_HPP

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace ny::detail {

struct BoundedFileRead {
  bool ok = false;
  std::vector<char> bytes;
  std::string error;
};

struct BoundedDirectoryNames {
  bool ok = false;
  std::vector<std::string> names;
  std::string error;
};

BoundedDirectoryNames directory_names_utf8(const std::string &path,
                                           std::uint64_t maximum_entries);

struct SymbolicLinkRead {
  bool ok = false;
  std::string target;
  std::string error;
};

SymbolicLinkRead read_symbolic_link_utf8(const std::string &path);

struct RootedFileSnapshot {
  bool ok = false;
  std::vector<char> bytes;
  std::int64_t modified_ms = 0;
  std::string error;
  std::int64_t permissions = 0;
  std::string revision;
};

// The trusted root selector is opened once. Its ancestors are outside the
// relative-path trust boundary. Every relative component is opened from the
// preceding directory handle, rejecting links/reparse points. The relative
// name is strict UTF-8, slash-separated, with no empty, dot, parent, colon or
// backslash components. Only regular files up to maximum_bytes are read;
// maximum_bytes itself cannot exceed 512 MiB. Bytes and mtime are inspected
// through the same final handle, rejecting observed changes during the read.
// This is an anchored namespace read, not a filesystem transaction: privileged
// mounts, hard links and changes after the snapshot are outside its contract.
RootedFileSnapshot read_rooted_file_snapshot_utf8(const std::string &root,
                                                 const std::string &relative,
                                                 std::uint64_t maximum_bytes);

struct RootedDirectory {
  bool ok = false;
  std::string path;
  std::string identity;
  std::string error;
};

struct RootedDirectoryEntry {
  std::string name;
  std::string kind;
  std::int64_t size = 0;
  std::int64_t modified_ms = 0;
};

struct RootedDirectoryListing {
  bool ok = false;
  std::vector<RootedDirectoryEntry> entries;
  std::string error;
};

inline constexpr std::size_t rooted_glob_option_limit = 128;
inline constexpr std::size_t rooted_glob_name_limit = 255;

struct RootedFileMatches {
  bool ok = false;
  std::vector<std::string> paths;
  bool truncated = false;
  std::string error;
};

RootedFileMatches discover_verified_rooted_files_utf8(
    const std::string &root, const std::string &root_identity, const std::string &pattern,
    const std::vector<std::string> &skip_directories, const std::vector<std::string> &visible_hidden,
    bool ignore_case, bool match_basename, std::uint64_t maximum_matches, std::uint64_t maximum_entries);

struct RootedFileWalk {
  bool ok = false;
  bool truncated = false;
  std::string error;
};

using RootedFileVisitor = std::function<bool(const std::string &relative_path, std::uint64_t size)>;

// Visit singly linked regular files under an admitted Linux root. An empty
// relative directory or "." starts at the root. Exclusions apply below the
// chosen directory. Paths always remain root-relative. A false visitor
// ends the walk early with a truncated result. Visited metadata is provisional
// until the walk succeeds, and callers must open contents through a verified
// rooted read to handle concurrent changes.
RootedFileWalk walk_verified_rooted_files_utf8(
    const std::string &root, const std::string &root_identity, const std::string &relative,
    const std::vector<std::string> &skip_names, const std::vector<std::string> &visible_hidden,
    std::uint64_t maximum_entries, const RootedFileVisitor &visit);

struct RootedReplacement {
  bool ok = false;
  std::string sha256;
  std::string error;
  std::string revision;
};

// Linux workspace operations. The optional identity binds the root open to
// one directory previously identified by inspect_rooted_directory_utf8.
RootedDirectory inspect_rooted_directory_utf8(const std::string &root);
RootedDirectoryListing list_rooted_directory_utf8(const std::string &root, const std::string &relative,
                                                  std::uint64_t maximum_entries,
                                                  const std::string &root_identity = {});
RootedFileSnapshot read_verified_rooted_snapshot_utf8(const std::string &root, const std::string &root_identity,
                                                       const std::string &relative, std::uint64_t maximum_bytes,
                                                       bool include_revision = false, bool require_owner = false);
RootedReplacement replace_rooted_snapshot_utf8(const std::string &root, const std::string &relative,
                                                const std::string &expected_sha256, const std::vector<char> &bytes,
                                                std::uint64_t maximum_bytes, const std::string &root_identity = {},
                                                const std::string &expected_revision = {},
                                                bool require_private_publication = false);

struct AtomicFileWrite {
  bool ok = false;
  std::string error;
};

struct FileLockResult {
  bool ok = false;
  std::int64_t token = 0;
  std::string error;
};

// A three-state metadata answer. `ok` says the entry was inspected; `value`
// is the predicate's verdict. A missing or uninspectable entry is an error,
// never a false verdict, so a caller cannot read "absent" as "unsafe" or the
// reverse.
struct FileCheck {
  bool ok = false;
  bool value = false;
  std::string error;
};

struct FilesystemSpace {
  bool ok = false;
  std::int64_t total_bytes = 0;
  std::int64_t free_bytes = 0;
  std::int64_t available_bytes = 0;
  std::string error;
};

// Registry ownership is the execution-context boundary. Tokens are process-
// monotonic and never recycled, and never expose the host descriptor. Locks
// coordinate cooperating callers; Windows also enforces the locked byte range.
// Callers must control the directory ancestry.
class FileLockRegistry {
public:
  FileLockRegistry() = default;
  ~FileLockRegistry() noexcept;
  FileLockRegistry(const FileLockRegistry &) = delete;
  FileLockRegistry &operator=(const FileLockRegistry &) = delete;

  // create=true exclusively creates a fresh private backing file; false
  // requires an existing private regular file. Acquisition never blocks.
  FileLockResult acquire(const std::string &path, bool create);
  FileLockResult acquire_versioned_rooted(const std::string &root, const std::string &root_identity,
                                          const std::string &relative, const std::string &expected_revision);
  // Query only this registry; never releases, reacquires, or inspects a path.
  // Missing, stale, foreign and nonpositive tokens have a false verdict.
  FileCheck is_held(std::int64_t token) const;
  AtomicFileWrite release(std::int64_t token);
  void clear() noexcept;
  bool empty() const noexcept { return descriptors_.empty(); }

private:
#ifdef _WIN32
  // HANDLE is pointer-sized. Keep windows.h out of this shared header.
  std::map<std::int64_t, void *> descriptors_;
#else
  FileLockResult track_descriptor(int descriptor, const char *operation);
  std::map<std::int64_t, int> descriptors_;
#endif
};

bool valid_file_path(const std::string &path);
bool valid_file_path(const std::filesystem::path &path);
bool valid_file_path(const char *path);
// Language text filenames are strict UTF-8 on every host, without Unicode
// normalization. These entry points do not depend on the process code page.
BoundedFileRead read_regular_file_bounded_utf8(const std::string &path,
                                              std::uint64_t maximum_bytes);
BoundedFileRead read_verified_rooted_stream_utf8(const std::string &root, const std::string &root_identity,
                                                 const std::string &relative, std::uint64_t maximum_bytes);
BoundedFileRead read_regular_stream_bounded_utf8(const std::string &path,
                                                std::uint64_t maximum_bytes);
// POSIX statvfs metadata for the filesystem containing a path. Follows links
// normally. Block counts are returned as exact bytes within the i64 range.
FilesystemSpace filesystem_space_utf8(const std::string &path);
AtomicFileWrite write_file_atomic_utf8(const std::string &path,
                                      const std::vector<char> &bytes,
                                      bool replace);
// POSIX and local NTFS. Directory synchronization is explicit; publication
// synchronizes the same anchored directory used to publish the destination.
// An error after publication does not imply that the old destination remains.
// Directory synchronization and directory metadata inspection reject trailing
// separators except for filesystem-root paths, preserving no-follow rules.
AtomicFileWrite sync_directory_utf8(const std::string &path);
AtomicFileWrite write_file_durable_utf8(const std::string &path,
                                       const std::vector<char> &bytes,
                                       bool replace);
// Exclusive owner-only directory creation: an existing entry is never adopted.
// POSIX permissions or the Windows owner-only DACL are applied at creation.
AtomicFileWrite create_private_directory_utf8(const std::string &path);
// No-follow metadata predicates. These inspect a path, so the
// answer describes the entry at inspection time and is not a safe substitute
// for a checked no-follow open: a preflight check cannot close the
// window between inspection and use. Publication and lock acquisition keep
// their own checked opens.
FileCheck private_regular_file_utf8(const std::string &path);
FileCheck private_directory_utf8(const std::string &path);
// Host callers retain the native path / legacy narrow-string contract.
BoundedFileRead read_regular_file_bounded(const std::string &path,
                                          std::uint64_t maximum_bytes);
BoundedFileRead read_regular_file_bounded(const std::filesystem::path &path,
                                          std::uint64_t maximum_bytes);
BoundedFileRead read_regular_file_bounded(const char *path,
                                          std::uint64_t maximum_bytes);
AtomicFileWrite write_file_atomic(const std::string &path,
                                  const std::vector<char> &bytes,
                                  bool replace);
AtomicFileWrite write_file_atomic(const std::filesystem::path &path,
                                  const std::vector<char> &bytes,
                                  bool replace);
AtomicFileWrite write_file_atomic(const char *path,
                                  const std::vector<char> &bytes,
                                  bool replace);

} // namespace ny::detail

#endif

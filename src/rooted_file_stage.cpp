#include "rooted_file_stage.hpp"

#if defined(__linux__)
#include "secure_workspace_mutation.hpp"
#include "../../common/content_digest.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <fcntl.h>
#include <limits>
#include <optional>
#include <sys/file.h>
#include <vector>
#endif

namespace ny::detail {
namespace {
RootedStageResult failure(const char *reason) { return {false, 0, reason}; }

#if defined(__linux__)
using workspace::WorkspaceFd;
constexpr std::size_t maximum_stages = 64;
// SHA-256 represents the full length in bits in an unsigned 64-bit field.
constexpr std::int64_t maximum_stage_bytes = std::numeric_limits<std::int64_t>::max() / 4;
std::atomic<std::uint64_t> next_stage_token{0x1000000000000000ULL};

std::int64_t stage_token() {
  auto token = next_stage_token.load(std::memory_order_relaxed);
  do {
    if (token > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
      return 0;
  } while (!next_stage_token.compare_exchange_weak(token, token + 1, std::memory_order_relaxed));
  return static_cast<std::int64_t>(token);
}

bool sha256_hex(const std::string &digest) {
  return digest.size() == 64 && std::all_of(digest.begin(), digest.end(), [](char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
  });
}

bool private_file(const struct stat &entry, bool allow_read_only_mode = false) {
  const auto mode = entry.st_mode & 07777;
  return S_ISREG(entry.st_mode) && entry.st_uid == ::geteuid() &&
         entry.st_nlink == 1 && (mode == 0600 || (allow_read_only_mode && mode == 0400));
}

bool artifact_file(const struct stat &entry) {
  return S_ISREG(entry.st_mode) && entry.st_nlink == 1;
}

bool lock_stage_file(int descriptor, bool read_only) {
  int locked;
  const int operation = (read_only ? LOCK_SH : LOCK_EX) | LOCK_NB;
  do { locked = ::flock(descriptor, operation); } while (locked < 0 && errno == EINTR);
  return locked == 0;
}

bool private_directory(int descriptor) {
  struct stat entry {};
  return ::fstat(descriptor, &entry) == 0 && S_ISDIR(entry.st_mode) &&
         entry.st_uid == ::geteuid() && (entry.st_mode & 0077) == 0;
}

bool owned_readable_file(const struct stat &entry) {
  constexpr mode_t unsafe_modes = S_ISUID | S_ISGID | S_ISVTX | S_IXUSR | S_IWGRP | S_IXGRP | S_IWOTH | S_IXOTH;
  return S_ISREG(entry.st_mode) && entry.st_uid == ::geteuid() &&
         entry.st_nlink == 1 && (entry.st_mode & unsafe_modes) == 0;
}

bool owned_directory(int descriptor) {
  struct stat entry {};
  return ::fstat(descriptor, &entry) == 0 && S_ISDIR(entry.st_mode) &&
         entry.st_uid == ::geteuid() && (entry.st_mode & 0022) == 0;
}

WorkspaceFd owned_parent(int root, const workspace::PathComponents &path, bool create = false,
                         std::size_t *existing_depth = nullptr) {
  WorkspaceFd parent(::fcntl(root, F_DUPFD_CLOEXEC, 0));
  if (!parent || !owned_directory(parent.get())) return {};
  if (existing_depth) *existing_depth = 0;
  for (auto component = path.begin(); component != path.end() - 1; ++component) {
    constexpr int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
    const auto *name = component->c_str();
    WorkspaceFd child(::openat(parent.get(), name, flags));
    if (!child && existing_depth && errno == ENOENT) return parent;
    if (!child && create && errno == ENOENT) {
      const auto result = ::mkdirat(parent.get(), name, 0700);
      if ((result != 0 && errno != EEXIST) || (result == 0 && !workspace::sync_fd(parent.get()))) return {};
      child = WorkspaceFd(::openat(parent.get(), name, flags));
    }
    if (!child || !owned_directory(child.get())) return {};
    parent = std::move(child);
    if (existing_depth) ++*existing_depth;
  }
  return parent;
}

bool same_directory(int left, int right) {
  struct stat expected {}, opened {};
  return ::fstat(left, &expected) == 0 && ::fstat(right, &opened) == 0 && workspace::same_inode(expected, opened);
}

bool same_time(const timespec &left, const timespec &right) {
  return left.tv_sec == right.tv_sec && left.tv_nsec == right.tv_nsec;
}

std::string relative_link_target(const workspace::PathComponents &link,
                                 const workspace::PathComponents &target) {
  if (link == target) return {};
  const auto link_parent = link.end() - 1;
  const auto [from, to] = std::mismatch(link.begin(), link_parent, target.begin(), target.end());
  std::string expected;
  for (auto item = from; item != link_parent; ++item) expected += "../";
  for (auto item = to; item != target.end(); ++item) {
    if (item != to) expected += '/';
    expected += item->native();
  }
  return expected;
}

struct CheckedLink {
  workspace::PathComponents path;
  WorkspaceFd descriptor;
  struct stat stamp {};

  bool stable(int root) const {
    auto parent = owned_parent(root, path);
    struct stat current {};
    return parent && ::fstat(descriptor.get(), &current) == 0 &&
           same_time(stamp.st_ctim, current.st_ctim) &&
           workspace::names_inode(parent.get(), path.back().c_str(), stamp);
  }
};

std::optional<CheckedLink> pin_link(int root, const std::string &relative,
                                    const workspace::PathComponents &target) {
  auto link = workspace::path_components(relative);
  if (!link || *link == target) return std::nullopt;
  auto parent = owned_parent(root, *link);
  if (!parent) return std::nullopt;
  WorkspaceFd descriptor(::openat(parent.get(), link->back().c_str(), O_PATH | O_NOFOLLOW | O_CLOEXEC));
  struct stat stamp {};
  if (!descriptor || ::fstat(descriptor.get(), &stamp) != 0 || !S_ISLNK(stamp.st_mode) ||
      stamp.st_uid != ::geteuid() || stamp.st_nlink != 1) return std::nullopt;

  const auto expected = relative_link_target(*link, target);
  if (expected.empty()) return std::nullopt;
  std::vector<char> buffer(expected.size() + 1);
  const auto size = ::readlinkat(descriptor.get(), "", buffer.data(), buffer.size());
  if (size != static_cast<ssize_t>(expected.size()) ||
      !std::equal(expected.begin(), expected.end(), buffer.begin())) return std::nullopt;
  return CheckedLink{std::move(*link), std::move(descriptor), stamp};
}

bool read_file_window(int fd, std::int64_t offset, std::vector<char> &bytes) {
  std::size_t seen = 0;
  while (seen < bytes.size()) {
    const auto position = offset + static_cast<std::int64_t>(seen);
    const auto count = ::pread(fd, bytes.data() + seen, bytes.size() - seen, static_cast<off_t>(position));
    if (count < 0 && errno == EINTR) continue;
    if (count <= 0) return false;
    seen += static_cast<std::size_t>(count);
  }
  return true;
}

RootedStageResult success(std::int64_t value = 1) { return {true, value, {}}; }
constexpr const char *stale_token = "stale or foreign staged file token";
constexpr const char *changed = "staged file or directory changed";
constexpr const char *read_only_token = "file token is open for read-only verification";
#endif
} // namespace

struct RootedFileStageRegistry::Stage {
#if defined(__linux__)
  std::string root;
  std::string identity;
  workspace::PathComponents relative;
  std::filesystem::path destination;
  std::int64_t expected_bytes = 0;
  std::string expected_sha256;
  WorkspaceFd parent;
  WorkspaceFd file;
  struct stat stamp {};
  std::int64_t verified = 0;
  nil::detail::sha256 hash;
  bool dirty = false;
  bool read_only = false;
  bool artifact_check = false;
  bool measured_reader = false;
  bool measured_digest = false;
  bool removable = false;
  bool shared = false;
  bool anonymous = false;
  bool streaming = false;
  bool sealed = false;
  std::size_t parent_depth = 0;
  std::optional<CheckedLink> link;

  bool parent_reached(int root_fd) const {
    if (!shared) {
      return (artifact_check || private_directory(parent.get())) &&
             workspace::directory_still_reached(root_fd, relative, relative.size() - 1, parent.get());
    }
    auto current = streaming && parent_depth < relative.size() - 1
        ? owned_parent(root_fd, workspace::PathComponents(relative.begin(), relative.begin() + parent_depth + 1))
        : owned_parent(root_fd, relative);
    return current && same_directory(parent.get(), current.get()) && (!link || link->stable(root_fd));
  }

  bool named_entry(struct stat &entry) const {
    const char *reason = nullptr;
    auto current_root = workspace::open_verified_root(root, identity, reason);
    if (!current_root || !parent_reached(current_root.get()) || ::fstat(file.get(), &entry) != 0 ||
        !workspace::same_inode(stamp, entry)) return false;
    if (anonymous)
      return S_ISREG(entry.st_mode) && entry.st_uid == ::geteuid() && entry.st_nlink == 0 &&
             (entry.st_mode & 07777) == 0600;
    const bool allowed = artifact_check ? artifact_file(entry) :
        (shared ? owned_readable_file(entry) : private_file(entry, measured_reader));
    return allowed &&
           workspace::names_inode(parent.get(), relative.back().c_str(), entry);
  }

  bool stable() const {
    struct stat entry {};
    return named_entry(entry) && entry.st_size == stamp.st_size &&
           same_time(entry.st_mtim, stamp.st_mtim) && same_time(entry.st_ctim, stamp.st_ctim);
  }

  bool record_write(std::int64_t size) {
    struct stat entry {};
    if (!named_entry(entry) || entry.st_size != size) return false;
    stamp = entry;
    dirty = true;
    return true;
  }

  RootedStageResult check_full_contents() const {
    if (measured_reader) return failure("a private file reader does not verify a preexisting digest");
    if (!stable()) return failure(changed);
    if (streaming) return sealed ? success() : failure("the staged stream is not sealed");
    if (stamp.st_size != expected_bytes || verified != expected_bytes)
      return failure(read_only ? "published file check is incomplete" : "staged file has not reached its verified expected size");
    if (measured_digest) return success();
    auto digest = hash;
    if (digest.finish() != expected_sha256)
      return failure(read_only ? "published file checksum does not match" : "staged file checksum does not match");
    return success();
  }

  RootedStageResult link_anonymous() {
    if (!sealed && !workspace::sync_fd(file.get())) return failure("cannot synchronize the anonymous staged file");
    if (!stable()) return failure(changed);
    WorkspaceFd late_parent;
    if (streaming && parent_depth < relative.size() - 1) {
      const char *reason = nullptr;
      auto current_root = workspace::open_verified_root(root, identity, reason);
      if (!current_root || !parent_reached(current_root.get())) return failure(changed);
      late_parent = owned_parent(current_root.get(), relative, true);
      if (!late_parent) return failure("cannot create the staged stream destination directory");
      auto current_parent = owned_parent(current_root.get(), relative);
      if (!current_parent || !same_directory(late_parent.get(), current_parent.get()) || !stable())
        return failure(changed);
    }
    const int destination_fd = late_parent ? late_parent.get() : parent.get();
    const std::string descriptor = "/proc/self/fd/" + std::to_string(file.get());
    if (::linkat(AT_FDCWD, descriptor.c_str(), destination_fd, relative.back().c_str(), AT_SYMLINK_FOLLOW) != 0) {
      if (errno == EEXIST || errno == ENOTEMPTY) return failure("staged file destination already exists");
      return failure("cannot publish anonymous staged file without replacing an entry");
    }
    if (late_parent) {
      parent = std::move(late_parent);
      parent_depth = relative.size() - 1;
    }
    anonymous = false;
    read_only = true;
    struct stat published {};
    if (::fstat(file.get(), &published) != 0 || !workspace::same_inode(stamp, published) ||
        published.st_size != stamp.st_size || !same_time(stamp.st_mtim, published.st_mtim))
      return failure("staged file publication durability uncertain");
    stamp = published;
    if (!stable() || !workspace::sync_fd(parent.get())) return failure("staged file publication durability uncertain");
    return success();
  }
#endif
};

RootedFileStageRegistry::RootedFileStageRegistry() = default;
RootedFileStageRegistry::~RootedFileStageRegistry() = default;
bool RootedFileStageRegistry::empty() const noexcept { return stages_.empty(); }
void RootedFileStageRegistry::clear() noexcept { stages_.clear(); }

RootedStageResult RootedFileStageRegistry::open(const std::string &root, const std::string &identity,
    const std::string &partial, const std::string &destination,
    std::int64_t expected_bytes, const std::string &expected_sha256) {
  return open_entry(root, identity, partial, destination, expected_bytes, expected_sha256, false);
}

RootedStageResult RootedFileStageRegistry::open_check(const std::string &root, const std::string &identity,
    const std::string &relative, std::int64_t expected_bytes, const std::string &expected_sha256) {
  return open_entry(root, identity, relative, {}, expected_bytes, expected_sha256, true);
}

RootedStageResult RootedFileStageRegistry::open_owned_digest(const std::string &root, const std::string &identity,
    const std::string &relative, std::int64_t maximum_bytes) {
  if (identity.empty()) return failure("expected a verified root identity");
  return open_entry(root, identity, relative, {}, maximum_bytes, {}, true, nullptr, true, true);
}

RootedStageResult RootedFileStageRegistry::open_reader(const std::string &root, const std::string &identity,
    const std::string &relative, std::int64_t maximum_bytes) {
  return open_entry(root, identity, relative, {}, maximum_bytes, {}, true, nullptr, true);
}

RootedStageResult RootedFileStageRegistry::open_removal(const std::string &root, const std::string &identity,
    const std::string &relative, std::int64_t maximum_bytes) {
  if (identity.empty()) return failure("expected a verified root identity");
  auto opened = open_reader(root, identity, relative, maximum_bytes);
#if defined(__linux__)
  if (opened.ok) stages_.at(opened.value)->removable = true;
#endif
  return opened;
}

RootedStageResult RootedFileStageRegistry::unlink_file(std::int64_t token) {
#if defined(__linux__)
  const auto found = stages_.find(token);
  if (found == stages_.end()) return failure(stale_token);
  if (!found->second->removable) return failure("file token was not opened for removal");
  auto stage = std::move(found->second);
  stages_.erase(found);
  if (!stage->stable()) return failure(changed);
  const char *reason = nullptr;
  auto root = workspace::open_verified_root(stage->root, stage->identity, reason);
  if (!root) return failure(reason);
  auto removed = workspace::remove_pinned_file(root.get(), stage->relative, stage->parent.get(), stage->stamp);
  if (!removed.ok) return {false, 0, std::move(removed.error)};
  return success();
#else
  (void)token;
  return failure("rooted staged files are unavailable on this platform");
#endif
}

RootedStageResult RootedFileStageRegistry::open_linked_check(const std::string &root, const std::string &identity,
    const std::string &link, const std::string &relative, std::int64_t expected_bytes, const std::string &expected_sha256) {
  if (identity.empty()) return failure("expected a verified root identity");
  return open_entry(root, identity, relative, {}, expected_bytes, expected_sha256, true, &link);
}

RootedStageResult RootedFileStageRegistry::copy_check(std::int64_t source, std::int64_t destination,
    std::int64_t offset, std::int64_t maximum_bytes) {
  auto data = read_check(source, offset, maximum_bytes);
  if (!data.ok) return {false, 0, std::move(data.error)};
  return append(destination, offset, data.bytes.data(), data.bytes.size());
}

#if defined(__linux__)
RootedStageResult RootedFileStageRegistry::open_artifact_check(const std::string &root, const std::string &identity,
    const std::string &relative, std::int64_t expected_bytes, const std::string &expected_sha256) {
  if (stages_.size() >= maximum_stages) return failure("too many open staged files");
  auto path = workspace::path_components(relative);
  if (!path || expected_bytes < 0 || expected_bytes > maximum_stage_bytes ||
      expected_bytes > std::numeric_limits<off_t>::max() || !sha256_hex(expected_sha256))
    return failure("invalid published artifact path, size, or checksum");
  const char *reason = nullptr;
  auto directory = workspace::open_verified_root(root, identity, reason);
  if (!directory) return failure(reason);
  auto parent = workspace::walk_directory(directory.get(), *path, path->size() - 1);
  if (!parent) return failure("cannot open the rooted artifact directory");

  auto stage = std::make_unique<Stage>();
  stage->file = workspace::open_regular_file(parent.get(), path->back(), O_RDONLY, stage->stamp);
  if (!stage->file) return failure("cannot open a regular rooted artifact for reading");
  if (!lock_stage_file(stage->file.get(), true)) return failure("published artifact is already in use or cannot be locked");
  if (::fstat(stage->file.get(), &stage->stamp) != 0 || !artifact_file(stage->stamp))
    return failure("published artifact is not a singly linked regular file");
  if (stage->stamp.st_size != expected_bytes) return failure("published file size does not match");
  stage->root = root;
  stage->identity = identity;
  stage->relative = std::move(*path);
  stage->parent = std::move(parent);
  stage->expected_bytes = expected_bytes;
  stage->expected_sha256 = expected_sha256;
  stage->read_only = true;
  stage->artifact_check = true;
  if (!stage->stable()) return failure(changed);
  const auto token = stage_token();
  if (!token) return failure("staged file tokens exhausted");
  stages_.emplace(token, std::move(stage));
  return success(token);
}

RootedStageResult RootedFileStageRegistry::open_anonymous(const std::string &root, const std::string &identity,
    const std::string &relative, std::int64_t expected_bytes, const std::string &expected_sha256) {
  return open_unnamed(root, identity, relative, expected_bytes, expected_sha256, false);
}

RootedStageResult RootedFileStageRegistry::open_stream(const std::string &root, const std::string &identity,
    const std::string &relative, std::int64_t maximum_bytes) {
  return open_unnamed(root, identity, relative, maximum_bytes, {}, true);
}

RootedStageResult RootedFileStageRegistry::open_unnamed(const std::string &root, const std::string &identity,
    const std::string &relative, std::int64_t byte_limit, const std::string &expected_sha256, bool streaming) {
  if (stages_.size() >= maximum_stages) return failure("too many open staged files");
  auto path = workspace::path_components(relative);
  if (!path || identity.empty() || byte_limit < 0 || byte_limit > maximum_stage_bytes ||
      byte_limit > std::numeric_limits<off_t>::max() || (!streaming && !sha256_hex(expected_sha256)))
    return failure(streaming ? "invalid staged stream path, identity, or byte limit" :
                               "invalid anonymous staged file path, identity, size, or checksum");
  const char *reason = nullptr;
  auto directory = workspace::open_verified_root(root, identity, reason);
  if (!directory) return failure(reason);
  std::size_t parent_depth = 0;
  auto parent = streaming ? owned_parent(directory.get(), *path, false, &parent_depth)
                          : owned_parent(directory.get(), *path, true);
  if (!parent) return failure("an anonymous staged file requires an owner-controlled directory tree");

  WorkspaceFd file(::openat(parent.get(), ".", O_TMPFILE | O_RDWR | O_CLOEXEC, 0600));
  if (!file) {
    if (streaming && (errno == EOPNOTSUPP || errno == EINVAL || errno == EISDIR || errno == ENOSYS))
      return failure("this filesystem does not support unnamed file stages (O_TMPFILE)");
    return failure("cannot create an unnamed staged file on this filesystem");
  }
  if (::fchmod(file.get(), 0600) != 0) return failure("cannot set anonymous staged file permissions");
  auto stage = std::make_unique<Stage>();
  stage->root = root;
  stage->identity = identity;
  stage->relative = std::move(*path);
  stage->expected_bytes = byte_limit;
  stage->expected_sha256 = expected_sha256;
  stage->parent = std::move(parent);
  stage->file = std::move(file);
  stage->shared = true;
  stage->anonymous = true;
  stage->streaming = streaming;
  stage->parent_depth = parent_depth;
  if (::fstat(stage->file.get(), &stage->stamp) != 0 || !stage->stable()) return failure(changed);
  const auto token = stage_token();
  if (!token) return failure("staged file tokens exhausted");
  stages_.emplace(token, std::move(stage));
  return success(token);
}

RootedStreamSeal RootedFileStageRegistry::seal_stream(std::int64_t token) {
  const auto reject = [](const char *reason) { return RootedStreamSeal{false, 0, {}, reason}; };
  const auto found = stages_.find(token);
  if (found == stages_.end()) return reject(stale_token);
  auto &stage = *found->second;
  if (!stage.streaming || !stage.anonymous) return reject("file token is not an unnamed staged stream");
  if (!stage.stable() || stage.stamp.st_size != stage.verified || stage.verified > stage.expected_bytes)
    return reject(changed);
  if (!stage.sealed) {
    if (!workspace::sync_fd(stage.file.get())) return reject("cannot synchronize the staged stream");
    if (!stage.stable()) return reject(changed);
    auto digest = stage.hash;
    stage.expected_sha256 = digest.finish();
    stage.sealed = true;
  }
  return {true, stage.verified, stage.expected_sha256, {}};
}

RootedStageResult RootedFileStageRegistry::open_entry(const std::string &root, const std::string &identity,
    const std::string &relative, const std::string &destination,
    std::int64_t expected_bytes, const std::string &expected_sha256, bool read_only,
    const std::string *source_link, bool measure_size, bool measure_digest) {
  if (stages_.size() >= maximum_stages) return failure("too many open staged files");
  auto source = workspace::path_components(relative);
  if (!source || expected_bytes < 0 || expected_bytes > maximum_stage_bytes ||
      expected_bytes > std::numeric_limits<off_t>::max() || (!measure_size && !sha256_hex(expected_sha256)))
    return failure("invalid staged file paths, size, or checksum");
  std::filesystem::path final_name;
  if (!read_only) {
    const auto target = workspace::path_components(destination);
    if (!target || source->size() != target->size() || *source == *target ||
        !std::equal(source->begin(), source->end() - 1, target->begin()))
      return failure("invalid staged file paths, size, or checksum");
    final_name = target->back();
  }
  const char *reason = nullptr;
  auto directory = workspace::open_verified_root(root, identity, reason);
  if (!directory) return failure(reason);
  const bool owner_controlled = source_link || measure_digest;
  auto parent = owner_controlled ? owned_parent(directory.get(), *source) :
                                   workspace::walk_directory(directory.get(), *source, source->size() - 1);
  if (!parent || (!owner_controlled && !private_directory(parent.get())))
    return failure(owner_controlled ? "a checked file requires an owner-controlled directory tree" :
                                 "staging requires an existing private parent directory");

  auto stage = std::make_unique<Stage>();
  if (source_link && !source_link->empty()) {
    stage->link = pin_link(directory.get(), *source_link, *source);
    if (!stage->link) return failure("the selected symbolic link does not name the expected rooted file");
  }
  stage->root = root;
  stage->identity = identity;
  stage->relative = std::move(*source);
  stage->destination = std::move(final_name);
  stage->expected_bytes = expected_bytes;
  stage->expected_sha256 = expected_sha256;
  stage->parent = std::move(parent);
  stage->read_only = read_only;
  stage->measured_reader = measure_size && !measure_digest;
  stage->measured_digest = measure_digest;
  stage->shared = owner_controlled;
  const auto token = stage_token();
  if (!token) return failure("staged file tokens exhausted");
  const auto &name = stage->relative.back();
  const int parent_fd = stage->parent.get();
  if (!read_only) {
    stage->file = WorkspaceFd(::openat(parent_fd, name.c_str(),
                              O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600));
  }
  const bool created = !read_only && static_cast<bool>(stage->file);
  const auto reject_creation = [&](const char *why) {
    // Admission may observe that the parent moved after creation. Roll back
    // only our newly created inode, leaving replacements and resumed files alone.
    if (created) {
      struct stat entry {};
      if (::fstat(stage->file.get(), &entry) == 0 && workspace::names_inode(parent_fd, name.c_str(), entry))
        ::unlinkat(parent_fd, name.c_str(), 0);
    }
    return failure(why);
  };
  if (created) {
    if (::fchmod(stage->file.get(), 0600) != 0) return reject_creation("cannot set staged file permissions");
  } else if (read_only || errno == EEXIST) {
    stage->file = workspace::open_regular_file(parent_fd, name, read_only ? O_RDONLY | O_NOATIME : O_RDWR, stage->stamp);
  }
  if (!stage->file)
    return failure(stage->shared ? "cannot open an owner-controlled regular file" :
                   read_only ? "cannot open a private regular published file" : "cannot open a private regular staged file");
  if (!lock_stage_file(stage->file.get(), read_only)) return failure("staged file is already in use or cannot be locked");
  if (::fstat(stage->file.get(), &stage->stamp) != 0 ||
      !(stage->shared ? owned_readable_file(stage->stamp) : private_file(stage->stamp, measure_size)) ||
      stage->stamp.st_size < 0)
    return reject_creation(stage->shared ? "the checked file is not owner-controlled" :
                           read_only ? "published file is not private" : "staged file is not private or exceeds the expected size");
  if (read_only && !measure_size && stage->stamp.st_size != expected_bytes)
    return failure("published file size does not match");
  if (stage->stamp.st_size > expected_bytes)
    return reject_creation(measure_digest ? "owned file exceeds the digest byte limit" : measure_size ? "private file exceeds the reader byte limit" :
                           "staged file is not private or exceeds the expected size");
  if (measure_size) stage->expected_bytes = stage->stamp.st_size;
  stage->dirty = created;
  if (!stage->stable()) return reject_creation(changed);
  stages_.emplace(token, std::move(stage));
  return success(token);
}

RootedStageResult RootedFileStageRegistry::size(std::int64_t token) {
  const auto found = stages_.find(token);
  if (found == stages_.end()) return failure(stale_token);
  const auto &stage = *found->second;
  if (!stage.stable()) return failure(changed);
  return success(stage.stamp.st_size);
}

RootedStageResult RootedFileStageRegistry::verify(std::int64_t token, std::int64_t maximum_bytes) {
  const auto found = stages_.find(token);
  if (found == stages_.end()) return failure(stale_token);
  if (maximum_bytes < 1 || maximum_bytes > static_cast<std::int64_t>(maximum_rooted_stage_chunk))
    return failure("staged file verification window must be between 1 byte and 1 MiB");
  auto &stage = *found->second;
  if (stage.measured_reader) return failure("a private file reader does not verify a preexisting digest");
  if (!stage.stable()) return failure(changed);
  const auto pending = std::min(maximum_bytes, static_cast<std::int64_t>(stage.stamp.st_size) - stage.verified);
  if (pending == 0) return success(stage.verified);

  std::vector<char> buffer(static_cast<std::size_t>(pending));
  if (!read_file_window(stage.file.get(), stage.verified, buffer)) return failure("cannot read the staged file prefix");
  if (!stage.stable()) return failure(changed);
  stage.hash.update(buffer.data(), buffer.size());
  stage.verified += pending;
  return success(stage.verified);
}

RootedStageWindow RootedFileStageRegistry::read_check(std::int64_t token, std::int64_t offset,
                                                       std::int64_t maximum_bytes) {
  const auto found = stages_.find(token);
  if (found == stages_.end()) return {false, {}, stale_token};
  const auto &stage = *found->second;
  if (!stage.read_only) return {false, {}, "file token is not open for read-only verification"};
  if (!stage.stable()) return {false, {}, changed};
  if (offset < 0 || offset > stage.stamp.st_size || maximum_bytes < 1 ||
      maximum_bytes > static_cast<std::int64_t>(maximum_rooted_stage_chunk))
    return {false, {}, "invalid published file read window"};
  const auto available = static_cast<std::int64_t>(stage.stamp.st_size) - offset;
  std::vector<char> bytes(static_cast<std::size_t>(std::min(available, maximum_bytes)));
  if (!read_file_window(stage.file.get(), offset, bytes)) return {false, {}, "cannot read the published file window"};
  if (!stage.stable()) return {false, {}, changed};
  return {true, std::move(bytes), {}};
}

RootedStageResult RootedFileStageRegistry::append(std::int64_t token, std::int64_t offset,
    const char *bytes, std::size_t count) {
  const auto found = stages_.find(token);
  if (found == stages_.end()) return failure(stale_token);
  if (count > maximum_rooted_stage_chunk || (count != 0 && bytes == nullptr))
    return failure("staged file append exceeds the 1 MiB chunk limit");
  auto &stage = *found->second;
  if (stage.read_only) return failure(read_only_token);
  if (stage.sealed) return failure("the staged stream is sealed");
  if (!stage.stable()) return failure(changed);
  if (offset < 0 || offset != stage.stamp.st_size || offset != stage.verified)
    return failure("staged file offset must match the verified prefix");
  if (offset > stage.expected_bytes || count > static_cast<std::uint64_t>(stage.expected_bytes - offset))
    return failure(stage.streaming ? "staged stream append exceeds its byte limit" : "staged file append exceeds the expected size");

  std::size_t written = 0;
  while (written < count) {
    const auto position = offset + static_cast<std::int64_t>(written);
    const auto sent = ::pwrite(stage.file.get(), bytes + written, count - written, static_cast<off_t>(position));
    if (sent < 0 && errno == EINTR) continue;
    if (sent <= 0) break;
    written += static_cast<std::size_t>(sent);
  }
  if (written != 0) {
    const auto size = offset + static_cast<std::int64_t>(written);
    if (!stage.record_write(size)) return failure(changed);
    stage.hash.update(bytes, written);
    stage.verified = size;
  }
  if (written != count) return failure("staged file write failed");
  return success(stage.verified);
}

RootedStageResult RootedFileStageRegistry::reset(std::int64_t token) {
  const auto found = stages_.find(token);
  if (found == stages_.end()) return failure(stale_token);
  auto &stage = *found->second;
  if (stage.read_only) return failure(read_only_token);
  if (stage.streaming) return failure("cannot reset a staged stream");
  if (!stage.stable()) return failure(changed);
  int result;
  do { result = ::ftruncate(stage.file.get(), 0); } while (result < 0 && errno == EINTR);
  if (result != 0) return failure("cannot reset the staged file");
  if (!stage.record_write(0)) return failure(changed);
  stage.verified = 0;
  stage.hash = nil::detail::sha256{};
  return success();
}

RootedStageResult RootedFileStageRegistry::publish(std::int64_t token) {
  const auto found = stages_.find(token);
  if (found == stages_.end()) return failure(stale_token);
  auto &stage = *found->second;
  if (stage.read_only) return failure(read_only_token);
  auto verified = stage.check_full_contents();
  if (!verified.ok) return verified;
  if (stage.anonymous) {
    auto linked = stage.link_anonymous();
    if (!stage.anonymous) stages_.erase(found);
    return linked;
  }
  if (!workspace::sync_fd(stage.file.get())) return failure("cannot synchronize the staged file");
  if (!stage.stable()) return failure(changed);
  const int parent = stage.parent.get();
  if (workspace::rename_no_replace(parent, stage.relative.back().c_str(), parent, stage.destination.c_str()) != 0) {
    if (errno == EEXIST || errno == ENOTEMPTY) return failure("staged file destination already exists");
    return failure("cannot publish staged file without replacing an entry");
  }
  const bool durable = workspace::sync_fd(parent);
  stages_.erase(found);
  if (!durable) return failure("staged file publication durability uncertain");
  return success();
}

RootedStageResult RootedFileStageRegistry::publish_link(std::int64_t token, const std::string &relative) {
  const auto found = stages_.find(token);
  if (found == stages_.end()) return failure(stale_token);
  auto &stage = *found->second;
  if (stage.streaming) return failure("cannot publish an alias from a staged stream");
  if (stage.artifact_check) return failure("cannot publish an alias from a published artifact check");
  if (stage.measured_digest) return failure("cannot publish an alias from a measured file");
  if (!stage.read_only && !stage.anonymous)
    return failure("a verified link requires a read-only or unnamed file token");
  auto alias = workspace::path_components(relative);
  if (!alias) return failure("invalid rooted link path");
  const auto target = relative_link_target(*alias, stage.relative);
  if (target.empty()) return failure("invalid rooted link target");
  const auto checked = stage.check_full_contents();
  if (!checked.ok) return checked;
  const char *reason = nullptr;
  auto root = workspace::open_verified_root(stage.root, stage.identity, reason);
  if (!root) return failure(reason);
  auto parent = owned_parent(root.get(), *alias, true);
  if (!parent) return failure("a verified link requires an owner-controlled directory tree");
  struct stat previous {};
  const auto *name = alias->back().c_str();
  if (::fstatat(parent.get(), name, &previous, AT_SYMLINK_NOFOLLOW) == 0) {
    if (!pin_link(root.get(), relative, stage.relative)) return failure("rooted link destination already exists");
  } else if (errno != ENOENT) {
    return failure("cannot inspect the rooted link destination");
  }
  if (stage.anonymous) {
    const auto published = stage.link_anonymous();
    if (!published.ok) return published;
  }
  const auto current_parent = owned_parent(root.get(), *alias);
  if (!stage.stable() || !current_parent || !same_directory(parent.get(), current_parent.get()))
    return failure(changed);
  if (::symlinkat(target.c_str(), parent.get(), name) != 0 &&
      (errno != EEXIST || !pin_link(root.get(), relative, stage.relative)))
    return failure("cannot publish rooted link without replacing an entry");
  const auto recorded = pin_link(root.get(), relative, stage.relative);
  if (!stage.stable() || !recorded || !recorded->stable(root.get()) || !workspace::sync_fd(parent.get()))
    return failure("rooted link publication durability uncertain");
  stages_.erase(found);
  return success();
}

RootedOwnedFileWitness RootedFileStageRegistry::owned_witness(std::int64_t token) const {
  const auto found = stages_.find(token);
  if (found == stages_.end()) return {false, 0, {}, {}, stale_token};
  const auto &stage = *found->second;
  if (!stage.measured_digest) return {false, 0, {}, {}, "file token does not measure an owned file digest"};
  if (!stage.stable()) return {false, 0, {}, {}, changed};
  struct stat parent {};
  if (::fstat(stage.parent.get(), &parent) != 0) return {false, 0, {}, {}, changed};

  std::string generation = "owned-rooted-digest-v1:" + stage.identity + ':';
  for (const auto &part : stage.relative) {
    generation += part.native();
    generation += '\0';
  }
  const auto number = [&](auto value) { generation += std::to_string(value) + ':'; };
  number(parent.st_dev);
  number(parent.st_ino);
  const auto &stamp = stage.stamp;
  number(stamp.st_dev);
  number(stamp.st_ino);
  number(stamp.st_mode);
  number(stamp.st_size);
  number(stamp.st_mtim.tv_sec);
  number(stamp.st_mtim.tv_nsec);
  number(stamp.st_ctim.tv_sec);
  number(stamp.st_ctim.tv_nsec);

  std::string checksum;
  if (stage.verified == stage.expected_bytes) {
    auto digest = stage.hash;
    checksum = digest.finish();
  }
  auto revision = nil::detail::content_digest(generation);
  if (!stage.stable()) return {false, 0, {}, {}, changed};
  return {true, stamp.st_size, std::move(revision), std::move(checksum), {}};
}

RootedStageResult RootedFileStageRegistry::check_witness(std::int64_t token) const {
  const auto found = stages_.find(token);
  if (found == stages_.end()) return failure(stale_token);
  const auto &stage = *found->second;
  if (!stage.read_only) return failure("file token is not open for read-only verification");
  return stage.check_full_contents();
}

RootedStageResult RootedFileStageRegistry::finish_check(std::int64_t token) {
  auto verified = check_witness(token);
  if (verified.ok) stages_.erase(token);
  return verified;
}

RootedStageResult RootedFileStageRegistry::close(std::int64_t token, bool discard) {
  const auto found = stages_.find(token);
  if (found == stages_.end()) return failure(stale_token);
  auto stage = std::move(found->second);
  stages_.erase(found);
  if (stage->anonymous) return success();
  if (stage->read_only && discard) return failure(read_only_token);
  if (discard) {
    struct stat entry {};
    if (!stage->named_entry(entry)) return failure(changed);
    if (::unlinkat(stage->parent.get(), stage->relative.back().c_str(), 0) != 0)
      return failure("cannot discard staged file");
    if (!workspace::sync_fd(stage->parent.get())) return failure("staged file discard durability uncertain");
  } else if (stage->dirty) {
    if (!stage->stable()) return failure(changed);
    if (!workspace::sync_fd(stage->file.get()) || !workspace::sync_fd(stage->parent.get()))
      return failure("cannot synchronize the retained staged file");
  }
  return success();
}
#else
RootedStageResult RootedFileStageRegistry::open_artifact_check(const std::string &, const std::string &,
    const std::string &, std::int64_t, const std::string &) {
  return failure("rooted staged files are unavailable on this platform");
}

RootedStageResult RootedFileStageRegistry::open_anonymous(const std::string &, const std::string &,
    const std::string &, std::int64_t, const std::string &) {
  return failure("rooted staged files are unavailable on this platform");
}
RootedStageResult RootedFileStageRegistry::open_stream(const std::string &, const std::string &,
    const std::string &, std::int64_t) {
  return failure("rooted staged files are unavailable on this platform");
}
RootedStreamSeal RootedFileStageRegistry::seal_stream(std::int64_t) {
  return {false, 0, {}, "rooted staged files are unavailable on this platform"};
}
RootedStageResult RootedFileStageRegistry::open_entry(const std::string &, const std::string &,
    const std::string &, const std::string &, std::int64_t, const std::string &, bool, const std::string *, bool, bool) {
  return failure("rooted staged files are unavailable on this platform");
}

RootedStageResult RootedFileStageRegistry::size(std::int64_t) {
  return failure("rooted staged files are unavailable on this platform");
}
RootedStageResult RootedFileStageRegistry::verify(std::int64_t, std::int64_t) {
  return failure("rooted staged files are unavailable on this platform");
}
RootedStageWindow RootedFileStageRegistry::read_check(std::int64_t, std::int64_t, std::int64_t) {
  return {false, {}, "rooted staged files are unavailable on this platform"};
}
RootedStageResult RootedFileStageRegistry::append(std::int64_t, std::int64_t, const char *, std::size_t) {
  return failure("rooted staged files are unavailable on this platform");
}
RootedStageResult RootedFileStageRegistry::reset(std::int64_t) {
  return failure("rooted staged files are unavailable on this platform");
}
RootedStageResult RootedFileStageRegistry::publish(std::int64_t) {
  return failure("rooted staged files are unavailable on this platform");
}
RootedStageResult RootedFileStageRegistry::publish_link(std::int64_t, const std::string &) {
  return failure("rooted staged files are unavailable on this platform");
}

RootedOwnedFileWitness RootedFileStageRegistry::owned_witness(std::int64_t) const {
  return {false, 0, {}, {}, "rooted staged files are unavailable on this platform"};
}

RootedStageResult RootedFileStageRegistry::check_witness(std::int64_t) const {
  return failure("rooted staged files are unavailable on this platform");
}
RootedStageResult RootedFileStageRegistry::finish_check(std::int64_t token) {
  return check_witness(token);
}
RootedStageResult RootedFileStageRegistry::close(std::int64_t, bool) {
  return failure("rooted staged files are unavailable on this platform");
}
#endif

} // namespace ny::detail

/* Copyright (C) 2026 Execute Software. SPDX-License-Identifier: MIT */
#include "secure_workspace_mutation.hpp"

#if defined(__linux__)
#include <sys/syscall.h>
// Older Linux SDKs can build the rest of the runtime. Never substitute a
// plain openat or rename when the checked operations are unavailable.
#if defined(SYS_openat2) && defined(SYS_renameat2) && defined(SYS_getrandom) && __has_include(<linux/openat2.h>)
#include <linux/openat2.h>
#if defined(RESOLVE_BENEATH) && defined(RESOLVE_NO_SYMLINKS) && defined(RESOLVE_NO_XDEV)
#define NIL_HAS_VERIFIED_REMOVAL 1
#include <array>
#include <cerrno>
#include <dirent.h>
#include <fcntl.h>
#include <memory>
#endif
#endif
#endif

namespace ny::detail {
namespace {
constexpr const char *remove_prefix = "file.remove_verified_rooted_entry: ";

#if defined(NIL_HAS_VERIFIED_REMOVAL)
using workspace::WorkspaceFd;
constexpr std::size_t maximum_entries = 100000;
constexpr std::size_t maximum_depth = 128;
constexpr int entry_flags = O_PATH | O_NOFOLLOW | O_CLOEXEC;
constexpr int directory_flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;

WorkspaceFd open_same_mount(int directory, const char *path, int flags) {
  struct open_how how {};
  how.flags = static_cast<std::uint64_t>(flags);
  how.resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS | RESOLVE_NO_XDEV;
  long fd;
  do {
    fd = ::syscall(SYS_openat2, directory, path, &how, sizeof(how));
  } while (fd < 0 && errno == EINTR);
  return WorkspaceFd(static_cast<int>(fd));
}

const char *lookup_error(int error) {
  switch (error) {
    case EXDEV: return "crossing a mount point is refused";
    case ELOOP: return "a linked path component is refused";
    case ENOSYS:
    case EINVAL: return "mount-safe rooted lookup is unavailable";
    default: return "could not open a rooted path component";
  }
}

bool same_entry(const struct stat &first, const struct stat &second) {
  return workspace::same_inode(first, second) &&
         (first.st_mode & S_IFMT) == (second.st_mode & S_IFMT);
}

bool private_directory_matches(const struct stat &observed, const std::string &identity) {
  const auto actual = std::to_string(static_cast<std::uintmax_t>(observed.st_dev)) + ":" +
      std::to_string(static_cast<std::uintmax_t>(observed.st_ino));
  return S_ISDIR(observed.st_mode) && observed.st_uid == ::geteuid() &&
      (observed.st_mode & 07777) == 0700 && actual == identity;
}

bool lookup_matches(int parent, const std::string &name, const struct stat &expected) {
  struct stat actual {};
  auto held = open_same_mount(parent, name.c_str(), entry_flags);
  return held && ::fstat(held.get(), &actual) == 0 && same_entry(expected, actual);
}

bool rename_without_replacement(int source, const char *name, int destination) {
  return workspace::rename_no_replace(source, name, destination, name) == 0;
}

std::string staging_name() {
  std::array<unsigned char, 16> entropy{};
  std::size_t filled = 0;
  while (filled < entropy.size()) {
    const auto count = ::syscall(SYS_getrandom, entropy.data() + filled, entropy.size() - filled, 0);
    if (count < 0 && errno == EINTR) continue;
    if (count <= 0) return {};
    filled += static_cast<std::size_t>(count);
  }
  constexpr char hex[] = "0123456789abcdef";
  std::string name = ".nil-remove-";
  for (const auto byte : entropy) {
    name += hex[byte >> 4];
    name += hex[byte & 15];
  }
  return name;
}

// Hold both the checked parent and the exclusively created private staging
// directory. Keep the original basename inside the stage for recovery.
class DetachedEntry {
public:
  DetachedEntry(int root, const std::string &path, int parent, const std::string &target)
      : root_(root), path_(path), parent_(parent), target_(target) {}
  ~DetachedEntry() {
    if (reserved_) return;
    if (restore_pending_) restore();
    if (!contains_entry_) clean();
  }

  const char *create() {
    if (::fstat(parent_, &parent_identity_) != 0) return "could not inspect the parent directory";
    for (unsigned attempt = 0; attempt < 8; ++attempt) {
      name_ = staging_name();
      if (name_.empty()) return "could not name the private staging directory";
      if (::mkdirat(parent_, name_.c_str(), 0700) == 0) {
        directory_ = open_same_mount(parent_, name_.c_str(), entry_flags);
        if (!directory_ || ::fstat(directory_.get(), &directory_identity_) != 0 ||
            !S_ISDIR(directory_identity_.st_mode) || directory_identity_.st_uid != ::geteuid() ||
            (directory_identity_.st_mode & 0077))
          return "could not verify the private staging directory";
        verified_ = true;
        if ((directory_identity_.st_mode & 0700) != 0700) return "private staging directory is inaccessible";
        return nullptr;
      }
      if (errno != EEXIST) return "could not create the private staging directory";
    }
    return "could not reserve an unused removal name";
  }

  bool use_reserved(const std::string &name, WorkspaceFd directory, const std::string &identity) {
    reserved_ = true;
    if (::fstat(parent_, &parent_identity_) != 0 || ::fstat(directory.get(), &directory_identity_) != 0 ||
        !private_directory_matches(directory_identity_, identity)) return false;
    name_ = name;
    directory_ = std::move(directory);
    verified_ = still_reached();
    return verified_;
  }

  bool still_reached() const {
    return lookup_matches(root_, path_, parent_identity_) &&
           lookup_matches(parent_, name_, directory_identity_);
  }

  bool detach() {
    if (!still_reached()) {
      errno = ESTALE;
      return false;
    }
    if (!rename_without_replacement(parent_, target_.c_str(), directory_.get())) return false;
    restore_pending_ = contains_entry_ = true;
    return true;
  }

  bool restore() {
    restore_pending_ = false;
    if (!contains_entry_ || !still_reached() ||
        !rename_without_replacement(directory_.get(), target_.c_str(), parent_)) return false;
    contains_entry_ = false;
    return true;
  }

  void erased() { restore_pending_ = contains_entry_ = false; }

  bool clean() {
    if (!verified_) return true;
    if (!still_reached() || ::unlinkat(parent_, name_.c_str(), AT_REMOVEDIR) != 0) return false;
    verified_ = false;
    return true;
  }

  int get() const { return directory_.get(); }
  const std::string &name() const { return name_; }

private:
  const int root_;
  const std::string &path_;
  const int parent_;
  const std::string &target_;
  struct stat parent_identity_ {}, directory_identity_ {};
  std::string name_;
  WorkspaceFd directory_;
  bool reserved_ = false;
  bool verified_ = false;
  bool restore_pending_ = false;
  bool contains_entry_ = false;
};

struct PlannedEntry {
  std::string name;
  struct stat identity {};
  std::vector<PlannedEntry> children;
};

struct CloseDirectory {
  void operator()(DIR *stream) const noexcept { ::closedir(stream); }
};

// Record the descriptor-relative ancestry so a move observed during the
// destructive pass stops further removal through the old open descriptor.
struct ParentLink {
  int parent;
  const PlannedEntry &entry;
  const ParentLink *ancestor;
};

class Removal {
public:
  explicit Removal(const DetachedEntry &stage) : stage_(stage) {}

  bool plan(int parent, PlannedEntry &entry, std::size_t depth) {
    if (depth > maximum_depth) return fail("directory depth exceeds 128");
    if (!remaining_) return fail("entry count exceeds 100000");
    --remaining_;

    auto descriptor = open_same_mount(parent, entry.name.c_str(), entry_flags);
    if (!descriptor) return fail(lookup_error(errno));
    if (::fstat(descriptor.get(), &entry.identity) != 0) return fail("entry could not be inspected");
    if (!S_ISDIR(entry.identity.st_mode)) return true;

    auto directory = open_same_mount(descriptor.get(), ".", directory_flags);
    if (!directory) return fail(lookup_error(errno));
    std::unique_ptr<DIR, CloseDirectory> stream(::fdopendir(directory.get()));
    if (!stream) return fail("directory could not be enumerated");
    const int fd = directory.release();
    for (;;) {
      errno = 0;
      const auto *next = ::readdir(stream.get());
      if (!next) return errno == 0 || fail("directory enumeration failed");
      const std::string name = next->d_name;
      if (name == "." || name == "..") continue;
      PlannedEntry child;
      child.name = name;
      if (!plan(fd, child, depth + 1)) return false;
      entry.children.push_back(std::move(child));
    }
  }

  bool erase(int parent, const PlannedEntry &entry, const ParentLink *ancestor = nullptr) {
    auto descriptor = open_same_mount(parent, entry.name.c_str(), entry_flags);
    struct stat actual {};
    if (!descriptor) return fail(lookup_error(errno));
    if (::fstat(descriptor.get(), &actual) != 0 || !same_entry(entry.identity, actual))
      return fail("an entry changed after it was checked");

    const bool directory = S_ISDIR(entry.identity.st_mode);
    if (directory) {
      const ParentLink link{parent, entry, ancestor};
      for (const auto &child : entry.children)
        if (!erase(descriptor.get(), child, &link)) return false;
    }

    if (!stage_.still_reached()) return fail("the private staging directory moved");
    for (auto *link = ancestor; link; link = link->ancestor)
      if (!lookup_matches(link->parent, link->entry.name, link->entry.identity))
        return fail("a directory moved while it was being removed");
    if (!lookup_matches(parent, entry.name, entry.identity))
      return fail("an entry changed before it could be removed");
    if (::unlinkat(parent, entry.name.c_str(), directory ? AT_REMOVEDIR : 0) != 0) {
      if (errno == ENOTEMPTY || errno == EEXIST) return fail("a directory changed while it was being removed");
      if (errno == EBUSY) return fail("an entry became a mount point");
      return fail("an entry could not be removed");
    }
    changed = true;
    return true;
  }

  const char *reason = "removal did not complete";
  bool changed = false;

private:
  bool fail(const char *error) {
    reason = error;
    return false;
  }
  const DetachedEntry &stage_;
  std::size_t remaining_ = maximum_entries;
};
#elif defined(__linux__)
constexpr const char *removal_unavailable = "mount-safe rooted removal requires Linux openat2, renameat2, and getrandom support";
#else
constexpr const char *removal_unavailable = "unsupported platform";
#endif
} // namespace

#if defined(NIL_HAS_VERIFIED_REMOVAL)
AtomicFileWrite workspace::remove_pinned_file(int root, const PathComponents &path,
    int parent, const struct stat &expected, const std::function<bool()> &verify_detached) {
  std::filesystem::path relative_parent;
  for (std::size_t index = 0; index + 1 < path.size(); ++index) relative_parent /= path[index];
  const auto parent_path = relative_parent.empty() ? std::string(".") : relative_parent.native();
  const auto name = path.back().native();
  const auto matches = [&](int directory, bool detached) {
    auto pinned = open_same_mount(directory, name.c_str(), entry_flags);
    struct stat current {};
    return pinned && ::fstat(pinned.get(), &current) == 0 && same_entry(expected, current) &&
           S_ISREG(current.st_mode) && current.st_nlink == 1 && current.st_uid == ::geteuid() &&
           current.st_mode == expected.st_mode && current.st_size == expected.st_size &&
           current.st_mtim.tv_sec == expected.st_mtim.tv_sec && current.st_mtim.tv_nsec == expected.st_mtim.tv_nsec &&
           (detached || (current.st_ctim.tv_sec == expected.st_ctim.tv_sec && current.st_ctim.tv_nsec == expected.st_ctim.tv_nsec));
  };

  if (verify_detached) {
    // Reject an unreachable or mounted parent before creating a stage there.
    struct stat directory {};
    if (::fstat(parent, &directory) != 0 || !lookup_matches(root, parent_path, directory))
      return {false, "the checked parent is no longer reachable on the verified mount"};
  }
  DetachedEntry stage(root, parent_path, parent, name);
  if (const auto *error = stage.create()) return {false, error};
  if (!matches(parent, false) || !stage.detach()) return {false, "the private file changed before detachment"};
  // Compare the detached name with the held inode. A rename can update ctime,
  // so use the remaining file attributes after moving it into the private stage.
  if (stage.still_reached() && matches(stage.get(), true) &&
      (!verify_detached || (verify_detached() && stage.still_reached() && matches(stage.get(), true))) &&
      ::unlinkat(stage.get(), name.c_str(), 0) == 0) {
    stage.erased();
    if (stage.clean() && workspace::sync_fd(parent)) return {true, {}};
    return {false, "private file removed, but synchronization or staging cleanup failed"};
  }
  if (stage.restore()) return {false, "the private file changed during removal; remaining entry restored"};
  return {false, "the private file changed during removal; check recovery directory " + stage.name()};
}
#elif defined(__linux__)
AtomicFileWrite workspace::remove_pinned_file(int, const PathComponents &, int, const struct stat &,
    const std::function<bool()> &) {
  return {false, removal_unavailable};
}
#endif

static AtomicFileWrite remove_rooted_entry(const std::string &root,
    const std::string &root_identity, const std::string &relative, const std::string &expected_directory) {
#if defined(NIL_HAS_VERIFIED_REMOVAL)
  const auto rejected = [](const std::string &reason) {
    return AtomicFileWrite{false, remove_prefix + reason};
  };
  const auto components = workspace::path_components(relative);
  if (!components || components->empty()) return rejected("invalid nonempty rooted relative path");
  const char *reason = "could not open root directory";
  auto anchored = workspace::open_verified_root(root, root_identity, reason);
  if (!anchored) return rejected(reason);

  const auto parent_path = components->size() == 1 ? std::string(".") :
      relative.substr(0, relative.rfind('/'));
  auto parent = open_same_mount(anchored.get(), parent_path.c_str(), directory_flags);
  if (!parent) return errno == ENOENT && expected_directory.empty() ? AtomicFileWrite{true, {}} : rejected(lookup_error(errno));

  PlannedEntry entry;
  entry.name = components->back().native();
  auto original = open_same_mount(parent.get(), entry.name.c_str(), entry_flags);
  if (!original) return errno == ENOENT && expected_directory.empty() ? AtomicFileWrite{true, {}} : rejected(lookup_error(errno));
  struct stat expected {};
  if (::fstat(original.get(), &expected) != 0) return rejected("could not inspect target");
  if (S_ISLNK(expected.st_mode)) return rejected("a linked target is refused");
  if (!expected_directory.empty() && !private_directory_matches(expected, expected_directory))
    return rejected("the exact private target directory is no longer available");

  DetachedEntry stage(anchored.get(), parent_path, parent.get(), entry.name);
  if (const auto *error = stage.create()) return rejected(error);
  if (!stage.detach()) {
    const int error = errno;
    if (error == ENOENT && expected_directory.empty() && stage.clean()) return {true, {}};
    if (error == EXDEV || error == EBUSY) return rejected("target crosses a mount point");
    if (error == ENOSYS || error == EINVAL || error == EOPNOTSUPP)
      return rejected("atomic no-overwrite staging is unavailable");
    return rejected("could not detach the checked target");
  }

  Removal removal(stage);
  reason = "target changed during detachment";
  if (stage.still_reached() && lookup_matches(stage.get(), entry.name, expected)) {
    if (!removal.plan(stage.get(), entry, 0)) reason = removal.reason;
    else if (!same_entry(expected, entry.identity)) reason = "target changed while preparing removal";
    else if (removal.erase(stage.get(), entry)) {
      stage.erased();
      return stage.clean() ? AtomicFileWrite{true, {}} :
          rejected("target removed, but the empty staging directory could not be cleared");
    } else reason = removal.reason;
  }

  const std::string prefix = removal.changed ? "partially removed: " : "removal halted: ";
  if (stage.restore()) {
    if (stage.clean()) return rejected(prefix + reason + "; remaining entry restored to its original name");
    return rejected(prefix + reason + "; remaining entry restored, but staging directory cleanup failed");
  }
  return rejected(prefix + reason + "; could not restore the original name; check recovery directory " + stage.name());
#else
  (void)root;
  (void)root_identity;
  (void)relative;
  (void)expected_directory;
  return {false, std::string(remove_prefix) + removal_unavailable};
#endif
}
AtomicFileWrite remove_verified_rooted_entry_utf8(const std::string &root,
    const std::string &root_identity, const std::string &relative) {
  return remove_rooted_entry(root, root_identity, relative, {});
}

AtomicFileWrite remove_owned_rooted_directory_utf8(const std::string &root,
    const std::string &root_identity, const std::string &relative, const std::string &directory_identity) {
  if (directory_identity.empty()) return {false, "file.remove_owned_rooted_directory: missing target identity"};
  return remove_rooted_entry(root, root_identity, relative, directory_identity);
}

AtomicFileWrite remove_owned_rooted_directory_resumable_utf8(const std::string &root,
    const std::string &root_identity, const std::string &child, const std::string &directory_identity,
    const std::string &stage_name, const std::string &stage_identity) {
  const auto reject = [](const std::string &reason) -> AtomicFileWrite {
    return {false, "file.remove_owned_rooted_directory_resumable: " + reason};
  };
#if defined(NIL_HAS_VERIFIED_REMOVAL)
  const auto child_path = workspace::path_components(child);
  const auto stage_path = workspace::path_components(stage_name);
  if (root_identity.empty() || directory_identity.empty() || stage_identity.empty() ||
      !child_path || child_path->size() != 1 || child_path->front().native() != child ||
      !stage_path || stage_path->size() != 1 || stage_path->front().native() != stage_name || child == stage_name)
    return reject("choose distinct direct children and their exact identities");
  const char *reason = nullptr;
  auto root_handle = workspace::open_verified_root(root, root_identity, reason);
  if (!root_handle) return reject(reason);
  const std::string dot = ".";
  auto parent = open_same_mount(root_handle.get(), dot.c_str(), directory_flags);
  if (!parent) return reject(lookup_error(errno));

  auto original = open_same_mount(parent.get(), child.c_str(), entry_flags);
  const bool original_missing = !original && errno == ENOENT;
  auto reserved = open_same_mount(parent.get(), stage_name.c_str(), directory_flags);
  if (!reserved) {
    if (errno == ENOENT && original_missing && workspace::sync_fd(parent.get())) return {true, {}};
    return reject("the reserved staging directory is no longer available");
  }
  DetachedEntry stage(root_handle.get(), dot, parent.get(), child);
  if (!stage.use_reserved(stage_name, std::move(reserved), stage_identity))
    return reject("the exact private staging directory changed");

  auto detached = open_same_mount(stage.get(), child.c_str(), entry_flags);
  struct stat expected {};
  if (detached) {
    if (::fstat(detached.get(), &expected) != 0 || !private_directory_matches(expected, directory_identity))
      return reject("the detached entry is not the owned directory");
  } else {
    if (errno != ENOENT) return reject(lookup_error(errno));
    if (original_missing) {
      if (stage.clean() && workspace::sync_fd(parent.get())) return {true, {}};
      return reject("could not finish removing the empty stage");
    }
    if (!original || ::fstat(original.get(), &expected) != 0 || !private_directory_matches(expected, directory_identity) ||
        !lookup_matches(parent.get(), child, expected) || !stage.detach())
      return reject("could not detach the exact owned directory");
    if (!lookup_matches(stage.get(), child, expected)) {
      stage.restore();
      return reject("the owned directory changed during detachment");
    }
  }

  // Publish the detached name before erasing its contents, so a caller with
  // a durable intent can reopen the same directory after interruption.
  if (!stage.still_reached() || !workspace::sync_fd(stage.get()) || !workspace::sync_fd(parent.get()))
    return reject("could not synchronize the detached directory");
  PlannedEntry entry;
  entry.name = child;
  Removal removal(stage);
  if (!removal.plan(stage.get(), entry, 0)) return reject(removal.reason);
  if (!same_entry(expected, entry.identity)) return reject("the detached directory changed");
  if (!removal.erase(stage.get(), entry)) return reject(removal.reason);
  if (!workspace::sync_fd(stage.get()) || !stage.clean() || !workspace::sync_fd(parent.get()))
    return reject("could not finish removing the empty stage");
  return {true, {}};
#else
  (void)root;
  (void)root_identity;
  (void)child;
  (void)directory_identity;
  (void)stage_name;
  (void)stage_identity;
  return reject(removal_unavailable);
#endif
}
} // namespace ny::detail

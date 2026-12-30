#include "secure_workspace_mutation.hpp"

#if defined(__linux__)
#include "../../common/content_digest.hpp"
#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <linux/fs.h>
#include <string_view>
#include <sys/syscall.h>
#include <sys/sysmacros.h>

namespace ny::detail {
namespace workspace {
int rename_no_replace(int from, const char *source, int to, const char *target) {
#if defined(SYS_renameat2)
  return static_cast<int>(::syscall(SYS_renameat2, from, source, to, target, RENAME_NOREPLACE));
#else
  (void)from; (void)source; (void)to; (void)target;
  errno = ENOTSUP;
  return -1;
#endif
}

bool names_inode(int parent, const char *name, const struct stat &entry) {
  struct stat named {};
  return ::fstatat(parent, name, &named, AT_SYMLINK_NOFOLLOW) == 0 &&
         (entry.st_mode & S_IFMT) == (named.st_mode & S_IFMT) &&
         workspace::same_inode(entry, named);
}
} // namespace workspace

namespace {
using workspace::PathComponents;
using workspace::WorkspaceFd;
using workspace::names_inode;
using workspace::rename_no_replace;

constexpr int directory_flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
constexpr int entry_flags = O_PATH | O_NOFOLLOW | O_CLOEXEC;

std::string directory_identity(const struct stat &entry) {
  return std::to_string(static_cast<std::uintmax_t>(entry.st_dev)) + ":" +
         std::to_string(static_cast<std::uintmax_t>(entry.st_ino));
}

const char *rename_reason(int code) {
  switch (code) {
    case EEXIST:
    case ENOTEMPTY: return "destination already exists";
    case ENOSYS:
    case EOPNOTSUPP: return "host does not support atomic no-clobber rename";
    case EXDEV: return "cannot rename across filesystems";
    default: return "could not publish workspace entry";
  }
}

struct StagedDirectory {
  WorkspaceFd parent;
  std::string name;
  WorkspaceFd directory;
  struct stat stamp {};
  bool temporary = false;

  explicit StagedDirectory(int parent_fd) : parent(::fcntl(parent_fd, F_DUPFD_CLOEXEC, 0)) {}

  ~StagedDirectory() {
    if (temporary && directory && names_inode(parent.get(), name.c_str(), stamp))
      ::unlinkat(parent.get(), name.c_str(), AT_REMOVEDIR);
  }

  const char *prepare(mode_t mode = 0777) {
    if (!parent) return "cannot retain the staging parent directory";
    for (int attempt = 0; attempt < 128; ++attempt) {
      name = workspace::temporary_name();
      if (::mkdirat(parent.get(), name.c_str(), mode) != 0) {
        if (errno == EEXIST) continue;
        return "cannot stage a workspace directory";
      }
      directory = WorkspaceFd(::openat(parent.get(), name.c_str(), entry_flags | O_DIRECTORY));
      if (!directory || ::fstat(directory.get(), &stamp) != 0 || !S_ISDIR(stamp.st_mode) ||
          stamp.st_uid != ::geteuid())
        return "cannot open the staged workspace directory";
      temporary = true;
      return nullptr;
    }
    return "cannot stage a workspace directory";
  }

  int publish(const char *destination) {
    if (!names_inode(parent.get(), name.c_str(), stamp)) return ESTALE;
    if (rename_no_replace(parent.get(), name.c_str(), parent.get(), destination) != 0) return errno;
    temporary = false;
    return 0;
  }
};

struct CreatedParent {
  WorkspaceFd parent;
  WorkspaceFd child;
  struct stat stamp {};
  std::size_t parent_depth;
};

class ParentChanges {
public:
  ParentChanges(int root, const PathComponents &path) : root_(root), path_(path) {
    created_.reserve(path.size() - 1);
  }

  ~ParentChanges() {
    if (published_) return;
    // Roll back only our original, still named, empty directories. The
    // descriptors pin both inodes against reuse, and a directory populated by
    // somebody else is deliberately left in place.
    for (auto it = created_.rbegin(); it != created_.rend(); ++it) {
      const auto *name = path_[it->parent_depth].c_str();
      if (names_inode(it->parent.get(), name, it->stamp) &&
          workspace::directory_still_reached(root_, path_, it->parent_depth, it->parent.get()))
        ::unlinkat(it->parent.get(), name, AT_REMOVEDIR);
    }
  }

  WorkspaceFd open(bool create, const char *&reason) {
    if (!create) {
      auto parent = workspace::walk_directory(root_, path_, path_.size() - 1);
      if (!parent) reason = "cannot open workspace parent directory";
      return parent;
    }

    WorkspaceFd parent(::openat(root_, ".", directory_flags));
    if (!parent) {
      reason = "cannot open workspace parent directory";
      return {};
    }

    for (std::size_t depth = 0; depth + 1 < path_.size(); ++depth) {
      const auto *name = path_[depth].c_str();
      WorkspaceFd child(::openat(parent.get(), name, directory_flags));
      if (child) {
        parent = std::move(child);
        continue;
      }
      if (errno != ENOENT || !workspace::directory_still_reached(root_, path_, depth, parent.get())) {
        reason = "cannot open workspace parent directory";
        return {};
      }

      StagedDirectory staged(parent.get());
      reason = staged.prepare();
      if (reason) return {};
      WorkspaceFd tracked_parent(::fcntl(parent.get(), F_DUPFD_CLOEXEC, 0));
      WorkspaceFd tracked_child(::fcntl(staged.directory.get(), F_DUPFD_CLOEXEC, 0));
      if (!tracked_parent || !tracked_child) {
        reason = "cannot track created workspace directories";
        return {};
      }
      if (!workspace::directory_still_reached(root_, path_, depth, parent.get())) {
        reason = "workspace parent moved during creation";
        return {};
      }
      const int published = staged.publish(name);
      if (published && published != EEXIST) {
        reason = rename_reason(published);
        return {};
      }
      if (!published) {
        created_.push_back({std::move(tracked_parent), std::move(tracked_child), staged.stamp, depth});
        if (!names_inode(parent.get(), name, staged.stamp)) {
          reason = "workspace parent moved during creation";
          return {};
        }
        parent = std::move(staged.directory);
        continue;
      }
      // A cooperative or external operation made the parent first. Use it
      // only if the directory-only, no-follow open succeeds.
      child = WorkspaceFd(::openat(parent.get(), name, directory_flags));
      if (!child) {
        reason = "cannot open workspace parent directory";
        return {};
      }
      parent = std::move(child);
    }
    return parent;
  }

  void mark_published() noexcept { published_ = true; }

private:
  int root_;
  const PathComponents &path_;
  std::vector<CreatedParent> created_;
  bool published_ = false;
};

std::optional<RootedDirectoryEntry> entry_for(const std::filesystem::path &name, const struct stat &status) {
  const bool directory = S_ISDIR(status.st_mode);
  if ((!directory && (!S_ISREG(status.st_mode) || status.st_nlink != 1)) || status.st_size < 0)
    return std::nullopt;
  const auto modified = workspace::modified_milliseconds(status);
  if (!modified) return std::nullopt;
  return RootedDirectoryEntry{name.native(), directory ? "directory" : "file",
      directory ? 0 : static_cast<std::int64_t>(status.st_size), *modified};
}

bool prefix_of(const PathComponents &ancestor, const PathComponents &path) {
  return path.size() >= ancestor.size() && std::equal(ancestor.begin(), ancestor.end(), path.begin());
}

class TreeStaging {
  static constexpr const char *tree_name = "tree";
  int stage_;
  const std::vector<PathComponents> &paths_;
  WorkspaceFd tree_;
  struct stat stamp_ {};
  bool prepared_ = false;
  bool published_ = false;

public:
  TreeStaging(int stage, const std::vector<PathComponents> &paths)
      : stage_(stage), paths_(paths) {}
  TreeStaging(const TreeStaging &) = delete;
  TreeStaging &operator=(const TreeStaging &) = delete;
  ~TreeStaging() {
    if (!prepared_ || published_) return;
    for (const auto &path : paths_) {
      auto directory = workspace::walk_directory(tree_.get(), path, path.size() - 1);
      if (directory) ::unlinkat(directory.get(), path.back().c_str(), 0);
      // Retry a shared parent when processing each of its files. It becomes
      // removable after the last file under it has been removed.
      for (auto depth = path.size() - 1; depth > 0; --depth) {
        auto parent = workspace::walk_directory(tree_.get(), path, depth - 1);
        if (parent) ::unlinkat(parent.get(), path[depth - 1].c_str(), AT_REMOVEDIR);
      }
    }
    if (!tree_ || names_inode(stage_, tree_name, stamp_))
      ::unlinkat(stage_, tree_name, AT_REMOVEDIR);
  }

  bool prepare(mode_t mode = 0777) {
    if (::mkdirat(stage_, tree_name, mode) != 0) return false;
    prepared_ = true;
    tree_ = WorkspaceFd(::openat(stage_, tree_name, directory_flags));
    return tree_ && ::fstat(tree_.get(), &stamp_) == 0;
  }

  int publish(int parent, const char *destination) {
    if (!names_inode(stage_, tree_name, stamp_)) return ESTALE;
    if (rename_no_replace(stage_, tree_name, parent, destination) != 0) return errno;
    published_ = true;
    return 0;
  }

  std::string identity() const {
    return directory_identity(stamp_);
  }

  bool write_file(const PathComponents &path, std::string_view bytes, bool durable = false,
                  WorkspaceFd *published = nullptr) const {
    auto directory = workspace::walk_directory(tree_.get(), path, 0);
    if (!directory) return false;
    std::vector<WorkspaceFd> ancestors;
    if (durable) ancestors.reserve(path.size() - 1);
    for (std::size_t depth = 0; depth + 1 < path.size(); ++depth) {
      if (::mkdirat(directory.get(), path[depth].c_str(), published ? 0700 : 0777) != 0 && errno != EEXIST) return false;
      WorkspaceFd child(::openat(directory.get(), path[depth].c_str(), directory_flags));
      if (!child) return false;
      if (durable) ancestors.push_back(std::move(directory));
      directory = std::move(child);
    }
    WorkspaceFd file(::openat(directory.get(), path.back().c_str(),
        (published ? O_RDWR : O_WRONLY) | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, durable ? 0600 : 0666));
    if (!file) return false;
    for (std::size_t offset = 0; offset < bytes.size();) {
      const auto written = ::write(file.get(), bytes.data() + offset, bytes.size() - offset);
      if (written < 0 && errno == EINTR) continue;
      if (written <= 0) return false;
      offset += static_cast<std::size_t>(written);
    }
    if (durable && (::fchmod(file.get(), 0600) != 0 || !workspace::sync_fd(file.get()))) return false;
    if (!published && ::close(file.release()) != 0) return false;
    if (durable) {
      if (!workspace::sync_fd(directory.get())) return false;
      for (auto ancestor = ancestors.rbegin(); ancestor != ancestors.rend(); ++ancestor)
        if (!workspace::sync_fd(ancestor->get())) return false;
    }
    if (published) *published = std::move(file);
    return true;
  }
};

struct MissingDestination {
  WorkspaceFd parent;
  std::size_t depth;
  std::string revision;
};

std::optional<MissingDestination> find_missing_destination(int root, const PathComponents &path,
    const std::string &identity, const std::string &relative, bool owned = false) {
  auto parent = workspace::walk_directory(root, path, 0);
  for (std::size_t depth = 0; parent && depth < path.size(); ++depth) {
    if (owned && !workspace::securely_owned_directory(parent.get())) return std::nullopt;
    const auto *name = path[depth].c_str();
    struct stat entry {};
    if (::fstatat(parent.get(), name, &entry, AT_SYMLINK_NOFOLLOW) != 0) {
      struct stat stamp {};
      if (errno != ENOENT || ::fstat(parent.get(), &stamp) != 0 ||
          !workspace::directory_still_reached(root, path, depth, parent.get())) return std::nullopt;
      auto revision = nil::detail::content_digest("missing:" + identity + ":" + directory_identity(stamp) +
          ":" + std::to_string(depth) + ":" + relative);
      return MissingDestination{std::move(parent), depth, std::move(revision)};
    }
    if (!S_ISDIR(entry.st_mode) || depth + 1 == path.size()) return std::nullopt;
    WorkspaceFd child(::openat(parent.get(), name, directory_flags));
    struct stat opened {};
    if (!child || ::fstat(child.get(), &opened) != 0 || !workspace::same_inode(entry, opened))
      return std::nullopt;
    parent = std::move(child);
  }
  return std::nullopt;
}
} // namespace

workspace::NewDirectoryTree workspace::create_verified_rooted_tree(
    const std::string &root, const std::string &identity,
    const std::string &destination,
    const std::vector<std::pair<std::string, std::string>> &files,
    const std::function<void()> &before_publish) {
  const auto rejected = [](std::string reason) {
    return NewDirectoryTree{{}, "workspace tree: " + std::move(reason)};
  };
  const auto name = path_components(destination);
  if (!name || name->size() != 1 || identity.empty()) return rejected("expected a child directory and a verified root");
  std::vector<PathComponents> paths;
  paths.reserve(files.size());
  for (const auto &file : files) {
    auto path = path_components(file.first);
    if (!path) return rejected("file paths must stay inside the new directory");
    paths.push_back(std::move(*path));
  }

  const char *reason = nullptr;
  auto parent = open_verified_root(root, identity, reason);
  if (!parent) return rejected(reason);
  StagedDirectory staging(parent.get());
  if (const char *failure = staging.prepare(0700)) return rejected(failure);
  TreeStaging tree(staging.directory.get(), paths);
  if (!tree.prepare()) return rejected("cannot stage a new directory");

  for (std::size_t index = 0; index < files.size(); ++index)
    if (!tree.write_file(paths[index], files[index].second)) return rejected("cannot write " + files[index].first);
  const auto result_identity = tree.identity();
  auto current = open_verified_root(root, identity, reason);
  if (!current) return rejected(reason);
  before_publish();
  if (const int published = tree.publish(current.get(), destination.c_str()))
    return rejected(rename_reason(published));
  return {result_identity, {}};
}

RootedDirectory create_verified_rooted_tree_utf8(const std::string &root,
    const std::string &identity, const std::string &destination,
    const std::vector<std::pair<std::string, std::string>> &files) {
  auto admitted = inspect_rooted_directory_utf8(root);
  if (!admitted.ok) return admitted;
  if (admitted.identity != identity)
    return {false, {}, {}, "workspace tree: root identity changed"};

  // Resolve the physical parent before publication. The native helper reopens
  // it against the supplied identity and returns the staged inode's identity.
  auto path = admitted.path;
  if (path != "/") path += '/';
  path += destination;
  if (path.size() >= maximum_workspace_tree_path_bytes)
    return {false, {}, {}, "workspace tree: destination path is too long"};

  auto published = workspace::create_verified_rooted_tree(
      admitted.path, identity, destination, files, [] {});
  if (!published.error.empty()) return {false, {}, {}, std::move(published.error)};
  return {true, std::move(path), std::move(published.identity), {}};
}

RootedDirectory create_verified_rooted_private_directory_utf8(const std::string &root,
    const std::string &identity, const std::string &child) {
  const auto rejected = [](const char *reason) {
    return RootedDirectory{false, {}, {},
                           std::string("file.create_verified_rooted_private_directory: ") + reason};
  };
  const auto name = workspace::path_components(child);
  if (!name || name->size() != 1 || identity.empty())
    return rejected("expected a child directory and a verified root");

  const auto admitted = inspect_rooted_directory_utf8(root);
  if (!admitted.ok) return admitted;
  if (admitted.identity != identity) return rejected("root identity changed");

  auto path = admitted.path;
  if (path != "/") path += '/';
  path += child;
  if (path.size() >= maximum_workspace_tree_path_bytes)
    return rejected("destination path is too long");

  const char *reason = nullptr;
  auto parent = workspace::open_verified_root(admitted.path, identity, reason);
  if (!parent) return rejected(reason);
  StagedDirectory staged(parent.get());
  if (const char *failure = staged.prepare(0700)) return rejected(failure);
  if ((staged.stamp.st_mode & 07777) != 0700) return rejected("cannot create a mode 0700 directory");
  const WorkspaceFd durable_directory(::openat(staged.directory.get(), ".", directory_flags));
  if (!durable_directory || !workspace::sync_fd(durable_directory.get()))
    return rejected("cannot synchronize the staged directory");

  if (!workspace::open_verified_root(admitted.path, identity, reason))
    return rejected(reason);
  if (const int published = staged.publish(child.c_str()))
    return rejected(rename_reason(published));
  if (!workspace::sync_fd(parent.get())) return rejected("publication durability uncertain");
  const auto current = workspace::open_verified_root(admitted.path, identity, reason);
  if (!current || !names_inode(current.get(), child.c_str(), staged.stamp))
    return rejected("directory moved during publication");
  return {true, std::move(path), directory_identity(staged.stamp), {}};
}

AtomicFileWrite create_verified_rooted_file_utf8(const std::string &root, const std::string &identity,
    const std::string &relative, const std::vector<char> &bytes, bool create_parents) {
  const auto rejected = [](const char *reason) {
    return AtomicFileWrite{false, std::string("file.create_verified_rooted_file: ") + reason};
  };
  const auto path = workspace::path_components(relative);
  if (!path) return rejected("invalid relative path");
  const char *reason = nullptr;
  auto anchored = workspace::open_verified_root(root, identity, reason);
  if (!anchored) return rejected(reason);
  ParentChanges parents(anchored.get(), *path);
  auto parent = parents.open(create_parents, reason);
  if (!parent) return rejected(reason);
  // A newly staged parent can be an O_PATH descriptor. Reopen that pinned
  // inode for fsync without looking the parent up by pathname again.
  const WorkspaceFd durable_parent(::openat(parent.get(), ".", directory_flags));
  if (!durable_parent) return rejected("cannot open the workspace parent for publication");
  auto written = workspace::publish_file_at(root, identity, *path, durable_parent.get(), bytes, false);
  if (written.ok) parents.mark_published();
  return written;
}

static RootedMissingRevision capture_rooted_missing_revision(const std::string &root,
    const std::string &identity, const std::string &relative, bool owned) {
  const auto reject = [&](const char *reason) {
    return RootedMissingRevision{{}, std::string(owned ? "file.capture_owned_rooted_missing_revision: "
                                                       : "file.capture_rooted_missing_revision: ") + reason};
  };
  const auto path = workspace::path_components(relative);
  if (!path) return reject("invalid relative path");
  const char *reason = nullptr;
  const auto anchored = workspace::open_verified_root(root, identity, reason);
  if (!anchored) return reject(reason);
  auto missing = find_missing_destination(anchored.get(), *path, identity, relative, owned);
  if (!missing) return reject(owned ? "destination is not a verified missing path under owned directories"
                                   : "destination is not a verified missing path");
  return {std::move(missing->revision), {}};
}

RootedMissingRevision capture_rooted_missing_revision_utf8(const std::string &root,
    const std::string &identity, const std::string &relative) {
  return capture_rooted_missing_revision(root, identity, relative, false);
}

RootedMissingRevision capture_owned_rooted_missing_revision_utf8(const std::string &root,
    const std::string &identity, const std::string &relative) {
  return capture_rooted_missing_revision(root, identity, relative, true);
}

static AtomicFileWrite create_versioned_rooted_file(const std::string &root, const std::string &identity,
    const std::string &relative, const std::string &revision, const std::vector<char> &bytes,
    std::size_t maximum_bytes, std::string *published_revision) {
  const auto reject = [&](const char *reason) {
    return AtomicFileWrite{false, std::string(published_revision ? "file.create_versioned_owned_rooted_file: "
                                                                 : "file.create_versioned_rooted_file: ") + reason};
  };
  const auto path = workspace::path_components(relative);
  if (!path || revision.size() != 64 || bytes.size() > maximum_bytes ||
      maximum_bytes > maximum_workspace_tree_content_bytes) return reject("invalid arguments or size limit");
  const char *reason = nullptr;
  const auto anchored = workspace::open_verified_root(root, identity, reason);
  if (!anchored) return reject(reason);
  const auto missing = find_missing_destination(anchored.get(), *path, identity, relative, published_revision != nullptr);
  if (!missing || missing->revision != revision) return reject("destination changed since inspection");

  const int parent = missing->parent.get();
  const auto inspect_published = [&](int file) {
    *published_revision = workspace::owned_published_revision(root, identity, relative, *path, file, bytes);
    return !published_revision->empty();
  };
  if (missing->depth + 1 == path->size()) {
    const std::function<bool(int)> verify = published_revision ? std::function<bool(int)>(inspect_published) : nullptr;
    return workspace::publish_file_at(root, identity, *path, parent, bytes, false, verify);
  }

  // Stage the entire missing subtree under the captured existing ancestor.
  // The first missing component is published once, and cannot clobber even
  // an empty directory, a special file or a dangling symlink.
  StagedDirectory staging(parent);
  if (const char *failure = staging.prepare(0700)) return reject(failure);
  const std::vector<PathComponents> suffixes{PathComponents(path->begin() + missing->depth + 1, path->end())};
  TreeStaging tree(staging.directory.get(), suffixes);
  const std::string_view content = bytes.empty() ? std::string_view{} : std::string_view(bytes.data(), bytes.size());
  WorkspaceFd published_file;
  if (!tree.prepare(published_revision ? 0700 : 0777) ||
      !tree.write_file(suffixes.front(), content, true, published_revision ? &published_file : nullptr))
    return reject("cannot stage new directories and file");
  const WorkspaceFd staged_parent(::openat(staging.directory.get(), ".", directory_flags));
  if (!staged_parent) return reject("cannot open staging directory for synchronization");
  const auto current = workspace::open_verified_root(root, identity, reason);
  if (!current || !workspace::directory_still_reached(current.get(), *path, missing->depth, parent))
    return reject("destination changed before publication");
  if (published_revision) {
    auto still_missing = find_missing_destination(current.get(), *path, identity, relative, true);
    if (!still_missing || still_missing->revision != revision)
      return reject("destination changed before publication");
  }
  if (const int published = tree.publish(parent, (*path)[missing->depth].c_str()))
    return reject(rename_reason(published));
  if (!workspace::sync_fd(parent) || !workspace::sync_fd(staged_parent.get()))
    return reject("publication durability uncertain");
  if (published_revision && !inspect_published(published_file.get()))
    return reject("file published, but its generation could not be confirmed");
  return {true, {}};
}

AtomicFileWrite create_versioned_rooted_file_utf8(const std::string &root, const std::string &identity,
    const std::string &relative, const std::string &revision, const std::vector<char> &bytes,
    std::size_t maximum_bytes) {
  return create_versioned_rooted_file(root, identity, relative, revision, bytes, maximum_bytes, nullptr);
}

RootedPublishedRevision create_versioned_owned_rooted_file_utf8(const std::string &root, const std::string &identity,
    const std::string &relative, const std::string &revision, const std::vector<char> &bytes,
    std::size_t maximum_bytes) {
  std::string published;
  auto written = create_versioned_rooted_file(root, identity, relative, revision, bytes, maximum_bytes, &published);
  if (!written.ok) return {{}, std::move(written.error)};
  return {std::move(published), {}};
}

RootedEntryMutation create_verified_rooted_entry_utf8(const std::string &root,
    const std::string &identity, const std::string &relative, const std::string &kind, bool create_parents) {
  const auto rejected = [](const char *reason) {
    return RootedEntryMutation{false, {}, std::string("file.create_verified_rooted_entry: ") + reason};
  };
  const auto path = workspace::path_components(relative);
  if (!path || (kind != "file" && kind != "directory")) return rejected("invalid arguments");

  const char *reason = nullptr;
  auto anchored = workspace::open_verified_root(root, identity, reason);
  if (!anchored) return rejected(reason);
  ParentChanges parents(anchored.get(), *path);
  auto parent = parents.open(create_parents, reason);
  if (!parent) return rejected(reason);
  const auto &name = path->back();
  const auto parent_depth = path->size() - 1;

  if (kind == "directory") {
    StagedDirectory staged(parent.get());
    if (const char *failure = staged.prepare()) return rejected(failure);
    auto entry = entry_for(name, staged.stamp);
    if (!entry || !workspace::directory_still_reached(anchored.get(), *path, parent_depth, parent.get()))
      return rejected("workspace parent moved during creation");
    const int published = staged.publish(name.c_str());
    if (published) return rejected(rename_reason(published));
    parents.mark_published();
    return {true, std::move(*entry), {}};
  }

  if (!workspace::directory_still_reached(anchored.get(), *path, parent_depth, parent.get()))
    return rejected("workspace parent moved during creation");
  WorkspaceFd made(::openat(parent.get(), name.c_str(),
      O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0666));
  if (!made) return rejected(errno == EEXIST ? "destination already exists" : "could not create workspace file");
  parents.mark_published();
  struct stat status {};
  if (::fstat(made.get(), &status) != 0) return rejected("file was created but its metadata is unavailable");
  auto entry = entry_for(name, status);
  if (!entry) return rejected("file was created but its metadata is unavailable");
  return {true, std::move(*entry), {}};
}

RootedDirectory inspect_verified_rooted_directory_utf8(const std::string &root,
    const std::string &identity, const std::string &relative) {
  const auto rejected = [](const char *reason) {
    return RootedDirectory{false, {}, {}, std::string("file.inspect_verified_rooted_directory: ") + reason};
  };
  // Linux directory names can contain colons, including PCI addresses in sysfs.
  const auto components = workspace::path_components(relative, /*allow_colons=*/true);
  if (!components || identity.empty()) return rejected("expected a relative directory and a verified root");
  const auto admitted = inspect_rooted_directory_utf8(root);
  if (!admitted.ok) return admitted;
  if (admitted.identity != identity) return rejected("root identity changed");
  auto path = admitted.path;
  if (path != "/") path += '/';
  path += relative;
  if (path.size() >= maximum_workspace_tree_path_bytes) return rejected("directory path is too long");

  const char *reason = nullptr;
  const auto anchored = workspace::open_verified_root(admitted.path, identity, reason);
  if (!anchored) return rejected(reason);
  const auto directory = workspace::walk_directory(anchored.get(), *components, components->size());
  struct stat stamp {};
  if (!directory || ::fstat(directory.get(), &stamp) != 0 || !S_ISDIR(stamp.st_mode))
    return rejected("cannot open the rooted directory without following links");
  const auto current = workspace::open_verified_root(admitted.path, identity, reason);
  if (!current || !workspace::directory_still_reached(current.get(), *components, components->size(), directory.get()))
    return rejected("directory moved during inspection");
  return {true, std::move(path), directory_identity(stamp), {}};
}

RootedPathProbe probe_verified_rooted_path_utf8(const std::string &root,
    const std::string &identity, const std::string &relative, bool metadata) {
  const auto rejected = [metadata](const char *reason) {
    const auto *operation = metadata ? "file.stat_verified_rooted_path: " : "file.probe_verified_rooted_path: ";
    return RootedPathProbe{false, {}, std::string(operation) + reason};
  };
  const auto described = [&rejected, metadata](const std::string &name, const struct stat &status) {
    const auto *kind = S_ISDIR(status.st_mode) ? "directory" : "file";
    if (!metadata) return RootedPathProbe{true, kind, {}};
    const auto modified = workspace::modified_milliseconds(status);
    if (!modified || status.st_size < 0 || (S_ISREG(status.st_mode) && status.st_nlink != 1))
      return rejected("metadata is unavailable for this entry");
    RootedDirectoryEntry entry{name, kind, static_cast<std::int64_t>(status.st_size), *modified};
    return RootedPathProbe{true, kind, {}, std::move(entry)};
  };
  const bool root_entry = metadata && relative.empty();
  const auto components = workspace::path_components(relative);
  if (!components && !root_entry) return rejected("invalid relative path");
  const char *reason = nullptr;
  auto anchored = workspace::open_verified_root(root, identity, reason);
  if (!anchored) return rejected(reason);
  if (root_entry) {
    struct stat status {};
    if (::fstat(anchored.get(), &status) != 0) return rejected("cannot inspect workspace root");
    return described(".", status);
  }
  WorkspaceFd parent(::fcntl(anchored.get(), F_DUPFD_CLOEXEC, 0));
  if (!parent) return rejected("cannot retain workspace root");

  for (std::size_t index = 0; index < components->size(); ++index) {
    const auto *name = (*components)[index].c_str();
    struct stat status {};
    if (::fstatat(parent.get(), name, &status, AT_SYMLINK_NOFOLLOW) != 0) {
      if (!metadata && errno == ENOENT && workspace::directory_still_reached(
              anchored.get(), *components, index, parent.get()))
        return {true, "missing", {}};
      return rejected("cannot inspect workspace entry");
    }
    if (S_ISLNK(status.st_mode)) return rejected("path contains a symbolic link");
    if (index + 1 == components->size()) {
      if (!S_ISREG(status.st_mode) && !S_ISDIR(status.st_mode))
        return rejected("entry is not an ordinary file or directory");
      if (!workspace::directory_still_reached(anchored.get(), *components, index, parent.get()) ||
          !names_inode(parent.get(), name, status))
        return rejected("workspace entry changed during inspection");
      return described((*components)[index], status);
    }
    if (!S_ISDIR(status.st_mode)) return rejected("path contains a non-directory ancestor");
    WorkspaceFd child(::openat(parent.get(), name, directory_flags));
    struct stat opened {};
    if (!child || ::fstat(child.get(), &opened) != 0 || !workspace::same_inode(status, opened))
      return rejected("workspace ancestor changed during inspection");
    parent = std::move(child);
  }
  return rejected("invalid relative path");
}

RootedCharacterDevice stat_verified_rooted_character_device_utf8(const std::string &root,
    const std::string &identity, const std::string &relative) {
  const auto rejected = [](const char *reason) {
    return RootedCharacterDevice{{}, std::string("file.stat_verified_rooted_character_device: ") + reason};
  };
  const auto components = workspace::path_components(relative);
  if (!components) return rejected("invalid relative path");

  const char *reason = nullptr;
  const auto anchored = workspace::open_verified_root(root, identity, reason);
  if (!anchored) return rejected(reason);
  const auto depth = components->size() - 1;
  const auto parent = workspace::walk_directory(anchored.get(), *components, depth);
  const auto *name = components->back().c_str();
  struct stat entry {};
  if (!parent || ::fstatat(parent.get(), name, &entry, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISCHR(entry.st_mode))
    return rejected("entry is not a character device");

  const auto current = workspace::open_verified_root(root, identity, reason);
  if (!current || !workspace::directory_still_reached(current.get(), *components, depth, parent.get()) ||
      !names_inode(parent.get(), name, entry))
    return rejected("character device moved during inspection");
  return {std::to_string(major(entry.st_rdev)) + ":" + std::to_string(minor(entry.st_rdev)), {}};
}

RootedEntryAccess inspect_verified_rooted_read_write_utf8(const std::string &root,
    const std::string &identity, const std::string &relative) {
  const auto rejected = [](const char *why) {
    return RootedEntryAccess{{}, {}, {}, std::string("file.inspect_verified_rooted_read_write: ") + why};
  };
#ifdef SYS_faccessat2
  const auto components = workspace::path_components(relative);
  if (!components) return rejected("invalid relative path");
  const char *reason = nullptr;
  const auto anchored = workspace::open_verified_root(root, identity, reason);
  if (!anchored) return rejected(reason);
  const auto depth = components->size() - 1;
  const auto parent = workspace::walk_directory(anchored.get(), *components, depth);
  const auto *name = components->back().c_str();
  if (!parent) return rejected("cannot open ancestor directory");
  const WorkspaceFd entry(::openat(parent.get(), name, O_PATH | O_NOFOLLOW | O_CLOEXEC));
  struct stat status {};
  if (!entry || ::fstat(entry.get(), &status) != 0 || status.st_nlink != 1 ||
      (!S_ISREG(status.st_mode) && !S_ISCHR(status.st_mode)))
    return rejected("expected a singly linked regular file or character device");
  if (::syscall(SYS_faccessat2, entry.get(), "", R_OK | W_OK, AT_EACCESS | AT_EMPTY_PATH) != 0)
    return rejected("effective read and write access could not be verified");
  const auto current = workspace::open_verified_root(root, identity, reason);
  struct stat confirmed {};
  if (!current || !workspace::directory_still_reached(current.get(), *components, depth, parent.get()) ||
      !names_inode(parent.get(), name, status) || ::fstat(entry.get(), &confirmed) != 0 ||
      status.st_ctim.tv_sec != confirmed.st_ctim.tv_sec || status.st_ctim.tv_nsec != confirmed.st_ctim.tv_nsec)
    return rejected("entry changed during inspection");
  const bool character = S_ISCHR(status.st_mode);
  const auto device = character ? std::to_string(major(status.st_rdev)) + ":" + std::to_string(minor(status.st_rdev)) : "";
  return {character ? "character" : "file", directory_identity(status), device, {}};
#else
  (void)root;
  (void)identity;
  (void)relative;
  return rejected("unavailable on this kernel");
#endif
}

RootedEntryMutation rename_verified_rooted_entry_utf8(const std::string &root,
    const std::string &identity, const std::string &source, const std::string &target, bool create_parents) {
  const auto rejected = [](const char *reason) {
    return RootedEntryMutation{false, {}, std::string("file.rename_verified_rooted_entry: ") + reason};
  };
  const auto from = workspace::path_components(source);
  const auto to = workspace::path_components(target);
  if (!from || !to) return rejected("invalid arguments");

  const char *reason = nullptr;
  auto anchored = workspace::open_verified_root(root, identity, reason);
  if (!anchored) return rejected(reason);

  const auto &old_name = from->back();
  const auto &new_name = to->back();
  auto source_parent = workspace::walk_directory(anchored.get(), *from, from->size() - 1);
  if (!source_parent) return rejected("cannot open source parent directory");
  WorkspaceFd original(::openat(source_parent.get(), old_name.c_str(), entry_flags));
  struct stat source_status {};
  if (!original || ::fstat(original.get(), &source_status) != 0)
    return rejected("cannot open source entry");
  if (!entry_for(new_name, source_status))
    return rejected("source is not an ordinary file or directory");
  if (*from == *to) return rejected("destination already exists");
  if (S_ISDIR(source_status.st_mode) && prefix_of(*from, *to))
    return rejected("cannot move a workspace directory into itself");

  ParentChanges parents(anchored.get(), *to);
  auto destination_parent = parents.open(create_parents, reason);
  if (!destination_parent) return rejected(reason);
  if (!workspace::directory_still_reached(anchored.get(), *from, from->size() - 1, source_parent.get()) ||
      !workspace::directory_still_reached(anchored.get(), *to, to->size() - 1, destination_parent.get()))
    return rejected("workspace parent moved during rename");

  struct stat final_status {};
  if (::fstat(original.get(), &final_status) != 0 ||
      !names_inode(source_parent.get(), old_name.c_str(), final_status))
    return rejected("source entry changed");
  auto entry = entry_for(new_name, final_status);
  if (!entry) return rejected("source entry changed");
  if (rename_no_replace(source_parent.get(), old_name.c_str(), destination_parent.get(), new_name.c_str()) != 0)
    return rejected(rename_reason(errno));
  parents.mark_published();
  return {true, std::move(*entry), {}};
}

} // namespace ny::detail
#else
namespace ny::detail {
RootedDirectory inspect_verified_rooted_directory_utf8(const std::string &, const std::string &, const std::string &) {
  return {false, {}, {}, "file.inspect_verified_rooted_directory: unavailable on this platform"};
}
RootedPathProbe probe_verified_rooted_path_utf8(const std::string &, const std::string &, const std::string &, bool metadata) {
  return {false, {}, metadata ? "file.stat_verified_rooted_path: unavailable on this platform"
                              : "file.probe_verified_rooted_path: unavailable on this platform"};
}
RootedCharacterDevice stat_verified_rooted_character_device_utf8(const std::string &, const std::string &,
    const std::string &) {
  return {{}, "file.stat_verified_rooted_character_device: unavailable on this platform"};
}
RootedEntryAccess inspect_verified_rooted_read_write_utf8(const std::string &, const std::string &,
    const std::string &) {
  return {{}, {}, {}, "file.inspect_verified_rooted_read_write: unavailable on this platform"};
}
AtomicFileWrite create_verified_rooted_file_utf8(const std::string &, const std::string &,
    const std::string &, const std::vector<char> &, bool) {
  return {false, "file.create_verified_rooted_file: unavailable on this platform"};
}
RootedMissingRevision capture_rooted_missing_revision_utf8(const std::string &, const std::string &,
    const std::string &) {
  return {{}, "file.capture_rooted_missing_revision: unavailable on this platform"};
}
RootedMissingRevision capture_owned_rooted_missing_revision_utf8(const std::string &, const std::string &,
    const std::string &) {
  return {{}, "file.capture_owned_rooted_missing_revision: unavailable on this platform"};
}
AtomicFileWrite create_versioned_rooted_file_utf8(const std::string &, const std::string &,
    const std::string &, const std::string &, const std::vector<char> &, std::size_t) {
  return {false, "file.create_versioned_rooted_file: unavailable on this platform"};
}
RootedPublishedRevision create_versioned_owned_rooted_file_utf8(const std::string &, const std::string &,
    const std::string &, const std::string &, const std::vector<char> &, std::size_t) {
  return {{}, "file.create_versioned_owned_rooted_file: unavailable on this platform"};
}
RootedDirectory create_verified_rooted_tree_utf8(const std::string &, const std::string &,
    const std::string &, const std::vector<std::pair<std::string, std::string>> &) {
  return {false, {}, {}, "file.create_verified_rooted_tree: unavailable on this platform"};
}
RootedDirectory create_verified_rooted_private_directory_utf8(const std::string &,
    const std::string &, const std::string &) {
  return {false, {}, {}, "file.create_verified_rooted_private_directory: unavailable on this platform"};
}
RootedEntryMutation create_verified_rooted_entry_utf8(const std::string &, const std::string &,
    const std::string &, const std::string &, bool) {
  return {false, {}, "file.create_verified_rooted_entry: unavailable on this platform"};
}
RootedEntryMutation rename_verified_rooted_entry_utf8(const std::string &, const std::string &,
    const std::string &, const std::string &, bool) {
  return {false, {}, "file.rename_verified_rooted_entry: unavailable on this platform"};
}
} // namespace ny::detail
#endif

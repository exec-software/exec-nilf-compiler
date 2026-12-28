#ifndef NIL_NET_LOCAL_HPP
#define NIL_NET_LOCAL_HPP

#include "net_support.hpp"

#include <memory>

#if defined(__linux__)
#include "secure_workspace_mutation.hpp"

#include <sys/stat.h>
#include <sys/un.h>
#endif

namespace ny::net_support {

struct LocalSocketPath {
#if defined(__linux__)
  detail::workspace::WorkspaceFd parent;
  std::string name;
  dev_t device = 0;
  ino_t inode = 0;

  ~LocalSocketPath() {
    if (!parent || inode == 0) return;
    struct stat present{};
    if (::fstatat(parent.get(), name.c_str(), &present, AT_SYMLINK_NOFOLLOW) == 0 &&
        S_ISSOCK(present.st_mode) && present.st_dev == device && present.st_ino == inode)
      ::unlinkat(parent.get(), name.c_str(), 0);
  }
#endif
};

struct LocalListener {
  Opened socket;
  std::shared_ptr<LocalSocketPath> path;
};

#if defined(__linux__)
struct PrivateUnixEndpoint {
  detail::workspace::WorkspaceFd parent;
  sockaddr_un address{};
  std::string error;
};

inline PrivateUnixEndpoint open_private_unix_endpoint(const std::string &directory, const std::string &identity,
                                                      const std::string &name) {
  auto failed = [](std::string reason) -> PrivateUnixEndpoint { return {{}, {}, std::move(reason)}; };
  if (name.empty() || name == "." || name == ".." || name.find('/') != std::string::npos ||
      name.find('\0') != std::string::npos)
    return failed("expected a single filename");
  sockaddr_un address{};
  if (directory.empty() || name.size() >= sizeof(address.sun_path) ||
      directory.size() + 1 >= sizeof(address.sun_path) - name.size())
    return failed("Unix socket pathname is too long");

  const char *problem = nullptr;
  auto parent = detail::workspace::open_verified_root(directory, identity, problem);
  struct stat status{};
  if (!parent || ::fstat(parent.get(), &status) != 0 ||
      !S_ISDIR(status.st_mode) || status.st_uid != ::geteuid() || (status.st_mode & 07777) != 0700)
    return failed("expected a verified owner-only directory");
  const auto path = "/proc/self/fd/" + std::to_string(parent.get()) + "/" + name;
  if (path.size() >= sizeof(address.sun_path)) return failed("Unix socket pathname is too long");
  address.sun_family = AF_UNIX;
  std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
  return {std::move(parent), address, {}};
}
#endif

inline LocalListener listen_private_unix(const std::string &directory, const std::string &identity,
                                         const std::string &name, std::int64_t backlog) {
#if defined(__linux__)
  auto failed = [](std::string reason) -> LocalListener { return {{invalid_socket, std::move(reason)}, {}}; };
  auto endpoint = open_private_unix_endpoint(directory, identity, name);
  if (!endpoint.error.empty()) return failed("net.listen_private_unix: " + endpoint.error);

  auto tracked = std::make_shared<LocalSocketPath>();
  tracked->parent = std::move(endpoint.parent);
  tracked->name = name;
  auto descriptor = detail::workspace::WorkspaceFd(::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
  if (!descriptor) return failed(last_error_text());
  if (::bind(descriptor.get(), reinterpret_cast<sockaddr *>(&endpoint.address), sizeof(endpoint.address)) != 0)
    return failed(last_error_text());

  const auto entry = detail::workspace::WorkspaceFd(::openat(tracked->parent.get(), name.c_str(), O_PATH | O_NOFOLLOW | O_CLOEXEC));
  struct stat socket_file{};
  if (!entry || ::fstat(entry.get(), &socket_file) != 0 || !S_ISSOCK(socket_file.st_mode) ||
      socket_file.st_uid != ::geteuid())
    return failed("net.listen_private_unix: could not verify the socket pathname");
  tracked->device = socket_file.st_dev;
  tracked->inode = socket_file.st_ino;
  const auto entry_path = "/proc/self/fd/" + std::to_string(entry.get());
  if (::chmod(entry_path.c_str(), 0600) != 0) return failed(last_error_text());
  const auto queue = backlog < 1 ? 128 : std::min(backlog, max_backlog);
  if (::listen(descriptor.get(), static_cast<int>(queue)) != 0) return failed(last_error_text());
  return {{descriptor.release(), {}}, std::move(tracked)};
#else
  (void)directory;
  (void)identity;
  (void)name;
  (void)backlog;
  return {{invalid_socket, "net.listen_private_unix: unavailable on this platform"}, {}};
#endif
}

inline Opened connect_private_unix(const std::string &directory, const std::string &identity,
                                    const std::string &name) {
#if defined(__linux__)
  auto failed = [](std::string reason) -> Opened {
    return {invalid_socket, "net.connect_private_unix: " + std::move(reason)};
  };
  auto endpoint = open_private_unix_endpoint(directory, identity, name);
  if (!endpoint.error.empty()) return failed(std::move(endpoint.error));
  const auto private_socket = [](const struct stat &status) {
    return S_ISSOCK(status.st_mode) && status.st_uid == ::geteuid() &&
        (status.st_mode & 07777) == 0600 && status.st_nlink == 1;
  };
  struct stat original{};
  if (::fstatat(endpoint.parent.get(), name.c_str(), &original, AT_SYMLINK_NOFOLLOW) != 0 ||
      !private_socket(original))
    return failed("expected a private owner-only socket");

  detail::workspace::WorkspaceFd descriptor(::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
  if (!descriptor) return failed(last_error_text());
  if (::connect(descriptor.get(), reinterpret_cast<sockaddr *>(&endpoint.address), sizeof(endpoint.address)) != 0)
    return failed(last_error_text());

  struct ucred peer{};
  socklen_t length = sizeof(peer);
  if (::getsockopt(descriptor.get(), SOL_SOCKET, SO_PEERCRED, &peer, &length) != 0 ||
      length != sizeof(peer) || peer.uid != ::geteuid())
    return failed("connected peer is not owned by this account");
  struct stat named{};
  const char *problem = nullptr;
  if (::fstatat(endpoint.parent.get(), name.c_str(), &named, AT_SYMLINK_NOFOLLOW) != 0 ||
      !private_socket(named) || !detail::workspace::same_inode(original, named) ||
      !detail::workspace::open_verified_root(directory, identity, problem))
    return failed("socket or directory changed during connection");
  return {descriptor.release(), {}};
#else
  (void)directory;
  (void)identity;
  (void)name;
  return {invalid_socket, "net.connect_private_unix: unavailable on this platform"};
#endif
}

struct ProtectedUnixPeer {
  std::int64_t pid = 0;
  std::int64_t uid = 0;
  std::string endpoint_identity;
  std::string endpoint_revision;
  std::string error;
};

struct ProtectedUnixConnection {
  socket_descriptor descriptor = invalid_socket;
  ProtectedUnixPeer peer;
};

inline ProtectedUnixConnection open_protected_unix(const char *operation, const std::string &directory,
    const std::string &identity, const std::string &relative, const ProtectedUnixPeer *expected = nullptr) {
  const auto failed = [operation](const char *why) -> ProtectedUnixConnection {
    return {invalid_socket, {0, 0, {}, {}, std::string(operation) + ": " + why}};
  };
#if defined(__linux__)
  namespace workspace = detail::workspace;
  const auto components = workspace::path_components(relative);
  if (!components || identity.empty()) return failed("expected a verified root and a relative socket path");
  if (expected && (expected->pid <= 1 || expected->uid != ::geteuid() ||
      expected->endpoint_identity.empty() || expected->endpoint_revision.empty()))
    return failed("expected an inspected same-account peer receipt");
  const auto owned_directory = [](int fd, bool root) {
    struct stat status{};
    return ::fstat(fd, &status) == 0 && S_ISDIR(status.st_mode) && status.st_uid == ::geteuid() &&
           (root ? (status.st_mode & 07777) == 0700 : (status.st_mode & 0022) == 0);
  };
  const auto open_parent = [&]() {
    const char *problem = nullptr;
    auto parent = workspace::open_verified_root(directory, identity, problem);
    if (!parent || !owned_directory(parent.get(), true)) return workspace::WorkspaceFd{};
    for (std::size_t index = 0; index + 1 < components->size(); ++index) {
      parent = workspace::WorkspaceFd(::openat(parent.get(), (*components)[index].c_str(),
          O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
      if (!parent || !owned_directory(parent.get(), false)) return workspace::WorkspaceFd{};
    }
    return parent;
  };

  const auto parent = open_parent();
  const auto &name = components->back();
  struct stat original{};
  if (!parent || ::fstatat(parent.get(), name.c_str(), &original, AT_SYMLINK_NOFOLLOW) != 0 ||
      !S_ISSOCK(original.st_mode) || original.st_uid != ::geteuid() || original.st_nlink != 1)
    return failed("expected an owned socket below a verified private directory");
  auto endpoint_identity = std::to_string(original.st_dev) + ":" + std::to_string(original.st_ino);
  auto endpoint_revision = std::to_string(original.st_ctim.tv_sec) + ":" + std::to_string(original.st_ctim.tv_nsec);
  if (expected && (expected->endpoint_identity != endpoint_identity || expected->endpoint_revision != endpoint_revision))
    return failed("endpoint differs from the inspected receipt");
  const auto target = "/proc/self/fd/" + std::to_string(parent.get()) + "/" + name.string();
  sockaddr_un address{};
  if (target.size() >= sizeof(address.sun_path)) return failed("socket filename is too long");
  address.sun_family = AF_UNIX;
  std::memcpy(address.sun_path, target.c_str(), target.size() + 1);

  workspace::WorkspaceFd connection(::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
  if (!connection || ::connect(connection.get(), reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0)
    return failed("could not connect to the protected endpoint");
  struct ucred peer{};
  socklen_t length = sizeof(peer);
  if (::getsockopt(connection.get(), SOL_SOCKET, SO_PEERCRED, &peer, &length) != 0 ||
      length != sizeof(peer) || peer.uid != ::geteuid() || peer.pid <= 1)
    return failed("could not verify a same-account peer");
  if (expected && (expected->pid != peer.pid || expected->uid != peer.uid))
    return failed("connected peer differs from the inspected receipt");

  const auto confirmed = open_parent();
  struct stat current{};
  if (!confirmed || ::fstatat(confirmed.get(), name.c_str(), &current, AT_SYMLINK_NOFOLLOW) != 0 ||
      !S_ISSOCK(current.st_mode) || current.st_uid != original.st_uid || current.st_nlink != 1 ||
      !workspace::same_inode(original, current) || current.st_ctim.tv_sec != original.st_ctim.tv_sec ||
      current.st_ctim.tv_nsec != original.st_ctim.tv_nsec)
    return failed("endpoint changed during inspection");
  return {connection.release(), {peer.pid, peer.uid, std::move(endpoint_identity), std::move(endpoint_revision), {}}};
#else
  (void)directory;
  (void)identity;
  (void)relative;
  (void)expected;
  return failed("unavailable on this platform");
#endif
}

inline ProtectedUnixPeer inspect_protected_unix_peer(const std::string &directory, const std::string &identity,
                                                     const std::string &relative) {
  auto opened = open_protected_unix("net.inspect_protected_unix_peer", directory, identity, relative);
  if (opened.descriptor != invalid_socket) close_descriptor(opened.descriptor);
  return std::move(opened.peer);
}

inline Opened connect_verified_unix_peer(const std::string &directory, const std::string &identity,
    const std::string &relative, const ProtectedUnixPeer &expected) {
  auto opened = open_protected_unix("net.connect_verified_unix_peer", directory, identity, relative, &expected);
  return {opened.descriptor, std::move(opened.peer.error)};
}

struct VerifiedOutputPipe {
  explicit VerifiedOutputPipe(std::int64_t stream) : stream(stream) {}
  std::int64_t stream;
#if defined(__linux__)
  detail::workspace::WorkspaceFd reader;
  detail::workspace::WorkspaceFd writer;
#endif
};

inline std::shared_ptr<VerifiedOutputPipe> open_verified_output_pipe(std::int64_t stream, std::string &error) {
#if defined(__linux__)
  auto pipe = std::make_shared<VerifiedOutputPipe>(stream);
  int ends[2];
  if (::pipe2(ends, O_CLOEXEC) != 0) {
    error = last_error_text();
    return {};
  }
  pipe->reader = detail::workspace::WorkspaceFd(ends[0]);
  pipe->writer = detail::workspace::WorkspaceFd(ends[1]);
  error = set_blocking(pipe->reader.get(), false);
  return error.empty() ? std::move(pipe) : nullptr;
#else
  (void)stream;
  error = "net.open_verified_output_pipe: unavailable on this platform";
  return {};
#endif
}

inline Transferred send_with_output_pipe(socket_descriptor stream, VerifiedOutputPipe &pipe, const std::string &data) {
  Transferred result;
#if defined(__linux__)
  if (!pipe.writer || data.empty()) {
    result.error = "expected nonempty data and an unsent pipe";
    return result;
  }
  const auto sent_pipe = pipe.writer.get();
  iovec bytes{const_cast<char *>(data.data()), std::min(data.size(), static_cast<std::size_t>(max_transfer_bytes))};
  alignas(cmsghdr) unsigned char control[CMSG_SPACE(sizeof(sent_pipe))]{};
  msghdr message{};
  message.msg_iov = &bytes;
  message.msg_iovlen = 1;
  message.msg_control = control;
  message.msg_controllen = sizeof(control);
  auto *header = CMSG_FIRSTHDR(&message);
  header->cmsg_level = SOL_SOCKET;
  header->cmsg_type = SCM_RIGHTS;
  header->cmsg_len = CMSG_LEN(sizeof(sent_pipe));
  std::memcpy(CMSG_DATA(header), &sent_pipe, sizeof(sent_pipe));
  ssize_t written;
  do { written = ::sendmsg(stream, &message, MSG_NOSIGNAL | MSG_DONTWAIT); } while (written < 0 && errno == EINTR);
  if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
    result.would_block = true;
  } else if (written <= 0) {
    result.error = written < 0 ? last_error_text() : "no bytes were sent";
  } else {
    pipe.writer = {};
    result.count = written;
  }
#else
  (void)stream;
  (void)pipe;
  (void)data;
  result.error = "unavailable on this platform";
#endif
  return result;
}

inline Transferred receive_output_pipe(VerifiedOutputPipe &pipe, std::int64_t maximum) {
  Transferred result;
#if defined(__linux__)
  if (!pipe.reader || maximum < 1 || maximum > 65536) {
    result.error = "expected an open pipe and a byte limit from 1 to 65536";
    return result;
  }
  std::string buffer(static_cast<std::size_t>(maximum), '\0');
  ssize_t received;
  do { received = ::read(pipe.reader.get(), buffer.data(), buffer.size()); } while (received < 0 && errno == EINTR);
  if (received < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) result.would_block = true;
  else if (received < 0) result.error = last_error_text();
  else if (received == 0) result.closed = true;
  else {
    buffer.resize(static_cast<std::size_t>(received));
    result.data = std::move(buffer);
    result.count = received;
  }
#else
  (void)pipe;
  (void)maximum;
  result.error = "unavailable on this platform";
#endif
  return result;
}

}  // namespace ny::net_support

#endif

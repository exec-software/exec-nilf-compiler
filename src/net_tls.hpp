#ifndef NIL_NET_TLS_HPP
#define NIL_NET_TLS_HPP

#include "net_support.hpp"
#include <memory>
#include <string_view>

namespace ny::tls_support {

struct Session;
struct ServerContext;

struct ServerIdentity {
  std::shared_ptr<ServerContext> context;
  std::string error;
};

struct PemIdentity {
  std::string certificate;
  std::string private_key;
  std::string pin;
  std::string error;
};

struct CertificatePin {
  std::string pin;
  std::string error;
};

struct Opened {
  std::shared_ptr<Session> session;
  std::string error;
};

// The VM still owns the descriptor. A session owns the OpenSSL resources and
// never falls back to writing application data past the TLS layer.
Opened begin(net_support::socket_descriptor descriptor, const std::string &peer,
             const std::string &ca_file);
Opened begin_pinned(net_support::socket_descriptor descriptor, const std::string &peer,
                    const std::string &leaf_pin);
ServerIdentity configure_server(std::string_view certificate_chain, std::string_view private_key);
PemIdentity make_self_signed_server_identity(std::string_view common_name, std::int64_t valid_days);
CertificatePin certificate_pin(std::string_view certificate_chain);
CertificatePin validated_server_pin(std::string_view certificate_chain, std::string_view private_key);
Opened begin_server(net_support::socket_descriptor descriptor, const ServerContext &context);
net_support::ConnectProgress poll(Session &session);
std::int64_t interest(const Session &session);
bool buffered_read(const Session &session);
net_support::ConnectProgress shutdown(Session &session);
net_support::Transferred receive(Session &session, std::int64_t wanted);
net_support::Transferred send_some(Session &session, const std::string &data, std::size_t offset);

} // namespace ny::tls_support

#endif

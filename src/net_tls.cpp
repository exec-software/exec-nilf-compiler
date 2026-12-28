#include "net_tls.hpp"
#include "secure_file_io.hpp"

#include <cstring>
#include <memory>
#include <string_view>
#include <utility>

#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

namespace ny::tls_support {
namespace {

constexpr auto max_transfer = 64 * 1024;
constexpr auto max_trust_bytes = 4 * 1024 * 1024;
constexpr auto max_server_chain_bytes = 128 * 1024;
constexpr auto max_server_key_bytes = 64 * 1024;
constexpr auto max_chain_entries = 16;
using Context = std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)>;

bool ascii_alnum(char c) {
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
         (c >= '0' && c <= '9');
}

bool dns_name(std::string_view peer) {
  if (peer.empty() || peer.size() > 253 || peer.back() == '.') return false;
  while (!peer.empty()) {
    const auto dot = peer.find('.');
    const auto label = peer.substr(0, dot);
    if (label.empty() || label.size() > 63 || !ascii_alnum(label.front()) ||
        !ascii_alnum(label.back()))
      return false;
    for (const char c : label) {
      if (!ascii_alnum(c) && c != '-') return false;
    }
    if (dot == std::string_view::npos) break;
    peer.remove_prefix(dot + 1);
  }
  return true;
}

int socket_read(BIO *bio, char *data, int width) {
  BIO_clear_retry_flags(bio);
  if (width <= 0) return 0;
  const auto *descriptor = static_cast<int *>(BIO_get_data(bio));
  ssize_t n;
  do {
    n = ::recv(*descriptor, data, static_cast<std::size_t>(width), MSG_DONTWAIT);
  } while (n < 0 && errno == EINTR);
  if (n < 0 && net_support::last_call_would_block()) BIO_set_retry_read(bio);
  return static_cast<int>(n);
}

int socket_write(BIO *bio, const char *data, int width) {
  BIO_clear_retry_flags(bio);
  if (width <= 0) return 0;
  const auto *descriptor = static_cast<int *>(BIO_get_data(bio));
  ssize_t n;
  do {
    // OpenSSL's ordinary Linux socket BIO can raise SIGPIPE. Keep suppression
    // per operation, with no process-global signal disposition change.
    n = ::send(*descriptor, data, static_cast<std::size_t>(width),
               MSG_DONTWAIT | MSG_NOSIGNAL);
  } while (n < 0 && errno == EINTR);
  if (n < 0 && net_support::last_call_would_block()) BIO_set_retry_write(bio);
  return static_cast<int>(n);
}

long socket_ctrl(BIO *, int command, long, void *) {
  return command == BIO_CTRL_FLUSH ? 1 : 0;
}

const BIO_METHOD *socket_method() {
  static const auto method = [] {
    std::unique_ptr<BIO_METHOD, decltype(&BIO_meth_free)> built(
        BIO_meth_new(BIO_get_new_index() | BIO_TYPE_SOURCE_SINK, "NIL nonblocking socket"),
        &BIO_meth_free);
    if (!built || BIO_meth_set_read(built.get(), socket_read) != 1 ||
        BIO_meth_set_write(built.get(), socket_write) != 1 ||
        BIO_meth_set_ctrl(built.get(), socket_ctrl) != 1)
      built.reset();
    return built;
  }();
  return method.get();
}

int no_password(char *, int, int, void *) { return 0; }

Context open_context(const SSL_METHOD *method) {
  Context context(SSL_CTX_new(method), &SSL_CTX_free);
  if (!context || SSL_CTX_set_min_proto_version(context.get(), TLS1_2_VERSION) != 1) {
    context.reset();
    return context;
  }
  SSL_CTX_set_options(context.get(), SSL_OP_NO_COMPRESSION | SSL_OP_NO_RENEGOTIATION);
  SSL_CTX_set_max_cert_list(context.get(), max_server_chain_bytes);
  return context;
}

void free_x509_info(STACK_OF(X509_INFO) *infos) {
  sk_X509_INFO_pop_free(infos, X509_INFO_free);
}

bool use_trust(SSL_CTX *context, const std::string &ca_file) {
  if (ca_file.empty()) return SSL_CTX_set_default_verify_paths(context) == 1;

  // Read the explicit PEM source as a regular file through the framework's
  // bounded read helper. The TLS configuration path never waits for a pipe.
  const auto loaded = detail::read_regular_file_bounded_utf8(ca_file, max_trust_bytes);
  if (!loaded.ok || loaded.bytes.empty()) return false;
  std::unique_ptr<BIO, decltype(&BIO_free)> bio(
      BIO_new_mem_buf(loaded.bytes.data(), static_cast<int>(loaded.bytes.size())), &BIO_free);
  if (!bio) return false;
  std::unique_ptr<STACK_OF(X509_INFO), decltype(&free_x509_info)> certificates(
      PEM_X509_INFO_read_bio(bio.get(), nullptr, no_password, nullptr), &free_x509_info);
  if (!certificates) return false;

  auto *store = SSL_CTX_get_cert_store(context);
  bool added = false;
  for (int i = 0; i < sk_X509_INFO_num(certificates.get()); ++i) {
    const auto *info = sk_X509_INFO_value(certificates.get(), i);
    if (!info->x509) continue;
    if (X509_STORE_add_cert(store, info->x509) != 1) return false;
    added = true;
  }
  return added;
}

bool use_server_chain(SSL_CTX *context, std::string_view pem) {
  std::unique_ptr<BIO, decltype(&BIO_free)> bio(
      BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size())), &BIO_free);
  if (!bio) return false;
  std::unique_ptr<STACK_OF(X509_INFO), decltype(&free_x509_info)> certificates(
      PEM_X509_INFO_read_bio(bio.get(), nullptr, no_password, nullptr), &free_x509_info);
  if (!certificates) return false;
  const int count = sk_X509_INFO_num(certificates.get());
  if (count <= 0 || count > max_chain_entries) return false;
  for (int index = 0; index < count; ++index) {
    const auto *entry = sk_X509_INFO_value(certificates.get(), index);
    if (!entry->x509 || entry->crl || entry->x_pkey) return false;
    const int used = index == 0 ? SSL_CTX_use_certificate(context, entry->x509)
                               : SSL_CTX_add1_chain_cert(context, entry->x509);
    if (used != 1) return false;
  }
  return true;
}

bool use_server_key(SSL_CTX *context, std::string_view pem) {
  std::unique_ptr<BIO, decltype(&BIO_free)> bio(
      BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size())), &BIO_free);
  if (!bio) return false;
  std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(
      PEM_read_bio_PrivateKey(bio.get(), nullptr, no_password, nullptr), &EVP_PKEY_free);
  return key && SSL_CTX_use_PrivateKey(context, key.get()) == 1 &&
         SSL_CTX_check_private_key(context) == 1;
}

bool bounded_pem(std::string_view pem, std::size_t limit) {
  return !pem.empty() && pem.size() <= limit && pem.find('\0') == std::string_view::npos;
}

std::string pin_of(const X509 *certificate) {
  unsigned char digest[EVP_MAX_MD_SIZE] {};
  unsigned int length = 0;
  if (!certificate || X509_digest(certificate, EVP_sha256(), digest, &length) != 1 || length != 32)
    return {};
  unsigned char encoded[45] {};
  const int count = EVP_EncodeBlock(encoded, digest, static_cast<int>(length));
  if (count != 44) return {};
  return "sha256/" + std::string(reinterpret_cast<const char *>(encoded), static_cast<std::size_t>(count));
}

bool valid_leaf_pin(std::string_view pin) {
  constexpr std::string_view prefix = "sha256/";
  if (pin.size() != prefix.size() + 44 || pin.substr(0, prefix.size()) != prefix || pin.back() != '=')
    return false;
  pin.remove_prefix(prefix.size());
  for (char byte : pin.substr(0, 43))
    if (!ascii_alnum(byte) && byte != '+' && byte != '/') return false;
  // A 32-byte digest leaves two unused bits in its final base64 digit.
  return std::string_view("AEIMQUYcgkosw048").find(pin[42]) != std::string_view::npos;
}

bool random_serial(X509 *certificate) {
  unsigned char entropy[16];
  if (RAND_bytes(entropy, sizeof(entropy)) != 1) return false;
  entropy[0] = (entropy[0] & 0x7f) | 0x01; // Positive and nonzero, at most 16 octets.
  std::unique_ptr<BIGNUM, decltype(&BN_free)> number(BN_bin2bn(entropy, sizeof(entropy), nullptr), &BN_free);
  if (!number) return false;
  std::unique_ptr<ASN1_INTEGER, decltype(&ASN1_INTEGER_free)> serial(
      BN_to_ASN1_INTEGER(number.get(), nullptr), &ASN1_INTEGER_free);
  return serial && X509_set_serialNumber(certificate, serial.get()) == 1;
}

bool add_extension(X509 *certificate, int identifier, const char *setting) {
  std::unique_ptr<X509_EXTENSION, decltype(&X509_EXTENSION_free)> entry(
      X509V3_EXT_conf_nid(nullptr, nullptr, identifier, setting), &X509_EXTENSION_free);
  return entry && X509_add_ext(certificate, entry.get(), -1) == 1;
}

std::string pem_text(BIO *bio) {
  char *data = nullptr;
  const auto size = BIO_get_mem_data(bio, &data);
  return size > 0 && data ? std::string(data, static_cast<std::size_t>(size)) : std::string{};
}

std::string tls_error(SSL *ssl, const char *operation) {
  const auto verification = SSL_get_verify_result(ssl);
  if (verification != X509_V_OK)
    return std::string("net: TLS certificate verification failed: ") +
           X509_verify_cert_error_string(verification);
  const char *reason = ERR_reason_error_string(ERR_peek_error());
  std::string message = std::string("net: TLS ") + operation + " failed";
  if (reason) message += std::string(": ") + reason;
  return message;
}

} // namespace

struct ServerContext {
  explicit ServerContext(Context owned) : context(std::move(owned)) {}
  Context context;
};

struct Session {
  Session(int owned, bool inbound) :
      descriptor(owned), server(inbound),
      wanted(inbound ? net_support::ready_readable : net_support::ready_writable) {}
  int descriptor;
  std::unique_ptr<SSL, decltype(&SSL_free)> ssl{nullptr, &SSL_free};
  bool server;
  std::int64_t wanted;
  bool handshake_complete = false;
  bool closing = false;
  bool shutdown_complete = false;
  std::string leaf_pin;
  std::string pending_write;
};

namespace {

Opened make_session(net_support::socket_descriptor descriptor, SSL_CTX *context, bool inbound) {
  auto session = std::make_shared<Session>(descriptor, inbound);
  session->ssl.reset(SSL_new(context));
  if (!session->ssl) return {nullptr, "net: TLS session initialization failed"};
  const auto *method = socket_method();
  BIO *bio = method ? BIO_new(method) : nullptr;
  if (!bio) return {nullptr, "net: TLS socket BIO initialization failed"};
  BIO_set_data(bio, &session->descriptor);
  BIO_set_init(bio, 1);
  SSL *ssl = session->ssl.get();
  SSL_set_bio(ssl, bio, bio);
  if (inbound) SSL_set_accept_state(ssl);
  else SSL_set_connect_state(ssl);
  SSL_set_mode(ssl, SSL_MODE_ENABLE_PARTIAL_WRITE);
  return {std::move(session), {}};
}

bool remember_retry(Session &session, int code) {
  if (code == SSL_ERROR_WANT_READ) session.wanted = net_support::ready_readable;
  else if (code == SSL_ERROR_WANT_WRITE) session.wanted = net_support::ready_writable;
  else session.wanted = 0;
  return session.wanted != 0;
}

} // namespace

static Opened begin_client(net_support::socket_descriptor descriptor, const std::string &peer,
                           const std::string &ca_file, const std::string &leaf_pin) {
  in_addr ipv4{};
  in6_addr ipv6{};
  if (peer.find('\0') != std::string::npos)
    return {nullptr, "net: TLS peer identity contains a NUL byte"};
  const bool ip = ::inet_pton(AF_INET, peer.c_str(), &ipv4) == 1 ||
                  ::inet_pton(AF_INET6, peer.c_str(), &ipv6) == 1;
  if (!ip && !dns_name(peer)) return {nullptr, "net: TLS requires a DNS name or numeric IP identity"};

  ERR_clear_error();
  auto context = open_context(TLS_client_method());
  if (!context) return {nullptr, "net: TLS client context initialization failed"};
  if (leaf_pin.empty()) {
    SSL_CTX_set_verify(context.get(), SSL_VERIFY_PEER, nullptr);
    if (!use_trust(context.get(), ca_file))
      return {nullptr, "net: TLS could not load the configured trust certificates"};
  } else {
    SSL_CTX_set_verify(context.get(), SSL_VERIFY_NONE, nullptr);
  }

  auto opened = make_session(descriptor, context.get(), false);
  if (!opened.session) return opened;
  SSL *ssl = opened.session->ssl.get();
  if (!leaf_pin.empty()) {
    if (!ip && SSL_set_tlsext_host_name(ssl, peer.c_str()) != 1)
      return {nullptr, "net: TLS server name configuration failed"};
    opened.session->leaf_pin = leaf_pin;
    return opened;
  }
  auto *parameters = SSL_get0_param(ssl);
  if (ip) {
    if (X509_VERIFY_PARAM_set1_ip_asc(parameters, peer.c_str()) != 1)
      return {nullptr, "net: TLS IP verification configuration failed"};
  } else {
    X509_VERIFY_PARAM_set_hostflags(parameters, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS |
                                                   X509_CHECK_FLAG_NEVER_CHECK_SUBJECT);
    if (SSL_set1_host(ssl, peer.c_str()) != 1 || SSL_set_tlsext_host_name(ssl, peer.c_str()) != 1)
      return {nullptr, "net: TLS hostname verification configuration failed"};
  }
  return opened;
}

Opened begin(net_support::socket_descriptor descriptor, const std::string &peer,
             const std::string &ca_file) {
  return begin_client(descriptor, peer, ca_file, {});
}

Opened begin_pinned(net_support::socket_descriptor descriptor, const std::string &peer,
                    const std::string &leaf_pin) {
  if (!valid_leaf_pin(leaf_pin)) return {nullptr, "net: invalid SHA-256 TLS leaf pin"};
  return begin_client(descriptor, peer, {}, leaf_pin);
}

ServerIdentity configure_server(std::string_view certificate_chain, std::string_view private_key) {
  if (!bounded_pem(certificate_chain, max_server_chain_bytes) ||
      !bounded_pem(private_key, max_server_key_bytes))
    return {nullptr, "net: TLS server identity must contain bounded certificate and private key PEM"};
  ERR_clear_error();
  auto context = open_context(TLS_server_method());
  if (!context) return {nullptr, "net: TLS server context initialization failed"};
  SSL_CTX_set_session_cache_mode(context.get(), SSL_SESS_CACHE_OFF);
  SSL_CTX_set_options(context.get(), SSL_OP_NO_TICKET);
  if (SSL_CTX_set_num_tickets(context.get(), 0) != 1)
    return {nullptr, "net: TLS server context initialization failed"};
  if (!use_server_chain(context.get(), certificate_chain))
    return {nullptr, "net: TLS server certificate chain is invalid"};
  if (!use_server_key(context.get(), private_key))
    return {nullptr, "net: TLS server private key could not be loaded or does not match the certificate"};
  return {std::make_shared<ServerContext>(std::move(context)), {}};
}

PemIdentity make_self_signed_server_identity(std::string_view common_name, std::int64_t valid_days) {
  if (common_name.empty() || common_name.size() > 128 || valid_days < 1 || valid_days > 3660 ||
      std::any_of(common_name.begin(), common_name.end(), [](unsigned char byte) {
        return byte < 32 || byte == 127;
      }))
    return {{}, {}, {}, "net: expected a server common name and validity between 1 and 3660 days"};
  const auto failure = [] { return PemIdentity{{}, {}, {}, "net: could not generate a private TLS server identity"}; };
  ERR_clear_error();
  std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(
      EVP_PKEY_Q_keygen(nullptr, nullptr, "EC", "prime256v1"), &EVP_PKEY_free);
  std::unique_ptr<X509, decltype(&X509_free)> cert(X509_new(), &X509_free);
  if (!key || !cert || X509_set_version(cert.get(), 2) != 1 || !random_serial(cert.get()) ||
      !X509_gmtime_adj(X509_getm_notBefore(cert.get()), -300) ||
      !X509_time_adj_ex(X509_getm_notAfter(cert.get()), static_cast<int>(valid_days), 0, nullptr) ||
      X509_set_pubkey(cert.get(), key.get()) != 1)
    return failure();
  auto *subject = X509_get_subject_name(cert.get());
  if (!subject || X509_NAME_add_entry_by_txt(subject, "CN", MBSTRING_UTF8,
          reinterpret_cast<const unsigned char *>(common_name.data()), static_cast<int>(common_name.size()), -1, 0) != 1 ||
      X509_set_issuer_name(cert.get(), subject) != 1 ||
      !add_extension(cert.get(), NID_basic_constraints, "critical,CA:FALSE") ||
      !add_extension(cert.get(), NID_key_usage, "digitalSignature,keyAgreement") ||
      !add_extension(cert.get(), NID_ext_key_usage, "serverAuth") ||
      X509_sign(cert.get(), key.get(), EVP_sha256()) <= 0)
    return failure();

  std::unique_ptr<BIO, decltype(&BIO_free)> cert_pem(BIO_new(BIO_s_mem()), &BIO_free);
  std::unique_ptr<BIO, decltype(&BIO_free)> key_pem(BIO_new(BIO_s_mem()), &BIO_free);
  if (!cert_pem || !key_pem || PEM_write_bio_X509(cert_pem.get(), cert.get()) != 1 ||
      PEM_write_bio_PrivateKey(key_pem.get(), key.get(), nullptr, nullptr, 0, nullptr, nullptr) != 1)
    return failure();
  auto certificate = pem_text(cert_pem.get());
  auto private_key = pem_text(key_pem.get());
  auto pin = pin_of(cert.get());
  if (certificate.empty() || private_key.empty() || pin.empty()) return failure();
  return {std::move(certificate), std::move(private_key), std::move(pin), {}};
}

CertificatePin certificate_pin(std::string_view certificate_chain) {
  const auto invalid = [] { return CertificatePin{{}, "net: invalid TLS leaf certificate PEM"}; };
  if (!bounded_pem(certificate_chain, max_server_chain_bytes)) return invalid();
  ERR_clear_error();
  std::unique_ptr<BIO, decltype(&BIO_free)> bio(
      BIO_new_mem_buf(certificate_chain.data(), static_cast<int>(certificate_chain.size())), &BIO_free);
  if (!bio) return invalid();
  std::unique_ptr<X509, decltype(&X509_free)> leaf(
      PEM_read_bio_X509(bio.get(), nullptr, no_password, nullptr), &X509_free);
  auto pin = pin_of(leaf.get());
  if (pin.empty()) return invalid();
  return {std::move(pin), {}};
}

CertificatePin validated_server_pin(std::string_view certificate_chain, std::string_view private_key) {
  auto configured = configure_server(certificate_chain, private_key);
  if (!configured.context) return {{}, std::move(configured.error)};
  auto pin = pin_of(SSL_CTX_get0_certificate(configured.context->context.get()));
  if (pin.empty()) return {{}, "net: could not identify the TLS leaf certificate"};
  return {std::move(pin), {}};
}

Opened begin_server(net_support::socket_descriptor descriptor, const ServerContext &context) {
  ERR_clear_error();
  return make_session(descriptor, context.context.get(), true);
}

net_support::ConnectProgress poll(Session &session) {
  if (session.handshake_complete) return {true, {}};
  SSL *ssl = session.ssl.get();
  ERR_clear_error();
  const int accepted = SSL_do_handshake(ssl);
  if (accepted == 1) {
    if (!session.server) {
      const auto *leaf = SSL_get0_peer_certificate(ssl);
      if (session.leaf_pin.empty()) {
        if (!leaf || SSL_get_verify_result(ssl) != X509_V_OK)
          return {false, "net: TLS peer did not present a verified certificate"};
      } else {
        const auto actual = pin_of(leaf);
        if (actual.size() != session.leaf_pin.size() ||
            CRYPTO_memcmp(actual.data(), session.leaf_pin.data(), actual.size()) != 0)
          return {false, "net: TLS peer certificate does not match the expected pin"};
      }
    }
    session.handshake_complete = true;
    session.wanted = 0;
    return {true, {}};
  }
  if (remember_retry(session, SSL_get_error(ssl, accepted))) return {};
  return {false, tls_error(ssl, "handshake")};
}

std::int64_t interest(const Session &session) { return session.wanted; }

bool buffered_read(const Session &session) {
  return session.handshake_complete && !session.closing && session.pending_write.empty() &&
         SSL_pending(session.ssl.get()) > 0;
}

net_support::ConnectProgress shutdown(Session &session) {
  if (!session.handshake_complete || !session.pending_write.empty())
    return {false, "net: finish the pending TLS handshake or write before shutdown"};
  if (session.shutdown_complete) return {true, {}};
  session.closing = true;
  SSL *ssl = session.ssl.get();
  ERR_clear_error();
  const int result = SSL_shutdown(ssl);
  if (result == 1) {
    session.shutdown_complete = true;
    session.wanted = 0;
    return {true, {}};
  }
  if (result == 0) {
    session.wanted = net_support::ready_readable;
    return {};
  }
  if (remember_retry(session, SSL_get_error(ssl, result))) return {};
  return {false, tls_error(ssl, "shutdown")};
}

net_support::Transferred receive(Session &session, std::int64_t wanted) {
  net_support::Transferred received;
  if (!session.handshake_complete) {
    received.error = "net: poll the pending TLS handshake before receiving";
    return received;
  }
  if (session.closing) {
    received.error = "net: poll TLS shutdown before closing the stream";
    return received;
  }
  if (!session.pending_write.empty()) {
    received.error = "net: a pending TLS write must complete before receiving";
    return received;
  }
  if (wanted < 1) {
    received.error = "net: a TLS read must ask for at least one byte";
    return received;
  }
  std::string bytes(static_cast<std::size_t>(std::min<std::int64_t>(wanted, max_transfer)), '\0');
  std::size_t count = 0;
  SSL *ssl = session.ssl.get();
  ERR_clear_error();
  const int read = SSL_read_ex(ssl, bytes.data(), bytes.size(), &count);
  if (read == 1) {
    session.wanted = 0;
    bytes.resize(count);
    received.data = std::move(bytes);
    received.count = static_cast<std::int64_t>(count);
    return received;
  }
  const int code = SSL_get_error(ssl, read);
  if (remember_retry(session, code)) received.would_block = true;
  else if (code == SSL_ERROR_ZERO_RETURN) received.closed = true;
  else received.error = tls_error(ssl, "read");
  return received;
}

net_support::Transferred send_some(Session &session, const std::string &data, std::size_t offset) {
  net_support::Transferred sent;
  if (!session.handshake_complete) {
    sent.error = "net: poll the pending TLS handshake before sending";
    return sent;
  }
  if (session.closing) {
    sent.error = "net: cannot send data after TLS shutdown starts";
    return sent;
  }
  if (offset > data.size()) {
    sent.error = "net: TLS write offset exceeds the data length";
    return sent;
  }
  const std::string_view chunk = std::string_view(data).substr(offset, max_transfer);
  // SSL_write_ex requires identical data and buffer address after WANT_*. Keep
  // one bounded owned copy until OpenSSL consumes it.
  if (session.pending_write.empty()) {
    if (chunk.empty()) return sent;
    session.pending_write.assign(chunk);
  } else if (session.pending_write != chunk) {
    sent.error = "net: retry a pending TLS write with the same bytes";
    return sent;
  }
  std::size_t count = 0;
  SSL *ssl = session.ssl.get();
  ERR_clear_error();
  const int written = SSL_write_ex(ssl, session.pending_write.data(), session.pending_write.size(), &count);
  if (written == 1) {
    session.wanted = 0;
    session.pending_write.clear();
    sent.count = static_cast<std::int64_t>(count);
    return sent;
  }
  if (remember_retry(session, SSL_get_error(ssl, written))) sent.would_block = true;
  else sent.error = tls_error(ssl, "write");
  return sent;
}

} // namespace ny::tls_support

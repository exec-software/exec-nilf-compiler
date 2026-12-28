#ifndef NIL_NET_INTERFACES_HPP
#define NIL_NET_INTERFACES_HPP

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <tuple>
#include <vector>

#if defined(__linux__) || defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#endif

namespace ny::net_support {

struct InterfaceAddress {
  std::string name;
  std::string address;
  int family = 0;
  bool up = false;
  bool loopback = false;
  std::uint32_t scope_id = 0;

  auto order() const { return std::tie(loopback, name, family, address, scope_id, up); }
};

struct InterfaceAddresses {
  std::vector<InterfaceAddress> addresses;
  std::string error;
};

inline InterfaceAddresses local_interface_addresses() {
#if defined(__linux__) || defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
  constexpr std::size_t maximum_addresses = 4096;
  ifaddrs *raw = nullptr;
  if (::getifaddrs(&raw) != 0)
    return {{}, "net.local_interface_addresses: could not read assigned network addresses"};
  std::unique_ptr<ifaddrs, decltype(&::freeifaddrs)> interfaces(raw, ::freeifaddrs);
  InterfaceAddresses result;
  for (auto *interface = interfaces.get(); interface; interface = interface->ifa_next) {
    if (!interface->ifa_addr || !interface->ifa_name || !*interface->ifa_name) continue;
    const auto family = interface->ifa_addr->sa_family;
    const void *bytes = nullptr;
    std::uint32_t scope_id = 0;
    if (family == AF_INET) {
      const auto *address = reinterpret_cast<const sockaddr_in *>(interface->ifa_addr);
      bytes = &address->sin_addr;
    } else if (family == AF_INET6) {
      const auto *address = reinterpret_cast<const sockaddr_in6 *>(interface->ifa_addr);
      bytes = &address->sin6_addr;
      scope_id = address->sin6_scope_id;
    } else {
      continue;
    }
    char numeric[INET6_ADDRSTRLEN] {};
    if (!::inet_ntop(family, bytes, numeric, sizeof(numeric)))
      return {{}, "net.local_interface_addresses: could not format an assigned network address"};
    if (result.addresses.size() == maximum_addresses)
      return {{}, "net.local_interface_addresses: too many assigned network addresses"};
    const auto flags = interface->ifa_flags;
    result.addresses.push_back({interface->ifa_name, numeric, family == AF_INET ? 4 : 6,
                                (flags & IFF_UP) != 0, (flags & IFF_LOOPBACK) != 0, scope_id});
  }
  auto &addresses = result.addresses;
  std::sort(addresses.begin(), addresses.end(), [](const auto &left, const auto &right) {
    return left.order() < right.order();
  });
  addresses.erase(std::unique(addresses.begin(), addresses.end(), [](const auto &left, const auto &right) {
    return left.order() == right.order();
  }), addresses.end());
  return result;
#else
  return {{}, "net.local_interface_addresses: interface discovery is unavailable on this platform"};
#endif
}

} // namespace ny::net_support

#endif

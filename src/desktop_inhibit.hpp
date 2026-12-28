#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace ny::desktop_inhibit {

struct Lease;
constexpr unsigned maximum_leases = 16;

struct Request {
  std::shared_ptr<Lease> lease;
  std::string error;
};

std::int64_t next_ticket() noexcept;
Request begin(std::string_view application, std::string_view reason);
const char *status(const Lease &lease) noexcept;
void release(Lease &lease) noexcept;

} // namespace ny::desktop_inhibit

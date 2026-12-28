#pragma once

#include <string>
#include <string_view>

namespace ny::net_idna {

struct Conversion {
    std::string domain;
    const char* error = nullptr;
};

Conversion convert_domain(std::string_view domain, bool unicode);

}  // namespace ny::net_idna

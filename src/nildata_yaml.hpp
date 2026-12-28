#pragma once

#include "../../common/strict_json.hpp"

namespace nil::data {
detail::json decode_yaml(const std::string &source);
}

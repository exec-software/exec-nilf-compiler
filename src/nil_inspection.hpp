#pragma once

#include <cstdint>
#include <iosfwd>
#include <memory>

namespace ny {
struct nil_module;

// Inspection retains binary libraries and accepts legacy MIL headers. The
// executable/assembly reader keeps its existing format requirements.
std::unique_ptr<nil_module> parseBinaryNilInspection(std::istream &input,
                                                    std::uint32_t &version,
                                                    std::uint32_t &flags);
}

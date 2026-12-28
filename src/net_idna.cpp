#include "net_idna.hpp"

#ifdef NIL_ENABLE_ICU_IDNA
#include <unicode/uidna.h>

#include <array>
#include <memory>
#endif

namespace ny::net_idna {
Conversion convert_domain(std::string_view domain, bool unicode) {
    constexpr auto invalid = "Invalid internationalized domain name.";
    constexpr auto unavailable = "Internationalized domain conversion is unavailable in this interpreter.";
    constexpr std::size_t maximum_input = 1024;
    if (domain.empty() || domain.size() > maximum_input || domain.find('\0') != std::string_view::npos) {
        return {{}, invalid};
    }
#ifdef NIL_ENABLE_ICU_IDNA
    // Host syntax and Unicode context checks only. ICU does not resolve names.
    static const auto mapper = [] {
        UErrorCode error = U_ZERO_ERROR;
        auto* instance = uidna_openUTS46(UIDNA_USE_STD3_RULES | UIDNA_CHECK_BIDI | UIDNA_CHECK_CONTEXTJ |
                                            UIDNA_NONTRANSITIONAL_TO_ASCII | UIDNA_NONTRANSITIONAL_TO_UNICODE,
                                        &error);
        std::unique_ptr<UIDNA, decltype(&uidna_close)> result{instance, uidna_close};
        if (U_FAILURE(error)) result.reset();
        return result;
    }();
    if (!mapper) return {{}, unavailable};

    // A DNS presentation name is 253 octets, excluding a final root dot.
    std::array<char, 255> ascii{};
    UIDNAInfo info = UIDNA_INFO_INITIALIZER;
    UErrorCode error = U_ZERO_ERROR;
    const auto length = uidna_nameToASCII_UTF8(mapper.get(), domain.data(), static_cast<int32_t>(domain.size()),
                                               ascii.data(), static_cast<int32_t>(ascii.size()), &info, &error);
    if (U_FAILURE(error) || info.errors != 0 || length <= 0 || static_cast<std::size_t>(length) >= ascii.size()) {
        return {{}, invalid};
    }
    if (!unicode) return {std::string(ascii.data(), length), nullptr};

    std::array<char, maximum_input + 1> decoded{};
    info = UIDNA_INFO_INITIALIZER;
    error = U_ZERO_ERROR;
    const auto width = uidna_nameToUnicodeUTF8(mapper.get(), ascii.data(), length,
                                               decoded.data(), static_cast<int32_t>(decoded.size()), &info, &error);
    if (U_FAILURE(error) || info.errors != 0 || width <= 0 || static_cast<std::size_t>(width) >= decoded.size()) {
        return {{}, invalid};
    }
    return {std::string(decoded.data(), width), nullptr};
#else
    (void)unicode;
    return {{}, unavailable};
#endif
}
}  // namespace ny::net_idna

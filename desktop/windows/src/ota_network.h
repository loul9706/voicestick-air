#pragma once

#include <cstdint>

namespace voicestick {

// IPv4 addresses in host byte order. Ignore default routes and host-only /32s.
constexpr bool OtaSubnetMatches(std::uint32_t local, std::uint32_t device, unsigned prefix) {
    if (prefix == 0 || prefix >= 32 || local == device) return false;
    if (device == 0 || device >> 24 == 127 || device >> 24 >= 224) return false;
    return ((local ^ device) >> (32 - prefix)) == 0;
}

} // namespace voicestick

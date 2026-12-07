#pragma once

#include <cstdint>
#include <span>
#include <string>

namespace amidisk {

// MD5 (RFC 1321) as a hex string, for `cp --checksum`.
std::string md5_hex(std::span<const uint8_t> data);

} // namespace amidisk

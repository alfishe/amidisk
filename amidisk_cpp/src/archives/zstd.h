// Zstandard (RFC 8878) decoding, for qcow2 and CHD images.
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace amidisk {

// The first `size` bytes of output; what follows in `in` is ignored. Throws
// std::runtime_error on damaged data, on a frame that holds more, and when a
// dictionary is needed.
std::vector<uint8_t> unzstd(std::span<const uint8_t> in, size_t size);

uint64_t xxh64(std::span<const uint8_t> data);

}  // namespace amidisk

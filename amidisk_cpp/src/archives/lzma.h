// Raw LZMA decoding (no header), for CHD images.
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace amidisk {

// Exactly `size` bytes with the usual parameters lc=3, lp=0, pb=2. Throws
// std::runtime_error on damaged data.
std::vector<uint8_t> unlzma_raw(std::span<const uint8_t> in, size_t size);

}  // namespace amidisk

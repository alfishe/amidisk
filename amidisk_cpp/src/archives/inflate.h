// DEFLATE (RFC 1951) and gzip (RFC 1952) decoding, for zip and tar.gz sources.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>

namespace amidisk {

using ByteSink = std::function<void(std::span<const uint8_t>)>;

// Decodes one DEFLATE stream and returns the number of input bytes it used.
// Throws std::runtime_error on damaged data or when the output exceeds `limit`.
size_t inflate_raw(std::span<const uint8_t> in, const ByteSink& sink, uint64_t limit);

// Decodes a gzip file (all of its members) and verifies the checksums.
void gunzip(std::span<const uint8_t> in, const ByteSink& sink, uint64_t limit = UINT64_MAX);

// CRC-32 as used by zip and gzip; pass the previous value to continue.
uint32_t crc32(std::span<const uint8_t> data, uint32_t crc = 0);

}  // namespace amidisk

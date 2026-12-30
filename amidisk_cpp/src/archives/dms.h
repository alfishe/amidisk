// DMS (Disk Masher System) floppy archives, all packing modes.
#pragma once

#include <cstdint>
#include <span>
#include <vector>

namespace amidisk {

uint16_t dms_crc16(std::span<const uint8_t> data);

// The content of the disk. Throws std::runtime_error if the file is damaged,
// encrypted or does not hold a whole disk.
std::vector<uint8_t> undms(std::span<const uint8_t> data);

}  // namespace amidisk

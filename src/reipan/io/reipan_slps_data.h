#ifndef REIPAN_SLPS_DATA_H
#define REIPAN_SLPS_DATA_H

#ifdef REIPAN_SLPS_25544_CHS

#include <cstdint>
#include <string_view>

namespace ReiPanSlpsData
{
inline constexpr uint64_t kArchiveDirectorySize = 2711576576ull;
inline constexpr uint64_t kArchiveSize = 2731259904ull;

// Convert the verified Japanese catalog and support files in memory once.
bool Mount(const char *catalog, const char *archive, const char *boot);
const char *Resolve(std::string_view relative);
}

#endif
#endif

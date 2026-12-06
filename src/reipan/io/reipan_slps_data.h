#ifndef REIPAN_SLPS_DATA_H
#define REIPAN_SLPS_DATA_H

#ifdef REIPAN_SLPS_25544_CHS

#include <cstdint>
#include <string_view>

namespace ReiPanSlpsData
{
struct FileRegion
{
    const char *path;
    uint64_t offset;
    uint64_t size;
};

// Read the same data for either a startup check or an active mount.
bool Load(const FileRegion &catalog, const FileRegion &archive,
          const FileRegion &boot, bool mount, uint64_t *archiveUsed = nullptr);
const char *Resolve(std::string_view relative);
}

#endif
#endif

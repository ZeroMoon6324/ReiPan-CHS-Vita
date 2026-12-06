#include "reipan_slps_data.h"

#ifdef REIPAN_SLPS_25544_CHS

#include "reipan_file.h"
#include "graphics/graph2d/font.h"
#include "graphics/graph2d/message.h"
#include "graphics/graph2d/message_data.h"
#include "system/eeiop/cddat.h"
#include "system/encodes/cmp.h"

#include <SDL3/SDL_log.h>
#include <SDL3/SDL_stdinc.h>
#include <zlib.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <initializer_list>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace ReiPanSlpsData
{
namespace
{
using Bytes = std::vector<uint8_t>;

constexpr uint32_t kMissing = 0xffffffff;
constexpr uint64_t kSectorSize = 2048;
constexpr size_t kNativeCount = 7324;
constexpr size_t kFontId = 2640;
constexpr size_t kMessageId = 2646;
constexpr size_t kSubtitleId = 3730;
constexpr size_t kMetadataLimit = 16u << 20;

struct CatalogRange
{
    uint16_t host;
    uint16_t native;
    uint16_t count;
};

constexpr CatalogRange kCatalogRanges[] = {
#include "reipan_slps_catalog.inc"
};

struct File
{
    const char *folder = "";
    const char *name = "";
    uint32_t size = kMissing;
    uint32_t stored = 0xfffffffe;
    uint32_t sector = kMissing;
    uint8_t label = 0;

    uint64_t Offset() const { return sector * kSectorSize; }
};

constexpr const char *kPaths[] = {
    "ZERO3.FHD",
    "font_widths.bin",
    "bin/data/2ddata/b2d/reipan_caption.b2d",
    "bin/data/msg/reipan_msg.obj",
    "bin/data/subtitle/reipan_subtitle.obj",
};

constexpr const char *kVirtualPaths[] = {
    "slps:/ZERO3.FHD",
    "slps:/font_widths.bin",
    "slps:/reipan_caption.b2d",
    "slps:/reipan_msg.obj",
    "slps:/reipan_subtitle.obj",
};

std::array<Bytes, 5> mounted;

uint32_t ReadWord(const Bytes &bytes, size_t at)
{
    return uint32_t(bytes[at]) | (uint32_t(bytes[at + 1]) << 8) |
           (uint32_t(bytes[at + 2]) << 16) | (uint32_t(bytes[at + 3]) << 24);
}

void WriteWord(Bytes &bytes, size_t at, uint32_t value)
{
    for (int i = 0; i < 4; ++i)
        bytes[at + i] = uint8_t(value >> (i * 8));
}

void AppendWords(Bytes &bytes, std::initializer_list<uint32_t> words)
{
    size_t at = bytes.size();
    bytes.resize(at + words.size() * 4);
    for (uint32_t word : words)
    {
        WriteWord(bytes, at, word);
        at += 4;
    }
}

void Pad(Bytes &bytes, size_t alignment)
{
    bytes.resize((bytes.size() + alignment - 1) & ~(alignment - 1));
}

bool Fits(uint64_t size, uint64_t offset, uint64_t length)
{
    return offset <= size && length <= size - offset;
}

Bytes ReadRegion(const FileRegion &region, uint64_t offset, uint64_t size, size_t limit)
{
    if (size == 0 || size > limit || !Fits(region.size, offset, size))
        return {};
    Bytes bytes(static_cast<size_t>(size));
    if (!ReiPan_FileReadAt(region.path, region.offset + offset, bytes.data(), bytes.size()))
        return {};
    return bytes;
}

Bytes ReadMember(const FileRegion &archive, const File &file, size_t limit)
{
    if (file.size == 0 || file.size > limit)
        return {};
    const uint32_t stored = file.stored >> 1;
    if ((file.stored & 1) == 0)
        return stored >= file.size ? ReadRegion(archive, file.Offset(), file.size, limit) : Bytes{};

    Bytes packed = ReadRegion(archive, file.Offset(), stored, kMetadataLimit);
    if (packed.size() < sizeof(CMP_HEADER) || ReadWord(packed, 0) != file.size)
        return {};
    Bytes result(file.size);
    if (CMP_Decode(reinterpret_cast<const CMP_HEADER *>(packed.data()), packed.size(),
                   result.data(), result.size()) != static_cast<int>(file.size))
        return {};
    return result;
}

void RefineMessageWording(Bytes &messages)
{
    struct Edit
    {
        size_t offset;
        std::string_view original;
        std::string_view revised;
    };

    // Native message suffixes for the checked Chinese MSG_OBJ. Shorten only
    // within a message, keeping the table, line breaks and control codes intact.
    constexpr Edit edits[] = {
        // Film description used in the item and Camera Obscura menus.
        {0x24170,
         "\xf0\xca\x7d\xf4\x34\xf1\x27\xf2\x6d\xf1\xc5\x54\xf0\xb2\x75\x53\xfe"
         "\x5c\x5b\x5f\xf1\x9a\xf4\x04\xf3\x6e\x54\xf3\x09\xf1\x4d\x67\xf1\xc5\x53\xff",
         "\xf1\x0f\x5c\xf2\x80\xf1\x27\xf2\x6d\xf1\xc5\x54\xf0\xb2\x75\x53\xfe"
         "\xf3\x09\xf1\x4d\x67\xf1\xc5\x5f\xf1\x9a\x53\xff"},
        {0x29a01,
         "\xf0\xca\x7d\xf4\x34\xf1\x27\xf2\x6d\xf1\xc5\x54\xf0\xb2\x75\x53\xfe"
         "\x5c\x5b\x5f\xf1\x9a\xf4\x04\xf3\x6e\x54\xf3\x09\xf1\x4d\x67\xf1\xc5\x53\xff",
         "\xf1\x0f\x5c\xf2\x80\xf1\x27\xf2\x6d\xf1\xc5\x54\xf0\xb2\x75\x53\xfe"
         "\xf3\x09\xf1\x4d\x67\xf1\xc5\x5f\xf1\x9a\x53\xff"},

        // Item descriptions and prompts, groups 0x55 and 0x61.
        {0x24229,  // 磨得像镜子一样的石头。 / 体力耗尽时，可免除一次死亡。
         "\x6e\xf2\x66\x54\x7f\xf1\x09\x6c\x5d\x7b\x54\xf1\xca\xf1\x0e\x53\xfe"
         "\x5d\xf3\x98\xf2\x8d\xf1\xc5\xf3\x8e\xf3\x58\x91\x63\x6a\xf0\x51\xf3\xbe\xf4\x1e\xf3\x89\xf1\x6d\xf4\xb3\x53\xff",
         "\xf0\x14\xf3\x82\x7f\xf1\x09\x6c\x5d\x7b\x54\xf1\xca\xf1\x0e\x53\xfe"
         "\xf2\x8d\xf6\xb9\xf7\x32\xf0\x85\x91\x55\x63\xf7\x3a\xf3\x09\x5d\xf3\x89\xf1\x6d\xf4\xb3\x53\xff"},
        {0x24257,  // Flashlight.
         "\xf1\x7b\xf1\x7c\x8f\xf2\x1f\x54\xf2\x82\xf0\x3b\xf6\x66\x53\xfe"
         "\xf3\x1d\xf3\x1e\x59\x59\xf5\x8f\xf3\x66\x99\x54\xf1\x7b\xf1\x7c\xf1\xce\x56\xf3\x81\x55\x9b\xf1\xa7\xf6\x20\x99\x53\xff",
         "\xf1\x7b\xf2\x1f\x54\xf2\x82\xf0\x3b\xf6\x66\x53\xfe"
         "\xf2\x3f\x98\x99\x54\xf2\x82\xf0\x3b\xf6\x66\x55\xf1\x7b\xf1\xce\x55\xf1\xa7\xf6\x20\x99\x53\xff"},
        {0x24299,  // 和梦中见到的射影机一样， / 这部老相机已经坏了。
         "\x6d\x57\xf1\x6e\x5f\xf2\xb9\x65\x54\x4e\xf1\x9e\x90\x85\x4f\x59\xf3\x3d\x7b\xfe"
         "\x8f\xf1\x48\x54\x7e\xf2\x1c\x85\x53\x83\x57\xa4\xf2\x88\xc6\xf0\xad\x56\x53\xff",
         "\x6d\xf1\x6e\x5f\xf2\xb9\x65\x54\xf1\x9e\x90\x85\x5d\x7b\x55\xfe"
         "\x71\xf3\xaf\xf1\x48\xf2\x1c\x85\xf2\x9e\xf2\x9f\xc6\x56\x53\xff"},
        {0x242c1,  // Candle.
         "\xf3\x18\xf0\xc6\x56\xf2\x18\xf0\xa7\x68\x7b\xf0\xa9\xf0\xaa\x54\xf0\xab\xf0\xac\xf1\xc2\x53\xfe"
         "\x5d\xf1\x1a\x91\x72\x55\x63\x6a\xf1\xb5\xf3\x09\xf2\xc8\xf0\xcd\x54\xf2\x79\xf2\x7a\x53\xff",
         "\xf1\x0f\xf2\x18\xf0\xa7\xf0\xa9\xf0\xaa\x54\xf0\xab\xf0\xac\xf1\xc2\x53\xfe"
         "\x67\x57\x5d\xf3\x53\x91\x72\xf2\x9b\xf1\xb5\xcc\xf2\xc8\xf0\xcd\x54\xf2\x79\xf2\x7a\x53\xff"},
        {0x242f0,
         "\xf3\x18\xf0\xc6\x56\xf2\x18\xf0\xa7\x68\x7b\xf0\xa9\xf0\xaa\x54\xf0\xab\xf0\xac\xf1\xc2\x53\xfe"
         "\x5d\xf1\x1a\x91\x72\x55\x63\x6a\xf1\xb5\xf3\x09\xf2\xc8\xf0\xcd\x54\xf2\x79\xf2\x7a\x53\xff",
         "\xf1\x0f\xf2\x18\xf0\xa7\xf0\xa9\xf0\xaa\x54\xf0\xab\xf0\xac\xf1\xc2\x53\xfe"
         "\x67\x57\x5d\xf3\x53\x91\x72\xf2\x9b\xf1\xb5\xcc\xf2\xc8\xf0\xcd\x54\xf2\x79\xf2\x7a\x53\xff"},
        {0x2431f,  // Old film recovered from the camera.
         "\x77\x4e\xf1\x9e\x90\x85\x4f\xf1\x5c\x70\x76\x54\xfe"
         "\x8f\xf1\x48\xf0\xb2\x75\x53\xf3\x6c\xf0\xc0\x7e\x65\x56\x81\x73\xf0\x9d\x53\xff",
         "\x77\x4e\xf1\x9e\x90\x85\x4f\x6b\xf1\x97\x70\x54\xfe"
         "\xf2\x1f\xf0\xb2\x75\x53\x95\xae\xf2\x1a\x65\x56\x81\x73\xf0\x9e\xff"},
        {0x24342,
         "\xf3\x18\xf0\xc6\x56\xf2\x18\xf0\xa7\x68\x7b\xf0\xa9\xf0\xaa\x54\xf0\xab\xf0\xac\xf1\xc2\x53\xfe"
         "\x5d\xf1\x1a\x91\x72\x55\x63\x6a\xf1\xb5\xf3\x09\xf2\xc8\xf0\xcd\x54\xf2\x79\xf2\x7a\x53\xff",
         "\xf1\x0f\xf2\x18\xf0\xa7\xf0\xa9\xf0\xaa\x54\xf0\xab\xf0\xac\xf1\xc2\x53\xfe"
         "\x67\x57\x5d\xf3\x53\x91\x72\xf2\x9b\xf1\xb5\xcc\xf2\xc8\xf0\xcd\x54\xf2\x79\xf2\x7a\x53\xff"},
        {0x2a36a,  // 装上这卷胶片？
         "\xf0\xca\xf1\x2e\x71\x66\xf0\xb2\x75\xf0\x9d\xf0\x9e\xff",
         "\xf0\xca\xf5\x35\x71\xf3\x15\xf0\xb2\x75\xf0\x9e\xff"},
        {0x2a386,  // 现在用不上这个道具。
         "\x83\x57\xf3\x58\x5c\xf1\x2b\x99\x71\x66\xf0\xc0\xf2\x27\x54\xb5\xf2\x95\x53\xff",
         "\x83\x57\x99\xf3\x5c\xf5\x35\x71\x66\xf0\xc0\xf2\x27\x53\xff"},
        {0x2a39a,  // 这卷胶片已装好。
         "\x71\x66\xf0\xb2\x75\xf2\x9e\xf2\x9f\xf0\xca\xf1\x2e\x56\x53\xff",
         "\x71\xf3\x15\xf0\xb2\x75\xf2\x9e\xf0\xca\x78\x53\xff"},
        {0x2a3ac,  // 没有道具。 Preserve the preceding color control.
         "\xf3\x58\xf3\x9a\x5c\xf0\xc0\xf2\x27\xff",
         "\xf3\x58\x5c\xf0\xc0\xf2\x27\x53\xff"},
        {0x327d1,  // The separate inventory-empty prompt.
         "\xf3\x58\xf3\x9a\x5c\xf0\xc0\xf2\x27\xff",
         "\xf3\x58\x5c\xf0\xc0\xf2\x27\x53\xff"},

        // Album editing tutorial, group 0x59.
        {0x295f2,
         "\xf0\x87\xf0\x44\x57\xf1\x41\xf3\x87\x55\xfe\xf3\x4e\xf3\x4f\xf2\x95\xf3\x50\xf3\x51\x54\xf2\x1c\xf3\x52\x53\xfe\xfe"
         "\x57\x98\xf3\x1f\xf0\xc7\xf2\x1c\xf3\x52\x54\xfe\xf2\x85\xf2\x86\x7c\xf3\x4e\x4e\xf0\xc7\xf2\x8b\x4f\xfe"
         "\xf3\x8a\xf3\x4e\xf3\x4f\xf0\x96\xf0\x44\x98\xf3\x1f\x54\xf2\x1c\xf3\x52\x55\xfe"
         "\xf3\x8a\xf3\x50\xf3\x51\x54\xf2\x85\xf2\x86\x91\xfe\xf3\x4d\xf3\x4e\xf3\x4f\x4e\xf3\x4c\xf1\x97\x4f\xfb\xff",
         "\xf3\x4d\xf0\x44\xf3\x4e\xf3\x4f\xfe\xf2\x95\xf3\x50\xf3\x51\x54\xf2\x1c\xf3\x52\x53\xfe\xfe"
         "\xf2\x95\xf7\x33\xf2\x8b\xf0\xc7\xf2\x1c\xf3\x52\x55\xfe\xf3\x4d\xf3\x4e\xf3\x4f\x4e\xf0\xc7\xf2\x8b\x4f\x53\xfe"
         "\xf2\x95\xf3\x50\xf3\x51\xf2\x9e\x5c\xf2\x1c\xf3\x52\x55\xfe"
         "\xf3\x4d\xf0\x44\xf3\x4e\xf3\x4f\xf0\x8f\xf2\x1c\xf3\x52\x55\xfe\xf3\x8a\xf3\x4e\x4e\xf3\x4c\xf1\x97\x4f\x53\xfb\xff"},

        // Hand-journal and the notes about the case-study tapes.
        {0x268b7,
         "\xf2\x68\x5b\xf1\x31\xf3\x41\x54\x98\xf3\x1f\x5e\xf2\x8d\xf3\x33\xfe\xf1\xb2\x54\xf5\x38\x6c\x53\xfe\xfe"
         "\x77\x62\x80\x63\x6a\xf1\x23\x65\x78\x7f\x59\xfe\xf1\x32\xf2\x94\x54\x88\xf1\x9f\x55\x88\xf3\x0c\x62\xf0\x8a\xfe"
         "\xf1\x37\x5b\x8a\xf2\x2d\x54\xf0\xc4\x7a\xf0\xa8\x54\xf2\xcd\xfe\xf0\x20\x53\xfb"
         "\x71\x66\x86\x72\x63\x67\x59\x5c\x5b\xf3\x20\xfe\xf1\x43\xf0\x0b\x67\x74\xf2\xc0\xfb\xff",
         "\xf2\x68\x5b\xae\xf3\x9b\xf0\xb4\xf3\x1f\x5e\xf3\x33\x54\xfe\xf5\x38\x6c\x53\xfe\xfe"
         "\x77\x62\x80\x63\x6a\xf1\x23\x65\x78\x7f\x59\xfe\xf1\x32\xf2\x94\x54\x88\xf1\x9f\x55\x88\xf3\x0c\x62\xf0\x8a\xfe"
         "\xf1\x37\x5b\x8a\xf2\x2d\x54\xf0\xc4\x7a\xf0\xa8\x54\xf2\xcd\xfe\xf0\x20\x53\xfb"
         "\x71\x66\x86\x72\x63\x67\x59\x5c\x5b\xf3\x20\xfe\xf1\x43\xf0\x0b\x67\x74\xf2\xc0\xfb\xff"},
        {0x2f71f,
         "\xf1\x7a\x6c\x54\xf0\x11\xf0\x26\x5f\x55\x87\x7d\x66\xf1\xa7\xf7\x7d\x54\x61\xf1\x2d\x53\xfe",
         "\xf1\x7a\x6c\x54\xf0\x11\xf0\x26\x6b\x87\x5b\x5d\x66\xf1\xa7\xf7\x7d\x54\x61\xf1\x2d\x53\xfe"},
        {0x1c9b9, "\xf1\xb1\xf0\x2c", "\xf1\x69\xf0\x2c"},
        {0x2f79b, "\xf1\xb1\xf0\x2c", "\xf1\x69\xf0\x2c"},
        {0x08e5e, "\xf1\x69\xf1\x6a", "\xf0\x21\xf1\x6a"},
        {0x0fd8f, "\xf1\x69\xf1\x6a", "\xf0\x21\xf1\x6a"},
        {0x281af, "\xf1\x69\xf1\x6a", "\xf0\x21\xf1\x6a"},
        {0x28243, "\xf1\x69\xf1\x6a", "\xf0\x21\xf1\x6a"},
        {0x284f0,
         "\xf3\x11\x5b\xf2\x6f\xf2\x6f\xc4\xc4\x54\x54\xf1\x13\xf0\xca\xfe\xf3\x1c\x55",
         "\xf3\x11\x5b\x5d\xf2\x17\xf2\x6f\xf2\x6f\xc4\xc4\x54\xf1\x13\xfe\xf0\xc3\x55"},
        {0x28589,
         "\xf3\x11\x5b\xf2\x6f\xf2\x6f\xc4\xc4\x54\x54\xf1\x13\xf0\xca\xfe\xf3\x1c\x55",
         "\xf3\x11\x5b\x5d\xf2\x17\xf2\x6f\xf2\x6f\xc4\xc4\x54\xf1\x13\xfe\xf0\xc3\x55"},
        {0x2861f,
         "\xf3\x11\x5b\xf2\x6f\xf2\x6f\xc4\xc4\x54\x54\xf1\x13\xf0\xca\xfe\xf3\x1c\x55",
         "\xf3\x11\x5b\x5d\xf2\x17\xf2\x6f\xf2\x6f\xc4\xc4\x54\xf1\x13\xfe\xf0\xc3\x55"},

        // Film menu prompts, group 0x67.
        {0x2b066,  // 没有照片。 Preserve the preceding color control.
         "\xf3\x58\xf3\x9a\x5c\x7e\x75\x53\xff",
         "\xf3\x58\x5c\x7e\x75\x53\xff"},
        {0x2b06f,  // 移除这张照片吗？
         "\xf3\x08\xf3\x09\x71\xf0\xb1\x7e\x75\x53\x63\x6a\xf0\x9d\xf0\x9e\xff",
         "\xf3\xbd\xf3\x09\x71\xf0\xb1\x7e\x75\xf0\x9d\xf0\x9e\xff"},
        {0x2b080,  // 这张照片已受保护。 / 请解除保护。
         "\x71\xf0\xb1\x7e\x75\x6e\xf3\x57\xf1\x62\x56\x53\xfe"
         "\xf3\x08\xf3\x09\x91\x55\xf3\x4d\xf1\x36\xf3\x09\xf3\x57\xf1\x62\x53\xff",
         "\x71\xf0\xb1\x7e\x75\xf2\x9e\xf3\x8c\xf3\x57\xf1\x62\x53\xfe"
         "\xf3\x4d\xf1\x36\xf3\x09\xf3\x57\xf1\x62\x53\xff"},

        // Save-point text, group 0x69.
        {0x2b503,
         "\xf0\xb4\xf3\x57\xf1\x89\xff",
         "\xf3\x57\xf1\x89\xff"},
        {0x2b59c,  // 难度
         "\xf3\x6c\xf3\x6d\xf3\x6e\xff",
         "\xf3\x6c\xf3\x6e\xff"},
        {0x2b6bd,
         "\xf0\xb4\x8d\xf0\xb5\xf1\xc7\xff",
         "\xf3\x57\xf1\x89\xf1\xc7\xff"},
        {0x2b6e0,
         "\xf0\xb4\x8d\xf0\xb5\xf1\xc7\xff",
         "\xf3\x57\xf1\x89\xf1\xc7\xff"},
        {0x2b6ec,
         "\xf0\xb4\xf3\x57\xf1\x89\x53\xff",
         "\xf3\x57\xf1\x89\x53\xff"},
        {0x2b707,
         "\xf0\xb4\xf3\x57\xf1\x89\xf1\xc7\xff",
         "\xf3\x57\xf1\x89\xf1\xc7\xff"},
        {0x2b744,
         "\xf0\xb4\xf3\x57\xf1\x89\xf1\xc7\xff",
         "\xf3\x57\xf1\x89\xf1\xc7\xff"},
        {0x2b74d,
         "\xf0\xb4\xf3\x57\xf1\x89\xf0\x9d\xf0\x9e\xff",
         "\xf3\x57\xf1\x89\xf0\x9d\xf0\x9e\xff"},

        // Memory-card and album text, group 0x82 (also used through 0x83).
        {0x32ae2,
         "\xf0\xb4\xf3\x57\xf1\x89\xf0\x9e\xff",
         "\xf3\x57\xf1\x89\xf0\x9e\xff"},
        {0x32b1a,
         "\xf0\xb4\xf3\x57\xf1\x89\x53\x63\x6a\xf0\x9d\xf0\x9e\xff",
         "\xf3\x57\xf1\x89\xf0\x9d\xf0\x9e\xff"},
        {0x32b2c,
         "\xf0\xb4\xf3\x57\xf1\x89\xf0\x9e\xff",
         "\xf3\x57\xf1\x89\xf0\x9e\xff"},
        {0x32b35,
         "\xf1\x3c\x62\x53\x63\x6a\xf0\x9d\xf0\x9e\xff",
         "\xf2\x95\xf1\xce\xf1\x3c\xf0\x9d\xf0\x9e\xff"},
        {0x32bd7,
         "\x98\xf3\x1f\xf3\x62\xf3\x63\xf3\x41\xf3\x42\x53\x63\x6a\xf0\x9d\xf0\x9e\xff",
         "\xf2\x95\xf0\xc7\xf2\x8b\xf3\x62\xf3\x63\xf3\x41\xf3\x42\xf0\x9d\xf0\x9e\xff"},
        {0x32c04,  // Game data creation.
         "\xf1\xbf\x57\x98\xf3\x1f\xf3\x62\xf3\x63\xf3\x41\xf3\x42\x53\xfe"
         "\xf3\x4d\x69\xf2\x95\xf3\xca\x7c\xf3\x4b\x7d\x8d\xf0\xb5\xf3\x4a\x50\x10\x13\x37\x51\x53\xff",
         "\xf1\xbf\x57\xf0\xc7\xf2\x8b\xf3\x62\xf3\x63\xf3\x41\xf3\x42\x53\xfe"
         "\xf3\x4d\x69\xf2\x95\xf3\xca\x7c\x8d\xf0\xb5\xf3\x4a\x50\x10\x13\x37\x51\x53\xff"},
        {0x32c2b,
         "\xf3\x62\xf3\x63\xf3\x41\xf3\x42\x54\x98\xf3\x1f\xf2\x45\xf4\x41\x56\x53\xff",
         "\xf0\xc7\xf2\x8b\xf3\x62\xf3\x63\xf3\x41\xf3\x42\xf2\x45\xf4\x41\x53\xff"},
        {0x32c3e,
         "\xf3\x62\xf3\x63\xf3\x41\xf3\x42\x98\xf3\x1f\x56\x53\xff",
         "\xf3\x57\xf1\x89\xa4\xf3\x1f\x53\xff"},
        {0x32c74,
         "\xf0\xc7\xf2\x8b\x98\xf3\x1f\xf0\x9d\xf0\x9e\xff",
         "\xf2\x95\xf0\xc7\xf2\x8b\xf0\x9d\xf0\x9e\xff"},
        {0x32cab,
         "\x77\xf0\xc7\x98\xf0\x9d\xf0\x9e\xff",
         "\xf1\xce\xf2\x8b\xf0\x9d\xf0\x9e\xff"},
        {0x32d6e,
         "\x98\xf3\x1f\xf2\x1c\xf3\x52\xf3\x41\xf3\x42\x53\x63\x6a\xf0\x9d\xf0\x9e\xff",
         "\xf2\x95\xf0\xc7\xf2\x8b\xf2\x1c\xf3\x52\xf0\x9d\xf0\x9e\xff"},
        {0x32e8b,
         "\xf0\xc7\xf2\x8b\x98\xf3\x1f\xf3\xb7\xf1\x6c\xf3\x41\xf3\x42\x53\x63\x6a\xf0\x9d\xf0\x9e\xff",
         "\xf2\x95\xf3\x57\xf1\x89\xf3\xb7\xf1\x6c\xf3\x41\xf3\x42\xf0\x9d\xf0\x9e\xff"},
        {0x32fbb,
         "\xf0\xb4\xf3\x57\xf1\x89\x54\xf2\x1c\xf3\x52\x53\xff",
         "\xf2\x95\xf3\x57\xf1\x89\x54\xf2\x1c\xf3\x52\x53\xff"},
        {0x32ff3,
         "\x77\xf0\xc7\x98\xf0\x9d\xf0\x9e\xff",
         "\xf1\xce\xf2\x8b\xf0\x9d\xf0\x9e\xff"},
        {0x330e4,
         "\x98\xf3\x1f\x56\xf2\x1c\xf3\x52\xf3\x41\xf3\x42\x53\xff",
         "\xf2\x9e\xf0\xc7\xf2\x8b\xf2\x1c\xf3\x52\x53\xff"},
        {0x330f2,
         "\xf2\x1c\xf3\x52\xf3\x41\xf3\x42\x54\x98\xf3\x1f\xf2\x45\xf4\x41\x56\x53\xff",
         "\xf0\xc7\xf2\x8b\xf2\x1c\xf3\x52\xf2\x45\xf4\x41\x53\xff"},
        {0x3311f,  // Album data creation.
         "\xf1\xbf\x57\x98\xf3\x1f\xf2\x1c\xf3\x52\xf3\x41\xf3\x42\x53\xfe"
         "\xf3\x4d\x69\xf2\x95\xf3\xca\x7c\xf3\x4b\x7d\x8d\xf0\xb5\xf3\x4a\x50\x10\x13\x41\x51\x53\xff",
         "\xf1\xbf\x57\xf0\xc7\xf2\x8b\xf2\x1c\xf3\x52\xf3\x41\xf3\x42\x53\xfe"
         "\xf3\x4d\x69\xf2\x95\xf3\xca\x7c\x8d\xf0\xb5\xf3\x4a\x50\x10\x13\x41\x51\x53\xff"},
        {0x331fc,
         "\x77\xf0\xc7\x98\xf0\x9d\xf0\x9e\xff",
         "\xf1\xce\xf2\x8b\xf0\x9d\xf0\x9e\xff"},
        {0x33230,
         "\x77\xf0\xc7\x98\xf0\x9d\xf0\x9e\xff",
         "\xf1\xce\xf2\x8b\xf0\x9d\xf0\x9e\xff"},
    };
    for (const auto &edit : edits)
    {
        if (edit.offset >= messages.size() || edit.original.size() > messages.size() - edit.offset ||
            edit.revised.size() > edit.original.size())
            continue;
        uint8_t *text = messages.data() + edit.offset;
        if (std::memcmp(text, edit.original.data(), edit.original.size()) == 0)
            std::memcpy(text, edit.revised.data(), edit.revised.size());
    }
}

void RefineDocumentWording(Bytes &messages)
{
    using namespace std::string_view_literals;
    struct Document
    {
        size_t offset;
        size_t original_size;
        std::string_view revised;
    };
    // The input MSG_OBJ is checksum-verified. Replace each text stream in place
    // so its pointer and the original page count still work in both viewers.
    constexpr Document documents[] = {
#include "reipan_slps_documents.inc"
    };
    for (const auto &document : documents)
    {
        if (document.original_size > messages.size() || document.offset > messages.size() - document.original_size ||
            document.revised.size() > document.original_size)
            continue;
        std::memcpy(messages.data() + document.offset, document.revised.data(), document.revised.size());
    }
}

std::vector<File> NativeFiles(const Bytes &catalog)
{
    if (catalog.size() < sizeof(CDDAT_HEADER) || ReadWord(catalog, 0) != CDDAT_FHD_MAGIC ||
        ReadWord(catalog, 4) != 100 || ReadWord(catalog, 0x0c) != kNativeCount)
        return {};
    const uint32_t size = ReadWord(catalog, 8);
    if (size < sizeof(CDDAT_HEADER) || size > catalog.size())
        return {};
    const uint32_t sizes = ReadWord(catalog, 0x10);
    const uint32_t labels = ReadWord(catalog, 0x14);
    const uint32_t stored = ReadWord(catalog, 0x18);
    const uint32_t names = ReadWord(catalog, 0x1c);
    const uint32_t sectors = ReadWord(catalog, 0x20);
    const auto fits = [size](uint32_t offset, size_t length) {
        return offset >= sizeof(CDDAT_HEADER) && Fits(size, offset, length);
    };
    if (!fits(sizes, kNativeCount * 4) || !fits(labels, kNativeCount) ||
        !fits(stored, kNativeCount * 4) || !fits(names, kNativeCount * 8) ||
        !fits(sectors, kNativeCount * 4))
        return {};
    const char *string_data = reinterpret_cast<const char *>(catalog.data());
    std::vector<File> files(kNativeCount);
    for (size_t i = 0; i < files.size(); ++i)
    {
        uint32_t folder = ReadWord(catalog, names + i * 8);
        uint32_t name = ReadWord(catalog, names + i * 8 + 4);
        if (folder >= size || name >= size ||
            std::memchr(string_data + folder, 0, size - folder) == nullptr ||
            std::memchr(string_data + name, 0, size - name) == nullptr)
            return {};
        files[i] = {string_data + folder, string_data + name,
                    ReadWord(catalog, sizes + i * 4), ReadWord(catalog, stored + i * 4),
                    ReadWord(catalog, sectors + i * 4), catalog[labels + i]};
    }
    return files;
}

bool HasCompleteArchive(const FileRegion &archive, const std::vector<File> &files, uint64_t &used)
{
    for (const File &file : files)
    {
        if (file.size == kMissing)
            continue;
        if (!Fits(archive.size, file.Offset(), file.stored >> 1) ||
            ((file.stored & 1) == 0 && (file.stored >> 1) < file.size))
            return false;
        used = std::max(used, file.Offset() + (file.stored >> 1));
    }
    return true;
}

uint16_t ReadHalf(const Bytes &bytes, size_t at)
{
    return uint16_t(bytes[at]) | (uint16_t(bytes[at + 1]) << 8);
}

// The port reads these data tables from the ELF. Resolve their virtual
// addresses through its loadable segments so file offsets can move.
Bytes FontWidths(const Bytes &boot)
{
    if (boot.size() < 52 || std::memcmp(boot.data(), "\x7f" "ELF\x01\x01\x01", 7) != 0 ||
        ReadHalf(boot, 16) != 2 || ReadHalf(boot, 18) != 8)
        return {};
    const uint32_t headers = ReadWord(boot, 28);
    const uint16_t stride = ReadHalf(boot, 42);
    const uint16_t count = ReadHalf(boot, 44);
    if (stride < 32 || !Fits(boot.size(), headers, uint64_t(stride) * count))
        return {};
    const auto offsetFor = [&](uint32_t address, size_t size) -> size_t {
        for (size_t i = 0; i < count; ++i)
        {
            const size_t header = headers + i * stride;
            if (ReadWord(boot, header) != 1)
                continue;
            const uint32_t start = ReadWord(boot, header + 8);
            const uint32_t length = ReadWord(boot, header + 16);
            const uint32_t offset = ReadWord(boot, header + 4);
            if (address >= start && Fits(length, address - start, size) &&
                Fits(boot.size(), offset, length))
                return size_t(offset) + (address - start);
        }
        return boot.size();
    };
    const size_t pointers = offsetFor(0x324c58, FNTDAT_BANK_NUM * 4);
    if (pointers == boot.size())
        return {};
    Bytes widths;
    widths.reserve(FNTDAT_BANK_NUM * FONT_W_NUM);
    for (size_t bank = 0; bank < FNTDAT_BANK_NUM; ++bank)
    {
        const size_t table = offsetFor(ReadWord(boot, pointers + bank * 4), FONT_W_NUM * 4);
        if (table == boot.size())
            return {};
        for (size_t i = 0; i < FONT_W_NUM; ++i)
        {
            const uint32_t value = ReadWord(boot, table + i * 4);
            if (value > 24)
                return {};
            widths.push_back(uint8_t(value));
        }
    }
    return widths;
}

bool HasChineseFont(const Bytes &fonts)
{
    constexpr size_t table = 16;
    constexpr size_t tableEnd = table + FNTDAT_BANK_NUM * 4;
    if (fonts.size() < tableEnd || std::memcmp(fonts.data(), "PK4", 4) != 0 ||
        ReadWord(fonts, 4) != 0 || ReadWord(fonts, 8) != FNTDAT_BANK_NUM)
        return false;
    size_t previousEnd = tableEnd;
    for (size_t bank = 0; bank < FNTDAT_BANK_NUM; ++bank)
    {
        const size_t member = ReadWord(fonts, table + bank * 4);
        if (member < previousEnd || !Fits(fonts.size(), member, 16) ||
            std::memcmp(fonts.data() + member, "TIM2", 4) != 0 ||
            fonts[member + 5] > 1 || ReadHalf(fonts, member + 6) != 1)
            return false;
        const size_t picture = member + (fonts[member + 5] == 0 ? 16 : 128);
        if (!Fits(fonts.size(), picture, 48))
            return false;
        const uint32_t size = ReadWord(fonts, picture);
        const uint32_t palette = ReadWord(fonts, picture + 4);
        const uint32_t image = ReadWord(fonts, picture + 8);
        const uint16_t header = ReadHalf(fonts, picture + 12);
        const uint64_t tex0 = uint64_t(ReadWord(fonts, picture + 28)) << 32 |
                              ReadWord(fonts, picture + 24);
        // Glyph quads address the original banks using the port's TEX0 table.
        if (!Fits(fonts.size(), picture, size) || header < 48 ||
            !Fits(size, header, uint64_t(image) + palette) ||
            image != 512 * 256 / 2 || palette < 64 || ReadHalf(fonts, picture + 14) != 16 ||
            ReadHalf(fonts, picture + 20) != 512 || ReadHalf(fonts, picture + 22) != 256 ||
            tex0 != fntdat[bank].tex0)
            return false;
        previousEnd = picture + size;
    }
    return true;
}

bool HasMessageTable(const Bytes &messages)
{
    if (messages.size() < 0x84 * 4)
        return false;
    const uint32_t table = ReadWord(messages, 0);
    if (table < 0x84 * 4 || table % 4 != 0 || !Fits(messages.size(), table, 4))
        return false;
    std::vector<uint32_t> groups;
    for (size_t at = 0; at < table; at += 4)
    {
        const uint32_t group = ReadWord(messages, at);
        if (group < table || !Fits(messages.size(), group, 4))
            return false;
        groups.push_back(group);
    }
    std::sort(groups.begin(), groups.end());
    groups.erase(std::unique(groups.begin(), groups.end()), groups.end());
    groups.push_back(static_cast<uint32_t>(messages.size()));
    for (size_t i = 0; i + 1 < groups.size(); ++i)
    {
        const uint32_t group = groups[i];
        const uint32_t end = groups[i + 1];
        const uint32_t first = ReadWord(messages, group);
        if (first <= group || first >= end || (first - group) % 4 != 0)
            return false;
        for (uint32_t entry = group; entry < first; entry += 4)
        {
            uint32_t at = ReadWord(messages, entry);
            if (at < first || at >= end)
                return false;
            if (entry + 4 < first && ReadWord(messages, entry + 4) == at)
                continue;
            const uint32_t next = entry + 4 < first ? ReadWord(messages, entry + 4) : end;
            if (next <= at || next > end)
                return false;
            while (at < next && messages[at] != MSG_CODE_END)
            {
                const uint8_t code = messages[at++];
                if (code == MSG_CODE_ARRANGE)
                    at += 2;
                else if ((code >= MSG_CODE_BANK1 && code <= MSG_CODE_BANK9) ||
                         code == MSG_CODE_EXNUM || code == MSG_CODE_COL)
                    ++at;
            }
            if (at >= next)
                return false;
        }
    }
    return true;
}

Bytes CaptionLayout()
{
    Bytes strings;
    Bytes commands;
    const auto label = [&](std::string_view name) {
        AppendWords(commands, {1, 3, uint32_t(strings.size()), 0, 0});
        strings.insert(strings.end(), name.begin(), name.end());
        strings.push_back(0);
    };
    label("_RegistSprite_");
    AppendWords(commands, {7, 8, 1, 0, 0, 0, kMissing, 0, 0, kMissing});
    AppendWords(commands, {2, 1, 0});
    constexpr std::string_view labels = "ABCDEFGHIJKLMNOPQRTUVWXYZ";
    for (const char &name : labels)
    {
        label(std::string_view(&name, 1));
        AppendWords(commands, {2, 1, 0});
    }
    Pad(strings, 4);
    Bytes result;
    AppendWords(result, {0x00643262, 16 + uint32_t(strings.size()), 16, 3 + 2 * uint32_t(labels.size())});
    result.insert(result.end(), strings.begin(), strings.end());
    result.insert(result.end(), commands.begin(), commands.end());
    Pad(result, 16);
    return result;
}

Bytes SubtitleTable(const Bytes &source, const std::vector<File> &native,
                    const std::vector<int> &host_ids)
{
    constexpr int native_counts[] = {10, 40, 9, 7, 99};
    constexpr int host_counts[] = {45, 40, 12, 7, 108};
    Bytes result(20);
    if (source.size() < result.size())
        return {};
    for (size_t kind = 0; kind < std::size(native_counts); ++kind)
    {
        const size_t table = ReadWord(source, kind * 4);
        const size_t end = kind == 4 ? source.size() : ReadWord(source, (kind + 1) * 4);
        const int actual = native_counts[kind];
        const int count = host_counts[kind];
        if (table < 20 || end > source.size() || !Fits(end, table, actual * 4))
            return {};

        const size_t dest_table = result.size();
        WriteWord(result, kind * 4, uint32_t(dest_table));
        result.resize(dest_table + count * 4);
        for (int row = 0; row < actual; ++row)
        {
            const size_t start = ReadWord(source, table + row * 4);
            const size_t next = row + 1 == actual ? end : ReadWord(source, table + (row + 1) * 4);
            if (start < table + actual * 4 || next > end || !Fits(next, start, 8) ||
                (next - start) % 4 != 0)
                return {};

            size_t dest = result.size();
            WriteWord(result, dest_table + row * 4, uint32_t(dest));
            result.insert(result.end(), source.begin() + start, source.begin() + next);
            const unsigned voice = source[start] | (unsigned(source[start + 1]) << 8);
            if (voice >= 0x8000)
                continue;
            if (voice >= native.size() || (native[voice].size != kMissing && host_ids[voice] < 0))
                return {};
            const int mapped = native[voice].size == kMissing ? -1 : host_ids[voice];
            result[dest] = uint8_t(mapped);
            result[dest + 1] = uint8_t(uint16_t(mapped) >> 8);
        }
        if (count > actual)
        {
            const uint32_t blank = uint32_t(result.size());
            AppendWords(result, {kMissing, 0x0000fffd});
            for (int row = actual; row < count; ++row)
                WriteWord(result, dest_table + row * 4, blank);
        }
    }
    Pad(result, 16);
    return result;
}

Bytes WriteCatalog(const std::vector<File> &files)
{
    constexpr uint32_t count = CD_FILE_DAT_NUM;
    constexpr uint32_t sizes = sizeof(CDDAT_HEADER);
    constexpr uint32_t labels = sizes + count * 4;
    constexpr uint32_t stored = labels + ((count + 3) & ~3u);
    constexpr uint32_t names = stored + count * 4;
    constexpr uint32_t sectors = names + count * 8;
    Bytes result(sectors + count * 4);

    std::unordered_map<std::string_view, uint32_t> offsets;
    const auto put_string = [&](std::string_view text) {
        const auto [at, added] = offsets.try_emplace(text, uint32_t(result.size()));
        if (added)
        {
            result.insert(result.end(), text.begin(), text.end());
            result.push_back(0);
        }
        return at->second;
    };
    for (size_t i = 0; i < files.size(); ++i)
    {
        const File &file = files[i];
        WriteWord(result, sizes + i * 4, file.size);
        result[labels + i] = file.label;
        WriteWord(result, stored + i * 4, file.stored);
        WriteWord(result, names + i * 8, put_string(file.folder));
        WriteWord(result, names + i * 8 + 4, put_string(file.name));
        WriteWord(result, sectors + i * 4, file.sector);
    }
    const CDDAT_HEADER header = {CDDAT_FHD_MAGIC, 100, uint32_t(result.size()), int(count),
                                 sizes, labels, stored, names, sectors, 1, {0x53484352, 0}};
    std::memcpy(result.data(), &header, sizeof(header));
    return result;
}
}

bool Load(const FileRegion &catalog, const FileRegion &archive,
          const FileRegion &boot, bool mount, uint64_t *archiveUsed)
{
    const Bytes fhd = ReadRegion(catalog, 0, catalog.size, kMetadataLimit);
    const Bytes elf = ReadRegion(boot, 0, boot.size, kMetadataLimit);
    const std::vector<File> native = NativeFiles(fhd);
    uint64_t used = 0;
    if (native.empty() || !HasCompleteArchive(archive, native, used))
        return false;

    const File &message_file = native[kMessageId];
    const File &subtitle_file = native[kSubtitleId];
    const File &font_file = native[kFontId];
    if (SDL_strcasecmp(message_file.name, "msg.obj") != 0 ||
        SDL_strcasecmp(subtitle_file.name, "subtitle.obj") != 0 ||
        SDL_strcasecmp(font_file.name, "font_tex.pk4") != 0)
        return false;
    constexpr size_t messageLimit = FONT_TEX_ADRS - MSG_DATA_ADRS;
    Bytes messages = ReadMember(archive, message_file, messageLimit - 15);
    const Bytes original_subtitles = ReadMember(archive, subtitle_file, kMetadataLimit);
    Bytes widths = FontWidths(elf);
    if (widths.empty() || !HasMessageTable(messages) ||
        !HasChineseFont(ReadMember(archive, font_file, 1u << 20)))
        return false;

    std::vector<File> files(CD_FILE_DAT_NUM);
    std::vector<int> host_ids(kNativeCount, -1);
    for (const CatalogRange &range : kCatalogRanges)
    {
        for (unsigned i = 0; i < range.count; ++i)
        {
            files[range.host + i] = native[range.native + i];
            host_ids[range.native + i] = range.host + i;
        }
    }
    Bytes subtitles = SubtitleTable(original_subtitles, native, host_ids);
    if (subtitles.empty())
        return false;
    if (archiveUsed != nullptr)
        *archiveUsed = used;
    if (!mount)
        return true;

    // The existing wording edits are tied to offsets and glyphs in this
    // exact message file. Other patches keep their own wording and layout.
    if (messages.size() == 210509 && crc32(0, messages.data(), messages.size()) == 0x6abbc77e)
    {
        RefineMessageWording(messages);
        RefineDocumentWording(messages);
        WriteWord(messages, 0x83 * 4, ReadWord(messages, 0x82 * 4));
    }
    Pad(messages, 16);
    Bytes caption = CaptionLayout();

    const char *const unavailable[] = {"LANG_SL_PK4", "LANG_SL_F_PK4", "LANG_SL_G_PK4",
        "LANG_SL_S_PK4", "LANG_SL_I_PK4", "LANG_BG_PK4"};
    for (size_t i = 0; i < std::size(unavailable); ++i)
        files[LANG_SL_PK4 + i].name = unavailable[i];
    const auto loose_file = [](const char *folder, const char *name, const Bytes &bytes,
                               uint8_t label, uint32_t sector) {
        return File{folder, name, uint32_t(bytes.size()), uint32_t(bytes.size() * 2), sector, label};
    };
    for (int i = MSG_OBJ; i <= MSG_I_OBJ; ++i)
        files[i] = loose_file(message_file.folder, "reipan_msg.obj", messages,
                              message_file.label, message_file.sector);
    files[SUBTITLE_OBJ] = loose_file(subtitle_file.folder, "reipan_subtitle.obj", subtitles,
                                    subtitle_file.label, subtitle_file.sector);
    for (int i = CAPTION_PHF; i < CAPTION_PHF + 5; ++i)
        files[i] = loose_file("bin/data/2ddata/b2d/", "reipan_caption.b2d", caption, 4, 0);

    mounted = {WriteCatalog(files), std::move(widths), std::move(caption),
               std::move(messages), std::move(subtitles)};
    for (size_t i = 0; i < mounted.size(); ++i)
        ReiPan_FileMapMemory(kVirtualPaths[i], mounted[i].data(), mounted[i].size());
    SDL_Log("ReiPan: mounted structurally compatible SLPS_255.44 Chinese game data");
    return true;
}

const char *Resolve(std::string_view relative)
{
    if (mounted.front().empty())
        return nullptr;
    if (relative.starts_with("../"))
        relative.remove_prefix(3);
    for (size_t i = 0; i < mounted.size(); ++i)
    {
        if (relative == kPaths[i])
            return kVirtualPaths[i];
    }
    return nullptr;
}
}

#endif

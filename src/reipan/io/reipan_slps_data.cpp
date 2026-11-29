#include "reipan_slps_data.h"

#ifdef REIPAN_SLPS_25544_CHS

#include "reipan_file.h"
#include "system/eeiop/cddat.h"

#include <SDL3/SDL_log.h>
#include <SDL3/SDL_stdinc.h>
#include <zlib.h>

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
constexpr size_t kMessageId = 2646;
constexpr size_t kSubtitleId = 3730;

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

Bytes ReadChecked(const char *path, uint64_t offset, uint32_t size, uint32_t crc)
{
    Bytes bytes(size);
    if (!ReiPan_FileReadAt(path, offset, bytes.data(), bytes.size()) ||
        crc32(0, bytes.data(), size) != crc)
        return {};
    return bytes;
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
        // Item descriptions and prompts, groups 0x55 and 0x61.
        {0x24229,  // 磨得像镜子一样的石头。 / 体力耗尽时，可免除一次死亡。
         "\x6e\xf2\x66\x54\x7f\xf1\x09\x6c\x5d\x7b\x54\xf1\xca\xf1\x0e\x53\xfe"
         "\x5d\xf3\x98\xf2\x8d\xf1\xc5\xf3\x8e\xf3\x58\x91\x63\x6a\xf0\x51\xf3\xbe\xf4\x1e\xf3\x89\xf1\x6d\xf4\xb3\x53\xff",
         "\xf0\x14\xf3\x82\x7f\xf1\x09\x6c\x5d\x7b\x54\xf1\xca\xf1\x0e\x53\xfe"
         "\xf2\x8d\xf6\xb9\xf7\x32\xf0\x85\x91\x55\x63\xf7\x3a\xf3\x09\x5d\xf3\x89\xf1\x6d\xf4\xb3\x53\xff"},
        {0x24299,  // 和梦中见到的射影机一样， / 这部老相机已经坏了。
         "\x6d\x57\xf1\x6e\x5f\xf2\xb9\x65\x54\x4e\xf1\x9e\x90\x85\x4f\x59\xf3\x3d\x7b\xfe"
         "\x8f\xf1\x48\x54\x7e\xf2\x1c\x85\x53\x83\x57\xa4\xf2\x88\xc6\xf0\xad\x56\x53\xff",
         "\x6d\xf1\x6e\x5f\xf2\xb9\x65\x54\xf1\x9e\x90\x85\x5d\x7b\x55\xfe"
         "\x71\xf3\xaf\xf1\x48\xf2\x1c\x85\xf2\x9e\xf2\x9f\xc6\x56\x53\xff"},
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

std::vector<File> NativeFiles(const Bytes &catalog)
{
    // Mount checks the size and checksum of this exact catalog before parsing it.
    const uint32_t sizes = ReadWord(catalog, 0x10);
    const uint32_t labels = ReadWord(catalog, 0x14);
    const uint32_t stored = ReadWord(catalog, 0x18);
    const uint32_t names = ReadWord(catalog, 0x1c);
    const uint32_t sectors = ReadWord(catalog, 0x20);
    const auto fits = [&](uint32_t offset, size_t length) {
        return offset <= catalog.size() && length <= catalog.size() - offset;
    };
    if (ReadWord(catalog, 0) != CDDAT_FHD_MAGIC || ReadWord(catalog, 0x0c) != kNativeCount ||
        !fits(sizes, kNativeCount * 4) || !fits(labels, kNativeCount) ||
        !fits(stored, kNativeCount * 4) || !fits(names, kNativeCount * 8) ||
        !fits(sectors, kNativeCount * 4))
        return {};
    const char *string_data = reinterpret_cast<const char *>(catalog.data());
    std::vector<File> files(kNativeCount);
    for (size_t i = 0; i < files.size(); ++i)
    {
        uint32_t folder = ReadWord(catalog, names + i * 8);
        uint32_t name = ReadWord(catalog, names + i * 8 + 4);
        if (folder >= catalog.size() || name >= catalog.size() ||
            std::memchr(string_data + folder, 0, catalog.size() - folder) == nullptr ||
            std::memchr(string_data + name, 0, catalog.size() - name) == nullptr)
            return {};
        files[i] = {string_data + folder, string_data + name,
                    ReadWord(catalog, sizes + i * 4), ReadWord(catalog, stored + i * 4),
                    ReadWord(catalog, sectors + i * 4), catalog[labels + i]};
    }
    return files;
}

bool HasCompleteArchive(const char *archive, const std::vector<File> &files)
{
    if (ReiPan_FileSize(archive) != int64_t(kArchiveSize))
        return false;
    int tail_files = 0;
    for (const File &file : files)
    {
        if (file.size == kMissing)
            continue;
        if (file.Offset() + (file.stored >> 1) > kArchiveSize)
            return false;
        if (file.Offset() < kArchiveDirectorySize)
            continue;

        const char *ext = std::strrchr(file.name, '.');
        const char *magic = ext == nullptr ? nullptr :
            SDL_strcasecmp(ext, ".tm2") == 0 ? "TIM2" :
            SDL_strcasecmp(ext, ".phf") == 0 ? "phf" :
            SDL_strcasecmp(ext, ".pk4") == 0 ? "PK4" : nullptr;
        char found[4];
        if (magic == nullptr || (file.stored & 1) != 0 || file.size != (file.stored >> 1) ||
            !ReiPan_FileReadAt(archive, file.Offset(), found, sizeof(found)) ||
            std::memcmp(found, magic, sizeof(found)) != 0)
            return false;
        ++tail_files;
    }
    return tail_files == 95;
}

Bytes FontWidths(const Bytes &boot)
{
    constexpr size_t bias = 0xff000;
    constexpr size_t pointers = 0x324c58 - bias;
    Bytes widths;
    widths.reserve(2100);
    for (size_t bank = 0; bank < 10; ++bank)
    {
        const uint32_t address = ReadWord(boot, pointers + bank * 4);
        if (address < bias || address - bias > boot.size() - 210 * 4)
            return {};
        for (size_t i = 0; i < 210; ++i)
        {
            const uint32_t value = ReadWord(boot, address - bias + i * 4);
            if (value > 24)
                return {};
            widths.push_back(uint8_t(value));
        }
    }
    return widths;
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
    for (size_t kind = 0; kind < std::size(native_counts); ++kind)
    {
        const size_t table = ReadWord(source, kind * 4);
        const size_t end = kind == 4 ? source.size() : ReadWord(source, (kind + 1) * 4);
        const int actual = native_counts[kind];
        const int count = host_counts[kind];
        if (end > source.size() || table + actual * 4 > end)
            return {};

        const size_t dest_table = result.size();
        WriteWord(result, kind * 4, uint32_t(dest_table));
        result.resize(dest_table + count * 4);
        for (int row = 0; row < actual; ++row)
        {
            const size_t start = ReadWord(source, table + row * 4);
            const size_t next = row + 1 == actual ? end : ReadWord(source, table + (row + 1) * 4);
            if (start < table + actual * 4 || start + 8 > next || next > end || (next - start) % 4 != 0)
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

bool Mount(const char *catalog, const char *archive, const char *boot)
{
    if (ReiPan_FileSize(catalog) != 276590 || ReiPan_FileSize(boot) != 2576344)
        return false;
    const Bytes fhd = ReadChecked(catalog, 0, 276590, 0xd9294c49);
    const Bytes elf = ReadChecked(boot, 0, 2576344, 0xc4e40660);
    if (fhd.empty() || elf.empty())
        return false;
    const std::vector<File> native = NativeFiles(fhd);
    if (native.empty() || !HasCompleteArchive(archive, native))
        return false;

    const File &message_file = native[kMessageId];
    const File &subtitle_file = native[kSubtitleId];
    Bytes messages = ReadChecked(archive, message_file.Offset(), 210509, 0x6abbc77e);
    const Bytes original_subtitles = ReadChecked(archive, subtitle_file.Offset(), 3288, 0xad0c57bb);
    Bytes widths = FontWidths(elf);
    if (messages.empty() || original_subtitles.empty() || widths.empty())
        return false;
    RefineMessageWording(messages);
    WriteWord(messages, 0x83 * 4, ReadWord(messages, 0x82 * 4));
    Pad(messages, 16);
    Bytes caption = CaptionLayout();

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
    SDL_Log("ReiPan: mounted the SLPS_255.44 Chinese catalog and all 95 appended resources");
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

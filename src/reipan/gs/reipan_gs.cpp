#if defined(REIPAN_VITA)
/* Vita: the game's calls to these go through the render-frontend thread's
 * stand-ins (the port's src/vita_rft.cpp), which run the ones here on that
 * thread, in order with the draws.  Same list as its vita_impl_names.h. */
#define ReiPan_GsUpload VitaImpl_GsUpload
#define ReiPan_GsStore VitaImpl_GsStore
#define ReiPan_GsCachedSendBegin VitaImpl_GsCachedSendBegin
#define ReiPan_GsCachedSendEnd VitaImpl_GsCachedSendEnd
#define ReiPan_GsSetUploadSuppressed VitaImpl_GsSetUploadSuppressed
#define ReiPan_GsSetUploadObserver VitaImpl_GsSetUploadObserver
#define ReiPan_GsGetUploadCountLive VitaImpl_GsGetUploadCountLive
#endif
#include "reipan_gs.h"
#include "reipan_gs_c.h"
#include "../reipan_profiler.h"

#include <SDL3/SDL_log.h>
#include <SDL3/SDL_stdinc.h>
#include <SDL3/SDL_thread.h>

#include <algorithm>
#include <chrono>
#if defined(REIPAN_VITA) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif
#include <cstdlib>
#include <cstring>
#include <memory>
#include <unordered_map>
#include <vector>

namespace ReiPan::GS
{
static constexpr int kGsVramSize = 4 * 1024 * 1024;

static constexpr int kBlockTablePSMCT32[] = {
    0, 1, 4,  5,  16, 17, 20, 21, 2,  3,  6,  7,  18, 19, 22, 23,
    8, 9, 12, 13, 24, 25, 28, 29, 10, 11, 14, 15, 26, 27, 30, 31,
};

static constexpr int kColumnTablePSMCT32[] = {
    0, 1, 4, 5, 8, 9, 12, 13, 2, 3, 6, 7, 10, 11, 14, 15,
};

static constexpr int kBlockTablePSMCT16[] = {
    0,  2,  8,  10, 1,  3,  9,  11, 4,  6,  12, 14, 5,  7,  13, 15,
    16, 18, 24, 26, 17, 19, 25, 27, 20, 22, 28, 30, 21, 23, 29, 31,
};

static constexpr int kColumnTablePSMCT16[] = {
    0, 2, 8, 10, 16, 18, 24, 26, 1, 3, 9, 11, 17, 19, 25, 27,
    4, 6, 12, 14, 20, 22, 28, 30, 5, 7, 13, 15, 21, 23, 29, 31,
};

static constexpr int kBlockTablePSMT8[] = {
    0, 1, 4,  5,  16, 17, 20, 21, 2,  3,  6,  7,  18, 19, 22, 23,
    8, 9, 12, 13, 24, 25, 28, 29, 10, 11, 14, 15, 26, 27, 30, 31,
};

static constexpr int kColumnTablePSMT8[] = {
    0,   4,   16,  20,  32,  36,  48,  52,  2,   6,   18,  22,  34,  38,  50,  54,
    8,   12,  24,  28,  40,  44,  56,  60,  10,  14,  26,  30,  42,  46,  58,  62,
    33,  37,  49,  53,  1,   5,   17,  21,  35,  39,  51,  55,  3,   7,   19,  23,
    41,  45,  57,  61,  9,   13,  25,  29,  43,  47,  59,  63,  11,  15,  27,  31,
    96,  100, 112, 116, 64,  68,  80,  84,  98,  102, 114, 118, 66,  70,  82,  86,
    104, 108, 120, 124, 72,  76,  88,  92,  106, 110, 122, 126, 74,  78,  90,  94,
    65,  69,  81,  85,  97,  101, 113, 117, 67,  71,  83,  87,  99,  103, 115, 119,
    73,  77,  89,  93,  105, 109, 121, 125, 75,  79,  91,  95,  107, 111, 123, 127,
    128, 132, 144, 148, 160, 164, 176, 180, 130, 134, 146, 150, 162, 166, 178, 182,
    136, 140, 152, 156, 168, 172, 184, 188, 138, 142, 154, 158, 170, 174, 186, 190,
    161, 165, 177, 181, 129, 133, 145, 149, 163, 167, 179, 183, 131, 135, 147, 151,
    169, 173, 185, 189, 137, 141, 153, 157, 171, 175, 187, 191, 139, 143, 155, 159,
    224, 228, 240, 244, 192, 196, 208, 212, 226, 230, 242, 246, 194, 198, 210, 214,
    232, 236, 248, 252, 200, 204, 216, 220, 234, 238, 250, 254, 202, 206, 218, 222,
    193, 197, 209, 213, 225, 229, 241, 245, 195, 199, 211, 215, 227, 231, 243, 247,
    201, 205, 217, 221, 233, 237, 249, 253, 203, 207, 219, 223, 235, 239, 251, 255,
};

static constexpr int kBlockTablePSMT4[] = {
    0, 2, 8, 10, 1, 3, 9, 11, 4, 6, 12, 14, 5, 7, 13, 15,
};

static constexpr int kColumnTablePSMT4[] = {
    0,   8,   32,  40,  64,  72,  96,  104, 2,   10,  34,  42,  66,  74,  98,  106,
    4,   12,  36,  44,  68,  76,  100, 108, 6,   14,  38,  46,  70,  78,  102, 110,
    16,  24,  48,  56,  80,  88,  112, 120, 18,  26,  50,  58,  82,  90,  114, 122,
    20,  28,  52,  60,  84,  92,  116, 124, 22,  30,  54,  62,  86,  94,  118, 126,
    65,  73,  97,  105, 1,   9,   33,  41,  67,  75,  99,  107, 3,   11,  35,  43,
    69,  77,  101, 109, 5,   13,  37,  45,  71,  79,  103, 111, 7,   15,  39,  47,
    81,  89,  113, 121, 17,  25,  49,  57,  83,  91,  115, 123, 19,  27,  51,  59,
    85,  93,  117, 125, 21,  29,  53,  61,  87,  95,  119, 127, 23,  31,  55,  63,
    192, 200, 224, 232, 128, 136, 160, 168, 194, 202, 226, 234, 130, 138, 162, 170,
    196, 204, 228, 236, 132, 140, 164, 172, 198, 206, 230, 238, 134, 142, 166, 174,
    208, 216, 240, 248, 144, 152, 176, 184, 210, 218, 242, 250, 146, 154, 178, 186,
    212, 220, 244, 252, 148, 156, 180, 188, 214, 222, 246, 254, 150, 158, 182, 190,
    129, 137, 161, 169, 193, 201, 225, 233, 131, 139, 163, 171, 195, 203, 227, 235,
    133, 141, 165, 173, 197, 205, 229, 237, 135, 143, 167, 175, 199, 207, 231, 239,
    145, 153, 177, 185, 209, 217, 241, 249, 147, 155, 179, 187, 211, 219, 243, 251,
    149, 157, 181, 189, 213, 221, 245, 253, 151, 159, 183, 191, 215, 223, 247, 255,
    256, 264, 288, 296, 320, 328, 352, 360, 258, 266, 290, 298, 322, 330, 354, 362,
    260, 268, 292, 300, 324, 332, 356, 364, 262, 270, 294, 302, 326, 334, 358, 366,
    272, 280, 304, 312, 336, 344, 368, 376, 274, 282, 306, 314, 338, 346, 370, 378,
    276, 284, 308, 316, 340, 348, 372, 380, 278, 286, 310, 318, 342, 350, 374, 382,
    321, 329, 353, 361, 257, 265, 289, 297, 323, 331, 355, 363, 259, 267, 291, 299,
    325, 333, 357, 365, 261, 269, 293, 301, 327, 335, 359, 367, 263, 271, 295, 303,
    337, 345, 369, 377, 273, 281, 305, 313, 339, 347, 371, 379, 275, 283, 307, 315,
    341, 349, 373, 381, 277, 285, 309, 317, 343, 351, 375, 383, 279, 287, 311, 319,
    448, 456, 480, 488, 384, 392, 416, 424, 450, 458, 482, 490, 386, 394, 418, 426,
    452, 460, 484, 492, 388, 396, 420, 428, 454, 462, 486, 494, 390, 398, 422, 430,
    464, 472, 496, 504, 400, 408, 432, 440, 466, 474, 498, 506, 402, 410, 434, 442,
    468, 476, 500, 508, 404, 412, 436, 444, 470, 478, 502, 510, 406, 414, 438, 446,
    385, 393, 417, 425, 449, 457, 481, 489, 387, 395, 419, 427, 451, 459, 483, 491,
    389, 397, 421, 429, 453, 461, 485, 493, 391, 399, 423, 431, 455, 463, 487, 495,
    401, 409, 433, 441, 465, 473, 497, 505, 403, 411, 435, 443, 467, 475, 499, 507,
    405, 413, 437, 445, 469, 477, 501, 509, 407, 415, 439, 447, 471, 479, 503, 511,
};

GSHelper gsHelper;
}

using ReiPan::GS::PSMCT16;
using ReiPan::GS::PSMCT16S;
using ReiPan::GS::PSMCT24;
using ReiPan::GS::PSMCT32;
using ReiPan::GS::PSMT4;
using ReiPan::GS::PSMT4HH;
using ReiPan::GS::PSMT4HL;
using ReiPan::GS::PSMT8;
using ReiPan::GS::PSMT8H;
using ReiPan::GS::PSMZ16;
using ReiPan::GS::PSMZ16S;
using ReiPan::GS::PSMZ24;
using ReiPan::GS::PSMZ32;

struct GsFrameMetrics
{
    /* 64-bit because these run for the whole session: the live totals below
     * are deltaed by the caller, and a 32-bit byte count wraps in under two
     * minutes at the upload rates a busy room sustains. */
    uint64_t upload_count;
    uint64_t upload_bytes;
    double upload_ms;
    uint64_t download_count;
    uint64_t download_bytes;
    double download_ms;
};

struct GsUploadRegion
{
    int addr;
    int size;
};

static GsFrameMetrics g_gs_frame_metrics = {0, 0, 0.0, 0, 0, 0.0};
static GsFrameMetrics g_gs_last_frame = {0, 0, 0.0, 0, 0, 0.0};
static std::vector<GsUploadRegion> g_pending_uploads;
static std::vector<unsigned char> g_texture_buffer;
static bool g_first_upload_done = false;
/* ReiPan_GsSetUploadSuppressed(). */
static bool g_upload_suppressed = false;
/* ReiPan_GsSetUploadObserver(). */
static void (*g_upload_observer)(const sceGsLoadImage *, void *) = nullptr;
static void *g_upload_observer_user = nullptr;

#if defined(REIPAN_VITA)
/* Sampled: real (and scaled) one frame in four, frozen otherwise -- a clock
 * read costs ~1 us on the device, and this file reads it thousands of times
 * a frame.  Only differences are used, for the perf log. */
/* vita_draw2d.cpp: an upload to a GS page replaces any screen capture the
 * renderer keeps under that address (the last write wins, as on the GS). */
extern "C" void ReiPan_VitaGsPageWritten(unsigned int dbp);
extern "C" unsigned long long ReiPan_VitaNowNs(void);
static uint64_t NowNs()
{
    return (uint64_t)ReiPan_VitaNowNs();
}
#else
static uint64_t NowNs()
{
    return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
#endif

static inline bool InRangeGsByte(const std::vector<unsigned char>& mem, int addr) noexcept
{
    return addr >= 0 && static_cast<size_t>(addr) < mem.size();
}

static unsigned char ReadGsByte(int addr)
{
    const auto &mem = ReiPan::GS::gsHelper.mem_;
    if (addr >= 0)
    {
        const auto index = static_cast<size_t>(addr);
        if (index < mem.size())
        {
            return mem[index];
        }
    }
    return 0;
}

static void WriteGsByte(int addr, unsigned char value)
{
    auto& mem = ReiPan::GS::gsHelper.mem_;
    if (addr >= 0)
    {
        const size_t index = static_cast<size_t>(addr);
        if (index < mem.size())
        {
            mem[index] = value;
        }
    }
}

static int GetBlockIdPSMCT32(int block, int x, int y)
{
    const int block_y = (y >> 3) & 0x03;
    const int block_x = (x >> 3) & 0x07;
    return block + ((x >> 1) & ~0x1f) +
           ReiPan::GS::kBlockTablePSMCT32[(block_y << 3) | block_x];
}

static int GetPixelAddressPSMCT32(int block, int width, int x, int y)
{
    const int page = (block >> 5) + (y >> 5) * width + (x >> 6);
    const int column_base = ((y >> 1) & 0x03) << 4;
    const int column_y = y & 0x01;
    const int column_x = x & 0x07;
    const int column =
        column_base + ReiPan::GS::kColumnTablePSMCT32[(column_y << 3) | column_x];
    const int addr =
        ((page << 11) +
         (GetBlockIdPSMCT32(block & 0x1f, x & 0x3f, y & 0x1f) << 6) +
         column);
    return (addr << 2) & 0x003ffffc;
}

static int GetBlockIdPSMCT16(int block, int x, int y)
{
    const int block_y = (y >> 3) & 0x07;
    const int block_x = (x >> 4) & 0x03;
    return block + ReiPan::GS::kBlockTablePSMCT16[(block_y << 2) | block_x];
}

static int GetPixelAddressPSMCT16(int block, int width, int x, int y)
{
    const int page = (block >> 5) + (y >> 6) * width + (x >> 6);
    const int column_base = ((y >> 1) & 0x03) << 5;
    const int column_y = y & 0x01;
    const int column_x = x & 0x0f;
    const int column =
        column_base + ReiPan::GS::kColumnTablePSMCT16[(column_y << 4) | column_x];
    const int addr = (page << 13) +
                     (GetBlockIdPSMCT16(block & 0x1f, x & 0x3f, y & 0x3f) << 8) +
                     (column << 1);
    return addr & 0x003ffffe;
}

static inline int GetBlockIdPSMT8(int block, int x, int y)
{
    const int block_y = (y >> 4) & 0x03;
    const int block_x = (x >> 4) & 0x07;
    return block + ((x >> 2) & ~0x1f) +
           ReiPan::GS::kBlockTablePSMT8[(block_y << 3) | block_x];
}

static inline int GetPixelAddressPSMT8(int block, int width, int x, int y)
{
    const int page = (block >> 5) + (y >> 6) * (width >> 1) + (x >> 7);
    const int block_id = GetBlockIdPSMT8(block & 0x1f, x & 0x7f, y & 0x3f);
    const int column_index = ((y & 0x0f) << 4) | (x & 0x0f);
    const int column = ReiPan::GS::kColumnTablePSMT8[column_index];
    return (page << 13) + (block_id << 8) + column;
}

static int GetBlockIdPSMT4(int block, int x, int y)
{
    const int block_base = ((y >> 6) & 0x01) << 4;
    const int block_y = (y >> 4) & 0x03;
    const int block_x = (x >> 5) & 0x03;
    return block + ((x >> 2) & ~0x1f) + block_base +
           ReiPan::GS::kBlockTablePSMT4[(block_y << 2) | block_x];
}

static int GetPixelAddressPSMT4(int block, int width, int x, int y)
{
    const int page = (block >> 5) + (y >> 7) * (width >> 1) + (x >> 7);
    const int column_y = y & 0x0f;
    const int column_x = x & 0x1f;
    const int column = ReiPan::GS::kColumnTablePSMT4[(column_y << 5) | column_x];
    return (page << 14) +
           (GetBlockIdPSMT4(block & 0x1f, x & 0x7f, y & 0x7f) << 9) +
           column;
}

/* The image-transfer writer (reipan_gs_upload.inc): its workers are SDL
 * threads, none unless REIPAN_GS_UPLOAD_THREADS asks for some (up to 8) --
 * worth it only where the game thread is the frame's bottleneck. */
static int GsUploadWorkers()
{
    const char *env = std::getenv("REIPAN_GS_UPLOAD_THREADS");
    if (env != nullptr && env[0] != '\0')
    {
        return std::clamp(std::atoi(env), 0, 8);
    }
    return 0;
}

#if defined(__vita__)
/* Vita: each worker is pinned to a core of its own, highest first -- core 3
 * when CapUnlocker makes it available, then 2 and 1 -- so the transfers run
 * beside the game thread instead of queueing behind it.  vita_boot.cpp. */
extern "C" int VitaPinCurrentThread(int core);

struct VitaGsWorkerStart
{
    int (*fn)(void *);
    void *arg;
    int core;
};

static int VitaGsWorkerEntry(void *p)
{
    const VitaGsWorkerStart start = *static_cast<VitaGsWorkerStart *>(p);
    delete static_cast<VitaGsWorkerStart *>(p);
    VitaPinCurrentThread(start.core);
    return start.fn(start.arg);
}
#endif

static bool GsSpawnWorker(int (*fn)(void *), void *arg)
{
#if defined(__vita__)
    static int next_core = 3;
    VitaGsWorkerStart *start = new VitaGsWorkerStart{fn, arg, next_core};
    next_core = next_core > 1 ? next_core - 1 : 3;
    SDL_Thread *thread = SDL_CreateThread(VitaGsWorkerEntry, "gs-upload", start);
    if (thread == nullptr)
    {
        delete start;
    }
#else
    SDL_Thread *thread = SDL_CreateThread(fn, "gs-upload", arg);
#endif
    if (thread == nullptr)
    {
        return false;
    }
    SDL_DetachThread(thread);
    return true;
}

#include "reipan_gs_upload.inc"

static int GetTex0BufferWidth(const sceGsTex0 *tex0)
{
    if (tex0 == nullptr)
    {
        return 1;
    }

    return tex0->TBW > 0 ? (int)tex0->TBW : 1;
}

static int TextureByteSize(int psm, int width, int height)
{
    if (width <= 0 || height <= 0)
    {
        return 0;
    }

    switch ((ReiPan::GS::PixelStorageFormat)psm)
    {
        case PSMZ32:
        case PSMCT32:
            return width * height * 4;
        case PSMZ24:
        case PSMCT24:
            return width * height * 3;
        case PSMZ16:
        case PSMZ16S:
        case PSMCT16:
        case PSMCT16S:
            return width * height * 2;
        case PSMT8:
        case PSMT8H:
            return width * height;
        case PSMT4:
        case PSMT4HL:
        case PSMT4HH:
            return (width * height + 1) >> 1;
        default:
            return 0;
    }
}

static int GetRawTextureRegion(sceGsTex0 *tex0, int *out_addr, int *out_size)
{
    if (tex0 == nullptr || out_addr == nullptr || out_size == nullptr)
    {
        return 0;
    }

    const int width = 1 << tex0->TW;
    const int height = 1 << tex0->TH;
    int addr = 0;
    int size = TextureByteSize((int)tex0->PSM, width, height);

    switch ((ReiPan::GS::PixelStorageFormat)tex0->PSM)
    {
        case PSMZ32:
        case PSMZ24:
        case PSMCT32:
        case PSMCT24:
            addr = GetPixelAddressPSMCT32(tex0->TBP0, tex0->TBW, 0, 0);
            break;
        case PSMZ16:
        case PSMZ16S:
        case PSMCT16:
        case PSMCT16S:
            addr = GetPixelAddressPSMCT16(tex0->TBP0, tex0->TBW, 0, 0);
            break;
        case PSMT8:
        case PSMT8H:
            addr = GetPixelAddressPSMT8(tex0->TBP0, tex0->TBW, 0, 0);
            break;
        case PSMT4:
        case PSMT4HL:
        case PSMT4HH:
            addr = GetPixelAddressPSMT4(tex0->TBP0, tex0->TBW, 0, 0) >> 1;
            break;
        default:
            return 0;
    }

    if (size <= 0 || !InRangeGsByte(ReiPan::GS::gsHelper.mem_, addr))
    {
        return 0;
    }

    /* Both ends, not just the start.  GetPixelAddress* masks its result to
     * 0x3ffffc, so an address near the top of VRAM passes a start-only check
     * and then walks off the end of mem_ when the caller reads `size` bytes
     * from it -- ReiPan_GetTextureHash() hashes the whole span in one go.
     *
     * Clamp rather than reject.  TW/TH are log2 sizes, so a TEX0 routinely
     * declares more than it uses: the smallest legal pair covering the
     * movie's 640x448 page is 1024x512, which is 2 MB declared at block
     * 0x2bc0 and runs 770 KB past the end of 4 MB VRAM.  The GS never reads
     * those texels because the sprite's UVs stop at 640x448 -- and that part
     * does fit -- so hashing what exists is the right answer.  Rejecting the
     * whole texture made GetTexture() hand back nullptr and the movie drew
     * nothing at all. */
    if ((size_t)addr + (size_t)size > ReiPan::GS::gsHelper.mem_.size())
    {
        size = (int)(ReiPan::GS::gsHelper.mem_.size() - (size_t)addr);
    }

    *out_addr = addr;
    *out_size = size;
    return 1;
}

static int GetClutRegion(sceGsTex0 *tex0, int *out_addr, int *out_size)
{
    if (tex0 == nullptr || out_addr == nullptr || out_size == nullptr)
    {
        return 0;
    }

    if (tex0->PSM != PSMT8 && tex0->PSM != PSMT8H &&
        tex0->PSM != PSMT4 && tex0->PSM != PSMT4HL &&
        tex0->PSM != PSMT4HH)
    {
        return 0;
    }

    int min_addr = (int)ReiPan::GS::gsHelper.mem_.size();
    int max_addr = 0;
    const int clut_width = GetTex0BufferWidth(tex0);

    for (int cy = 0; cy < 16; cy++)
    {
        for (int cx = 0; cx < 16; cx++)
        {
            const int addr = GetPixelAddressPSMCT32(tex0->CBP, clut_width, cx, cy);
            min_addr = std::min(min_addr, addr);
            max_addr = std::max(max_addr, addr + 4);
        }
    }

    if (!InRangeGsByte(ReiPan::GS::gsHelper.mem_, min_addr))
    {
        return 0;
    }

    *out_addr = min_addr;
    *out_size = max_addr - min_addr;
    return 1;
}

static int GetTextureInvalidationRegion(sceGsTex0 *tex0, int *out_addr, int *out_size)
{
    int tex_addr;
    int tex_size;
    int clut_addr;
    int clut_size;

    if (!GetRawTextureRegion(tex0, &tex_addr, &tex_size))
    {
        return 0;
    }

    if (GetClutRegion(tex0, &clut_addr, &clut_size))
    {
        const int region_addr = std::min(tex_addr, clut_addr);
        const int region_end = std::max(tex_addr + tex_size, clut_addr + clut_size);
        *out_addr = region_addr;
        *out_size = region_end - region_addr;
        return 1;
    }

    *out_addr = tex_addr;
    *out_size = tex_size;
    return 1;
}

static int GetUploadRegion(sceGsLoadImage *image_load, int *out_addr, int *out_size)
{
    if (image_load == nullptr || out_addr == nullptr || out_size == nullptr)
    {
        return 0;
    }

    const int width = (int)image_load->trxreg.RRW;
    const int height = (int)image_load->trxreg.RRH;
    int addr = 0;
    int size = TextureByteSize((int)image_load->bitbltbuf.DPSM, width, height);

    switch ((ReiPan::GS::PixelStorageFormat)image_load->bitbltbuf.DPSM)
    {
        case PSMZ32:
        case PSMZ24:
        case PSMCT32:
        case PSMCT24:
            addr = GetPixelAddressPSMCT32(image_load->bitbltbuf.DBP,
                                          image_load->bitbltbuf.DBW,
                                          image_load->trxpos.DSAX,
                                          image_load->trxpos.DSAY);
            break;
        case PSMZ16:
        case PSMZ16S:
        case PSMCT16:
        case PSMCT16S:
            addr = GetPixelAddressPSMCT16(image_load->bitbltbuf.DBP,
                                          image_load->bitbltbuf.DBW,
                                          image_load->trxpos.DSAX,
                                          image_load->trxpos.DSAY);
            break;
        case PSMT8:
        case PSMT8H:
            addr = GetPixelAddressPSMT8(image_load->bitbltbuf.DBP,
                                        image_load->bitbltbuf.DBW,
                                        image_load->trxpos.DSAX,
                                        image_load->trxpos.DSAY);
            break;
        case PSMT4:
        case PSMT4HL:
        case PSMT4HH:
            addr = GetPixelAddressPSMT4(image_load->bitbltbuf.DBP,
                                        image_load->bitbltbuf.DBW,
                                        image_load->trxpos.DSAX,
                                        image_load->trxpos.DSAY) >>
                   1;
            break;
        default:
            return 0;
    }

    /* Both ends, not just the start.  GetPixelAddress* masks its result to
     * 0x3ffffc, so an address near the top of VRAM passes a start-only check
     * and then walks off the end of mem_ when the caller reads `size` bytes
     * from it -- ReiPan_GetTextureHash() hashes the whole span in one go. */
    if (size <= 0 || !InRangeGsByte(ReiPan::GS::gsHelper.mem_, addr) ||
        (size_t)addr + (size_t)size > ReiPan::GS::gsHelper.mem_.size())
    {
        return 0;
    }

    *out_addr = addr;
    *out_size = size;
    return 1;
}

/*
 * Content hash of a span of GS memory.
 *
 * This is hotter than it looks.  ReiPan_GetTextureHash() runs it over a
 * texture's whole GS span -- 64 KiB for a 256x256 PSMT8, 256 KiB for a
 * PSMCT32 -- and the renderer calls that on every TEX0 cache miss, including
 * the ones that go on to hit the content cache and decode nothing.  A quiet
 * room frame that downloads no textures at all still spends milliseconds here.
 *
 * One byte per iteration of `hash ^= b; hash *= prime;` is a serial dependency
 * chain through a multiply, so it retired roughly one byte every four cycles.
 * Reading 32 bytes into four independent lanes lets those multiplies pipeline
 * instead of queueing behind each other.
 *
 * Same contract as before: a pure function of the bytes, chainable through
 * `seed`, no alignment requirement (the memcpy compiles to a plain load).  The
 * values it produces differ from the old hash, which only means live cache
 * entries re-key once on the build this ships in -- no hash is persisted.
 */
static uint64_t HashBytes(const void *data, int size, uint64_t seed)
{
    const uint64_t kP0 = 0x9e3779b97f4a7c15ull;
    const uint64_t kP1 = 0xbf58476d1ce4e5b9ull;
    const uint64_t kP2 = 0x94d049bb133111ebull;

    const auto *bytes = static_cast<const unsigned char *>(data);
    size_t remaining = size > 0 ? (size_t)size : (size_t)0;
    const uint64_t base = seed ? seed : 14695981039346656037ull;
    uint64_t lane0 = base ^ kP0;
    uint64_t lane1 = base ^ kP1;
    uint64_t lane2 = base ^ kP2;
    uint64_t lane3 = base + kP0;

    while (remaining >= 32)
    {
        uint64_t a;
        uint64_t b;
        uint64_t c;
        uint64_t d;

        std::memcpy(&a, bytes + 0, sizeof(a));
        std::memcpy(&b, bytes + 8, sizeof(b));
        std::memcpy(&c, bytes + 16, sizeof(c));
        std::memcpy(&d, bytes + 24, sizeof(d));

        lane0 = (lane0 ^ a) * kP0;
        lane1 = (lane1 ^ b) * kP1;
        lane2 = (lane2 ^ c) * kP2;
        lane3 = (lane3 ^ d) * kP0;

        bytes += 32;
        remaining -= 32;
    }

    uint64_t hash = lane0 ^ ((lane1 << 17) | (lane1 >> 47)) ^
                    ((lane2 << 34) | (lane2 >> 30)) ^
                    ((lane3 << 51) | (lane3 >> 13));

    while (remaining >= 8)
    {
        uint64_t a;

        std::memcpy(&a, bytes, sizeof(a));
        hash = (hash ^ a) * kP0;
        bytes += 8;
        remaining -= 8;
    }
    while (remaining != 0)
    {
        hash = (hash ^ *bytes++) * 1099511628211ull;
        remaining--;
    }

    /* Avalanche, so a span differing in one tail byte does not collide with a
     * near neighbour in the low bits the cache's bucket index reads. */
    hash ^= hash >> 33;
    hash *= kP1;
    hash ^= hash >> 29;
    hash *= kP2;
    hash ^= hash >> 32;
    return hash;
}

static unsigned char AdjustPS2Alpha(unsigned char alpha)
{
    return alpha <= 127 ? (unsigned char)(alpha << 1) : (unsigned char)0xff;
}

/* Set by ReiPan_GsDownloadTextureRawAlpha() around its decode. */
static bool g_download_raw_alpha;

namespace ReiPan::GS
{
GSHelper::GSHelper() : mem_(kGsVramSize)
{
}

void GSHelper::UploadPSMCT32(int dbp, int dbw, int dsax, int dsay, int rrw,
                             int rrh, const uint8_t *inbuf)
{
    GsRunUpload(GsUploadJob{kGsUpload32, dbp, dbw, dsax, dsay, rrw, rrh, inbuf,
                            mem_.data(), mem_.size()});
}

void GSHelper::UploadPSMCT24(int dbp, int dbw, int dsax, int dsay, int rrw,
                             int rrh, const uint8_t *inbuf)
{
    GsRunUpload(GsUploadJob{kGsUpload24, dbp, dbw, dsax, dsay, rrw, rrh, inbuf,
                            mem_.data(), mem_.size()});
}

void GSHelper::UploadPSMCT16(int dbp, int dbw, int dsax, int dsay, int rrw,
                             int rrh, const uint8_t *inbuf)
{
    GsRunUpload(GsUploadJob{kGsUpload16, dbp, dbw, dsax, dsay, rrw, rrh, inbuf,
                            mem_.data(), mem_.size()});
}

void GSHelper::UploadPSMT8(int dbp, int dbw, int dsax, int dsay, int rrw,
                           int rrh, const uint8_t *inbuf, int psm)
{
    GsRunUpload(GsUploadJob{psm == PSMT8H ? kGsUpload8H : kGsUpload8, dbp, dbw, dsax,
                            dsay, rrw, rrh, inbuf, mem_.data(), mem_.size()});
}

void GSHelper::UploadPSMT4(int dbp, int dbw, int dsax, int dsay, int rrw,
                           int rrh, const uint8_t *inbuf, int psm)
{
    const GsUploadKind kind = psm == PSMT4HL   ? kGsUpload4HL
                              : psm == PSMT4HH ? kGsUpload4HH
                                               : kGsUpload4;
    GsRunUpload(GsUploadJob{kind, dbp, dbw, dsax, dsay, rrw, rrh, inbuf, mem_.data(),
                            mem_.size()});
}

void GSHelper::DownloadPSMCT32(unsigned char *outbuf, int dbp, int dbw,
                               int dsax, int dsay, int rrw, int rrh)
{
    int dst_addr = 0;
    for (int y = dsay; y < dsay + rrh; ++y)
    {
        for (int x = dsax; x < dsax + rrw; ++x)
        {
            const int addr = GetPixelAddressPSMCT32(dbp, dbw, x, y);
            outbuf[dst_addr + 0] = ReadGsByte(addr + 0);
            outbuf[dst_addr + 1] = ReadGsByte(addr + 1);
            outbuf[dst_addr + 2] = ReadGsByte(addr + 2);
            outbuf[dst_addr + 3] = ReadGsByte(addr + 3);
            dst_addr += 4;
        }
    }
}

void GSHelper::StorePSMCT24(unsigned char *outbuf, int dbp, int dbw, int dsax,
                            int dsay, int rrw, int rrh)
{
    int dst_addr = 0;
    for (int y = dsay; y < dsay + rrh; ++y)
    {
        for (int x = dsax; x < dsax + rrw; ++x)
        {
            const int addr = GetPixelAddressPSMCT32(dbp, dbw, x, y);
            outbuf[dst_addr + 0] = ReadGsByte(addr + 0);
            outbuf[dst_addr + 1] = ReadGsByte(addr + 1);
            outbuf[dst_addr + 2] = ReadGsByte(addr + 2);
            dst_addr += 3;
        }
    }
}

void GSHelper::StorePSMCT16(unsigned char *outbuf, int dbp, int dbw, int dsax,
                            int dsay, int rrw, int rrh)
{
    int dst_addr = 0;
    for (int y = dsay; y < dsay + rrh; ++y)
    {
        for (int x = dsax; x < dsax + rrw; ++x)
        {
            const int addr = GetPixelAddressPSMCT16(dbp, dbw, x, y);
            outbuf[dst_addr + 0] = ReadGsByte(addr + 0);
            outbuf[dst_addr + 1] = ReadGsByte(addr + 1);
            dst_addr += 2;
        }
    }
}

void GSHelper::StorePSMT8(unsigned char *outbuf, int dbp, int dbw, int dsax,
                          int dsay, int rrw, int rrh)
{
    int dst_addr = 0;
    for (int y = dsay; y < dsay + rrh; ++y)
    {
        for (int x = dsax; x < dsax + rrw; ++x)
        {
            outbuf[dst_addr++] = ReadGsByte(GetPixelAddressPSMT8(dbp, dbw, x, y));
        }
    }
}

void GSHelper::StorePSMT4(unsigned char *outbuf, int dbp, int dbw, int dsax,
                          int dsay, int rrw, int rrh)
{
    std::memset(outbuf, 0, (rrw * rrh + 1) >> 1);

    int dst_pixel = 0;
    for (int y = dsay; y < dsay + rrh; ++y)
    {
        for (int x = dsax; x < dsax + rrw; ++x)
        {
            const int addr = GetPixelAddressPSMT4(dbp, dbw, x, y);
            const int src_nibble = (ReadGsByte(addr >> 1) >> ((addr & 1) << 2)) & 0x0f;
            const int dst_shift = (dst_pixel & 1) << 2;
            outbuf[dst_pixel >> 1] =
                (unsigned char)((src_nibble << dst_shift) |
                                (outbuf[dst_pixel >> 1] & (0xf0 >> dst_shift)));
            dst_pixel++;
        }
    }
}

static void ExpandPSMCT16Pixel(uint16_t p, unsigned char *out)
{
    const unsigned char r5 = (unsigned char)(p & 0x1f);
    const unsigned char g5 = (unsigned char)((p >> 5) & 0x1f);
    const unsigned char b5 = (unsigned char)((p >> 10) & 0x1f);

    out[0] = (unsigned char)((r5 << 3) | (r5 >> 2));
    out[1] = (unsigned char)((g5 << 3) | (g5 >> 2));
    out[2] = (unsigned char)((b5 << 3) | (b5 >> 2));
    out[3] = (p & 0x8000) ? 0x80 : 0x00;
}

void GSHelper::DownloadImagePSMT8(unsigned char *outbuf, int dbp, int dbw,
                                  int dsax, int dsay, int rrw, int rrh,
                                  int cbp, int cbw, int alpha_reg, int psm)
{
    /* Resolve the palette once, not once per texel.
     *
     * Everything between the index and the output bytes -- the CLUT index bit
     * shuffle, a full GetPixelAddressPSMCT32() swizzle, and four bounds-checked
     * byte reads -- depends only on the index, so it was the same work repeated
     * for every texel that shares a colour: 65536 times for a 256x256 texture
     * against 256 distinct answers.  Hoisting it leaves one index read and a
     * four-byte copy in the inner loop. */
    unsigned char palette[256][4];
    for (int i = 0; i < 256; i++)
    {
        int cy = (i & 0xe0) >> 4;
        int cx = i & 0x07;
        if (i & 0x08)
        {
            cy++;
        }
        if (i & 0x10)
        {
            cx += 8;
        }

        const int p = GetPixelAddressPSMCT32(cbp, cbw, cx, cy);
        palette[i][0] = ReadGsByte(p + 0);
        palette[i][1] = ReadGsByte(p + 1);
        palette[i][2] = ReadGsByte(p + 2);
        palette[i][3] =
            alpha_reg >= 0 ? (unsigned char)alpha_reg : ReadGsByte(p + 3);
    }

    int dst_addr = 0;
    for (int y = dsay; y < dsay + rrh; ++y)
    {
        for (int x = dsax; x < dsax + rrw; ++x)
        {
            // PSMT8H stores the 8-bit index in the top byte (bits 24..31) of the
            // PSMCT32 word at this texel; plain PSMT8 uses the packed T8 buffer.
            const unsigned char clut_index =
                (psm == PSMT8H)
                    ? ReadGsByte(GetPixelAddressPSMCT32(dbp, dbw, x, y) + 3)
                    : ReadGsByte(GetPixelAddressPSMT8(dbp, dbw, x, y));
            std::memcpy(&outbuf[dst_addr], palette[clut_index], 4);
            dst_addr += 4;
        }
    }
}

void GSHelper::DownloadImagePSMT4(unsigned char *outbuf, int dbp, int dbw,
                                  int dsax, int dsay, int rrw, int rrh,
                                  int cbp, int cbw, int csa, int alpha_reg,
                                  int psm)
{
    /* Sixteen distinct answers, so resolve them once rather than re-deriving
     * the CLUT address for every texel.  See DownloadImagePSMT8(). */
    unsigned char palette[16][4];
    for (int i = 0; i < 16; i++)
    {
        const int cy = ((i >> 3) & 1) + (csa & 0x0e);
        const int cx = (i & 0x07) + ((csa & 1) << 3);
        const int p = GetPixelAddressPSMCT32(cbp, cbw, cx, cy);
        palette[i][0] = ReadGsByte(p + 0);
        palette[i][1] = ReadGsByte(p + 1);
        palette[i][2] = ReadGsByte(p + 2);
        palette[i][3] =
            alpha_reg >= 0 ? (unsigned char)alpha_reg : ReadGsByte(p + 3);
    }

    int dst_addr = 0;
    for (int y = dsay; y < dsay + rrh; ++y)
    {
        for (int x = dsax; x < dsax + rrw; ++x)
        {
            int clut_index;
            if (psm == PSMT4HL || psm == PSMT4HH)
            {
                // "High" 4-bit formats: the index is not in a packed T4 buffer
                // but in the high nibbles of the PSMCT32 word at this texel —
                // PSMT4HL uses bits 24..27, PSMT4HH bits 28..31.  Address the
                // word with the 32-bit swizzle, then pick the nibble.
                const int p32 = GetPixelAddressPSMCT32(dbp, dbw, x, y);
                const int byte = ReadGsByte(p32 + 3);
                clut_index = (psm == PSMT4HL) ? (byte & 0x0f) : ((byte >> 4) & 0x0f);
            }
            else
            {
                const int addr = GetPixelAddressPSMT4(dbp, dbw, x, y);
                clut_index = (ReadGsByte(addr >> 1) >> ((addr & 1) << 2)) & 0x0f;
            }
            std::memcpy(&outbuf[dst_addr], palette[clut_index], 4);
            dst_addr += 4;
        }
    }
}

void GSHelper::Clear()
{
    std::fill(mem_.begin(), mem_.end(), 0);
}

namespace
{
/* The nibbles one pixel of `psm` at (x, y) occupies: the first one's address
 * (byte address * 2, plus one for a high nibble) through `first`, and how many
 * -- exactly as the Upload* functions above write them and the decoders read
 * them.  0 for a format neither handles. */
int PixelNibbles(int psm, int bp, int bw, int x, int y, int *first)
{
    switch ((PixelStorageFormat)psm)
    {
        case PSMCT32:
        case PSMZ32:
            *first = GetPixelAddressPSMCT32(bp, bw, x, y) * 2;
            return 8;
        case PSMCT24:
        case PSMZ24:
            *first = GetPixelAddressPSMCT32(bp, bw, x, y) * 2;
            return 6;
        case PSMCT16:
        case PSMCT16S:
        case PSMZ16:
        case PSMZ16S:
            *first = GetPixelAddressPSMCT16(bp, bw, x, y) * 2;
            return 4;
        case PSMT8:
            *first = GetPixelAddressPSMT8(bp, bw, x, y) * 2;
            return 2;
        case PSMT4:
            *first = GetPixelAddressPSMT4(bp, bw, x, y);
            return 1;
        case PSMT8H:
            *first = (GetPixelAddressPSMCT32(bp, bw, x, y) + 3) * 2;
            return 2;
        case PSMT4HL:
            *first = (GetPixelAddressPSMCT32(bp, bw, x, y) + 3) * 2;
            return 1;
        case PSMT4HH:
            *first = (GetPixelAddressPSMCT32(bp, bw, x, y) + 3) * 2 + 1;
            return 1;
        default:
            return 0;
    }
}

/* The pixel rectangle one 256-byte block holds in `psm` -- every pixel of an
 * aligned one lands in the same block -- and whether a whole one writes all
 * 512 of the block's nibbles.  The 24-bit and "H" formats leave some alone. */
bool BlockCell(int psm, int *w, int *h, bool *fills)
{
    switch ((PixelStorageFormat)psm)
    {
        case PSMCT32:
        case PSMZ32:
            *w = 8;
            *h = 8;
            *fills = true;
            return true;
        case PSMCT24:
        case PSMZ24:
        case PSMT8H:
        case PSMT4HL:
        case PSMT4HH:
            *w = 8;
            *h = 8;
            *fills = false;
            return true;
        case PSMCT16:
        case PSMCT16S:
        case PSMZ16:
        case PSMZ16S:
            *w = 16;
            *h = 8;
            *fills = true;
            return true;
        case PSMT8:
            *w = 16;
            *h = 16;
            *fills = true;
            return true;
        case PSMT4:
            *w = 32;
            *h = 16;
            *fills = true;
            return true;
        default:
            return false;
    }
}

constexpr int kGsBlockCount = kGsVramSize / 256;
}

UploadCoverage::UploadCoverage() : full_(kGsBlockCount / 64, 0)
{
}

void UploadCoverage::Clear()
{
    std::fill(full_.begin(), full_.end(), 0);
    partial_.clear();
}

/* Whole blocks by their bit; a block the rectangle only crosses nibble by
 * nibble.  Addresses past the end of GS memory are never written (the upload
 * drops them), so they are not marked. */
void UploadCoverage::Mark(int psm, int bp, int bw, int x0, int y0, int w, int h)
{
    int cw;
    int ch;
    bool fills;
    if (w <= 0 || h <= 0 || !BlockCell(psm, &cw, &ch, &fills))
    {
        return;
    }
    for (int cy = y0 - y0 % ch; cy < y0 + h; cy += ch)
    {
        for (int cx = x0 - x0 % cw; cx < x0 + w; cx += cw)
        {
            const int ix0 = std::max(cx, x0);
            const int ix1 = std::min(cx + cw, x0 + w);
            const int iy0 = std::max(cy, y0);
            const int iy1 = std::min(cy + ch, y0 + h);
            int first = 0;
            PixelNibbles(psm, bp, bw, ix0, iy0, &first);
            const int block = first >> 9;
            if (block < 0 || block >= kGsBlockCount)
            {
                continue;
            }
            if (fills && ix0 == cx && iy0 == cy && ix1 == cx + cw &&
                iy1 == cy + ch)
            {
                full_[(size_t)block >> 6] |= 1ull << (block & 63);
                continue;
            }
            std::array<uint64_t, 8> &nibbles = partial_[block];
            for (int y = iy0; y < iy1; y++)
            {
                for (int x = ix0; x < ix1; x++)
                {
                    const int count = PixelNibbles(psm, bp, bw, x, y, &first);
                    for (int n = 0; n < count; n++)
                    {
                        const int bit = (first + n) & 511;
                        nibbles[(size_t)bit >> 6] |= 1ull << (bit & 63);
                    }
                }
            }
        }
    }
}

/* Every nibble a read of this rectangle touches was marked.  A read past the
 * end of GS memory comes back 0 whatever was uploaded, so it depends on
 * nothing and passes. */
bool UploadCoverage::Marked(int psm, int bp, int bw, int x0, int y0, int w,
                            int h) const
{
    int cw;
    int ch;
    bool fills;
    if (w <= 0 || h <= 0)
    {
        return true;
    }
    if (!BlockCell(psm, &cw, &ch, &fills))
    {
        return false;
    }
    for (int cy = y0 - y0 % ch; cy < y0 + h; cy += ch)
    {
        for (int cx = x0 - x0 % cw; cx < x0 + w; cx += cw)
        {
            const int ix0 = std::max(cx, x0);
            const int ix1 = std::min(cx + cw, x0 + w);
            const int iy0 = std::max(cy, y0);
            const int iy1 = std::min(cy + ch, y0 + h);
            int first = 0;
            PixelNibbles(psm, bp, bw, ix0, iy0, &first);
            const int block = first >> 9;
            if (block < 0 || block >= kGsBlockCount ||
                (full_[(size_t)block >> 6] >> (block & 63) & 1) != 0)
            {
                continue;
            }
            const auto nibbles = partial_.find(block);
            if (nibbles == partial_.end())
            {
                return false;
            }
            for (int y = iy0; y < iy1; y++)
            {
                for (int x = ix0; x < ix1; x++)
                {
                    const int count = PixelNibbles(psm, bp, bw, x, y, &first);
                    for (int n = 0; n < count; n++)
                    {
                        const int bit = (first + n) & 511;
                        if ((nibbles->second[(size_t)bit >> 6] >> (bit & 63) &
                             1) == 0)
                        {
                            return false;
                        }
                    }
                }
            }
        }
    }
    return true;
}

/* ReiPan_GsUpload()'s rectangle in its own format. */
void UploadCoverage::Add(const sceGsLoadImage &image)
{
    Mark((int)image.bitbltbuf.DPSM, (int)image.bitbltbuf.DBP,
         (int)image.bitbltbuf.DBW, (int)image.trxpos.DSAX,
         (int)image.trxpos.DSAY, (int)image.trxreg.RRW, (int)image.trxreg.RRH);
}

/* What ReiPan_GsDownloadTexture() reads: every texel at TBP0/TBW, and for the
 * indexed formats the CLUT at CBP with the texture's buffer width -- all 256
 * entries for 8-bit, the CSA-selected 8x2 for 4-bit -- alpha included. */
bool UploadCoverage::Covers(const sceGsTex0 &tex0) const
{
    const int psm = (int)tex0.PSM;
    const int width = 1 << tex0.TW;
    const int height = 1 << tex0.TH;
    if (!Marked(psm, (int)tex0.TBP0, (int)tex0.TBW, 0, 0, width, height))
    {
        return false;
    }
    const int clut_width = tex0.TBW > 0 ? (int)tex0.TBW : 1;
    switch ((PixelStorageFormat)psm)
    {
        case PSMT8:
        case PSMT8H:
            return Marked(PSMCT32, (int)tex0.CBP, clut_width, 0, 0, 16, 16);
        case PSMT4:
        case PSMT4HL:
        case PSMT4HH:
            return Marked(PSMCT32, (int)tex0.CBP, clut_width,
                          ((int)tex0.CSA & 1) << 3, (int)tex0.CSA & 0x0e, 8, 2);
        default:
            return true;
    }
}
}

extern "C" {

void ReiPan_GsUploadSplitStats(unsigned *split, unsigned *inline_count)
{
    if (split != nullptr)
    {
        *split = g_gs_uploads_split.exchange(0, std::memory_order_relaxed);
    }
    if (inline_count != nullptr)
    {
        *inline_count = g_gs_uploads_inline.exchange(0, std::memory_order_relaxed);
    }
}

#if defined(REIPAN_VITA)
/* Vita: an upload whose bytes are already in place is skipped.
 *
 * The game re-sends many textures every frame, the way the PS2 streamed them
 * into its small VRAM; on the Vita's CPU the swizzle of all of them was most
 * of the frame.  An upload is skipped only when the same transfer (format,
 * buffer, rectangle) last wrote these exact bytes AND no other transfer has
 * touched any 8 KB GS page it covers since -- uploads and Clear() are the
 * only writers of GS memory, so that is the whole of what could change it. */
namespace
{
constexpr int kGsPages = ReiPan::GS::kGsVramSize / 8192;
constexpr size_t kShadowLimit = 16u * 1024u * 1024u;

struct UploadKey
{
    uint64_t a;
    uint32_t b;
    bool operator==(const UploadKey &o) const { return a == o.a && b == o.b; }
};
struct UploadKeyHash
{
    size_t operator()(const UploadKey &k) const
    {
        return (size_t)(k.a ^ (k.a >> 29) ^ ((uint64_t)k.b * 0x9e3779b1u));
    }
};
struct UploadShadow
{
    std::vector<unsigned char> bytes;
    uint32_t stamp = 0;
};

std::unordered_map<UploadKey, UploadShadow, UploadKeyHash> g_upload_shadow;
uint32_t g_page_stamp[kGsPages];
uint32_t g_stamp_counter = 1;
size_t g_shadow_bytes = 0;
uint64_t g_uploads_skipped = 0;

/* The span of GS pages a transfer can write: a contiguous superset. */
bool UploadPageSpan(const sceGsLoadImage *il, int *p0, int *p1)
{
    const int psm = (int)il->bitbltbuf.DPSM;
    const int dbp = (int)il->bitbltbuf.DBP;
    const int dbw = (int)il->bitbltbuf.DBW;
    int page_w = 64;
    int page_h = 32;
    int pages_wide = dbw;
    switch ((ReiPan::GS::PixelStorageFormat)psm)
    {
        case PSMZ16:
        case PSMZ16S:
        case PSMCT16:
        case PSMCT16S:
            page_h = 64;
            break;
        case PSMT8:
            page_w = 128;
            page_h = 64;
            pages_wide = dbw >> 1;
            break;
        case PSMT4:
            page_w = 128;
            page_h = 128;
            pages_wide = dbw >> 1;
            break;
        default:
            break;
    }
    if (pages_wide < 1)
        pages_wide = 1;
    const int x0 = (int)il->trxpos.DSAX;
    const int y0 = (int)il->trxpos.DSAY;
    const int x1 = x0 + (int)il->trxreg.RRW - 1;
    const int y1 = y0 + (int)il->trxreg.RRH - 1;
    if (x0 < 0 || y0 < 0 || x1 < x0 || y1 < y0)
        return false;
    const int base = dbp >> 5;
    *p0 = base + (y0 / page_h) * pages_wide + x0 / page_w;
    *p1 = base + (y1 / page_h) * pages_wide + x1 / page_w + ((dbp & 31) != 0 ? 1 : 0);
    return *p0 >= 0 && *p1 < kGsPages;
}

void StampPages(int p0, int p1)
{
    const uint32_t stamp = ++g_stamp_counter;
    for (int p = p0; p <= p1; p++)
        g_page_stamp[p] = stamp;
}

/* ---- deferred uploads ----------------------------------------------------
 *
 * The page-stamp skip above fails for the common case: two textures that take
 * turns in the same GS pages every frame, as the PS2's small VRAM made the
 * game do.  Neither ever finds its own bytes still in place, so both were
 * swizzled every frame -- ~1.7 MB and ~80 ms a frame in a room.
 *
 * So GS memory is no longer written when an upload arrives.  Each upload is
 * queued, and every 256-byte GS block remembers which queued (or written)
 * uploads own which of its 512 nibbles.  A texture's cache key is then made
 * from the identities of the blocks it reads instead of from their bytes:
 * the same uploads in the same places give the same key whatever happened in
 * between, so a texture that is already decoded is found again without its
 * bytes ever being swizzled.  The queue is written out (in order) only when
 * something has to read GS memory itself -- decoding a texture the cache has
 * not seen, or a GS->host store -- and an upload whose nibbles have all been
 * overwritten by later ones is dropped from it unwritten. */
struct NibbleMask
{
    uint64_t w[8];
};

bool MaskEmpty(const NibbleMask &m)
{
    uint64_t any = 0;
    for (int i = 0; i < 8; i++)
        any |= m.w[i];
    return any == 0;
}

bool MaskEqual(const NibbleMask &a, const NibbleMask &b)
{
    return std::memcmp(a.w, b.w, sizeof(a.w)) == 0;
}

bool MaskFull(const NibbleMask &m)
{
    uint64_t all = ~0ull;
    for (int i = 0; i < 8; i++)
        all &= m.w[i];
    return all == ~0ull;
}

struct BlockCover
{
    int block;
    NibbleMask mask;
    unsigned lanes;   // see "Lane form"; 0 when the mask is not whole lanes
};

struct InPlaceMemo;
struct DeferredWrite
{
    struct InPlaceMemo *memo = nullptr;   // its shape's memo, while it names this write
    uint64_t content_id = 0;
    int psm = 0, dbp = 0, dbw = 0, x = 0, y = 0, w = 0, h = 0;
    std::shared_ptr<const std::vector<unsigned char>> bytes;
    uint64_t seq = 0;          // queue order
    int refs = 0;
    bool materialized = false;
    bool dropped = false;
};

/* "Already in place" without the block walk.  Per upload shape: the last
 * write it made, its content and the identity epoch then.  The write unsets
 * w the moment any of its nibbles is overwritten (Clobber), and every path
 * that drops identities wholesale moves the epoch, so while w is set and the
 * epoch holds, every block entry that write made is still there, as made --
 * exactly what the walk would find.  Nodes live in a fixed pool and are
 * recycled, never freed: a write's back pointer stays safe to test. */
struct InPlaceMemo
{
    DeferredWrite *w = nullptr;
    uint64_t cid = 0;
    uint64_t epoch = 0;
};
inline void Clobber(DeferredWrite *w)
{
    if (w->memo != nullptr && w->memo->w == w)
        w->memo->w = nullptr;
}

struct BlockEntry
{
    DeferredWrite *write;
    NibbleMask mask;
};

struct ContentShadow
{
    std::shared_ptr<const std::vector<unsigned char>> bytes;
    uint64_t id = 0;
    const unsigned char *src = nullptr;   // the host bytes it was last taken from
    uint32_t trusted = 0;                 // reuses since the last full compare
};
/* Set during a cached send (ReiPan_GsCachedSendBegin): the same host bytes at
 * the same place are taken to be the same picture, without comparing them.
 * g_force_full: that send's periodic full check -- compare everything. */
bool g_trust_host = false;
bool g_force_full = false;

/* The same host buffer sent to the same place again is taken to hold the same
 * picture when a sample of it still matches (both ends and 32 spots between):
 * comparing every byte of ~1.5 MB of re-sent textures a frame cost ~13 ms on
 * the Vita.  A full compare still runs every 30th reuse of a copy. */
bool SampleEqual(const unsigned char *a, const unsigned char *b, size_t n)
{
    const size_t edge = n < 64 ? n : 64;
    if (std::memcmp(a, b, edge) != 0 || std::memcmp(a + n - edge, b + n - edge, edge) != 0)
        return false;
    if (n <= 512)
        return std::memcmp(a, b, n) == 0;
    const size_t step = (n - 8) / 32;
    for (size_t i = 1; i < 32; i++)
    {
        const size_t o = i * step;
        if (std::memcmp(a + o, b + o, 8) != 0)
            return false;
    }
    return true;
}
/* The last few distinct contents each transfer shape carried: a slot the
 * game refills with A, B, A, B... keeps both copies instead of re-copying. */
struct ContentRecent
{
    ContentShadow items[4];
    int next = 0;
};

constexpr int kGsBlocks = ReiPan::GS::kGsVramSize / 256;
std::vector<std::vector<BlockEntry>> g_block_entries(kGsBlocks);
/* Lane form.  Nibble n of a block is lane n % 8: the same nibble of each of
 * the block's 64 32-bit words.  The H formats write whole lanes (PSMT8H lanes
 * 6-7, PSMT4HL 6, PSMT4HH 7) and a full-block upload writes all eight, so most
 * blocks only ever hold whole-lane writes -- and the opening scene sends
 * ~22000 such block-writes a frame.  A block in lane form keeps one owner per
 * lane (each holding one reference) and an empty entry list; readers see it
 * through EntriesOf() as the entries the list would hold.  The first write
 * that is not whole lanes turns it back into entries. */
struct BlockLanes
{
    DeferredWrite *owner[8];
};
std::vector<BlockLanes> g_block_lanes(kGsBlocks, BlockLanes{});
std::vector<uint8_t> g_block_lane_form(kGsBlocks, 0);
/* Debug switches from the port: 2048 no SmallContentId, 4096 no deferral,
 * 16384 no lane form. */
unsigned g_gs_dbg = 0;
std::vector<uint64_t> g_block_id(kGsBlocks, 0);
std::vector<uint8_t> g_block_dirty(kGsBlocks, 1);
uint64_t g_gs_epoch = 1;
constexpr size_t kInPlaceMemos = 8192;
InPlaceMemo g_memo_pool[kInPlaceMemos];
size_t g_memo_used = 0;
/* Set by DeferUpload() for the DeferUploadContent() call it makes. */
InPlaceMemo *g_cur_memo = nullptr;
std::vector<DeferredWrite *> g_deferred;
size_t g_deferred_live = 0;
/* Consecutive blocks of a cover that take the same whole lanes: what the
 * lane-form paths walk, instead of each block's 72-byte cover (25000 blocks
 * a frame in a room).  lanes 0: one block that is not whole lanes. */
struct LaneRun
{
    int first;        // block
    int count;
    unsigned lanes;
    int cover_index;  // of `first` in the cover
};
struct CoverInfo
{
    std::vector<BlockCover> blocks;
    std::vector<LaneRun> runs;
};
std::unordered_map<UploadKey, CoverInfo, UploadKeyHash> g_cover_cache;
std::unordered_map<UploadKey, ContentRecent, UploadKeyHash> g_content;
uint64_t g_content_counter = 0;
uint64_t g_deferred_seq = 0;
/* Where the GS upload time goes on the Vita (reported with perf:). */
struct GsVitaStats
{
    uint64_t hash_ns = 0, cover_ns = 0, entries_ns = 0, flush_ns = 0, observer_ns = 0;
    uint64_t defers = 0, in_place = 0, covers = 0, flushes = 0, flushed = 0, trusted = 0,
             memo_hits = 0;
    uint64_t flushed_bytes = 0, fallbacks = 0, store_flushes = 0, download_flushes = 0;
    uint64_t hash_flushes = 0, check_ns = 0, blocks = 0, identity_memo = 0;
    uint64_t small_ns = 0, small_bytes = 0, cmp_ns = 0, cmp_bytes = 0, copy_ns = 0, copy_bytes = 0;
    uint64_t full_blocks = 0, entries_before = 0, lane_blocks = 0;
    uint64_t psm_blocks[64] = {}, psm_ups[64] = {}, psm_inplace[64] = {}, psm_fresh[64] = {};
};
GsVitaStats g_vstats;
int g_dump_uploads = 0;
struct TexIdentityTrack
{
    /* Sixteen: a staging slot (TBP 2bc0) carries a dozen textures a frame in
     * the mirror corridor, each a cache hit by identity -- not a reason to
     * hash bytes.  Changes are counted per window of lookups, and a quiet
     * window ends bytes mode: it used to be for life, and every lookup in
     * it flushed the queue (7 a frame, ~14 ms, in that corridor). */
    uint64_t recent[16] = {};
    int next = 0;
    int changes = 0;
    int lookups = 0;
    bool bytes = false;
};
std::unordered_map<uint64_t, TexIdentityTrack> g_tex_identity;
/* Bytes mode's answers by identity.  An identity is made of what the writes
 * that hold the bytes carried, so one seen before names the same bytes: its
 * hash is reused instead of flushing the queue and hashing them again (the
 * story menu's backdrop, 256 KB twice a frame, 30-40 ms on the Vita). */
std::unordered_map<uint64_t, uint64_t> g_identity_bytes;
std::vector<int> g_cover_slot(kGsBlocks, -1);

inline uint64_t Mix64(uint64_t h, uint64_t v)
{
    h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    h ^= h >> 31;
    h *= 0xbf58476d1ce4e5b9ull;
    h ^= h >> 29;
    return h;
}

void Unref(DeferredWrite *w)
{
    if (--w->refs > 0)
        return;
    if (w->materialized)
    {
        delete w;
    }
    else if (!w->dropped)
    {
        /* Every nibble it would write has been overwritten since: it never
         * needs writing.  The queue still holds it and deletes it. */
        w->dropped = true;
        w->bytes.reset();
        g_deferred_live--;
    }
}

inline uint64_t LanePattern(unsigned lanes)
{
    return (uint64_t)(lanes & 0xffu) * 0x0101010101010101ull;
}

/* The lanes a mask is made of; 0 when it is not whole lanes. */
unsigned MaskLanes(const NibbleMask &m)
{
    const unsigned lanes = (unsigned)(m.w[0] & 0xffu);
    const uint64_t p = LanePattern(lanes);
    for (int i = 0; i < 8; i++)
    {
        if (m.w[i] != p)
            return 0;
    }
    return lanes;
}

NibbleMask LaneMask(unsigned lanes)
{
    NibbleMask m;
    const uint64_t p = LanePattern(lanes);
    for (int i = 0; i < 8; i++)
        m.w[i] = p;
    return m;
}

/* A block's entries as readers see them, whichever form it is in.  The lane
 * view lives in one scratch list: use it before asking for another block. */
const std::vector<BlockEntry> &EntriesOf(int b)
{
    if (g_block_lane_form[(size_t)b] == 0)
        return g_block_entries[(size_t)b];
    static std::vector<BlockEntry> view;
    view.clear();
    const BlockLanes &lanes = g_block_lanes[(size_t)b];
    unsigned done = 0;
    for (int l = 0; l < 8; l++)
    {
        DeferredWrite *o = lanes.owner[l];
        if (o == nullptr || ((done >> l) & 1u) != 0)
            continue;
        unsigned mine = 0;
        for (int k = l; k < 8; k++)
        {
            if (lanes.owner[k] == o)
                mine |= 1u << k;
        }
        done |= mine;
        view.push_back(BlockEntry{o, LaneMask(mine)});
    }
    return view;
}

/* Lane form -> entries, before a write that is not whole lanes. */
void LanesToEntries(int b)
{
    if (g_block_lane_form[(size_t)b] == 0)
        return;
    BlockLanes &lanes = g_block_lanes[(size_t)b];
    std::vector<BlockEntry> &entries = g_block_entries[(size_t)b];
    entries.clear();
    unsigned done = 0;
    for (int l = 0; l < 8; l++)
    {
        DeferredWrite *o = lanes.owner[l];
        if (o == nullptr || ((done >> l) & 1u) != 0)
            continue;
        unsigned mine = 0;
        for (int k = l; k < 8; k++)
        {
            if (lanes.owner[k] == o)
                mine |= 1u << k;
        }
        done |= mine;
        entries.push_back(BlockEntry{o, LaneMask(mine)});
        o->refs -= __builtin_popcount(mine) - 1;   /* one per lane -> one per entry */
    }
    for (int l = 0; l < 8; l++)
        lanes.owner[l] = nullptr;
    g_block_lane_form[(size_t)b] = 0;
}

/* Entries -> lane form, when every entry is whole lanes (an empty block is). */
bool EntriesToLanes(int b)
{
    std::vector<BlockEntry> &entries = g_block_entries[(size_t)b];
    for (const BlockEntry &e : entries)
    {
        if (MaskLanes(e.mask) == 0)
            return false;
    }
    BlockLanes &lanes = g_block_lanes[(size_t)b];
    for (const BlockEntry &e : entries)
    {
        const unsigned mine = MaskLanes(e.mask);
        for (int l = 0; l < 8; l++)
        {
            if (((mine >> l) & 1u) != 0)
                lanes.owner[l] = e.write;
        }
        e.write->refs += __builtin_popcount(mine) - 1;
    }
    entries.clear();
    g_block_lane_form[(size_t)b] = 1;
    return true;
}

void ForgetLanes()
{
    for (size_t b = 0; b < g_block_lanes.size(); b++)
    {
        if (g_block_lane_form[b] == 0)
            continue;
        for (DeferredWrite *&o : g_block_lanes[b].owner)
        {
            if (o != nullptr)
            {
                DeferredWrite *w = o;
                o = nullptr;
                Unref(w);
            }
        }
        g_block_lane_form[b] = 0;
    }
}

void MarkAllBlocksDirty()
{
    std::fill(g_block_dirty.begin(), g_block_dirty.end(), (uint8_t)1);
}

void ApplyUpload(int psm, int dbp, int dbw, int x, int y, int w, int h,
                 const unsigned char *data)
{
    unsigned char *image = const_cast<unsigned char *>(data);
    switch ((ReiPan::GS::PixelStorageFormat)psm)
    {
        case PSMZ32:
        case PSMCT32:
            ReiPan::GS::gsHelper.UploadPSMCT32(dbp, dbw, x, y, w, h, image);
            break;
        case PSMZ24:
        case PSMCT24:
            ReiPan::GS::gsHelper.UploadPSMCT24(dbp, dbw, x, y, w, h, image);
            break;
        case PSMZ16:
        case PSMZ16S:
        case PSMCT16:
        case PSMCT16S:
            ReiPan::GS::gsHelper.UploadPSMCT16(dbp, dbw, x, y, w, h, image);
            break;
        case PSMT4:
        case PSMT4HL:
        case PSMT4HH:
            ReiPan::GS::gsHelper.UploadPSMT4(dbp, dbw, x, y, w, h, image, psm);
            break;
        case PSMT8:
        case PSMT8H:
            ReiPan::GS::gsHelper.UploadPSMT8(dbp, dbw, x, y, w, h, image, psm);
            break;
        default:
            break;
    }
}

/* Write every queued upload into GS memory, in order. */
void FlushDeferredUploads()
{
    if (g_deferred.empty())
        return;
    ReiPanProfileScope profile_scope(REIPAN_PROFILE_GS_UPLOAD);
    const uint64_t t0 = NowNs();
    g_vstats.flushes++;
    for (DeferredWrite *w : g_deferred)
    {
        if (w->dropped)
        {
            delete w;
            continue;
        }
        g_vstats.flushed++;
        g_vstats.flushed_bytes += w->bytes->size();
        ApplyUpload(w->psm, w->dbp, w->dbw, w->x, w->y, w->w, w->h, w->bytes->data());
        w->materialized = true;
        w->bytes.reset();
    }
    g_deferred.clear();
    g_deferred_live = 0;
    g_gs_frame_metrics.upload_ms += (double)(NowNs() - t0) / 1000000.0;
    g_vstats.flush_ns += NowNs() - t0;
}

/* The newest queued upload that writes into [addr, addr + size). */
uint64_t LastQueuedSeqIn(int addr, int size)
{
    uint64_t last = 0;
    if (size <= 0)
        return 0;
    const int b0 = std::max(0, addr >> 8);
    const int b1 = std::min(kGsBlocks - 1, (addr + size - 1) >> 8);
    for (int b = b0; b <= b1; b++)
    {
        for (const BlockEntry &e : EntriesOf(b))
        {
            if (!e.write->materialized && e.write->seq > last)
                last = e.write->seq;
        }
    }
    return last;
}

/* Write the queue out up to and including upload `seq`: enough for a read of
 * any region whose newest queued writer is `seq`, and still in order. */
void FlushDeferredThrough(uint64_t seq)
{
    if (seq == 0 || g_deferred.empty())
        return;
    if (seq >= g_deferred.back()->seq)
    {
        FlushDeferredUploads();
        return;
    }
    ReiPanProfileScope profile_scope(REIPAN_PROFILE_GS_UPLOAD);
    const uint64_t t0 = NowNs();
    g_vstats.flushes++;
    size_t i = 0;
    for (; i < g_deferred.size() && g_deferred[i]->seq <= seq; i++)
    {
        DeferredWrite *w = g_deferred[i];
        if (w->dropped)
        {
            delete w;
            continue;
        }
        g_vstats.flushed++;
        g_vstats.flushed_bytes += w->bytes->size();
        ApplyUpload(w->psm, w->dbp, w->dbw, w->x, w->y, w->w, w->h, w->bytes->data());
        w->materialized = true;
        w->bytes.reset();
        g_deferred_live--;
    }
    g_deferred.erase(g_deferred.begin(), g_deferred.begin() + (std::ptrdiff_t)i);
    g_gs_frame_metrics.upload_ms += (double)(NowNs() - t0) / 1000000.0;
    g_vstats.flush_ns += NowNs() - t0;
}

/* A read of these GS byte ranges needs only the queued writes into them and,
 * for each of those, the earlier queued writes into its own bytes (so that
 * overlapping writes still land in order).  The rest stay queued: a store
 * the game made every frame of a small area flushed the whole queue up to its
 * writer -- 59 texture uploads, 41 ms a frame in the heaviest rooms.
 * Debug bit 8388608: flush everything up to `need`, as before. */
void FlushDeferredForRanges(const int (*ranges)[2], int nranges, uint64_t need)
{
    if (need == 0 || g_deferred.empty())
        return;
    if ((g_gs_dbg & 8388608u) != 0)
    {
        FlushDeferredThrough(need);
        return;
    }
    size_t end = 0;
    while (end < g_deferred.size() && g_deferred[end]->seq <= need)
        end++;
    if (end == 0)
        return;
    static std::vector<std::pair<int, int>> regs;
    static std::vector<char> pick;
    regs.clear();
    for (int i = 0; i < nranges; i++)
        regs.emplace_back(ranges[i][0], ranges[i][1]);
    pick.assign(end, 0);
    size_t picked = 0;
    for (size_t k = end; k-- > 0;)
    {
        DeferredWrite *w = g_deferred[k];
        if (w->dropped)
            continue;
        sceGsLoadImage il{};
        il.bitbltbuf.DBP = (u_long)w->dbp;
        il.bitbltbuf.DBW = (u_long)w->dbw;
        il.bitbltbuf.DPSM = (u_long)w->psm;
        il.trxpos.DSAX = (u_long)w->x;
        il.trxpos.DSAY = (u_long)w->y;
        il.trxreg.RRW = (u_long)w->w;
        il.trxreg.RRH = (u_long)w->h;
        int a = 0, sz = 0;
        if (!GetUploadRegion(&il, &a, &sz) || a < 0 || sz <= 0 ||
            (int64_t)a + sz > (int64_t)ReiPan::GS::kGsVramSize)
        {
            FlushDeferredThrough(need);   // a shape the ranges cannot describe
            return;
        }
        for (const auto &r : regs)
        {
            if (a < r.first + r.second && r.first < a + sz)
            {
                pick[k] = 1;
                picked++;
                regs.emplace_back(a, sz);
                break;
            }
        }
    }
    if (picked == 0)
    {
        FlushDeferredThrough(need);   // the block bookkeeping saw a writer we did not
        return;
    }
    ReiPanProfileScope profile_scope(REIPAN_PROFILE_GS_UPLOAD);
    const uint64_t t0 = NowNs();
    g_vstats.flushes++;
    size_t keep = 0;
    for (size_t k = 0; k < g_deferred.size(); k++)
    {
        DeferredWrite *w = g_deferred[k];
        if (k < end && pick[k])
        {
            g_vstats.flushed++;
            g_vstats.flushed_bytes += w->bytes->size();
            ApplyUpload(w->psm, w->dbp, w->dbw, w->x, w->y, w->w, w->h, w->bytes->data());
            w->materialized = true;
            w->bytes.reset();
            g_deferred_live--;
            continue;
        }
        g_deferred[keep++] = w;
    }
    g_deferred.resize(keep);
    g_gs_frame_metrics.upload_ms += (double)(NowNs() - t0) / 1000000.0;
    g_vstats.flush_ns += NowNs() - t0;
}

/* Which nibbles of which blocks a transfer writes -- the same addresses the
 * swizzle writes.  Computed once per transfer shape. */
bool ComputeCoverage(int psm, int dbp, int dbw, int x0, int y0, int w, int h,
                     std::vector<BlockCover> &out)
{
    out.clear();
    const unsigned nibble_wrap = (unsigned)ReiPan::GS::kGsVramSize * 2u - 1u;
    for (int y = y0; y < y0 + h; y++)
    {
        for (int x = x0; x < x0 + w; x++)
        {
            int first = 0;
            const int n = ReiPan::GS::PixelNibbles(psm, dbp, dbw, x, y, &first);
            if (n == 0)
            {
                for (const BlockCover &c : out)
                    g_cover_slot[c.block] = -1;
                out.clear();
                return false;
            }
            for (int k = 0; k < n; k++)
            {
                const unsigned nib = ((unsigned)first + (unsigned)k) & nibble_wrap;
                const int block = (int)(nib >> 9);
                const int bit = (int)(nib & 511);
                int slot = g_cover_slot[block];
                if (slot < 0)
                {
                    slot = (int)out.size();
                    g_cover_slot[block] = slot;
                    out.push_back(BlockCover{block, {}, 0});
                }
                out[(size_t)slot].mask.w[bit >> 6] |= 1ull << (bit & 63);
            }
        }
    }
    for (const BlockCover &c : out)
        g_cover_slot[c.block] = -1;
    return !out.empty();
}

uint64_t BlockId(int b)
{
    if (g_block_dirty[(size_t)b] && g_block_lane_form[(size_t)b] != 0)
    {
        /* The same id EntriesOf() would give, without building its view:
         * one entry per owner, its mask the owner's lanes. */
        uint64_t h = Mix64(g_gs_epoch * 0x100000001b3ull, (uint64_t)b);
        const BlockLanes &lanes = g_block_lanes[(size_t)b];
        unsigned done = 0;
        for (int l = 0; l < 8; l++)
        {
            const DeferredWrite *o = lanes.owner[l];
            if (o == nullptr || ((done >> l) & 1u) != 0)
                continue;
            unsigned mine = 0;
            for (int k = l; k < 8; k++)
            {
                if (lanes.owner[k] == o)
                    mine |= 1u << k;
            }
            done |= mine;
            h = Mix64(h, o->content_id);
            const uint64_t p = LanePattern(mine);
            for (int i = 0; i < 8; i++)
                h = Mix64(h, p);
        }
        g_block_id[(size_t)b] = h;
        g_block_dirty[(size_t)b] = 0;
    }
    else if (g_block_dirty[(size_t)b])
    {
        uint64_t h = Mix64(g_gs_epoch * 0x100000001b3ull, (uint64_t)b);
        for (const BlockEntry &e : EntriesOf(b))
        {
            h = Mix64(h, e.write->content_id);
            for (int i = 0; i < 8; i++)
                h = Mix64(h, e.mask.w[i]);
        }
        g_block_id[(size_t)b] = h;
        g_block_dirty[(size_t)b] = 0;
    }
    return g_block_id[(size_t)b];
}

/* What the bytes [addr, addr + size) hold, as an identity.  A block only
 * partly inside the range contributes only the writes that reach that part:
 * a CLUT block holds many CLUTs, and one of them being animated must not
 * make every texture using a neighbour look new each frame -- which is what
 * whole-block identities did (17 "new" textures a frame, until memory ran
 * out). */
uint64_t RegionIdentity(int addr, int size, uint64_t seed)
{
    uint64_t h = seed;
    if (size <= 0)
        return h;
    const int end = addr + size;
    const int b0 = std::max(0, addr >> 8);
    const int b1 = std::min(kGsBlocks - 1, (end - 1) >> 8);
    for (int b = b0; b <= b1; b++)
    {
        const int lo = std::max(addr, b << 8) - (b << 8);
        const int hi = std::min(end, (b + 1) << 8) - (b << 8);
        if (lo == 0 && hi == 256)
        {
            h = Mix64(h, BlockId(b));
            continue;
        }
        NibbleMask range{};
        for (int nib = lo * 2; nib < hi * 2; nib++)
            range.w[nib >> 6] |= 1ull << (nib & 63);
        h = Mix64(h, Mix64(g_gs_epoch * 0x100000001b3ull, ((uint64_t)b << 20) |
                                                            ((uint64_t)lo << 10) |
                                                            (uint64_t)hi));
        for (const BlockEntry &e : EntriesOf(b))
        {
            NibbleMask m;
            uint64_t any = 0;
            for (int i = 0; i < 8; i++)
            {
                m.w[i] = e.mask.w[i] & range.w[i];
                any |= m.w[i];
            }
            if (any == 0)
                continue;
            h = Mix64(h, e.write->content_id);
            for (int i = 0; i < 8; i++)
                h = Mix64(h, m.w[i]);
        }
    }
    return h;
}

bool DeferUploadContent(int psm, int dbp, int dbw, int x, int y, int w, int h,
                        const ContentShadow &content,
                        const CoverInfo &cover_info, int n)
{
    const std::vector<BlockCover> &cover = cover_info.blocks;
    const std::vector<LaneRun> &runs = cover_info.runs;
    const uint64_t cid = content.id;
    const uint64_t te = NowNs();
    struct EntriesTimer
    {
        uint64_t t;
        ~EntriesTimer() { g_vstats.entries_ns += NowNs() - t; }
    } entries_timer{te};
    InPlaceMemo *const memo = g_cur_memo;
    g_cur_memo = nullptr;
    if (memo != nullptr && memo->w != nullptr && memo->cid == cid &&
        memo->epoch == g_gs_epoch && (g_gs_dbg & 536870912u) == 0)
    {
        g_vstats.memo_hits++;
        g_vstats.psm_ups[psm & 63]++;
        g_uploads_skipped++;
        g_vstats.in_place++;
        g_vstats.psm_inplace[psm & 63]++;
        return true;
    }
    /* Already in place: every nibble it writes still belongs to an earlier
     * upload of the same bytes to the same place. */
    auto entries_in_place = [&](const BlockCover &c) {
        for (const BlockEntry &e : EntriesOf(c.block))
        {
            if (e.write->content_id == cid && MaskEqual(e.mask, c.mask))
                return true;
        }
        return false;
    };
    bool in_place = true;
    for (const LaneRun &r : runs)
    {
        for (int k = 0; in_place && k < r.count; k++)
        {
            const int blk = r.first + k;
            if (g_block_lane_form[(size_t)blk] != 0)
            {
                /* Lane form: its entries are its owners' whole lanes, so one
                 * equal to the cover is an owner holding exactly r.lanes (a
                 * cover that is not whole lanes matches none). */
                bool found = false;
                if (r.lanes != 0)
                {
                    const BlockLanes &lanes = g_block_lanes[(size_t)blk];
                    const DeferredWrite *o = lanes.owner[__builtin_ctz(r.lanes)];
                    found = o != nullptr && o->content_id == cid;
                    for (int l = 0; found && l < 8; l++)
                    {
                        if ((((r.lanes >> l) & 1u) != 0) != (lanes.owner[l] == o))
                            found = false;
                    }
                }
                in_place = found;
            }
            else
            {
                in_place = entries_in_place(cover[(size_t)(r.cover_index + k)]);
            }
        }
        if (!in_place)
            break;
    }
    g_vstats.check_ns += NowNs() - te;
    g_vstats.blocks += cover.size();
    g_vstats.psm_blocks[psm & 63] += cover.size();
    g_vstats.psm_ups[psm & 63]++;
    if (in_place)
    {
        g_uploads_skipped++;
        g_vstats.in_place++;
        g_vstats.psm_inplace[psm & 63]++;
        return true;
    }

    {
        /* A real write: the pages it covers change (ReiPan_GsCachedSendBegin). */
        sceGsLoadImage sil{};
        sil.bitbltbuf.DBP = (u_long)dbp;
        sil.bitbltbuf.DBW = (u_long)dbw;
        sil.bitbltbuf.DPSM = (u_long)psm;
        sil.trxpos.DSAX = (u_long)x;
        sil.trxpos.DSAY = (u_long)y;
        sil.trxreg.RRW = (u_long)w;
        sil.trxreg.RRH = (u_long)h;
        int sp0 = 0, sp1 = kGsPages - 1;
        if (!UploadPageSpan(&sil, &sp0, &sp1))
        {
            sp0 = 0;
            sp1 = kGsPages - 1;
        }
        StampPages(sp0, sp1);
    }

    auto *write = new DeferredWrite;
    write->content_id = cid;
    if (memo != nullptr)
    {
        write->memo = memo;
        memo->w = write;
        memo->cid = cid;
        memo->epoch = g_gs_epoch;
    }
    write->psm = psm;
    write->dbp = dbp;
    write->dbw = dbw;
    write->x = x;
    write->y = y;
    write->w = w;
    write->h = h;
    write->bytes = content.bytes;

    /* Lanes taken from the same earlier upload, block after block, give up
     * their references in one go. */
    DeferredWrite *pend = nullptr;
    int pend_n = 0;
    auto flush_refs = [&]() {
        if (pend != nullptr)
        {
            pend->refs -= pend_n - 1;
            Unref(pend);
            pend = nullptr;
            pend_n = 0;
        }
    };
    auto entries_write = [&](const BlockCover &c) {
        LanesToEntries(c.block);
        std::vector<BlockEntry> &entries = g_block_entries[(size_t)c.block];
        g_vstats.entries_before += entries.size();
        if (MaskFull(c.mask))
        {
            g_vstats.full_blocks++;
            /* The whole block is rewritten: everyone before loses it. */
            for (const BlockEntry &e : entries)
            {
                Clobber(e.write);
                Unref(e.write);
            }
            entries.clear();
            entries.push_back(BlockEntry{write, c.mask});
            write->refs++;
            g_block_dirty[(size_t)c.block] = 1;
            return;
        }
        size_t keep = 0;
        for (size_t i = 0; i < entries.size(); i++)
        {
            BlockEntry e = entries[i];
            bool hit = false;
            for (int k = 0; k < 8; k++)
            {
                hit = hit || (e.mask.w[k] & c.mask.w[k]) != 0;
                e.mask.w[k] &= ~c.mask.w[k];
            }
            if (hit)
                Clobber(e.write);
            if (MaskEmpty(e.mask))
            {
                Unref(e.write);
                continue;
            }
            entries[keep++] = e;
        }
        entries.resize(keep);
        entries.push_back(BlockEntry{write, c.mask});
        write->refs++;
        g_block_dirty[(size_t)c.block] = 1;
    };
    const bool lanes_ok = (g_gs_dbg & 16384u) == 0;
    uint64_t lane_blocks = 0;
    for (const LaneRun &r : runs)
    {
        if (r.lanes == 0 || !lanes_ok)
        {
            flush_refs();
            for (int k = 0; k < r.count; k++)
                entries_write(cover[(size_t)(r.cover_index + k)]);
            continue;
        }
        const int lane_n = __builtin_popcount(r.lanes);
        for (int k = 0; k < r.count; k++)
        {
            const int blk = r.first + k;
            if (g_block_lane_form[(size_t)blk] == 0)
            {
                flush_refs();
                if (!EntriesToLanes(blk))
                {
                    entries_write(cover[(size_t)(r.cover_index + k)]);
                    continue;
                }
            }
            DeferredWrite **owner = g_block_lanes[(size_t)blk].owner;
            unsigned m = r.lanes;
            while (m != 0)
            {
                const int l = __builtin_ctz(m);
                m &= m - 1;
                DeferredWrite *o = owner[l];
                if (o != nullptr)
                {
                    Clobber(o);
                    if (o == pend)
                    {
                        pend_n++;
                    }
                    else
                    {
                        flush_refs();
                        pend = o;
                        pend_n = 1;
                    }
                }
                owner[l] = write;
            }
            write->refs += lane_n;
            g_block_dirty[(size_t)blk] = 1;
            lane_blocks++;
        }
    }
    flush_refs();
    g_vstats.lane_blocks += lane_blocks;
    write->seq = ++g_deferred_seq;
    g_deferred.push_back(write);
    g_deferred_live++;
    if (g_deferred_live > 3072)
    {
        /* Nothing has read GS memory for a long while: write the backlog
         * out rather than keep every copy alive. */
        FlushDeferredUploads();
    }

    /* Keep the queue from filling with dropped entries. */
    if (g_deferred.size() > 2 * g_deferred_live + 256)
    {
        size_t keep = 0;
        for (DeferredWrite *d : g_deferred)
        {
            if (d->dropped)
                delete d;
            else
                g_deferred[keep++] = d;
        }
        g_deferred.resize(keep);
    }

    int up_addr;
    int up_size;
    sceGsLoadImage il{};
    il.bitbltbuf.DBP = (u_long)dbp;
    il.bitbltbuf.DBW = (u_long)dbw;
    il.bitbltbuf.DPSM = (u_long)psm;
    il.trxpos.DSAX = (u_long)x;
    il.trxpos.DSAY = (u_long)y;
    il.trxreg.RRW = (u_long)w;
    il.trxreg.RRH = (u_long)h;
    if (GetUploadRegion(&il, &up_addr, &up_size))
    {
        g_pending_uploads.push_back({up_addr, up_size});
    }
    g_gs_frame_metrics.upload_count++;
    g_gs_frame_metrics.upload_bytes += (uint64_t)n;
    return true;
}

/* Drop every block's record of who wrote it.  The queue must be empty. */
void ForgetBlockIdentities()
{
    for (std::vector<BlockEntry> &entries : g_block_entries)
    {
        for (BlockEntry &e : entries)
            Unref(e.write);
        entries.clear();
    }
    ForgetLanes();
    g_gs_epoch++;
    MarkAllBlocksDirty();
}

void ResetUploadShadow()
{
    /* Live queued uploads are owned by block entries from here on: marked
     * written, the last Unref() below deletes them. */
    for (DeferredWrite *w : g_deferred)
    {
        if (w->dropped)
            delete w;
        else
            w->materialized = true;
    }
    g_deferred.clear();
    g_deferred_live = 0;
    for (std::vector<BlockEntry> &entries : g_block_entries)
    {
        for (BlockEntry &e : entries)
            Unref(e.write);
        entries.clear();
    }
    ForgetLanes();
    g_content.clear();
    g_tex_identity.clear();
    g_identity_bytes.clear();
    g_gs_epoch++;
    MarkAllBlocksDirty();
    g_upload_shadow.clear();
    g_shadow_bytes = 0;
    StampPages(0, kGsPages - 1);
}

UploadKey ShapeKey(int psm, int dbp, int dbw, int x, int y, int w, int h)
{
    return UploadKey{(uint64_t)dbp | ((uint64_t)dbw << 14) | ((uint64_t)psm << 20) |
                         ((uint64_t)x << 26) | ((uint64_t)y << 37),
                     (uint32_t)w | ((uint32_t)h << 12)};
}

/* The blocks (and nibbles) a transfer of this shape touches, computed once. */
const CoverInfo *CoverFor(const UploadKey &key, int psm, int dbp, int dbw,
                          int x, int y, int w, int h)
{
    auto it = g_cover_cache.find(key);
    if (it == g_cover_cache.end())
    {
        const uint64_t tc = NowNs();
        if (g_cover_cache.size() > 8192)
            g_cover_cache.clear();
        CoverInfo info;
        const bool ok = ComputeCoverage(psm, dbp, dbw, x, y, w, h, info.blocks);
        g_vstats.covers++;
        g_vstats.cover_ns += NowNs() - tc;
        if (!ok)
            return nullptr;
        for (size_t i = 0; i < info.blocks.size(); i++)
        {
            BlockCover &c = info.blocks[i];
            c.lanes = MaskLanes(c.mask);
            if (c.lanes != 0 && !info.runs.empty())
            {
                LaneRun &last = info.runs.back();
                if (last.lanes == c.lanes && last.first + last.count == c.block)
                {
                    last.count++;
                    continue;
                }
            }
            info.runs.push_back(LaneRun{c.block, 1, c.lanes, (int)i});
        }
        it = g_cover_cache.emplace(key, std::move(info)).first;
    }
    return &it->second;
}

/* The newest queued upload a read of this rectangle depends on (0: none;
 * ~0: unknown, flush everything). */
uint64_t ReadNeedSeq(int psm, int dbp, int dbw, int x, int y, int w, int h)
{
    if (g_deferred.empty())
        return 0;
    if (w <= 0 || h <= 0)
        return 0;
    const CoverInfo *cover =
        CoverFor(ShapeKey(psm, dbp, dbw, x, y, w, h), psm, dbp, dbw, x, y, w, h);
    if (cover == nullptr)
        return ~0ull;
    uint64_t last = 0;
    for (const BlockCover &c : cover->blocks)
    {
        if (g_block_lane_form[(size_t)c.block] != 0)
        {
            for (const DeferredWrite *o : g_block_lanes[(size_t)c.block].owner)
            {
                if (o != nullptr && !o->materialized && o->seq > last)
                    last = o->seq;
            }
            continue;
        }
        for (const BlockEntry &e : EntriesOf(c.block))
        {
            if (!e.write->materialized && e.write->seq > last)
                last = e.write->seq;
        }
    }
    return last;
}

/* Queue `image` instead of writing it.  False when it has to be written now
 * (a format the coverage walk does not know). */
/* A content id from the bytes themselves, for small transfers (CLUTs).  One
 * CLUT slot is refilled with more than four palettes a frame, so the recent-
 * copy ring below thrashed and each re-send got a new id -- every texture
 * using it changed identity each frame, fell back to hashing its bytes, and
 * flushed the whole queue to do it.  32-bit arithmetic (two murmur3-style
 * lanes): 64-bit multiplies are what made HashBytes slow on this CPU. */
#if defined(REIPAN_VITA) && defined(__ARM_NEON)
/* Four murmur3 lanes over 16 bytes a step: the scalar loop below ran at ~4
 * cycles a byte on the device, and every upload of up to 4 KB pays it. */
uint64_t SmallContentId(const unsigned char *data, int n)
{
    static const uint32_t kSeed[4] = {0x9747b28cu, 0x85ebca6bu, 0xc2b2ae35u, 0x27d4eb2fu};
    uint32x4_t v = veorq_u32(vld1q_u32(kSeed), vdupq_n_u32((uint32_t)n));
    const uint32x4_t c1 = vdupq_n_u32(0xcc9e2d51u);
    const uint32x4_t c2 = vdupq_n_u32(0x1b873593u);
    const uint32x4_t c3 = vdupq_n_u32(0xe6546b64u);
    int i = 0;
    for (; i + 16 <= n; i += 16)
    {
        if ((i & 31) == 0)
            __builtin_prefetch(data + i + 512);
        uint32x4_t m = vreinterpretq_u32_u8(vld1q_u8(data + i));
        m = vmulq_u32(m, c1);
        m = vsriq_n_u32(vshlq_n_u32(m, 15), m, 17);
        m = vmulq_u32(m, c2);
        v = veorq_u32(v, m);
        v = vsriq_n_u32(vshlq_n_u32(v, 13), v, 19);
        v = vaddq_u32(vmulq_n_u32(v, 5u), c3);
    }
    uint32_t lane[4];
    vst1q_u32(lane, v);
    uint32_t a = lane[0] ^ (lane[2] * 0x01000193u);
    uint32_t b = lane[1] ^ (lane[3] * 0x2127599bu);
    for (; i < n; i++)
    {
        a = (a ^ data[i]) * 0x01000193u;
        b = (b + data[i]) * 0x2127599bu;
    }
    auto fmix = [](uint32_t h) {
        h ^= h >> 16;
        h *= 0x85ebca6bu;
        h ^= h >> 13;
        h *= 0xc2b2ae35u;
        h ^= h >> 16;
        return h;
    };
    a = fmix(a ^ lane[2]);
    b = fmix(b ^ lane[3] ^ a);
    const uint64_t id = ((uint64_t)a << 32) | b;
    return id != 0 ? id : 1;
}

/* memcmp(...) == 0 at memory speed: newlib's ran at ~40 MB/s on the device
 * (1.5 MB of uploads compared a frame: 35 ms). */
bool BytesEqual(const unsigned char *a, const unsigned char *b, size_t n)
{
    size_t i = 0;
    for (; i + 64 <= n; i += 64)
    {
        __builtin_prefetch(a + i + 512);
        __builtin_prefetch(a + i + 544);
        __builtin_prefetch(b + i + 512);
        __builtin_prefetch(b + i + 544);
        const uint8x16_t d0 = veorq_u8(vld1q_u8(a + i), vld1q_u8(b + i));
        const uint8x16_t d1 = veorq_u8(vld1q_u8(a + i + 16), vld1q_u8(b + i + 16));
        const uint8x16_t d2 = veorq_u8(vld1q_u8(a + i + 32), vld1q_u8(b + i + 32));
        const uint8x16_t d3 = veorq_u8(vld1q_u8(a + i + 48), vld1q_u8(b + i + 48));
        const uint8x16_t d = vorrq_u8(vorrq_u8(d0, d1), vorrq_u8(d2, d3));
        const uint32x2_t r = vpmax_u32(vget_low_u32(vreinterpretq_u32_u8(d)),
                                       vget_high_u32(vreinterpretq_u32_u8(d)));
        if ((vget_lane_u32(r, 0) | vget_lane_u32(r, 1)) != 0)
            return false;
    }
    return std::memcmp(a + i, b + i, n - i) == 0;
}
#else
bool BytesEqual(const unsigned char *a, const unsigned char *b, size_t n)
{
    return std::memcmp(a, b, n) == 0;
}

uint64_t SmallContentId(const unsigned char *data, int n)
{
    uint32_t a = 0x9747b28cu ^ (uint32_t)n;
    uint32_t b = 0x85ebca6bu + (uint32_t)n * 0x9e3779b9u;
    int i = 0;
    for (; i + 4 <= n; i += 4)
    {
        uint32_t k;
        std::memcpy(&k, data + i, 4);
        uint32_t m = k * 0xcc9e2d51u;
        m = (m << 15) | (m >> 17);
        m *= 0x1b873593u;
        a ^= m;
        a = (a << 13) | (a >> 19);
        a = a * 5u + 0xe6546b64u;
        b = (b ^ k) * 0x01000193u;
        b ^= b >> 15;
    }
    for (; i < n; i++)
    {
        a = (a ^ data[i]) * 0x01000193u;
        b = (b + data[i]) * 0x2127599bu;
    }
    auto fmix = [](uint32_t h) {
        h ^= h >> 16;
        h *= 0x85ebca6bu;
        h ^= h >> 13;
        h *= 0xc2b2ae35u;
        h ^= h >> 16;
        return h;
    };
    const uint64_t id = ((uint64_t)fmix(a) << 32) | fmix(b ^ a);
    return id != 0 ? id : 1;
}
#endif

bool DeferUpload(const sceGsLoadImage *il, const unsigned char *image)
{
    const int psm = (int)il->bitbltbuf.DPSM;
    const int dbp = (int)il->bitbltbuf.DBP;
    const int dbw = (int)il->bitbltbuf.DBW;
    const int x = (int)il->trxpos.DSAX;
    const int y = (int)il->trxpos.DSAY;
    const int w = (int)il->trxreg.RRW;
    const int h = (int)il->trxreg.RRH;
    const int n = TextureByteSize(psm, w, h);
    if (n <= 0 || w <= 0 || h <= 0)
        return false;
    if ((g_gs_dbg & 4096u) != 0)
        return false;

    const UploadKey key = ShapeKey(psm, dbp, dbw, x, y, w, h);
    {
        static std::unordered_map<UploadKey, uint32_t, UploadKeyHash> memo_index;
        auto mi = memo_index.find(key);
        if (mi == memo_index.end())
        {
            if (g_memo_used >= kInPlaceMemos)
            {
                /* Recycle the pool: stale back pointers only ever test
                 * w == themselves, which a recycled node never is. */
                memo_index.clear();
                g_memo_used = 0;
            }
            InPlaceMemo &node = g_memo_pool[g_memo_used];
            node = InPlaceMemo{};
            mi = memo_index.emplace(key, (uint32_t)g_memo_used++).first;
        }
        g_cur_memo = &g_memo_pool[mi->second];
    }

    g_vstats.defers++;
    const CoverInfo *cover_p = CoverFor(key, psm, dbp, dbw, x, y, w, h);
    if (cover_p == nullptr)
        return false;
    const CoverInfo &cover = *cover_p;

    /* The same picture sent to the same place keeps its id however many
     * others were sent there in between: it is compared against the last
     * four this shape carried (memcmp -- a different picture usually differs
     * in its first bytes, and hashing every byte ran at ~35 MB/s here).  New
     * bytes get a new, never reused id. */
    const uint64_t th = NowNs();
    if (g_content.size() > 4096)
    {
        /* Only the reuse copies go; queued uploads keep theirs. */
        g_content.clear();
    }
    ContentRecent &recent = g_content[key];
    if (n <= 4096 && (g_gs_dbg & 2048u) == 0)
    {
        const uint64_t sid = SmallContentId(image, n);
        g_vstats.small_bytes += (uint64_t)n;
        g_vstats.small_ns += NowNs() - th;
        for (int k = 0; k < 4; k++)
        {
            ContentShadow &c = recent.items[(recent.next + 3 - k) & 3];
            if (c.bytes && c.id == sid && c.bytes->size() == (size_t)n)
            {
                g_vstats.hash_ns += NowNs() - th;
                return DeferUploadContent(psm, dbp, dbw, x, y, w, h, c, cover, n);
            }
        }
        ContentShadow &fresh = recent.items[recent.next];
        recent.next = (recent.next + 1) & 3;
        const uint64_t tcp = NowNs();
        fresh.bytes = std::make_shared<const std::vector<unsigned char>>(image, image + n);
        fresh.id = sid;
        g_vstats.copy_ns += NowNs() - tcp;
        g_vstats.copy_bytes += (uint64_t)n;
        g_vstats.hash_ns += NowNs() - th;
        return DeferUploadContent(psm, dbp, dbw, x, y, w, h, fresh, cover, n);
    }
    const uint64_t tcmp = NowNs();
    if (!g_force_full && (g_gs_dbg & 33554432u) == 0)
    {
        for (int k = 0; k < 4; k++)
        {
            ContentShadow &c = recent.items[(recent.next + 3 - k) & 3];
            if (c.bytes && c.src == image && c.bytes->size() == (size_t)n &&
                (g_trust_host || (c.trusted < 30 && SampleEqual(c.bytes->data(), image, (size_t)n))))
            {
                c.trusted++;
                g_vstats.trusted++;
                g_vstats.cmp_ns += NowNs() - tcmp;
                g_vstats.hash_ns += NowNs() - th;
                return DeferUploadContent(psm, dbp, dbw, x, y, w, h, c, cover, n);
            }
        }
    }
    for (int k = 0; k < 4; k++)
    {
        ContentShadow &c = recent.items[(recent.next + 3 - k) & 3];
        if (c.bytes && c.bytes->size() == (size_t)n &&
            BytesEqual(c.bytes->data(), image, (size_t)n))
        {
            c.src = image;
            c.trusted = 0;
            g_vstats.cmp_ns += NowNs() - tcmp;
            g_vstats.cmp_bytes += (uint64_t)n;
            if (g_dump_uploads)
                SDL_Log("gsdump: dbp %04x dbw %d psm %02x %d,%d %dx%d n %d recent %d upl %d",
                        dbp, dbw, psm, x, y, w, h, n, k, g_upload_suppressed ? 1 : 0);
            g_vstats.hash_ns += NowNs() - th;
            return DeferUploadContent(psm, dbp, dbw, x, y, w, h, c, cover, n);
        }
    }
    if (g_dump_uploads)
        SDL_Log("gsdump: dbp %04x dbw %d psm %02x %d,%d %dx%d n %d NEW", dbp, dbw, psm, x, y, w,
                h, n);
    g_vstats.cmp_ns += NowNs() - tcmp;
    ContentShadow &fresh = recent.items[recent.next];
    recent.next = (recent.next + 1) & 3;
    const uint64_t tcp = NowNs();
    fresh.bytes = std::make_shared<const std::vector<unsigned char>>(image, image + n);
    fresh.src = image;
    fresh.trusted = 0;
    g_vstats.copy_ns += NowNs() - tcp;
    g_vstats.copy_bytes += (uint64_t)n;
    /* From the bytes, like a small transfer: a picture pushed out of the
     * four-copy ring by others cycling through the same slot (five PSMT8
     * textures a frame at TBP 2bc0) comes back with the id it had, so the
     * textures reading it keep theirs instead of falling back to hashing
     * their bytes -- which flushed the whole queue, ~8 ms, twice a frame.
     * Only a ring miss pays for the hash. */
    fresh.id = SmallContentId(image, n);
    g_vstats.psm_fresh[psm & 63]++;
    if (fresh.id == 0)
        fresh.id = 1;
    g_vstats.hash_ns += NowNs() - th;
    return DeferUploadContent(psm, dbp, dbw, x, y, w, h, fresh, cover, n);
}
}  // namespace

extern "C" unsigned long long ReiPan_GsUploadsSkipped(void)
{
    return g_uploads_skipped;
}

extern "C" void ReiPan_GsSetDebug(unsigned value)
{
    g_gs_dbg = value;
}

extern "C" void ReiPan_GsDumpUploads(int on)
{
    g_dump_uploads = on;
}

extern "C" void ReiPan_GsVitaStats(char *buf, int size, unsigned frames)
{
    if (buf == nullptr || size <= 0)
        return;
    const double f = frames > 0 ? (double)frames : 1.0;
    const GsVitaStats &v = g_vstats;
    size_t cover_blocks = 0;
    for (const auto &kv : g_cover_cache)
        cover_blocks += kv.second.blocks.capacity();
    size_t queued_bytes = 0;
    for (const DeferredWrite *w : g_deferred)
        if (!w->dropped && w->bytes)
            queued_bytes += w->bytes->size();
    SDL_snprintf(buf, (size_t)size,
                 "gsv: defer %.0f/f (in place %.0f) hash %.1f cover %.1f (%.1f new/f) "
                 "entries %.1f (check %.1f, %.0f blk/f) obs %.1f | flush %.1f ms (%.2f/f, %.0f up/f, %.0f KB/f; "
                 "dl %.2f st %.2f hash %.2f, memo %.2f) fallback %.2f/f queue %u | mem: cover %u shapes %.1f MB, "
                 "queued %.1f MB, content %u",
                 v.defers / f, v.in_place / f, v.hash_ns / 1e6 / f, v.cover_ns / 1e6 / f,
                 v.covers / f, v.entries_ns / 1e6 / f, v.check_ns / 1e6 / f, v.blocks / f, v.observer_ns / 1e6 / f,
                 v.flush_ns / 1e6 / f, v.flushes / f, v.flushed / f,
                 v.flushed_bytes / 1024.0 / f, v.download_flushes / f, v.store_flushes / f,
                 v.hash_flushes / f, v.identity_memo / f, v.fallbacks / f, (unsigned)g_deferred.size(),
                 (unsigned)g_cover_cache.size(),
                 cover_blocks * sizeof(BlockCover) / 1048576.0, queued_bytes / 1048576.0,
                 (unsigned)g_content.size());
    {
        char line[700];
        int len = SDL_snprintf(line, sizeof(line), "gsblk: written %.0f/f lane %.0f/f full %.0f/f, entries seen %.2f/blk |",
                               (v.blocks - 0) / f, v.lane_blocks / f, v.full_blocks / f,
                               v.blocks ? (double)v.entries_before / (double)v.blocks : 0.0);
        for (int p = 0; p < 64 && len < (int)sizeof(line) - 40; p++)
            if (v.psm_ups[p] != 0)
                len += SDL_snprintf(line + len, sizeof(line) - (size_t)len, " psm%02x %.0f up (%.0f inpl %.1f new) %.0f blk",
                                    p, v.psm_ups[p] / f, v.psm_inplace[p] / f, v.psm_fresh[p] / f, v.psm_blocks[p] / f);
        SDL_Log("%s", line);
    }
    SDL_Log("gshash: small %.1f ms (%.0f KB/f) cmp %.1f ms (%.0f KB/f matched) copy %.1f ms (%.0f KB/f) trusted %.1f/f memo %.1f/f",
            v.small_ns / 1e6 / f, v.small_bytes / 1024.0 / f, v.cmp_ns / 1e6 / f,
            v.cmp_bytes / 1024.0 / f, v.copy_ns / 1e6 / f, v.copy_bytes / 1024.0 / f,
            v.trusted / f, v.memo_hits / f);
    g_vstats = GsVitaStats{};
}
#endif

void ReiPan_GsClear(void)
{
#if defined(REIPAN_VITA)
    ResetUploadShadow();
#endif
    ReiPan::GS::gsHelper.Clear();
    g_first_upload_done = false;
    g_pending_uploads.clear();
    g_pending_uploads.push_back({0, ReiPan::GS::kGsVramSize});
}

void ReiPan_GsSetUploadSuppressed(int suppressed)
{
    g_upload_suppressed = suppressed != 0;
}

void ReiPan_GsSetUploadObserver(void (*observer)(const sceGsLoadImage *image,
                                                 void *user),
                                void *user)
{
    g_upload_observer = observer;
    g_upload_observer_user = user;
}

/* A send the caller repeats every frame unchanged (the font pack): after one
 * full send, the next may be skipped whole while no page it wrote has been
 * written since -- every real write stamps its pages (DeferUploadContent,
 * the fallback and Clear stamp all).  The caller forces a full send now and
 * then, for host bytes that might have changed. */
namespace
{
struct CachedSend
{
    bool valid = false;
    const void *key = nullptr;
    std::vector<int> pages;
    std::vector<uint32_t> stamps;
};
CachedSend g_cached_send[4];
int g_cached_recording = -1;
bool g_cached_page[kGsPages];
}

extern "C" int ReiPan_GsCachedSendBegin(int id, const void *key, int force)
{
    if (id < 0 || id >= 4)
        return 0;
    CachedSend &c = g_cached_send[id];
    if (!force && c.valid && c.key == key && (g_gs_dbg & 33554432u) == 0)
    {
        bool same = true;
        for (size_t i = 0; same && i < c.pages.size(); i++)
            same = g_page_stamp[c.pages[i]] == c.stamps[i];
        if (same)
            return 1;
    }
    c.valid = false;
    c.key = key;
    std::memset(g_cached_page, 0, sizeof(g_cached_page));
    g_cached_recording = id;
    g_trust_host = !force && (g_gs_dbg & 33554432u) == 0;
    g_force_full = force != 0;
    return 0;
}

extern "C" void ReiPan_GsCachedSendEnd(int id)
{
    if (id < 0 || id >= 4 || g_cached_recording != id)
        return;
    g_cached_recording = -1;
    g_trust_host = false;
    g_force_full = false;
    CachedSend &c = g_cached_send[id];
    c.pages.clear();
    c.stamps.clear();
    for (int p = 0; p < kGsPages; p++)
    {
        if (g_cached_page[p])
        {
            c.pages.push_back(p);
            c.stamps.push_back(g_page_stamp[p]);
        }
    }
    c.valid = !c.pages.empty();
}

void ReiPan_GsUpload(sceGsLoadImage *image_load, unsigned char *image)
{
    if (image_load == nullptr || image == nullptr || g_upload_suppressed)
    {
        return;
    }
#if defined(REIPAN_VITA)
    ReiPan_VitaGsPageWritten((unsigned int)image_load->bitbltbuf.DBP);
#endif
    if (g_cached_recording >= 0)
    {
        int p0 = 0, p1 = kGsPages - 1;
        if (!UploadPageSpan(image_load, &p0, &p1))
        {
            p0 = 0;
            p1 = kGsPages - 1;
        }
        for (int p = p0; p <= p1; p++)
            g_cached_page[p] = true;
    }

    ReiPanProfileScope profile_scope(REIPAN_PROFILE_GS_UPLOAD);

    g_first_upload_done = true;
    if (g_upload_observer != nullptr)
    {
#if defined(REIPAN_VITA)
        const uint64_t to = NowNs();
#endif
        g_upload_observer(image_load, g_upload_observer_user);
#if defined(REIPAN_VITA)
        g_vstats.observer_ns += NowNs() - to;
#endif
    }

#if defined(REIPAN_VITA)
    if (DeferUpload(image_load, image))
    {
        return;
    }
    g_vstats.fallbacks++;
    /* Not deferrable: write it now, behind everything queued, and forget
     * what any block was -- the identities no longer describe memory, and an
     * "already in place" skip trusting them would leave this write's bytes
     * where an older upload's belong. */
    FlushDeferredUploads();
    ForgetBlockIdentities();
#endif

    int up_addr;
    int up_size;
    if (GetUploadRegion(image_load, &up_addr, &up_size))
    {
        g_pending_uploads.push_back({up_addr, up_size});
    }

    const uint64_t t0 = NowNs();
    const int upload_w = (int)image_load->trxreg.RRW;
    const int upload_h = (int)image_load->trxreg.RRH;

    switch ((ReiPan::GS::PixelStorageFormat)image_load->bitbltbuf.DPSM)
    {
        case PSMZ32:
        case PSMCT32:
            ReiPan::GS::gsHelper.UploadPSMCT32(
                image_load->bitbltbuf.DBP, image_load->bitbltbuf.DBW,
                image_load->trxpos.DSAX, image_load->trxpos.DSAY,
                upload_w, upload_h, image);
            break;
        case PSMZ24:
        case PSMCT24:
            ReiPan::GS::gsHelper.UploadPSMCT24(
                image_load->bitbltbuf.DBP, image_load->bitbltbuf.DBW,
                image_load->trxpos.DSAX, image_load->trxpos.DSAY,
                upload_w, upload_h, image);
            break;
        case PSMZ16:
        case PSMZ16S:
        case PSMCT16:
        case PSMCT16S:
            ReiPan::GS::gsHelper.UploadPSMCT16(
                image_load->bitbltbuf.DBP, image_load->bitbltbuf.DBW,
                image_load->trxpos.DSAX, image_load->trxpos.DSAY,
                upload_w, upload_h, image);
            break;
        case PSMT4:
        case PSMT4HL:
        case PSMT4HH:
            ReiPan::GS::gsHelper.UploadPSMT4(
                image_load->bitbltbuf.DBP, image_load->bitbltbuf.DBW,
                image_load->trxpos.DSAX, image_load->trxpos.DSAY,
                upload_w, upload_h, image, (int)image_load->bitbltbuf.DPSM);
            break;
        case PSMT8:
        case PSMT8H:
            ReiPan::GS::gsHelper.UploadPSMT8(
                image_load->bitbltbuf.DBP, image_load->bitbltbuf.DBW,
                image_load->trxpos.DSAX, image_load->trxpos.DSAY,
                upload_w, upload_h, image, (int)image_load->bitbltbuf.DPSM);
            break;
        default:
            break;
    }

    g_gs_frame_metrics.upload_count++;
    g_gs_frame_metrics.upload_bytes +=
        TextureByteSize((int)image_load->bitbltbuf.DPSM, upload_w, upload_h);
    g_gs_frame_metrics.upload_ms += (double)(NowNs() - t0) / 1000000.0;
}

void ReiPan_GsStore(sceGsStoreImage *sp, unsigned char *out)
{
    if (sp == nullptr || out == nullptr)
    {
        return;
    }
#if defined(REIPAN_VITA)
    if (!g_deferred.empty())
    {
        /* Only what writes into the region read back has to be in memory:
         * the game reads a small area each frame, and flushing the whole
         * queue for it made every upload a real one again. */
        const uint64_t need = ReadNeedSeq(
            (int)sp->bitbltbuf.SPSM, (int)sp->bitbltbuf.SBP, (int)sp->bitbltbuf.SBW,
            (int)sp->trxpos.SSAX, (int)sp->trxpos.SSAY, (int)sp->trxreg.RRW,
            (int)sp->trxreg.RRH);
        if (need != 0)
        {
            g_vstats.store_flushes++;
            sceGsLoadImage il{};
            il.bitbltbuf.DBP = sp->bitbltbuf.SBP;
            il.bitbltbuf.DBW = sp->bitbltbuf.SBW;
            il.bitbltbuf.DPSM = sp->bitbltbuf.SPSM;
            il.trxpos.DSAX = sp->trxpos.SSAX;
            il.trxpos.DSAY = sp->trxpos.SSAY;
            il.trxreg.RRW = sp->trxreg.RRW;
            il.trxreg.RRH = sp->trxreg.RRH;
            int range[1][2] = {{0, 0}};
            if (GetUploadRegion(&il, &range[0][0], &range[0][1]))
                FlushDeferredForRanges(range, 1, need);
            else
                FlushDeferredThrough(need);
        }
    }
#endif

    const int sbp = (int)sp->bitbltbuf.SBP;
    const int sbw = (int)sp->bitbltbuf.SBW;
    const int spsm = (int)sp->bitbltbuf.SPSM;
    const int x = (int)sp->trxpos.SSAX;
    const int y = (int)sp->trxpos.SSAY;
    const int w = (int)sp->trxreg.RRW;
    const int h = (int)sp->trxreg.RRH;
    const int size = TextureByteSize(spsm, w, h);

    switch ((ReiPan::GS::PixelStorageFormat)spsm)
    {
        case PSMZ32:
        case PSMCT32:
            ReiPan::GS::gsHelper.DownloadPSMCT32(out, sbp, sbw, x, y, w, h);
            break;
        case PSMZ24:
        case PSMCT24:
            ReiPan::GS::gsHelper.StorePSMCT24(out, sbp, sbw, x, y, w, h);
            break;
        case PSMZ16:
        case PSMZ16S:
        case PSMCT16:
        case PSMCT16S:
            ReiPan::GS::gsHelper.StorePSMCT16(out, sbp, sbw, x, y, w, h);
            break;
        case PSMT8:
        case PSMT8H:
            ReiPan::GS::gsHelper.StorePSMT8(out, sbp, sbw, x, y, w, h);
            break;
        case PSMT4:
        case PSMT4HL:
        case PSMT4HH:
            ReiPan::GS::gsHelper.StorePSMT4(out, sbp, sbw, x, y, w, h);
            break;
        default:
            if (size > 0)
            {
                std::memset(out, 0, (size_t)size);
            }
            break;
    }
}

/*
 * Push opaque colour outwards into fully transparent texels.
 *
 * The GS alpha test IS emulated now (SetTestRegister() forwards to
 * ReiPan_RendererSetGsTestRegister), but it does not make this unnecessary,
 * and the reason is worth writing down because the old note here had it
 * wrong.  Measured over a full session -- 574,618 TEST writes, 7 distinct
 * values -- the strongest test this game ever asks for is GREATER against
 * AREF 0x00, i.e. "discard fully transparent" and nothing more.  So the
 * hardware kept every partly-transparent edge texel too.
 *
 * What throws the edge off is the bilinear filter, not the test.  At the PS2's
 * 640x448 a texel was a pixel; magnified to a modern window the filter reaches
 * across the cut-out boundary and pulls the RGB stored *behind* it into the
 * silhouette, and cut-out art routinely leaves the artist's backdrop colour
 * there -- black on an interior sheet, fog on an outdoor one, which is why
 * trees read as outlines against a night sky.
 *
 * Replacing an invisible texel's RGB with its visible neighbours' does not
 * change any fragment the GS would have drawn -- alpha is untouched, and at
 * alpha 0 the RGB is unobservable on its own.  It only decides what the filter
 * blends towards at the boundary, which becomes the leaf's own colour.  Two
 * rings is all a non-mipmapped bilinear tap can reach.
 */
static void BleedTransparentTexels(unsigned char *rgba, int width, int height)
{
    if (rgba == nullptr || width <= 1 || height <= 1)
    {
        return;
    }

    const size_t count = (size_t)width * (size_t)height;

    /* Most textures are fully opaque and must leave here having done nothing
     * but read alpha -- no allocation, no writes.  A fully transparent one has
     * nothing to bleed from.  Keep this ahead of everything below. */
    size_t transparent = 0;
    for (size_t i = 0; i < count; i++)
    {
        transparent += rgba[i * 4 + 3] == 0;
    }
    if (transparent == 0 || transparent == count)
    {
        return;
    }

    /*
     * Scratch reused across textures rather than allocated per call.  A room
     * switch decodes ~60 textures back to back, and at 256x256 the buffers this
     * replaces were 64 KiB apiece plus a full copy of one of them per pass.
     * thread_local because nothing here is shared and the download path is not
     * promised to stay single-threaded.  The lists only ever grow, so a large
     * texture sizes them once for the rest of the session.
     */
    static thread_local std::vector<unsigned char> known;
    static thread_local std::vector<size_t>        interior;
    static thread_local std::vector<size_t>        border;
    static thread_local std::vector<size_t>        newly_filled;

    try
    {
        known.assign(count, 0);
        if (interior.size() < transparent)
        {
            interior.resize(transparent);
        }
        if (border.size() < transparent)
        {
            border.resize(transparent);
        }
        if (newly_filled.size() < transparent)
        {
            newly_filled.resize(transparent);
        }
    }
    catch (const std::bad_alloc &)
    {
        /* Skipping the bleed only costs this one texture a filtered edge. */
        return;
    }

    /*
     * Hot loops address the scratch through raw pointers.  These are indexed
     * eight times per transparent texel per pass, and an unoptimised build does
     * not inline std::vector::operator[], so the checked accessor was itself a
     * measurable share of the work.
     */
    unsigned char *kn = known.data();
    size_t        *in = interior.data();
    size_t        *bo = border.data();
    size_t        *nf = newly_filled.data();
    size_t         n_in = 0;
    size_t         n_bo = 0;

    /*
     * `known` marks every texel whose RGB may be used as a source: opaque to
     * begin with, plus whatever earlier passes filled in.  Without it a second
     * pass would keep re-averaging the same first ring instead of stepping
     * outwards, because a bled texel still reads alpha 0.
     *
     * The transparent texels also go into work lists here, which is what turns
     * each pass below from a sweep of the whole image into a sweep of only the
     * texels that can still change -- and the list shrinks again once the first
     * pass has filled the outer ring.  Interior and border are kept apart
     * because the interior case, which is nearly all of them, can reach its
     * eight neighbours by fixed offsets with no per-tap bounds test.
     */
    for (int y = 0; y < height; y++)
    {
        const size_t row      = (size_t)y * (size_t)width;
        const bool   edge_row = (y == 0 || y + 1 == height);

        for (int x = 0; x < width; x++)
        {
            const size_t index = row + (size_t)x;

            if (rgba[index * 4 + 3] != 0)
            {
                kn[index] = 1;
            }
            else if (!edge_row && x > 0 && x + 1 < width)
            {
                in[n_in++] = index;
            }
            else
            {
                bo[n_bo++] = index;
            }
        }
    }

    const ptrdiff_t w         = (ptrdiff_t)width;
    const ptrdiff_t offset[8] = {-w - 1, -w, -w + 1, -1, 1, w - 1, w, w + 1};

    for (int pass = 0; pass < 2; pass++)
    {
        size_t n_nf = 0;

        for (size_t slot = 0; slot < n_in; slot++)
        {
            const size_t   index  = in[slot];
            unsigned char *texel  = rgba + index * 4;
            int            sum[3] = {0, 0, 0};
            int            taps   = 0;

            for (int k = 0; k < 8; k++)
            {
                const size_t si = (size_t)((ptrdiff_t)index + offset[k]);

                if (!kn[si])
                {
                    continue;
                }

                const unsigned char *n = rgba + si * 4;

                sum[0] += n[0];
                sum[1] += n[1];
                sum[2] += n[2];
                taps++;
            }

            if (taps == 0)
            {
                continue;
            }

            /* Alpha stays 0: this texel is still invisible, it just no
             * longer drags a foreign colour into the filter. */
            texel[0] = (unsigned char)(sum[0] / taps);
            texel[1] = (unsigned char)(sum[1] / taps);
            texel[2] = (unsigned char)(sum[2] / taps);
            nf[n_nf++] = index;
        }

        for (size_t slot = 0; slot < n_bo; slot++)
        {
            const size_t   index  = bo[slot];
            const int      x      = (int)(index % (size_t)width);
            const int      y      = (int)(index / (size_t)width);
            unsigned char *texel  = rgba + index * 4;
            int            sum[3] = {0, 0, 0};
            int            taps   = 0;

            for (int dy = -1; dy <= 1; dy++)
            {
                for (int dx = -1; dx <= 1; dx++)
                {
                    const int sx = x + dx;
                    const int sy = y + dy;

                    if ((dx == 0 && dy == 0) || sx < 0 || sy < 0 ||
                        sx >= width || sy >= height ||
                        !kn[(size_t)sy * width + sx])
                    {
                        continue;
                    }

                    const unsigned char *n =
                        rgba + ((size_t)sy * width + sx) * 4;

                    sum[0] += n[0];
                    sum[1] += n[1];
                    sum[2] += n[2];
                    taps++;
                }
            }

            if (taps == 0)
            {
                continue;
            }

            texel[0] = (unsigned char)(sum[0] / taps);
            texel[1] = (unsigned char)(sum[1] / taps);
            texel[2] = (unsigned char)(sum[2] / taps);
            nf[n_nf++] = index;
        }

        if (n_nf == 0)
        {
            break;
        }

        /*
         * `known` is deliberately published only here, between passes.  Holding
         * it frozen for the duration of a pass is what makes the bleed step one
         * ring outwards per pass instead of running away along a row, and it is
         * also why a pass needs no particular ordering: it writes only texels
         * that are unknown and reads only texels that are known.
         */
        for (size_t i = 0; i < n_nf; i++)
        {
            kn[nf[i]] = 1;
        }

        /* Retire the filled texels so the second pass visits only what is
         * still unresolved. */
        size_t keep = 0;
        for (size_t slot = 0; slot < n_in; slot++)
        {
            if (!kn[in[slot]])
            {
                in[keep++] = in[slot];
            }
        }
        n_in = keep;

        keep = 0;
        for (size_t slot = 0; slot < n_bo; slot++)
        {
            if (!kn[bo[slot]])
            {
                bo[keep++] = bo[slot];
            }
        }
        n_bo = keep;
    }
}

unsigned char *ReiPan_GsDownloadTexture(sceGsTex0 *tex0, uint64_t *hash)
{
    if (hash != nullptr)
    {
        *hash = 0;
    }

    if (!g_first_upload_done || tex0 == nullptr)
    {
        return nullptr;
    }
#if defined(REIPAN_VITA)
    /* All of it: the decoders can read past the region the identity covers
     * (CLUT layout, buffer width), and a picture decoded from a half-written
     * page stays cached under its identity -- invisible models.  Decodes are
     * rare once the cache is warm. */
    if (!g_deferred.empty())
        g_vstats.download_flushes++;
    FlushDeferredUploads();
#endif

    const int width = 1 << tex0->TW;
    const int height = 1 << tex0->TH;
    if (width <= 0 || height <= 0 || width > 4096 || height > 4096)
    {
        return nullptr;
    }

    const uint64_t t0 = NowNs();
    if (hash != nullptr)
    {
        *hash = ReiPan_GetTextureHash(tex0);
    }

    g_texture_buffer.resize((size_t)width * (size_t)height * 4);

    switch ((ReiPan::GS::PixelStorageFormat)tex0->PSM)
    {
        case PSMCT32:
            ReiPan::GS::gsHelper.DownloadPSMCT32(
                g_texture_buffer.data(), tex0->TBP0, tex0->TBW, 0, 0,
                width, height);
            break;
        case PSMCT24:
        {
            int dst_addr = 0;
            for (int y = 0; y < height; y++)
            {
                for (int x = 0; x < width; x++)
                {
                    const int addr =
                        GetPixelAddressPSMCT32(tex0->TBP0, tex0->TBW, x, y);
                    g_texture_buffer[(size_t)dst_addr + 0] = ReadGsByte(addr + 0);
                    g_texture_buffer[(size_t)dst_addr + 1] = ReadGsByte(addr + 1);
                    g_texture_buffer[(size_t)dst_addr + 2] = ReadGsByte(addr + 2);
                    /*
                     * PSMCT24 has no stored alpha component.  TEXA supplies
                     * TA0 on the GS; use the normal opaque value here until
                     * the shared draw-environment register is host-tracked.
                     */
                    g_texture_buffer[(size_t)dst_addr + 3] = 0x80;
                    dst_addr += 4;
                }
            }
            break;
        }
        case PSMCT16:
        case PSMCT16S:
        {
            int dst_addr = 0;
            for (int y = 0; y < height; y++)
            {
                for (int x = 0; x < width; x++)
                {
                    const int addr = GetPixelAddressPSMCT16(tex0->TBP0, tex0->TBW, x, y);
                    const uint16_t p =
                        (uint16_t)ReadGsByte(addr + 0) |
                        ((uint16_t)ReadGsByte(addr + 1) << 8);
                    ReiPan::GS::ExpandPSMCT16Pixel(p, &g_texture_buffer[(size_t)dst_addr]);
                    dst_addr += 4;
                }
            }
            break;
        }
        case PSMT4:
        case PSMT4HL:
        case PSMT4HH:
        {
            const int clut_width = GetTex0BufferWidth(tex0);
            ReiPan::GS::gsHelper.DownloadImagePSMT4(
                g_texture_buffer.data(), tex0->TBP0, tex0->TBW, 0, 0,
                width, height, tex0->CBP, clut_width, tex0->CSA, -1,
                (int)tex0->PSM);
            break;
        }
        case PSMT8:
        case PSMT8H:
        {
            const int clut_width = GetTex0BufferWidth(tex0);
            ReiPan::GS::gsHelper.DownloadImagePSMT8(
                g_texture_buffer.data(), tex0->TBP0, tex0->TBW, 0, 0,
                width, height, tex0->CBP, clut_width, -1, (int)tex0->PSM);
            break;
        }
        default:
            return nullptr;
    }

    for (size_t i = 3; i < g_texture_buffer.size(); i += 4)
    {
        /*
         * TEX0.TCC=RGB tells the GS to ignore texture alpha.  The host shader
         * always samples RGBA, so represent that mode with opaque sampled
         * alpha and leave the vertex/material alpha in control.
         */
        if (g_download_raw_alpha)
        {
            g_texture_buffer[i] = tex0->TCC == 0 ? 0x80 : g_texture_buffer[i];
            continue;
        }
        g_texture_buffer[i] =
            tex0->TCC == 0 ? 0xff : AdjustPS2Alpha(g_texture_buffer[i]);
    }

    BleedTransparentTexels(g_texture_buffer.data(), width, height);

    g_gs_frame_metrics.download_count++;
    g_gs_frame_metrics.download_bytes += width * height * 4;
    g_gs_frame_metrics.download_ms += (double)(NowNs() - t0) / 1000000.0;

    return g_texture_buffer.data();
}

unsigned char *ReiPan_GsDownloadTextureRawAlpha(sceGsTex0 *tex0)
{
    g_download_raw_alpha = true;
    unsigned char *texels = ReiPan_GsDownloadTexture(tex0, nullptr);
    g_download_raw_alpha = false;
    return texels;
}

uint64_t ReiPan_GetTextureHash(sceGsTex0 *tex0)
{
    int addr;
    int size;
    int clut_addr;
    int clut_size;

    if (!g_first_upload_done || !GetRawTextureRegion(tex0, &addr, &size))
    {
        return 0;
    }

    uint64_t tex0_value = 0;
    std::memcpy(&tex0_value, tex0, sizeof(tex0_value));

#if defined(REIPAN_VITA)
    /* From what the blocks hold, not their bytes: see DeferUpload(). */
    const bool has_clut = GetClutRegion(tex0, &clut_addr, &clut_size) != 0;
    uint64_t hash = RegionIdentity(addr, size, 0x7265697061ull);
    hash = HashBytes(&tex0_value, (int)sizeof(tex0_value), hash);
    if (has_clut)
    {
        hash = RegionIdentity(clut_addr, clut_size, Mix64(hash, 0xc1u));
    }
    hash = hash != 0 ? hash : 1;

    /* A TEX0 whose identity keeps changing while its bytes may not (the same
     * bytes arriving through different transfers): hash the bytes after all,
     * as before deferral, rather than decode it anew every frame. */
    TexIdentityTrack &track = g_tex_identity[tex0_value];
    bool seen = false;
    for (uint64_t r : track.recent)
        seen = seen || r == hash;
    if (!seen)
    {
        track.recent[track.next] = hash;
        track.next = (track.next + 1) & 15;
        track.changes++;
    }
    if (++track.lookups >= 240)
    {
        /* A window: bytes mode while identities keep coming, off when calm. */
        if (track.bytes && track.changes < 4)
            track.bytes = false;
        track.lookups = 0;
        track.changes = 0;
    }
    if (!track.bytes && track.changes >= 12)
    {
        track.bytes = true;
        static int logged = 0;
        if (logged < 24)
        {
            logged++;
            SDL_Log("gs: TEX0 %016llx (TBP0 %04x TBW %u PSM %u %ux%u CBP %04x) "
                    "changes identity every frame; hashing its bytes",
                    (unsigned long long)tex0_value, (unsigned)tex0->TBP0,
                    (unsigned)tex0->TBW, (unsigned)tex0->PSM, 1u << tex0->TW,
                    1u << tex0->TH, (unsigned)tex0->CBP);
        }
    }
    if (track.bytes)
    {
        const auto known = g_identity_bytes.find(hash);
        if (known != g_identity_bytes.end() && (g_gs_dbg & 8192u) == 0)
        {
            g_vstats.identity_memo++;
            return known->second;
        }
        uint64_t need = LastQueuedSeqIn(addr, size);
        if (has_clut)
            need = std::max(need, LastQueuedSeqIn(clut_addr, clut_size));
        if (need != 0)
        {
            g_vstats.hash_flushes++;
            const int ranges[2][2] = {{addr, size},
                                      {has_clut ? clut_addr : 0, has_clut ? clut_size : 0}};
            FlushDeferredForRanges(ranges, has_clut ? 2 : 1, need);
        }
        uint64_t bytes_hash = HashBytes(&ReiPan::GS::gsHelper.mem_[(size_t)addr], size, 0);
        bytes_hash = HashBytes(&tex0_value, (int)sizeof(tex0_value), bytes_hash);
        if (has_clut)
            bytes_hash = HashBytes(&ReiPan::GS::gsHelper.mem_[(size_t)clut_addr], clut_size,
                                   bytes_hash);
        bytes_hash = bytes_hash != 0 ? bytes_hash : 1;
        if (g_identity_bytes.size() >= 8192)
            g_identity_bytes.clear();
        g_identity_bytes[hash] = bytes_hash;
        return bytes_hash;
    }
    return hash;
#else
    uint64_t hash = HashBytes(&ReiPan::GS::gsHelper.mem_[(size_t)addr], size, 0);
    hash = HashBytes(&tex0_value, (int)sizeof(tex0_value), hash);

    if (GetClutRegion(tex0, &clut_addr, &clut_size))
    {
        hash = HashBytes(&ReiPan::GS::gsHelper.mem_[(size_t)clut_addr], clut_size, hash);
    }

    return hash;
#endif
}

void ReiPan_GsResetFrameMetrics(void)
{
    g_gs_last_frame = g_gs_frame_metrics;
    g_gs_frame_metrics = {0, 0, 0.0, 0, 0, 0.0};
}

int ReiPan_GsGetUploadCount(void) { return (int)g_gs_last_frame.upload_count; }
int ReiPan_GsGetUploadBytes(void) { return (int)g_gs_last_frame.upload_bytes; }
/* The frame currently being accumulated, not the rolled-over snapshot the
 * three above read.  ReiPan_GsResetFrameMetrics() rolls and zeroes this at the
 * end of the frame, so a caller that runs before that -- the stutter note --
 * reads these directly and must not delta them against a previous value. */
uint64_t ReiPan_GsGetUploadCountLive(void) { return g_gs_frame_metrics.upload_count; }
uint64_t ReiPan_GsGetUploadBytesLive(void) { return g_gs_frame_metrics.upload_bytes; }
float ReiPan_GsGetUploadMs(void) { return (float)g_gs_last_frame.upload_ms; }
int ReiPan_GsGetDownloadCount(void) { return (int)g_gs_last_frame.download_count; }
int ReiPan_GsGetDownloadBytes(void) { return (int)g_gs_last_frame.download_bytes; }
float ReiPan_GsGetDownloadMs(void) { return (float)g_gs_last_frame.download_ms; }

int ReiPan_GsHasPendingUploads(void)
{
    return g_pending_uploads.empty() ? 0 : 1;
}

void ReiPan_GsConsumePendingUploads(void (*cb)(int addr, int size, void *ud), void *ud)
{
    /* Image packets commonly rewrite overlapping GS pages.  Passing every
     * packet through separately made the renderer rescan its complete TEX0
     * lookup table once per upload during a room's first draw.  Invalidation
     * depends only on the union of the written bytes, so sort and merge that
     * union before invoking the callback. */
    std::sort(g_pending_uploads.begin(), g_pending_uploads.end(),
              [](const GsUploadRegion &a, const GsUploadRegion &b) {
                  return a.addr < b.addr;
              });
    size_t merged_count = 0;
    for (const GsUploadRegion &region : g_pending_uploads)
    {
        if (region.size <= 0)
        {
            continue;
        }
        const int64_t start64 = std::max<int64_t>(0, region.addr);
        const int64_t end64 = std::min<int64_t>(
            ReiPan::GS::kGsVramSize,
            (int64_t)region.addr + (int64_t)region.size);
        if (end64 <= start64)
        {
            continue;
        }

        const int start = (int)start64;
        const int end = (int)end64;
        if (merged_count != 0)
        {
            GsUploadRegion &previous = g_pending_uploads[merged_count - 1];
            const int previous_end = previous.addr + previous.size;
            if (start <= previous_end)
            {
                previous.size = std::max(previous_end, end) - previous.addr;
                continue;
            }
        }
        g_pending_uploads[merged_count++] = {start, end - start};
    }
    g_pending_uploads.resize(merged_count);

    if (cb != nullptr)
    {
        for (const auto &r : g_pending_uploads)
        {
            cb(r.addr, r.size, ud);
        }
    }
    g_pending_uploads.clear();
}

void ReiPan_GetTextureGsRegion(sceGsTex0 *tex0, int *out_addr, int *out_size)
{
    if (out_addr == nullptr || out_size == nullptr)
    {
        return;
    }

    if (!GetTextureInvalidationRegion(tex0, out_addr, out_size))
    {
        *out_addr = 0;
        *out_size = 0;
    }
}
}

std::vector<unsigned char> ReiPan::GS::TakeDownloadedTexture()
{
    std::vector<unsigned char> texture;
    texture.swap(g_texture_buffer);
    return texture;
}

#include "vita_impl_names.h"   // first: this file implements the VitaImpl_* side
// vitaGL 2D path for ReiPan: sprites, solid quads, font glyphs and
// screen-space triangles -- what the title screen, menus, subtitles and HUD
// are made of.
//
// Coordinates arrive in the PS2's 640x448 frame.  Colours follow the GS:
// textured vertex colour 0x80 = 1.0 (modulate is Ct * Cv * 2), untextured
// colour 0..255, alpha 0x80 = 1.0.  Blending follows the GS ALPHA register
// as far as fixed-function blending can express it.

#include <vitaGL.h>
#include "vita_glrt.h"

#include <SDL3/SDL_log.h>
#include <SDL3/SDL_timer.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <vector>

#include "reipan/gs/reipan_gs_c.h"
#include "reipan/rendering/reipan_renderer.h"
#include "reipan/rendering/reipan_video.h"

#include "vita_renderer_internal.h"

namespace
{
// ── GS register state ──────────────────────────────────────────────────────
struct GsAlpha
{
    int a = 0, b = 1, c = 0, d = 1;  // (Cs - Cd) * As + Cd
    int fix = 0x80;
};
GsAlpha g_alpha;

struct GsTest
{
    bool ate = false;
    int atst = 0;
    int aref = 0;
};
GsTest g_test;
int g_2d_alpha_test_depth = 0;

struct GsScissor
{
    int x0 = 0, y0 = 0, x1 = 639, y1 = 447;
};
GsScissor g_scissor;
bool g_scissor_empty = false;   // the last ChooseScissor() box has no area

// ── textures ───────────────────────────────────────────────────────────────
struct TexEntry
{
    GLuint name = 0;
    int width = 0;
    int height = 0;
    unsigned long long last_used = 0;
    // Extra factor for UVs given normalised to the TEX0 page (ST): 1 for an
    // ordinary texture, page size / copy size for a screen capture.
    float st_u = 1.0f;
    float st_v = 1.0f;
    // Handed out by ReiPan_RendererResolveTexture(): valid for the session,
    // so never evicted.
    bool pinned = false;
    // A screen capture: its pixel size is the scene's scale of the GS size,
    // never a power of two.
    bool capture = false;
};

std::unordered_map<uint64_t, TexEntry> g_by_hash;   // content hash -> texture

// TEX0 bits -> content hash, plus the GS memory the texture reads so a GS
// upload only drops the entries it overlaps (as the desktop renderer does);
// clearing the whole map on every upload re-hashed every texture every frame.
struct Tex0Entry
{
    uint64_t hash;
    int gs_addr;
    int gs_size;
};
std::unordered_map<uint64_t, Tex0Entry> g_tex0_hash;

// Bytes of every texture in g_by_hash, kept as entries come and go so the
// per-frame budget check (EvictForMemory) does not walk the whole cache.
double g_by_hash_bytes = 0.0;
double TexBytes(const TexEntry &t)
{
    return (double)t.width * (double)t.height * 4.0;
}

/* The last answers of ResolveTexture(), by TEX0 bits: a 3D frame resolves the
 * same few hundred TEX0s again and again, two hash-map lookups each.  An
 * answer holds while its g_tex0_hash mapping and its g_by_hash entry do.  A GS
 * write that drops a mapping drops that TEX0's answer only (dozens of uploads
 * a frame in game would otherwise drop them all); an erase from g_by_hash
 * (eviction, rare) moves the epoch on, which drops them all. */
struct ResolveMemo
{
    uint64_t bits = 0;
    TexEntry *tex = nullptr;
    uint32_t epoch = 0;
};
ResolveMemo g_resolve_memo[256];
uint32_t g_tex_epoch = 1;
ResolveMemo &ResolveMemoSlot(uint64_t bits)
{
    const uint64_t h = bits ^ (bits >> 14) ^ (bits >> 29) ^ (bits >> 41);
    return g_resolve_memo[h & 255u];
}

const sceGsTex0 *g_font_tex0[8] = {};
sceGsTex0 g_font_tex0_store[8];

uint64_t Tex0Bits(const sceGsTex0 *tex0)
{
    uint64_t v;
    std::memcpy(&v, tex0, sizeof(v));
    return v;
}

/* GPU memory is finite and the cache only shed textures after 600 frames:
 * past a budget, drop the least recently used ones not drawn in the last two
 * frames (vitaGL defers the deletion until the GPU is done with them). */
void EvictForMemory(unsigned long long now)
{
    static unsigned long long checked = ~0ull;
    if (checked == now)
        return;
    checked = now;
    /* The GPU pools hold ~220 MB; 64 made a menu with 61 MB of pictures
     * evict and decode them anew every frame (70 ms of texture work). */
    constexpr double kBudget = 128.0 * 1048576.0;
    constexpr double kTarget = 112.0 * 1048576.0;
    double bytes = g_by_hash_bytes;
    if (bytes <= kBudget)
        return;
    std::vector<std::pair<unsigned long long, uint64_t>> old;
    for (const auto &kv : g_by_hash)
    {
        if (!kv.second.pinned && kv.second.last_used + 2 < now)
            old.emplace_back(kv.second.last_used, kv.first);
    }
    std::sort(old.begin(), old.end());
    unsigned evicted = 0;
    for (const auto &o : old)
    {
        if (bytes <= kTarget)
            break;
        auto it = g_by_hash.find(o.second);
        bytes -= TexBytes(it->second);
        g_by_hash_bytes -= TexBytes(it->second);
        glDeleteTextures(1, &it->second.name);
        g_by_hash.erase(it);
        ++g_tex_epoch;
        ++g_census.evict_mem;
        ++evicted;
    }
    static int logged = 0;
    if (logged < 40)
    {
        logged++;
        SDL_Log("vglmem: texture cache over budget: evicted %u, now %.1f MB", evicted,
                bytes / 1048576.0);
    }
}

void EvictOldTextures()
{
    const unsigned long long now = ReiPan_RendererGetFrameIndex();
    if ((g_vita_dbg & 1048576u) == 0)
    {
        EvictForMemory(now);   // debug bit 1048576: off (A/B)
    }
    // A cache that grows by many textures a frame must not wait ten seconds
    // to shed them: past this many, anything unused for half a second goes.
    constexpr size_t kSoftLimit = 1500;
    const bool crowded = g_by_hash.size() > kSoftLimit;
    static unsigned long long last_crowded = 0;
    if (crowded && now != last_crowded)
    {
        last_crowded = now;
    }
    else if ((now & 127) != 0)
    {
        return;
    }
    const unsigned long long max_age = crowded ? 30 : 600;
    for (auto it = g_by_hash.begin(); it != g_by_hash.end();)
    {
        if (!it->second.pinned && now - it->second.last_used > max_age)
        {
            glDeleteTextures(1, &it->second.name);
            ++g_census.tex_del;
            g_by_hash_bytes -= TexBytes(it->second);
            it = g_by_hash.erase(it);
            ++g_tex_epoch;
        }
        else
        {
            ++it;
        }
    }
}

void OnGsWrite(int addr, int size, void *)
{
    if (size <= 0)
    {
        return;
    }
    for (auto it = g_tex0_hash.begin(); it != g_tex0_hash.end();)
    {
        const Tex0Entry &e = it->second;
        if (addr < e.gs_addr + e.gs_size && e.gs_addr < addr + size)
        {
            ResolveMemo &memo = ResolveMemoSlot(it->first);
            if (memo.bits == it->first)
                memo.tex = nullptr;
            it = g_tex0_hash.erase(it);
        }
        else
        {
            ++it;
        }
    }
}

}  // namespace

void VitaTextureCacheStats(unsigned *count, double *mb)
{
    *count = (unsigned)g_by_hash.size();
    *mb = g_by_hash_bytes / 1048576.0;
}

namespace
{

// ── movies ─────────────────────────────────────────────────────────────────
// The decoder (sdk/libmpeg_video.cpp) hands finished RGBA frames to
// reipan_video.cpp instead of writing them to GS memory, so a draw that
// samples the movie's texture page takes the latest frame from there -- the
// same swap the desktop renderer does in GetVideoTexture().
//
// glTexSubImage2D cost ~26 ms per movie frame on the Vita.  Instead each
// frame is copied straight into the texture's own memory
// (vglGetTexDataPointer), into one of three textures in turn so the GPU can
// still be sampling the last two while the next is written.
constexpr int kVideoRing = 3;
TexEntry g_video_ring[kVideoRing];
int g_video_current = 0;
unsigned int g_video_generation = ~0u;
std::vector<unsigned char> g_video_rgba;

void VideoSetupTexture(TexEntry &t, int w, int h)
{
    if (t.name == 0)
    {
        glGenTextures(1, &t.name);
    }
    glBindTexture(GL_TEXTURE_2D, t.name);
    std::vector<unsigned char> black((size_t)w * (size_t)h * 4u, 0);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, black.data());
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    t.width = w;
    t.height = h;
}

bool IsVideoTex0(const sceGsTex0 *tex0)
{
    // The title album draws photos at the movie's block too; those are
    // smaller pages, and only 24/32-bit pages are the movie.
    return (tex0->PSM == 0x00 || tex0->PSM == 0x01) &&
           ReiPan_VideoMatchesTexture(tex0->TBP0, tex0->TW, tex0->TH) != 0;
}

TexEntry *VideoTexture(const sceGsTex0 *tex0)
{
    const int want_w = 1 << tex0->TW;
    const int want_h = 1 << tex0->TH;

    // A new movie, or a new page size: start from black, not from the
    // previous movie's last frame.
    const unsigned int generation = ReiPan_VideoGeneration();
    if (g_video_ring[0].width != want_w || g_video_ring[0].height != want_h ||
        g_video_generation != generation)
    {
        for (TexEntry &t : g_video_ring)
        {
            VideoSetupTexture(t, want_w, want_h);
        }
        g_video_current = 0;
        g_video_generation = generation;
    }

    // One decoded picture per frame; a second draw of the same page in the
    // same frame keeps what is already there.
    int frame_w = 0;
    int frame_h = 0;
    if (ReiPan::Video::AcquireFrame(g_video_rgba, &frame_w, &frame_h) &&
        frame_w > 0 && frame_h > 0 && frame_w <= want_w && frame_h <= want_h &&
        g_video_rgba.size() == (size_t)frame_w * (size_t)frame_h * 4u)
    {
        ++g_vita_perf.video_frames;
        const int next = (g_video_current + 1) % kVideoRing;
        glBindTexture(GL_TEXTURE_2D, g_video_ring[next].name);
        unsigned char *dst = static_cast<unsigned char *>(vglGetTexDataPointer(GL_TEXTURE_2D));
        if (dst != nullptr && want_w >= 8)
        {
            // vitaGL keeps RGBA8 linear with rows padded to 8 texels; the
            // page width is a power of two, so the stride is want_w * 4.
            const size_t stride = (size_t)want_w * 4u;
            const size_t row = (size_t)frame_w * 4u;
            const unsigned char *src = g_video_rgba.data();
            for (int y = 0; y < frame_h; ++y)
            {
                std::memcpy(dst + (size_t)y * stride, src + (size_t)y * row, row);
            }
        }
        else
        {
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, frame_w, frame_h, GL_RGBA,
                            GL_UNSIGNED_BYTE, g_video_rgba.data());
        }
        g_video_current = next;
    }
    TexEntry &cur = g_video_ring[g_video_current];
    glBindTexture(GL_TEXTURE_2D, cur.name);
    cur.last_used = ReiPan_RendererGetFrameIndex();
    return &cur;
}

// ── screen captures ────────────────────────────────────────────────────────
// The host side of the GS copies that read the frame drawn so far: LocalCopy*
// (ReiPan_RendererCaptureGsBlock) into an effect's scratch page, and the
// effects that sample the frame buffer itself as a texture.  Nothing is ever
// drawn into emulated GS memory, so without this those draws sampled black --
// the dark middle of the screen in game.
//
// Each captured GS block gets a texture + framebuffer at its logical size
// scaled to the scene target's resolution.  Its rows are stored top first,
// like every uploaded texture, so the 2D path samples it unchanged.
struct CaptureSlot
{
    unsigned int addr = 0;
    int logical_w = 0;
    int logical_h = 0;
    int pix_w = 0;                  // texture size in pixels
    int pix_h = 0;
    GLuint fbo = 0;
    TexEntry tex;
    unsigned long long order = 0;   // 0: never written
    bool valid = false;
    // An upload to the address came after the last capture: the page holds
    // what was uploaded, not a picture of the screen (ReiPan_VitaGsPageWritten).
    bool superseded = false;
};
std::vector<CaptureSlot *> g_capture_slots;
unsigned long long g_capture_order = 0;
constexpr unsigned int kCaptureSceneAddr = 0xFFFFFFFEu;  // frame-buffer reads
CaptureSlot *g_pause_slot = nullptr;
unsigned int g_pause_addr = 0;
bool g_pause_pending = false;
bool g_pause_valid = false;

void Replay2DDepth();

CaptureSlot *CreateCaptureSlot(unsigned int addr, int logical_w, int logical_h)
{
    if (logical_w <= 0 || logical_h <= 0 || VitaSceneTexture() == 0)
    {
        return nullptr;
    }
    int scene_w = 0, scene_h = 0;
    ReiPan_RendererGetRenderSize(&scene_w, &scene_h);
    auto *slot = new CaptureSlot;
    ++g_census.cap_new;
    slot->addr = addr;
    slot->logical_w = logical_w;
    slot->logical_h = logical_h;
    const int tw = std::max(1, logical_w * scene_h / 448);
    const int th = std::max(1, logical_h * scene_h / 448);
    glGenTextures(1, &slot->tex.name);
    glBindTexture(GL_TEXTURE_2D, slot->tex.name);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, tw, th, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenFramebuffers(1, &slot->fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, slot->fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                           slot->tex.name, 0);
    const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    VitaBindScene();
    Replay2DDepth();
    if (status != GL_FRAMEBUFFER_COMPLETE)
    {
        SDL_Log("vita: capture %04x %dx%d: framebuffer incomplete (0x%x)", addr,
                logical_w, logical_h, status);
        glDeleteFramebuffers(1, &slot->fbo);
        glDeleteTextures(1, &slot->tex.name);
        delete slot;
        return nullptr;
    }
    slot->pix_w = tw;
    slot->pix_h = th;
    SDL_Log("vita: capture %04x %dx%d -> %dx%d", addr, logical_w, logical_h, tw, th);
    return slot;
}

CaptureSlot *DeclareCaptureSlot(unsigned int addr, int logical_w, int logical_h)
{
    for (CaptureSlot *slot : g_capture_slots)
    {
        if (slot->addr == addr && slot->logical_w == logical_w &&
            slot->logical_h == logical_h)
        {
            return slot;
        }
    }
    CaptureSlot *slot = CreateCaptureSlot(addr, logical_w, logical_h);
    if (slot != nullptr)
    {
        g_capture_slots.push_back(slot);
    }
    return slot;
}

// The newest capture of `addr` (of width `logical_w`, 0 = any), or null when
// the newest one failed -- an older picture of the block must not show through.
CaptureSlot *FindLatestCaptureSlot(unsigned int addr, int logical_w)
{
    CaptureSlot *latest = nullptr;
    for (CaptureSlot *slot : g_capture_slots)
    {
        if (slot->addr == addr && slot->order != 0 &&
            (logical_w == 0 || slot->logical_w == logical_w) &&
            (latest == nullptr || slot->order > latest->order))
        {
            latest = slot;
        }
    }
    return latest != nullptr && latest->valid ? latest : nullptr;
}

// Copies the scene drawn so far (src null) or another capture into `dst`.
extern "C" unsigned long long ReiPan_VitaNowNs(void);
unsigned long long g_cap_ns = 0;
unsigned g_cap_n = 0;
extern "C" void VitaCaptureStats(double *ms, unsigned *n)
{
    *ms = (double)g_cap_ns / 1e6;
    *n = g_cap_n;
    g_cap_ns = 0;
    g_cap_n = 0;
}

struct CapTimer
{
    unsigned long long t = ReiPan_VitaNowNs();
    ~CapTimer() { g_cap_ns += ReiPan_VitaNowNs() - t; ++g_cap_n; }
};

bool CopyIntoCapture(CaptureSlot &dst, const CaptureSlot *src)
{
    CapTimer cap_timer;
    const GLuint source = src != nullptr ? src->tex.name : VitaSceneTexture();
    if (source == 0 || dst.fbo == 0)
    {
        return false;
    }
    VTRACE("T cap copy %x %dx%d (%dx%d) from %s tex %u", dst.addr, dst.logical_w,
           dst.logical_h, dst.pix_w, dst.pix_h, src != nullptr ? "capture" : "scene", source);
    glBindFramebuffer(GL_FRAMEBUFFER, dst.fbo);
    // The scene is in GL orientation (bottom row first) and captures are top
    // row first, so a copy from the scene flips; a copy between captures not.
    VitaDrawTextureRect(source, 0, 0, dst.pix_w, dst.pix_h, src == nullptr);
    VitaBindScene();
    Replay2DDepth();
    if (g_vtrace > 0)
    {
        glFinish();
        SDL_Log("T cap gpu ok");
    }
    return true;
}

void MarkCapture(CaptureSlot &slot, bool ok)
{
    slot.order = ++g_capture_order;
    slot.valid = ok;
    slot.superseded = false;
}

// A GS upload to `dbp` (reipan_gs.cpp): the page now holds those pixels, so a
// capture kept under the address must stop standing in for it -- the photo
// the game uploads to 0x2bc0 showed the refraction scratch's old copy, or
// nothing, in its place.
extern "C" void ReiPan_VitaGsPageWritten(unsigned int dbp)
{
    for (CaptureSlot *slot : g_capture_slots)
    {
        if (slot->addr == dbp && !slot->superseded)
        {
            slot->superseded = true;
            slot->valid = false;
        }
    }
}

TexEntry *CaptureTexEntry(CaptureSlot &slot, const sceGsTex0 *tex0)
{
    // UVs in texels are relative to the copy's logical size; ST UVs to the
    // TEX0 page, which can be bigger than the copy inside it.
    slot.tex.width = slot.logical_w;
    slot.tex.height = slot.logical_h;
    slot.tex.st_u = (float)(1 << tex0->TW) / (float)slot.logical_w;
    slot.tex.st_v = (float)(1 << tex0->TH) / (float)slot.logical_h;
    slot.tex.last_used = ReiPan_RendererGetFrameIndex();
    slot.tex.capture = true;
    return &slot.tex;
}

bool IsColourPsm(const sceGsTex0 *tex0)
{
    return tex0->PSM == 0 /* PSMCT32 */ || tex0->PSM == 1 /* PSMCT24 */;
}

// The frame buffers are 640x448 at GS blocks 0x0000 and 0x1180; nothing else
// can live below the Z buffer at 0x2300.
bool IsFramebufferTex0(const sceGsTex0 *tex0)
{
    return tex0->TBW == 10 && IsColourPsm(tex0) &&
           (tex0->TBP0 == 0x0000 || tex0->TBP0 == 0x1180);
}

// For a TEX0 that reads a captured block: the capture (*out set), or skip
// (*out null).  Returns false for an ordinary texture.
bool ResolveCapture(const sceGsTex0 *tex0, TexEntry **out)
{
    *out = nullptr;
    if (!IsColourPsm(tex0))
    {
        return false;
    }
    if (IsFramebufferTex0(tex0))
    {
        if ((g_vita_dbg & 524288u) != 0)
        {
            return true;   // A/B: no frame copies -- skip the draw
        }
        ++g_census.cap;
        CaptureSlot *slot = DeclareCaptureSlot(kCaptureSceneAddr, 640, 448);
        if (slot == nullptr)
        {
            return false;   // no scene target: old behaviour
        }
        const bool ok = CopyIntoCapture(*slot, nullptr);
        MarkCapture(*slot, ok);
        if (ok)
        {
            *out = CaptureTexEntry(*slot, tex0);
        }
        return true;
    }
    const int width = (int)tex0->TBW * 64;
    if (CaptureSlot *slot = FindLatestCaptureSlot(tex0->TBP0, width))
    {
        *out = CaptureTexEntry(*slot, tex0);
        return true;
    }
    // Declared but not (successfully) written: there is nothing decodable at
    // that GS address, so drawing it would show garbage.  Matched on width as
    // well, because the screen saver samples 0x2bc0 as a real 256 px texture.
    for (const CaptureSlot *slot : g_capture_slots)
    {
        if (slot->addr == tex0->TBP0 && slot->logical_w == width && !slot->superseded)
        {
            return true;
        }
    }
    return false;
}

TexEntry *ResolveTexture(const sceGsTex0 *tex0)
{
    if (tex0 == nullptr)
    {
        return nullptr;
    }

    const uint64_t t0 = VitaPerfNow();
    if (IsVideoTex0(tex0))
    {
        TexEntry *video = VideoTexture(tex0);
        g_vita_perf.video_ticks += VitaPerfNow() - t0;
        return video;
    }
    {
        TexEntry *capture = nullptr;
        if (ResolveCapture(tex0, &capture))
        {
            return capture;
        }
    }
    struct Timer
    {
        uint64_t start;
        ~Timer() { g_vita_perf.resolve_ticks += VitaPerfNow() - start; }
    } timer{t0};

    // A GS upload since the last lookup drops the TEX0s whose memory it hit.
    if (ReiPan_GsHasPendingUploads())
    {
        const uint64_t tc = VitaPerfNow();
        ReiPan_GsConsumePendingUploads(OnGsWrite, nullptr);
        g_vita_perf.consume_ticks += VitaPerfNow() - tc;
    }

    const uint64_t bits = Tex0Bits(tex0);
    ++g_vita_perf.resolves;
    ResolveMemo &memo = ResolveMemoSlot(bits);
    if (memo.epoch == g_tex_epoch && memo.bits == bits && memo.tex != nullptr &&
        (g_vita_dbg & 8388608u) == 0)
    {
        ++g_vita_perf.resolve_memo;
        memo.tex->last_used = ReiPan_RendererGetFrameIndex();
        return memo.tex;
    }
    uint64_t hash = 0;
    bool bits_mapped = false;
    auto cached = g_tex0_hash.find(bits);
    if (cached != g_tex0_hash.end())
    {
        ++g_vita_perf.resolve_mapped;
        hash = cached->second.hash;
        bits_mapped = true;
    }
    else
    {
        const uint64_t th = VitaPerfNow();
        hash = ReiPan_GetTextureHash(const_cast<sceGsTex0 *>(tex0));
        g_vita_perf.texhash_ticks += VitaPerfNow() - th;
        ++g_vita_perf.hashes;
        {
            // Which TEX0s are hashed again and again (their mapping dropped).
            static std::unordered_map<uint64_t, uint32_t> hashed_for;
            static int logged = 0;
            const uint32_t n = ++hashed_for[bits];
            if (logged < 40 && (n == 64 || n == 1024 || n == 16384))
            {
                logged++;
                SDL_Log("vita: TEX0 %016llx hashed %u times: PSM %x TBP0 %x TBW %u %ux%u "
                        "CBP %x CPSM %x, last took %.2f ms",
                        (unsigned long long)bits, n, (unsigned)tex0->PSM,
                        (unsigned)tex0->TBP0, (unsigned)tex0->TBW, 1u << tex0->TW,
                        1u << tex0->TH, (unsigned)tex0->CBP, (unsigned)tex0->CPSM,
                        (double)(VitaPerfNow() - th) * 1000.0 / (double)SDL_GetPerformanceFrequency());
            }
        }
        if (hash == 0)
        {
            return nullptr;
        }
        Tex0Entry e{hash, 0, 0};
        ReiPan_GetTextureGsRegion(const_cast<sceGsTex0 *>(tex0), &e.gs_addr, &e.gs_size);
        if (e.gs_size > 0)
        {
            g_tex0_hash[bits] = e;
            bits_mapped = true;
        }
    }
    // Only an answer whose TEX0 stays mapped is remembered: an unmapped one is
    // hashed afresh every time, as GS writes cannot drop it.
    const auto remember = [&](TexEntry *t) {
        if (bits_mapped)
        {
            memo.bits = bits;
            memo.tex = t;
            memo.epoch = g_tex_epoch;
        }
        return t;
    };

    auto found = g_by_hash.find(hash);
    if (found != g_by_hash.end())
    {
        found->second.last_used = ReiPan_RendererGetFrameIndex();
        return remember(&found->second);
    }

    uint64_t ignored = 0;
    unsigned char *rgba = ReiPan_GsDownloadTexture(const_cast<sceGsTex0 *>(tex0), &ignored);
    ++g_vita_perf.downloads;
    if (rgba == nullptr)
    {
        return nullptr;
    }

    TexEntry entry;
    entry.width = 1 << tex0->TW;
    entry.height = 1 << tex0->TH;
    entry.last_used = ReiPan_RendererGetFrameIndex();
    ++g_census.tex_new;
    {
        /* Which TEX0s keep making new textures: each is a full decode and
         * upload, so one that does it every frame is worth knowing by name. */
        static std::unordered_map<uint64_t, uint32_t> made_for;
        static int logged = 0;
        const uint32_t n = ++made_for[bits];
        if (logged < 40 && (n == 8 || n == 64 || n == 512))
        {
            logged++;
            SDL_Log("vita: TEX0 %016llx made its %uth texture: PSM %x TBP0 %x TBW %u %dx%d "
                    "CBP %x CPSM %x CSA %u, %s",
                    (unsigned long long)bits, n, (unsigned)tex0->PSM, (unsigned)tex0->TBP0,
                    (unsigned)tex0->TBW, entry.width, entry.height, (unsigned)tex0->CBP,
                    (unsigned)tex0->CPSM, (unsigned)tex0->CSA,
                    bits_mapped ? "mapped" : "unmapped");
        }
    }
    VTRACE("T tex+ %dx%d psm %x tbp %x", entry.width, entry.height, (unsigned)tex0->PSM,
           (unsigned)tex0->TBP0);
    g_census.tex_w = std::max(g_census.tex_w, (uint32_t)entry.width);
    g_census.tex_h = std::max(g_census.tex_h, (uint32_t)entry.height);
    glGenTextures(1, &entry.name);
    glBindTexture(GL_TEXTURE_2D, entry.name);
    while (glGetError() != GL_NO_ERROR)
    {
    }
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, entry.width, entry.height, 0,
                 GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    if (glGetError() == GL_OUT_OF_MEMORY)
    {
        ++g_census.oom;
        static int logged = 0;
        if (logged < 40)
        {
            logged++;
            SDL_Log("vglmem: OUT OF MEMORY creating %dx%d texture (vram %.1f ram %.1f MB free)",
                    entry.width, entry.height, vglMemFree(VGL_MEM_VRAM) / 1048576.0,
                    vglMemFree(VGL_MEM_RAM) / 1048576.0);
        }
    }
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    TexEntry *made = &(g_by_hash[hash] = entry);
    g_by_hash_bytes += TexBytes(*made);
    return remember(made);
}

// ── fixed-function state for one 2D draw ───────────────────────────────────
struct BlendChoice
{
    GLenum eq = GL_FUNC_ADD;
    GLenum src = GL_SRC_ALPHA;
    GLenum dst = GL_ONE_MINUS_SRC_ALPHA;
};
#define glBlendEquation(e) (choice->eq = (e))
#define glBlendFunc(s, d) (choice->src = (s), choice->dst = (d))
void ChooseBlend(float *alpha_scale, BlendChoice *choice)
{
    *alpha_scale = 1.0f;
    const GsAlpha &al = g_alpha;

    GLenum src_factor = GL_SRC_ALPHA;
    if (al.c == 2)
    {
        // FIX weight: there is no constant blend colour on sceGxm, so fold it
        // into the vertex alpha instead.
        *alpha_scale = (float)al.fix / 128.0f;
    }
    else if (al.c == 1)
    {
        src_factor = GL_DST_ALPHA;
    }

    if (al.a == 0 && al.b == 1 && al.d == 1)          // (Cs-Cd)*A + Cd
    {
        glBlendEquation(GL_FUNC_ADD);
        glBlendFunc(src_factor, src_factor == GL_DST_ALPHA ? GL_ONE_MINUS_DST_ALPHA
                                                           : GL_ONE_MINUS_SRC_ALPHA);
    }
    else if (al.a == 0 && al.b == 2 && al.d == 1)     // Cs*A + Cd
    {
        glBlendEquation(GL_FUNC_ADD);
        glBlendFunc(src_factor, GL_ONE);
    }
    else if (al.a == 2 && al.b == 0 && al.d == 1)     // Cd - Cs*A
    {
        glBlendEquation(GL_FUNC_REVERSE_SUBTRACT);
        glBlendFunc(src_factor, GL_ONE);
    }
    else if (al.a == 0 && al.b == 2 && al.d == 2)     // Cs*A
    {
        glBlendEquation(GL_FUNC_ADD);
        glBlendFunc(src_factor, GL_ZERO);
    }
    else if (al.a == 0 && al.b == 1 && al.d == 2)     // (Cs-Cd)*A: the photo's grey wash
    {
        glBlendEquation(GL_FUNC_SUBTRACT);
        glBlendFunc(src_factor, src_factor);
    }
    else if (al.a == 1 && al.b == 0 && al.d == 0)     // (Cd-Cs)*A + Cs
    {
        glBlendEquation(GL_FUNC_ADD);
        glBlendFunc(GL_ONE_MINUS_SRC_ALPHA, GL_SRC_ALPHA);
    }
    else
    {
        glBlendEquation(GL_FUNC_ADD);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    }
}
#undef glBlendEquation
#undef glBlendFunc
// Back to the render thread's front end (vita_glrt.h), not vitaGL itself.
#define glBlendEquation rt_glBlendEquation
#define glBlendFunc rt_glBlendFunc

void ApplyBlend(float *alpha_scale)
{
    BlendChoice c;
    ChooseBlend(alpha_scale, &c);
    glEnable(GL_BLEND);
    glBlendEquation(c.eq);
    glBlendFunc(c.src, c.dst);
}

// What the 3D path last set, while it stays in 3D (VitaInvalidate3DGlState).
struct Gl3DShadow
{
    bool blend_valid = false;
    BlendChoice blend;
    bool scissor_valid = false;
    bool scissor_on = false;
    int box[4] = {0, 0, 0, 0};
};
Gl3DShadow g_gl3d_shadow;

void ApplyAlphaTest()
{
    if (g_2d_alpha_test_depth <= 0 || !g_test.ate)
    {
        glDisable(GL_ALPHA_TEST);
        return;
    }
    static const GLenum kFunc[8] = {GL_NEVER, GL_ALWAYS, GL_LESS, GL_LEQUAL,
                                    GL_EQUAL, GL_GEQUAL, GL_GREATER, GL_NOTEQUAL};
    glEnable(GL_ALPHA_TEST);
    glAlphaFunc(kFunc[g_test.atst & 7], std::min(1.0f, (float)g_test.aref / 128.0f));
}

bool ChooseScissor(int box[4])
{
    const GsScissor &s = g_scissor;
    const bool full = s.x1 <= s.x0 || s.y1 <= s.y0 ||
                      (s.x0 <= 0 && s.y0 <= 0 && s.x1 >= 639 && s.y1 >= 447);
    g_scissor_empty = false;
    if (full)
    {
        return false;
    }
    int pw, ph;
    ReiPan_RendererGetRenderSize(&pw, &ph);
    const int px = VitaSceneX();
    const int py = 0;
    const float sx = (float)pw / 640.0f;
    const float sy = (float)ph / 448.0f;
    const int x0 = px + (int)(s.x0 * sx);
    const int x1 = px + (int)((s.x1 + 1) * sx);
    // GL scissor origin is bottom-left.
    const int y0 = py + (int)(ph - (s.y1 + 1) * sy);
    const int y1 = py + (int)(ph - s.y0 * sy);
    /* Kept on the scene: vitaGL hands the box to the GPU as its region clip
     * unchecked, and a clip off the surface (negative, or past its edge) or
     * with no area is not something to give the GPU. */
    const int cx0 = std::clamp(x0, px, px + pw);
    const int cx1 = std::clamp(x1, px, px + pw);
    const int cy0 = std::clamp(y0, py, py + ph);
    const int cy1 = std::clamp(y1, py, py + ph);
    if (cx0 != x0 || cx1 != x1 || cy0 != y0 || cy1 != y1)
        ++g_census.sc_fix;
    g_scissor_empty = cx1 <= cx0 || cy1 <= cy0;
    if (g_scissor_empty)
    {
        ++g_census.sc_empty;
        static int logged = 0;
        if (logged < 20)
        {
            logged++;
            SDL_Log("scissor: GS (%d,%d)-(%d,%d) has no area on screen: draw skipped",
                    s.x0, s.y0, s.x1, s.y1);
        }
    }
    box[0] = cx0;
    box[1] = cy0;
    box[2] = std::max(1, cx1 - cx0);
    box[3] = std::max(1, cy1 - cy0);
    return true;
}

void ApplyScissor()
{
    int box[4];
    if (!ChooseScissor(box))
    {
        glDisable(GL_SCISSOR_TEST);
        return;
    }
    glEnable(GL_SCISSOR_TEST);
    glScissor(box[0], box[1], box[2], box[3]);
}

struct Vtx
{
    float x, y;
    float u, v;
    uint8_t r, g, b, a;
};

uint8_t Sat(float v)
{
    return (uint8_t)std::clamp(v, 0.0f, 255.0f);
}

// Textured colour: GS modulate is Ct * Cv / 0x80.  The texture combiner's
// RGB_SCALE 2 doubles Ct*Cv, so Cv is passed through as Cv/255 -> /127.5.
uint8_t TexturedColour(unsigned char c)
{
    return c;
}

uint8_t VertexAlpha(unsigned char a, float scale)
{
    return Sat((float)a * 2.0f * scale);
}

struct Big2D
{
    uint32_t count = 0;
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    int tw = 0, th = 0;
    uint8_t r = 0, g = 0, b = 0, a = 0;
    int blend = 0;
} g_big2d;

/* The depth a 2D draw tests and writes, as the GS did: photo_make.c's
 * developing frame writes the picture's rectangle into the depth buffer and
 * then washes the screen grey with ZTST GEQUAL, which leaves the picture alone.
 * Without it the wash covered the picture too.  Set by Take2DDepth() at the
 * entry point, used by the next Draw(). */
struct Draw2DDepth
{
    bool on = false;
    bool write = false;
    GLenum func = GL_ALWAYS;
    float window_z = 0.0f;
};
Draw2DDepth g_draw_depth;
// The wrap the next Draw() samples its texture with (TexturedQuad sets it).
GLenum g_draw_wrap_s = GL_CLAMP_TO_EDGE;
GLenum g_draw_wrap_t = GL_CLAMP_TO_EDGE;
Draw2DDepth Take2DDepth();

/* The depth the 2D quads of this frame wrote, to put back after a screen copy.
 * vitaGL stores the scene's depth when it leaves the scene's framebuffer but
 * never loads it when it comes back, so a copy in the middle of the frame (the
 * flash's blur, between the picture's black quad and the grey wash) started the
 * rest of the frame on a cleared depth buffer: the wash then covered the
 * picture as well. */
struct DepthQuad
{
    float xy[8];
    Draw2DDepth depth;
};
std::vector<DepthQuad> g_depth_quads;

void Set2DDepthState(const Draw2DDepth &depth)
{
    // Every vertex at the primitive's Z: the same ortho as VitaBegin2D(), moved
    // along z so that eye z 0 lands at window depth window_z.
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrthof(0.0f, 640.0f, 448.0f, 0.0f, -2.0f * depth.window_z, 2.0f - 2.0f * depth.window_z);
    glMatrixMode(GL_MODELVIEW);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(depth.func);
}

void Replay2DDepth()
{
    if (g_depth_quads.empty())
        return;
    VitaEnd3D();
    VitaBegin2D();
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_ALPHA_TEST);
    glDisable(GL_TEXTURE_2D);
    glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
    glDepthMask(GL_TRUE);
    glEnableClientState(GL_VERTEX_ARRAY);
    glDisableClientState(GL_COLOR_ARRAY);
    glDisableClientState(GL_TEXTURE_COORD_ARRAY);
    for (const DepthQuad &q : g_depth_quads)
    {
        Set2DDepthState(q.depth);
        glVertexPointer(2, GL_FLOAT, 0, q.xy);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glDisable(GL_DEPTH_TEST);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrthof(0.0f, 640.0f, 448.0f, 0.0f, -1.0f, 1.0f);
    glMatrixMode(GL_MODELVIEW);
    VTRACE("T 2d depth replayed %u quads", (unsigned)g_depth_quads.size());
}

/* 2D draws held back and merged (Batch2D): the pause menu sends its paper
 * tiles, frames and glyphs as hundreds of quads with the same texture and
 * state, one GPU draw each.  A quad whose state matches the held-back draw's
 * is appended to it instead; the first GL call that is not part of it sends it
 * (VITA_RT_FLUSH_PENDING in every rt_* call). */
struct Key2D
{
    GLuint tex = 0;
    GLenum wrap_s = GL_CLAMP_TO_EDGE, wrap_t = GL_CLAMP_TO_EDGE;
    BlendChoice blend;
    bool alpha_test = false;
    unsigned atst = 0, aref = 0;
    bool scissor = false;
    int box[4] = {0, 0, 0, 0};
    bool operator==(const Key2D &o) const
    {
        return tex == o.tex && wrap_s == o.wrap_s && wrap_t == o.wrap_t && blend.eq == o.blend.eq && blend.src == o.blend.src &&
               blend.dst == o.blend.dst && alpha_test == o.alpha_test && atst == o.atst &&
               aref == o.aref && scissor == o.scissor && box[0] == o.box[0] &&
               box[1] == o.box[1] && box[2] == o.box[2] && box[3] == o.box[3];
    }
};
struct Batch2D
{
    Key2D key;
    bool textured = false;
    std::vector<Vtx> v;
    unsigned quads = 0;
};
Batch2D g_b2;
bool g_b2_open = false;
uint32_t g_b2_merged = 0;
constexpr size_t kBatch2DMaxVerts = 6 * 2048;

void AppendTriangles(const Vtx *v, int count, GLenum prim)
{
    if (prim == GL_TRIANGLE_STRIP)
    {
        // count == 4: (0,1,2) and (2,1,3), the strip's two triangles.
        static const int kIdx[6] = {0, 1, 2, 2, 1, 3};
        for (int i : kIdx)
            g_b2.v.push_back(v[i]);
    }
    else
    {
        g_b2.v.insert(g_b2.v.end(), v, v + count);
    }
    ++g_b2.quads;
}

void Draw(const TexEntry *tex, const Vtx *v, int count, GLenum prim)
{
    const Draw2DDepth depth = g_draw_depth;
    g_draw_depth = Draw2DDepth{};
    // REPEAT only for an uploaded texture: a capture is not a power of two.
    const bool may_repeat = tex != nullptr && !tex->capture;
    const GLenum wrap_s = may_repeat ? g_draw_wrap_s : GL_CLAMP_TO_EDGE;
    const GLenum wrap_t = may_repeat ? g_draw_wrap_t : GL_CLAMP_TO_EDGE;
    g_draw_wrap_s = GL_CLAMP_TO_EDGE;
    g_draw_wrap_t = GL_CLAMP_TO_EDGE;
    if (prim == GL_TRIANGLES)
        count -= count % 3;
    if (count < 3)
        return;
    if ((g_vita_dbg & (tex != nullptr ? 1u : 2u)) != 0)
    {
        return;
    }
    {
        float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
        for (int i = 0; i < count; i++)
        {
            x0 = std::min(x0, v[i].x);
            y0 = std::min(y0, v[i].y);
            x1 = std::max(x1, v[i].x);
            y1 = std::max(y1, v[i].y);
        }
        if ((x1 - x0) * (y1 - y0) > 640.0f * 448.0f * 0.2f)
        {
            g_big2d.count++;
            g_big2d.x0 = x0;
            g_big2d.y0 = y0;
            g_big2d.x1 = x1;
            g_big2d.y1 = y1;
            g_big2d.tw = tex != nullptr ? tex->width : -1;
            g_big2d.th = tex != nullptr ? tex->height : -1;
            g_big2d.r = v[0].r;
            g_big2d.g = v[0].g;
            g_big2d.b = v[0].b;
            g_big2d.a = v[0].a;
            g_big2d.blend = g_alpha.a | (g_alpha.b << 2) | (g_alpha.c << 4) | (g_alpha.d << 6);
        }
    }
    const uint64_t draw_start = VitaPerfNow();

    // Merge with the held-back draw when everything but the vertices is the
    // same (Batch2D).
    const bool mergeable = !depth.on && ((prim == GL_TRIANGLE_STRIP && count == 4) ||
                                         prim == GL_TRIANGLES);
    Key2D key;
    {
        float ignored;
        ChooseBlend(&ignored, &key.blend);
        key.tex = tex != nullptr ? tex->name : 0;
        key.wrap_s = wrap_s;
        key.wrap_t = wrap_t;
        key.alpha_test = g_2d_alpha_test_depth > 0 && g_test.ate;
        key.atst = key.alpha_test ? g_test.atst : 0;
        key.aref = key.alpha_test ? g_test.aref : 0;
        key.scissor = ChooseScissor(key.box);
        if (!key.scissor)
            std::memset(key.box, 0, sizeof(key.box));
    }
    if (g_scissor_empty)
    {
        return;
    }
    if (mergeable && g_b2_open && key == g_b2.key && g_b2.textured == (tex != nullptr) &&
        g_b2.v.size() + (size_t)std::max(count, 6) <= kBatch2DMaxVerts)
    {
        AppendTriangles(v, count, prim);
        ++g_b2_merged;
        ++g_census.d2;
        if (g_vtrace > 0)
            SDL_Log("T 2d prim %u n%d tex %u merged", (unsigned)prim, count, key.tex);
        g_vita_perf.draw_ticks += VitaPerfNow() - draw_start;
        return;
    }
    // May delete textures: a GL call, so before a held-back draw is started.
    EvictOldTextures();

    ++g_vita_perf.draws;
    ++g_census.d2;
    VitaEnd3D();
    VitaBegin2D();

    float alpha_scale;
    ApplyBlend(&alpha_scale);
    ApplyAlphaTest();
    ApplyScissor();
    if (g_vtrace > 0)
    {
        float mnx = 1e9f, mny = 1e9f, mxx = -1e9f, mxy = -1e9f;
        for (int i = 0; i < count; i++)
        {
            mnx = std::min(mnx, v[i].x); mxx = std::max(mxx, v[i].x);
            mny = std::min(mny, v[i].y); mxy = std::max(mxy, v[i].y);
        }
        int box[4] = {0, 0, 0, 0};
        const bool sc = ChooseScissor(box);
        SDL_Log("T 2d prim %u n%d tex %u %dx%d cap %d blend %x a %u xy [%.0f %.0f %.0f %.0f] "
                "sc %d [%d %d %d %d]%s",
                (unsigned)prim, count, tex ? tex->name : 0u, tex ? tex->width : 0,
                tex ? tex->height : 0, tex ? (int)tex->capture : 0,
                g_alpha.a | (g_alpha.b << 2) | (g_alpha.c << 4) | (g_alpha.d << 6),
                (unsigned)v[0].a, mnx, mny, mxx, mxy, sc ? 1 : 0, box[0], box[1], box[2],
                box[3], g_scissor_empty ? " EMPTY" : "");
    }
    if (g_scissor_empty)
    {
        return;
    }
    if (depth.on)
    {
        Set2DDepthState(depth);
        glDepthMask(depth.write ? GL_TRUE : GL_FALSE);
        if (g_vtrace > 0)
            SDL_Log("T 2d depth z %.5f func %x write %d", depth.window_z, depth.func,
                    depth.write ? 1 : 0);
    }

    if (tex != nullptr)
    {
        glEnable(GL_TEXTURE_2D);
        glBindTexture(GL_TEXTURE_2D, tex->name);
        // Meshes sample the same textures with REPEAT; a sprite clamps unless
        // its GS CLAMP register says REPEAT (the menu fog).
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrap_s);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrap_t);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_COMBINE);
        glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, GL_MODULATE);
        glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_ALPHA, GL_MODULATE);
        glTexEnvi(GL_TEXTURE_ENV, GL_RGB_SCALE, 2);
        glTexEnvi(GL_TEXTURE_ENV, GL_ALPHA_SCALE, 1);
    }
    else
    {
        glDisable(GL_TEXTURE_2D);
    }

    glEnableClientState(GL_VERTEX_ARRAY);
    glEnableClientState(GL_COLOR_ARRAY);
    if (tex != nullptr)
        glEnableClientState(GL_TEXTURE_COORD_ARRAY);
    else
        glDisableClientState(GL_TEXTURE_COORD_ARRAY);
    if (mergeable && VitaRtActive() && (g_vita_dbg & 67108864u) == 0)
    {
        // Held back: the quads after it with the same state join it, and any
        // other GL call sends it first (Vita2DFlushPending).
        g_b2.key = key;
        g_b2.textured = tex != nullptr;
        g_b2.v.clear();
        g_b2.quads = 0;
        AppendTriangles(v, count, prim);
        g_b2_open = true;
        g_vita_rt_pending = true;
        g_vita_perf.draw_ticks += VitaPerfNow() - draw_start;
        return;
    }
    glVertexPointer(2, GL_FLOAT, sizeof(Vtx), &v[0].x);
    glColorPointer(4, GL_UNSIGNED_BYTE, sizeof(Vtx), &v[0].r);
    if (tex != nullptr)
        glTexCoordPointer(2, GL_FLOAT, sizeof(Vtx), &v[0].u);
    glDrawArrays(prim, 0, count);
    if (depth.on)
    {
        // As every other 2D draw expects it (a depth clear needs writes on).
        glDepthMask(GL_TRUE);
        glDisable(GL_DEPTH_TEST);
        if (depth.write && prim == GL_TRIANGLE_STRIP && count == 4 && g_depth_quads.size() < 64)
        {
            DepthQuad q;
            for (int i = 0; i < 4; i++)
            {
                q.xy[i * 2 + 0] = v[i].x;
                q.xy[i * 2 + 1] = v[i].y;
            }
            q.depth = depth;
            g_depth_quads.push_back(q);
        }
    }

    EvictOldTextures();
    g_vita_perf.draw_ticks += VitaPerfNow() - draw_start;
}

void TexturedQuad(const sceGsTex0 *tex0, const float *xy, const float *uv,
                  bool uv_in_texels, unsigned char r, unsigned char g,
                  unsigned char b, unsigned char a,
                  GLenum wrap_s = GL_CLAMP_TO_EDGE, GLenum wrap_t = GL_CLAMP_TO_EDGE)
{
    const Draw2DDepth depth = Take2DDepth();
    if (xy == nullptr || uv == nullptr)
    {
        return;
    }
    TexEntry *tex = ResolveTexture(tex0);
    if (tex == nullptr)
    {
        return;
    }
    float alpha_scale = (g_alpha.c == 2) ? (float)g_alpha.fix / 128.0f : 1.0f;
    const float iw = uv_in_texels ? 1.0f / (float)tex->width : 1.0f;
    const float ih = uv_in_texels ? 1.0f / (float)tex->height : 1.0f;
    Vtx v[4];
    for (int i = 0; i < 4; i++)
    {
        v[i].x = xy[i * 2 + 0];
        v[i].y = xy[i * 2 + 1];
        v[i].u = uv[i * 2 + 0] * iw;
        v[i].v = uv[i * 2 + 1] * ih;
        v[i].r = TexturedColour(r);
        v[i].g = TexturedColour(g);
        v[i].b = TexturedColour(b);
        v[i].a = VertexAlpha(a, alpha_scale);
    }
    // REPEAT only where the UVs leave the texture: inside it, clamping samples
    // the same texels and keeps the far edge from bleeding into a sprite's
    // border under linear filtering.
    bool out_s = false, out_t = false;
    for (int i = 0; i < 4; i++)
    {
        out_s = out_s || v[i].u < -0.001f || v[i].u > 1.001f;
        out_t = out_t || v[i].v < -0.001f || v[i].v > 1.001f;
    }
    g_draw_depth = depth;
    g_draw_wrap_s = out_s ? wrap_s : GL_CLAMP_TO_EDGE;
    g_draw_wrap_t = out_t ? wrap_t : GL_CLAMP_TO_EDGE;
    Draw(tex, v, 4, GL_TRIANGLE_STRIP);
}
}  // namespace

// ── register mirrors ───────────────────────────────────────────────────────

void ReiPan_RendererSetGsAlphaRegister(unsigned long long alpha)
{
    g_alpha.a = (int)(alpha & 3);
    g_alpha.b = (int)((alpha >> 2) & 3);
    g_alpha.c = (int)((alpha >> 4) & 3);
    g_alpha.d = (int)((alpha >> 6) & 3);
    g_alpha.fix = (int)((alpha >> 32) & 0xff);
}

static unsigned long long g_test_raw = 0;

unsigned long long VitaGsTestRegister(void)
{
    return g_test_raw;
}

namespace
{
/* The GS Z of the next 2D primitive, from ReiPan_RendererSetGs2dDepth():
 * one-shot, taken by the next quad whether or not it gets drawn (the sky and
 * the flat fills come through the same entry points with no Z of their own). */
bool g_2d_z_armed = false;
unsigned g_2d_z = 0;

Draw2DDepth Take2DDepth()
{
    Draw2DDepth d;
    if (!g_2d_z_armed)
        return d;
    g_2d_z_armed = false;
    // Off unless debug bit 33554432 is set: with it on, text went missing
    // (and the photo frame's outer wash still did not land).
    if ((g_vita_dbg & 33554432u) == 0)
        return d;
    // TEST.ZTST: NEVER, ALWAYS, GEQUAL, GREATER.  ALWAYS with ZMSK set -- what
    // every primitive gets unless its caller says otherwise -- needs no depth.
    const unsigned ztst = (unsigned)((g_test_raw >> 17) & 3);
    const bool write = VitaGsDepthWrite();
    if (ztst == 1 && !write)
        return d;
    static const GLenum kFunc[4] = {GL_NEVER, GL_ALWAYS, GL_GEQUAL, GL_GREATER};
    d.on = true;
    d.func = kFunc[ztst];
    d.write = write;
    // PSMZ16S: the GS compared the low 16 bits.  The scene's depth is reversed
    // (cleared to 0, nearer is larger) and the 2D band sits at its top, above
    // anything the 3D pass wrote -- as on the PS2.
    d.window_z = (float)(g_2d_z & 0xffffu) * (1.0f / 65535.0f);
    return d;
}
}  // namespace

void ReiPan_RendererSetGs2dDepth(unsigned int gs_z)
{
    g_2d_z = gs_z;
    g_2d_z_armed = true;
}

unsigned int VitaResolveTexture(const sceGsTex0 *tex0, int *width, int *height,
                                bool *clamp_only)
{
    TexEntry *tex = ResolveTexture(tex0);
    if (tex == nullptr)
    {
        return 0;
    }
    if (width) *width = tex->width;
    if (height) *height = tex->height;
    if (clamp_only)
    {
        const auto pot = [](int n) { return n > 0 && (n & (n - 1)) == 0; };
        *clamp_only = tex->capture || !pot(tex->width) || !pot(tex->height);
    }
    EvictOldTextures();
    return tex->name;
}

void VitaInvalidate3DGlState(void)
{
    g_gl3d_shadow.blend_valid = false;
    g_gl3d_shadow.scissor_valid = false;
}

// The 3D path sets these for every draw, nearly always to what they already
// are; each set is a GXM state call (or a fragment-program rebuild) in vitaGL.
float VitaApplyGsBlend(void)
{
    float alpha_scale = 1.0f;
    BlendChoice c;
    ChooseBlend(&alpha_scale, &c);
    Gl3DShadow &s = g_gl3d_shadow;
    if (!s.blend_valid)
    {
        glEnable(GL_BLEND);
    }
    if (!s.blend_valid || s.blend.eq != c.eq)
    {
        glBlendEquation(c.eq);
    }
    if (!s.blend_valid || s.blend.src != c.src || s.blend.dst != c.dst)
    {
        glBlendFunc(c.src, c.dst);
    }
    s.blend = c;
    s.blend_valid = true;
    return alpha_scale;
}

bool VitaScissorEmpty(void)
{
    return g_scissor_empty;
}

void VitaApplyGsScissor(void)
{
    int box[4] = {0, 0, 0, 0};
    const bool on = ChooseScissor(box);
    Gl3DShadow &s = g_gl3d_shadow;
    if (!s.scissor_valid || s.scissor_on != on)
    {
        if (on)
            glEnable(GL_SCISSOR_TEST);
        else
            glDisable(GL_SCISSOR_TEST);
    }
    if (on && (!s.scissor_valid || !s.scissor_on || std::memcmp(s.box, box, sizeof(box)) != 0))
    {
        glScissor(box[0], box[1], box[2], box[3]);
    }
    s.scissor_on = on;
    std::memcpy(s.box, box, sizeof(box));
    s.scissor_valid = true;
}

// The same choices without setting anything: the 3D path hands them to the
// render thread (vita_draw3d_rt.cpp), which keeps its own record of GL state.
float VitaChooseGsBlend(unsigned *eq, unsigned *src, unsigned *dst)
{
    float alpha_scale = 1.0f;
    BlendChoice c;
    ChooseBlend(&alpha_scale, &c);
    *eq = c.eq;
    *src = c.src;
    *dst = c.dst;
    return alpha_scale;
}

bool VitaChooseGsScissor(int box[4])
{
    return ChooseScissor(box);
}

void VitaCurrentBlend(unsigned *eq, unsigned *src, unsigned *dst, int *scissor_on)
{
    const Gl3DShadow &s = g_gl3d_shadow;
    *eq = s.blend.eq;
    *src = s.blend.src;
    *dst = s.blend.dst;
    *scissor_on = s.scissor_on ? 1 : 0;
}

void ReiPan_RendererSetGsTestRegister(unsigned long long test)
{
    g_test_raw = test;
    g_test.ate = (test & 1) != 0;
    g_test.atst = (int)((test >> 1) & 7);
    g_test.aref = (int)((test >> 4) & 0xff);
}

void ReiPan_RendererSetGsScissorRegister(unsigned long long scissor)
{
    g_scissor.x0 = (int)(scissor & 0x7ff);
    g_scissor.x1 = (int)((scissor >> 16) & 0x7ff);
    g_scissor.y0 = (int)((scissor >> 32) & 0x7ff);
    g_scissor.y1 = (int)((scissor >> 48) & 0x7ff);
}

void ReiPan_RendererSet2dAlphaTest(int enable)
{
    g_2d_alpha_test_depth += enable ? 1 : -1;
    if (g_2d_alpha_test_depth < 0)
    {
        g_2d_alpha_test_depth = 0;
    }
}

// ── sprites ────────────────────────────────────────────────────────────────

void ReiPan_RendererDrawTexturedQuad(const sceGsTex0 *tex0, const sceGsTex1 *,
                                     const float *xy, const float *uv,
                                     unsigned char r, unsigned char g,
                                     unsigned char b, unsigned char a)
{
    TexturedQuad(tex0, xy, uv, true, r, g, b, a);
}

void ReiPan_RendererDrawTexturedQuadClamp(const sceGsTex0 *tex0, const sceGsTex1 *,
                                          const float *xy, const float *uv,
                                          uint64_t clamp, unsigned char r,
                                          unsigned char g, unsigned char b,
                                          unsigned char a, ReiPan_QuadFrame)
{
    // GS CLAMP: WMS bits 0-1, WMT bits 2-3; 0 is REPEAT (the menu fog's tiles
    // scroll their UVs past the texture), the rest clamp here.
    const GLenum ws = (clamp & 3u) == 0 ? GL_REPEAT : GL_CLAMP_TO_EDGE;
    const GLenum wt = ((clamp >> 2) & 3u) == 0 ? GL_REPEAT : GL_CLAMP_TO_EDGE;
    TexturedQuad(tex0, xy, uv, true, r, g, b, a, ws, wt);
}

void ReiPan_RendererDrawSkyQuad(const sceGsTex0 *tex0, const float *xy,
                                const float *uv, unsigned char r,
                                unsigned char g, unsigned char b,
                                unsigned char a)
{
    TexturedQuad(tex0, xy, uv, true, r, g, b, a);
}

// ── fonts ──────────────────────────────────────────────────────────────────

static int g_font_bank = -1;

void ReiPan_RendererSetFontTexture(int bank, const sceGsTex0 *tex0)
{
    if (bank < 0 || bank >= 8)
    {
        return;
    }
    if (tex0 != nullptr)
    {
        g_font_tex0_store[bank] = *tex0;
        g_font_tex0[bank] = &g_font_tex0_store[bank];
    }
    else
    {
        g_font_tex0[bank] = nullptr;
    }
    g_font_bank = bank;
}

void ReiPan_RendererDrawFontQuad(const float *xy, const float *uv,
                                 unsigned char r, unsigned char g,
                                 unsigned char b, unsigned char a)
{
    if (g_font_bank < 0 || g_font_tex0[g_font_bank] == nullptr)
    {
        return;
    }
    TexturedQuad(g_font_tex0[g_font_bank], xy, uv, true, r, g, b, a);
}

void ReiPan_RendererDrawFontQuadTex0(int bank, const sceGsTex0 *tex0,
                                     const sceGsTex1 *, const float *xy,
                                     const float *uv, unsigned char r,
                                     unsigned char g, unsigned char b,
                                     unsigned char a)
{
    (void)bank;
    TexturedQuad(tex0, xy, uv, true, r, g, b, a);
}

// ── untextured ─────────────────────────────────────────────────────────────

void ReiPan_RendererDrawSolidQuad(const float *xy, const unsigned char *rgba)
{
    const Draw2DDepth depth = Take2DDepth();
    if (xy == nullptr || rgba == nullptr)
    {
        return;
    }
    Vtx v[4];
    for (int i = 0; i < 4; i++)
    {
        v[i].x = xy[i * 2 + 0];
        v[i].y = xy[i * 2 + 1];
        v[i].u = v[i].v = 0.0f;
        v[i].r = rgba[i * 4 + 0];
        v[i].g = rgba[i * 4 + 1];
        v[i].b = rgba[i * 4 + 2];
        v[i].a = VertexAlpha(rgba[i * 4 + 3], 1.0f);
    }
    g_draw_depth = depth;
    Draw(nullptr, v, 4, GL_TRIANGLE_STRIP);
}

/* Triangle lists from the effects.  They used to be cut at 1024 vertices: the
 * first ghost's distortion sends more, and 1024 is not a whole number of
 * triangles -- a list ending in a stray vertex hung the Vita's GPU ("render gpu
 * crash" the moment the ghost appeared; Vita3K draws it anyway). */
int WholeTriangles(int vertex_count)
{
    static int logged = 0;
    if ((vertex_count > 1024 || vertex_count % 3 != 0) && logged < 10)
    {
        logged++;
        SDL_Log("2d: triangle list of %d vertices", vertex_count);
    }
    return vertex_count - vertex_count % 3;
}

Vtx *TriangleBuffer(int vertex_count)
{
    static std::vector<Vtx> buffer;
    if ((int)buffer.size() < vertex_count)
        buffer.resize((size_t)vertex_count);
    return buffer.data();
}

void ReiPan_RendererDrawSolidTriangles2D(const float *xy, const unsigned char *rgba,
                                         int vertex_count, const unsigned int *)
{
    if (xy == nullptr || rgba == nullptr || vertex_count < 3)
    {
        return;
    }
    vertex_count = WholeTriangles(vertex_count);
    Vtx *v = TriangleBuffer(vertex_count);
    for (int i = 0; i < vertex_count; i++)
    {
        v[i].x = xy[i * 2 + 0];
        v[i].y = xy[i * 2 + 1];
        v[i].u = v[i].v = 0.0f;
        v[i].r = rgba[i * 4 + 0];
        v[i].g = rgba[i * 4 + 1];
        v[i].b = rgba[i * 4 + 2];
        v[i].a = VertexAlpha(rgba[i * 4 + 3], 1.0f);
    }
    Draw(nullptr, v, vertex_count, GL_TRIANGLES);
}

void ReiPan_RendererDrawTexturedTriangles2D(const sceGsTex0 *tex0, const float *xy,
                                            const float *uv, const unsigned char *rgba,
                                            const float *, int vertex_count,
                                            int uv_normalised, int, int,
                                            const float *)
{
    if (xy == nullptr || uv == nullptr || rgba == nullptr || vertex_count < 3)
    {
        return;
    }
    TexEntry *tex = ResolveTexture(tex0);
    if (tex == nullptr)
    {
        return;
    }
    const float alpha_scale = (g_alpha.c == 2) ? (float)g_alpha.fix / 128.0f : 1.0f;
    const float iw = uv_normalised ? tex->st_u : 1.0f / (float)tex->width;
    const float ih = uv_normalised ? tex->st_v : 1.0f / (float)tex->height;
    vertex_count = WholeTriangles(vertex_count);
    Vtx *v = TriangleBuffer(vertex_count);
    for (int i = 0; i < vertex_count; i++)
    {
        v[i].x = xy[i * 2 + 0];
        v[i].y = xy[i * 2 + 1];
        v[i].u = uv[i * 2 + 0] * iw;
        v[i].v = uv[i * 2 + 1] * ih;
        v[i].r = TexturedColour(rgba[i * 4 + 0]);
        v[i].g = TexturedColour(rgba[i * 4 + 1]);
        v[i].b = TexturedColour(rgba[i * 4 + 2]);
        v[i].a = VertexAlpha(rgba[i * 4 + 3], alpha_scale);
    }
    Draw(tex, v, vertex_count, GL_TRIANGLES);
}

// ── screen captures: entry points ──────────────────────────────────────────

void ReiPan_RendererCaptureGsBlock(unsigned int dst_addr, unsigned int src_addr,
                                   int logical_w, int logical_h)
{
    CaptureSlot *dst = DeclareCaptureSlot(dst_addr, logical_w, logical_h);
    if (dst == nullptr)
    {
        return;
    }
    const CaptureSlot *src = nullptr;
    if (src_addr != REIPAN_GS_CAPTURE_LIVE)
    {
        src = FindLatestCaptureSlot(src_addr, 0);
        if (src == nullptr || src == dst)
        {
            MarkCapture(*dst, src == dst && dst->valid);
            return;
        }
    }
    if ((g_vita_dbg & 524288u) != 0)
    {
        MarkCapture(*dst, false);   // A/B: no frame copies at all
        return;
    }
    ++g_census.cap;
    VTRACE("T cap block dst %x src %x %dx%d", dst_addr, src_addr, logical_w, logical_h);
    VitaEnd3D();
    MarkCapture(*dst, CopyIntoCapture(*dst, src));
}

// The pause menu's frozen background: taken from the finished frame at
// EndFrame, as the desktop renderer does.
void ReiPan_RendererCaptureScreen(unsigned int addr)
{
    g_pause_addr = addr;
    g_pause_valid = false;
    g_pause_pending = true;
}

void VitaCaptureEndOfFrame(void)
{
    if (!g_pause_pending)
    {
        return;
    }
    g_pause_pending = false;
    if (g_pause_slot == nullptr)
    {
        g_pause_slot = CreateCaptureSlot(0xFFFFFFFDu, 640, 448);
    }
    g_pause_valid = g_pause_slot != nullptr && CopyIntoCapture(*g_pause_slot, nullptr);
}

void ReiPan_RendererDrawCapturedScreen(unsigned int addr, unsigned char r,
                                       unsigned char g, unsigned char b,
                                       unsigned char a)
{
    if (!g_pause_valid || g_pause_slot == nullptr || addr != g_pause_addr)
    {
        return;
    }
    TexEntry &tex = g_pause_slot->tex;
    // Opaque copy of the frame: plain alpha blend, vertex colour as given.
    Vtx v[4];
    static const float kXy[8] = {0, 0, 640, 0, 0, 448, 640, 448};
    for (int i = 0; i < 4; i++)
    {
        v[i].x = kXy[i * 2 + 0];
        v[i].y = kXy[i * 2 + 1];
        v[i].u = kXy[i * 2 + 0] / 640.0f;
        v[i].v = kXy[i * 2 + 1] / 448.0f;
        v[i].r = TexturedColour(r);
        v[i].g = TexturedColour(g);
        v[i].b = TexturedColour(b);
        v[i].a = VertexAlpha(a, 1.0f);
    }
    const GsAlpha saved = g_alpha;
    g_alpha = GsAlpha{};
    Draw(&tex, v, 4, GL_TRIANGLE_STRIP);
    g_alpha = saved;
}

// ── resolved textures (resident textures) ──────────────────────────────────
// A model resolves its TEX0s once while its upload is still in GS memory and
// then stops sending them to the GS -- most of the per-frame GS upload time.

static bool g_resident_textures_on = true;

const void *ReiPan_RendererResolveTexture(const sceGsTex0 *tex0)
{
    if (tex0 == nullptr || !g_resident_textures_on || IsVideoTex0(tex0))
    {
        return nullptr;
    }
    // Frame copies change every frame: not a stable texture.
    if (IsColourPsm(tex0))
    {
        if (IsFramebufferTex0(tex0))
        {
            return nullptr;
        }
        for (const CaptureSlot *slot : g_capture_slots)
        {
            if (slot->addr == tex0->TBP0)
            {
                return nullptr;
            }
        }
    }
    TexEntry *tex = ResolveTexture(tex0);
    if (tex == nullptr)
    {
        return nullptr;
    }
    tex->pinned = true;
    return tex;
}

unsigned int VitaTextureFromHandle(const void *handle)
{
    TexEntry *tex = (TexEntry *)const_cast<void *>(handle);
    tex->last_used = ReiPan_RendererGetFrameIndex();
    return tex->name;
}

void ReiPan_RendererSetResidentTextures(int enable)
{
    g_resident_textures_on = enable != 0;
}

int ReiPan_RendererGetResidentTextures(void)
{
    return g_resident_textures_on ? 1 : 0;
}

void VitaLogBig2D(unsigned frames)
{
    const float f = frames > 0 ? (float)frames : 1.0f;
    SDL_Log("big2d: %.1f/f last [%.0f,%.0f]-[%.0f,%.0f] tex %dx%d rgba %u %u %u %u blend %02x",
            g_big2d.count / f, g_big2d.x0, g_big2d.y0, g_big2d.x1, g_big2d.y1, g_big2d.tw,
            g_big2d.th, g_big2d.r, g_big2d.g, g_big2d.b, g_big2d.a, g_big2d.blend);
    g_big2d = Big2D{};
}

// A new frame starts on a cleared depth buffer: nothing of the last one's 2D
// depth is to be put back.
void VitaReset2DDepth(void)
{
    g_depth_quads.clear();
}

// Sends the held-back 2D draw (Batch2D); called through VitaFlushPendingDraws()
// before any other GL call is recorded.  The GL state it needs is the state
// its first quad set, which nothing has changed since.
void Vita2DFlushPending(void)
{
    if (!g_b2_open)
        return;
    g_b2_open = false;
    if (!g_b2.v.empty())
    {
        const Vtx *v = g_b2.v.data();
        glVertexPointer(2, GL_FLOAT, sizeof(Vtx), &v[0].x);
        glColorPointer(4, GL_UNSIGNED_BYTE, sizeof(Vtx), &v[0].r);
        if (g_b2.textured)
            glTexCoordPointer(2, GL_FLOAT, sizeof(Vtx), &v[0].u);
        glDrawArrays(GL_TRIANGLES, 0, (GLsizei)g_b2.v.size());
    }
    g_b2.v.clear();
    g_b2.quads = 0;
}

uint32_t Vita2DTakeMerged(void)
{
    const uint32_t n = g_b2_merged;
    g_b2_merged = 0;
    return n;
}

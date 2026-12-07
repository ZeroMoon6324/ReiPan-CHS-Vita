#pragma once

#include <stdint.h>
#include <SDL3/SDL_log.h>

struct sceGsTex0;

void VitaBegin2D(void);
// Viewport for 3D: the same 4:3 present rect the 2D frame uses.
void VitaBegin3D(void);

// ── shared with the 3D path (vita_draw3d.cpp), defined in vita_draw2d.cpp ──
// The GL texture a TEX0 names (0 when it cannot be resolved), and its size.
// *clamp_only: the texture must not be sampled with REPEAT -- a screen
// capture or video frame, whose pixel size is not a power of two.
unsigned int VitaResolveTexture(const sceGsTex0 *tex0, int *width, int *height,
                                bool *clamp_only);
// Applies the GS ALPHA register as GL blending; returns the factor a FIX
// blend folds into the source alpha.
float VitaApplyGsBlend(void);
// Applies the GS SCISSOR box.
void VitaApplyGsScissor(void);
// The box VitaApplyGsScissor() last applied has no area on screen.
bool VitaScissorEmpty(void);
// Forget what the two above last set: anything else may have changed it.
void VitaInvalidate3DGlState(void);
// The blend and scissor box the GS registers ask for, setting nothing; the
// scissor one also sets what VitaScissorEmpty() reports.
float VitaChooseGsBlend(unsigned *eq, unsigned *src, unsigned *dst);
bool VitaChooseGsScissor(int box[4]);
// Frees the mesh buffers released a few frames ago (vita_draw3d.cpp).
void VitaReapBuffers(void);
// The GL texture behind a ReiPan_RendererResolveTexture() handle.
unsigned int VitaTextureFromHandle(const void *handle);
// The raw GS TEST register as last written.
unsigned long long VitaGsTestRegister(void);
// ZBUF.ZMSK as last written: whether a draw may write depth (vita_draw3d.cpp).
bool VitaGsDepthWrite(void);
// Effect quads merged into the draw before them since the last call (vita_draw3d.cpp).
uint32_t VitaTakeMergedDraws(void);
// Draws the held-back merged 2D quads, if any (vita_draw2d.cpp); 2D quads merged since the last call.
void Vita2DFlushPending(void);
uint32_t Vita2DTakeMerged(void);
// Forget the 2D depth writes kept for replay after a screen copy (vita_draw2d.cpp).
void VitaReset2DDepth(void);
// Called at the start of every 2D draw: leaves the 3D shader program.
void VitaEnd3D(void);

// Debug switches, re-read every 30 frames from ux0:data/zero3chs/vita_debug.txt
// (a number; missing file = 0).  1 skip textured 2D, 2 skip untextured 2D,
// 4 skip resident 3D, 8 skip streamed 3D, 16 skip clipped 3D, 32 3D depth test off,
// 64 no back-face culling.
extern uint32_t g_vita_dbg;
void VitaDebugRefresh(void);
void VitaLogBig2D(unsigned frames);

#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif
#include <cstring>
// memcmp(a, b, n) == 0 at memory speed (newlib's is byte-slow on the Vita).
inline bool VitaBytesEqual(const void *pa, const void *pb, size_t n)
{
    const unsigned char *a = static_cast<const unsigned char *>(pa);
    const unsigned char *b = static_cast<const unsigned char *>(pb);
    size_t i = 0;
#if defined(__ARM_NEON)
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
#endif
    return std::memcmp(a + i, b + i, n - i) == 0;
}

// The perf clock (SDL_GetPerformanceCounter units), sampled: see vita_renderer.cpp.
uint64_t VitaPerfNow(void);

// ── render-frontend thread (vita_rft.cpp) ──────────────────────────────────
// True once the game's renderer and GS calls run on their own thread (core
// 2); the game thread then keeps the frame profiler itself.
extern bool g_vita_rft_on;
// vitaGL and the GL render thread up (vita_renderer.cpp).
void VitaRendererEnsureInit(void);
// One "rft:" line for the performance report.
void VitaRftLogStats(unsigned frames);

// What one frame did, logged every frame ("fc"): the GPU crash at the first
// ghost needs to show what the frames before it asked of the GPU.
struct VitaCensus
{
    uint32_t res = 0, idx = 0, idx_v = 0, idx_i = 0, str = 0, str_n = 0, d2 = 0;
    uint32_t cap = 0, cap_new = 0, tex_new = 0, tex_w = 0, tex_h = 0, tex_del = 0;
    uint32_t mesh_new = 0, mesh_new_v = 0, mesh_del = 0, reap = 0, cbo_new = 0;
    uint32_t oom = 0, evict_mem = 0, npot3d = 0, range_fix = 0, sc_fix = 0, sc_empty = 0;
};
extern VitaCensus g_census;
// Frames left to trace draw by draw (armed when a ghost loads in): every
// GPU-bound call is logged as it is made, and the GPU is waited for after
// each capture and each frame, so a GPU hang shows where it happened.
extern int g_vtrace;
#define VTRACE(...) do { if (g_vtrace > 0) SDL_Log(__VA_ARGS__); } while (0)
// Cached textures and their size (vita_draw2d.cpp).
void VitaTextureCacheStats(unsigned *count, double *mb);
// Resident meshes and the bytes of their buffers (vita_draw3d.cpp).
void VitaResidentStats(unsigned *meshes, unsigned *ranges, double *mb, unsigned *pending);
// The blend and scissor the 3D path last set (vita_draw2d.cpp).
void VitaCurrentBlend(unsigned *eq, unsigned *src, unsigned *dst, int *scissor_on);

struct VitaPerf
{
    uint64_t resolve_ticks = 0;
    uint64_t video_ticks = 0;
    uint64_t draw_ticks = 0;
    uint64_t draw3d_ticks = 0;
    uint64_t setup3d_ticks = 0;
    uint64_t drawcall_ticks = 0;
    uint64_t consume_ticks = 0;     // texture resolve: GS writes -> TEX0 drops
    uint64_t texhash_ticks = 0;     // texture resolve: identities of TEX0s not cached
    uint64_t setup_tex_ticks = 0;   // SetupDraw3D: texture
    uint64_t setup_uni_ticks = 0;   // SetupDraw3D: bind, wrap, uniforms
    uint64_t colour_cmp_ticks = 0;  // resident draw: colours unchanged?
    uint32_t colour_uploads = 0;
    uint32_t draws = 0;
    uint32_t draws3d = 0;
    uint32_t tris3d = 0;
    uint32_t resident_draws = 0;
    uint32_t lit_draws = 0;
    uint32_t hashes = 0;
    uint32_t tex3d_handle = 0;      // SetupDraw3D: a resolved texture handed in
    uint32_t tex3d_tex0 = 0;        // SetupDraw3D: a TEX0 to resolve
    uint32_t resolves = 0;          // ResolveTexture past video / captures
    uint32_t resolve_memo = 0;      //   answered by the memo
    uint32_t resolve_mapped = 0;    //   TEX0 still mapped (no identity hash)
    uint32_t downloads = 0;
    uint32_t video_frames = 0;
};
extern VitaPerf g_vita_perf;

// ── offscreen scene target (vita_renderer.cpp) ─────────────────────────────
// Left edge of the 4:3 frame in the current draw target: 0 inside the scene
// target, the pillarbox offset when drawing straight to the screen.
int VitaSceneX(void);
// The scene target's colour texture (GL orientation, row 0 at the bottom), or
// 0 when the target could not be created.
unsigned int VitaSceneTexture(void);
// Rebinds the scene target and its viewport after drawing somewhere else.
void VitaBindScene(void);
// Copies `tex` over the viewport (x, y, w, h) of the bound framebuffer with no
// blending; `flip` turns it upside down.
void VitaDrawTextureRect(unsigned int tex, int x, int y, int w, int h, bool flip);
// Takes the pause-menu screen capture, if one was asked for (vita_draw2d.cpp).
void VitaCaptureEndOfFrame(void);

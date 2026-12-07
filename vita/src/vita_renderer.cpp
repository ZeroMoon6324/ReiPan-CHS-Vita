#include "vita_impl_names.h"   // first: this file implements the VitaImpl_* side
#include <malloc.h>

#include <algorithm>
// vitaGL implementation of ReiPan's renderer interface (reipan_renderer.h).
//
// Milestone 1: bring vitaGL up, clear and present once per game frame, and
// answer the framing queries the game code asks.  Every draw entry point that
// is not defined here falls back to a generated no-op (tools/gen_stubs.py),
// so functions move from the stub file into this one as they are written.

#include <vitaGL.h>
#include "vita_glrt.h"
#include "vita_draw3d_rt.h"

#include <vector>

#include <SDL3/SDL_iostream.h>
#include <SDL3/SDL_log.h>
#include <SDL3/SDL_stdinc.h>
#include <SDL3/SDL_timer.h>

#include "reipan/gs/reipan_gs_c.h"
#include "reipan/reipan_profiler.h"
#include "reipan/rendering/reipan_renderer.h"

#include "vita_renderer_internal.h"

extern "C" unsigned long long ReiPan_GsUploadsSkipped(void);
extern "C" void ReiPan_GsVitaStats(char *buf, int size, unsigned frames);
extern "C" unsigned long long g_rp_mesh_ns[24];
extern "C" unsigned int g_rp_mesh_n[24];
extern "C" unsigned int g_rp_rt_stats[4];
extern "C" int g_reipan_timing_on;      // reipan_profiler.cpp
extern "C" int g_reipan_timing_scale;
namespace
{
/* The perf clocks: real time scaled by g_reipan_timing_scale on a timed
 * frame, frozen on the others, so sums over a period come out right while
 * three frames in four read no clock at all.
 *
 * A clock read is a system call, and the mesh timers read thousands a frame:
 * left in, that time lands in whichever section is open, and the sections
 * added up to more than the frame.  Each read's cost (measured once) is taken
 * back out, so a section counts only its own work. */
struct SampledClock
{
    uint64_t base = 0;
    uint64_t real_base = 0;
};
SampledClock g_clock_ns;
SampledClock g_clock_pc;
uint32_t g_reads = 0;            // clock reads since the timed frame began
uint64_t g_read_cost_ns = 0;     // one read, in ns
uint64_t g_read_cost_pc = 0;     // the same in performance-counter ticks, x1024
uint64_t g_reads_total = 0;      // for the report
uint32_t g_timed_frames = 0;
}  // namespace

extern "C" unsigned long long ReiPan_VitaNowNs(void)
{
    if (!g_reipan_timing_on)
        return g_clock_ns.base;
    const uint64_t real = SDL_GetTicksNS() - g_clock_ns.real_base;
    const uint64_t spent = (uint64_t)(++g_reads) * g_read_cost_ns;
    return g_clock_ns.base + (real > spent ? real - spent : 0) * (uint64_t)g_reipan_timing_scale;
}

uint64_t VitaPerfNow(void)
{
    if (!g_reipan_timing_on)
        return g_clock_pc.base;
    const uint64_t real = SDL_GetPerformanceCounter() - g_clock_pc.real_base;
    const uint64_t spent = ((uint64_t)(++g_reads) * g_read_cost_pc) >> 10;
    return g_clock_pc.base + (real > spent ? real - spent : 0) * (uint64_t)g_reipan_timing_scale;
}

// The cost of one clock read, the cheaper of a few runs.
static void VitaCalibrateClock(void)
{
    uint64_t best = ~0ull;
    for (int run = 0; run < 5; run++)
    {
        const uint64_t t0 = SDL_GetTicksNS();
        volatile uint64_t sink = 0;
        for (int i = 0; i < 200; i++)
        {
            sink += SDL_GetTicksNS();
            sink += SDL_GetPerformanceCounter();
        }
        (void)sink;
        best = std::min<uint64_t>(best, SDL_GetTicksNS() - t0);
    }
    g_read_cost_ns = best / 400;
    g_read_cost_pc = g_read_cost_ns * SDL_GetPerformanceFrequency() * 1024 / 1000000000ull;
    SDL_Log("perf: a clock read costs %llu ns", (unsigned long long)g_read_cost_ns);
}

static void VitaTimingFrame(void)
{
#if defined(VITA_FINAL)
    // No sampled timing: the timed frame (1 in 16) cost several ms of clock
    // reads and was a small hitch; the numbers only feed the perf log.
    g_reads = 0;
    g_reipan_timing_on = 0;
    return;
#endif
    if (g_read_cost_ns == 0)
        VitaCalibrateClock();
    const uint64_t ns = SDL_GetTicksNS();
    const uint64_t pc = SDL_GetPerformanceCounter();
    if (g_reipan_timing_on)
    {
        const uint64_t spent_ns = (uint64_t)g_reads * g_read_cost_ns;
        const uint64_t spent_pc = ((uint64_t)g_reads * g_read_cost_pc) >> 10;
        const uint64_t real_ns = ns - g_clock_ns.real_base;
        const uint64_t real_pc = pc - g_clock_pc.real_base;
        g_clock_ns.base += (real_ns > spent_ns ? real_ns - spent_ns : 0) *
                           (uint64_t)g_reipan_timing_scale;
        g_clock_pc.base += (real_pc > spent_pc ? real_pc - spent_pc : 0) *
                           (uint64_t)g_reipan_timing_scale;
        g_reads_total += g_reads;
        ++g_timed_frames;
    }
    g_reads = 0;
    g_clock_ns.real_base = ns;
    g_clock_pc.real_base = pc;
    /* Debug bit 131072: time every frame.  Otherwise one frame in 16: a timed
     * frame reads the clock ~12000 times, ~11 ms on the Vita -- one in four
     * cost ~3 ms a frame on average and made every fourth frame a hitch. */
    const bool every = (g_vita_dbg & 131072u) != 0;
    g_reipan_timing_scale = every ? 1 : 16;
    g_reipan_timing_on = (every || (ReiPan_RendererGetFrameIndex() & 15) == 0) ? 1 : 0;
}
void VitaLogStreamStats(unsigned frames);
extern "C" void ReiPan_GsDumpUploads(int on);

uint32_t g_vita_dbg = 0;
VitaCensus g_census;
int g_vtrace = 0;
extern "C" unsigned int ReiPan_VitaDebugBits(void)
{
    return g_vita_dbg;
}
extern "C" void ReiPan_GPhaseProfileLog(unsigned frames);
extern "C" int ReiPan_IngameSplitLog(char *buf, int size, unsigned frames);
extern "C" void VitaCaptureStats(double *ms, unsigned *n);
extern "C" void ReiPan_GsSetDebug(unsigned value);

void VitaDebugRefresh(void)
{
#if defined(VITA_FINAL)
    return;   // no vita_debug.txt: every switch stays off
#endif
    static uint32_t tick = 0;
    if ((tick++ % 30u) != 0)
    {
        return;
    }
    uint32_t value = 0;
    SDL_IOStream *io = SDL_IOFromFile("ux0:data/zero3chs/vita_debug.txt", "rb");
    if (io != nullptr)
    {
        char buf[32] = {0};
        SDL_ReadIO(io, buf, sizeof(buf) - 1);
        SDL_CloseIO(io);
        value = (uint32_t)SDL_strtoul(buf, nullptr, 0);
    }
    if (value != g_vita_dbg)
    {
        SDL_Log("vita: debug switches %u", (unsigned)value);
        g_vita_dbg = value;
        ReiPan_GsSetDebug(value);
    }
}

namespace
{
constexpr int kScreenW = 960;
constexpr int kScreenH = 544;

// The PS2 frame is 640x448.  Until widescreen is wired up, show it 4:3,
// pillarboxed in the middle of the Vita screen.
constexpr int kPresentH = kScreenH;
constexpr int kPresentW = kScreenH * 640 / 448;
constexpr int kPresentX = (kScreenW - kPresentW) / 2;

bool               g_initialised = false;
unsigned long long g_frame_index = 0;

// The game draws into an offscreen target the size of the 4:3 present rect,
// which EndFrame then puts on screen.  Two reasons: the effects that copy the
// frame drawn so far (GS LocalCopy, effect_scr's frame-buffer reads) need it
// as a texture they can sample on the GPU, and nothing -- 3D included, which
// gxm does not clip to the viewport -- can spill into the pillarbox bars.
//
// Two of them, used in turn (sharing one depth buffer): the frame shown last
// stays whole while the next is drawn, for ReiPan_RendererReadbackScreen()
// -- a photograph is the frame on screen when the shutter fell.
GLuint g_scene_fbos[2] = {0, 0};
GLuint g_scene_texs[2] = {0, 0};
int    g_scene_cur = 0;
bool   g_scene_shown = false;   // g_scene_*s[g_scene_cur ^ 1] holds a shown frame
GLuint g_scene_fbo = 0;          // this frame's
GLuint g_scene_tex = 0;
GLuint g_scene_depth = 0;
bool   g_scene_tried = false;

GLuint MakeSceneTarget(GLuint *tex)
{
    glGenTextures(1, tex);
    glBindTexture(GL_TEXTURE_2D, *tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, kPresentW, kPresentH, 0, GL_RGBA,
                 GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    GLuint fbo = 0;
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, *tex, 0);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER,
                              g_scene_depth);
    const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (status != GL_FRAMEBUFFER_COMPLETE)
    {
        SDL_Log("vita: scene target incomplete (0x%x)", status);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDeleteFramebuffers(1, &fbo);
        glDeleteTextures(1, tex);
        *tex = 0;
        return 0;
    }
    return fbo;
}

void EnsureScene()
{
    if (g_scene_tried)
    {
        return;
    }
    g_scene_tried = true;
    glGenRenderbuffers(1, &g_scene_depth);
    glBindRenderbuffer(GL_RENDERBUFFER, g_scene_depth);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, kPresentW, kPresentH);
    g_scene_fbos[0] = MakeSceneTarget(&g_scene_texs[0]);
    if (g_scene_fbos[0] == 0)
    {
        SDL_Log("vita: drawing straight to the screen");
        glDeleteRenderbuffers(1, &g_scene_depth);
        g_scene_depth = 0;
        return;
    }
    g_scene_fbos[1] = MakeSceneTarget(&g_scene_texs[1]);
    if (g_scene_fbos[1] == 0)
    {
        // One target still draws; photographs then read nothing.
        g_scene_fbos[1] = g_scene_fbos[0];
        g_scene_texs[1] = g_scene_texs[0];
    }
    g_scene_fbo = g_scene_fbos[0];
    g_scene_tex = g_scene_texs[0];
    SDL_Log("vita: scene targets %dx%d ready (%s)", kPresentW, kPresentH,
            g_scene_fbos[1] != g_scene_fbos[0] ? "two" : "one");
}

// The start of a frame: draw into the target not on screen.
void FlipScene()
{
    if (g_scene_fbos[0] == 0)
    {
        return;
    }
    g_scene_cur ^= 1;
    g_scene_fbo = g_scene_fbos[g_scene_cur];
    g_scene_tex = g_scene_texs[g_scene_cur];
}

void EnsureInit()
{
    if (g_initialised)
    {
        return;
    }
    /* Scenes per frame an FBO render target may have in flight.  vitaGL's
     * default is 1, and the scene FBO is begun again after every frame copy
     * (8 a frame in game): each sceGxmBeginScene then waited for the GPU to
     * finish the scene before -- 15-45 ms a frame of the CPU waiting for the
     * GPU.  Debug bit 16777216 (read at start-up): keep vitaGL's 1. */
    VitaDebugRefresh();
    if ((g_vita_dbg & 16777216u) == 0)
    {
        vglSetupRenderTargetScenesNum(1, 8);
        SDL_Log("vita: fbo render targets 8 scenes per frame");
    }
    // 16 MB of main RAM kept free for the game before vitaGL takes the rest.
    vglInitExtended(0, kScreenW, kScreenH, 16 * 1024 * 1024, SCE_GXM_MULTISAMPLE_NONE);
    g_initialised = true;
    // GL calls from here on run on a render thread on core 1 (vita_glrt.cpp);
    // debug bit 2147483648 (read at start-up) keeps them on this thread.
    VitaRtStart();
}

// ── performance report ─────────────────────────────────────────────────────
// Every ~2 s one line goes to reipan.log: ReiPan's own profiler (game CPU,
// vblank wait, its named phases) and the Vita draw path's counters.  Averages
// are per frame over the window.
uint64_t g_swap_ticks = 0;
uint64_t g_gs_uploads = 0;
uint64_t g_gs_upload_bytes = 0;
uint64_t g_report_start = 0;
uint32_t g_report_frames = 0;
unsigned long long g_skipped_seen = 0;

double Ms(uint64_t ticks, uint32_t frames)
{
    if (frames == 0)
    {
        return 0.0;
    }
    return (double)ticks * 1000.0 / (double)SDL_GetPerformanceFrequency() / frames;
}

void ReportPerformance()
{
    const uint64_t now = SDL_GetPerformanceCounter();
    if (g_report_start == 0)
    {
        g_report_start = now;
        return;
    }
    ++g_report_frames;
    const double elapsed = (double)(now - g_report_start) / (double)SDL_GetPerformanceFrequency();
    if (elapsed < 2.0)
    {
        return;
    }

    ReiPanProfilerStats s;
    ReiPan_ProfilerConsumeStats(&s);
    const uint32_t f = g_report_frames;
    const unsigned long long skipped = ReiPan_GsUploadsSkipped();
    SDL_Log("perf: %.1f fps | frame %.1f (max %.1f) game %.1f vblank %.1f | "
            "sgd %.1f mesh %.1f skin %.1f lit %.1f sky %.1f bb %.1f mapput %.1f gsup %.1f (skip %.1f/f) | "
            "vita: tex %.1f (hash %.1f/f, new %.1f/f) video %.1f (%u fr) draw %.1f (%.0f/f, %.0f merged) 3d %.1f (%.0f/f, %.0f resident, %.0f lit, %.0f tri/f, %.0f merged) swap %.1f | gs %.0f up/f %.0f KB/f",
            f / elapsed, s.frame_ms, s.frame_max_ms, s.game_cpu_ms, s.vblank_wait_ms,
            s.sgd_cpu_ms, s.mesh_cpu_ms, s.mesh_skinning_ms, s.mesh_lighting_ms, s.sky_cpu_ms,
            s.billboard_cpu_ms, s.mapput_sort_ms + s.mapput_callback_ms, s.gs_upload_ms,
            (double)(skipped - g_skipped_seen) / f,
            Ms(g_vita_perf.resolve_ticks, f), (double)g_vita_perf.hashes / f,
            (double)g_vita_perf.downloads / f, Ms(g_vita_perf.video_ticks, f),
            g_vita_perf.video_frames, Ms(g_vita_perf.draw_ticks, f), (double)g_vita_perf.draws / f,
            (double)Vita2DTakeMerged() / f,
            Ms(g_vita_perf.draw3d_ticks, f), (double)g_vita_perf.draws3d / f,
            (double)g_vita_perf.resident_draws / f, (double)g_vita_perf.lit_draws / f,
            (double)g_vita_perf.tris3d / f, (double)VitaTakeMergedDraws() / f,
            Ms(g_swap_ticks, f), (double)g_gs_uploads / f,
            (double)g_gs_upload_bytes / 1024.0 / f);

    ReiPan_GPhaseProfileLog(f);
    {
        char ig[900];
        int len = ReiPan_IngameSplitLog(ig, (int)sizeof(ig) - 64, f);
        double cap_ms = 0.0;
        unsigned cap_n = 0;
        VitaCaptureStats(&cap_ms, &cap_n);
        snprintf(ig + len, sizeof(ig) - (size_t)len, " | cap %.1f (%.1f/f)", cap_ms / f,
                 (double)cap_n / f);
        SDL_Log("%s", ig);
    }
    {
        unsigned tex_count = 0;
        double tex_mb = 0.0;
        VitaTextureCacheStats(&tex_count, &tex_mb);
        unsigned meshes = 0, ranges = 0, pending = 0;
        double res_mb = 0.0;
        VitaResidentStats(&meshes, &ranges, &res_mb, &pending);
        SDL_Log("vglmem: textures %u (%.1f MB) resident meshes %u ranges %u (%.1f MB) "
                "buffers awaiting delete %u | pools: vram %.0f ram %.0f phycont %.0f MB",
                tex_count, tex_mb, meshes, ranges, res_mb, pending,
                vglMemTotal(VGL_MEM_VRAM) / 1048576.0, vglMemTotal(VGL_MEM_RAM) / 1048576.0,
                vglMemTotal(VGL_MEM_PHYCONT) / 1048576.0);
    }
    char gsv[512];
    ReiPan_GsVitaStats(gsv, (int)sizeof(gsv), f);
    SDL_Log("%s", gsv);
    {
        struct mallinfo mi = mallinfo();
        SDL_Log("heap: used %.1f MB of %.1f MB arena (limit 200 MB)",
                mi.uordblks / 1048576.0, mi.arena / 1048576.0);
    }
    SDL_Log("3dsplit: setup %.1f (tex %.1f, bind+uniforms %.1f) drawcall %.1f colour uploads %.0f/f "
            "cmp %.1f | resolve: consume %.1f identity %.1f | 3d tex: handle %.0f/f tex0 %.0f/f | "
            "resolves %.0f/f: memo %.0f mapped %.0f",
            Ms(g_vita_perf.setup3d_ticks, f), Ms(g_vita_perf.setup_tex_ticks, f),
            Ms(g_vita_perf.setup_uni_ticks, f), Ms(g_vita_perf.drawcall_ticks, f),
            (double)g_vita_perf.colour_uploads / f, Ms(g_vita_perf.colour_cmp_ticks, f),
            Ms(g_vita_perf.consume_ticks, f), Ms(g_vita_perf.texhash_ticks, f),
            (double)g_vita_perf.tex3d_handle / f, (double)g_vita_perf.tex3d_tex0 / f,
            (double)g_vita_perf.resolves / f, (double)g_vita_perf.resolve_memo / f,
            (double)g_vita_perf.resolve_mapped / f);
    VitaLogStreamStats(f);
    {
        auto ms = [&](int i) { return (double)g_rp_mesh_ns[i] / 1e6 / f; };
        auto per = [&](int i) { return (double)g_rp_mesh_n[i] / f; };
        SDL_Log("meshcpu: preset %.1f (%.0f/f) = light %.1f resolve %.1f colour %.1f "
                "resident %.1f (%.0f/f) fallback %.1f (%.0f/f) | runtime %.1f (%.0f/f, colours %.1f)"
                " | rt hit %.0f build %.1f volatile %.0f other %.1f /f",
                ms(6), per(6), ms(0), ms(1), ms(2), ms(3), per(3), ms(4), per(4), ms(5), per(5), ms(7),
                (double)g_rp_rt_stats[0] / f, (double)g_rp_rt_stats[1] / f, (double)g_rp_rt_stats[2] / f,
                (double)g_rp_rt_stats[3] / f);
        SDL_Log("chrcpu: putfunc %.1f (%.0f/f) skin %.1f (%.0f/f) post %.1f (%.0f/f) gather %.1f "
                "cmp %.1f rgba %.1f submit %.1f gsimg %.1f (%.0f/f)",
                ms(8), per(8), ms(10), per(10), ms(11), per(11), ms(12), ms(13), ms(9), ms(14),
                ms(15), per(15));
        SDL_Log("chrcpu2: unit prelude %.1f (lights %.1f) | volatile write %.1f | putfunc: mesh %.1f, "
                "rest %.1f",
                ms(16), ms(17), ms(19), ms(18), ms(8) - ms(18) - ms(10));
        if (g_timed_frames != 0)
        {
            const double reads = (double)g_reads_total / g_timed_frames;
            SDL_Log("clock: %.0f reads a timed frame, %.1f ms of it taken out of the timers",
                    reads, reads * (double)g_read_cost_ns / 1e6);
        }
        g_reads_total = 0;
        g_timed_frames = 0;
        for (int i = 0; i < 4; i++)
            g_rp_rt_stats[i] = 0;
        for (int i = 0; i < 24; i++)
        {
            g_rp_mesh_ns[i] = 0;
            g_rp_mesh_n[i] = 0;
        }
    }
    VitaLogBig2D(f);
    VitaRtLogStats(f);
    VitaRftLogStats(f);

    g_vita_perf = VitaPerf{};
    g_swap_ticks = 0;
    g_gs_uploads = 0;
    g_gs_upload_bytes = 0;
    g_skipped_seen = skipped;
    g_report_frames = 0;
    g_report_start = now;
}
}  // namespace

VitaPerf g_vita_perf;

// vitaGL up and the GL render thread started, from the game thread before
// the render-frontend thread takes over (vita_rft.cpp).
void VitaRendererEnsureInit(void)
{
    EnsureInit();
}

void ReiPan_RendererBeginFrame(void)
{
    EnsureInit();
    VitaReapBuffers();
    VitaTimingFrame();
    if (!g_vita_rft_on)
        ReiPan_ProfilerBeginFrame();   // else the game thread did (vita_rft.cpp)
    VitaEnd3D();
    EnsureScene();
    FlipScene();
    VitaReset2DDepth();
    glDisable(GL_SCISSOR_TEST);
    glDepthMask(GL_TRUE);
    VitaBindScene();
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClearDepth(0.0);  // reversed Z: far is 0
    VitaDebugRefresh();
    if ((g_vita_dbg & 4194304u) != 0 && g_vtrace < 1)
        g_vtrace = 1;   // debug 4194304: trace every frame
    VTRACE("T f%llu begin", (unsigned long long)g_frame_index);
    {
        // Bit 256: list one frame's GS uploads, then clear the bit's effect.
        static bool dumped = false;
        const bool want = (g_vita_dbg & 256u) != 0 && !dumped;
        ReiPan_GsDumpUploads(want ? 1 : 0);
        if (want)
        {
            SDL_Log("gsdump: ---- frame ----");
            dumped = true;
        }
        if ((g_vita_dbg & 256u) == 0)
            dumped = false;
    }
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
}

void ReiPan_RendererEndFrame(void)
{
    EnsureInit();
    if (!g_vita_rft_on)
        ReiPan_ProfilerBeginRenderer();
    VitaEnd3D();
    VitaCaptureEndOfFrame();
    if (g_scene_fbo != 0)
    {
        // Put the scene on screen, pillarboxed.  The scene texture is in GL
        // orientation (row 0 at the bottom), as is the screen.
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDisable(GL_SCISSOR_TEST);
        glViewport(0, 0, kScreenW, kScreenH);
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        VitaDrawTextureRect(g_scene_tex, kPresentX, 0, kPresentW, kPresentH, false);
    }
    const uint64_t swap_start = SDL_GetPerformanceCounter();
    VTRACE("T f%llu swap", (unsigned long long)g_frame_index);
    vglSwapBuffers(GL_FALSE);
    g_scene_shown = g_scene_fbo != 0;
    g_swap_ticks += SDL_GetPerformanceCounter() - swap_start;
    if (g_vtrace > 0)
    {
        glFinish();
        SDL_Log("T f%llu gpu ok", (unsigned long long)g_frame_index);
    }
    if (!g_vita_rft_on)
        ReiPan_ProfilerEndFrame();
    g_gs_uploads += ReiPan_GsGetUploadCountLive();
    g_gs_upload_bytes += ReiPan_GsGetUploadBytesLive();
    ReiPan_GsResetFrameMetrics();
    ++g_frame_index;
    ReportPerformance();
    {
        /* The frame's census, only while tracing (debug bit 4194304): the
         * stats walk every texture and resident range. */
        const VitaCensus &c = g_census;
        if (g_vtrace > 0)
        {
            unsigned tex_count = 0, meshes = 0, ranges = 0, pending = 0;
            double tex_mb = 0.0, res_mb = 0.0;
            VitaTextureCacheStats(&tex_count, &tex_mb);
            VitaResidentStats(&meshes, &ranges, &res_mb, &pending);
            SDL_Log("fc %llu: res %u idx %u (v%u i%u) str %u (n%u) 2d %u cap %u/%u "
                    "tex+ %u (%ux%u) tex- %u (mem %u) mesh+ %u (v%u) mesh- %u reap %u cbo+ %u "
                    "oom %u npot3d %u rangefix %u scfix %u scempty %u | tex %.1f MB res %.1f MB",
                    (unsigned long long)g_frame_index, c.res, c.idx, c.idx_v, c.idx_i, c.str,
                    c.str_n, c.d2, c.cap, c.cap_new, c.tex_new, c.tex_w, c.tex_h, c.tex_del,
                    c.evict_mem, c.mesh_new, c.mesh_new_v, c.mesh_del, c.reap, c.cbo_new,
                    c.oom, c.npot3d, c.range_fix, c.sc_fix, c.sc_empty, tex_mb, res_mb);
            --g_vtrace;
        }
        g_census = VitaCensus{};
    }
}

unsigned long long ReiPan_RendererGetFrameIndex(void)
{
    return g_frame_index;
}

void ReiPan_RendererGetViewExtend(float *ext_x, float *ext_y)
{
    if (ext_x) *ext_x = 1.0f;
    if (ext_y) *ext_y = 1.0f;
}

void ReiPan_RendererGetViewBounds(float *x0, float *y0, float *x1, float *y1)
{
    if (x0) *x0 = 0.0f;
    if (y0) *y0 = 0.0f;
    if (x1) *x1 = 640.0f;
    if (y1) *y1 = 448.0f;
}

void ReiPan_RendererGetPresentRect(int *x, int *y, int *width, int *height)
{
    if (x) *x = kPresentX;
    if (y) *y = 0;
    if (width) *width = kPresentW;
    if (height) *height = kPresentH;
}

int VitaSceneX(void)
{
    return g_scene_fbo != 0 ? 0 : kPresentX;
}

unsigned int VitaSceneTexture(void)
{
    return g_scene_tex;
}

void VitaBindScene(void)
{
    glBindFramebuffer(GL_FRAMEBUFFER, g_scene_fbo);
    glViewport(VitaSceneX(), 0, kPresentW, kPresentH);
}

// A GS LOCAL->HOST store of the frame on screen (reipan_renderer.h): the
// last shown scene target, read back on the render thread once everything
// before it has run, then box-filtered from the ROM's 640x448 frame
// coordinates into dst.  Alpha is the PS2's 0x80, as on the PC.
int ReiPan_RendererReadbackScreen(unsigned char *dst, int dst_pitch, int src_x, int src_y,
                                  int src_w, int src_h, int dst_w, int dst_h)
{
    if (dst_pitch <= 0)
        dst_pitch = dst_w;
    if (dst == nullptr || dst_w <= 0 || dst_h <= 0 || dst_pitch < dst_w || src_w <= 0 ||
        src_h <= 0 || !g_scene_shown || g_scene_fbos[0] == 0 ||
        g_scene_fbos[1] == g_scene_fbos[0])
    {
        return 0;
    }
    const uint64_t t0 = SDL_GetTicksNS();
    static std::vector<unsigned char> pixels;
    pixels.resize((size_t)kPresentW * kPresentH * 4);
    auto *call = static_cast<VitaReadScene *>(
        VitaRtCallBegin(VitaRtReadScene, sizeof(VitaReadScene), 0));
    call->tex = g_scene_texs[g_scene_cur ^ 1];
    call->fbo = g_scene_fbos[g_scene_cur ^ 1];
    call->w = kPresentW;
    call->h = kPresentH;
    call->out = pixels.data();
    VitaRtCallEnd();
    VitaRtSync();

    // glReadPixels rows run bottom-up; the frame's row 0 is its top.
    const bool flip = true;
    const auto sx = [](int x) { return (int)((long long)x * kPresentW / 640); };
    const auto sy = [](int y) { return (int)((long long)y * kPresentH / 448); };
    for (int dy = 0; dy < dst_h; dy++)
    {
        int y0 = sy(src_y + (int)((long long)dy * src_h / dst_h));
        int y1 = sy(src_y + (int)((long long)(dy + 1) * src_h / dst_h));
        y0 = std::max(0, std::min(y0, kPresentH - 1));
        y1 = std::max(y0 + 1, std::min(y1, kPresentH));
        for (int dx = 0; dx < dst_w; dx++)
        {
            int x0 = sx(src_x + (int)((long long)dx * src_w / dst_w));
            int x1 = sx(src_x + (int)((long long)(dx + 1) * src_w / dst_w));
            x0 = std::max(0, std::min(x0, kPresentW - 1));
            x1 = std::max(x0 + 1, std::min(x1, kPresentW));
            unsigned r = 0, g = 0, b = 0, n = 0;
            for (int y = y0; y < y1; y++)
            {
                const int row = flip ? kPresentH - 1 - y : y;
                const unsigned char *p = pixels.data() + ((size_t)row * kPresentW + x0) * 4;
                for (int x = x0; x < x1; x++, p += 4)
                {
                    r += p[0];
                    g += p[1];
                    b += p[2];
                    n++;
                }
            }
            unsigned char *out = dst + ((size_t)dy * dst_pitch + dx) * 4;
            out[0] = (unsigned char)(r / n);
            out[1] = (unsigned char)(g / n);
            out[2] = (unsigned char)(b / n);
            out[3] = 0x80;
        }
    }
    static int logged = 0;
    if (logged < 50 && ++logged)
    {
        unsigned long long sum[3] = {0, 0, 0};
        for (int dy = 0; dy < dst_h; dy++)
            for (int dx = 0; dx < dst_w; dx++)
                for (int c = 0; c < 3; c++)
                    sum[c] += dst[((size_t)dy * dst_pitch + dx) * 4 + c];
        const unsigned long long n = (unsigned long long)dst_w * dst_h;
        SDL_Log("vita: screen read back (%d,%d %dx%d -> %dx%d) in %.1f ms: mean %llu %llu %llu",
                src_x, src_y, src_w, src_h, dst_w, dst_h, (SDL_GetTicksNS() - t0) / 1e6,
                sum[0] / n, sum[1] / n, sum[2] / n);
    }
    return 1;
}

void VitaDrawTextureRect(unsigned int tex, int x, int y, int w, int h, bool flip)
{
    VitaEnd3D();
    glViewport(x, y, w, h);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrthof(0.0f, 1.0f, 0.0f, 1.0f, -1.0f, 1.0f);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_ALPHA_TEST);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_CULL_FACE);
    glEnable(GL_TEXTURE_2D);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
    // Corners: bottom-left, bottom-right, top-left, top-right of the target.
    static const float kPos[8] = {0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f};
    const float vb = flip ? 1.0f : 0.0f;
    const float vt = flip ? 0.0f : 1.0f;
    const float uv[8] = {0.0f, vb, 1.0f, vb, 0.0f, vt, 1.0f, vt};
    glEnableClientState(GL_VERTEX_ARRAY);
    glDisableClientState(GL_COLOR_ARRAY);
    glEnableClientState(GL_TEXTURE_COORD_ARRAY);
    glColor4f(1.0f, 1.0f, 1.0f, 1.0f);
    glVertexPointer(2, GL_FLOAT, 0, kPos);
    glTexCoordPointer(2, GL_FLOAT, 0, uv);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

void VitaBegin2D(void)
{
    glViewport(VitaSceneX(), 0, kPresentW, kPresentH);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrthof(0.0f, 640.0f, 448.0f, 0.0f, -1.0f, 1.0f);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
}

void ReiPan_RendererGetRenderSize(int *width, int *height)
{
    if (width) *width = kPresentW;
    if (height) *height = kPresentH;
}

void VitaBegin3D(void)
{
    glViewport(VitaSceneX(), 0, kPresentW, kPresentH);
}

// The render-frontend thread: the game's renderer and GS calls, run on core 2.
//
// On the Vita the game thread (core 0) spent ~45 ms a frame in game logic of
// ~2 ms and draw submission -- texture identities, GS uploads, resident-mesh
// setup -- while the GL thread (core 1) ran ~7 ms and core 2 sat idle.  Here
// every entry point the game calls copies its arguments into a ring and
// returns; one thread pinned to core 2 runs the real ones (VitaImpl_*, see
// vita_impl_names.h) in the same order.  The game thread runs at most one
// frame ahead of it.
//
// What the game reads back is answered on this side:
//  * ReiPan_RendererDrawResidentMesh(), the mesh streams and the indexed
//    meshes return whether they drew; their checks run here against copies of
//    the resident meshes, the camera and the shadow nesting, kept by the
//    wrappers of the calls that change them.
//  * ReiPan_GsCachedSendBegin() always says "send"; the font pack's uploads
//    are then passed by reference and dropped there if the cache held.
//  * The few calls that read renderer state (ResolveTexture, ReadbackScreen,
//    GsStore, CreateResidentMesh) wait for the ring to empty and run here.
//
// Debug bit 268435456 (read at start-up) keeps everything on the game thread.

#include <malloc.h>

#include <atomic>
#include <cmath>
#include <cstring>
#include <unordered_map>
#include <vector>

#include <SDL3/SDL_log.h>
#include <SDL3/SDL_mutex.h>
#include <SDL3/SDL_properties.h>
#include <SDL3/SDL_thread.h>
#include <SDL3/SDL_timer.h>

// The implementations under their VitaImpl_* names first...
#include "vita_impl_names.h"
#include "reipan/gs/reipan_gs_c.h"
#include "reipan/reipan_profiler.h"
#include "reipan/rendering/reipan_renderer.h"
#include "vita_api_ext.h"
#include "vita_impl_names_undef.h"

#include "vita_draw3d_rt.h"
#include "vita_renderer_internal.h"

extern "C" int VitaPinCurrentThread(int core);

// ...then the public names, declared with exactly their types.
#define RFT_PUBLIC(name) extern "C" decltype(VitaImpl_##name) ReiPan_##name;
RFT_PUBLIC(RendererBeginFrame)
RFT_PUBLIC(RendererEndFrame)
RFT_PUBLIC(RendererGetFrameIndex)
RFT_PUBLIC(RendererSetGsAlphaRegister)
RFT_PUBLIC(RendererSetGsScissorRegister)
RFT_PUBLIC(RendererSetGsTestRegister)
RFT_PUBLIC(RendererSetGsZbufRegister)
RFT_PUBLIC(RendererSet2dAlphaTest)
RFT_PUBLIC(RendererSetGs2dDepth)
RFT_PUBLIC(RendererSetMirrorWinding)
RFT_PUBLIC(RendererSetFog)
RFT_PUBLIC(RendererSetFontTexture)
RFT_PUBLIC(RendererSet3DViewProjection)
RFT_PUBLIC(RendererShadowBeginCaster)
RFT_PUBLIC(RendererShadowEndCaster)
RFT_PUBLIC(RendererShadowBeginReceiver)
RFT_PUBLIC(RendererShadowEndReceiver)
RFT_PUBLIC(RendererShadowSaveCamera)
RFT_PUBLIC(RendererShadowRestoreCamera)
RFT_PUBLIC(RendererShadowReset)
RFT_PUBLIC(RendererDrawTexturedQuad)
RFT_PUBLIC(RendererDrawTexturedQuadClamp)
RFT_PUBLIC(RendererDrawTexturedQuadDepth)
RFT_PUBLIC(RendererDrawSkyQuad)
RFT_PUBLIC(RendererDrawFontQuad)
RFT_PUBLIC(RendererDrawFontQuadTex0)
RFT_PUBLIC(RendererDrawSolidQuad)
RFT_PUBLIC(RendererDrawSolidTriangles2D)
RFT_PUBLIC(RendererDrawTexturedTriangles2D)
RFT_PUBLIC(RendererDrawClipTriangles)
RFT_PUBLIC(RendererDrawBillboardTriangles)
RFT_PUBLIC(RendererDrawMeshTriangles)
RFT_PUBLIC(RendererCaptureGsBlock)
RFT_PUBLIC(RendererCaptureScreen)
RFT_PUBLIC(RendererDrawCapturedScreen)
RFT_PUBLIC(RendererClearMirrorDepth)
RFT_PUBLIC(RendererBeginMeshStream)
RFT_PUBLIC(RendererAppendMeshTriangle)
RFT_PUBLIC(RendererCommitMeshStream)
RFT_PUBLIC(RendererAbortMeshStream)
RFT_PUBLIC(RendererDrawResidentMesh)
RFT_PUBLIC(RendererCreateResidentMesh)
RFT_PUBLIC(RendererReleaseResidentMesh)
RFT_PUBLIC(RendererResolveTexture)
RFT_PUBLIC(RendererReadbackScreen)
RFT_PUBLIC(VitaBeginIndexedMesh)
RFT_PUBLIC(VitaEndIndexedMesh)
RFT_PUBLIC(VitaDrawIndexedMesh)
RFT_PUBLIC(VitaColourHint)
RFT_PUBLIC(GsUpload)
RFT_PUBLIC(GsStore)
RFT_PUBLIC(GsCachedSendBegin)
RFT_PUBLIC(GsCachedSendEnd)
RFT_PUBLIC(GsSetUploadSuppressed)
RFT_PUBLIC(GsSetUploadObserver)
RFT_PUBLIC(GsGetUploadCountLive)
#undef RFT_PUBLIC

static_assert(sizeof(sceGsTex0) == 8, "TEX0 travels as its 64 bits");
static_assert(sizeof(VitaV3) == 13 * sizeof(float), "ReiPan_VitaBeginIndexedMesh's vertices");

bool g_vita_rft_on = false;

namespace
{
constexpr uint32_t kRftOffBit = 268435456u;

// ── the ring ───────────────────────────────────────────────────────────────
// Records of a 16-byte header (size, function) and the arguments.  One
// producer (the game thread), one consumer (the frontend thread); positions
// count bytes forever and wrap with the 32-bit counters.  A record that would
// run past the end is preceded by a filler (no function) to the end.
typedef void (*RftFn)(const void *payload);
struct alignas(16) Rec
{
    uint32_t size;
    RftFn fn;
};
static_assert(sizeof(Rec) == 16, "record header");

constexpr uint32_t kRingBytes = 8u << 20;
constexpr uint32_t kRingMask = kRingBytes - 1;
// Bigger payloads are not queued: the ring is emptied and the call made here.
constexpr size_t kBigPayload = kRingBytes / 4;

unsigned char *g_ring = nullptr;
uint32_t g_wpos = 0;                   // game thread: the next record's place
uint32_t g_open = 0;                   // the record being written, its size
std::atomic<uint32_t> g_head{0};       // records up to here are the thread's
std::atomic<uint32_t> g_tail{0};       // ...and it has run them up to here
std::atomic<int> g_rft_sleeping{0};
std::atomic<int> g_game_waits_space{0};
std::atomic<int> g_game_waits_frame{0};
std::atomic<uint32_t> g_frames_done{0};
uint32_t g_frames_sent = 0;
SDL_Semaphore *g_sem_work = nullptr;
SDL_Semaphore *g_sem_space = nullptr;
SDL_Semaphore *g_sem_drained = nullptr;
SDL_Semaphore *g_sem_frame = nullptr;
SDL_Thread *g_thread = nullptr;
int g_pin_rc = -1;

extern "C" unsigned long long ReiPan_VitaNowNs(void);  // sampled perf clock (vita_renderer.cpp)

struct RftStats
{
    uint64_t busy_ns = 0;          // frontend thread running records
    uint64_t wait_space_ns = 0;    // game thread: ring full
    uint64_t wait_frame_ns = 0;    // game thread: a frame ahead already
    uint64_t wait_drain_ns = 0;    // game thread: emptying it for a sync call
    uint64_t bytes = 0;
    uint64_t upload_bytes = 0;
    uint64_t upload_copy_ns = 0;   // game thread: copying upload bytes (sampled clock)
    uint64_t colour_bytes = 0;     // resident draws: colours sent
    uint32_t resident = 0;
    uint32_t resident_hinted = 0;
    uint32_t records = 0;
    uint32_t drains = 0;
    uint32_t uploads = 0;
    uint32_t uploads_ref = 0;
    uint32_t big = 0;
};
RftStats g_st;

uint64_t NowNs()
{
    return SDL_GetTicksNS();
}

uint32_t RingFree()
{
    return kRingBytes - (g_wpos - g_tail.load());
}

void WaitSpace(uint32_t need)
{
    if (RingFree() >= need)
        return;
    const uint64_t t = NowNs();
    for (;;)
    {
        g_game_waits_space.store(1);
        if (RingFree() >= need)
            break;
        SDL_WaitSemaphore(g_sem_space);
        if (RingFree() >= need)
            break;
    }
    g_game_waits_space.store(0);
    g_st.wait_space_ns += NowNs() - t;
}

// Room for a record of `payload` bytes; its arguments go at the pointer
// returned, then RingEnd() hands it over (or RingCancel() drops it).
void *RingBegin(RftFn fn, size_t payload)
{
    const uint32_t total = (uint32_t)((sizeof(Rec) + payload + 15) & ~(size_t)15);
    uint32_t off = g_wpos & kRingMask;
    const uint32_t contiguous = kRingBytes - off;
    WaitSpace(contiguous < total ? contiguous + total : total);
    if (contiguous < total)
    {
        Rec *filler = reinterpret_cast<Rec *>(g_ring + off);
        filler->size = contiguous;
        filler->fn = nullptr;
        g_wpos += contiguous;
        off = 0;
    }
    Rec *r = reinterpret_cast<Rec *>(g_ring + off);
    r->size = total;
    r->fn = fn;
    g_open = total;
    return r + 1;
}

void RingEnd()
{
    g_wpos += g_open;
    g_st.bytes += g_open;
    ++g_st.records;
    g_open = 0;
    g_head.store(g_wpos);
    if (g_rft_sleeping.load() != 0 && g_rft_sleeping.exchange(0) != 0)
        SDL_SignalSemaphore(g_sem_work);
}

void RingCancel()
{
    g_open = 0;
}

void Simple(RftFn fn)
{
    RingBegin(fn, 0);
    RingEnd();
}

template <class T>
void PutValue(RftFn fn, const T &value)
{
    void *p = RingBegin(fn, sizeof(T));
    std::memcpy(p, &value, sizeof(T));
    RingEnd();
}

template <class T>
const T &Value(const void *p)
{
    return *static_cast<const T *>(p);
}

// A record's arrays sit after its header struct at 16-byte offsets; offset 0
// means "none" (the header is there).
struct Layout
{
    uint32_t n;
    explicit Layout(size_t head) : n((uint32_t)((head + 15) & ~(size_t)15)) {}
    uint32_t Add(size_t bytes)
    {
        if (bytes == 0)
            return 0;
        const uint32_t at = n;
        n += (uint32_t)((bytes + 15) & ~(size_t)15);
        return at;
    }
};

template <class T>
T *At(void *base, uint32_t off)
{
    return reinterpret_cast<T *>(static_cast<unsigned char *>(base) + off);
}

template <class T>
const T *AtC(const void *base, uint32_t off)
{
    return off == 0 ? nullptr
                    : reinterpret_cast<const T *>(static_cast<const unsigned char *>(base) + off);
}

void CopyTo(void *base, uint32_t off, const void *src, size_t bytes)
{
    if (off != 0 && src != nullptr && bytes != 0)
        std::memcpy(At<unsigned char>(base, off), src, bytes);
}

uint64_t Tex0Bits(const sceGsTex0 *tex0)
{
    uint64_t bits = 0;
    if (tex0 != nullptr)
        std::memcpy(&bits, tex0, sizeof(bits));
    return bits;
}

sceGsTex0 Tex0From(uint64_t bits)
{
    sceGsTex0 t;
    std::memcpy(&t, &bits, sizeof(t));
    return t;
}

// ── the frontend thread ────────────────────────────────────────────────────
int SDLCALL RftThread(void *)
{
    // Core 3 is the system's; whether this console lets an app onto it
    // (CapUnlocker and the like) decides what could move there.  Try, say,
    // and come back.
    const int core3_rc = VitaPinCurrentThread(3);
    SDL_Log("rft: core 3 probe: %08x (%s)", (unsigned)core3_rc,
            core3_rc == 0 ? "usable" : "not available to this app");
    g_pin_rc = VitaPinCurrentThread(2);
    uint32_t tail = g_tail.load();
    for (;;)
    {
        uint32_t head = g_head.load();
        if (head == tail)
        {
            g_rft_sleeping.store(1);
            head = g_head.load();
            if (head == tail)
                SDL_WaitSemaphore(g_sem_work);
            g_rft_sleeping.store(0);
            continue;
        }
        const uint64_t t0 = NowNs();
        while (tail != head)
        {
            const Rec *r = reinterpret_cast<const Rec *>(g_ring + (tail & kRingMask));
            const uint32_t size = r->size;
            if (r->fn != nullptr)
                r->fn(r + 1);
            tail += size;
            g_tail.store(tail);
            if (g_game_waits_space.load() != 0 && g_game_waits_space.exchange(0) != 0)
                SDL_SignalSemaphore(g_sem_space);
        }
        g_st.busy_ns += NowNs() - t0;
    }
    return 0;
}

void ExecFence(const void *)
{
    SDL_SignalSemaphore(g_sem_drained);
}

// Everything queued has run: the renderer's state is the game thread's to
// read and change until the next record goes in.
void Drain()
{
    if (!g_vita_rft_on || g_tail.load() == g_wpos)
        return;
    const uint64_t t = NowNs();
    Simple(ExecFence);
    SDL_WaitSemaphore(g_sem_drained);
    ++g_st.drains;
    g_st.wait_drain_ns += NowNs() - t;
}

void WaitFrames(uint32_t ahead)
{
    if (g_frames_sent - g_frames_done.load() <= ahead)
        return;
    const uint64_t t = NowNs();
    for (;;)
    {
        g_game_waits_frame.store(1);
        if (g_frames_sent - g_frames_done.load() <= ahead)
            break;
        SDL_WaitSemaphore(g_sem_frame);
        if (g_frames_sent - g_frames_done.load() <= ahead)
            break;
    }
    g_game_waits_frame.store(0);
    g_st.wait_frame_ns += NowNs() - t;
}

unsigned long long g_game_frame = 0;

bool RftStart()
{
    g_ring = static_cast<unsigned char *>(memalign(64, kRingBytes));
    g_sem_work = SDL_CreateSemaphore(0);
    g_sem_space = SDL_CreateSemaphore(0);
    g_sem_drained = SDL_CreateSemaphore(0);
    g_sem_frame = SDL_CreateSemaphore(0);
    if (g_ring == nullptr || g_sem_work == nullptr || g_sem_space == nullptr ||
        g_sem_drained == nullptr || g_sem_frame == nullptr)
    {
        SDL_Log("rft: not started (ring %p, %s); everything on the game thread",
                (void *)g_ring, SDL_GetError());
        return false;
    }
    // The upload observer and the suppression now act on the game thread,
    // before an upload is queued.
    VitaImpl_GsSetUploadObserver(nullptr, nullptr);
    VitaImpl_GsSetUploadSuppressed(0);

    SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetPointerProperty(props, SDL_PROP_THREAD_CREATE_ENTRY_FUNCTION_POINTER,
                           (void *)RftThread);
    SDL_SetStringProperty(props, SDL_PROP_THREAD_CREATE_NAME_STRING, "vita-rft");
    SDL_SetNumberProperty(props, SDL_PROP_THREAD_CREATE_STACKSIZE_NUMBER, 2 * 1024 * 1024);
    g_thread = SDL_CreateThreadWithProperties(props);
    SDL_DestroyProperties(props);
    if (g_thread == nullptr)
    {
        SDL_Log("rft: thread not created (%s); everything on the game thread", SDL_GetError());
        return false;
    }
    g_game_frame = VitaImpl_RendererGetFrameIndex();
    g_vita_rft_on = true;
    SDL_Log("rft: renderer frontend on its own thread (core 2), ring %u KB",
            (unsigned)(kRingBytes / 1024));
    return true;
}

// ── the game thread's copies ───────────────────────────────────────────────
void Mul(float *out, const float *a, const float *b)
{
    float r[16];
    for (int row = 0; row < 4; row++)
        for (int col = 0; col < 4; col++)
            r[row * 4 + col] = a[row * 4 + 0] * b[0 * 4 + col] + a[row * 4 + 1] * b[1 * 4 + col] +
                               a[row * 4 + 2] * b[2 * 4 + col] + a[row * 4 + 3] * b[3 * 4 + col];
    std::memcpy(out, r, sizeof(r));
}

bool Finite16(const float *m)
{
    for (int i = 0; i < 16; i++)
        if (!std::isfinite(m[i]))
            return false;
    return true;
}

// Camera and shadow nesting, as vita_draw3d.cpp keeps them.
float g_view[16];
float g_proj[16];
float g_vp[16];
bool g_cam_valid = false;
float g_saved_view[16];
float g_saved_proj[16];
bool g_saved_valid = false;
int g_caster = 0;
int g_receiver = 0;

void GameSetCamera(const float *view, const float *proj)
{
    std::memcpy(g_view, view, sizeof(g_view));
    std::memcpy(g_proj, proj, sizeof(g_proj));
    Mul(g_vp, g_view, g_proj);
    g_cam_valid = true;
}

bool Shadowed()
{
    return g_caster > 0 || g_receiver > 0;
}

// The resident meshes: what their draws are checked against, and each
// range's colour hint as the frontend thread will have it.
struct MirrorRange
{
    bool checked = false;
    bool valid = false;
    unsigned int index_count = 0;
    unsigned int vertex_count = 0;
    bool has_colours = false;
    const void *hint_key = nullptr;
    unsigned long long hint_version = 0;
};
struct MirrorMesh
{
    unsigned int vertex_count = 0;
    std::vector<unsigned int> indices;
    std::unordered_map<uint64_t, MirrorRange> ranges;
};
std::unordered_map<unsigned int, MirrorMesh> g_meshes;
const void *g_hint_key = nullptr;
unsigned long long g_hint_version = 0;

// Light images: sent whole only when they differ from the last one sent.
ReiPanLightState g_lights_sent;
bool g_lights_valid = false;
ReiPanLightState g_rft_lights;   // the frontend thread's copy

int LightsMode(const ReiPanLightState *l)
{
    if (l == nullptr)
        return 0;
    if (g_lights_valid && VitaBytesEqual(&g_lights_sent, l, sizeof(*l)))
        return 1;
    return 2;
}

size_t LightsBytes(int mode)
{
    return mode == 2 ? sizeof(ReiPanLightState) : 0;
}

void LightsSent(int mode, const ReiPanLightState *l)
{
    if (mode == 2)
    {
        std::memcpy(&g_lights_sent, l, sizeof(g_lights_sent));
        g_lights_valid = true;
    }
}

// Frontend thread: the light image a record names.  Always called for a
// record that carries one, so the copy follows the game thread's.
const ReiPanLightState *LightsAt(int mode, const void *src)
{
    if (mode == 0)
        return nullptr;
    if (mode == 2 && src != nullptr)
        std::memcpy(&g_rft_lights, src, sizeof(g_rft_lights));
    return &g_rft_lights;
}

// GS upload state on the game side.
void (*g_observer)(const sceGsLoadImage *, void *) = nullptr;
void *g_observer_user = nullptr;
bool g_suppressed = false;
int g_cached = -1;        // game: inside a cached send
int g_rft_cached_skip = -1;   // frontend: the cache held, drop its uploads

int UploadBytes(int psm, int w, int h)
{
    if (w <= 0 || h <= 0)
        return 0;
    switch (psm)
    {
    case 0x00: case 0x30: return w * h * 4;                 // CT32 Z32
    case 0x01: case 0x31: return w * h * 3;                 // CT24 Z24
    case 0x02: case 0x0a: case 0x32: case 0x3a: return w * h * 2;   // CT16(S) Z16(S)
    case 0x13: case 0x1b: return w * h;                     // T8 T8H
    case 0x14: case 0x24: case 0x2c: return (w * h + 1) >> 1;   // T4 T4HL T4HH
    default: return 0;
    }
}

// Mesh streams: the game's token, and the renderer's for the same stream.
unsigned int g_stream_open = 0;
unsigned int g_stream_next = 1;
unsigned int g_rft_stream_game = 0;
unsigned int g_rft_stream_impl = 0;

// The indexed mesh being filled: 1 queued, 2 made here (too big to queue).
int g_idx_state = 0;
void *g_idx_base = nullptr;
int g_idx_lights_mode = 0;
uint32_t g_idx_lights_off = 0;

// ── records ────────────────────────────────────────────────────────────────
void ExecBeginFrame(const void *) { VitaImpl_RendererBeginFrame(); }

void ExecEndFrame(const void *)
{
    VitaImpl_RendererEndFrame();
    g_frames_done.fetch_add(1);
    if (g_game_waits_frame.load() != 0 && g_game_waits_frame.exchange(0) != 0)
        SDL_SignalSemaphore(g_sem_frame);
}

void ExecAlpha(const void *p) { VitaImpl_RendererSetGsAlphaRegister(Value<unsigned long long>(p)); }
void ExecScissor(const void *p) { VitaImpl_RendererSetGsScissorRegister(Value<unsigned long long>(p)); }
void ExecTest(const void *p) { VitaImpl_RendererSetGsTestRegister(Value<unsigned long long>(p)); }
void ExecZbuf(const void *p) { VitaImpl_RendererSetGsZbufRegister(Value<unsigned long long>(p)); }
void ExecAlphaTest2d(const void *p) { VitaImpl_RendererSet2dAlphaTest(Value<int>(p)); }
void ExecDepth2d(const void *p) { VitaImpl_RendererSetGs2dDepth(Value<unsigned int>(p)); }
void ExecMirrorWinding(const void *p) { VitaImpl_RendererSetMirrorWinding(Value<int>(p)); }

struct FogRec
{
    int enable;
    float f_min, f_max, fa, fb;
    int r, g, b;
};
void ExecFog(const void *p)
{
    const FogRec &f = Value<FogRec>(p);
    VitaImpl_RendererSetFog(f.enable, f.f_min, f.f_max, f.fa, f.fb, f.r, f.g, f.b);
}

struct FontTexRec
{
    int bank;
    uint32_t has_tex0;
    uint64_t tex0;
};
void ExecFontTex(const void *p)
{
    const FontTexRec &f = Value<FontTexRec>(p);
    const sceGsTex0 t = Tex0From(f.tex0);
    VitaImpl_RendererSetFontTexture(f.bank, f.has_tex0 != 0 ? &t : nullptr);
}

struct CameraRec
{
    float view[16];
    float proj[16];
};
void ExecCamera(const void *p)
{
    const CameraRec &c = Value<CameraRec>(p);
    VitaImpl_RendererSet3DViewProjection(c.view, c.proj);
}
void ExecCasterBegin(const void *) { VitaImpl_RendererShadowBeginCaster(); }
void ExecCasterEnd(const void *) { VitaImpl_RendererShadowEndCaster(); }
void ExecReceiverBegin(const void *) { VitaImpl_RendererShadowBeginReceiver(); }
void ExecReceiverEnd(const void *) { VitaImpl_RendererShadowEndReceiver(); }
void ExecSaveCamera(const void *) { VitaImpl_RendererShadowSaveCamera(); }
void ExecRestoreCamera(const void *) { VitaImpl_RendererShadowRestoreCamera(); }
void ExecShadowReset(const void *) { VitaImpl_RendererShadowReset(); }

// Every quad entry point: what each takes of it.
struct QuadRec
{
    uint32_t has_tex0, has_xy, has_uv;
    int bank;
    uint64_t tex0;
    uint64_t clamp;
    int frame;
    float ndc_z, view_depth;
    unsigned char rgba[4];
    float xy[8];
    float uv[8];
};
QuadRec *BeginQuad(RftFn fn, const sceGsTex0 *tex0, const float *xy, const float *uv,
                   unsigned char r, unsigned char g, unsigned char b, unsigned char a)
{
    QuadRec *q = static_cast<QuadRec *>(RingBegin(fn, sizeof(QuadRec)));
    q->has_tex0 = tex0 != nullptr;
    q->tex0 = Tex0Bits(tex0);
    q->has_xy = xy != nullptr;
    q->has_uv = uv != nullptr;
    if (xy != nullptr)
        std::memcpy(q->xy, xy, sizeof(q->xy));
    if (uv != nullptr)
        std::memcpy(q->uv, uv, sizeof(q->uv));
    q->rgba[0] = r;
    q->rgba[1] = g;
    q->rgba[2] = b;
    q->rgba[3] = a;
    q->bank = 0;
    q->clamp = 0;
    q->frame = 0;
    q->ndc_z = 0.0f;
    q->view_depth = 0.0f;
    return q;
}
struct QuadArgs
{
    sceGsTex0 t;
    const sceGsTex0 *tex0;
    const float *xy;
    const float *uv;
    explicit QuadArgs(const QuadRec &q)
        : t(Tex0From(q.tex0)), tex0(q.has_tex0 != 0 ? &t : nullptr),
          xy(q.has_xy != 0 ? q.xy : nullptr), uv(q.has_uv != 0 ? q.uv : nullptr)
    {
    }
};
void ExecTexturedQuad(const void *p)
{
    const QuadRec &q = Value<QuadRec>(p);
    const QuadArgs a(q);
    VitaImpl_RendererDrawTexturedQuad(a.tex0, nullptr, a.xy, a.uv, q.rgba[0], q.rgba[1],
                                      q.rgba[2], q.rgba[3]);
}
void ExecTexturedQuadClamp(const void *p)
{
    const QuadRec &q = Value<QuadRec>(p);
    const QuadArgs a(q);
    VitaImpl_RendererDrawTexturedQuadClamp(a.tex0, nullptr, a.xy, a.uv, q.clamp, q.rgba[0],
                                           q.rgba[1], q.rgba[2], q.rgba[3],
                                           (ReiPan_QuadFrame)q.frame);
}
void ExecTexturedQuadDepth(const void *p)
{
    const QuadRec &q = Value<QuadRec>(p);
    const QuadArgs a(q);
    VitaImpl_RendererDrawTexturedQuadDepth(a.tex0, nullptr, a.xy, a.uv, q.ndc_z, q.view_depth,
                                           q.rgba[0], q.rgba[1], q.rgba[2], q.rgba[3]);
}
void ExecSkyQuad(const void *p)
{
    const QuadRec &q = Value<QuadRec>(p);
    const QuadArgs a(q);
    VitaImpl_RendererDrawSkyQuad(a.tex0, a.xy, a.uv, q.rgba[0], q.rgba[1], q.rgba[2], q.rgba[3]);
}
void ExecFontQuad(const void *p)
{
    const QuadRec &q = Value<QuadRec>(p);
    const QuadArgs a(q);
    VitaImpl_RendererDrawFontQuad(a.xy, a.uv, q.rgba[0], q.rgba[1], q.rgba[2], q.rgba[3]);
}
void ExecFontQuadTex0(const void *p)
{
    const QuadRec &q = Value<QuadRec>(p);
    const QuadArgs a(q);
    VitaImpl_RendererDrawFontQuadTex0(q.bank, a.tex0, nullptr, a.xy, a.uv, q.rgba[0], q.rgba[1],
                                      q.rgba[2], q.rgba[3]);
}

struct SolidQuadRec
{
    uint32_t has_xy, has_rgba;
    float xy[8];
    unsigned char rgba[16];
};
void ExecSolidQuad(const void *p)
{
    const SolidQuadRec &s = Value<SolidQuadRec>(p);
    VitaImpl_RendererDrawSolidQuad(s.has_xy != 0 ? s.xy : nullptr,
                                   s.has_rgba != 0 ? s.rgba : nullptr);
}

struct Tris2DRec
{
    int vertex_count;
    uint32_t has_tex0;
    uint64_t tex0;
    int uv_normalised;
    uint32_t o_xy, o_uv, o_rgba;
};
void ExecSolidTriangles2D(const void *p)
{
    const Tris2DRec &t = Value<Tris2DRec>(p);
    VitaImpl_RendererDrawSolidTriangles2D(AtC<float>(p, t.o_xy), AtC<unsigned char>(p, t.o_rgba),
                                          t.vertex_count, nullptr);
}
void ExecTexturedTriangles2D(const void *p)
{
    const Tris2DRec &t = Value<Tris2DRec>(p);
    const sceGsTex0 tex0 = Tex0From(t.tex0);
    VitaImpl_RendererDrawTexturedTriangles2D(t.has_tex0 != 0 ? &tex0 : nullptr,
                                             AtC<float>(p, t.o_xy), AtC<float>(p, t.o_uv),
                                             AtC<unsigned char>(p, t.o_rgba), nullptr,
                                             t.vertex_count, t.uv_normalised, 0, 0, nullptr);
}

struct ClipRec
{
    int vertex_count;
    int depth_test;
    uint32_t has_tex0;
    uint64_t tex0;
    float ndc_z_bias;
    uint32_t gs_modulate_rgb;
    uint32_t o_pos, o_uv, o_rgba;
    uint32_t has_world;
    float world[16];
};
void ExecClipTriangles(const void *p)
{
    const ClipRec &c = Value<ClipRec>(p);
    const sceGsTex0 tex0 = Tex0From(c.tex0);
    VitaImpl_RendererDrawClipTriangles(c.has_tex0 != 0 ? &tex0 : nullptr, AtC<float>(p, c.o_pos),
                                       AtC<float>(p, c.o_uv), AtC<float>(p, c.o_rgba),
                                       c.vertex_count, c.depth_test);
}
void ExecBillboardTriangles(const void *p)
{
    const ClipRec &c = Value<ClipRec>(p);
    const sceGsTex0 tex0 = Tex0From(c.tex0);
    VitaImpl_RendererDrawBillboardTriangles(c.has_tex0 != 0 ? &tex0 : nullptr,
                                            AtC<float>(p, c.o_pos), AtC<float>(p, c.o_uv),
                                            AtC<float>(p, c.o_rgba), c.vertex_count,
                                            c.depth_test, c.ndc_z_bias, c.gs_modulate_rgb != 0);
}
void ExecMeshTriangles(const void *p)
{
    const ClipRec &c = Value<ClipRec>(p);
    const sceGsTex0 tex0 = Tex0From(c.tex0);
    VitaImpl_RendererDrawMeshTriangles(c.has_tex0 != 0 ? &tex0 : nullptr, AtC<float>(p, c.o_pos),
                                       AtC<float>(p, c.o_uv), AtC<float>(p, c.o_rgba),
                                       c.vertex_count, c.has_world != 0 ? c.world : nullptr);
}

struct CaptureRec
{
    unsigned int dst, src;
    int w, h;
    unsigned char rgba[4];
};
void ExecCaptureBlock(const void *p)
{
    const CaptureRec &c = Value<CaptureRec>(p);
    VitaImpl_RendererCaptureGsBlock(c.dst, c.src, c.w, c.h);
}
void ExecCaptureScreen(const void *p) { VitaImpl_RendererCaptureScreen(Value<CaptureRec>(p).dst); }
void ExecDrawCaptured(const void *p)
{
    const CaptureRec &c = Value<CaptureRec>(p);
    VitaImpl_RendererDrawCapturedScreen(c.dst, c.rgba[0], c.rgba[1], c.rgba[2], c.rgba[3]);
}
void ExecClearMirrorDepth(const void *) { VitaImpl_RendererClearMirrorDepth(); }

struct StreamBeginRec
{
    unsigned int token;
    int expected;
    uint32_t has_tex0;
    uint64_t tex0;
    const void *texture;
    int lights_mode;
    uint32_t o_lights;
    float world[16];
};
void ExecStreamBegin(const void *p)
{
    const StreamBeginRec &s = Value<StreamBeginRec>(p);
    const sceGsTex0 tex0 = Tex0From(s.tex0);
    const ReiPanLightState *lights = LightsAt(s.lights_mode, AtC<void>(p, s.o_lights));
    g_rft_stream_game = s.token;
    g_rft_stream_impl = VitaImpl_RendererBeginMeshStream(s.has_tex0 != 0 ? &tex0 : nullptr,
                                                         s.expected, s.world, lights, s.texture);
}

struct TriVertex
{
    uint32_t has_pos, has_nrm, has_rgb;
    float pos[3];
    float nrm[3];
    float rgb[3];
    float s, t, alpha;
};
struct StreamTriRec
{
    unsigned int token;
    TriVertex v[3];
};
void ExecStreamTri(const void *p)
{
    const StreamTriRec &r = Value<StreamTriRec>(p);
    if (r.token != g_rft_stream_game || g_rft_stream_impl == 0)
        return;
    ReiPanMeshVertexInput in[3];
    for (int i = 0; i < 3; i++)
    {
        const TriVertex &v = r.v[i];
        in[i].position = v.has_pos != 0 ? v.pos : nullptr;
        in[i].normal = v.has_nrm != 0 ? v.nrm : nullptr;
        in[i].rgb = v.has_rgb != 0 ? v.rgb : nullptr;
        in[i].s = v.s;
        in[i].t = v.t;
        in[i].alpha = v.alpha;
    }
    VitaImpl_RendererAppendMeshTriangle(g_rft_stream_impl, in);
}
void ExecStreamCommit(const void *p)
{
    if (Value<unsigned int>(p) != g_rft_stream_game)
        return;
    VitaImpl_RendererCommitMeshStream(g_rft_stream_impl);
    g_rft_stream_game = 0;
    g_rft_stream_impl = 0;
}
void ExecStreamAbort(const void *p)
{
    if (Value<unsigned int>(p) != g_rft_stream_game)
        return;
    VitaImpl_RendererAbortMeshStream(g_rft_stream_impl);
    g_rft_stream_game = 0;
    g_rft_stream_impl = 0;
}

struct ResidentRec
{
    VitaRftResident c;
    uint32_t o_rgba;
    int lights_mode;
    uint32_t o_lights;
};
void ExecResident(const void *p)
{
    const ResidentRec &r = Value<ResidentRec>(p);
    const ReiPanLightState *lights = LightsAt(r.lights_mode, AtC<void>(p, r.o_lights));
    VitaRftResidentDraw(r.c, AtC<float>(p, r.o_rgba), lights);
}
void ExecReleaseMesh(const void *p) { VitaImpl_RendererReleaseResidentMesh(Value<unsigned int>(p)); }

struct IndexedRec
{
    unsigned int vertex_count;
    unsigned int index_count;
    uint32_t has_tex0;
    uint64_t tex0;
    const void *texture;
    int lights_mode;
    uint32_t o_lights, o_indices, o_vertices;
    float world[16];
};
void ExecIndexed(const void *p)
{
    const IndexedRec &r = Value<IndexedRec>(p);
    const sceGsTex0 tex0 = Tex0From(r.tex0);
    const ReiPanLightState *lights = LightsAt(r.lights_mode, AtC<void>(p, r.o_lights));
    int handled = 0;
    void *out = VitaImpl_VitaBeginIndexedMesh(r.vertex_count, AtC<unsigned short>(p, r.o_indices),
                                              r.index_count, r.has_tex0 != 0 ? &tex0 : nullptr,
                                              r.world, lights, r.texture, &handled);
    if (out == nullptr)
        return;
    std::memcpy(out, AtC<unsigned char>(p, r.o_vertices), (size_t)r.vertex_count * sizeof(VitaV3));
    VitaImpl_VitaEndIndexedMesh(1);
}

struct UploadRec
{
    sceGsLoadImage il;
    const unsigned char *ref;    // the caller's bytes (a cached send's), or
    uint32_t o_bytes;            // a copy here
};
void ExecUpload(const void *p)
{
    const UploadRec &u = Value<UploadRec>(p);
    if (g_rft_cached_skip >= 0)
        return;
    static unsigned char nothing[16];
    sceGsLoadImage il = u.il;
    const unsigned char *bytes = u.ref != nullptr ? u.ref : AtC<unsigned char>(p, u.o_bytes);
    VitaImpl_GsUpload(&il, const_cast<unsigned char *>(bytes != nullptr ? bytes : nothing));
}

// ── texel cache: model textures sent again every frame ─────────────────────
// The game re-sends its model textures (SGD image units, TIM2 packs) every
// frame, ~1 MB, and copying them into the ring cost the game thread 3-8 ms.
// Their bytes sit in loaded model memory and do not change, so the first send
// copies them once into a buffer kept here and every later one passes that
// buffer by reference.  The buffer never changes while a record may name it:
// a stale one is freed by a record of its own, behind every use.  A remap of
// model memory empties the cache; a sampled hash of the source catches the
// rest.  The GS layer, handed the same pointer each frame, trusts it too.
// Debug bit 4096 (the GS layer's "no deferring") also turns this off.
constexpr int kTexelCacheMin = 4096;
constexpr size_t kTexelCacheBudget = 3u << 20;
constexpr uint32_t kTexelCacheIdleFrames = 120;

struct TexelKey
{
    const void *src;
    uint64_t shape;   // DBP, DBW, DPSM, DSAX, DSAY
    uint32_t size;    // RRW, RRH
    bool operator==(const TexelKey &o) const
    {
        return src == o.src && shape == o.shape && size == o.size;
    }
};
struct TexelKeyHash
{
    size_t operator()(const TexelKey &k) const
    {
        uint64_t h = (uint64_t)(uintptr_t)k.src * 0x9E3779B97F4A7C15ull;
        h ^= k.shape + 0x632BE59BD9B4E019ull + (h << 6) + (h >> 2);
        h ^= (uint64_t)k.size + (h << 6) + (h >> 2);
        return (size_t)h;
    }
};
struct TexelEntry
{
    unsigned char *buf = nullptr;
    int n = 0;
    uint32_t sample = 0;
    uint32_t used = 0;
};
std::unordered_map<TexelKey, TexelEntry, TexelKeyHash> g_texels;
size_t g_texel_bytes = 0;
uint32_t g_game_frames = 0;
bool g_stable_src = false;      // the upload in progress reads model memory
bool g_texel_forget = false;    // empty the cache before its next use

void ExecFree(const void *p)
{
    std::free(Value<void *>(p));
}

// Its bytes: a few spread over it and both ends.  Not a hash of all of
// them -- reading them all is what the cache saves.
uint32_t TexelSample(const unsigned char *p, int n)
{
    uint32_t h = 2166136261u ^ (uint32_t)n;
    const auto mix = [&](size_t at) {
        uint32_t w;
        std::memcpy(&w, p + at, sizeof(w));
        h = (h ^ w) * 16777619u;
    };
    for (int i = 0; i < 64; i += 4)
    {
        mix((size_t)i);
        mix((size_t)n - 64 + (size_t)i);
    }
    const size_t step = ((size_t)n - 4) / 33;
    for (int i = 1; i <= 32; i++)
        mix(((size_t)i * step) & ~(size_t)3);
    return h;
}

void RetireTexel(TexelEntry &e)
{
    if (e.buf != nullptr)
    {
        PutValue(ExecFree, (void *)e.buf);
        g_texel_bytes -= (size_t)e.n;
        e.buf = nullptr;
    }
}

void TexelForgetAll()
{
    for (auto &kv : g_texels)
        RetireTexel(kv.second);
    g_texels.clear();
    g_texel_bytes = 0;
    g_texel_forget = false;
}

// Once a frame: what has not been sent for a while goes.
void TexelSweep()
{
    if (g_texel_forget)
    {
        TexelForgetAll();
        return;
    }
    if ((g_game_frames & 31u) != 0)
        return;
    for (auto it = g_texels.begin(); it != g_texels.end();)
    {
        if (g_game_frames - it->second.used > kTexelCacheIdleFrames)
        {
            RetireTexel(it->second);
            it = g_texels.erase(it);
        }
        else
        {
            ++it;
        }
    }
}

struct TexelStats
{
    uint32_t hits = 0;
    uint32_t misses = 0;
    uint64_t hit_bytes = 0;
};
TexelStats g_tx;

// The cache's copy of this upload's bytes, or null to copy as before.
const unsigned char *TexelLookup(const sceGsLoadImage *il, const unsigned char *image, int n)
{
    if (g_texel_forget)
        TexelForgetAll();
    const TexelKey key{image,
                       (uint64_t)il->bitbltbuf.DBP | ((uint64_t)il->bitbltbuf.DBW << 14) |
                           ((uint64_t)il->bitbltbuf.DPSM << 20) |
                           ((uint64_t)il->trxpos.DSAX << 26) | ((uint64_t)il->trxpos.DSAY << 37),
                       (uint32_t)il->trxreg.RRW | ((uint32_t)il->trxreg.RRH << 16)};
    const uint32_t sample = TexelSample(image, n);
    auto it = g_texels.find(key);
    if (it != g_texels.end())
    {
        TexelEntry &e = it->second;
        if (e.buf != nullptr && e.n == n && e.sample == sample)
        {
            e.used = g_game_frames;
            ++g_tx.hits;
            g_tx.hit_bytes += (uint64_t)n;
            return e.buf;
        }
        RetireTexel(e);
        g_texels.erase(it);
    }
    if (g_texel_bytes + (size_t)n > kTexelCacheBudget)
        return nullptr;
    unsigned char *buf = static_cast<unsigned char *>(std::malloc((size_t)n));
    if (buf == nullptr)
        return nullptr;
    const unsigned long long t_copy = ReiPan_VitaNowNs();
    std::memcpy(buf, image, (size_t)n);
    g_st.upload_copy_ns += ReiPan_VitaNowNs() - t_copy;
    TexelEntry &e = g_texels[key];
    e.buf = buf;
    e.n = n;
    e.sample = sample;
    e.used = g_game_frames;
    g_texel_bytes += (size_t)n;
    ++g_tx.misses;
    return buf;
}

struct CachedRec
{
    int id;
    int force;
    const void *key;
};
void ExecCachedBegin(const void *p)
{
    const CachedRec &c = Value<CachedRec>(p);
    if (VitaImpl_GsCachedSendBegin(c.id, c.key, c.force) != 0)
        g_rft_cached_skip = c.id;
}
void ExecCachedEnd(const void *p)
{
    const int id = Value<CachedRec>(p).id;
    if (g_rft_cached_skip == id)
        g_rft_cached_skip = -1;
    VitaImpl_GsCachedSendEnd(id);
}
}  // namespace

void VitaRftLogStats(unsigned frames)
{
    if (!g_vita_rft_on || frames == 0)
        return;
    const double f = (double)frames;
    const RftStats s = g_st;
    g_st = RftStats{};
    SDL_Log("rft: busy %.1f ms/f | game waits: ring %.1f frame %.1f sync %.1f ms/f (%.1f syncs/f) | "
            "%.0f rec/f %.0f KB/f, uploads %.0f/f (%.0f by ref, %.0f KB/f, copy %.2f ms/f) big %u "
            "| resident %.0f/f (%.0f hinted, colours %.0f KB/f) hintmiss %u | pin %08x",
            s.busy_ns / 1e6 / f, s.wait_space_ns / 1e6 / f, s.wait_frame_ns / 1e6 / f,
            s.wait_drain_ns / 1e6 / f, s.drains / f, s.records / f, s.bytes / 1024.0 / f,
            s.uploads / f, s.uploads_ref / f, s.upload_bytes / 1024.0 / f,
            s.upload_copy_ns / 1e6 / f, s.big, s.resident / f, s.resident_hinted / f,
            s.colour_bytes / 1024.0 / f,
            (unsigned)VitaRftTakeHintMisses(), (unsigned)g_pin_rc);
    const TexelStats t = g_tx;
    g_tx = TexelStats{};
    SDL_Log("rft: texels %.0f hits/f (%.0f KB/f not copied) %.1f misses/f | cache %u entries "
            "%.2f MB",
            t.hits / f, t.hit_bytes / 1024.0 / f, t.misses / f, (unsigned)g_texels.size(),
            g_texel_bytes / 1048576.0);
}

// ── frames ─────────────────────────────────────────────────────────────────
extern "C" void ReiPan_RendererBeginFrame(void)
{
    static bool decided = false;
    if (!decided)
    {
        decided = true;
        VitaRendererEnsureInit();
        if ((g_vita_dbg & kRftOffBit) != 0)
            SDL_Log("rft: off (debug bit %u): the renderer runs on the game thread",
                    (unsigned)kRftOffBit);
        else
            RftStart();
    }
    if (!g_vita_rft_on)
        return VitaImpl_RendererBeginFrame();
    ReiPan_ProfilerBeginFrame();
    Simple(ExecBeginFrame);
    ++g_game_frames;
    TexelSweep();
}

extern "C" void ReiPan_RendererEndFrame(void)
{
    if (!g_vita_rft_on)
        return VitaImpl_RendererEndFrame();
    ReiPan_ProfilerBeginRenderer();
    Simple(ExecEndFrame);
    ++g_frames_sent;
    ++g_game_frame;
    // One frame in flight: the game builds frame N+1 while N is drawn.
    WaitFrames(1);
    ReiPan_ProfilerEndFrame();
}

extern "C" unsigned long long ReiPan_RendererGetFrameIndex(void)
{
    return g_vita_rft_on ? g_game_frame : VitaImpl_RendererGetFrameIndex();
}

// ── GS registers and state ─────────────────────────────────────────────────
extern "C" void ReiPan_RendererSetGsAlphaRegister(unsigned long long v)
{
    if (!g_vita_rft_on)
        return VitaImpl_RendererSetGsAlphaRegister(v);
    PutValue(ExecAlpha, v);
}

extern "C" void ReiPan_RendererSetGsScissorRegister(unsigned long long v)
{
    if (!g_vita_rft_on)
        return VitaImpl_RendererSetGsScissorRegister(v);
    PutValue(ExecScissor, v);
}

extern "C" void ReiPan_RendererSetGsTestRegister(unsigned long long v)
{
    if (!g_vita_rft_on)
        return VitaImpl_RendererSetGsTestRegister(v);
    PutValue(ExecTest, v);
}

extern "C" void ReiPan_RendererSetGsZbufRegister(unsigned long long v)
{
    if (!g_vita_rft_on)
        return VitaImpl_RendererSetGsZbufRegister(v);
    PutValue(ExecZbuf, v);
}

extern "C" void ReiPan_RendererSet2dAlphaTest(int enable)
{
    if (!g_vita_rft_on)
        return VitaImpl_RendererSet2dAlphaTest(enable);
    PutValue(ExecAlphaTest2d, enable);
}

extern "C" void ReiPan_RendererSetGs2dDepth(unsigned int gs_z)
{
    if (!g_vita_rft_on)
        return VitaImpl_RendererSetGs2dDepth(gs_z);
    PutValue(ExecDepth2d, gs_z);
}

extern "C" void ReiPan_RendererSetMirrorWinding(int enabled)
{
    if (!g_vita_rft_on)
        return VitaImpl_RendererSetMirrorWinding(enabled);
    PutValue(ExecMirrorWinding, enabled);
}

extern "C" void ReiPan_RendererSetFog(int enable, float f_min, float f_max, float fa, float fb,
                                      int r, int g, int b)
{
    if (!g_vita_rft_on)
        return VitaImpl_RendererSetFog(enable, f_min, f_max, fa, fb, r, g, b);
    PutValue(ExecFog, FogRec{enable, f_min, f_max, fa, fb, r, g, b});
}

extern "C" void ReiPan_RendererSetFontTexture(int bank, const sceGsTex0 *tex0)
{
    if (!g_vita_rft_on)
        return VitaImpl_RendererSetFontTexture(bank, tex0);
    PutValue(ExecFontTex, FontTexRec{bank, tex0 != nullptr ? 1u : 0u, Tex0Bits(tex0)});
}

extern "C" void ReiPan_RendererSet3DViewProjection(const float *view, const float *projection)
{
    if (view == nullptr || projection == nullptr)
        return;
    GameSetCamera(view, projection);
    if (!g_vita_rft_on)
        return VitaImpl_RendererSet3DViewProjection(view, projection);
    CameraRec *c = static_cast<CameraRec *>(RingBegin(ExecCamera, sizeof(CameraRec)));
    std::memcpy(c->view, view, sizeof(c->view));
    std::memcpy(c->proj, projection, sizeof(c->proj));
    RingEnd();
}

extern "C" void ReiPan_RendererShadowBeginCaster(void)
{
    g_caster++;
    if (!g_vita_rft_on)
        return VitaImpl_RendererShadowBeginCaster();
    Simple(ExecCasterBegin);
}

extern "C" void ReiPan_RendererShadowEndCaster(void)
{
    if (g_caster > 0)
        g_caster--;
    if (!g_vita_rft_on)
        return VitaImpl_RendererShadowEndCaster();
    Simple(ExecCasterEnd);
}

extern "C" void ReiPan_RendererShadowBeginReceiver(void)
{
    g_receiver++;
    if (!g_vita_rft_on)
        return VitaImpl_RendererShadowBeginReceiver();
    Simple(ExecReceiverBegin);
}

extern "C" void ReiPan_RendererShadowEndReceiver(void)
{
    if (g_receiver > 0)
        g_receiver--;
    if (!g_vita_rft_on)
        return VitaImpl_RendererShadowEndReceiver();
    Simple(ExecReceiverEnd);
}

extern "C" void ReiPan_RendererShadowSaveCamera(void)
{
    g_saved_valid = g_cam_valid;
    if (g_cam_valid)
    {
        std::memcpy(g_saved_view, g_view, sizeof(g_saved_view));
        std::memcpy(g_saved_proj, g_proj, sizeof(g_saved_proj));
    }
    if (!g_vita_rft_on)
        return VitaImpl_RendererShadowSaveCamera();
    Simple(ExecSaveCamera);
}

extern "C" void ReiPan_RendererShadowRestoreCamera(void)
{
    if (g_saved_valid)
        GameSetCamera(g_saved_view, g_saved_proj);
    if (!g_vita_rft_on)
        return VitaImpl_RendererShadowRestoreCamera();
    Simple(ExecRestoreCamera);
}

extern "C" void ReiPan_RendererShadowReset(void)
{
    g_caster = 0;
    g_receiver = 0;
    if (!g_vita_rft_on)
        return VitaImpl_RendererShadowReset();
    Simple(ExecShadowReset);
}

// ── 2D ─────────────────────────────────────────────────────────────────────
extern "C" void ReiPan_RendererDrawTexturedQuad(const sceGsTex0 *tex0, const sceGsTex1 *tex1,
                                                const float *xy, const float *uv,
                                                unsigned char r, unsigned char g,
                                                unsigned char b, unsigned char a)
{
    if (!g_vita_rft_on)
        return VitaImpl_RendererDrawTexturedQuad(tex0, tex1, xy, uv, r, g, b, a);
    BeginQuad(ExecTexturedQuad, tex0, xy, uv, r, g, b, a);
    RingEnd();
}

extern "C" void ReiPan_RendererDrawTexturedQuadClamp(const sceGsTex0 *tex0, const sceGsTex1 *tex1,
                                                     const float *xy, const float *uv,
                                                     uint64_t clamp, unsigned char r,
                                                     unsigned char g, unsigned char b,
                                                     unsigned char a, ReiPan_QuadFrame frame)
{
    if (!g_vita_rft_on)
        return VitaImpl_RendererDrawTexturedQuadClamp(tex0, tex1, xy, uv, clamp, r, g, b, a,
                                                      frame);
    QuadRec *q = BeginQuad(ExecTexturedQuadClamp, tex0, xy, uv, r, g, b, a);
    q->clamp = clamp;
    q->frame = (int)frame;
    RingEnd();
}

extern "C" void ReiPan_RendererDrawTexturedQuadDepth(const sceGsTex0 *tex0, const sceGsTex1 *tex1,
                                                     const float *xy, const float *uv,
                                                     float ndc_z, float view_depth,
                                                     unsigned char r, unsigned char g,
                                                     unsigned char b, unsigned char a)
{
    if (!g_vita_rft_on)
        return VitaImpl_RendererDrawTexturedQuadDepth(tex0, tex1, xy, uv, ndc_z, view_depth, r, g,
                                                      b, a);
    if (tex0 == nullptr || xy == nullptr || uv == nullptr)
        return;
    QuadRec *q = BeginQuad(ExecTexturedQuadDepth, tex0, xy, uv, r, g, b, a);
    q->ndc_z = ndc_z;
    q->view_depth = view_depth;
    RingEnd();
}

extern "C" void ReiPan_RendererDrawSkyQuad(const sceGsTex0 *tex0, const float *xy,
                                           const float *uv, unsigned char r, unsigned char g,
                                           unsigned char b, unsigned char a)
{
    if (!g_vita_rft_on)
        return VitaImpl_RendererDrawSkyQuad(tex0, xy, uv, r, g, b, a);
    BeginQuad(ExecSkyQuad, tex0, xy, uv, r, g, b, a);
    RingEnd();
}

extern "C" void ReiPan_RendererDrawFontQuad(const float *xy, const float *uv, unsigned char r,
                                            unsigned char g, unsigned char b, unsigned char a)
{
    if (!g_vita_rft_on)
        return VitaImpl_RendererDrawFontQuad(xy, uv, r, g, b, a);
    BeginQuad(ExecFontQuad, nullptr, xy, uv, r, g, b, a);
    RingEnd();
}

extern "C" void ReiPan_RendererDrawFontQuadTex0(int bank, const sceGsTex0 *tex0,
                                                const sceGsTex1 *tex1, const float *xy,
                                                const float *uv, unsigned char r,
                                                unsigned char g, unsigned char b,
                                                unsigned char a)
{
    if (!g_vita_rft_on)
        return VitaImpl_RendererDrawFontQuadTex0(bank, tex0, tex1, xy, uv, r, g, b, a);
    QuadRec *q = BeginQuad(ExecFontQuadTex0, tex0, xy, uv, r, g, b, a);
    q->bank = bank;
    RingEnd();
}

extern "C" void ReiPan_RendererDrawSolidQuad(const float *xy, const unsigned char *rgba)
{
    if (!g_vita_rft_on)
        return VitaImpl_RendererDrawSolidQuad(xy, rgba);
    SolidQuadRec *s = static_cast<SolidQuadRec *>(RingBegin(ExecSolidQuad, sizeof(SolidQuadRec)));
    s->has_xy = xy != nullptr;
    s->has_rgba = rgba != nullptr;
    if (xy != nullptr)
        std::memcpy(s->xy, xy, sizeof(s->xy));
    if (rgba != nullptr)
        std::memcpy(s->rgba, rgba, sizeof(s->rgba));
    RingEnd();
}

extern "C" void ReiPan_RendererDrawSolidTriangles2D(const float *xy, const unsigned char *rgba,
                                                    int vertex_count, const unsigned int *gs_z);

/* A 2D line as a thin quad (two solid triangles) -- the button prompts draw
 * their circle / cross / triangle / square with these.  xy: x0 y0 x1 y1 in
 * screen pixels; rgba: one colour per endpoint. */
extern "C" void ReiPan_RendererDrawLine2D(const float *xy, const unsigned char *rgba, float width)
{
    if (xy == nullptr || rgba == nullptr)
        return;
    const float dx = xy[2] - xy[0];
    const float dy = xy[3] - xy[1];
    const float len = std::sqrt(dx * dx + dy * dy);
    if (len < 1e-4f)
        return;
    const float half = (width > 0.0f ? width : 1.0f) * 0.5f;
    const float nx = -dy / len * half;
    const float ny = dx / len * half;
    const float q[8] = {xy[0] + nx, xy[1] + ny, xy[0] - nx, xy[1] - ny,
                        xy[2] - nx, xy[3] - ny, xy[2] + nx, xy[3] + ny};
    static const int kCorner[6] = {0, 1, 2, 0, 2, 3};
    float tri_xy[12];
    unsigned char tri_rgba[24];
    for (int i = 0; i < 6; i++)
    {
        const int c = kCorner[i];
        tri_xy[i * 2] = q[c * 2];
        tri_xy[i * 2 + 1] = q[c * 2 + 1];
        const unsigned char *col = rgba + (c < 2 ? 0 : 4);
        std::memcpy(tri_rgba + i * 4, col, 4);
    }
    ReiPan_RendererDrawSolidTriangles2D(tri_xy, tri_rgba, 6, nullptr);
}

extern "C" void ReiPan_RendererDrawSolidTriangles2D(const float *xy, const unsigned char *rgba,
                                                    int vertex_count, const unsigned int *gs_z)
{
    if (!g_vita_rft_on)
        return VitaImpl_RendererDrawSolidTriangles2D(xy, rgba, vertex_count, gs_z);
    if (xy == nullptr || rgba == nullptr || vertex_count < 3)
        return;
    const size_t n = (size_t)vertex_count;
    Layout L(sizeof(Tris2DRec));
    const uint32_t o_xy = L.Add(n * 2 * sizeof(float));
    const uint32_t o_rgba = L.Add(n * 4);
    if (L.n > kBigPayload)
    {
        Drain();
        ++g_st.big;
        return VitaImpl_RendererDrawSolidTriangles2D(xy, rgba, vertex_count, gs_z);
    }
    void *p = RingBegin(ExecSolidTriangles2D, L.n);
    Tris2DRec *t = static_cast<Tris2DRec *>(p);
    t->vertex_count = vertex_count;
    t->has_tex0 = 0;
    t->tex0 = 0;
    t->uv_normalised = 0;
    t->o_xy = o_xy;
    t->o_uv = 0;
    t->o_rgba = o_rgba;
    CopyTo(p, o_xy, xy, n * 2 * sizeof(float));
    CopyTo(p, o_rgba, rgba, n * 4);
    RingEnd();
}

extern "C" void ReiPan_RendererDrawTexturedTriangles2D(const sceGsTex0 *tex0, const float *xy,
                                                       const float *uv, const unsigned char *rgba,
                                                       const float *ndc_z, int vertex_count,
                                                       int uv_normalised, int projected,
                                                       int depth_test, const float *view_depth)
{
    if (!g_vita_rft_on)
        return VitaImpl_RendererDrawTexturedTriangles2D(tex0, xy, uv, rgba, ndc_z, vertex_count,
                                                        uv_normalised, projected, depth_test,
                                                        view_depth);
    if (xy == nullptr || uv == nullptr || rgba == nullptr || vertex_count < 3)
        return;
    const size_t n = (size_t)vertex_count;
    Layout L(sizeof(Tris2DRec));
    const uint32_t o_xy = L.Add(n * 2 * sizeof(float));
    const uint32_t o_uv = L.Add(n * 2 * sizeof(float));
    const uint32_t o_rgba = L.Add(n * 4);
    if (L.n > kBigPayload)
    {
        Drain();
        ++g_st.big;
        return VitaImpl_RendererDrawTexturedTriangles2D(tex0, xy, uv, rgba, ndc_z, vertex_count,
                                                        uv_normalised, projected, depth_test,
                                                        view_depth);
    }
    void *p = RingBegin(ExecTexturedTriangles2D, L.n);
    Tris2DRec *t = static_cast<Tris2DRec *>(p);
    t->vertex_count = vertex_count;
    t->has_tex0 = tex0 != nullptr;
    t->tex0 = Tex0Bits(tex0);
    t->uv_normalised = uv_normalised;
    t->o_xy = o_xy;
    t->o_uv = o_uv;
    t->o_rgba = o_rgba;
    CopyTo(p, o_xy, xy, n * 2 * sizeof(float));
    CopyTo(p, o_uv, uv, n * 2 * sizeof(float));
    CopyTo(p, o_rgba, rgba, n * 4);
    RingEnd();
}

// ── 3D triangle lists ──────────────────────────────────────────────────────
namespace
{
// A clip-space, billboard or mesh triangle list: `pos_floats` per vertex.
bool QueueTriangles(RftFn fn, const sceGsTex0 *tex0, const float *positions, int pos_floats,
                    const float *uv, const float *rgba, int vertex_count, int depth_test,
                    float ndc_z_bias, bool gs_modulate_rgb, const float *world)
{
    const size_t n = (size_t)vertex_count;
    Layout L(sizeof(ClipRec));
    const uint32_t o_pos = L.Add(n * (size_t)pos_floats * sizeof(float));
    const uint32_t o_uv = uv != nullptr ? L.Add(n * 2 * sizeof(float)) : 0;
    const uint32_t o_rgba = rgba != nullptr ? L.Add(n * 4 * sizeof(float)) : 0;
    if (L.n > kBigPayload)
        return false;
    void *p = RingBegin(fn, L.n);
    ClipRec *c = static_cast<ClipRec *>(p);
    c->vertex_count = vertex_count;
    c->depth_test = depth_test;
    c->has_tex0 = tex0 != nullptr;
    c->tex0 = Tex0Bits(tex0);
    c->ndc_z_bias = ndc_z_bias;
    c->gs_modulate_rgb = gs_modulate_rgb ? 1u : 0u;
    c->o_pos = o_pos;
    c->o_uv = o_uv;
    c->o_rgba = o_rgba;
    c->has_world = world != nullptr;
    if (world != nullptr)
        std::memcpy(c->world, world, sizeof(c->world));
    CopyTo(p, o_pos, positions, n * (size_t)pos_floats * sizeof(float));
    CopyTo(p, o_uv, uv, n * 2 * sizeof(float));
    CopyTo(p, o_rgba, rgba, n * 4 * sizeof(float));
    RingEnd();
    return true;
}
}  // namespace

extern "C" void ReiPan_RendererDrawClipTriangles(const sceGsTex0 *tex0, const float *positions,
                                                 const float *uv, const float *rgba,
                                                 int vertex_count, int depth_test)
{
    if (!g_vita_rft_on)
        return VitaImpl_RendererDrawClipTriangles(tex0, positions, uv, rgba, vertex_count,
                                                  depth_test);
    if (positions == nullptr || vertex_count <= 0 || (vertex_count % 3) != 0)
        return;
    if (!QueueTriangles(ExecClipTriangles, tex0, positions, 4, uv, rgba, vertex_count, depth_test,
                        0.0f, false, nullptr))
    {
        Drain();
        ++g_st.big;
        VitaImpl_RendererDrawClipTriangles(tex0, positions, uv, rgba, vertex_count, depth_test);
    }
}

extern "C" void ReiPan_RendererDrawBillboardTriangles(const sceGsTex0 *tex0, const float *positions,
                                                      const float *uv, const float *rgba,
                                                      int vertex_count, int depth_test,
                                                      float ndc_z_bias, bool gs_modulate_rgb)
{
    if (!g_vita_rft_on)
        return VitaImpl_RendererDrawBillboardTriangles(tex0, positions, uv, rgba, vertex_count,
                                                       depth_test, ndc_z_bias, gs_modulate_rgb);
    if (positions == nullptr || vertex_count <= 0 || (vertex_count % 3) != 0)
        return;
    if (!QueueTriangles(ExecBillboardTriangles, tex0, positions, 4, uv, rgba, vertex_count,
                        depth_test, ndc_z_bias, gs_modulate_rgb, nullptr))
    {
        Drain();
        ++g_st.big;
        VitaImpl_RendererDrawBillboardTriangles(tex0, positions, uv, rgba, vertex_count,
                                                depth_test, ndc_z_bias, gs_modulate_rgb);
    }
}

extern "C" void ReiPan_RendererDrawMeshTriangles(const sceGsTex0 *tex0, const float *positions,
                                                 const float *uv, const float *rgba,
                                                 int vertex_count, const float *local_world)
{
    if (!g_vita_rft_on)
        return VitaImpl_RendererDrawMeshTriangles(tex0, positions, uv, rgba, vertex_count,
                                                  local_world);
    if (positions == nullptr || vertex_count <= 0 || (vertex_count % 3) != 0)
        return;
    if (!QueueTriangles(ExecMeshTriangles, tex0, positions, 3, uv, rgba, vertex_count, 0, 0.0f,
                        false, local_world))
    {
        Drain();
        ++g_st.big;
        VitaImpl_RendererDrawMeshTriangles(tex0, positions, uv, rgba, vertex_count, local_world);
    }
}

// ── screen captures ────────────────────────────────────────────────────────
extern "C" void ReiPan_RendererCaptureGsBlock(unsigned int dst_addr, unsigned int src_addr,
                                              int logical_w, int logical_h)
{
    if (!g_vita_rft_on)
        return VitaImpl_RendererCaptureGsBlock(dst_addr, src_addr, logical_w, logical_h);
    PutValue(ExecCaptureBlock, CaptureRec{dst_addr, src_addr, logical_w, logical_h, {0, 0, 0, 0}});
}

extern "C" void ReiPan_RendererCaptureScreen(unsigned int addr)
{
    if (!g_vita_rft_on)
        return VitaImpl_RendererCaptureScreen(addr);
    PutValue(ExecCaptureScreen, CaptureRec{addr, 0, 0, 0, {0, 0, 0, 0}});
}

extern "C" void ReiPan_RendererDrawCapturedScreen(unsigned int addr, unsigned char r,
                                                  unsigned char g, unsigned char b,
                                                  unsigned char a)
{
    if (!g_vita_rft_on)
        return VitaImpl_RendererDrawCapturedScreen(addr, r, g, b, a);
    PutValue(ExecDrawCaptured, CaptureRec{addr, 0, 0, 0, {r, g, b, a}});
}

extern "C" void ReiPan_RendererClearMirrorDepth(void)
{
    if (!g_vita_rft_on)
        return VitaImpl_RendererClearMirrorDepth();
    Simple(ExecClearMirrorDepth);
}

// ── mesh streams ───────────────────────────────────────────────────────────
extern "C" unsigned int ReiPan_RendererBeginMeshStream(const sceGsTex0 *tex0,
                                                       int expected_vertex_count,
                                                       const float *local_world,
                                                       const ReiPanLightState *fragment_lights,
                                                       const void *texture)
{
    if (!g_vita_rft_on)
        return VitaImpl_RendererBeginMeshStream(tex0, expected_vertex_count, local_world,
                                                fragment_lights, texture);
    // ReiPan_RendererBeginMeshStream()'s refusals, decided here.
    if (Shadowed() || expected_vertex_count <= 0 || (expected_vertex_count % 3) != 0 ||
        local_world == nullptr || !g_cam_valid || g_stream_open != 0)
        return 0;
    float mvp[16];
    Mul(mvp, local_world, g_vp);
    if (!Finite16(mvp))
        return 0;
    unsigned int token;
    do
    {
        token = g_stream_next++;
    } while (token == 0);
    const int lights_mode = LightsMode(fragment_lights);
    Layout L(sizeof(StreamBeginRec));
    const uint32_t o_lights = L.Add(LightsBytes(lights_mode));
    void *p = RingBegin(ExecStreamBegin, L.n);
    StreamBeginRec *s = static_cast<StreamBeginRec *>(p);
    s->token = token;
    s->expected = expected_vertex_count;
    s->has_tex0 = tex0 != nullptr;
    s->tex0 = Tex0Bits(tex0);
    s->texture = texture;
    s->lights_mode = lights_mode;
    s->o_lights = o_lights;
    std::memcpy(s->world, local_world, sizeof(s->world));
    CopyTo(p, o_lights, fragment_lights, LightsBytes(lights_mode));
    RingEnd();
    LightsSent(lights_mode, fragment_lights);
    g_stream_open = token;
    return token;
}

extern "C" void ReiPan_RendererAppendMeshTriangle(unsigned int stream,
                                                  const ReiPanMeshVertexInput vertices[3])
{
    if (!g_vita_rft_on)
        return VitaImpl_RendererAppendMeshTriangle(stream, vertices);
    if (stream == 0 || stream != g_stream_open || vertices == nullptr)
        return;
    StreamTriRec *r = static_cast<StreamTriRec *>(RingBegin(ExecStreamTri, sizeof(StreamTriRec)));
    r->token = stream;
    for (int i = 0; i < 3; i++)
    {
        const ReiPanMeshVertexInput &in = vertices[i];
        TriVertex &v = r->v[i];
        v.has_pos = in.position != nullptr;
        v.has_nrm = in.normal != nullptr;
        v.has_rgb = in.rgb != nullptr;
        if (in.position != nullptr)
            std::memcpy(v.pos, in.position, sizeof(v.pos));
        if (in.normal != nullptr)
            std::memcpy(v.nrm, in.normal, sizeof(v.nrm));
        if (in.rgb != nullptr)
            std::memcpy(v.rgb, in.rgb, sizeof(v.rgb));
        v.s = in.s;
        v.t = in.t;
        v.alpha = in.alpha;
    }
    RingEnd();
}

extern "C" void ReiPan_RendererCommitMeshStream(unsigned int stream)
{
    if (!g_vita_rft_on)
        return VitaImpl_RendererCommitMeshStream(stream);
    if (stream == 0 || stream != g_stream_open)
        return;
    g_stream_open = 0;
    PutValue(ExecStreamCommit, stream);
}

extern "C" void ReiPan_RendererAbortMeshStream(unsigned int stream)
{
    if (!g_vita_rft_on)
        return VitaImpl_RendererAbortMeshStream(stream);
    if (stream == 0 || stream != g_stream_open)
        return;
    g_stream_open = 0;
    PutValue(ExecStreamAbort, stream);
}

// ── resident meshes ────────────────────────────────────────────────────────
extern "C" void ReiPan_VitaColourHint(const void *key, unsigned long long version)
{
    if (!g_vita_rft_on)
        return VitaImpl_VitaColourHint(key, version);
    g_hint_key = key;
    g_hint_version = version;
}

extern "C" unsigned int ReiPan_RendererCreateResidentMesh(const ReiPanResidentVertex *vertices,
                                                          unsigned int vertex_count,
                                                          const unsigned int *indices,
                                                          unsigned int index_count)
{
    Drain();
    const unsigned int handle =
        VitaImpl_RendererCreateResidentMesh(vertices, vertex_count, indices, index_count);
    if (handle != 0)
    {
        MirrorMesh &m = g_meshes[handle];
        m.vertex_count = vertex_count;
        m.indices.assign(indices, indices + index_count);
        m.ranges.clear();
    }
    return handle;
}

extern "C" void ReiPan_RendererReleaseResidentMesh(unsigned int mesh)
{
    g_meshes.erase(mesh);
    if (!g_vita_rft_on)
        return VitaImpl_RendererReleaseResidentMesh(mesh);
    PutValue(ExecReleaseMesh, mesh);
}

extern "C" int ReiPan_RendererDrawResidentMesh(unsigned int mesh, unsigned int first_vertex,
                                               unsigned int vertex_count,
                                               unsigned int first_index,
                                               unsigned int index_count, const float *rgba,
                                               const sceGsTex0 *tex0, const float *local_world,
                                               const ReiPanLightState *fragment_lights,
                                               const void *texture)
{
    if (!g_vita_rft_on)
        return VitaImpl_RendererDrawResidentMesh(mesh, first_vertex, vertex_count, first_index,
                                                 index_count, rgba, tex0, local_world,
                                                 fragment_lights, texture);
    // ReiPan_RendererDrawResidentMesh()'s checks, in its order, on the copies.
    const void *const hint_key = (g_vita_dbg & 1073741824u) == 0 ? g_hint_key : nullptr;
    const unsigned long long hint_version = g_hint_version;
    g_hint_key = nullptr;
    if (!ReiPan_RendererGetResidentMeshes() || rgba == nullptr || local_world == nullptr)
        return 0;
    if ((g_vita_dbg & 4u) != 0)
        return 1;
    auto it = g_meshes.find(mesh);
    if (it == g_meshes.end())
        return 0;
    MirrorMesh &m = it->second;
    if (vertex_count == 0 || vertex_count > 65535 || first_vertex + vertex_count > m.vertex_count ||
        first_index + index_count > m.indices.size() || (index_count % 3) != 0)
        return 0;
    if (Shadowed() || index_count == 0)
        return 1;
    if (!g_cam_valid)
        return 0;
    MirrorRange &range = m.ranges[((uint64_t)first_index << 32) | first_vertex];
    if (!range.checked || range.index_count != index_count || range.vertex_count != vertex_count)
    {
        // A new span (or a different one from the same start): its indices
        // must stay inside it, and the frontend thread holds no colours for it.
        range.checked = true;
        range.index_count = index_count;
        range.vertex_count = vertex_count;
        range.has_colours = false;
        range.hint_key = nullptr;
        range.hint_version = 0;
        range.valid = true;
        const unsigned int *src = m.indices.data() + first_index;
        for (unsigned int i = 0; i < index_count; i++)
        {
            if (src[i] - first_vertex >= vertex_count)
            {
                range.valid = false;
                break;
            }
        }
    }
    if (!range.valid)
        return 0;
    float mvp[16];
    Mul(mvp, local_world, g_vp);
    if (!Finite16(mvp))
        return 0;

    const bool hinted = hint_key != nullptr && range.has_colours && range.hint_key == hint_key &&
                        range.hint_version == hint_version;
    const size_t colour_bytes = hinted ? 0 : (size_t)vertex_count * 4 * sizeof(float);
    const int lights_mode = LightsMode(fragment_lights);
    Layout L(sizeof(ResidentRec));
    const uint32_t o_rgba = L.Add(colour_bytes);
    const uint32_t o_lights = L.Add(LightsBytes(lights_mode));
    void *p = RingBegin(ExecResident, L.n);
    ResidentRec *r = static_cast<ResidentRec *>(p);
    VitaRftResident &c = r->c;
    std::memcpy(c.mvp, mvp, sizeof(c.mvp));
    c.mesh = mesh;
    c.first_vertex = first_vertex;
    c.vertex_count = vertex_count;
    c.first_index = first_index;
    c.index_count = index_count;
    c.has_tex0 = tex0 != nullptr;
    c.tex0 = Tex0Bits(tex0);
    c.texture = texture;
    c.hint_key = hint_key;
    c.hint_version = hint_version;
    std::memcpy(c.world, local_world, sizeof(c.world));
    r->o_rgba = o_rgba;
    r->lights_mode = lights_mode;
    r->o_lights = o_lights;
    CopyTo(p, o_rgba, rgba, colour_bytes);
    ++g_st.resident;
    g_st.resident_hinted += hinted ? 1u : 0u;
    g_st.colour_bytes += colour_bytes;
    CopyTo(p, o_lights, fragment_lights, LightsBytes(lights_mode));
    RingEnd();
    LightsSent(lights_mode, fragment_lights);
    range.has_colours = true;
    range.hint_key = hint_key;
    range.hint_version = hint_version;
    return 1;
}

// ── indexed meshes (runtime units) ─────────────────────────────────────────
extern "C" void *ReiPan_VitaBeginIndexedMesh(unsigned int vertex_count,
                                             const unsigned short *indices,
                                             unsigned int index_count, const sceGsTex0 *tex0,
                                             const float *local_world,
                                             const ReiPanLightState *fragment_lights,
                                             const void *texture, int *handled)
{
    if (!g_vita_rft_on)
        return VitaImpl_VitaBeginIndexedMesh(vertex_count, indices, index_count, tex0,
                                             local_world, fragment_lights, texture, handled);
    *handled = 0;
    if ((g_vita_dbg & 65536u) != 0 || indices == nullptr || local_world == nullptr ||
        vertex_count == 0 || vertex_count > 65535 || index_count < 3 || (index_count % 3) != 0 ||
        g_idx_state != 0)
        return nullptr;
    if (Shadowed())
    {
        *handled = 1;
        return nullptr;
    }
    if (!g_cam_valid)
        return nullptr;
    if ((g_vita_dbg & 8u) != 0)
    {
        *handled = 1;
        return nullptr;
    }
    float mvp[16];
    Mul(mvp, local_world, g_vp);
    if (!Finite16(mvp))
        return nullptr;
    const size_t vbytes = (size_t)vertex_count * sizeof(VitaV3);
    const size_t ibytes = (size_t)index_count * sizeof(unsigned short);
    const int lights_mode = LightsMode(fragment_lights);
    Layout L(sizeof(IndexedRec));
    const uint32_t o_lights = L.Add(LightsBytes(lights_mode));
    const uint32_t o_indices = L.Add(ibytes);
    const uint32_t o_vertices = L.Add(vbytes);
    if (L.n > kBigPayload)
    {
        Drain();
        ++g_st.big;
        void *out = VitaImpl_VitaBeginIndexedMesh(vertex_count, indices, index_count, tex0,
                                                  local_world, fragment_lights, texture, handled);
        if (out != nullptr)
            g_idx_state = 2;
        return out;
    }
    void *p = RingBegin(ExecIndexed, L.n);
    IndexedRec *r = static_cast<IndexedRec *>(p);
    r->vertex_count = vertex_count;
    r->index_count = index_count;
    r->has_tex0 = tex0 != nullptr;
    r->tex0 = Tex0Bits(tex0);
    r->texture = texture;
    r->lights_mode = lights_mode;
    r->o_lights = o_lights;
    r->o_indices = o_indices;
    r->o_vertices = o_vertices;
    std::memcpy(r->world, local_world, sizeof(r->world));
    CopyTo(p, o_lights, fragment_lights, LightsBytes(lights_mode));
    CopyTo(p, o_indices, indices, ibytes);
    g_idx_state = 1;
    g_idx_base = p;
    g_idx_lights_mode = lights_mode;
    g_idx_lights_off = o_lights;
    *handled = 1;
    return At<unsigned char>(p, o_vertices);
}

extern "C" void ReiPan_VitaEndIndexedMesh(int commit)
{
    if (!g_vita_rft_on)
        return VitaImpl_VitaEndIndexedMesh(commit);
    const int state = g_idx_state;
    if (state == 0)
        return;
    g_idx_state = 0;
    if (state == 2)
        return VitaImpl_VitaEndIndexedMesh(commit);
    if (commit == 0)
    {
        RingCancel();
        return;
    }
    LightsSent(g_idx_lights_mode, AtC<ReiPanLightState>(g_idx_base, g_idx_lights_off));
    RingEnd();
}

extern "C" int ReiPan_VitaDrawIndexedMesh(const ReiPanResidentVertex *vertices,
                                          unsigned int vertex_count,
                                          const unsigned short *indices,
                                          unsigned int index_count, const float *rgba,
                                          const sceGsTex0 *tex0, const float *local_world,
                                          const ReiPanLightState *fragment_lights,
                                          const void *texture)
{
    if (!g_vita_rft_on)
        return VitaImpl_VitaDrawIndexedMesh(vertices, vertex_count, indices, index_count, rgba,
                                            tex0, local_world, fragment_lights, texture);
    if (vertices == nullptr || rgba == nullptr)
        return 0;
    int handled = 0;
    auto *out = static_cast<VitaV3 *>(ReiPan_VitaBeginIndexedMesh(
        vertex_count, indices, index_count, tex0, local_world, fragment_lights, texture,
        &handled));
    if (out == nullptr)
        return handled;
    for (unsigned int i = 0; i < vertex_count; i++)
    {
        const ReiPanResidentVertex &in = vertices[i];
        VitaV3 &v = out[i];
        std::memcpy(v.pos, in.position, sizeof(v.pos));
        v.uv[0] = in.uv[0];
        v.uv[1] = in.uv[1];
        std::memcpy(v.col, rgba + (size_t)i * 4, sizeof(v.col));
        v.nrm[0] = in.normal[0];
        v.nrm[1] = in.normal[1];
        v.nrm[2] = in.normal[2];
    }
    ReiPan_VitaEndIndexedMesh(1);
    return 1;
}

// ── calls that read the renderer: run here on an empty ring ────────────────
extern "C" const void *ReiPan_RendererResolveTexture(const sceGsTex0 *tex0)
{
    Drain();
    return VitaImpl_RendererResolveTexture(tex0);
}

extern "C" int ReiPan_RendererReadbackScreen(unsigned char *dst, int dst_pitch, int src_x,
                                             int src_y, int src_w, int src_h, int dst_w,
                                             int dst_h)
{
    Drain();
    return VitaImpl_RendererReadbackScreen(dst, dst_pitch, src_x, src_y, src_w, src_h, dst_w,
                                           dst_h);
}

// ── GS memory ──────────────────────────────────────────────────────────────
extern "C" void ReiPan_GsSetUploadObserver(void (*observer)(const sceGsLoadImage *image,
                                                            void *user),
                                           void *user)
{
    g_observer = observer;
    g_observer_user = user;
    if (!g_vita_rft_on)
        VitaImpl_GsSetUploadObserver(observer, user);
}

extern "C" void ReiPan_GsSetUploadSuppressed(int suppressed)
{
    g_suppressed = suppressed != 0;
    if (!g_vita_rft_on)
        VitaImpl_GsSetUploadSuppressed(suppressed);
}

extern "C" void ReiPan_GsUpload(sceGsLoadImage *image_load, unsigned char *image)
{
    if (!g_vita_rft_on)
        return VitaImpl_GsUpload(image_load, image);
    if (image_load == nullptr || image == nullptr || g_suppressed)
        return;
    if (g_observer != nullptr)
        g_observer(image_load, g_observer_user);
    const int n = UploadBytes((int)image_load->bitbltbuf.DPSM, (int)image_load->trxreg.RRW,
                              (int)image_load->trxreg.RRH);
    // A cached send's bytes are the font pack where it lies: not copied.  A
    // model texture's are the texel cache's copy.
    const unsigned char *ref = g_cached >= 0 ? image : nullptr;
    if (ref == nullptr && g_stable_src && n >= kTexelCacheMin && (g_vita_dbg & 4096u) == 0)
        ref = TexelLookup(image_load, image, n);
    const bool by_ref = ref != nullptr;
    const size_t copy = by_ref || n <= 0 ? 0 : (size_t)n;
    Layout L(sizeof(UploadRec));
    const uint32_t o_bytes = L.Add(copy);
    if (L.n > kBigPayload)
    {
        Drain();
        ++g_st.big;
        return VitaImpl_GsUpload(image_load, image);
    }
    void *p = RingBegin(ExecUpload, L.n);
    UploadRec *u = static_cast<UploadRec *>(p);
    u->il = *image_load;
    u->ref = ref;
    u->o_bytes = o_bytes;
    const unsigned long long t_copy = ReiPan_VitaNowNs();
    CopyTo(p, o_bytes, image, copy);
    g_st.upload_copy_ns += ReiPan_VitaNowNs() - t_copy;
    RingEnd();
    ++g_st.uploads;
    if (by_ref)
        ++g_st.uploads_ref;
    g_st.upload_bytes += copy;
}

// The upload about to be made reads loaded model memory (an SGD image unit,
// a TIM2 pack): its bytes may go through the texel cache.
extern "C" void ReiPan_VitaStableUpload(int on)
{
    g_stable_src = on != 0;
}

// Model memory is about to hold something else: drop every cached texel.
extern "C" void ReiPan_VitaTexelCacheForget(void)
{
    g_texel_forget = true;
}
extern "C" void ReiPan_GsStore(sceGsStoreImage *sp, unsigned char *out)
{
    Drain();
    VitaImpl_GsStore(sp, out);
}

extern "C" int ReiPan_GsCachedSendBegin(int id, const void *key, int force)
{
    if (!g_vita_rft_on)
        return VitaImpl_GsCachedSendBegin(id, key, force);
    if (id < 0 || id >= 4)
        return 0;
    PutValue(ExecCachedBegin, CachedRec{id, force, key});
    g_cached = id;
    return 0;
}

extern "C" void ReiPan_GsCachedSendEnd(int id)
{
    if (!g_vita_rft_on)
        return VitaImpl_GsCachedSendEnd(id);
    if (id < 0 || id >= 4)
        return;
    if (g_cached == id)
        g_cached = -1;
    PutValue(ExecCachedEnd, CachedRec{id, 0, nullptr});
}

// The GS layer counts only the uploads it cannot defer, which are rare; the
// game thread cannot tell which those are, so it counts none.
extern "C" uint64_t ReiPan_GsGetUploadCountLive(void)
{
    if (!g_vita_rft_on)
        return VitaImpl_GsGetUploadCountLive();
    return 0;
}

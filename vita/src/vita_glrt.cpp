// The render thread (see vita_glrt.h).
//
// The game thread records the renderer's GL calls into a command list; at
// vglSwapBuffers the list is handed to a thread on another core, which makes
// the real calls while the game builds the next frame.  At most one list is
// in flight: the swap first waits for the one before it.
//
// What GL reads from client memory is copied into the list when the call is
// recorded: texture and buffer data at the call, client vertex arrays and
// indices at the draw (the pointer calls themselves are held until then, as
// GL itself reads the arrays only when drawing).  Calls that return something
// wait for the render thread to run everything queued, then run here; texture
// and buffer names come from pools refilled the same way.
//
// vitaGL is never called from two threads at once: the game thread calls it
// only while the render thread is idle (before it starts, or after a sync).

#define VITA_GLRT_IMPL
#include "vita_glrt.h"

#include <SDL3/SDL_log.h>
#include <SDL3/SDL_mutex.h>
#include <SDL3/SDL_properties.h>
#include <SDL3/SDL_thread.h>
#include <SDL3/SDL_timer.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <type_traits>
#include <vector>

#include "vita_renderer_internal.h"

extern "C" int VitaPinCurrentThread(int core);

static_assert(sizeof(void *) == 4, "the command list stores pointers in 32 bits");

namespace
{
enum Op : uint32_t
{
    OP_ENABLE = 1,
    OP_DISABLE,
    OP_TEXPARAMI,
    OP_ENABLE_VAA,
    OP_DISABLE_VAA,
    OP_VAP_VBO,      // index size type norm stride offset
    OP_VAP_CLIENT,   // index size type norm stride delta (from the current blob)
    OP_LEGACY_VBO,   // which size type stride offset
    OP_LEGACY_CLIENT,// which size type stride delta
    OP_BLOB,         // bytes, then the data: the current blob
    OP_BINDTEX,
    OP_BINDBUF,
    OP_BLENDFUNC,
    OP_BLENDEQ,
    OP_TEXENVI,
    OP_BINDFB,
    OP_VIEWPORT,
    OP_TEXIMAGE,     // target level ifmt w h border fmt type has_data (+ blob before)
    OP_TEXSUBIMAGE,  // target level x y w h fmt type (+ blob before)
    OP_DELTEX,       // n (+ blob of names before)
    OP_ENABLE_CS,
    OP_DISABLE_CS,
    OP_MATRIXMODE,
    OP_LOADIDENTITY,
    OP_DELBUF,
    OP_DRAWARRAYS,
    OP_DRAWELEMENTS_CLIENT, // mode count type (indices: the current blob)
    OP_DRAWELEMENTS_IBO,    // mode count type offset
    OP_DEPTHMASK,
    OP_BUFFERDATA,   // target size usage has_data (+ blob before)
    OP_USEPROGRAM,
    OP_UNIFORM4FV,   // location count (+ blob before)
    OP_UNIFORM1I,
    OP_SCISSOR,
    OP_ORTHO,
    OP_FINISH,
    OP_CLEARCOLOR,
    OP_CLEAR,
    OP_FRONTFACE,
    OP_DEPTHFUNC,
    OP_CULLFACE,
    OP_COLORMASK,
    OP_COLOR4F,
    OP_CLEARDEPTH,
    OP_ALPHAFUNC,
    OP_ACTIVETEX,
    OP_DELFB,
    OP_FBTEX2D,
    OP_DELRB,
    OP_BINDRB,
    OP_RBSTORAGE,
    OP_FBRB,
    OP_SWAP,
    OP_CALL,         // fn flags|words (+ payload): VitaRtCallBegin
};

// ── the command lists ──────────────────────────────────────────────────────
struct CmdList
{
    uint32_t *w = nullptr;
    size_t n = 0;    // words used
    size_t cap = 0;  // words
};

constexpr size_t kInitialWords = 512 * 1024;      // 2 MB
constexpr size_t kSubmitWords = 2 * 1024 * 1024;  // 8 MB: hand over early
constexpr size_t kShrinkWords = 6 * 1024 * 1024;  // 24 MB: give back after a load

CmdList g_lists[2];
int g_rec = 0;        // the list being recorded
int g_post = 0;       // the list the render thread runs
bool g_active = false;
bool g_inflight = false;
bool g_inline = false;   // vita_rt.txt 1: record, but replay on this thread
uint32_t g_direct = 0;  // vita_rt.txt bits 4..: call groups run directly (bisecting)
volatile bool g_quit = false;
SDL_Semaphore *g_work = nullptr;
SDL_Semaphore *g_done = nullptr;
SDL_Thread *g_thread = nullptr;
int g_rt_core = 1;
int g_rt_pin_rc = 0;
int g_main_pin_rc = 0;

struct RtStats
{
    uint64_t busy_ns = 0;    // render thread replaying
    uint64_t swap_ns = 0;    // of which vglSwapBuffers
    uint64_t wait_ns = 0;    // game thread waiting for the render thread
    uint64_t bytes = 0;      // recorded
    uint32_t syncs = 0;
    uint32_t refills = 0;
    uint32_t early = 0;      // lists handed over before the swap (size)
    uint32_t fallback = 0;   // client arrays with an IBO: drawn here after a sync
    uint32_t oom = 0;
    uint32_t draws = 0;
    uint32_t legvbo = 0;
    uint32_t calls = 0;      // VitaRtCallBegin draws
};
RtStats g_st;

inline uint64_t NowNs()
{
    return SDL_GetTicksNS();
}

void Grow(CmdList &l, size_t words)
{
    size_t cap = l.cap != 0 ? l.cap * 2 : kInitialWords;
    while (cap < l.n + words)
        cap *= 2;
    uint32_t *w = static_cast<uint32_t *>(std::realloc(l.w, cap * 4));
    if (w == nullptr)
    {
        SDL_Log("rt: command list of %u KB not allocated", (unsigned)(cap * 4 / 1024));
        abort();
    }
    l.w = w;
    l.cap = cap;
}

inline uint32_t *Reserve(size_t words)
{
    CmdList &l = g_lists[g_rec];
    if (l.n + words > l.cap)
        Grow(l, words);
    uint32_t *p = l.w + l.n;
    l.n += words;
    return p;
}

template <typename T> inline uint32_t W(T v)
{
    if constexpr (std::is_pointer_v<T>)
    {
        return (uint32_t)(uintptr_t)v;
    }
    else if constexpr (std::is_floating_point_v<T>)
    {
        const float f = (float)v;
        uint32_t u;
        std::memcpy(&u, &f, 4);
        return u;
    }
    else
    {
        return (uint32_t)v;
    }
}

template <typename... A> inline void Put(uint32_t op, A... a)
{
    uint32_t *p = Reserve(1 + sizeof...(a));
    *p++ = op;
    ((*p++ = W(a)), ...);
}

inline void PutBlob(const void *src, size_t bytes)
{
    uint32_t *p = Reserve(2 + (bytes + 3) / 4);
    p[0] = OP_BLOB;
    p[1] = (uint32_t)bytes;
    if (bytes != 0)
        std::memcpy(p + 2, src, bytes);
}

inline float F(uint32_t u)
{
    float f;
    std::memcpy(&f, &u, 4);
    return f;
}

// ── the game thread's view of the vertex array state ───────────────────────
struct ArraySpec
{
    bool enabled = false;
    bool client = false;  // pointer is client memory, not yet recorded
    GLint size = 4;
    GLenum type = GL_FLOAT;
    GLboolean norm = GL_FALSE;
    GLsizei stride = 0;
    const void *ptr = nullptr;
};
constexpr int kAttribs = 16;
ArraySpec g_attr[kAttribs];
ArraySpec g_legacy[3];  // vertex, colour, texcoord
GLuint g_ab = 0;        // GL_ARRAY_BUFFER
GLuint g_eab = 0;       // GL_ELEMENT_ARRAY_BUFFER
GLuint g_prog = 0;

int LegacySlot(GLenum array)
{
    switch (array)
    {
    case GL_VERTEX_ARRAY: return 0;
    case GL_COLOR_ARRAY: return 1;
    case GL_TEXTURE_COORD_ARRAY: return 2;
    default: return -1;
    }
}
const GLenum kLegacyArray[3] = {GL_VERTEX_ARRAY, GL_COLOR_ARRAY, GL_TEXTURE_COORD_ARRAY};

size_t TypeBytes(GLenum type)
{
    switch (type)
    {
    case GL_BYTE:
    case GL_UNSIGNED_BYTE: return 1;
    case GL_SHORT:
    case GL_UNSIGNED_SHORT:
    case GL_HALF_FLOAT: return 2;
    default: return 4;
    }
}

size_t PixelBytes(GLenum format, GLenum type)
{
    if (type == GL_UNSIGNED_SHORT_5_6_5 || type == GL_UNSIGNED_SHORT_4_4_4_4 ||
        type == GL_UNSIGNED_SHORT_5_5_5_1)
        return 2;
    switch (format)
    {
    case GL_RGB: return 3;
    case GL_ALPHA:
    case GL_LUMINANCE:
    case GL_RED: return 1;
    case GL_LUMINANCE_ALPHA: return 2;
    default: return 4;
    }
}

// The render thread's own record of the array buffer binding, so a client
// pointer can be set with it unbound.
GLuint r_ab = 0;

// Debug: the stream as replayed, one frame, when ux0:data/zero3chs/rtdump exists.
FILE *g_dump = nullptr;
void DumpOp(const uint32_t *s, const uint32_t *e)
{
    if (s[0] == OP_BLOB)
    {
        uint32_t h = 2166136261u;
        const uint8_t *b = reinterpret_cast<const uint8_t *>(s + 2);
        for (uint32_t i = 0; i < s[1]; i++)
            h = (h ^ b[i]) * 16777619u;
        fprintf(g_dump, "B %u %08x\n", (unsigned)s[1], (unsigned)h);
        return;
    }
    fprintf(g_dump, "%u", (unsigned)s[0]);
    for (const uint32_t *q = s + 1; q < e; q++)
        fprintf(g_dump, " %x", (unsigned)*q);
    fputc(10, g_dump);
}

// ── replay (render thread, or here after a sync) ───────────────────────────
void Replay(const uint32_t *p, const uint32_t *end)
{
    const uint8_t *blob = nullptr;
    while (p < end)
    {
        const uint32_t *op_start = p;
        const uint32_t op = *p++;
        switch (op)
        {
        case OP_ENABLE: glEnable(p[0]); p += 1; break;
        case OP_DISABLE: glDisable(p[0]); p += 1; break;
        case OP_TEXPARAMI: glTexParameteri(p[0], p[1], (GLint)p[2]); p += 3; break;
        case OP_ENABLE_VAA: glEnableVertexAttribArray(p[0]); p += 1; break;
        case OP_DISABLE_VAA: glDisableVertexAttribArray(p[0]); p += 1; break;
        case OP_VAP_VBO:
            glVertexAttribPointer(p[0], (GLint)p[1], p[2], (GLboolean)p[3], (GLsizei)p[4],
                                  (const void *)(uintptr_t)p[5]);
            p += 6;
            break;
        case OP_VAP_CLIENT:
            if (r_ab != 0)
                glBindBuffer(GL_ARRAY_BUFFER, 0);
            glVertexAttribPointer(p[0], (GLint)p[1], p[2], (GLboolean)p[3], (GLsizei)p[4],
                                  blob + (int32_t)p[5]);
            if (r_ab != 0)
                glBindBuffer(GL_ARRAY_BUFFER, r_ab);
            p += 6;
            break;
        case OP_LEGACY_VBO:
        case OP_LEGACY_CLIENT:
        {
            const void *ptr = op == OP_LEGACY_VBO ? (const void *)(uintptr_t)p[4]
                                                  : (const void *)(blob + (int32_t)p[4]);
            const bool unbind = op == OP_LEGACY_CLIENT && r_ab != 0;
            if (unbind)
                glBindBuffer(GL_ARRAY_BUFFER, 0);
            if (p[0] == 0)
                glVertexPointer((GLint)p[1], p[2], (GLsizei)p[3], ptr);
            else if (p[0] == 1)
                glColorPointer((GLint)p[1], p[2], (GLsizei)p[3], ptr);
            else
                glTexCoordPointer((GLint)p[1], p[2], (GLsizei)p[3], ptr);
            if (unbind)
                glBindBuffer(GL_ARRAY_BUFFER, r_ab);
            p += 5;
            break;
        }
        case OP_BLOB:
            blob = reinterpret_cast<const uint8_t *>(p + 1);
            p += 1 + (p[0] + 3) / 4;
            break;
        case OP_BINDTEX: glBindTexture(p[0], p[1]); p += 2; break;
        case OP_BINDBUF:
            glBindBuffer(p[0], p[1]);
            if (p[0] == GL_ARRAY_BUFFER)
                r_ab = p[1];
            p += 2;
            break;
        case OP_BLENDFUNC: glBlendFunc(p[0], p[1]); p += 2; break;
        case OP_BLENDEQ: glBlendEquation(p[0]); p += 1; break;
        case OP_TEXENVI: glTexEnvi(p[0], p[1], (GLint)p[2]); p += 3; break;
        case OP_BINDFB:
            if ((g_direct & 131072u) != 0)
                glFinish();
            glBindFramebuffer(p[0], p[1]);
            p += 2;
            break;
        case OP_VIEWPORT: glViewport((GLint)p[0], (GLint)p[1], (GLsizei)p[2], (GLsizei)p[3]); p += 4; break;
        case OP_TEXIMAGE:
            glTexImage2D(p[0], (GLint)p[1], (GLint)p[2], (GLsizei)p[3], (GLsizei)p[4], (GLint)p[5],
                         p[6], p[7], p[8] != 0 ? blob : nullptr);
            if (glGetError() == GL_OUT_OF_MEMORY)
                ++g_st.oom;
            p += 9;
            break;
        case OP_TEXSUBIMAGE:
            glTexSubImage2D(p[0], (GLint)p[1], (GLint)p[2], (GLint)p[3], (GLsizei)p[4],
                            (GLsizei)p[5], p[6], p[7], blob);
            p += 8;
            break;
        case OP_DELTEX: glDeleteTextures((GLsizei)p[0], reinterpret_cast<const GLuint *>(blob)); p += 1; break;
        case OP_ENABLE_CS: glEnableClientState(p[0]); p += 1; break;
        case OP_DISABLE_CS: glDisableClientState(p[0]); p += 1; break;
        case OP_MATRIXMODE: glMatrixMode(p[0]); p += 1; break;
        case OP_LOADIDENTITY: glLoadIdentity(); break;
        case OP_DELBUF: glDeleteBuffers((GLsizei)p[0], reinterpret_cast<const GLuint *>(blob)); p += 1; break;
        case OP_DRAWARRAYS: glDrawArrays(p[0], (GLint)p[1], (GLsizei)p[2]); p += 3; break;
        case OP_DRAWELEMENTS_CLIENT: glDrawElements(p[0], (GLsizei)p[1], p[2], blob); p += 3; break;
        case OP_DRAWELEMENTS_IBO:
            glDrawElements(p[0], (GLsizei)p[1], p[2], (const void *)(uintptr_t)p[3]);
            p += 4;
            break;
        case OP_DEPTHMASK: glDepthMask((GLboolean)p[0]); p += 1; break;
        case OP_BUFFERDATA:
            glBufferData(p[0], (GLsizei)p[1], p[3] != 0 ? blob : nullptr, p[2]);
            if (glGetError() == GL_OUT_OF_MEMORY)
                ++g_st.oom;
            p += 4;
            break;
        case OP_USEPROGRAM: glUseProgram(p[0]); p += 1; break;
        case OP_UNIFORM4FV:
            glUniform4fv((GLint)p[0], (GLsizei)p[1], reinterpret_cast<const GLfloat *>(blob));
            p += 2;
            break;
        case OP_UNIFORM1I: glUniform1i((GLint)p[0], (GLint)p[1]); p += 2; break;
        case OP_SCISSOR: glScissor((GLint)p[0], (GLint)p[1], (GLsizei)p[2], (GLsizei)p[3]); p += 4; break;
        case OP_ORTHO: glOrthof(F(p[0]), F(p[1]), F(p[2]), F(p[3]), F(p[4]), F(p[5])); p += 6; break;
        case OP_FINISH: glFinish(); break;
        case OP_CLEARCOLOR: glClearColor(F(p[0]), F(p[1]), F(p[2]), F(p[3])); p += 4; break;
        case OP_CLEAR: glClear(p[0]); p += 1; break;
        case OP_FRONTFACE: glFrontFace(p[0]); p += 1; break;
        case OP_DEPTHFUNC: glDepthFunc(p[0]); p += 1; break;
        case OP_CULLFACE: glCullFace(p[0]); p += 1; break;
        case OP_COLORMASK:
            glColorMask((GLboolean)p[0], (GLboolean)p[1], (GLboolean)p[2], (GLboolean)p[3]);
            p += 4;
            break;
        case OP_COLOR4F: glColor4f(F(p[0]), F(p[1]), F(p[2]), F(p[3])); p += 4; break;
        case OP_CLEARDEPTH: glClearDepth((GLdouble)F(p[0])); p += 1; break;
        case OP_ALPHAFUNC: glAlphaFunc(p[0], F(p[1])); p += 2; break;
        case OP_ACTIVETEX: glActiveTexture(p[0]); p += 1; break;
        case OP_DELFB: glDeleteFramebuffers((GLsizei)p[0], reinterpret_cast<const GLuint *>(blob)); p += 1; break;
        case OP_FBTEX2D: glFramebufferTexture2D(p[0], p[1], p[2], p[3], (GLint)p[4]); p += 5; break;
        case OP_DELRB: glDeleteRenderbuffers((GLsizei)p[0], reinterpret_cast<const GLuint *>(blob)); p += 1; break;
        case OP_BINDRB: glBindRenderbuffer(p[0], p[1]); p += 2; break;
        case OP_RBSTORAGE: glRenderbufferStorage(p[0], p[1], (GLsizei)p[2], (GLsizei)p[3]); p += 4; break;
        case OP_FBRB: glFramebufferRenderbuffer(p[0], p[1], p[2], p[3]); p += 4; break;
        case OP_SWAP:
        {
            const uint64_t t = NowNs();
            vglSwapBuffers((GLboolean)p[0]);
            g_st.swap_ns += NowNs() - t;
            p += 1;
            break;
        }
        case OP_CALL:
        {
            const uint32_t words = p[1] & 0xffffffu;
            reinterpret_cast<VitaRtFn>((uintptr_t)p[0])(p + 2);
            if ((p[1] & 0x80000000u) != 0)
                r_ab = 0;   // VITA_RT_CALL_RESETS_ARRAYS
            p += 2 + words;
            break;
        }
        default:
            SDL_Log("rt: bad command %u", (unsigned)op);
            return;
        }
        if (g_dump != nullptr)
            DumpOp(op_start, p);
    }
}

int SDLCALL RenderThread(void *)
{
    g_rt_pin_rc = VitaPinCurrentThread(g_rt_core);
    for (;;)
    {
        SDL_WaitSemaphore(g_work);
        if (g_quit)
            break;
        const uint64_t t = NowNs();
        const CmdList &l = g_lists[g_post];
        Replay(l.w, l.w + l.n);
        g_st.busy_ns += NowNs() - t;
        SDL_SignalSemaphore(g_done);
    }
    return 0;
}

// ── hand-over ──────────────────────────────────────────────────────────────
void WaitIdle()
{
    if (!g_inflight)
        return;
    const uint64_t t = NowNs();
    SDL_WaitSemaphore(g_done);
    g_st.wait_ns += NowNs() - t;
    g_inflight = false;
}

void Submit()
{
    WaitIdle();
    CmdList &l = g_lists[g_rec];
    if (l.n == 0)
        return;
    g_st.bytes += l.n * 4;
    if (g_inline)
    {
        // Test mode: the same list, run here at once.
        const uint64_t t = NowNs();
        Replay(l.w, l.w + l.n);
        if ((g_direct & 262144u) != 0)
            glFinish();   // bisect: the GPU done with the list before reuse
        g_st.busy_ns += NowNs() - t;
        if ((g_direct & 524288u) != 0)
        {
            g_rec ^= 1;   // bisect: alternate lists, reuse one a submit later
            g_lists[g_rec].n = 0;
            return;
        }
        l.n = 0;
        return;
    }
    g_post = g_rec;
    g_inflight = true;
    SDL_SignalSemaphore(g_work);
    g_rec ^= 1;
    CmdList &next = g_lists[g_rec];
    next.n = 0;
    if (next.cap > kShrinkWords)
    {
        std::free(next.w);
        next.w = static_cast<uint32_t *>(std::malloc(kInitialWords * 4));
        next.cap = next.w != nullptr ? kInitialWords : 0;
    }
}

inline void MaybeSubmitEarly()
{
    if ((g_direct & 32768u) != 0 && g_lists[g_rec].n > 4096)
    {
        Submit();
        return;
    }
    if (g_lists[g_rec].n > kSubmitWords)
    {
        ++g_st.early;
        Submit();
    }
}

// ── client arrays at a draw ────────────────────────────────────────────────
struct Span
{
    int slot;  // attrib index, or 100 + legacy slot
    const ArraySpec *a;
    uintptr_t s, e;
};

bool AnyClientArrays()
{
    if (g_prog != 0)
    {
        for (const ArraySpec &a : g_attr)
            if (a.enabled && a.client)
                return true;
        return false;
    }
    for (const ArraySpec &a : g_legacy)
        if (a.enabled && a.client)
            return true;
    return false;
}

// Copies vertices lo..hi of every enabled client array the draw reads, once
// per overlapping region (interleaved arrays share one copy), and records
// their pointer calls.
void EmitClientArrays(uint32_t lo, uint32_t hi)
{
    if (g_prog == 0 && (g_direct & 65536u) != 0)
    {
        for (int k = 0; k < 3; k++)
            Put(g_legacy[k].enabled ? OP_ENABLE_CS : OP_DISABLE_CS, kLegacyArray[k]);
    }
    Span spans[kAttribs + 3];
    int n = 0;
    const auto add = [&](int slot, const ArraySpec &a) {
        const size_t elem = (size_t)a.size * TypeBytes(a.type);
        const size_t stride = a.stride != 0 ? (size_t)a.stride : elem;
        const uintptr_t base = (uintptr_t)a.ptr;
        Span sp{slot, &a, base + lo * stride, base + hi * stride + elem};
        int i = n++;
        while (i > 0 && (g_direct & 4096u) == 0 && spans[i - 1].s > sp.s)
        {
            spans[i] = spans[i - 1];
            --i;
        }
        spans[i] = sp;
    };
    if (g_prog != 0)
    {
        for (int i = 0; i < kAttribs; i++)
            if (g_attr[i].enabled && g_attr[i].client)
                add(i, g_attr[i]);
    }
    else
    {
        for (int i = 0; i < 3; i++)
            if (g_legacy[i].enabled && g_legacy[i].client)
                add(100 + i, g_legacy[i]);
    }
    int i = 0;
    while (i < n)
    {
        uintptr_t S = spans[i].s, E = spans[i].e;
        int j = i + 1;
        while (j < n && (g_direct & 4096u) == 0 && spans[j].s < E)
        {
            if (spans[j].e > E)
                E = spans[j].e;
            ++j;
        }
        PutBlob((const void *)S, E - S);
        for (int k = i; k < j; k++)
        {
            const ArraySpec &a = *spans[k].a;
            const int32_t delta = (int32_t)((intptr_t)a.ptr - (intptr_t)S);
            if (spans[k].slot < 100)
                Put(OP_VAP_CLIENT, (uint32_t)spans[k].slot, a.size, a.type, a.norm, a.stride, delta);
            else
                Put(OP_LEGACY_CLIENT, (uint32_t)(spans[k].slot - 100), a.size, a.type, a.stride, delta);
        }
        i = j;
    }
}

// Sets the client pointers for real, here (after a sync).
void ApplyClientArraysDirect()
{
    if (g_ab != 0)
        glBindBuffer(GL_ARRAY_BUFFER, 0);
    if (g_prog != 0)
    {
        for (int i = 0; i < kAttribs; i++)
        {
            const ArraySpec &a = g_attr[i];
            if (a.enabled && a.client)
                glVertexAttribPointer(i, a.size, a.type, a.norm, a.stride, a.ptr);
        }
    }
    else
    {
        const ArraySpec *a = g_legacy;
        if (a[0].enabled && a[0].client)
            glVertexPointer(a[0].size, a[0].type, a[0].stride, a[0].ptr);
        if (a[1].enabled && a[1].client)
            glColorPointer(a[1].size, a[1].type, a[1].stride, a[1].ptr);
        if (a[2].enabled && a[2].client)
            glTexCoordPointer(a[2].size, a[2].type, a[2].stride, a[2].ptr);
    }
    if (g_ab != 0)
        glBindBuffer(GL_ARRAY_BUFFER, g_ab);
}

// ── name pools ─────────────────────────────────────────────────────────────
constexpr int kPool = 64;
GLuint g_tex_pool[kPool];
int g_tex_pool_n = 0;
GLuint g_buf_pool[kPool];
int g_buf_pool_n = 0;

void LegacyPointer(int slot, GLint size, GLenum type, GLsizei stride, const void *pointer)
{
    ArraySpec &a = g_legacy[slot];
    a.size = size;
    a.type = type;
    a.stride = stride;
    a.ptr = pointer;
    a.client = g_ab == 0;
    if (!g_active)
    {
        if (slot == 0)
            glVertexPointer(size, type, stride, pointer);
        else if (slot == 1)
            glColorPointer(size, type, stride, pointer);
        else
            glTexCoordPointer(size, type, stride, pointer);
        return;
    }
    if (!a.client)
        Put(OP_LEGACY_VBO, (uint32_t)slot, size, type, stride, pointer);
    if (!a.client)
        ++g_st.legvbo;
}
}  // namespace

// ── control ────────────────────────────────────────────────────────────────
void VitaRtStart(void)
{
    if (g_active || g_thread != nullptr)
        return;
    if ((g_vita_dbg & 2147483648u) != 0)
    {
        SDL_Log("rt: render thread off (debug bit 2147483648)");
        return;
    }
    // Test switch: ux0:data/zero3chs/vita_rt.txt holding 1 records the calls
    // but runs them on this thread; 2 turns the layer off.
    int mode = 0;
    if (FILE *f = fopen("ux0:data/zero3chs/vita_rt.txt", "r"))
    {
        if (fscanf(f, "%d", &mode) != 1)
            mode = 0;
        fclose(f);
    }
    if (mode == 2)
    {
        SDL_Log("rt: off (vita_rt.txt)");
        return;
    }
    g_work = SDL_CreateSemaphore(0);
    g_done = SDL_CreateSemaphore(0);
    if (g_work == nullptr || g_done == nullptr)
    {
        SDL_Log("rt: semaphores not created (%s); single-threaded", SDL_GetError());
        return;
    }
    for (CmdList &l : g_lists)
    {
        l.w = static_cast<uint32_t *>(std::malloc(kInitialWords * 4));
        l.cap = l.w != nullptr ? kInitialWords : 0;
        l.n = 0;
    }
    r_ab = g_ab;
    if ((mode & 3) == 1)
    {
        g_inline = true;
        g_direct = (uint32_t)mode & ~3u;
        g_active = true;
        SDL_Log("rt: recording, replayed inline (vita_rt.txt), direct %x", (unsigned)g_direct);
        return;
    }
    g_main_pin_rc = VitaPinCurrentThread(0);
    SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetPointerProperty(props, SDL_PROP_THREAD_CREATE_ENTRY_FUNCTION_POINTER,
                           (void *)RenderThread);
    SDL_SetStringProperty(props, SDL_PROP_THREAD_CREATE_NAME_STRING, "vita-render");
    SDL_SetNumberProperty(props, SDL_PROP_THREAD_CREATE_STACKSIZE_NUMBER, 512 * 1024);
    g_thread = SDL_CreateThreadWithProperties(props);
    SDL_DestroyProperties(props);
    if (g_thread == nullptr)
    {
        SDL_Log("rt: render thread not created (%s); single-threaded", SDL_GetError());
        return;
    }
    g_active = true;
    SDL_Log("rt: render thread on core %d (main pinned to core 0: %08x)", g_rt_core,
            (unsigned)g_main_pin_rc);
}

void VitaRtSync(void)
{
    VITA_RT_FLUSH_PENDING();
    if (!g_active)
        return;
    ++g_st.syncs;
    Submit();
    WaitIdle();
}

bool VitaRtActive(void)
{
    return g_active;
}

// ── whole draws run on the render thread ───────────────────────────────────
namespace
{
struct PendingCall
{
    VitaRtFn fn = nullptr;
    unsigned flags = 0;
    size_t at = 0;        // list words before the op, for a cancel
    bool here = false;    // the layer is off: run on this thread at the end
};
PendingCall g_call;
}  // namespace
bool g_vita_rt_pending = false;
namespace
{
std::vector<uint32_t> g_call_scratch;
}  // namespace

void *VitaRtCallBegin(VitaRtFn fn, size_t bytes, unsigned flags)
{
    VITA_RT_FLUSH_PENDING();
    const size_t words = (bytes + 3) / 4;
    g_call.fn = fn;
    g_call.flags = flags;
    if (!g_active)
    {
        g_call.here = true;
        if (g_call_scratch.size() < words + 1)
            g_call_scratch.resize(words + 1);
        return g_call_scratch.data();
    }
    g_call.here = false;
    g_call.at = g_lists[g_rec].n;
    uint32_t *p = Reserve(3 + words);
    p[0] = OP_CALL;
    p[1] = (uint32_t)(uintptr_t)fn;
    p[2] = (uint32_t)words | ((flags & VITA_RT_CALL_RESETS_ARRAYS) != 0 ? 0x80000000u : 0u);
    return p + 3;
}

void VitaRtCallEnd(void)
{
    if (g_call.here)
        g_call.fn(g_call_scratch.data());
    if ((g_call.flags & VITA_RT_CALL_RESETS_ARRAYS) != 0)
    {
        // What the call leaves behind, as the game thread's view.
        g_ab = 0;
        g_eab = 0;
        for (int i = 0; i < 4; i++)
            g_attr[i].enabled = false;
    }
    if (!g_call.here)
    {
        ++g_st.calls;
        MaybeSubmitEarly();
    }
}

void VitaRtCallCancel(void)
{
    if (!g_call.here)
        g_lists[g_rec].n = g_call.at;
}

void VitaRtLogStats(unsigned frames)
{
    if (!g_active || frames == 0)
        return;
    const double f = (double)frames;
    SDL_Log("rtq: render %.1f ms/f (swap %.1f) game waits %.1f ms/f | %.0f KB/f syncs %.1f/f "
            "refills %u early %u fallback %u oom %u draws %.0f/f calls %.0f/f legvbo %u | pin rt %08x",
            g_st.busy_ns / 1e6 / f, g_st.swap_ns / 1e6 / f, g_st.wait_ns / 1e6 / f,
            g_st.bytes / 1024.0 / f, g_st.syncs / f, g_st.refills, g_st.early, g_st.fallback,
            g_st.oom, g_st.draws / f, g_st.calls / f, g_st.legvbo, (unsigned)g_rt_pin_rc);
    g_st = RtStats{};
}

// ── recorded calls ─────────────────────────────────────────────────────────
inline bool Direct(uint32_t bit)
{
    if ((g_direct & bit) == 0)
        return false;
    VitaRtSync();
    return true;
}

#define RT_PASS(call) \
    if (!g_active)    \
    {                 \
        call;         \
        return;       \
    }

void rt_glEnable(GLenum cap) { VITA_RT_FLUSH_PENDING(); RT_PASS(glEnable(cap)); Put(OP_ENABLE, cap); }
void rt_glDisable(GLenum cap) { VITA_RT_FLUSH_PENDING(); RT_PASS(glDisable(cap)); Put(OP_DISABLE, cap); }
void rt_glTexParameteri(GLenum target, GLenum pname, GLint param)
{ VITA_RT_FLUSH_PENDING();
    RT_PASS(glTexParameteri(target, pname, param));
    Put(OP_TEXPARAMI, target, pname, param);
}
void rt_glEnableVertexAttribArray(GLuint index)
{ VITA_RT_FLUSH_PENDING();
    if (index < kAttribs)
        g_attr[index].enabled = true;
    RT_PASS(glEnableVertexAttribArray(index));
    Put(OP_ENABLE_VAA, index);
}
void rt_glDisableVertexAttribArray(GLuint index)
{ VITA_RT_FLUSH_PENDING();
    if (index < kAttribs)
        g_attr[index].enabled = false;
    RT_PASS(glDisableVertexAttribArray(index));
    Put(OP_DISABLE_VAA, index);
}
void rt_glVertexAttribPointer(GLuint index, GLint size, GLenum type, GLboolean normalized,
                              GLsizei stride, const void *pointer)
{ VITA_RT_FLUSH_PENDING();
    if (index < kAttribs)
    {
        ArraySpec &a = g_attr[index];
        a.size = size;
        a.type = type;
        a.norm = normalized;
        a.stride = stride;
        a.ptr = pointer;
        a.client = g_ab == 0;
    }
    RT_PASS(glVertexAttribPointer(index, size, type, normalized, stride, pointer));
    if (g_ab != 0 || index >= kAttribs)
        Put(OP_VAP_VBO, index, size, type, normalized, stride, pointer);
}
void rt_glBindTexture(GLenum target, GLuint texture)
{ VITA_RT_FLUSH_PENDING();
    RT_PASS(glBindTexture(target, texture));
    Put(OP_BINDTEX, target, texture);
}
void rt_glBindBuffer(GLenum target, GLuint buffer)
{ VITA_RT_FLUSH_PENDING();
    if (target == GL_ARRAY_BUFFER)
        g_ab = buffer;
    else if (target == GL_ELEMENT_ARRAY_BUFFER)
        g_eab = buffer;
    RT_PASS(glBindBuffer(target, buffer));
    Put(OP_BINDBUF, target, buffer);
}
void rt_glBlendFunc(GLenum s, GLenum d) { VITA_RT_FLUSH_PENDING(); RT_PASS(glBlendFunc(s, d)); Put(OP_BLENDFUNC, s, d); }
void rt_glBlendEquation(GLenum mode) { VITA_RT_FLUSH_PENDING(); RT_PASS(glBlendEquation(mode)); Put(OP_BLENDEQ, mode); }
void rt_glTexEnvi(GLenum target, GLenum pname, GLint param)
{ VITA_RT_FLUSH_PENDING();
    RT_PASS(glTexEnvi(target, pname, param));
    Put(OP_TEXENVI, target, pname, param);
}
void rt_glBindFramebuffer(GLenum target, GLuint framebuffer)
{ VITA_RT_FLUSH_PENDING();
    RT_PASS(glBindFramebuffer(target, framebuffer));
    Put(OP_BINDFB, target, framebuffer);
}
void rt_glViewport(GLint x, GLint y, GLsizei width, GLsizei height)
{ VITA_RT_FLUSH_PENDING();
    RT_PASS(glViewport(x, y, width, height));
    Put(OP_VIEWPORT, x, y, width, height);
}
void rt_glTexImage2D(GLenum target, GLint level, GLint internalformat, GLsizei width,
                     GLsizei height, GLint border, GLenum format, GLenum type, const GLvoid *data)
{ VITA_RT_FLUSH_PENDING();
    RT_PASS(glTexImage2D(target, level, internalformat, width, height, border, format, type, data));
    if (Direct(16))
    {
        glTexImage2D(target, level, internalformat, width, height, border, format, type, data);
        return;
    }
    if (data != nullptr && width > 0 && height > 0)
        PutBlob(data, (size_t)width * (size_t)height * PixelBytes(format, type));
    Put(OP_TEXIMAGE, target, level, internalformat, width, height, border, format, type,
        (uint32_t)(data != nullptr && width > 0 && height > 0));
    MaybeSubmitEarly();
}
void rt_glTexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset, GLsizei width,
                        GLsizei height, GLenum format, GLenum type, const GLvoid *pixels)
{ VITA_RT_FLUSH_PENDING();
    RT_PASS(glTexSubImage2D(target, level, xoffset, yoffset, width, height, format, type, pixels));
    if (pixels == nullptr || width <= 0 || height <= 0)
        return;
    PutBlob(pixels, (size_t)width * (size_t)height * PixelBytes(format, type));
    Put(OP_TEXSUBIMAGE, target, level, xoffset, yoffset, width, height, format, type);
    MaybeSubmitEarly();
}
GLenum rt_glGetError(void)
{ VITA_RT_FLUSH_PENDING();
    // Errors happen on the render thread; out-of-memory is counted there.
    if (!g_active)
        return glGetError();
    return GL_NO_ERROR;
}
void rt_glGenTextures(GLsizei n, GLuint *textures)
{ VITA_RT_FLUSH_PENDING();
    RT_PASS(glGenTextures(n, textures));
    if (Direct(32))
    {
        glGenTextures(n, textures);
        return;
    }
    for (GLsizei i = 0; i < n; i++)
    {
        if (g_tex_pool_n == 0)
        {
            VitaRtSync();
            ++g_st.refills;
            glGenTextures(kPool, g_tex_pool);
            g_tex_pool_n = kPool;
        }
        textures[i] = g_tex_pool[--g_tex_pool_n];
    }
}
void rt_glDeleteTextures(GLsizei n, const GLuint *textures)
{ VITA_RT_FLUSH_PENDING();
    RT_PASS(glDeleteTextures(n, textures));
    if (n <= 0)
        return;
    PutBlob(textures, (size_t)n * sizeof(GLuint));
    Put(OP_DELTEX, n);
}
void rt_glEnableClientState(GLenum array)
{ VITA_RT_FLUSH_PENDING();
    const int slot = LegacySlot(array);
    if (slot >= 0)
        g_legacy[slot].enabled = true;
    RT_PASS(glEnableClientState(array));
    Put(OP_ENABLE_CS, array);
}
void rt_glDisableClientState(GLenum array)
{ VITA_RT_FLUSH_PENDING();
    const int slot = LegacySlot(array);
    if (slot >= 0)
        g_legacy[slot].enabled = false;
    RT_PASS(glDisableClientState(array));
    Put(OP_DISABLE_CS, array);
}
void rt_glMatrixMode(GLenum mode) { VITA_RT_FLUSH_PENDING(); RT_PASS(glMatrixMode(mode)); Put(OP_MATRIXMODE, mode); }
void rt_glLoadIdentity(void) { VITA_RT_FLUSH_PENDING(); RT_PASS(glLoadIdentity()); Put(OP_LOADIDENTITY); }
void rt_glGenBuffers(GLsizei n, GLuint *buffers)
{ VITA_RT_FLUSH_PENDING();
    RT_PASS(glGenBuffers(n, buffers));
    if (Direct(32))
    {
        glGenBuffers(n, buffers);
        return;
    }
    for (GLsizei i = 0; i < n; i++)
    {
        if (g_buf_pool_n == 0)
        {
            VitaRtSync();
            ++g_st.refills;
            glGenBuffers(kPool, g_buf_pool);
            g_buf_pool_n = kPool;
        }
        buffers[i] = g_buf_pool[--g_buf_pool_n];
    }
}
void rt_glDeleteBuffers(GLsizei n, const GLuint *buffers)
{ VITA_RT_FLUSH_PENDING();
    for (GLsizei i = 0; i < n; i++)
    {
        if (buffers[i] == g_ab && g_ab != 0)
            g_ab = 0;
        if (buffers[i] == g_eab && g_eab != 0)
            g_eab = 0;
    }
    RT_PASS(glDeleteBuffers(n, buffers));
    if (n <= 0)
        return;
    PutBlob(buffers, (size_t)n * sizeof(GLuint));
    Put(OP_DELBUF, n);
}
void rt_glDrawArrays(GLenum mode, GLint first, GLsizei count)
{ VITA_RT_FLUSH_PENDING();
    RT_PASS(glDrawArrays(mode, first, count));
    if (Direct(4) || Direct(g_prog == 0 ? 256u : 512u) ||
        (g_prog == 0 && Direct(g_legacy[0].stride == 0 ? 1024u : 2048u)))
    {
        ApplyClientArraysDirect();
        glDrawArrays(mode, first, count);
        return;
    }
    if (count <= 0)
        return;
    ++g_st.draws;
    if (AnyClientArrays())
        EmitClientArrays((uint32_t)first, (uint32_t)(first + count - 1));
    Put(OP_DRAWARRAYS, mode, first, count);
    if (g_prog == 0 && (g_direct & 16384u) != 0)
        VitaRtSync();
    MaybeSubmitEarly();
}
void rt_glDrawElements(GLenum mode, GLsizei count, GLenum type, const GLvoid *indices)
{ VITA_RT_FLUSH_PENDING();
    RT_PASS(glDrawElements(mode, count, type, indices));
    if (Direct(8))
    {
        ApplyClientArraysDirect();
        glDrawElements(mode, count, type, indices);
        return;
    }
    if (count <= 0)
        return;
    ++g_st.draws;
    if (g_eab != 0)
    {
        if (AnyClientArrays())
        {
            // The vertex range is in the index buffer: draw here.
            ++g_st.fallback;
            VitaRtSync();
            ApplyClientArraysDirect();
            glDrawElements(mode, count, type, indices);
            return;
        }
        Put(OP_DRAWELEMENTS_IBO, mode, count, type, indices);
        return;
    }
    const size_t isz = TypeBytes(type);
    if (AnyClientArrays())
    {
        uint32_t lo = 0xffffffffu, hi = 0;
        if (isz == 1)
        {
            const uint8_t *ix = static_cast<const uint8_t *>(indices);
            for (GLsizei i = 0; i < count; i++)
            {
                lo = ix[i] < lo ? ix[i] : lo;
                hi = ix[i] > hi ? ix[i] : hi;
            }
        }
        else if (isz == 2)
        {
            const uint16_t *ix = static_cast<const uint16_t *>(indices);
            for (GLsizei i = 0; i < count; i++)
            {
                lo = ix[i] < lo ? ix[i] : lo;
                hi = ix[i] > hi ? ix[i] : hi;
            }
        }
        else
        {
            const uint32_t *ix = static_cast<const uint32_t *>(indices);
            for (GLsizei i = 0; i < count; i++)
            {
                lo = ix[i] < lo ? ix[i] : lo;
                hi = ix[i] > hi ? ix[i] : hi;
            }
        }
        EmitClientArrays(lo, hi);
    }
    PutBlob(indices, (size_t)count * isz);
    Put(OP_DRAWELEMENTS_CLIENT, mode, count, type);
    MaybeSubmitEarly();
}
void rt_glDepthMask(GLboolean flag) { VITA_RT_FLUSH_PENDING(); RT_PASS(glDepthMask(flag)); Put(OP_DEPTHMASK, flag); }
void rt_glBufferData(GLenum target, GLsizei size, const GLvoid *data, GLenum usage)
{ VITA_RT_FLUSH_PENDING();
    RT_PASS(glBufferData(target, size, data, usage));
    if (Direct(64))
    {
        glBufferData(target, size, data, usage);
        return;
    }
    if (data != nullptr && size > 0)
        PutBlob(data, (size_t)size);
    Put(OP_BUFFERDATA, target, size, usage, (uint32_t)(data != nullptr && size > 0));
    MaybeSubmitEarly();
}
void rt_glVertexPointer(GLint size, GLenum type, GLsizei stride, const GLvoid *pointer)
{ VITA_RT_FLUSH_PENDING();
    LegacyPointer(0, size, type, stride, pointer);
}
void rt_glColorPointer(GLint size, GLenum type, GLsizei stride, const GLvoid *pointer)
{ VITA_RT_FLUSH_PENDING();
    LegacyPointer(1, size, type, stride, pointer);
}
void rt_glTexCoordPointer(GLint size, GLenum type, GLsizei stride, const GLvoid *pointer)
{ VITA_RT_FLUSH_PENDING();
    LegacyPointer(2, size, type, stride, pointer);
}
void rt_glUseProgram(GLuint program)
{ VITA_RT_FLUSH_PENDING();
    g_prog = program;
    RT_PASS(glUseProgram(program));
    Put(OP_USEPROGRAM, program);
}
void rt_glUniform4fv(GLint location, GLsizei count, const GLfloat *value)
{ VITA_RT_FLUSH_PENDING();
    RT_PASS(glUniform4fv(location, count, value));
    if (Direct(128))
    {
        glUniform4fv(location, count, value);
        return;
    }
    if (count <= 0)
        return;
    PutBlob(value, (size_t)count * 4 * sizeof(GLfloat));
    Put(OP_UNIFORM4FV, location, count);
}
void rt_glUniform1i(GLint location, GLint v0) { VITA_RT_FLUSH_PENDING(); RT_PASS(glUniform1i(location, v0)); Put(OP_UNIFORM1I, location, v0); }
void rt_glScissor(GLint x, GLint y, GLsizei width, GLsizei height)
{ VITA_RT_FLUSH_PENDING();
    RT_PASS(glScissor(x, y, width, height));
    Put(OP_SCISSOR, x, y, width, height);
}
void rt_glOrthof(GLfloat left, GLfloat right, GLfloat bottom, GLfloat top, GLfloat nearVal,
                 GLfloat farVal)
{ VITA_RT_FLUSH_PENDING();
    RT_PASS(glOrthof(left, right, bottom, top, nearVal, farVal));
    Put(OP_ORTHO, left, right, bottom, top, nearVal, farVal);
}
void rt_glFinish(void)
{ VITA_RT_FLUSH_PENDING();
    RT_PASS(glFinish());
    Put(OP_FINISH);
    if (!g_inline)
        VitaRtSync();
}
void rt_glClearColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a)
{ VITA_RT_FLUSH_PENDING();
    RT_PASS(glClearColor(r, g, b, a));
    Put(OP_CLEARCOLOR, r, g, b, a);
}
void rt_glClear(GLbitfield mask) { VITA_RT_FLUSH_PENDING(); RT_PASS(glClear(mask)); Put(OP_CLEAR, mask); }
void rt_glFrontFace(GLenum mode) { VITA_RT_FLUSH_PENDING(); RT_PASS(glFrontFace(mode)); Put(OP_FRONTFACE, mode); }
void rt_glDepthFunc(GLenum func) { VITA_RT_FLUSH_PENDING(); RT_PASS(glDepthFunc(func)); Put(OP_DEPTHFUNC, func); }
void rt_glCullFace(GLenum mode) { VITA_RT_FLUSH_PENDING(); RT_PASS(glCullFace(mode)); Put(OP_CULLFACE, mode); }
void rt_glColorMask(GLboolean r, GLboolean g, GLboolean b, GLboolean a)
{ VITA_RT_FLUSH_PENDING();
    RT_PASS(glColorMask(r, g, b, a));
    Put(OP_COLORMASK, r, g, b, a);
}
void rt_glColor4f(GLfloat r, GLfloat g, GLfloat b, GLfloat a)
{ VITA_RT_FLUSH_PENDING();
    RT_PASS(glColor4f(r, g, b, a));
    Put(OP_COLOR4F, r, g, b, a);
}
void rt_glClearDepth(GLdouble depth) { VITA_RT_FLUSH_PENDING(); RT_PASS(glClearDepth(depth)); Put(OP_CLEARDEPTH, (float)depth); }
void rt_glAlphaFunc(GLenum func, GLfloat ref) { VITA_RT_FLUSH_PENDING(); RT_PASS(glAlphaFunc(func, ref)); Put(OP_ALPHAFUNC, func, ref); }
void rt_glActiveTexture(GLenum texture) { VITA_RT_FLUSH_PENDING(); RT_PASS(glActiveTexture(texture)); Put(OP_ACTIVETEX, texture); }
void rt_glGenFramebuffers(GLsizei n, GLuint *ids)
{ VITA_RT_FLUSH_PENDING();
    VitaRtSync();
    glGenFramebuffers(n, ids);
}
void rt_glDeleteFramebuffers(GLsizei n, const GLuint *ids)
{ VITA_RT_FLUSH_PENDING();
    RT_PASS(glDeleteFramebuffers(n, ids));
    if (n <= 0)
        return;
    PutBlob(ids, (size_t)n * sizeof(GLuint));
    Put(OP_DELFB, n);
}
void rt_glFramebufferTexture2D(GLenum target, GLenum attachment, GLenum textarget, GLuint texture,
                               GLint level)
{ VITA_RT_FLUSH_PENDING();
    RT_PASS(glFramebufferTexture2D(target, attachment, textarget, texture, level));
    Put(OP_FBTEX2D, target, attachment, textarget, texture, level);
}
void rt_glGenRenderbuffers(GLsizei n, GLuint *ids)
{ VITA_RT_FLUSH_PENDING();
    VitaRtSync();
    glGenRenderbuffers(n, ids);
}
void rt_glDeleteRenderbuffers(GLsizei n, const GLuint *ids)
{ VITA_RT_FLUSH_PENDING();
    RT_PASS(glDeleteRenderbuffers(n, ids));
    if (n <= 0)
        return;
    PutBlob(ids, (size_t)n * sizeof(GLuint));
    Put(OP_DELRB, n);
}
void rt_glBindRenderbuffer(GLenum target, GLuint renderbuffer)
{ VITA_RT_FLUSH_PENDING();
    RT_PASS(glBindRenderbuffer(target, renderbuffer));
    Put(OP_BINDRB, target, renderbuffer);
}
void rt_glRenderbufferStorage(GLenum target, GLenum internalformat, GLsizei width, GLsizei height)
{ VITA_RT_FLUSH_PENDING();
    RT_PASS(glRenderbufferStorage(target, internalformat, width, height));
    Put(OP_RBSTORAGE, target, internalformat, width, height);
}
void rt_glFramebufferRenderbuffer(GLenum target, GLenum attachment, GLenum renderbuffertarget,
                                  GLuint renderbuffer)
{ VITA_RT_FLUSH_PENDING();
    RT_PASS(glFramebufferRenderbuffer(target, attachment, renderbuffertarget, renderbuffer));
    Put(OP_FBRB, target, attachment, renderbuffertarget, renderbuffer);
}

// ── calls that answer: run here once the render thread is idle ─────────────
GLenum rt_glCheckFramebufferStatus(GLenum target)
{ VITA_RT_FLUSH_PENDING();
    VitaRtSync();
    return glCheckFramebufferStatus(target);
}
GLint rt_glGetUniformLocation(GLuint program, const GLchar *name)
{ VITA_RT_FLUSH_PENDING();
    VitaRtSync();
    return glGetUniformLocation(program, name);
}
GLint rt_glGetAttribLocation(GLuint program, const GLchar *name)
{ VITA_RT_FLUSH_PENDING();
    VitaRtSync();
    return glGetAttribLocation(program, name);
}
void rt_glBindAttribLocation(GLuint program, GLuint index, const GLchar *name)
{ VITA_RT_FLUSH_PENDING();
    VitaRtSync();
    glBindAttribLocation(program, index, name);
}
GLuint rt_glCreateShader(GLenum shaderType)
{ VITA_RT_FLUSH_PENDING();
    VitaRtSync();
    return glCreateShader(shaderType);
}
void rt_glShaderSource(GLuint handle, GLsizei count, const GLchar *const *string,
                       const GLint *length)
{ VITA_RT_FLUSH_PENDING();
    VitaRtSync();
    glShaderSource(handle, count, string, length);
}
void rt_glCompileShader(GLuint handle)
{ VITA_RT_FLUSH_PENDING();
    VitaRtSync();
    glCompileShader(handle);
}
void rt_glGetShaderiv(GLuint handle, GLenum pname, GLint *params)
{ VITA_RT_FLUSH_PENDING();
    VitaRtSync();
    glGetShaderiv(handle, pname, params);
}
void rt_glGetShaderInfoLog(GLuint handle, GLsizei maxLength, GLsizei *length, GLchar *infoLog)
{ VITA_RT_FLUSH_PENDING();
    VitaRtSync();
    glGetShaderInfoLog(handle, maxLength, length, infoLog);
}
void rt_glDeleteShader(GLuint shad)
{ VITA_RT_FLUSH_PENDING();
    VitaRtSync();
    glDeleteShader(shad);
}
GLuint rt_glCreateProgram(void)
{ VITA_RT_FLUSH_PENDING();
    VitaRtSync();
    return glCreateProgram();
}
void rt_glAttachShader(GLuint prog, GLuint shad)
{ VITA_RT_FLUSH_PENDING();
    VitaRtSync();
    glAttachShader(prog, shad);
}
void rt_glLinkProgram(GLuint progr)
{ VITA_RT_FLUSH_PENDING();
    VitaRtSync();
    glLinkProgram(progr);
}
void rt_glGetProgramiv(GLuint program, GLenum pname, GLint *params)
{ VITA_RT_FLUSH_PENDING();
    VitaRtSync();
    glGetProgramiv(program, pname, params);
}
size_t rt_vglMemFree(vglMemType type)
{ VITA_RT_FLUSH_PENDING();
    VitaRtSync();
    return vglMemFree(type);
}
size_t rt_vglMemTotal(vglMemType type)
{ VITA_RT_FLUSH_PENDING();
    // The pools' sizes: fixed once vitaGL is up.
    return vglMemTotal(type);
}
void *rt_vglGetTexDataPointer(GLenum target)
{
    VitaRtSync();
    return vglGetTexDataPointer(target);
}
void rt_vglSwapBuffers(GLboolean has_commondialog)
{ VITA_RT_FLUSH_PENDING();
    RT_PASS(vglSwapBuffers(has_commondialog));
    Put(OP_SWAP, has_commondialog);
    Submit();
    if (g_dump != nullptr)
    {
        fclose(g_dump);
        g_dump = nullptr;
        SDL_Log("rt: dump written");
    }
    static unsigned n = 0;
    if ((++n % 30) == 0)
    {
        if (FILE *f = fopen("ux0:data/zero3chs/rtdump", "r"))
        {
            fclose(f);
            remove("ux0:data/zero3chs/rtdump");
            g_dump = fopen("ux0:data/zero3chs/rtdump_out.txt", "w");
        }
    }
}

#include "vita_impl_names.h"   // first: this file implements the VitaImpl_* side
// vitaGL 3D path for ReiPan: the SGD mesh stream (rooms, characters, props),
// clip-space triangles and effect billboards.
//
// Conventions, as the desktop renderer (reipan_renderer.cpp) has them:
//   * Matrices are row-major for row vectors, p' = p * M.  The MVP of a mesh
//     is local_world * view * projection; its four rows go to the shader as
//     four vectors, so no CG/GL matrix-layout question arises.
//   * Clip space is symmetric (near -w, far +w), which is GL's own, so clip
//     z needs none of the rebuilding the desktop's D3D-style depth does.
//   * Vertex colour is a GS modulate factor: RGB 0..2 (1.0 = 0x80), alpha
//     0..1.  The fragment stage multiplies the texel by it and clamps -- the
//     reason these draws use shaders and not the fixed-function pipeline.
//   * GS fog is evaluated per fragment from the clip w:
//     F = clamp(FA + FB / w, fMin, fMax), C = lerp(FOGCOL, C, F).
//
// Shaders are CG, compiled on the Vita at first use; that needs
// ur0:data/libshacccg.suprx.  Without it 3D is skipped and the log says so.
// They must be created as GL_CG_*_SHADER_EXT: vitaGL treats a plain
// GL_VERTEX_SHADER / GL_FRAGMENT_SHADER as GLSL, defers its compile to
// glLinkProgram and runs it through its GLSL translator -- CG source there
// crashed inside sceGxm during the link.
//
// Draws go to the GPU immediately rather than being queued, which keeps them
// in the order the game issues them relative to the 2D draws.

#include <vitaGL.h>
#include "vita_glrt.h"
#include "vita_draw3d_rt.h"
#include <vitashark.h>

#include <SDL3/SDL_log.h>
#include <SDL3/SDL_timer.h>

#include <algorithm>
#include <cstddef>
#include <cmath>
#include <cstring>
#include <unordered_map>
#include <vector>

#include "reipan/rendering/reipan_renderer.h"

#include "vita_api_ext.h"
#include "vita_renderer_internal.h"

namespace
{
// ── shaders ────────────────────────────────────────────────────────────────
const char kVertexShader[] =
    "void main(\n"
    "    float4 aPos,\n"
    "    float2 aUV,\n"
    "    float4 aCol,\n"
    "    uniform float4 uM0,\n"
    "    uniform float4 uM1,\n"
    "    uniform float4 uM2,\n"
    "    uniform float4 uM3,\n"
    "    float4 out vPos : POSITION,\n"
    "    float2 out vUV : TEXCOORD0,\n"
    "    float4 out vCol : TEXCOORD1,\n"
    "    float out vW : TEXCOORD2)\n"
    "{\n"
    "    float4 p = aPos.x * uM0 + aPos.y * uM1 + aPos.z * uM2 + aPos.w * uM3;\n"
    "    vPos = p;\n"
    "    vUV = aUV;\n"
    "    vCol = aCol;\n"
    "    vW = p.w;\n"
    "}\n";

// uAlphaTest: x = GS ATST (-1 when the test is off), y = AREF / 128,
//             z = FIX blend weight folded into the output alpha.
// uFog:       fMin, fMax, FA, FB (all /255).  uFogColor: rgb, w = enabled.
const char kFragmentShader[] =
    "float4 main(\n"
    "    float2 vUV : TEXCOORD0,\n"
    "    float4 vCol : TEXCOORD1,\n"
    "    float vW : TEXCOORD2,\n"
    "    uniform sampler2D uTex,\n"
    "    uniform float4 uFog,\n"
    "    uniform float4 uFogColor,\n"
    "    uniform float4 uAlphaTest) : COLOR\n"
    "{\n"
    "    float4 c = tex2D(uTex, vUV) * vCol;\n"
    "    c.rgb = saturate(c.rgb);\n"
    "    float a = c.a;\n"
    "    float f = uAlphaTest.x;\n"
    "    float r = uAlphaTest.y;\n"
    "    if (f > -0.5) {\n"
    "        bool keep;\n"
    "        if (f < 0.5) keep = false;\n"
    "        else if (f < 1.5) keep = true;\n"
    "        else if (f < 2.5) keep = a < r;\n"
    "        else if (f < 3.5) keep = a <= r;\n"
    "        else if (f < 4.5) keep = abs(a - r) < 0.004;\n"
    "        else if (f < 5.5) keep = a >= r;\n"
    "        else if (f < 6.5) keep = a > r;\n"
    "        else keep = abs(a - r) >= 0.004;\n"
    "        if (!keep) discard;\n"
    "    }\n"
    "    if (a <= 0.0) discard;\n"
    "    if (uFogColor.w > 0.0) {\n"
    "        float fogf = floor((uFog.z + uFog.w / max(vW, 0.000001)) * 255.0) * (1.0 / 255.0);\n"
    "        fogf = clamp(fogf, uFog.x, uFog.y);\n"
    "        c.rgb = lerp(uFogColor.rgb, c.rgb, fogf);\n"
    "    }\n"
    "    c.a = saturate(a * uAlphaTest.z);\n"
    "    return c;\n"
    "}\n";

// Used only if the shader above does not compile on the device: no GS alpha
// test, no fog, but the scene still appears.  The log says which one is live.
const char kFragmentShaderSimple[] =
    "float4 main(\n"
    "    float2 vUV : TEXCOORD0,\n"
    "    float4 vCol : TEXCOORD1,\n"
    "    uniform sampler2D uTex,\n"
    "    uniform float4 uAlphaTest) : COLOR\n"
    "{\n"
    "    float4 c = tex2D(uTex, vUV) * vCol;\n"
    "    c.rgb = saturate(c.rgb);\n"
    "    if (c.a <= 0.0) discard;\n"
    "    c.a = saturate(c.a * uAlphaTest.z);\n"
    "    return c;\n"
    "}\n";


// The VU1's lighting kernels (reipan_vu1_lighting.hlsli: directional,
// CalcIntens, CalcPoint) per vertex on the GPU -- the same arithmetic the CPU
// pass gra3dCalcVu1VertexColor() does, which the engine skips when the
// lighting mode hands the terms to the renderer.  aCol carries the seed (the
// baked prelight, black for a runtime mesh) as a modulate factor and the
// unlit alpha.  uW0..3 are the local->world rows; uL is PackLights()'s layout.
const char kLitVertexShader[] = R"CG(
void main(
    float4 aPos,
    float2 aUV,
    float4 aCol,
    float4 aNrm,
    uniform float4 uM0,
    uniform float4 uM1,
    uniform float4 uM2,
    uniform float4 uM3,
    uniform float4 uW0,
    uniform float4 uW1,
    uniform float4 uW2,
    uniform float4 uW3,
    uniform float4 uL[50],
    float4 out vPos : POSITION,
    float2 out vUV : TEXCOORD0,
    float4 out vCol : TEXCOORD1,
    float out vW : TEXCOORD2)
{
    float4 p = aPos.x * uM0 + aPos.y * uM1 + aPos.z * uM2 + aPos.w * uM3;
    vPos = p;
    vUV = aUV;
    vW = p.w;

    float3 P = (aPos.x * uW0 + aPos.y * uW1 + aPos.z * uW2 + uW3).xyz;
    float3 N = aNrm.x * uW0.xyz + aNrm.y * uW1.xyz + aNrm.z * uW2.xyz;
    N = N * rsqrt(max(dot(N, N), 1e-20));

    float4 info = uL[0];
    float4 amb = uL[1];
    float3 result = aCol.rgb * 128.0;
    if (info.x > 0.5)
    {
        float3 nd = float3(dot(uL[2].xyz, N), dot(uL[3].xyz, N), dot(uL[4].xyz, N));
        float3 ns = float3(dot(uL[5].xyz, N), dot(uL[6].xyz, N), dot(uL[7].xyz, N));
        nd = max(nd, float3(0.0, 0.0, 0.0));
        ns = max(ns, float3(0.0, 0.0, 0.0));
        ns = ns * ns;
        ns = ns * ns;
        ns = ns * ns;
        result += amb.xyz;
        result += uL[8].rgb * nd.x + uL[9].rgb * nd.y + uL[10].rgb * nd.z;
        result += uL[11].rgb * ns.x + uL[12].rgb * ns.y + uL[13].rgb * ns.z;
    }
    for (int i = 0; i < 4; i++)
    {
        if (i >= info.y)
            break;
        int b = 14 + i * 5;
        float3 L = uL[b].xyz - P;
        float len2 = dot(L, L);
        if (len2 > 0.0)
        {
            float inv = 1.0 / len2;
            float4 prm = uL[b + 4];
            float coneDot = max(dot(uL[b + 1].xyz, L), 0.0);
            float cone = max(coneDot * coneDot * inv - prm.y, 0.0) * prm.z;
            float c = min(max(dot(N, L), 0.0) * prm.x * inv, 1.0);
            result += uL[b + 2].rgb * (c * cone);
            float e = c * c;
            e = e * e;
            e = e * e;
            result += uL[b + 3].rgb * (cone * e);
        }
    }
    for (int j = 0; j < 4; j++)
    {
        if (j >= info.z)
            break;
        int b = 34 + j * 4;
        float3 L = uL[b].xyz - P;
        float len2 = dot(L, L);
        if (len2 > 0.0)
        {
            float inv = 1.0 / len2;
            float4 prm = uL[b + 3];
            float3 Ld = L;
            if (prm.y > 0.5)
                Ld.y = uL[b - 4].y - P.y;   // CalcPoint's lane-2 ROM bug
            float c = min(max(dot(N, Ld), 0.0) * prm.x * inv, 1.0);
            result += uL[b + 1].rgb * c;
            float e = c * c;
            e = e * e;
            result += uL[b + 2].rgb * e;
        }
    }
    result = clamp(result, float3(0.0, 0.0, 0.0), amb.www);
    vCol = float4(result * (1.0 / 128.0), aCol.a);
    if (info.w > 0.5)
        vCol = float4(abs(N), 1.0);   // debug 1024: the world normal
}
)CG";

enum
{
    kAttrPos = 0,
    kAttrUV = 1,
    kAttrCol = 2,
    kAttrNrm = 3
};

// uL in kLitVertexShader: [0] (directional on, spot lanes, point lanes),
// [1] ambient, [2..13] the directional block, [14 + 5i] spot lane i
// (position, direction, diffuse, specular, params), [34 + 4i] point lane i.
// Four lanes of each: the Vita keeps the three _SelectLightByType() picks
// (reipan_graph3d.cpp), and vitaGL copies the whole array every draw.
// (position, diffuse, specular, (bTimes, lane-2 bug flag)).
constexpr int kLitLanes = 4;
constexpr int kLightVec4 = 14 + kLitLanes * 5 + kLitLanes * 4;

// The locations, shared with the render thread (vita_draw3d_rt.h).
using Program = Vita3DProgram;
static_assert(kAttrNrm == kVitaAttrNrm && kLightVec4 == kVitaLightVec4, "vita_draw3d_rt.h");
Program g_prog;
Program g_lit;              // kLitVertexShader + the same fragment stage
bool g_lit_ok = false;
GLuint g_cur_program = 0;
bool g_setup_lit = false;   // the last SetupDraw3D chose g_lit
float g_lit_cache[kLightVec4 * 4];
bool g_lit_cache_valid = false;
int g_lighting_mode = REIPAN_LIGHTING_FRAGMENT_ALL;
bool g_prog_tried = false;
bool g_prog_ok = false;
bool g_in_3d = false;
GLuint g_white = 0;

// The Cg compiler's own messages; vitaGL's info log comes back empty.
void SharkLog(const char *msg, shark_log_level level, int line)
{
    static const char *const kLevel[] = {"info", "warning", "error"};
    int idx = (int)level;
    if (idx < 0 || idx > 2)
    {
        idx = 2;
    }
    SDL_Log("vita3d: cg %s (line %d): %s", kLevel[idx], line, msg != nullptr ? msg : "");
}

GLuint Compile(GLenum type, const char *source, const char *what)
{
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    GLint ok = GL_FALSE;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (ok != GL_TRUE)
    {
        char log[1024] = {};
        glGetShaderInfoLog(shader, sizeof(log) - 1, nullptr, log);
        SDL_Log("vita3d: %s shader did not compile (is ur0:data/libshacccg.suprx "
                "installed?): %s", what, log);
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

bool EnsureProgram()
{
    if (g_prog_tried)
    {
        return g_prog_ok;
    }
    g_prog_tried = true;
    shark_install_log_cb(SharkLog);

    const GLuint vs = Compile(GL_CG_VERTEX_SHADER_EXT, kVertexShader, "vertex");
    const char *fs_source = kFragmentShader;
    GLuint fs = vs != 0 ? Compile(GL_CG_FRAGMENT_SHADER_EXT, kFragmentShader, "fragment") : 0;
    if (vs != 0 && fs == 0)
    {
        fs_source = kFragmentShaderSimple;
        fs = Compile(GL_CG_FRAGMENT_SHADER_EXT, kFragmentShaderSimple, "simple fragment");
        if (fs != 0)
        {
            SDL_Log("vita3d: using the simple fragment shader (no GS alpha test, no fog)");
        }
    }
    if (vs == 0 || fs == 0)
    {
        SDL_Log("vita3d: 3D drawing is off");
        return false;
    }

    Program p;
    p.program = glCreateProgram();
    glAttachShader(p.program, vs);
    glAttachShader(p.program, fs);
    glBindAttribLocation(p.program, kAttrPos, "aPos");
    glBindAttribLocation(p.program, kAttrUV, "aUV");
    glBindAttribLocation(p.program, kAttrCol, "aCol");
    glLinkProgram(p.program);
    GLint linked = GL_FALSE;
    glGetProgramiv(p.program, GL_LINK_STATUS, &linked);
    if (linked != GL_TRUE)
    {
        SDL_Log("vita3d: shader program did not link; 3D drawing is off");
        return false;
    }
    p.attr_pos = glGetAttribLocation(p.program, "aPos");
    p.attr_uv = glGetAttribLocation(p.program, "aUV");
    p.attr_col = glGetAttribLocation(p.program, "aCol");
    const char *rows[4] = {"uM0", "uM1", "uM2", "uM3"};
    for (int i = 0; i < 4; i++)
    {
        p.u_m[i] = glGetUniformLocation(p.program, rows[i]);
    }
    p.u_tex = glGetUniformLocation(p.program, "uTex");
    p.u_fog = glGetUniformLocation(p.program, "uFog");
    p.u_fog_color = glGetUniformLocation(p.program, "uFogColor");
    p.u_alpha_test = glGetUniformLocation(p.program, "uAlphaTest");
    SDL_Log("vita3d: shaders ready (attr %d %d %d, uniforms %d %d %d %d / %d %d %d %d)",
            p.attr_pos, p.attr_uv, p.attr_col, p.u_m[0], p.u_m[1], p.u_m[2], p.u_m[3],
            p.u_tex, p.u_fog, p.u_fog_color, p.u_alpha_test);

    // Untextured draws sample one white texel.
    glGenTextures(1, &g_white);
    glBindTexture(GL_TEXTURE_2D, g_white);
    const unsigned char white[4 * 8 * 8] = {
#define W4 0xff, 0xff, 0xff, 0xff
#define W8 W4, W4, W4, W4, W4, W4, W4, W4
        W8, W8, W8, W8, W8, W8, W8, W8
#undef W8
#undef W4
    };
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, white);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

    g_prog = p;
    g_prog_ok = true;

    // The GPU-lit variant.  Without it the lighting mode reports VERTEX and
    // the CPU lights every vertex, as before.
    const GLuint lvs = Compile(GL_CG_VERTEX_SHADER_EXT, kLitVertexShader, "lit vertex");
    const GLuint lfs = lvs != 0 ? Compile(GL_CG_FRAGMENT_SHADER_EXT, fs_source, "lit fragment") : 0;
    if (lvs != 0 && lfs != 0)
    {
        Program l;
        l.program = glCreateProgram();
        glAttachShader(l.program, lvs);
        glAttachShader(l.program, lfs);
        glBindAttribLocation(l.program, kAttrPos, "aPos");
        glBindAttribLocation(l.program, kAttrUV, "aUV");
        glBindAttribLocation(l.program, kAttrCol, "aCol");
        glBindAttribLocation(l.program, kAttrNrm, "aNrm");
        glLinkProgram(l.program);
        GLint lok = GL_FALSE;
        glGetProgramiv(l.program, GL_LINK_STATUS, &lok);
        if (lok == GL_TRUE)
        {
            const char *lrows[4] = {"uM0", "uM1", "uM2", "uM3"};
            const char *wrows[4] = {"uW0", "uW1", "uW2", "uW3"};
            for (int i = 0; i < 4; i++)
            {
                l.u_m[i] = glGetUniformLocation(l.program, lrows[i]);
                l.u_w[i] = glGetUniformLocation(l.program, wrows[i]);
            }
            l.u_tex = glGetUniformLocation(l.program, "uTex");
            l.u_fog = glGetUniformLocation(l.program, "uFog");
            l.u_fog_color = glGetUniformLocation(l.program, "uFogColor");
            l.u_alpha_test = glGetUniformLocation(l.program, "uAlphaTest");
            l.u_l = glGetUniformLocation(l.program, "uL");
            g_lit = l;
            g_lit_ok = l.u_l >= 0 && l.u_w[3] >= 0;
            SDL_Log("vita3d: lit attrs pos %d uv %d col %d nrm %d, uL %d",
                    glGetAttribLocation(l.program, "aPos"), glGetAttribLocation(l.program, "aUV"),
                    glGetAttribLocation(l.program, "aCol"), glGetAttribLocation(l.program, "aNrm"),
                    (int)l.u_l);
        }
    }
    SDL_Log("vita3d: GPU vertex lighting %s", g_lit_ok ? "ready" : "unavailable, the CPU lights");
    return true;
}

// ── GS / camera state ──────────────────────────────────────────────────────
float g_view[16];
float g_projection[16];
float g_view_projection[16];
bool g_camera_valid = false;

bool g_depth_write = true;     // ZBUF.ZMSK clear
float g_fog[4] = {0, 1, 0, 0}; // fMin, fMax, FA, FB  (/255)
float g_fog_color[4] = {0, 0, 0, 0};

int g_shadow_caster_depth = 0;

const float kIdentity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};

void MulRowMajor(float *out, const float *a, const float *b)
{
    float r[16];
    for (int row = 0; row < 4; row++)
    {
        for (int col = 0; col < 4; col++)
        {
            r[row * 4 + col] = a[row * 4 + 0] * b[0 * 4 + col] +
                               a[row * 4 + 1] * b[1 * 4 + col] +
                               a[row * 4 + 2] * b[2 * 4 + col] +
                               a[row * 4 + 3] * b[3 * 4 + col];
        }
    }
    std::memcpy(out, r, sizeof(r));
}

bool Finite16(const float *m)
{
    for (int i = 0; i < 16; i++)
    {
        if (!std::isfinite(m[i]))
        {
            return false;
        }
    }
    return true;
}

// ── one draw ───────────────────────────────────────────────────────────────
struct V3
{
    float pos[4];
    float uv[2];
    float col[4];
    // World-lit draws only.  Interleaved: a separate client array for it
    // came out of vitaGL as noise (characters lit in patches).
    float nrm[3];
};

struct DrawParams
{
    sceGsTex0 tex0;
    bool has_tex0 = false;
    const void *texture = nullptr;   // ReiPan_RendererResolveTexture handle
    float mvp[16];
    bool depth_test = true;
    bool depth_write = true;
    bool repeat_uv = true;
    bool fog = false;
    // Meshes cull back faces, as VU1 did per mesh and the desktop does; quads
    // and pre-clipped triangles never do.
    bool cull = false;
    // Depth-only fill (ReiPan_RendererClearMirrorDepth): Z test ALWAYS, no
    // colour, no alpha test.
    bool depth_only = false;
    // Non-NULL: the GPU-lit program, with world the local->world rows.
    const ReiPanLightState *lights = nullptr;
    float world[16];
};

void PackLights(const ReiPanLightState &s, float *out)
{
    std::memset(out, 0, sizeof(float) * 4 * kLightVec4);
    const int terms = s.config[2];
    const int ns = ((terms & REIPAN_VU1_TERM_SPOT) != 0 && (s.config[0] & 1) != 0)
                       ? std::clamp(s.counts[0], 0, std::min(kLitLanes, (int)REIPAN_VU1_MAX_LANES)) : 0;
    const int np = ((terms & REIPAN_VU1_TERM_POINT) != 0 && (s.config[0] & 2) != 0)
                       ? std::clamp(s.counts[1], 0, std::min(kLitLanes, (int)REIPAN_VU1_MAX_LANES)) : 0;
    out[0] = (terms & REIPAN_VU1_TERM_DIRECTIONAL) != 0 ? 1.0f : 0.0f;
    out[1] = (float)ns;
    out[2] = (float)np;
    out[3] = (g_vita_dbg & 1024u) != 0 ? 1.0f : 0.0f;
    std::memcpy(out + 1 * 4, s.ambient, 16);
    for (int k = 0; k < 3; k++)
    {
        std::memcpy(out + (2 + k) * 4, s.directional_diffuse_dir[k], 16);
        std::memcpy(out + (5 + k) * 4, s.directional_specular_dir[k], 16);
        std::memcpy(out + (8 + k) * 4, s.directional_diffuse[k], 16);
        std::memcpy(out + (11 + k) * 4, s.directional_specular[k], 16);
    }
    for (int i = 0; i < ns; i++)
    {
        float *v = out + (14 + i * 5) * 4;
        std::memcpy(v + 0, s.spot_position[i], 16);
        std::memcpy(v + 4, s.spot_direction[i], 16);
        std::memcpy(v + 8, s.spot_diffuse[i], 16);
        std::memcpy(v + 12, s.spot_specular[i], 16);
        std::memcpy(v + 16, s.spot_params[i], 16);
    }
    for (int i = 0; i < np; i++)
    {
        float *v = out + (14 + kLitLanes * 5 + i * 4) * 4;
        std::memcpy(v + 0, s.point_position[i], 16);
        std::memcpy(v + 4, s.point_diffuse[i], 16);
        std::memcpy(v + 8, s.point_specular[i], 16);
        v[12] = s.point_params[i][0];
        v[13] = (i % 3) == 2 ? 1.0f : 0.0f;
    }
}

// gra3dMirror.c draws the reflected pass with the winding flipped.
bool g_mirror_winding = false;

// Everything a 3D draw sets except its vertices.
uint32_t g_mirror_draws = 0;

// Whether the 3D path still holds GL as its last draw left it.  The render
// thread keeps the record of what that was (vita_draw3d_rt.cpp); this side
// only says when it no longer holds: everything that leaves the 3D path goes
// through VitaEnd3D().
struct Gl3DState
{
    bool valid = false;
};
Gl3DState g_gl3d;

void Invalidate3DState()
{
    g_gl3d.valid = false;
    VitaInvalidate3DGlState();
}

// What SetupDraw3D() decided, for the caller's packet (EmitSetup()).
Vita3DSetup g_setup;
float g_setup_lights[kLightVec4 * 4];

// The light image changed but its packet was dropped: send it again next time.
void ForgetLights()
{
    g_lit_cache_valid = false;
}

bool SetupDraw3D(const DrawParams &d)
{
    struct SetupTimer
    {
        uint64_t t = VitaPerfNow();
        ~SetupTimer() { g_vita_perf.setup3d_ticks += VitaPerfNow() - t; }
    } setup_timer;
    if (!EnsureProgram())
    {
        return false;
    }
    if (g_mirror_winding)
    {
        g_mirror_draws++;
        if ((g_vita_dbg & 128u) != 0)
            return false;
    }
    // Texture first: resolving may upload and bind other textures, or copy
    // the frame (which leaves the 3D program).
    int tw = 0;
    int th = 0;
    GLuint tex = 0;
    bool clamp_only = false;
    const uint64_t t_tex = VitaPerfNow();
    if (d.texture != nullptr)
    {
        ++g_vita_perf.tex3d_handle;
        tex = VitaTextureFromHandle(d.texture);
    }
    else if (d.has_tex0)
    {
        ++g_vita_perf.tex3d_tex0;
        tex = VitaResolveTexture(&d.tex0, &tw, &th, &clamp_only);
    }
    g_vita_perf.setup_tex_ticks += VitaPerfNow() - t_tex;

    // Nothing of it can land on screen: decide before anything is recorded.
    int box[4] = {0, 0, 0, 0};
    const bool scissor_on = VitaChooseGsScissor(box);
    if (VitaScissorEmpty())
    {
        return false;
    }

    const bool lit = d.lights != nullptr && g_lit_ok;
    const Program &P = lit ? g_lit : g_prog;
    g_setup_lit = lit;
    if (!g_in_3d || g_cur_program != P.program)
    {
        glUseProgram(P.program);
        if (!g_in_3d)
        {
            Invalidate3DState();
            glDisable(GL_ALPHA_TEST);
            glDisable(GL_TEXTURE_2D);
        }
        g_in_3d = true;
        g_cur_program = P.program;
    }
    if ((g_vita_dbg & 32768u) != 0)
    {
        Invalidate3DState();   // A/B: set everything, every draw
    }
    Vita3DSetup &s = g_setup;
    uint32_t flags = 0;
    if (!g_gl3d.valid)
    {
        VitaBegin3D();
        flags |= kV3dInvalidate;
        g_gl3d.valid = true;
    }

    unsigned eq = 0, bsrc = 0, bdst = 0;
    const float alpha_scale = VitaChooseGsBlend(&eq, &bsrc, &bdst);
    s.blend_eq = eq;
    s.blend_src = bsrc;
    s.blend_dst = bdst;
    if (scissor_on)
        flags |= kV3dScissorOn;
    std::memcpy(s.box, box, sizeof(box));

    // Reversed Z, as on the desktop: the projection puts a constant in z, so
    // nearer is larger, the buffer clears to 0 and meshes test GEQUAL (the
    // engine's own ZTST).  LEQUAL let far walls hide everything in front of
    // them -- characters, the grave mound.
    const bool depth_on = d.depth_only || (d.depth_test && (g_vita_dbg & 32u) == 0);
    s.depth_func = d.depth_only ? GL_ALWAYS : GL_GEQUAL;
    if (depth_on)
        flags |= kV3dDepthOn;
    if (d.depth_write)
        flags |= kV3dDepthMask;
    if (!d.depth_only)
        flags |= kV3dColourOn;
    const bool cull_on = d.cull && (g_vita_dbg & 64u) == 0;
    if (cull_on)
        flags |= kV3dCullOn;
    if (g_mirror_winding)
        flags |= kV3dFrontCW;

    struct UniTimer
    {
        uint64_t t = VitaPerfNow();
        ~UniTimer() { g_vita_perf.setup_uni_ticks += VitaPerfNow() - t; }
    } uni_timer;
    s.prog = &P;
    s.tex = tex != 0 ? tex : g_white;
    /* REPEAT on a texture whose size is not a power of two (a screen capture,
     * 777x544 or 388x544) is not something the Vita's GPU can sample: the
     * ghosts' effects draw meshes over the captured frame, and the GPU
     * crashed on the first one.  Vita3K samples it anyway. */
    if (clamp_only && d.repeat_uv && tex != 0)
    {
        ++g_census.npot3d;
        static int logged = 0;
        if (logged < 20)
        {
            logged++;
            SDL_Log("3d: mesh samples a capture/NPOT texture %dx%d (TBP0 %04x): clamped",
                    tw, th, (unsigned)d.tex0.TBP0);
        }
    }
    s.wrap = (d.repeat_uv && (!clamp_only || (g_vita_dbg & 2097152u) != 0)) ? GL_REPEAT
                                                                            : GL_CLAMP_TO_EDGE;
    std::memcpy(s.mvp, d.mvp, sizeof(s.mvp));
    if (lit)
    {
        flags |= kV3dLit;
        std::memcpy(s.world, d.world, sizeof(s.world));
        // Most draws of a frame share one light image; vitaGL keeps a
        // program's uniforms, so only a change is sent.
        PackLights(*d.lights, g_setup_lights);
        if (!g_lit_cache_valid ||
            std::memcmp(g_setup_lights, g_lit_cache, sizeof(g_setup_lights)) != 0)
        {
            flags |= kV3dLights;
            std::memcpy(g_lit_cache, g_setup_lights, sizeof(g_setup_lights));
            g_lit_cache_valid = true;
        }
        ++g_vita_perf.lit_draws;
    }

    const unsigned long long test = VitaGsTestRegister();
    s.alpha_test[0] = -1.0f;
    s.alpha_test[1] = 0.0f;
    s.alpha_test[2] = alpha_scale;
    s.alpha_test[3] = 0.0f;
    if ((test & 1) != 0 && !d.depth_only)
    {
        s.alpha_test[0] = (float)((test >> 1) & 7);
        s.alpha_test[1] = (float)((test >> 4) & 0xff) / 128.0f;
    }
    std::memcpy(s.fog, g_fog, sizeof(s.fog));
    s.fog_color[0] = g_fog_color[0];
    s.fog_color[1] = g_fog_color[1];
    s.fog_color[2] = g_fog_color[2];
    s.fog_color[3] = d.fog ? g_fog_color[3] : 0.0f;
    s.flags = flags;
    if (g_vtrace > 0)
    {
        SDL_Log("T 3d tex %u %dx%d np %d lit %d z %d w %d donly %d cull %d test %llx "
                "blend %x %x %x sc %d mir %d",
                tex, tw, th, clamp_only ? 1 : 0, lit ? 1 : 0, depth_on ? 1 : 0,
                d.depth_write ? 1 : 0, d.depth_only ? 1 : 0, cull_on ? 1 : 0,
                (unsigned long long)(test & 0xffff), eq, bsrc, bdst, scissor_on ? 1 : 0,
                g_mirror_winding ? 1 : 0);
    }

    return true;
}

// Starts the packet of the draw SetupDraw3D() just decided: Vita3DSetup, then
// header (hdr_bytes of it), then the light image if it changed, then
// data_bytes for the caller to fill.  Returns where those start; the caller
// fills them and calls VitaRtCallEnd() (or VitaRtCallCancel() and
// ForgetLights()).
unsigned char *EmitSetup(VitaRtFn fn, const void *hdr, size_t hdr_bytes, size_t data_bytes,
                         unsigned call_flags)
{
    const size_t lights = (g_setup.flags & kV3dLights) != 0 ? sizeof(g_setup_lights) : 0;
    auto *p = static_cast<unsigned char *>(
        VitaRtCallBegin(fn, sizeof(Vita3DSetup) + hdr_bytes + lights + data_bytes, call_flags));
    std::memcpy(p, &g_setup, sizeof(Vita3DSetup));
    p += sizeof(Vita3DSetup);
    if (hdr_bytes != 0)
    {
        std::memcpy(p, hdr, hdr_bytes);
        p += hdr_bytes;
    }
    if (lights != 0)
    {
        std::memcpy(p, g_setup_lights, lights);
        p += lights;
    }
    return p;
}

void Draw3D(const DrawParams &d, const V3 *v, int count)
{
    count -= count % 3;   // a partial triangle is not something to give the GPU
    if (count < 3)
    {
        return;
    }
    const uint64_t start = VitaPerfNow();
    if (!SetupDraw3D(d))
    {
        return;
    }
    EmitSetup(VitaRt3DSetupOnly, nullptr, 0, 0, 0);
    VitaRtCallEnd();

    glEnableVertexAttribArray(g_prog.attr_pos);
    glEnableVertexAttribArray(g_prog.attr_uv);
    glEnableVertexAttribArray(g_prog.attr_col);
    glVertexAttribPointer(g_prog.attr_pos, 4, GL_FLOAT, GL_FALSE, sizeof(V3), &v[0].pos);
    glVertexAttribPointer(g_prog.attr_uv, 2, GL_FLOAT, GL_FALSE, sizeof(V3), &v[0].uv);
    glVertexAttribPointer(g_prog.attr_col, 4, GL_FLOAT, GL_FALSE, sizeof(V3), &v[0].col);
    const bool with_normals = g_setup_lit;
    if (with_normals)
    {
        glEnableVertexAttribArray(kAttrNrm);
        glVertexAttribPointer(kAttrNrm, 3, GL_FLOAT, GL_FALSE, sizeof(V3), &v[0].nrm);
    }
    VTRACE("T  s n%d", count);
    const uint64_t draw_start = VitaPerfNow();
    glDrawArrays(GL_TRIANGLES, 0, count);
    g_vita_perf.drawcall_ticks += VitaPerfNow() - draw_start;
    if (with_normals)
    {
        glDisableVertexAttribArray(kAttrNrm);
    }
    glDisableVertexAttribArray(g_prog.attr_pos);
    glDisableVertexAttribArray(g_prog.attr_uv);
    glDisableVertexAttribArray(g_prog.attr_col);

    ++g_vita_perf.draws3d;
    ++g_census.str;
    g_census.str_n = std::max(g_census.str_n, (uint32_t)count);
    g_vita_perf.tris3d += (uint32_t)(count / 3);
    g_vita_perf.draw3d_ticks += VitaPerfNow() - start;
}

// ── effect quads, merged ───────────────────────────────────────────────────
// The effects send their quads one at a time -- the pause menu ~900 a frame,
// all with one texture and one blend -- and each was a draw of its own: a
// setup packet, attribute pointers and a draw call, which is most of what the
// menu cost.  A quad whose setup is the one before it joins that draw instead.
// The merged draw is held back (g_vita_rt_pending) and goes out before any
// other GL call is recorded (VITA_RT_FLUSH_PENDING in every rt_* call), so the
// order of everything else stays as it was.
struct ClipBatch
{
    Vita3DSetup setup;
    std::vector<V3> v;
    unsigned quads = 0;
};
ClipBatch g_cb;
bool g_cb_open = false;
bool g_cb_flushing = false;
uint32_t g_cb_merged = 0;     // draws saved, for the perf line

constexpr uint32_t kV3dKeyIgnore = kV3dInvalidate | kV3dLights;

bool SameSetup(const Vita3DSetup &a, const Vita3DSetup &b)
{
    if ((a.flags & ~kV3dKeyIgnore) != (b.flags & ~kV3dKeyIgnore))
        return false;
    // Everything after flags; world only matters to the lit program.
    if (a.prog != b.prog || a.tex != b.tex || a.wrap != b.wrap || a.depth_func != b.depth_func ||
        a.blend_eq != b.blend_eq || a.blend_src != b.blend_src || a.blend_dst != b.blend_dst)
        return false;
    if (std::memcmp(a.box, b.box, sizeof(a.box)) != 0 ||
        std::memcmp(a.mvp, b.mvp, sizeof(a.mvp)) != 0 ||
        std::memcmp(a.alpha_test, b.alpha_test, sizeof(a.alpha_test)) != 0 ||
        std::memcmp(a.fog, b.fog, sizeof(a.fog)) != 0 ||
        std::memcmp(a.fog_color, b.fog_color, sizeof(a.fog_color)) != 0)
        return false;
    return (a.flags & kV3dLit) == 0 || std::memcmp(a.world, b.world, sizeof(a.world)) == 0;
}

void FlushClipBatch()
{
    if (!g_cb_open || g_cb_flushing)
        return;
    g_cb_open = false;
    g_cb_flushing = true;
    const Vita3DSetup saved = g_setup;
    g_setup = g_cb.setup;
    g_setup.flags &= ~kV3dLights;   // unlit: no light image follows
    EmitSetup(VitaRt3DSetupOnly, nullptr, 0, 0, 0);
    VitaRtCallEnd();
    const V3 *v = g_cb.v.data();
    const int count = (int)g_cb.v.size();
    glEnableVertexAttribArray(g_prog.attr_pos);
    glEnableVertexAttribArray(g_prog.attr_uv);
    glEnableVertexAttribArray(g_prog.attr_col);
    glVertexAttribPointer(g_prog.attr_pos, 4, GL_FLOAT, GL_FALSE, sizeof(V3), &v[0].pos);
    glVertexAttribPointer(g_prog.attr_uv, 2, GL_FLOAT, GL_FALSE, sizeof(V3), &v[0].uv);
    glVertexAttribPointer(g_prog.attr_col, 4, GL_FLOAT, GL_FALSE, sizeof(V3), &v[0].col);
    VTRACE("T  s n%d (%u merged)", count, g_cb.quads);
    const uint64_t draw_start = VitaPerfNow();
    glDrawArrays(GL_TRIANGLES, 0, count);
    g_vita_perf.drawcall_ticks += VitaPerfNow() - draw_start;
    glDisableVertexAttribArray(g_prog.attr_pos);
    glDisableVertexAttribArray(g_prog.attr_uv);
    glDisableVertexAttribArray(g_prog.attr_col);
    g_setup = saved;
    ++g_vita_perf.draws3d;
    ++g_census.str;
    g_census.str_n = std::max(g_census.str_n, (uint32_t)count);
    g_vita_perf.tris3d += (uint32_t)(count / 3);
    g_cb.v.clear();
    g_cb.quads = 0;
    g_cb_flushing = false;
}

// Draw3D() for an effect quad: merged into the held-back draw when it can be.
void DrawClipMerged(const DrawParams &d, const V3 *v, int count)
{
    count -= count % 3;
    if (count < 3)
        return;
    // Only with the render thread recording (its calls are what flush), and
    // debug bit 67108864 turns it off.
    if (!VitaRtActive() || (g_vita_dbg & 67108864u) != 0)
    {
        VITA_RT_FLUSH_PENDING();
        Draw3D(d, v, count);
        return;
    }
    const uint64_t start = VitaPerfNow();
    // May record GL calls of its own (a texture, the program): those send
    // the held-back draw first.
    if (!SetupDraw3D(d))
        return;
    if (g_setup_lit)
    {
        VITA_RT_FLUSH_PENDING();
        Draw3D(d, v, count);
        return;
    }
    constexpr size_t kMaxVertices = 6 * 2048;
    if (g_cb_open && g_cb.v.size() + (size_t)count <= kMaxVertices &&
        SameSetup(g_setup, g_cb.setup))
    {
        g_cb.v.insert(g_cb.v.end(), v, v + count);
        ++g_cb.quads;
        ++g_cb_merged;
    }
    else
    {
        VITA_RT_FLUSH_PENDING();
        g_cb.setup = g_setup;
        g_cb.v.assign(v, v + count);
        g_cb.quads = 1;
        g_cb_open = true;
        g_vita_rt_pending = true;
    }
    g_vita_perf.draw3d_ticks += VitaPerfNow() - start;
}

// ── mesh stream ────────────────────────────────────────────────────────────
struct MeshStream
{
    unsigned int token = 0;
    DrawParams params;
    std::vector<V3> vertices;
    ReiPanLightState lights;
};
MeshStream g_stream;
unsigned int g_next_token = 1;

// Diagnostics for the streamed (character) path, logged with perf:.
struct StreamDiag
{
    uint32_t begins = 0, fail_shadow = 0, fail_other = 0, tris_in = 0, tris_bad = 0;
    uint32_t commits = 0, commit_tris = 0, textured = 0;
    // The biggest stream of the period.
    int big_count = 0;
    float big_clip[4] = {0, 0, 0, 0};
    float big_col[4] = {0, 0, 0, 0};
    float big_uv[2] = {0, 0};
    bool big_handle = false;
    bool big_tex0 = false;
    unsigned long long big_test = 0;
    float big_depth = 0;
};
StreamDiag g_sdiag;

float Clamp(float v, float lo, float hi, float fallback)
{
    return std::isfinite(v) ? std::min(hi, std::max(lo, v)) : fallback;
}
}  // namespace

void VitaFlushPendingDraws(void)
{
    g_vita_rt_pending = false;
    FlushClipBatch();
    Vita2DFlushPending();
}

uint32_t VitaTakeMergedDraws(void)
{
    const uint32_t n = g_cb_merged;
    g_cb_merged = 0;
    return n;
}

bool VitaGsDepthWrite(void)
{
    return g_depth_write;
}

void VitaEnd3D(void)
{
    if (!g_in_3d)
    {
        return;
    }
    glUseProgram(0);
    g_cur_program = 0;
    // A later glClear of the depth buffer needs writes enabled.
    glDepthMask(GL_TRUE);
    glDisable(GL_CULL_FACE);
    g_in_3d = false;
    Invalidate3DState();
}

// ── state ──────────────────────────────────────────────────────────────────

void ReiPan_RendererSet3DViewProjection(const float *view, const float *projection)
{
    if (view == nullptr || projection == nullptr)
    {
        return;
    }
    std::memcpy(g_view, view, sizeof(g_view));
    std::memcpy(g_projection, projection, sizeof(g_projection));
    MulRowMajor(g_view_projection, g_view, g_projection);
    g_camera_valid = true;
}

void ReiPan_RendererSetGsZbufRegister(unsigned long long zbuf)
{
    g_depth_write = ((zbuf >> 32) & 1u) == 0;
}

void ReiPan_RendererSetFog(int enable, float f_min, float f_max, float fa, float fb,
                           int r, int g, int b)
{
    if (!std::isfinite(f_min) || !std::isfinite(f_max) || !std::isfinite(fa) ||
        !std::isfinite(fb))
    {
        enable = 0;
    }
    const float s = 1.0f / 255.0f;
    g_fog[0] = f_min * s;
    g_fog[1] = f_max * s;
    g_fog[2] = fa * s;
    g_fog[3] = fb * s;
    g_fog_color[0] = (float)r * s;
    g_fog_color[1] = (float)g * s;
    g_fog_color[2] = (float)b * s;
    g_fog_color[3] = enable ? 1.0f : 0.0f;
}

// Shadow casters are drawn into the desktop's shadow map, never into the
// scene; there is no shadow map here yet, so they are not drawn at all.
void ReiPan_RendererShadowBeginCaster(void)
{
    g_shadow_caster_depth++;
}

void ReiPan_RendererShadowEndCaster(void)
{
    if (g_shadow_caster_depth > 0)
    {
        g_shadow_caster_depth--;
    }
}

// The cast shadow's receivers: room geometry drawn a second time so the
// silhouette can be projected onto it.  With no shadow map here that second
// copy is skipped -- drawn as ordinary geometry it doubled the room.
int g_shadow_receiver_depth = 0;

void ReiPan_RendererShadowBeginReceiver(void)
{
    g_shadow_receiver_depth++;
}

void ReiPan_RendererShadowEndReceiver(void)
{
    if (g_shadow_receiver_depth > 0)
    {
        g_shadow_receiver_depth--;
    }
}

// gra3dshadowDrawSGD() applies the light's camera for the caster pass and
// _DrawShadow() puts the game's back; on hardware a struct copy did it, here
// the view and projection live in the renderer.  Left unrestored, everything
// drawn after a shadow used the light's camera: a plane that followed Rei.
float g_saved_view[16];
float g_saved_projection[16];
bool g_saved_camera_valid = false;

void ReiPan_RendererShadowSaveCamera(void)
{
    g_saved_camera_valid = g_camera_valid;
    if (g_camera_valid)
    {
        std::memcpy(g_saved_view, g_view, sizeof(g_saved_view));
        std::memcpy(g_saved_projection, g_projection, sizeof(g_saved_projection));
    }
}

void ReiPan_RendererShadowRestoreCamera(void)
{
    if (g_saved_camera_valid)
    {
        ReiPan_RendererSet3DViewProjection(g_saved_view, g_saved_projection);
    }
}

void ReiPan_RendererShadowReset(void)
{
    g_shadow_caster_depth = 0;
    g_shadow_receiver_depth = 0;
}

// ── meshes ─────────────────────────────────────────────────────────────────

unsigned int ReiPan_RendererBeginMeshStream(const sceGsTex0 *tex0, int expected_vertex_count,
                                             const float *local_world,
                                             const ReiPanLightState *fragment_lights,
                                             const void *texture)
{
    g_sdiag.begins++;
    if (g_shadow_caster_depth > 0 || g_shadow_receiver_depth > 0)
    {
        g_sdiag.fail_shadow++;
        return 0;
    }
    if (expected_vertex_count <= 0 || (expected_vertex_count % 3) != 0 ||
        local_world == nullptr || !g_camera_valid || g_stream.token != 0)
    {
        g_sdiag.fail_other++;
        return 0;
    }

    MeshStream &s = g_stream;
    s.params = DrawParams{};
    if (tex0 != nullptr)
    {
        s.params.tex0 = *tex0;
        s.params.has_tex0 = true;
    }
    s.params.texture = texture;
    MulRowMajor(s.params.mvp, local_world, g_view_projection);
    if (!Finite16(s.params.mvp))
    {
        return 0;
    }
    s.params.depth_test = true;
    s.params.cull = true;
    s.params.depth_write = g_depth_write;
    s.params.repeat_uv = true;
    s.params.fog = true;
    s.vertices.clear();
    s.vertices.reserve((size_t)expected_vertex_count);
    if (fragment_lights != nullptr)
    {
        s.lights = *fragment_lights;
        s.params.lights = &s.lights;
        std::memcpy(s.params.world, local_world, sizeof(s.params.world));
    }

    do
    {
        s.token = g_next_token++;
    } while (s.token == 0);
    return s.token;
}

void ReiPan_RendererAppendMeshTriangle(unsigned int stream, const ReiPanMeshVertexInput vertices[3])
{
    if (stream == 0 || stream != g_stream.token || vertices == nullptr)
    {
        return;
    }
    V3 tri[3];
    g_sdiag.tris_in++;
    for (int i = 0; i < 3; i++)
    {
        const ReiPanMeshVertexInput &in = vertices[i];
        if (in.position == nullptr || !std::isfinite(in.position[0]) ||
            !std::isfinite(in.position[1]) || !std::isfinite(in.position[2]))
        {
            g_sdiag.tris_bad++;
            return;
        }
        V3 &v = tri[i];
        v.pos[0] = in.position[0];
        v.pos[1] = in.position[1];
        v.pos[2] = in.position[2];
        v.pos[3] = 1.0f;
        v.uv[0] = in.s;
        v.uv[1] = in.t;
        v.col[0] = in.rgb != nullptr ? Clamp(in.rgb[0], 0.0f, 2.0f, 1.0f) : 1.0f;
        v.col[1] = in.rgb != nullptr ? Clamp(in.rgb[1], 0.0f, 2.0f, 1.0f) : 1.0f;
        v.col[2] = in.rgb != nullptr ? Clamp(in.rgb[2], 0.0f, 2.0f, 1.0f) : 1.0f;
        v.col[3] = Clamp(in.alpha, 0.0f, 1.0f, 1.0f);
        v.nrm[0] = in.normal != nullptr ? in.normal[0] : 0.0f;
        v.nrm[1] = in.normal != nullptr ? in.normal[1] : 0.0f;
        v.nrm[2] = in.normal != nullptr ? in.normal[2] : 1.0f;
    }
    g_stream.vertices.insert(g_stream.vertices.end(), tri, tri + 3);
}

void ReiPan_RendererCommitMeshStream(unsigned int stream)
{
    if (stream == 0 || stream != g_stream.token)
    {
        return;
    }
    if (!g_stream.vertices.empty())
    {
        const int n = (int)g_stream.vertices.size();
        if ((g_vita_dbg & 8u) != 0)
        {
            g_stream.token = 0;
            g_stream.vertices.clear();
            return;
        }
        g_sdiag.commits++;
        g_sdiag.commit_tris += (uint32_t)(n / 3);
        if (g_stream.params.texture != nullptr || g_stream.params.has_tex0)
            g_sdiag.textured++;
        if (n > g_sdiag.big_count)
        {
            g_sdiag.big_count = n;
            const V3 &v = g_stream.vertices[0];
            const float *m = g_stream.params.mvp;
            for (int c = 0; c < 4; c++)
                g_sdiag.big_clip[c] = v.pos[0] * m[0 * 4 + c] + v.pos[1] * m[1 * 4 + c] +
                                      v.pos[2] * m[2 * 4 + c] + v.pos[3] * m[3 * 4 + c];
            std::memcpy(g_sdiag.big_col, v.col, sizeof(g_sdiag.big_col));
            std::memcpy(g_sdiag.big_uv, v.uv, sizeof(g_sdiag.big_uv));
            g_sdiag.big_handle = g_stream.params.texture != nullptr;
            g_sdiag.big_tex0 = g_stream.params.has_tex0;
            g_sdiag.big_test = VitaGsTestRegister();
            g_sdiag.big_depth = g_stream.params.depth_write ? 1.0f : 0.0f;
        }
        Draw3D(g_stream.params, g_stream.vertices.data(), n);
    }
    g_stream.token = 0;
    g_stream.vertices.clear();
}

void ReiPan_RendererAbortMeshStream(unsigned int stream)
{
    if (stream != 0 && stream == g_stream.token)
    {
        g_stream.token = 0;
        g_stream.vertices.clear();
    }
}

void ReiPan_RendererDrawMeshTriangles(const sceGsTex0 *tex0, const float *positions,
                                      const float *uv, const float *rgba, int vertex_count,
                                      const float *local_world)
{
    if (positions == nullptr || vertex_count <= 0 || (vertex_count % 3) != 0)
    {
        return;
    }
    const unsigned int stream =
        ReiPan_RendererBeginMeshStream(tex0, vertex_count, local_world, nullptr, nullptr);
    if (stream == 0)
    {
        return;
    }
    for (int i = 0; i < vertex_count; i += 3)
    {
        ReiPanMeshVertexInput tri[3] = {};
        for (int j = 0; j < 3; j++)
        {
            const int k = i + j;
            tri[j].position = positions + (size_t)k * 3;
            tri[j].rgb = rgba != nullptr ? rgba + (size_t)k * 4 : nullptr;
            tri[j].s = uv != nullptr ? uv[(size_t)k * 2 + 0] : 0.0f;
            tri[j].t = uv != nullptr ? uv[(size_t)k * 2 + 1] : 0.0f;
            tri[j].alpha = rgba != nullptr ? rgba[(size_t)k * 4 + 3] : 1.0f;
        }
        ReiPan_RendererAppendMeshTriangle(stream, tri);
    }
    ReiPan_RendererCommitMeshStream(stream);
}

// ── clip-space triangles and billboards ────────────────────────────────────

namespace
{
std::vector<V3> g_clip_vertices;

// The meshes' depth row, read back out of the projection: clip.z = w * scale
// + offset (reversed Z).  False for anything but the perspective form.
bool ReversedDepthRow(float *z_scale, float *z_offset)
{
    const float *p = g_projection;
    if (!g_camera_valid || p[0 * 4 + 2] != 0.0f || p[1 * 4 + 2] != 0.0f ||
        p[0 * 4 + 3] != 0.0f || p[1 * 4 + 3] != 0.0f || p[2 * 4 + 3] != 1.0f ||
        p[3 * 4 + 3] != 0.0f)
    {
        return false;
    }
    *z_scale = p[2 * 4 + 2];
    *z_offset = p[3 * 4 + 2];
    return true;
}

// Callers project with the engine's symmetric clip (z/w -1 near .. 1 far).
// The depth buffer is reversed, so z is rebuilt from w with the meshes' own
// row, as the desktop does -- left symmetric, flames and glows were "nearest"
// everywhere and showed through Rei.
void ClipTriangles(const sceGsTex0 *tex0, const float *positions, const float *uv,
                   const float *rgba, int vertex_count, int depth_test, float ndc_z_bias,
                   bool gs_modulate_rgb)
{
    float z_scale = 0.0f;
    float z_offset = 0.0f;
    const bool reversed = ReversedDepthRow(&z_scale, &z_offset);
    if (positions == nullptr || vertex_count <= 0 || (vertex_count % 3) != 0 ||
        g_shadow_caster_depth > 0 || g_shadow_receiver_depth > 0)
    {
        return;
    }
    const float rgb_limit = gs_modulate_rgb ? 255.0f / 128.0f : 1.0f;
    g_clip_vertices.clear();
    g_clip_vertices.reserve((size_t)vertex_count);
    for (int i = 0; i < vertex_count; i += 3)
    {
        V3 tri[3];
        bool valid = true;
        for (int j = 0; j < 3; j++)
        {
            const int k = i + j;
            V3 &v = tri[j];
            for (int c = 0; c < 4; c++)
            {
                v.pos[c] = positions[k * 4 + c];
                valid = valid && std::isfinite(v.pos[c]);
            }
            // The caller's GS-Z offset is in symmetric NDC; scaled by w it is
            // constant after the divide.  0.5w - 0.5z turns symmetric into
            // reversed, so the offset becomes -0.5 * bias.
            if (reversed)
            {
                v.pos[2] = v.pos[3] * z_scale + z_offset - 0.5f * ndc_z_bias * v.pos[3];
            }
            else
            {
                const float z = v.pos[2] + ndc_z_bias * v.pos[3];
                v.pos[2] = 0.5f * v.pos[3] - 0.5f * z;
            }
            v.uv[0] = uv != nullptr ? uv[k * 2 + 0] : 0.0f;
            v.uv[1] = uv != nullptr ? uv[k * 2 + 1] : 0.0f;
            v.col[0] = rgba != nullptr ? Clamp(rgba[k * 4 + 0], 0.0f, rgb_limit, 1.0f) : 1.0f;
            v.col[1] = rgba != nullptr ? Clamp(rgba[k * 4 + 1], 0.0f, rgb_limit, 1.0f) : 1.0f;
            v.col[2] = rgba != nullptr ? Clamp(rgba[k * 4 + 2], 0.0f, rgb_limit, 1.0f) : 1.0f;
            v.col[3] = rgba != nullptr ? Clamp(rgba[k * 4 + 3], 0.0f, 1.0f, 1.0f) : 1.0f;
        }
        if (valid)
        {
            g_clip_vertices.insert(g_clip_vertices.end(), tri, tri + 3);
        }
    }
    if (g_clip_vertices.empty())
    {
        return;
    }
    DrawParams d;
    if (tex0 != nullptr)
    {
        d.tex0 = *tex0;
        d.has_tex0 = true;
    }
    std::memcpy(d.mvp, kIdentity, sizeof(d.mvp));
    d.depth_test = depth_test != 0;
    d.depth_write = depth_test != 0 && g_depth_write;
    d.repeat_uv = false;
    d.fog = false;
    if ((g_vita_dbg & 16u) == 0)
        DrawClipMerged(d, g_clip_vertices.data(), (int)g_clip_vertices.size());
}
}  // namespace

void ReiPan_RendererDrawClipTriangles(const sceGsTex0 *tex0, const float *positions,
                                      const float *uv, const float *rgba, int vertex_count,
                                      int depth_test)
{
    ClipTriangles(tex0, positions, uv, rgba, vertex_count, depth_test, 0.0f, false);
}

void ReiPan_RendererDrawBillboardTriangles(const sceGsTex0 *tex0, const float *positions,
                                           const float *uv, const float *rgba,
                                           int vertex_count, int depth_test, float ndc_z_bias,
                                           bool gs_modulate_rgb)
{
    ClipTriangles(tex0, positions, uv, rgba, vertex_count, depth_test, ndc_z_bias,
                  gs_modulate_rgb);
}

// ── resident meshes ────────────────────────────────────────────────────────
// A room's static (preset) geometry, uploaded to a GPU buffer once instead of
// being decoded, expanded and copied every frame.  Each draw names a span of
// it; only that span's colours (the per-frame lighting) travel with the draw.
//
// vitaGL copies a client-memory attribute from its pointer up to the largest
// index drawn, so the draw's indices are rebased onto its own vertex span:
// the colour array is then read exactly as long as it is, and the VBO
// attributes start at the span instead of at vertex 0.

namespace
{
struct ResidentRange
{
    GLuint ibo = 0;               // the range's indices, rebased to first_vertex
    unsigned int index_count = 0; // what ibo was built for
    unsigned int vertex_count = 0;
    GLuint cbo = 0;               // its colours, while they stay the same
    std::vector<float> rgba;      // what cbo holds
    const void *hint_key = nullptr;   // the caller's name for those colours
    unsigned long long hint_version = 0;
};
/* The caller's promise for the next resident draw: colours named (key,
 * version) are the same as the last ones it named so. */
const void *g_colour_hint_key = nullptr;
unsigned long long g_colour_hint_version = 0;
struct ResidentMesh
{
    GLuint vbo = 0;
    unsigned int vertex_count = 0;
    std::vector<unsigned int> indices;
    // Keyed by first_index << 32 | first_vertex.  The colours are the
    // seed alone under GPU lighting, so they rarely change frame to frame.
    std::unordered_map<uint64_t, ResidentRange> ranges;
};
std::unordered_map<unsigned int, ResidentMesh> g_resident;
unsigned int g_next_resident = 1;
bool g_resident_meshes_on = true;
std::vector<uint16_t> g_rebased;

// A buffer a queued draw may still read is not freed until the GPU is surely
// past it: deleted (or re-filled in place) under a draw in flight, the GPU
// read freed memory -- "GPU crash" on the device, nothing at all in Vita3K.
struct PendingBuffer
{
    GLuint name;
    unsigned long long frame;
};
std::vector<PendingBuffer> g_pending_buffers;
constexpr unsigned long long kBufferGraceFrames = 4;

void DeferDeleteBuffer(GLuint &name)
{
    if (name != 0)
    {
        g_pending_buffers.push_back(PendingBuffer{name, ReiPan_RendererGetFrameIndex()});
        name = 0;
    }
}
}  // namespace

void VitaReapBuffers(void)
{
    const unsigned long long now = ReiPan_RendererGetFrameIndex();
    size_t kept = 0;
    for (size_t i = 0; i < g_pending_buffers.size(); i++)
    {
        PendingBuffer &p = g_pending_buffers[i];
        if (p.frame + kBufferGraceFrames <= now)
        {
            glDeleteBuffers(1, &p.name);
            ++g_census.reap;
        }
        else
        {
            g_pending_buffers[kept++] = p;
        }
    }
    g_pending_buffers.resize(kept);
}

unsigned int ReiPan_RendererCreateResidentMesh(const ReiPanResidentVertex *vertices,
                                               unsigned int vertex_count,
                                               const unsigned int *indices,
                                               unsigned int index_count)
{
    if (vertices == nullptr || indices == nullptr || vertex_count == 0 ||
        index_count == 0 || (index_count % 3) != 0)
    {
        return 0;
    }
    for (unsigned int i = 0; i < index_count; i++)
    {
        if (indices[i] >= vertex_count)
        {
            return 0;
        }
    }
    ResidentMesh mesh;
    glGenBuffers(1, &mesh.vbo);
    if (mesh.vbo == 0)
    {
        return 0;
    }
    glBindBuffer(GL_ARRAY_BUFFER, mesh.vbo);
    while (glGetError() != GL_NO_ERROR)
    {
    }
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)vertex_count * sizeof(ReiPanResidentVertex),
                 vertices, GL_STATIC_DRAW);
    if (glGetError() == GL_OUT_OF_MEMORY)
        ++g_census.oom;
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    mesh.vertex_count = vertex_count;
    mesh.indices.assign(indices, indices + index_count);
    ++g_census.mesh_new;
    VTRACE("T mesh+ v%u i%u", vertex_count, index_count);
    g_census.mesh_new_v = std::max(g_census.mesh_new_v, vertex_count);
    unsigned int handle;
    do
    {
        handle = g_next_resident++;
    } while (handle == 0 || g_resident.count(handle) != 0);
    g_resident.emplace(handle, std::move(mesh));
    return handle;
}

void VitaResidentStats(unsigned *meshes, unsigned *ranges, double *mb, unsigned *pending)
{
    double bytes = 0.0;
    unsigned r = 0;
    for (const auto &kv : g_resident)
    {
        bytes += (double)kv.second.vertex_count * sizeof(ReiPanResidentVertex);
        for (const auto &rk : kv.second.ranges)
        {
            r++;
            bytes += (double)rk.second.rgba.size() * sizeof(float);
        }
        bytes += (double)kv.second.indices.size() * sizeof(uint16_t);
    }
    *meshes = (unsigned)g_resident.size();
    *ranges = r;
    *mb = bytes / 1048576.0;
    *pending = (unsigned)g_pending_buffers.size();
}

void ReiPan_RendererReleaseResidentMesh(unsigned int mesh)
{
    auto it = g_resident.find(mesh);
    if (it == g_resident.end())
    {
        return;
    }
    DeferDeleteBuffer(it->second.vbo);
    for (auto &kv : it->second.ranges)
    {
        DeferDeleteBuffer(kv.second.ibo);
        DeferDeleteBuffer(kv.second.cbo);
    }
    g_resident.erase(it);
    ++g_census.mesh_del;
}

extern "C" void ReiPan_VitaColourHint(const void *key, unsigned long long version)
{
    g_colour_hint_key = key;
    g_colour_hint_version = version;
}

int ReiPan_RendererDrawResidentMesh(unsigned int mesh, unsigned int first_vertex,
                                    unsigned int vertex_count, unsigned int first_index,
                                    unsigned int index_count, const float *rgba,
                                    const sceGsTex0 *tex0, const float *local_world,
                                    const ReiPanLightState *fragment_lights,
                                    const void *texture)
{
    const void *const hint_key = (g_vita_dbg & 1073741824u) == 0 ? g_colour_hint_key : nullptr;
    const unsigned long long hint_version = g_colour_hint_version;
    g_colour_hint_key = nullptr;
    if (!g_resident_meshes_on || rgba == nullptr || local_world == nullptr)
    {
        return 0;
    }
    if ((g_vita_dbg & 4u) != 0)
    {
        return 1;
    }
    auto it = g_resident.find(mesh);
    if (it == g_resident.end())
    {
        return 0;
    }
    const ResidentMesh &m = it->second;
    if (vertex_count == 0 || vertex_count > 65535 ||
        first_vertex + vertex_count > m.vertex_count ||
        first_index + index_count > m.indices.size() || (index_count % 3) != 0)
    {
        return 0;
    }
    if (g_shadow_caster_depth > 0 || g_shadow_receiver_depth > 0 || index_count == 0)
    {
        return 1;   // drawn nowhere, as a streamed caster would be
    }
    if (!g_camera_valid)
    {
        return 0;
    }

    ResidentMesh &mm = it->second;
    ResidentRange &range = mm.ranges[((uint64_t)first_index << 32) | first_vertex];
    if (range.ibo != 0 &&
        (range.index_count != index_count || range.vertex_count != vertex_count))
    {
        /* Same start, different span: the buffer would be read past its end. */
        ++g_census.range_fix;
        static int logged = 0;
        if (logged < 20)
        {
            logged++;
            SDL_Log("resident range %u@%u/%u: built for %u idx %u v, drawn with %u idx %u v",
                    mesh, first_index, first_vertex, range.index_count, range.vertex_count,
                    index_count, vertex_count);
        }
        DeferDeleteBuffer(range.ibo);
        DeferDeleteBuffer(range.cbo);
        range.rgba.clear();
    }
    if (range.ibo == 0)
    {
        range.index_count = index_count;
        range.vertex_count = vertex_count;
        g_rebased.resize(index_count);
        const unsigned int *src = m.indices.data() + first_index;
        for (unsigned int i = 0; i < index_count; i++)
        {
            const unsigned int local = src[i] - first_vertex;
            if (local >= vertex_count)
            {
                mm.ranges.erase(((uint64_t)first_index << 32) | first_vertex);
                return 0;
            }
            g_rebased[i] = (uint16_t)local;
        }
        glGenBuffers(1, &range.ibo);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, range.ibo);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)index_count * sizeof(uint16_t),
                     g_rebased.data(), GL_STATIC_DRAW);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    }

    DrawParams d;
    if (tex0 != nullptr)
    {
        d.tex0 = *tex0;
        d.has_tex0 = true;
    }
    d.texture = texture;
    MulRowMajor(d.mvp, local_world, g_view_projection);
    if (!Finite16(d.mvp))
    {
        return 0;
    }
    d.depth_test = true;
    d.cull = true;
    d.depth_write = g_depth_write;
    d.repeat_uv = true;
    d.fog = true;
    if (fragment_lights != nullptr)
    {
        d.lights = fragment_lights;
        std::memcpy(d.world, local_world, sizeof(d.world));
    }

    const uint64_t start = VitaPerfNow();
    if (!SetupDraw3D(d))
    {
        return 0;
    }
    {
        const size_t floats = (size_t)vertex_count * 4;
        const uint64_t tcmp = VitaPerfNow();
        const bool hinted = hint_key != nullptr && range.cbo != 0 &&
                            range.rgba.size() == floats && range.hint_key == hint_key &&
                            range.hint_version == hint_version;
        const bool same_colours = hinted ||
                                  (range.cbo != 0 && range.rgba.size() == floats &&
                                   VitaBytesEqual(range.rgba.data(), rgba, floats * sizeof(float)));
        range.hint_key = hint_key;
        range.hint_version = hint_version;
        g_vita_perf.colour_cmp_ticks += VitaPerfNow() - tcmp;
        if (!same_colours)
        {
            // A fresh buffer, not the old one re-filled: draws already
            // queued this frame still read the old colours.
            DeferDeleteBuffer(range.cbo);
            ++g_census.cbo_new;
            glGenBuffers(1, &range.cbo);
            range.rgba.assign(rgba, rgba + floats);
            glBindBuffer(GL_ARRAY_BUFFER, range.cbo);
            glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(floats * sizeof(float)), rgba, GL_STATIC_DRAW);
            if (glGetError() == GL_OUT_OF_MEMORY)
                ++g_census.oom;
            glBindBuffer(GL_ARRAY_BUFFER, 0);
            ++g_vita_perf.colour_uploads;
        }
    }
    // The rest -- state, uniforms, arrays, the draw -- on the render thread.
    Vita3DResident r;
    r.vbo = m.vbo;
    r.base = (uint32_t)((size_t)first_vertex * sizeof(ReiPanResidentVertex));
    r.cbo = range.cbo;
    r.ibo = range.ibo;
    r.index_count = index_count;
    VTRACE("T  r m%u fv%u v%u fi%u i%u (mesh v%u) ibo %u cbo %u", mesh, first_vertex,
           vertex_count, first_index, index_count, m.vertex_count, range.ibo, range.cbo);
    const uint64_t draw_start = VitaPerfNow();
    EmitSetup(VitaRt3DResident, &r, sizeof(r), 0, VITA_RT_CALL_RESETS_ARRAYS);
    VitaRtCallEnd();
    g_vita_perf.drawcall_ticks += VitaPerfNow() - draw_start;

    ++g_vita_perf.draws3d;
    ++g_vita_perf.resident_draws;
    ++g_census.res;
    g_vita_perf.tris3d += index_count / 3;
    g_vita_perf.draw3d_ticks += VitaPerfNow() - start;
    return 1;
}

namespace
{
uint32_t g_rft_hint_misses = 0;
}

uint32_t VitaRftTakeHintMisses(void)
{
    const uint32_t n = g_rft_hint_misses;
    g_rft_hint_misses = 0;
    return n;
}

// ReiPan_RendererDrawResidentMesh() from its range on, for the render-frontend
// thread (vita_api_ext.h).  The colours are settled before SetupDraw3D(), not
// after: the game thread's copy of each range's hint assumes they always land.
bool VitaRftResidentDraw(const VitaRftResident &c, const float *rgba,
                         const ReiPanLightState *lights)
{
    const unsigned int first_vertex = c.first_vertex;
    const unsigned int vertex_count = c.vertex_count;
    const unsigned int first_index = c.first_index;
    const unsigned int index_count = c.index_count;
    auto it = g_resident.find(c.mesh);
    if (it == g_resident.end())
    {
        return false;
    }
    ResidentMesh &mm = it->second;
    if (vertex_count == 0 || vertex_count > 65535 || index_count == 0 ||
        first_vertex + vertex_count > mm.vertex_count ||
        first_index + index_count > mm.indices.size() || (index_count % 3) != 0)
    {
        return false;
    }
    const uint64_t range_key = ((uint64_t)first_index << 32) | first_vertex;
    ResidentRange &range = mm.ranges[range_key];
    if (range.ibo != 0 &&
        (range.index_count != index_count || range.vertex_count != vertex_count))
    {
        ++g_census.range_fix;
        static int logged = 0;
        if (logged < 20)
        {
            logged++;
            SDL_Log("resident range %u@%u/%u: built for %u idx %u v, drawn with %u idx %u v",
                    c.mesh, first_index, first_vertex, range.index_count, range.vertex_count,
                    index_count, vertex_count);
        }
        DeferDeleteBuffer(range.ibo);
        DeferDeleteBuffer(range.cbo);
        range.rgba.clear();
    }
    if (range.ibo == 0)
    {
        range.index_count = index_count;
        range.vertex_count = vertex_count;
        g_rebased.resize(index_count);
        const unsigned int *src = mm.indices.data() + first_index;
        for (unsigned int i = 0; i < index_count; i++)
        {
            const unsigned int local = src[i] - first_vertex;
            if (local >= vertex_count)
            {
                mm.ranges.erase(range_key);
                return false;
            }
            g_rebased[i] = (uint16_t)local;
        }
        glGenBuffers(1, &range.ibo);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, range.ibo);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)index_count * sizeof(uint16_t),
                     g_rebased.data(), GL_STATIC_DRAW);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    }

    const size_t floats = (size_t)vertex_count * 4;
    if (rgba == nullptr)
    {
        if (range.cbo == 0 || range.rgba.size() != floats)
        {
            ++g_rft_hint_misses;
            return false;
        }
    }
    else
    {
        const uint64_t tcmp = VitaPerfNow();
        const bool hinted = c.hint_key != nullptr && range.cbo != 0 &&
                            range.rgba.size() == floats && range.hint_key == c.hint_key &&
                            range.hint_version == c.hint_version;
        const bool same_colours = hinted ||
                                  (range.cbo != 0 && range.rgba.size() == floats &&
                                   VitaBytesEqual(range.rgba.data(), rgba, floats * sizeof(float)));
        g_vita_perf.colour_cmp_ticks += VitaPerfNow() - tcmp;
        if (!same_colours)
        {
            DeferDeleteBuffer(range.cbo);
            ++g_census.cbo_new;
            glGenBuffers(1, &range.cbo);
            range.rgba.assign(rgba, rgba + floats);
            glBindBuffer(GL_ARRAY_BUFFER, range.cbo);
            glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(floats * sizeof(float)), rgba, GL_STATIC_DRAW);
            if (glGetError() == GL_OUT_OF_MEMORY)
                ++g_census.oom;
            glBindBuffer(GL_ARRAY_BUFFER, 0);
            ++g_vita_perf.colour_uploads;
        }
    }
    range.hint_key = c.hint_key;
    range.hint_version = c.hint_version;

    DrawParams d;
    if (c.has_tex0 != 0)
    {
        std::memcpy(&d.tex0, &c.tex0, sizeof(d.tex0));
        d.has_tex0 = true;
    }
    d.texture = c.texture;
    std::memcpy(d.mvp, c.mvp, sizeof(d.mvp));
    d.depth_test = true;
    d.cull = true;
    d.depth_write = g_depth_write;
    d.repeat_uv = true;
    d.fog = true;
    if (lights != nullptr)
    {
        d.lights = lights;
        std::memcpy(d.world, c.world, sizeof(d.world));
    }

    const uint64_t start = VitaPerfNow();
    if (!SetupDraw3D(d))
    {
        return false;
    }
    Vita3DResident r;
    r.vbo = mm.vbo;
    r.base = (uint32_t)((size_t)first_vertex * sizeof(ReiPanResidentVertex));
    r.cbo = range.cbo;
    r.ibo = range.ibo;
    r.index_count = index_count;
    VTRACE("T  r m%u fv%u v%u fi%u i%u (mesh v%u) ibo %u cbo %u", c.mesh, first_vertex,
           vertex_count, first_index, index_count, mm.vertex_count, range.ibo, range.cbo);
    const uint64_t draw_start = VitaPerfNow();
    EmitSetup(VitaRt3DResident, &r, sizeof(r), 0, VITA_RT_CALL_RESETS_ARRAYS);
    VitaRtCallEnd();
    g_vita_perf.drawcall_ticks += VitaPerfNow() - draw_start;

    ++g_vita_perf.draws3d;
    ++g_vita_perf.resident_draws;
    ++g_census.res;
    g_vita_perf.tris3d += index_count / 3;
    g_vita_perf.draw3d_ticks += VitaPerfNow() - start;
    return true;
}

// A runtime unit that changes every frame (skinned, cloth): its unique
// vertices with the strip triangles as indices, a third of the vertices the
// triangle stream sends.  The vertices are written straight into the render
// thread's packet: ReiPan_VitaBeginIndexedMesh() hands out the VitaV3 array,
// the caller fills it, ReiPan_VitaEndIndexedMesh() sends or drops it.
static_assert(sizeof(VitaV3) == 13 * sizeof(float), "reipan_graph3d.cpp's ReiPanVitaV3");
static_assert(sizeof(ReiPanResidentVertex) == 48 &&
                  offsetof(ReiPanResidentVertex, uv) == 0 &&
                  offsetof(ReiPanResidentVertex, position) == 16 &&
                  offsetof(ReiPanResidentVertex, normal) == 32,
              "vita_draw3d_rt.cpp's VitaRt3DResident");
namespace
{
struct IndexedDraw
{
    bool open = false;
    unsigned int vertex_count = 0;
    unsigned int index_count = 0;
    uint64_t start = 0;
};
IndexedDraw g_idx;
}

extern "C" void *ReiPan_VitaBeginIndexedMesh(unsigned int vertex_count,
                                             const unsigned short *indices,
                                             unsigned int index_count,
                                             const sceGsTex0 *tex0,
                                             const float *local_world,
                                             const ReiPanLightState *fragment_lights,
                                             const void *texture,
                                             int *handled)
{
    *handled = 0;
    if ((g_vita_dbg & 65536u) != 0 || indices == nullptr || local_world == nullptr ||
        vertex_count == 0 || vertex_count > 65535 || index_count < 3 ||
        (index_count % 3) != 0 || g_idx.open)
    {
        return nullptr;
    }
    if (g_shadow_caster_depth > 0 || g_shadow_receiver_depth > 0)
    {
        *handled = 1;   // drawn nowhere, as a streamed caster would be
        return nullptr;
    }
    if (!g_camera_valid)
    {
        return nullptr;
    }
    if ((g_vita_dbg & 8u) != 0)
    {
        *handled = 1;
        return nullptr;
    }

    DrawParams d;
    if (tex0 != nullptr)
    {
        d.tex0 = *tex0;
        d.has_tex0 = true;
    }
    d.texture = texture;
    MulRowMajor(d.mvp, local_world, g_view_projection);
    if (!Finite16(d.mvp))
    {
        return nullptr;
    }
    d.depth_test = true;
    d.cull = true;
    d.depth_write = g_depth_write;
    d.repeat_uv = true;
    d.fog = true;
    if (fragment_lights != nullptr)
    {
        d.lights = fragment_lights;
        std::memcpy(d.world, local_world, sizeof(d.world));
    }

    const uint64_t start = VitaPerfNow();
    if (!SetupDraw3D(d))
    {
        // The stream would not draw it either (Draw3D() sets up the same way).
        *handled = EnsureProgram() ? 1 : 0;
        return nullptr;
    }
    const size_t vbytes = (size_t)vertex_count * sizeof(VitaV3);
    const size_t ibytes = ((size_t)index_count * sizeof(uint16_t) + 3) & ~(size_t)3;
    const Vita3DIndexed h = {vertex_count, index_count};
    unsigned char *p = EmitSetup(VitaRt3DIndexed, &h, sizeof(h), vbytes + ibytes,
                                 VITA_RT_CALL_RESETS_ARRAYS);
    std::memcpy(p + vbytes, indices, (size_t)index_count * sizeof(uint16_t));
    g_idx.open = true;
    g_idx.vertex_count = vertex_count;
    g_idx.index_count = index_count;
    g_idx.start = start;
    *handled = 1;
    return p;
}

extern "C" void ReiPan_VitaEndIndexedMesh(int commit)
{
    if (!g_idx.open)
    {
        return;
    }
    g_idx.open = false;
    if (commit == 0)
    {
        VitaRtCallCancel();
        ForgetLights();
        return;
    }
    VTRACE("T  i v%u i%u", g_idx.vertex_count, g_idx.index_count);
    VitaRtCallEnd();
    ++g_vita_perf.draws3d;
    ++g_census.idx;
    g_census.idx_v = std::max(g_census.idx_v, g_idx.vertex_count);
    g_census.idx_i = std::max(g_census.idx_i, g_idx.index_count);
    g_vita_perf.tris3d += g_idx.index_count / 3;
    g_vita_perf.draw3d_ticks += VitaPerfNow() - g_idx.start;
}

extern "C" int ReiPan_VitaDrawIndexedMesh(const ReiPanResidentVertex *vertices,
                                          unsigned int vertex_count,
                                          const unsigned short *indices,
                                          unsigned int index_count,
                                          const float *rgba,
                                          const sceGsTex0 *tex0,
                                          const float *local_world,
                                          const ReiPanLightState *fragment_lights,
                                          const void *texture)
{
    if (vertices == nullptr || rgba == nullptr)
    {
        return 0;
    }
    int handled = 0;
    auto *out = static_cast<VitaV3 *>(ReiPan_VitaBeginIndexedMesh(
        vertex_count, indices, index_count, tex0, local_world, fragment_lights, texture,
        &handled));
    if (out == nullptr)
    {
        return handled;
    }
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

void ReiPan_RendererSetResidentMeshes(int enable)
{
    g_resident_meshes_on = enable != 0;
}

int ReiPan_RendererGetResidentMeshes(void)
{
    return g_resident_meshes_on ? 1 : 0;
}

void VitaLogStreamStats(unsigned frames)
{
    const float f = frames > 0 ? (float)frames : 1.0f;
    const StreamDiag &d = g_sdiag;
    SDL_Log("stream: begin %.1f/f (shadow %.1f, fail %.1f) tris %.0f/f (bad %.0f) "
            "commits %.1f/f (%.0f tri, textured %.1f) | big %d v: clip %.2f %.2f %.2f %.2f "
            "col %.2f %.2f %.2f %.2f uv %.3f %.3f handle %d tex0 %d test %llx zw %.0f",
            d.begins / f, d.fail_shadow / f, d.fail_other / f, d.tris_in / f, d.tris_bad / f,
            d.commits / f, d.commit_tris / f, d.textured / f, d.big_count, d.big_clip[0],
            d.big_clip[1], d.big_clip[2], d.big_clip[3], d.big_col[0], d.big_col[1],
            d.big_col[2], d.big_col[3], d.big_uv[0], d.big_uv[1], (int)d.big_handle,
            (int)d.big_tex0, d.big_test, d.big_depth);
    SDL_Log("mirror draws %.1f/f", g_mirror_draws / f);
    g_mirror_draws = 0;
    g_sdiag = StreamDiag{};
}

void ReiPan_RendererSetMirrorWinding(int enabled)
{
    g_mirror_winding = enabled != 0;
}

// A particle quad laid out in 640x448 screen space with its own view depth:
// drawn as clip-space triangles so it is depth-tested against the room and
// the characters (the 2D path has no depth).
void ReiPan_RendererDrawTexturedQuadDepth(const sceGsTex0 *tex0, const sceGsTex1 *,
                                          const float *xy, const float *uv, float ndc_z,
                                          float view_depth, unsigned char r, unsigned char g,
                                          unsigned char b, unsigned char a)
{
    if (tex0 == nullptr || xy == nullptr || uv == nullptr)
    {
        return;
    }
    static const int order[6] = {0, 1, 2, 2, 1, 3};   // TL, TR, BL, BR
    const float w = view_depth > 0.0f && std::isfinite(view_depth) ? view_depth : 1.0f;
    const float tw = (float)(1u << tex0->TW);
    const float th = (float)(1u << tex0->TH);
    float clip[6 * 4];
    float st[6 * 2];
    float rgba[6 * 4];
    for (int i = 0; i < 6; i++)
    {
        const int k = order[i];
        clip[i * 4 + 0] = (xy[k * 2 + 0] / 320.0f - 1.0f) * w;
        clip[i * 4 + 1] = (1.0f - xy[k * 2 + 1] / 224.0f) * w;
        clip[i * 4 + 2] = ndc_z * w;
        clip[i * 4 + 3] = w;
        st[i * 2 + 0] = uv[k * 2 + 0] / tw;
        st[i * 2 + 1] = uv[k * 2 + 1] / th;
        rgba[i * 4 + 0] = (float)r / 128.0f;
        rgba[i * 4 + 1] = (float)g / 128.0f;
        rgba[i * 4 + 2] = (float)b / 128.0f;
        rgba[i * 4 + 3] = (float)a / 128.0f;
    }
    ClipTriangles(tex0, clip, st, rgba, 6, 1, 0.0f, true);
}

// gra3dMirror.c: after the reflected pass, the GS draws a Z-only sprite over
// the still-scissored mirror rectangle (alpha NEVER keeping Z, ZTST ALWAYS,
// Z 0) so the real room in front of and around the mirror is not tested
// against the reflection's depth.  The desktop queues a depth-only quad; here
// it is a full-screen triangle pair at the far plane (reversed Z: depth 0),
// which the GS scissor confines to the mirror.
void ReiPan_RendererClearMirrorDepth(void)
{
    DrawParams d;
    std::memcpy(d.mvp, kIdentity, sizeof(d.mvp));
    d.depth_only = true;
    d.depth_write = true;
    d.repeat_uv = false;
    // Clip z just inside -w: window depth ~0, the value the frame clears to.
    const float z = -0.99999f;
    const float xy[6][2] = {{-1, -1}, {1, -1}, {-1, 1}, {-1, 1}, {1, -1}, {1, 1}};
    V3 v[6];
    for (int i = 0; i < 6; i++)
    {
        v[i] = V3{{xy[i][0], xy[i][1], z, 1.0f}, {0, 0}, {1, 1, 1, 1}};
    }
    const bool winding = g_mirror_winding;
    g_mirror_winding = false;
    Draw3D(d, v, 6);
    g_mirror_winding = winding;
}

// Where the VU1 lighting is evaluated.  FRAGMENT_ALL on the Vita means the
// lit vertex shader (per vertex, as the VU1 itself did), not per pixel.
// VERTEX whenever that program could not be built, and under debug bit 512
// (CPU lighting, for comparing the two).
int ReiPan_RendererGetLightingMode(void)
{
    if ((g_vita_dbg & 512u) != 0 || (g_prog_tried && !g_lit_ok))
    {
        return REIPAN_LIGHTING_VERTEX;
    }
    return g_lighting_mode;
}

void ReiPan_RendererSetLightingMode(int mode)
{
    // Per pixel is out of the Vita's budget; both GPU modes run per vertex.
    g_lighting_mode = mode == REIPAN_LIGHTING_VERTEX ? REIPAN_LIGHTING_VERTEX
                                                     : REIPAN_LIGHTING_FRAGMENT_ALL;
}

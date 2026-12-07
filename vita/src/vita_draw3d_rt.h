// A 3D draw, decided on the game thread and set up on the render thread.
//
// vita_draw3d.cpp decides everything a draw needs -- program, texture, blend,
// scissor, depth, cull, uniforms -- from the game's state and writes it into
// one VitaRtCallBegin() payload; vita_draw3d_rt.cpp sets it in vitaGL on the
// render thread, skipping what the last 3D draw already set.  The packet
// layouts below are that hand-over.
#pragma once

#include <vitaGL.h>
#include <stdint.h>

// Locations of one 3D program; set up once, read on either thread after.
struct Vita3DProgram
{
    GLuint program = 0;
    GLint attr_pos = 0;
    GLint attr_uv = 1;
    GLint attr_col = 2;
    GLint u_m[4] = {-1, -1, -1, -1};
    GLint u_tex = -1;
    GLint u_fog = -1;
    GLint u_fog_color = -1;
    GLint u_alpha_test = -1;
    GLint u_w[4] = {-1, -1, -1, -1};
    GLint u_l = -1;
};

constexpr int kVitaAttrNrm = 3;
// uL in kLitVertexShader (vita_draw3d.cpp): see PackLights().
constexpr int kVitaLitLanes = 4;
constexpr int kVitaLightVec4 = 14 + kVitaLitLanes * 5 + kVitaLitLanes * 4;

// The streamed vertex: interleaved (a separate client array for the normal
// came out of vitaGL as noise).
struct VitaV3
{
    float pos[4];
    float uv[2];
    float col[4];
    float nrm[3];
};

enum : uint32_t
{
    kV3dInvalidate = 1u << 0,   // GL state was changed behind the 3D path
    kV3dLit = 1u << 1,          // prog is the lit program
    kV3dDepthOn = 1u << 2,
    kV3dDepthMask = 1u << 3,
    kV3dColourOn = 1u << 4,
    kV3dCullOn = 1u << 5,
    kV3dFrontCW = 1u << 6,
    kV3dScissorOn = 1u << 7,
    kV3dLights = 1u << 8,       // kVitaLightVec4 vec4s of uL follow the packet
};

// Every packet starts with this.
struct Vita3DSetup
{
    const Vita3DProgram *prog;
    uint32_t flags;
    uint32_t tex;
    int32_t wrap;
    uint32_t depth_func;
    uint32_t blend_eq;
    uint32_t blend_src;
    uint32_t blend_dst;
    int32_t box[4];
    float mvp[16];
    float world[16];       // kV3dLit only
    float alpha_test[4];
    float fog[4];
    float fog_color[4];
};

// VitaRt3DResident: Vita3DSetup, this, [lights].
struct Vita3DResident
{
    uint32_t vbo;
    uint32_t base;         // byte offset of the first vertex in vbo
    uint32_t cbo;          // colours, 4 floats a vertex
    uint32_t ibo;
    uint32_t index_count;  // GL_UNSIGNED_SHORT
};

// VitaRt3DIndexed: Vita3DSetup, this, [lights], VitaV3[vertex_count],
// uint16_t[index_count] (padded to 4 bytes).
struct Vita3DIndexed
{
    uint32_t vertex_count;
    uint32_t index_count;
};

// The render-thread halves (vita_draw3d_rt.cpp).
void VitaRt3DSetupOnly(const void *payload);   // Vita3DSetup, [lights]
void VitaRt3DResident(const void *payload);
void VitaRt3DIndexed(const void *payload);

// Copies the pixels of render-target texture `tex` (w x h RGBA8, rows as the
// texture holds them: bottom row first) into `out`, w * 4 bytes a row.  Read
// from the texture's memory; if that gives an all-black frame, from `fbo`
// (the framebuffer the texture is attached to) by glReadPixels, then by
// vglReadPixels.  Vita3K renders on the host and leaves all three black.
// For ReiPan_RendererReadbackScreen(), which waits for it (VitaRtSync).
struct VitaReadScene
{
    uint32_t tex;
    uint32_t fbo;
    int32_t w;
    int32_t h;
    unsigned char *out;
};
void VitaRtReadScene(const void *payload);

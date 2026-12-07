// The render thread's half of a 3D draw (vita_draw3d_rt.h).
//
// Runs where VitaRtCallBegin() runs its calls: on the render thread, or on the
// game thread while the render layer is off.  It calls vitaGL directly -- this
// file does not include vita_glrt.h -- so it must leave the vertex array state
// as VITA_RT_CALL_RESETS_ARRAYS promises (the game thread's view of it is not
// told otherwise).
#include "vita_draw3d_rt.h"

#include <cstring>
#include <SDL3/SDL_log.h>

namespace
{
// What the last 3D draw set.  kV3dInvalidate clears it: the game thread sets
// that whenever something outside the 3D path may have changed GL state (the
// old SetupDraw3D's Invalidate3DState()).
struct Shadow
{
    bool valid = false;
    bool depth_on = false;
    GLenum depth_func = GL_GEQUAL;
    bool depth_mask = true;
    bool cull_on = false;
    GLenum front = GL_CCW;
    GLenum eq = GL_FUNC_ADD;
    GLenum src = GL_SRC_ALPHA;
    GLenum dst = GL_ONE_MINUS_SRC_ALPHA;
    bool scissor_on = false;
    int box[4] = {0, 0, 0, 0};
    GLuint tex_uniform_program[2] = {0, 0};
};
Shadow g_s;
// Only the 3D path sets the colour mask, so this one survives invalidation.
bool g_colour_off = false;

inline void Uniform4(GLint loc, const float *v)
{
    if (loc >= 0)
        glUniform4fv(loc, 1, v);
}

// Returns where the packet's own data starts (after the lights, if any).
const unsigned char *Apply(const Vita3DSetup &d, const unsigned char *after)
{
    const uint32_t f = d.flags;
    Shadow &s = g_s;
    if ((f & kV3dInvalidate) != 0)
    {
        s.valid = false;
        s.tex_uniform_program[0] = 0;
        s.tex_uniform_program[1] = 0;
    }

    // Blend and scissor (vita_draw2d.cpp's VitaApplyGsBlend/Scissor).
    if (!s.valid)
        glEnable(GL_BLEND);
    if (!s.valid || s.eq != d.blend_eq)
        glBlendEquation(d.blend_eq);
    if (!s.valid || s.src != d.blend_src || s.dst != d.blend_dst)
        glBlendFunc(d.blend_src, d.blend_dst);
    s.eq = d.blend_eq;
    s.src = d.blend_src;
    s.dst = d.blend_dst;
    const bool scissor_on = (f & kV3dScissorOn) != 0;
    if (!s.valid || s.scissor_on != scissor_on)
    {
        if (scissor_on)
            glEnable(GL_SCISSOR_TEST);
        else
            glDisable(GL_SCISSOR_TEST);
    }
    if (scissor_on &&
        (!s.valid || !s.scissor_on || std::memcmp(s.box, d.box, sizeof(s.box)) != 0))
    {
        glScissor(d.box[0], d.box[1], d.box[2], d.box[3]);
    }
    s.scissor_on = scissor_on;
    std::memcpy(s.box, d.box, sizeof(s.box));

    const bool depth_on = (f & kV3dDepthOn) != 0;
    if (!s.valid || s.depth_on != depth_on)
    {
        if (depth_on)
            glEnable(GL_DEPTH_TEST);
        else
            glDisable(GL_DEPTH_TEST);
        s.depth_on = depth_on;
    }
    if (depth_on && (!s.valid || s.depth_func != d.depth_func))
    {
        glDepthFunc(d.depth_func);
        s.depth_func = d.depth_func;
    }
    const bool depth_mask = (f & kV3dDepthMask) != 0;
    if (!s.valid || s.depth_mask != depth_mask)
    {
        glDepthMask(depth_mask ? GL_TRUE : GL_FALSE);
        s.depth_mask = depth_mask;
    }
    const bool colour_off = (f & kV3dColourOn) == 0;
    if (g_colour_off != colour_off)
    {
        const GLboolean on = colour_off ? GL_FALSE : GL_TRUE;
        glColorMask(on, on, on, on);
        g_colour_off = colour_off;
    }
    const bool cull_on = (f & kV3dCullOn) != 0;
    if (!s.valid || s.cull_on != cull_on)
    {
        if (cull_on)
            glEnable(GL_CULL_FACE);
        else
            glDisable(GL_CULL_FACE);
        s.cull_on = cull_on;
    }
    if (!s.valid)
        glCullFace(GL_BACK);
    const GLenum front = (f & kV3dFrontCW) != 0 ? GL_CW : GL_CCW;
    if (cull_on && (!s.valid || s.front != front))
    {
        glFrontFace(front);
        s.front = front;
    }
    else if (!s.valid)
    {
        s.front = 0;   // unknown until a culled draw sets it
    }
    s.valid = true;

    const Vita3DProgram &P = *d.prog;
    const bool lit = (f & kV3dLit) != 0;
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, d.tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, d.wrap);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, d.wrap);
    if (P.u_tex >= 0 && s.tex_uniform_program[lit ? 1 : 0] != P.program)
    {
        glUniform1i(P.u_tex, 0);
        s.tex_uniform_program[lit ? 1 : 0] = P.program;
    }
    for (int i = 0; i < 4; i++)
        Uniform4(P.u_m[i], &d.mvp[i * 4]);
    if (lit)
    {
        for (int i = 0; i < 4; i++)
            Uniform4(P.u_w[i], &d.world[i * 4]);
    }
    if ((f & kV3dLights) != 0)
    {
        // vitaGL keeps a program's uniforms: the game thread sends the light
        // image only when it changed.
        glUniform4fv(P.u_l, kVitaLightVec4, reinterpret_cast<const GLfloat *>(after));
        after += sizeof(float) * 4 * kVitaLightVec4;
    }
    Uniform4(P.u_alpha_test, d.alpha_test);
    Uniform4(P.u_fog, d.fog);
    Uniform4(P.u_fog_color, d.fog_color);
    return after;
}
}  // namespace

void VitaRt3DSetupOnly(const void *payload)
{
    const auto *d = static_cast<const Vita3DSetup *>(payload);
    Apply(*d, reinterpret_cast<const unsigned char *>(d + 1));
}

void VitaRt3DResident(const void *payload)
{
    const auto *d = static_cast<const Vita3DSetup *>(payload);
    const auto *r = reinterpret_cast<const Vita3DResident *>(d + 1);
    Apply(*d, reinterpret_cast<const unsigned char *>(r + 1));

    const Vita3DProgram &P = *d->prog;
    const bool lit = (d->flags & kV3dLit) != 0;
    const GLsizei stride = 48;   // ReiPanResidentVertex: uv, position, normal
    const uintptr_t base = r->base;
    glEnableVertexAttribArray(P.attr_pos);
    glEnableVertexAttribArray(P.attr_uv);
    glEnableVertexAttribArray(P.attr_col);
    glBindBuffer(GL_ARRAY_BUFFER, r->vbo);
    glVertexAttribPointer(P.attr_pos, 4, GL_FLOAT, GL_FALSE, stride,
                          reinterpret_cast<const void *>(base + 16));
    glVertexAttribPointer(P.attr_uv, 2, GL_FLOAT, GL_FALSE, stride,
                          reinterpret_cast<const void *>(base + 0));
    if (lit)
    {
        glEnableVertexAttribArray(kVitaAttrNrm);
        glVertexAttribPointer(kVitaAttrNrm, 3, GL_FLOAT, GL_FALSE, stride,
                              reinterpret_cast<const void *>(base + 32));
    }
    glBindBuffer(GL_ARRAY_BUFFER, r->cbo);
    glVertexAttribPointer(P.attr_col, 4, GL_FLOAT, GL_FALSE, 4 * sizeof(float), nullptr);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, r->ibo);
    glDrawElements(GL_TRIANGLES, (GLsizei)r->index_count, GL_UNSIGNED_SHORT, nullptr);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    if (lit)
        glDisableVertexAttribArray(kVitaAttrNrm);
    glDisableVertexAttribArray(P.attr_pos);
    glDisableVertexAttribArray(P.attr_uv);
    glDisableVertexAttribArray(P.attr_col);
}

void VitaRt3DIndexed(const void *payload)
{
    const auto *d = static_cast<const Vita3DSetup *>(payload);
    const auto *h = reinterpret_cast<const Vita3DIndexed *>(d + 1);
    const unsigned char *data = Apply(*d, reinterpret_cast<const unsigned char *>(h + 1));
    const auto *v = reinterpret_cast<const VitaV3 *>(data);
    const auto *indices = reinterpret_cast<const uint16_t *>(v + h->vertex_count);

    const Vita3DProgram &P = *d->prog;
    const bool lit = (d->flags & kV3dLit) != 0;
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    glEnableVertexAttribArray(P.attr_pos);
    glEnableVertexAttribArray(P.attr_uv);
    glEnableVertexAttribArray(P.attr_col);
    glVertexAttribPointer(P.attr_pos, 4, GL_FLOAT, GL_FALSE, sizeof(VitaV3), v[0].pos);
    glVertexAttribPointer(P.attr_uv, 2, GL_FLOAT, GL_FALSE, sizeof(VitaV3), v[0].uv);
    glVertexAttribPointer(P.attr_col, 4, GL_FLOAT, GL_FALSE, sizeof(VitaV3), v[0].col);
    if (lit)
    {
        glEnableVertexAttribArray(kVitaAttrNrm);
        glVertexAttribPointer(kVitaAttrNrm, 3, GL_FLOAT, GL_FALSE, sizeof(VitaV3), v[0].nrm);
    }
    glDrawElements(GL_TRIANGLES, (GLsizei)h->index_count, GL_UNSIGNED_SHORT, indices);
    if (lit)
        glDisableVertexAttribArray(kVitaAttrNrm);
    glDisableVertexAttribArray(P.attr_pos);
    glDisableVertexAttribArray(P.attr_uv);
    glDisableVertexAttribArray(P.attr_col);
}

void VitaRtReadScene(const void *payload)
{
    const auto *r = static_cast<const VitaReadScene *>(payload);
    // The GPU may still be on the frame.
    glFinish();
    GLint prev = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev);
    glBindTexture(GL_TEXTURE_2D, r->tex);
    const auto *src = static_cast<const unsigned char *>(vglGetTexDataPointer(GL_TEXTURE_2D));
    const SceGxmTexture *gxm = vglGetGxmTexture(GL_TEXTURE_2D);
    const size_t row = (size_t)r->w * 4;
    /* sceGxmTextureGetStride is for linear-strided textures only: vitaGL's
     * render targets are plain linear ones, whose rows the hardware pads to 8
     * texels.  Vita3K answered GetStride for them anyway; the Vita gives 0,
     * which left every photograph black. */
    unsigned type = 0xffffffffu, width = 0, got_stride = 0;
    size_t stride = 0;
    if (gxm != nullptr)
    {
        type = (unsigned)sceGxmTextureGetType(gxm);
        width = sceGxmTextureGetWidth(gxm);
        if (type == (unsigned)SCE_GXM_TEXTURE_LINEAR_STRIDED)
        {
            got_stride = sceGxmTextureGetStride(gxm);
            stride = got_stride;
        }
        else
        {
            stride = (((size_t)width + 7u) & ~(size_t)7u) * 4u;
        }
    }
    const bool ok = src != nullptr && stride >= row;
    if (ok)
    {
        for (int y = 0; y < r->h; y++)
            std::memcpy(r->out + (size_t)y * row, src + (size_t)y * stride, row);
    }
    else
    {
        std::memset(r->out, 0, row * (size_t)r->h);
    }
    glBindTexture(GL_TEXTURE_2D, (GLuint)prev);

    const size_t bytes = row * (size_t)r->h;
    const auto lit_pixels = [&]() {
        size_t lit = 0;
        for (size_t i = 0; i < bytes; i += 4)
            lit += (r->out[i] | r->out[i + 1] | r->out[i + 2]) != 0;
        return lit;
    };
    size_t lit = lit_pixels();
    const size_t lit_memory = lit;
    /* A frame with not one lit pixel is the read failing, not a photograph:
     * read the target as a framebuffer instead, first by the CPU, then by a
     * GPU copy into memory the GPU maps.  What worked is in the log. */
    size_t lit_readpixels = 0, lit_vgl = 0;
    bool tried_readpixels = false, tried_vgl = false;
    if (lit == 0 && r->fbo != 0)
    {
        GLint prev_fb = 0;
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prev_fb);
        glBindFramebuffer(GL_FRAMEBUFFER, r->fbo);
        tried_readpixels = true;
        glReadPixels(0, 0, r->w, r->h, GL_RGBA, GL_UNSIGNED_BYTE, r->out);
        lit = lit_readpixels = lit_pixels();
        if (lit == 0)
        {
            void *gpu = vglAlloc((uint32_t)bytes, VGL_MEM_RAM);
            if (gpu != nullptr)
            {
                tried_vgl = true;
                vglReadPixels(0, 0, r->w, r->h, GL_RGBA, GL_UNSIGNED_BYTE, gpu);
                glFinish();
                std::memcpy(r->out, gpu, bytes);
                vglFree(gpu);
                lit = lit_vgl = lit_pixels();
            }
        }
        glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)prev_fb);
    }
    static int logged = 0;
    if (logged < 8)
    {
        ++logged;
        SDL_Log("vita: scene read: tex %u fbo %u data %p gxm type 0x%08x width %u stride %u "
                "(getstride %u) %s; pixels not black of %u: memory %u, glReadPixels %s%u, "
                "vglReadPixels %s%u",
                (unsigned)r->tex, (unsigned)r->fbo, src, type, width, (unsigned)stride, got_stride,
                ok ? "copied" : "NOT READ", (unsigned)((size_t)r->w * r->h), (unsigned)lit_memory,
                tried_readpixels ? "" : "not tried ", (unsigned)lit_readpixels,
                tried_vgl ? "" : "not tried ", (unsigned)lit_vgl);
    }
}

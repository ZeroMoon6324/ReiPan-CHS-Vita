#pragma once
// The Vita-only entry points reipan_graph3d.cpp declares for itself, declared
// once here for the files that implement them (vita_draw3d.cpp: VitaImpl_*
// there, see vita_impl_names.h) and stand in front of them (vita_rft.cpp);
// and the render-frontend thread's half of a resident draw.

#include <stdint.h>

#include "reipan/rendering/reipan_renderer.h"

extern "C" {
void *ReiPan_VitaBeginIndexedMesh(unsigned int vertex_count, const unsigned short *indices,
                                  unsigned int index_count, const sceGsTex0 *tex0,
                                  const float *local_world,
                                  const ReiPanLightState *fragment_lights,
                                  const void *texture, int *handled);
void ReiPan_VitaEndIndexedMesh(int commit);
int ReiPan_VitaDrawIndexedMesh(const ReiPanResidentVertex *vertices, unsigned int vertex_count,
                               const unsigned short *indices, unsigned int index_count,
                               const float *rgba, const sceGsTex0 *tex0,
                               const float *local_world,
                               const ReiPanLightState *fragment_lights, const void *texture);
void ReiPan_VitaColourHint(const void *key, unsigned long long version);
}

// A resident draw the game thread has already decided (vita_rft.cpp): every
// check ReiPan_RendererDrawResidentMesh() makes before SetupDraw3D() passed
// there, against its own copy of the meshes and the camera, and the mvp is
// worked out.  What is left -- the range's buffers, the colours, the draw --
// runs on the render-frontend thread (vita_draw3d.cpp).
struct VitaRftResident
{
    unsigned int mesh;
    unsigned int first_vertex;
    unsigned int vertex_count;
    unsigned int first_index;
    unsigned int index_count;
    uint32_t has_tex0;
    uint64_t tex0;                  // the sceGsTex0 bits
    const void *texture;            // a ReiPan_RendererResolveTexture() handle
    const void *hint_key;           // ReiPan_VitaColourHint(), NULL for none
    unsigned long long hint_version;
    float mvp[16];
    float world[16];                // local -> world, for the lit program
};
// rgba NULL: the hint says the range already holds these colours.  False when
// nothing was drawn.
bool VitaRftResidentDraw(const VitaRftResident &c, const float *rgba,
                         const ReiPanLightState *lights);
// Resident draws whose colours the hint promised but the range did not hold.
uint32_t VitaRftTakeHintMisses(void);

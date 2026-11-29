#ifndef REIPAN_CRT_H
#define REIPAN_CRT_H

#include "reipan_config.h"

/* Defaults and control ranges from MikuPan-SimplifiedChinese's CRT panel. */
struct ReiPan_CrtField
{
    const char *key;
    const char *label;
    float ReiPan_ConfigCrt::*member;
    float initial;
    float minimum;
    float maximum;
    float step;
};

inline constexpr ReiPan_CrtField kReiPanCrtFields[] = {
    {"strength", "Strength", &ReiPan_ConfigCrt::strength, 1.0f, 0.0f, 1.0f, 0.01f},
    {"curvature", "Curvature", &ReiPan_ConfigCrt::curvature, 0.08f, 0.0f, 0.30f, 0.001f},
    {"overscan", "Overscan", &ReiPan_ConfigCrt::overscan, 0.02f, 0.0f, 0.12f, 0.001f},
    {"scanline_strength", "Scanline Strength", &ReiPan_ConfigCrt::scanline_strength, 0.18f, 0.0f, 1.0f, 0.01f},
    {"scanline_scale", "Scanline Scale", &ReiPan_ConfigCrt::scanline_scale, 1.0f, 0.25f, 3.0f, 0.01f},
    {"scanline_thickness", "Scanline Thickness", &ReiPan_ConfigCrt::scanline_thickness, 1.6f, 0.5f, 4.0f, 0.01f},
    {"mask_strength", "Mask Strength", &ReiPan_ConfigCrt::mask_strength, 0.22f, 0.0f, 1.0f, 0.01f},
    {"mask_scale", "Mask Scale", &ReiPan_ConfigCrt::mask_scale, 1.0f, 0.5f, 4.0f, 0.01f},
    {"vignette_strength", "Vignette Strength", &ReiPan_ConfigCrt::vignette_strength, 0.25f, 0.0f, 1.0f, 0.01f},
    {"vignette_size", "Vignette Size", &ReiPan_ConfigCrt::vignette_size, 0.78f, 0.25f, 1.25f, 0.01f},
    {"chroma_offset", "Chroma Offset", &ReiPan_ConfigCrt::chroma_offset, 0.75f, 0.0f, 3.0f, 0.01f},
    {"blend_strength", "Blend Strength", &ReiPan_ConfigCrt::blend_strength, 0.15f, 0.0f, 1.0f, 0.01f},
    {"blend_radius", "Blend Radius", &ReiPan_ConfigCrt::blend_radius, 0.75f, 0.0f, 3.0f, 0.01f},
    {"noise_strength", "Noise", &ReiPan_ConfigCrt::noise_strength, 0.02f, 0.0f, 0.15f, 0.001f},
    {"flicker_strength", "Flicker", &ReiPan_ConfigCrt::flicker_strength, 0.02f, 0.0f, 0.10f, 0.001f},
    {"glow_strength", "Glow", &ReiPan_ConfigCrt::glow_strength, 0.08f, 0.0f, 0.50f, 0.01f},
};

inline constexpr ReiPan_ConfigCrt kReiPanCrtDefaults = [] {
    ReiPan_ConfigCrt defaults{};
    for (const auto &field : kReiPanCrtFields)
        defaults.*field.member = field.initial;
    return defaults;
}();

#endif

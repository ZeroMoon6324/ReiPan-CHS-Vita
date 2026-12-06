#include "mikupan_common.hlsli"

struct PSInput
{
    float4 position : SV_Position;
    float2 vUV : TEXCOORD0;
    float2 vDstUV : TEXCOORD1;
    float4 uColor : TEXCOORD2;
    float4 fogW : TEXCOORD3;
};

/*
 * FF3 SubDither3 with GS ALPHA = 0x41.
 *
 * On hardware each of the three passes is:
 *
 *   C_out = clamp8( C_d + ((C_d - C_s) * A_s >> 7) )
 *
 * with C_s the MODULATE result (dither sheet grey * vertex colour), A_s the
 * MODULATE alpha ((T_a * V_a) >> 7, in 0x80 units) and C_d the destination
 * colour.  ALPHA 0x41 selects A=Cd, B=Cs, C=As, D=Cd; 0x49 (type 6) is a
 * different equation and keeps the fixed-function DST_ADD path.
 *
 * The renderer captures the live scene at the first pass' queue point, so this
 * one shader can apply the three passes in order, in integers, exactly as the
 * GS did.  Two UNORM passes would clip the intermediate colour and are not
 * equivalent. Read the destination at this fragment's pixel. The grain
 * quad's half-pixel offset is only for its coverage and noise coordinates.
 */
float4 main(PSInput input) : SV_Target0
{
    float2 sceneUv = input.position.xy / uRenderSize.xy;
    float4 scene = uAuxTexture.SampleLevel(uAuxTextureSampler, sceneUv, 0.0);
    int3 cd = (int3)round(saturate(scene.rgb) * 255.0);

    [unroll]
    for (int pass = 0; pass < 3; pass++)
    {
        if ((float)pass >= uDither041Meta.w)
        {
            break;
        }

        float4 rect = pass == 0 ? uDither041Uv0
                    : (pass == 1 ? uDither041Uv1 : uDither041Uv2);
        float2 uv = lerp(rect.xy, rect.zw, input.vUV);
        float4 texel = uTexture.Sample(uTextureSampler, uv);

        // GS MODULATE: C_s = min(C_t * C_f >> 7, 255), A_s = min(T_a * V_a >> 7, 255).
        int3 cs = (int3)round(saturate(texel.rgb * input.uColor.rgb) * 255.0);
        int ta = (int)round(texel.a * 128.0);
        int va = (int)round(pass == 0 ? uDither041Meta.x
                           : (pass == 1 ? uDither041Meta.y : uDither041Meta.z));
        // GS MODULATE alpha is an unsigned 8-bit channel: the shift result is
        // clamped to 255 before it feeds either the alpha test or the blend.
        int as = min((ta * va) >> 7, 255);

        // The GS alpha test runs on the same clamped post-texture-function
        // alpha that the blend uses, per pass.
        float test_alpha = (float)as / 128.0;
        if (MikuPanAlphaTestFails(test_alpha))
        {
            continue;
        }

        int3 outc;
        outc.x = cd.x + (((cd.x - cs.x) * as) >> 7);
        outc.y = cd.y + (((cd.y - cs.y) * as) >> 7);
        outc.z = cd.z + (((cd.z - cs.z) * as) >> 7);
        cd = clamp(outc, 0, 255);
    }

    // The dither draws sit over the finished scene, so the visible target's
    // alpha is not read back; keep it opaque for the later capture consumers.
    return float4((float3)cd / 255.0, 1.0);
}

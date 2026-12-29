#include "include/common.hlsl"

// moonlight-fixed: set only when an HDR display is streamed as SDR; reads as 0 when unbound
cbuffer hdr_to_sdr_cbuffer : register(b1) {
    float sdr_white_scale; // 80 nits / the display's SDR white level
};

// scRGB from an HDR display to linear SDR. Everything up to SDR white comes out exactly as an
// SDR display would show it. Brighter colors keep their hue instead of clipping per channel,
// and fade part of the way to white the brighter they are.
float3 HDRToSDR(float3 rgb)
{
    rgb = max(rgb * sdr_white_scale, 0);
    float peak = max(max(rgb.r, rgb.g), max(rgb.b, 1));
    return lerp(rgb / peak, 1, 0.5 * (1 - 1 / peak));
}

float3 CONVERT_FUNCTION(float3 input)
{
    if (sdr_white_scale > 0) {
        input = HDRToSDR(input);
    }

    return ApplySRGBCurve(saturate(input));
}

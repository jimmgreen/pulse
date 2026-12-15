// tile_liquid_glass.hlsl - Single-pass macOS Tahoe Liquid Glass pixel shader (ps_4_0).
// Samples native-resolution sharp & optional 1/4-res frosted inputs directly (ZERO intermediate
// 4K upscale passes), executing convex superellipse bezel Snell refraction, 3-channel RGB prism
// dispersion, crisp Gaussian frost + soft frosted blend, Apple Vibrancy saturation boost, tint +
// white veil + ALU Interleaved Gradient Noise dither, and CPU-precomputed SDF Fresnel specular rim.
//
// Input 0: Native sharp wallpaper / live capture bitmap [0..sharp_w, 0..sharp_h]
// Input 1: Optional 1/4-res frosted backdrop bitmap [0..frost_w, 0..frost_h]

#define D2D_INPUT_COUNT 2
#define D2D_INPUT0_COMPLEX
#define D2D_INPUT1_COMPLEX
#define D2D_REQUIRES_SCENE_POSITION
#include "d2d1effecthelpers.hlsli"

cbuffer Constants : register(b0) {
    float4 c_rect_xywh;       // [0] left_px, top_px, width_px, height_px (target physical pixels)
    float4 c_optics;          // [1] radius_px, bezel_px, ior, bezel_slope
    float4 c_refract;         // [2] dmax_px, inv_snell_max, chromatic_spread, dpi_scale
    float4 c_blur_vib;        // [3] sigma_px, frost_mix, vibrancy, overall_opacity
    float4 c_tint;            // [4] tint.r, tint.g, tint.b, tint.a
    float4 c_surface;         // [5] veil_eff, dither_alpha, rim_gain, flags (bit0=has_frost, bit1=snap_px)
    float4 c_bounds_px;       // [6] valid_min_x, valid_min_y, valid_max_x, valid_max_y (target px)
    float4 c_src_scale;       // [7] sharp_scale_x, sharp_scale_y, frost_scale_x, frost_scale_y
    float4 c_src_max_px;      // [8] sharp_w - 0.5, sharp_h - 0.5, frost_w - 0.5, frost_h - 0.5
    float4 c_rim_dir;         // [9] key_dir.x, key_dir.y, rim_band_px, rim_stroke_strength
    float4 c_rim_pts;         // [10] key_pt.x, key_pt.y, fill_pt.x, fill_pt.y
    float4 c_rim_coeff;       // [11] inv_span_diag, dark_outer_a, corner_gain_mul, amb_a
};

float3 SampleFrost(float2 pos, float2 off, float2 org1, float2 inv1) {
    float2 scene_p = clamp(pos + off, c_bounds_px.xy + 0.5, c_bounds_px.zw - 0.5);
    float2 frost_px = clamp((scene_p - c_bounds_px.xy) * c_src_scale.zw, float2(0.5, 0.5), c_src_max_px.zw);
    return InputTexture1.SampleLevel(InputSampler1, (org1 + frost_px) * inv1, 0.0).rgb;
}

float3 SampleSharpSingle(float2 pos, float2 off, float2 org0, float2 inv0) {
    float2 scene_p = clamp(pos + off, c_bounds_px.xy + 0.5, c_bounds_px.zw - 0.5);
    float2 src_px = clamp((scene_p - c_bounds_px.xy) * c_src_scale.xy, float2(0.5, 0.5), c_src_max_px.xy);
    return InputTexture0.SampleLevel(InputSampler0, (org0 + src_px) * inv0, 0.0).rgb;
}

// Exact-marginal hardware-bilinear Gaussian pre-filter unified for interior and refracting bezel:
// - When step_px <= 1.0, 4 symmetric hardware-bilinear taps at (±0.46*step_px, ±0.46*step_px)
//   are algebraically identical to the separable [0.23, 0.54, 0.23]^2 9-tap kernel (2.25x fewer fetches).
// - When step_px > 1.0, 5 taps (0.54 * center + 0.115 * 4 diagonal taps at ±step_px) match BOTH the
//   exact 1D [0.23, 0.54, 0.23] X/Y marginal profiles AND exact 2D variance (0.46 * step_px^2) of the
//   original 9-tap kernel with zero phase inversion and 1.80x fewer 4K texture fetches.
float3 SampleGlassTap(float2 pos, float2 off, float2 org0, float2 inv0,
                      float2 org1, float2 inv1, float sigma, float frost_mix, bool has_frost, bool bezel) {
    float3 result = float3(0.0, 0.0, 0.0);
    [branch]
    if (frost_mix >= 0.998 && has_frost) {
        result = SampleFrost(pos, off, org1, inv1);
    } else {
        float3 sharp_col = float3(0.0, 0.0, 0.0);
        const float min_sigma = bezel ? 0.45 : 0.35;
        [branch]
        if (sigma <= min_sigma) {
            sharp_col = SampleSharpSingle(pos, off, org0, inv0);
        } else {
            float step_px = clamp(sigma * (bezel ? 1.05 : 1.10), 0.6, bezel ? 3.0 : 3.2);
            float2 min_src = max(float2(0.5, 0.5), 0.5 * c_src_scale.xy);
            float2 max_src = max(min_src, min(c_src_max_px.xy, (c_bounds_px.zw - c_bounds_px.xy - 0.5) * c_src_scale.xy));
            float2 base_src = (pos + off - c_bounds_px.xy) * c_src_scale.xy;
            float2 base_uv = (org0 + base_src) * inv0;
            float2 uv_min = (org0 + min_src) * inv0;
            float2 uv_max = (org0 + max_src) * inv0;
            [branch]
            if (step_px <= 1.0) {
                float2 duv = (step_px * 0.46) * c_src_scale.xy * inv0;
                float2 off_pm = float2(duv.x, -duv.y);
                sharp_col = 0.25 * (
                    InputTexture0.SampleLevel(InputSampler0, clamp(base_uv + duv, uv_min, uv_max), 0.0).rgb +
                    InputTexture0.SampleLevel(InputSampler0, clamp(base_uv - duv, uv_min, uv_max), 0.0).rgb +
                    InputTexture0.SampleLevel(InputSampler0, clamp(base_uv + off_pm, uv_min, uv_max), 0.0).rgb +
                    InputTexture0.SampleLevel(InputSampler0, clamp(base_uv - off_pm, uv_min, uv_max), 0.0).rgb);
            } else {
                float2 duv = step_px * c_src_scale.xy * inv0;
                float2 off_pm = float2(duv.x, -duv.y);
                float3 sc = InputTexture0.SampleLevel(InputSampler0, clamp(base_uv, uv_min, uv_max), 0.0).rgb;
                float3 s4 =
                    InputTexture0.SampleLevel(InputSampler0, clamp(base_uv + duv, uv_min, uv_max), 0.0).rgb +
                    InputTexture0.SampleLevel(InputSampler0, clamp(base_uv - duv, uv_min, uv_max), 0.0).rgb +
                    InputTexture0.SampleLevel(InputSampler0, clamp(base_uv + off_pm, uv_min, uv_max), 0.0).rgb +
                    InputTexture0.SampleLevel(InputSampler0, clamp(base_uv - off_pm, uv_min, uv_max), 0.0).rgb;
                sharp_col = sc * 0.54 + s4 * 0.115;
            }
        }
        result = sharp_col;
        [branch]
        if (frost_mix > 0.002 && has_frost) {
            result = lerp(sharp_col, SampleFrost(pos, off, org1, inv1), frost_mix);
        }
    }
    return result;
}

D2D_PS_ENTRY(main) {
    bool snap_px = (c_surface.w >= 1.5);
    bool has_frost = ((c_surface.w - (snap_px ? 2.0 : 0.0)) > 0.5);
    float2 raw_pos = D2DGetScenePosition().xy;
    float2 pos = snap_px ? (floor(raw_pos) + 0.5) : raw_pos;
    float2 half_sz = c_rect_xywh.zw * 0.5;
    float2 center = c_rect_xywh.xy + half_sz;
    float2 p = pos - center;
    float r = clamp(c_optics.x, 0.0, min(half_sz.x, half_sz.y));

    // Exact rounded-rectangle SDF and outward unit normal.
    float2 q = abs(p) - (half_sz - r);
    float sdf;
    float2 n;
    if (q.x > 0.0 && q.y > 0.0) {
        float len = length(q);
        sdf = len - r;
        n = (len > 1e-6) ? (q / len) : float2(0.70710678, 0.70710678);
    } else if (q.x > q.y) {
        sdf = q.x - r;
        n = float2(1.0, 0.0);
    } else {
        sdf = q.y - r;
        n = float2(0.0, 1.0);
    }
    if (p.x < 0.0) n.x = -n.x;
    if (p.y < 0.0) n.y = -n.y;

    float cov = saturate(0.5 - sdf);
    float4 final_out = float4(0.0, 0.0, 0.0, 0.0);
    [branch]
    if (cov > 0.0005) {
        float depth = max(0.0, -sdf);
        float mag = 0.0;
        [branch]
        if (c_refract.x > 0.001 && depth < c_optics.y) {
            float x = max(depth / max(1.0, c_optics.y), 1e-4);
            float u = 1.0 - x;
            float u3 = u * u * u;
            float u4 = u3 * u;
            float dh = u3 / pow(max(1e-6, 1.0 - u4), 0.75) * max(0.1, c_optics.w);
            float theta_in = atan(dh);
            float sin_out = clamp(sin(theta_in) / max(1.01, c_optics.z), -0.9999, 0.9999);
            float theta_out = asin(sin_out);
            float snell = tan(theta_in - theta_out) * c_refract.y;
            mag = c_refract.x * saturate(snell);
        }
        float2 disp = -n * mag;

        float4 uv0 = D2DGetInputCoordinate(0);
        float4 uv1 = D2DGetInputCoordinate(1);
        float2 inv0 = uv0.zw;
        float2 inv1 = uv1.zw;
        float2 raw_org0 = uv0.xy / inv0 - raw_pos;
        float2 raw_org1 = uv1.xy / inv1 - raw_pos;
        float2 org0 = snap_px ? round(raw_org0) : raw_org0;
        float2 org1 = snap_px ? round(raw_org1) : raw_org1;
        float sigma = c_blur_vib.x;
        float frost_mix = c_blur_vib.y;
        float spread = c_refract.z;

        float3 rgb = float3(0.0, 0.0, 0.0);
        [branch]
        if (mag > 0.25 && spread > 0.001) {
            rgb.r = SampleGlassTap(pos, disp * (1.0 + spread), org0, inv0, org1, inv1, sigma, frost_mix, has_frost, true).r;
            rgb.g = SampleGlassTap(pos, disp,                  org0, inv0, org1, inv1, sigma, frost_mix, has_frost, true).g;
            rgb.b = SampleGlassTap(pos, disp * (1.0 - spread), org0, inv0, org1, inv1, sigma, frost_mix, has_frost, true).b;
        } else {
            rgb = SampleGlassTap(pos, disp, org0, inv0, org1, inv1, sigma, frost_mix, has_frost, false);
        }

        // Apple Vibrancy saturation boost (Rec.709 luminance).
        float lum = dot(rgb, float3(0.2126, 0.7152, 0.0722));
        rgb = saturate(lerp(float3(lum, lum, lum), rgb, c_blur_vib.z));

        // Body tint + precomputed interior white veil.
        rgb = lerp(rgb, c_tint.rgb, c_tint.a);
        rgb = lerp(rgb, float3(1.0, 1.0, 1.0), c_surface.x);

        // ALU Interleaved Gradient Noise anti-banding dither (zero SFU sincos, uniform [0,1)).
        [branch]
        if (c_surface.y > 0.0005) {
            float2 cell = floor(pos);
            float h = frac(52.9829189 * frac(dot(cell, float2(0.06711056, 0.00583715))));
            rgb = lerp(rgb, float3(h, h, h), c_surface.y);
        }

        // CPU-precomputed SDF directional specular rim + dual-corner catchlight.
        float rim_gain = c_surface.z;
        float rim_stroke = c_rim_dir.w;
        float band = c_rim_dir.z;
        [branch]
        if ((rim_gain > 0.001 || rim_stroke > 0.001) && depth <= band) {
            float px = max(0.5, c_refract.w);
            float2 key_dir = c_rim_dir.xy;
            if (rim_gain > 0.001) {
                float soft = 1.0 - depth / band;
                soft = soft * soft * soft;
                float edge_profile = 0.84 * exp(-depth / (0.65 * px)) + 0.18 * soft;

                float top_v = max(-n.y, 0.0);
                float bot_v = max(n.y, 0.0);
                float diag_key = max(dot(n, key_dir), 0.0);
                float diag_fill = max(dot(n, -key_dir), 0.0);
                float angular = 0.16 + 0.42 * (top_v * top_v) + 0.36 * (bot_v * bot_v) +
                                0.52 * (diag_key * diag_key * diag_key) +
                                0.32 * (diag_fill * diag_fill * diag_fill);
                float rim_a = saturate(edge_profile * angular * rim_gain);
                rgb = rgb * (1.0 - rim_a) + rim_a;
            }

            if (rim_stroke > 0.001 && depth <= 2.6 * px) {
                if (c_rim_coeff.y > 0.0005 && depth <= 1.2 * px) {
                    float outer_ring = saturate(1.0 - abs(depth - 0.5 * px) / (0.65 * px));
                    float dark_a = c_rim_coeff.y * outer_ring;
                    rgb = rgb * (1.0 - dark_a);
                }
                float inv_ring = 1.0 / (0.70 * px);
                float ring1 = saturate(1.0 - abs(depth - 1.0 * px) * inv_ring);
                float ring2 = saturate(1.0 - abs(depth - 2.0 * px) * inv_ring);
                float dk = saturate(1.0 - length(pos - c_rim_pts.xy) * c_rim_coeff.x);
                float df = saturate(1.0 - length(pos - c_rim_pts.zw) * c_rim_coeff.x);
                float corner_a = (0.42 * dk * dk + 0.20 * df * df) * c_rim_coeff.z;
                float stroke_a = saturate((corner_a * (0.85 * ring1 + 0.10 * ring2)) + c_rim_coeff.w * ring1);
                rgb = rgb * (1.0 - stroke_a) + stroke_a;
            }
        }

        float out_a = cov * c_blur_vib.w;
        final_out = float4(saturate(rgb) * out_a, out_a);
    }
    return final_out;
}

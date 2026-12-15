// dock_genie.hlsl - Single-pass GPU Vertex-Warp + Anti-Aliased Rounded-Edge Pixel Shader
// for Pulse Dock Genie (macOS curved S-funnel) & Scale minimize/restore animations.
// Compiled offline via fxc.exe (vs_4_0 / ps_4_0) — zero runtime shader compilation.

cbuffer GenieParams : register(b0) {
    float4 win_rect;    // x0, y0, x1, y1 in canvas pixels
    float4 dock_rect;   // dx0, dy0, dx1, dy1 in canvas pixels
    float4 canvas_tex;  // inv_canvas_w, inv_canvas_h, tex_w, tex_h
    float4 anim_params; // progress [0..1], corner_rad_tex_px, style (0=Genie,1=Scale), dock_edge (0=Bot,1=Left,2=Right)
};

struct PSIn {
    float4 pos   : SV_POSITION;
    float2 uv    : TEXCOORD0;
    float  alpha : TEXCOORD1;
};

static const float kPi = 3.14159265358979323846f;
static const uint kGridCols = 32u;
static const uint kGridRows = 96u;
static const uint kGridStride = kGridCols + 1u; // 33

float Smooth01(float a, float b, float x) {
    const float t = saturate((x - a) / max(1e-5f, b - a));
    return t * t * (3.0f - 2.0f * t);
}

float EaseOutCubic(float t) {
    const float u = 1.0f - saturate(t);
    return 1.0f - u * u * u;
}

// Cubic in, quadratic out (C1 continuous at 0.5): gathers speed into the funnel and lands
// crisply inside the Dock icon without parking on top of it.
float EaseInCubicOutQuad(float t) {
    t = saturate(t);
    if (t < 0.5f) {
        return 3.2f * t * t * t;
    }
    const float u = 1.0f - t;
    return 1.0f - 2.4f * u * u;
}

PSIn VSMain(uint vid : SV_VertexID) {
    const uint row = vid / kGridStride;
    const uint col = vid - row * kGridStride;
    const float f_col = (float)col / (float)kGridCols;
    const float f_row = (float)row / (float)kGridRows;

    const float p = saturate(anim_params.x);
    const bool is_scale = (anim_params.z > 0.5f);
    const bool is_side = (!is_scale && anim_params.w > 0.5f);

    // Orient the 96-segment high-density axis along the curved funnel direction on ALL edges
    // (Bottom uses vertical rows; Left/Right use horizontal cols).
    const float u = is_side ? f_row : f_col;
    const float v = is_side ? f_col : f_row;

    const float x0 = win_rect.x;
    const float y0 = win_rect.y;
    const float x1 = win_rect.z;
    const float y1 = win_rect.w;
    const float dx0 = dock_rect.x;
    const float dy0 = dock_rect.y;
    const float dx1 = dock_rect.z;
    const float dy1 = dock_rect.w;

    float px = 0.0f;
    float py = 0.0f;

    if (is_scale) {
        const float e = EaseInCubicOutQuad(Smooth01(0.0f, 0.94f, p));
        px = lerp(lerp(x0, dx0, e), lerp(x1, dx1, e), u);
        py = lerp(lerp(y0, dy0, e), lerp(y1, dy1, e), v);
    } else {
        const float pinch = Smooth01(0.0f, 0.42f, p);
        const float near_slide = EaseOutCubic(Smooth01(0.0f, 0.62f, p));
        const float far_slide = EaseInCubicOutQuad(saturate((p - 0.16f) / 0.78f));

        if (is_side) {
            const bool to_left = (anim_params.w < 1.5f);
            const float cur_left_x = lerp(x0, dx0, to_left ? near_slide : far_slide);
            const float cur_right_x = lerp(x1, dx1, to_left ? far_slide : near_slide);
            const float funnel_far_x = to_left ? x1 : x0;
            const float funnel_near_x = to_left
                ? min(funnel_far_x - 16.0f, dx0)
                : max(funnel_far_x + 16.0f, dx1);
            const float inv_span = 1.0f / max(16.0f, abs(funnel_near_x - funnel_far_x));

            px = lerp(cur_left_x, cur_right_x, u);
            const float h = saturate((to_left ? (funnel_far_x - px) : (px - funnel_far_x)) * inv_span);
            const float s_raw = 0.5f * (1.0f - cos(kPi * h));
            const float s_curve = (s_raw > 1e-6f) ? pow(abs(s_raw), 1.15f) : 0.0f;
            const float wall_t = saturate(pinch * s_curve + far_slide * 0.12f * (1.0f - s_curve));
            py = lerp(lerp(y0, dy0, wall_t), lerp(y1, dy1, wall_t), v);
        } else {
            const float cur_top_y = lerp(y0, dy0, far_slide);
            const float cur_bot_y = lerp(y1, dy1, near_slide);
            const float funnel_start_y = y0;
            const float funnel_end_y = max(funnel_start_y + 16.0f, dy1);
            const float inv_span = 1.0f / (funnel_end_y - funnel_start_y);

            py = lerp(cur_top_y, cur_bot_y, v);
            const float h = saturate((py - funnel_start_y) * inv_span);
            const float s_raw = 0.5f * (1.0f - cos(kPi * h));
            const float s_curve = (s_raw > 1e-6f) ? pow(abs(s_raw), 1.15f) : 0.0f;
            const float wall_t = saturate(pinch * s_curve + far_slide * 0.12f * (1.0f - s_curve));
            px = lerp(lerp(x0, dx0, wall_t), lerp(x1, dx1, wall_t), u);
        }
    }

    float ndc_x = (px * canvas_tex.x) * 2.0f - 1.0f;
    float ndc_y = 1.0f - (py * canvas_tex.y) * 2.0f;

    // Final absorb into the icon centre while fading out.
    const float absorb_s = Smooth01(0.84f, 1.0f, p);
    if (absorb_s > 0.0f) {
        const float k = 1.0f - 0.32f * absorb_s;
        const float icon_cx_ndc = (((dx0 + dx1) * 0.5f) * canvas_tex.x) * 2.0f - 1.0f;
        const float icon_cy_ndc = 1.0f - (((dy0 + dy1) * 0.5f) * canvas_tex.y) * 2.0f;
        ndc_x = icon_cx_ndc + (ndc_x - icon_cx_ndc) * k;
        ndc_y = icon_cy_ndc + (ndc_y - icon_cy_ndc) * k;
    }

    PSIn o;
    o.pos = float4(ndc_x, ndc_y, 0.0f, 1.0f);
    o.uv = float2(u, v);
    o.alpha = 1.0f - Smooth01(0.88f, 1.0f, p);
    return o;
}

Texture2D tex0 : register(t0);
SamplerState samp0 : register(s0);

float4 PSMain(PSIn i) : SV_TARGET {
    const float4 c = tex0.Sample(samp0, i.uv);
    const float2 size = canvas_tex.zw;
    const float rad = max(0.5f, anim_params.y);
    const float2 d = abs(i.uv - 0.5f) * size;
    const float2 q = max(d - (size * 0.5f - rad), 0.0f);
    const float dist = length(q) - rad;
    const float aa = max(fwidth(dist), 0.75f);
    // Analytic AA coverage reaching 0 at the exact mesh perimeter eliminates jagged edge clipping
    // along curved diagonal funnel walls while keeping crisp Windows 11 rounded corners.
    const float edge = saturate(-dist / aa);
    const float factor = i.alpha * edge;
    return float4(c.rgb * factor, c.a * factor);
}

// Specialized instance shaders: premultiplied RGBA output over signed-distance coverage.
// Coverage rule, directional borders and lens compositing are documented in DEVELOPMENT.md.

#include "common.slang"

struct Instance {
    float4 quad;   // x0, y0, x1, y1 of the pixels it may touch (clipped on CPU)
    float4 box;    // the shape's or glyph's unclipped x, y, width, height
    float4 radii;  // top left, top right, bottom right, bottom left
    float4 clip;   // x0, y0, x1, y1 clip bounds applied to quad on CPU
    float4 c0;     // colour, straight; a lens's fold: its row, waist and span
    float4 c1;     // a gradient's or specular border's second colour; a lens's tint; a material's rim region
    float4 p0;     // by kind
    float4 p1;     // an image's or glyph's texture rectangle; a specular border's tail; a lens's blurred region
    float4 p2;     // a lens's saturation, scatter and rim curve; a turned instance's cosine, sine and centre
    uint4 meta;    // kind, texture, element, flags
};

static const uint FILL = 1, GRADIENT = 2, BORDER = 3, ARC = 4, SHADOW = 5, IMAGE = 6, GLYPH = 7, LENS = 8, MATERIAL = 9;
static const uint COLOUR_GLYPH = 1, INST_RIM_SOFT = 2, TURNED = 4, INST_FORCE_FALLBACK = 8, INST_GLASS = 16,
                  INST_FOLD_EMPTY = 32;
static const uint MAX_LENSES = 64u;

struct GpuMaterial {
    float4 base_colour;
    float4 emission;
    float4 absorption_glow;
    float4 tint;
    float4 rim_light_colour;
    float4 rim_light_colour2;
    float4 fallback_tail;
    float4 surface;
    float4 optics;
    float4 grade;
    float4 depth_rim;
    uint4 meta;
};

struct GpuStudioLight {
    float4 dir_hx;
    float4 right_hy;
    float4 radiance;
};

struct GpuStudio {
    GpuStudioLight lights[4];
    float4 ambient_zenith;
    float4 ambient_horizon;
    float4 ambient_nadir;
    uint4 meta;
};

#if defined(UMBER_WGSL) || defined(UMBER_VK_PAGED)
// Each textured draw binds a 16-texture page in set 1 and carries its slot table in Frame.pages.
static const uint PAGE = 16;
struct Frame {
    float2 viewport;  // the target's size in pixels
    uint first;       // the first instance of this draw
    uint lens_base;   // the texture a lens's own number counts from
    float text_inv_gamma; // reciprocal text gamma (1.0 disables gamma compensation)
    float text_contrast;  // perceptual dark-on-light text edge contrast
    uint4 pages[PAGE / 4]; // the texture slot each binding of the page holds
#ifdef UMBER_WGSL
    float4 page_extents[PAGE / 2]; // logical (w, h) in texels per binding for size-class lens reuse
#endif
};
#ifdef UMBER_WGSL
[[vk::binding(2, 0)]] ConstantBuffer<Frame> frame;
#else
[[vk::push_constant]] ConstantBuffer<Frame> frame;
#endif
[[vk::binding(1, 0)]] SamplerState linear_sampler;
#define PAGE_TEXTURE(k) [[vk::binding(k, 1)]] Texture2D page_##k;
PAGE_TEXTURE(0) PAGE_TEXTURE(1) PAGE_TEXTURE(2) PAGE_TEXTURE(3) PAGE_TEXTURE(4) PAGE_TEXTURE(5) PAGE_TEXTURE(6)
PAGE_TEXTURE(7) PAGE_TEXTURE(8) PAGE_TEXTURE(9) PAGE_TEXTURE(10) PAGE_TEXTURE(11) PAGE_TEXTURE(12)
PAGE_TEXTURE(13) PAGE_TEXTURE(14) PAGE_TEXTURE(15)
[[vk::binding(0, 2)]] StructuredBuffer<GpuMaterial> materials;
[[vk::binding(1, 2)]] ConstantBuffer<GpuStudio> studio;
#else
struct Frame {
    float2 viewport;  // the target's size in pixels
    uint first;       // the first instance of this draw
    uint lens_base;   // the texture a lens's own number counts from
    float text_inv_gamma; // reciprocal text gamma (1.0 disables gamma compensation)
    float text_contrast;  // perceptual dark-on-light text edge contrast
};
[[vk::push_constant]] ConstantBuffer<Frame> frame;
[[vk::binding(1, 0)]] Sampler2D textures[];
[[vk::binding(0, 1)]] StructuredBuffer<GpuMaterial> materials;
[[vk::binding(1, 1)]] ConstantBuffer<GpuStudio> studio;
#endif
[[vk::binding(0, 0)]] StructuredBuffer<Instance> instances;

#ifndef UMBER_WGSL
// Decoupled 32-byte GPU instance for sharp axis-aligned fills and monochrome atlas glyphs.
struct CompactInstance {
    float4 quad;
    uint4 data;
};

static const uint COMPACT_GLYPH_MINI = 1u;
static const uint COMPACT_GLYPH_EXACT = 2u;
static const uint COMPACT_IS_RECT = 4u;

[[vk::binding(2, 0)]] StructuredBuffer<CompactInstance> compact_instances;

// Active UV clamp bounds (u_lo, v_lo, u_hi, v_hi) for capacity-bucketed lens backdrops (0..63 main, 64..127 rim).
struct LensExtents {
    float4 bounds[2 * MAX_LENSES];
};
[[vk::binding(3, 0)]] ConstantBuffer<LensExtents> lens_extents;

float2 clamp_lens_uv(uint lens_idx, float2 uv) {
    float4 b = lens_extents.bounds[min(lens_idx, 2u * MAX_LENSES - 1u)];
    return clamp(uv * (b.xy + b.zw), b.xy, b.zw);
}
#endif

struct Out {
    float4 position : SV_Position;
    nointerpolation uint index : INDEX;
    // a turned instance's position turned back into its shape's own frame; a turn is affine, so it is
    // exact between the corners
    float2 turned : TURNED;
};

[shader("vertex")]
Out vertex_main(uint vertex : SV_VertexID, uint instance : SV_InstanceID) {
    uint index = frame.first + instance;
    float4 q = instances[index].quad;
    // two triangles: 0 1 2, 2 1 3 over the corners (x0 y0) (x1 y0) (x0 y1) (x1 y1)
    uint corner = vertex == 3 ? 2 : vertex == 4 ? 1 : vertex == 5 ? 3 : vertex;
    float2 p = float2((corner & 1) != 0 ? q.z : q.x, (corner & 2) != 0 ? q.w : q.y);
    Out o;
    float2 ndc = p / frame.viewport * 2.0 - 1.0;
#ifdef UMBER_WGSL
    ndc.y = -ndc.y;
#endif
    o.position = float4(ndc, 0.0, 1.0);
    o.index = index;
    float4 t = instances[index].p2;
    float2 d = p - t.zw;
    o.turned = (instances[index].meta.w & TURNED) != 0 ? t.zw + float2(t.x * d.x + t.y * d.y, t.x * d.y - t.y * d.x) : p;
    return o;
}

float2 shape_pos(Instance i, Out input) {
    return (i.meta.w & TURNED) != 0 ? input.turned : input.position.xy;
}

// The share of [s - 1/2, s + 1/2] within [lo, hi].
float span_over(float s, float lo, float hi) {
    return max(0.0, min(s + 0.5, hi) - max(s - 0.5, lo));
}

// The coverage rule over a band WIDE pixels in from the outline of a shape THICK across.
float band_cover(float s, float thick, float wide) {
    s = min(s, thick * 0.5);
    float over = span_over(s, 0.0, thick);
    if (2.0 * wide < thick) {
        over -= span_over(s, wide, thick - wide);
    }
    return over;
}

// Perceptual gamma and dark-on-light contrast remap for monochrome glyph coverage.
float glyph_gamma_cover(float cover, float3 fg_srgb, float inv_gamma, float contrast) {
    float c = clamp(cover, 0.0, 1.0);
    if (c <= 0.0 || c >= 1.0 || (inv_gamma == 1.0 && contrast <= 0.0)) {
        return c;
    }
    float lum = clamp(dot(fg_srgb, float3(0.2126, 0.7152, 0.0722)), 0.0, 1.0);
    if (contrast > 0.0) {
        float k = contrast * (1.0 - lum);
        c = (c * (1.0 + k)) / (1.0 + k * c);
        if (c >= 1.0) {
            return 1.0;
        }
    }
    float a_dark = 1.0 - pow(1.0 - c, inv_gamma);
    float a_light = pow(c, inv_gamma);
    return lerp(a_dark, a_light, lum);
}

#if defined(UMBER_WGSL) || defined(UMBER_VK_PAGED)
uint find_page(uint t) {
    for (uint k = 0; k < PAGE; k++) {
        if (frame.pages[k / 4][k % 4] == t) {
            return k;
        }
    }
    return PAGE;
}

float4 sample_page(uint k, float2 uv) {
#define PAGE_CASE(k) case k: return page_##k.SampleLevel(linear_sampler, uv, 0.0);
    switch (k) {
    PAGE_CASE(0) PAGE_CASE(1) PAGE_CASE(2) PAGE_CASE(3) PAGE_CASE(4) PAGE_CASE(5) PAGE_CASE(6) PAGE_CASE(7)
    PAGE_CASE(8) PAGE_CASE(9) PAGE_CASE(10) PAGE_CASE(11) PAGE_CASE(12) PAGE_CASE(13) PAGE_CASE(14) PAGE_CASE(15)
    default: return float4(0.0);
    }
}

#ifdef UMBER_WGSL
float2 page_extent(uint k) {
    float4 pair = frame.page_extents[k >> 1];
    return (k & 1u) == 0u ? pair.xy : pair.zw;
}

float4 sample_lens_page(uint k, float2 uv) {
    float2 lsize = page_extent(k);
    uint pw = 1u;
    uint ph = 1u;
#define LENS_PAGE_CASE(idx) \
    case idx: { \
        page_##idx.GetDimensions(pw, ph); \
        float2 psize = float2(float(pw), float(ph)); \
        float2 use = lsize.x > 0.0 && lsize.y > 0.0 ? lsize : psize; \
        float2 clamped = clamp(uv * use, float2(0.5), use - float2(0.5)) / psize; \
        return page_##idx.SampleLevel(linear_sampler, clamped, 0.0); \
    }
    switch (k) {
    LENS_PAGE_CASE(0) LENS_PAGE_CASE(1) LENS_PAGE_CASE(2) LENS_PAGE_CASE(3)
    LENS_PAGE_CASE(4) LENS_PAGE_CASE(5) LENS_PAGE_CASE(6) LENS_PAGE_CASE(7)
    LENS_PAGE_CASE(8) LENS_PAGE_CASE(9) LENS_PAGE_CASE(10) LENS_PAGE_CASE(11)
    LENS_PAGE_CASE(12) LENS_PAGE_CASE(13) LENS_PAGE_CASE(14) LENS_PAGE_CASE(15)
    default: return float4(0.0);
    }
}
#endif

// Texture slot T, from the binding of the draw's page that holds it; nothing where none does.
float4 sample_texture(uint t, float2 uv) {
    return sample_page(find_page(t), uv);
}

// Paged glyph draws place the atlas (slot 0) at binding 0 of set 1.
float4 sample_atlas(uint t, float2 uv) {
    return page_0.SampleLevel(linear_sampler, uv, 0.0);
}
#else
float4 sample_texture(uint t, float2 uv) {
    return textures[NonUniformResourceIndex(t)].SampleLevel(uv, 0.0);
}

float4 sample_atlas(uint t, float2 uv) {
    return sample_texture(t, uv);
}
#endif

float4 border_colour(float4 c0, float4 c1, float4 p0, float tail, float2 rel) {
    float t = clamp(dot(rel, p0.yz) + 0.5, 0.0, 1.0);
    float4 c;
    if (p0.w < 1.5) {
        c = lerp(c0, c1, t);
    } else {
        float lo = clamp(t / 0.38, 0.0, 1.0);
        float hi = clamp((t - 0.62) / 0.38, 0.0, 1.0);
        c = lerp(lerp(c0, c1, lo), lerp(c1, c0, tail), hi);
    }
    return c;
}

// Untextured flat primitives: FILL, GRADIENT, BORDER (flat/gradient/specular) and PUNCH.
[shader("fragment")]
float4 flat_main(Out input) : SV_Target {
    Instance i = instances[input.index];
    float2 p = shape_pos(i, input);
    uint kind = i.meta.x;
    float2 centre = i.box.xy + 0.5 * i.box.zw;
    float2 half_size = 0.5 * i.box.zw;
    float thick = min(i.box.z, i.box.w);
    float4 colour = i.c0;
    float s = -rounded_box(p - centre, half_size, i.radii);
    float cover;
    if (kind == BORDER) {
        cover = band_cover(s, thick, i.p0.x);
        if (i.p0.w > 0.0) {
            colour = border_colour(i.c0, i.c1, i.p0, i.p1.x, p - centre);
        }
    } else {
        cover = span_over(min(s, thick * 0.5), 0.0, thick);
        if (kind == GRADIENT) {
            float t = clamp(dot(p - centre, i.p0.xy) + 0.5, 0.0, 1.0);
            colour = lerp(i.c0, i.c1, t);
        }
    }
    float a = colour.a * clamp(cover, 0.0, 1.0);
    return float4(colour.rgb * a, a);
}

#if defined(UMBER_WGSL) || defined(UMBER_VK_PAGED)
// Untextured analytic primitives: ARC and SHADOW.
[shader("fragment")]
float4 solid_main(Out input) : SV_Target {
    Instance i = instances[input.index];
    float2 p = shape_pos(i, input);
    float2 centre = i.box.xy + 0.5 * i.box.zw;
    float2 half_size = 0.5 * i.box.zw;
    float cover;
    if (i.meta.x == ARC) {
        float radius = min(i.box.z, i.box.w) * 0.5;
        float2 d = p - centre;
        cover = band_cover(radius - length(d), 2.0 * radius, i.p0.x);
        if (i.p0.z < 1.0) {
            float turn = atan2(d.x, -d.y) / (2.0 * 3.14159265);
            float along = frac(turn - i.p0.y + 1.0);
            cover = along <= i.p0.z ? cover : 0.0;
        }
    } else {
        float d = rounded_box(p - centre, half_size, float4(i.p0.y));
        cover = 0.5 - 0.5 * erf_of(d / (i.p0.x * 0.5 * 1.41421356));
    }
    float a = i.c0.a * clamp(cover, 0.0, 1.0);
    return float4(i.c0.rgb * a, a);
}

// Textured primitives: IMAGE and GLYPH.
[shader("fragment")]
float4 textured_main(Out input) : SV_Target {
    Instance i = instances[input.index];
    float2 p = shape_pos(i, input);
    float4 colour = i.c0;
    float cover = 1.0;
    if (i.meta.x == IMAGE) {
        float2 centre = i.box.xy + 0.5 * i.box.zw;
        float2 half_size = 0.5 * i.box.zw;
        float thick = min(i.box.z, i.box.w);
        cover = band_cover(-rounded_box(p - centre, half_size, i.radii), thick, 1e9);
        float2 uv = (p - i.box.xy) / i.box.zw;
        colour = i.c0 * sample_texture(i.meta.y, lerp(i.p1.xy, i.p1.zw, uv));
    } else {
        float2 origin = i.box.z > 0.0 ? i.box.xy : i.quad.xy;
        float2 extent = i.box.z > 0.0 ? i.box.zw : (i.quad.zw - i.quad.xy);
        float2 uv = (p - origin) / extent;
        float2 at = lerp(i.p1.xy, i.p1.zw, uv);
        float2 lo = i.p1.xy + 0.5 / 2048.0;
        float2 hi = i.p1.zw - 0.5 / 2048.0;
        float2 centre_uv = clamp(at, lo, hi);
        cover = sample_atlas(i.meta.y, centre_uv).r;
        if ((i.meta.w & COLOUR_GLYPH) != 0) {
            // Premultiplied RGBA in four planes, each one quarter of the atlas side.
            float green = sample_atlas(i.meta.y, centre_uv + float2(0.25, 0.0)).r;
            float blue = sample_atlas(i.meta.y, centre_uv + float2(0.0, 0.25)).r;
            float alpha = sample_atlas(i.meta.y, centre_uv + float2(0.25, 0.25)).r;
            return float4(cover, green, blue, alpha) * i.c0.a;
        }
        if (i.p0.x > 0.0) {
            // Take four samples over a minified pixel, staying in this glyph's padded rectangle.
            float2 d = 0.25 * (i.p1.zw - i.p1.xy) / extent;
            cover = 0.25 * (
                sample_atlas(i.meta.y, clamp(at - d, lo, hi)).r +
                sample_atlas(i.meta.y, clamp(at + float2(d.x, -d.y), lo, hi)).r +
                sample_atlas(i.meta.y, clamp(at + float2(-d.x, d.y), lo, hi)).r +
                sample_atlas(i.meta.y, clamp(at + d, lo, hi)).r);
        }
        cover = glyph_gamma_cover(cover, colour.rgb, frame.text_inv_gamma, frame.text_contrast);
    }
    float a = colour.a * clamp(cover, 0.0, 1.0);
    return float4(colour.rgb * a, a);
}
#endif

// A lens's outline at P: its rounded box's distance, drawn in at its fold (c0: the fold's row, its
// waist and span) by WAIST (1 - t^2)^2, t the row's distance from the fold over the span.
float lens_outline(Instance i, float2 p) {
    float d = rounded_box(p - (i.box.xy + 0.5 * i.box.zw), 0.5 * i.box.zw, i.radii);
    float t = (p.y - i.c0.x) / i.c0.z;
    if (i.c0.y > 0.0 && abs(t) < 1.0) {
        float b = 1.0 - t * t;
        d += i.c0.y * b * b;
    }
    return d;
}

// A lens over its surface: the blurred backdrop, read where its rim bends it to and, where the rim
// scatters, averaged from there inward, drawn from its grey by the saturation, the tint over it,
// dithered to the 8-bit target, its edge antialiased, premultiplied.
float4 lens_composite(Instance i, float2 p) {
    float4 region = i.p1;
    float reach = i.p0.x, band = i.p0.y, opacity = i.p0.z, dither = i.p0.w;
    float vivid = i.p2.x, scatter = i.p2.y, rim_curve = i.p2.z;
    float2 centre = i.box.xy + 0.5 * i.box.zw;
    float2 half_size = 0.5 * i.box.zw;
    float d;
    float2 g = float2(0.0);
    float n = 0.0;
    bool rim_active = band > 0.0 && (reach != 0.0 || scatter != 0.0);
    if (i.c0.y > 0.0) {
        // a fold's outline is no distance: over its change across a pixel, it is one at the edge
        d = lens_outline(i, p);
        g = float2(lens_outline(i, p + float2(0.5, 0.0)) - lens_outline(i, p - float2(0.5, 0.0)),
                   lens_outline(i, p + float2(0.0, 0.5)) - lens_outline(i, p - float2(0.0, 0.5)));
        n = length(g);
        d = n > 0.0 ? d / n : d;
    } else {
        d = rounded_box(p - centre, half_size, i.radii);
        if (rim_active && -d < band) {
            g = float2(rounded_box(p + float2(0.5, 0.0) - centre, half_size, i.radii) - rounded_box(p - float2(0.5, 0.0) - centre, half_size, i.radii),
                       rounded_box(p + float2(0.0, 0.5) - centre, half_size, i.radii) - rounded_box(p - float2(0.0, 0.5) - centre, half_size, i.radii));
            n = length(g);
        }
    }
    float2 q = p;
    float2 smear = float2(0.0);
    if (rim_active && -d < band) {
        float k = clamp(1.0 - (-d) / band, 0.0, 1.0);
        if (n > 0.0 && k > 0.0) {
            if (rim_curve > 0.0) {
                float2 local = p - centre;
                float r_corner = local.x < 0.0 ? (local.y < 0.0 ? i.radii.x : i.radii.w)
                                               : (local.y < 0.0 ? i.radii.y : i.radii.z);
                r_corner = min(r_corner, min(half_size.x, half_size.y));
                float2 inner = max(half_size - r_corner, float2(0.0));
                float edge_pos = 0.0;
                if (inner.x >= inner.y) {
                    if (inner.x > 0.0 && abs(local.x) < inner.x) {
                        edge_pos = clamp(1.0 - abs(local.x) / max(inner.x, 1.0), 0.0, 1.0);
                    }
                } else if (inner.y > 0.0 && abs(local.y) < inner.y) {
                    edge_pos = clamp(1.0 - abs(local.y) / max(inner.y, 1.0), 0.0, 1.0);
                }
                float taper = 1.0 - 0.45 * rim_curve * (edge_pos * edge_pos * (3.0 - 2.0 * edge_pos));
                float bend_k = lerp(k * k, k * k * k, rim_curve) * taper;
                float scatter_k = lerp(k, k * k, 0.5 * rim_curve) * taper;
                q = p + g / n * reach * bend_k;
                smear = -g / n * scatter * scatter_k;
            } else {
                q = p + g / n * reach * k * k;
                smear = -g / n * scatter * k;
            }
        }
    }
#ifdef UMBER_VK_PAGED
    // Paged Vulkan binds the lens's blurred backdrop directly at binding 0 of set 1.
    float3 c = page_0.SampleLevel(linear_sampler, clamp_lens_uv(i.meta.y, (q - region.xy) / region.zw), 0.0).rgb;
    if (dot(smear, smear) > 0.0) {
        for (int s = 1; s < 8; s++) {
            c += page_0.SampleLevel(linear_sampler,
                                    clamp_lens_uv(i.meta.y, (q + smear * (float(s) / 7.0) - region.xy) / region.zw),
                                    0.0)
                     .rgb;
        }
        c /= 8.0;
    }
#elif defined(UMBER_WGSL)
    uint slot = find_page(i.meta.y + frame.lens_base);
    float3 c = sample_lens_page(slot, (q - region.xy) / region.zw).rgb;
    if (dot(smear, smear) > 0.0) {
        for (int s = 1; s < 8; s++) {
            c += sample_lens_page(slot, (q + smear * (float(s) / 7.0) - region.xy) / region.zw).rgb;
        }
        c /= 8.0;
    }
#else
    uint t = i.meta.y + frame.lens_base;
    float3 c = sample_texture(t, clamp_lens_uv(i.meta.y, (q - region.xy) / region.zw)).rgb;
    if (dot(smear, smear) > 0.0) {
        for (int s = 1; s < 8; s++) {
            c += sample_texture(t, clamp_lens_uv(i.meta.y, (q + smear * (float(s) / 7.0) - region.xy) / region.zw))
                     .rgb;
        }
        c /= 8.0;
    }
#endif
    float grey = dot(c, float3(0.213, 0.715, 0.072));
    c = clamp(grey + (c - grey) * (1.0 + vivid), 0.0, 1.0);
    c = lerp(c, i.c1.rgb, i.c1.a);
    float noise = frac(52.9829189 * frac(dot(floor(p), float2(0.06711056, 0.00583715))));
    c += (noise - 0.5) * dither / 255.0;
    float coverage = clamp(0.5 - d, 0.0, 1.0) * opacity;
    return float4(c * coverage, coverage);
}

#if defined(UMBER_WGSL) || defined(UMBER_VK_PAGED)
// Glass lens composite primitive: LENS.
[shader("fragment")]
float4 lens_main(Out input) : SV_Target {
    Instance i = instances[input.index];
    return lens_composite(i, input.position.xy);
}
#else
// Bindless primary shader: single-draw batching for standard shapes and lenses.
[shader("fragment")]
float4 fragment_main(Out input) : SV_Target {
    Instance i = instances[input.index];
    float2 p = input.position.xy;
    if ((i.meta.w & TURNED) != 0) {
        // the pixel turned back about the turn's centre, into the shape's own frame
        p = input.turned;
    }
    uint kind = i.meta.x;
    float2 centre = i.box.xy + 0.5 * i.box.zw;
    float2 half_size = 0.5 * i.box.zw;
    float thick = min(i.box.z, i.box.w);
    float4 colour = i.c0;
    float cover = 1.0;
    if (kind == FILL || kind == GRADIENT || kind == IMAGE) {
        cover = band_cover(-rounded_box(p - centre, half_size, i.radii), thick, 1e9);
        if (kind == GRADIENT) {
            float t = clamp(dot(p - centre, i.p0.xy) + 0.5, 0.0, 1.0);
            colour = lerp(i.c0, i.c1, t);
        } else if (kind == IMAGE) {
            float2 uv = (p - i.box.xy) / i.box.zw;
            colour = i.c0 * sample_texture(i.meta.y, lerp(i.p1.xy, i.p1.zw, uv));
        }
    } else if (kind == BORDER) {
        cover = band_cover(-rounded_box(p - centre, half_size, i.radii), thick, i.p0.x);
    } else if (kind == ARC) {
        float radius = thick * 0.5;
        float2 d = p - centre;
        cover = band_cover(radius - length(d), 2.0 * radius, i.p0.x);
        if (i.p0.z < 1.0) {
            float turn = atan2(d.x, -d.y) / (2.0 * 3.14159265);
            float along = frac(turn - i.p0.y + 1.0);
            cover = along <= i.p0.z ? cover : 0.0;
        }
    } else if (kind == SHADOW) {
        float d = rounded_box(p - centre, half_size, float4(i.p0.y));
        cover = 0.5 - 0.5 * erf_of(d / (i.p0.x * 0.5 * 1.41421356));
    } else if (kind == GLYPH) {
        float2 origin = i.box.z > 0.0 ? i.box.xy : i.quad.xy;
        float2 extent = i.box.z > 0.0 ? i.box.zw : (i.quad.zw - i.quad.xy);
        float2 uv = (p - origin) / extent;
        float2 at = lerp(i.p1.xy, i.p1.zw, uv);
        float2 lo = i.p1.xy + 0.5 / 2048.0;
        float2 hi = i.p1.zw - 0.5 / 2048.0;
        float2 centre_uv = clamp(at, lo, hi);
        cover = sample_texture(i.meta.y, centre_uv).r;
        if ((i.meta.w & COLOUR_GLYPH) != 0) {
            // Premultiplied RGBA in four planes, each one quarter of the atlas side.
            float green = sample_texture(i.meta.y, centre_uv + float2(0.25, 0.0)).r;
            float blue = sample_texture(i.meta.y, centre_uv + float2(0.0, 0.25)).r;
            float alpha = sample_texture(i.meta.y, centre_uv + float2(0.25, 0.25)).r;
            return float4(cover, green, blue, alpha) * i.c0.a;
        }
        float2 step = (i.p1.zw - i.p1.xy) / extent;
        if (i.p0.x > 0.0) {
            // Take four samples over a minified pixel, staying in this glyph's padded rectangle.
            float2 d = 0.25 * step;
            cover = 0.25 * (
                sample_texture(i.meta.y, clamp(at - d, lo, hi)).r +
                sample_texture(i.meta.y, clamp(at + float2(d.x, -d.y), lo, hi)).r +
                sample_texture(i.meta.y, clamp(at + float2(-d.x, d.y), lo, hi)).r +
                sample_texture(i.meta.y, clamp(at + d, lo, hi)).r);
        }
        cover = glyph_gamma_cover(cover, colour.rgb, frame.text_inv_gamma, frame.text_contrast);
    } else if (kind == LENS) {
        return lens_composite(i, p);
    }
    float a = colour.a * clamp(cover, 0.0, 1.0);
    return float4(colour.rgb * a, a);
}
#endif

#ifndef UMBER_WGSL
float4 sample_atlas_fixed(float2 uv) {
#ifdef UMBER_VK_PAGED
    return page_0.SampleLevel(linear_sampler, uv, 0.0);
#else
    return textures[0].SampleLevel(uv, 0.0);
#endif
}

float4 unpack_rgba8(uint rgba) {
    precise float4 col_u = float4(float(rgba & 255u), float((rgba >> 8) & 255u),
                                  float((rgba >> 16) & 255u), float(rgba >> 24));
    precise float4 col = col_u / 255.0;
    return col;
}

struct CompactRectOut {
    float4 position : SV_Position;
    nointerpolation float4 colour : COLOR0;
};

[shader("vertex")]
CompactRectOut compact_rect_vert(uint vertex : SV_VertexID, uint instance : SV_InstanceID) {
    CompactInstance c = compact_instances[frame.first + instance];
    uint corner = vertex == 3 ? 2 : vertex == 4 ? 1 : vertex == 5 ? 3 : vertex;
    float2 p = float2((corner & 1) != 0 ? c.quad.z : c.quad.x, (corner & 2) != 0 ? c.quad.w : c.quad.y);
    float2 ndc = p / frame.viewport * 2.0 - 1.0;
    float4 col = unpack_rgba8(c.data.z);
    CompactRectOut o;
    o.position = float4(ndc, 0.0, 1.0);
    o.colour = float4(col.rgb * col.a, col.a);
    return o;
}

[shader("fragment")]
float4 compact_rect_frag(CompactRectOut input) : SV_Target {
    return input.colour;
}

struct CompactGlyphOut {
    float4 position : SV_Position;
    nointerpolation float4 origin_extent : TEXCOORD0;
    nointerpolation float4 uv_rect : TEXCOORD1;
    nointerpolation float4 colour : COLOR0;
    nointerpolation uint flags : TEXCOORD2;
};

void fill_compact_glyph_out(CompactInstance c, float4 col, inout CompactGlyphOut o) {
    float4 uv_px = float4(float(c.data.x & 0xffffu), float(c.data.x >> 16),
                          float(c.data.y & 0xffffu), float(c.data.y >> 16));
    if ((c.data.w & COMPACT_GLYPH_EXACT) != 0u) {
        o.origin_extent = float4(uv_px.xy - c.quad.xy, 0.0, 0.0);
        o.uv_rect = float4(0.0);
    } else {
        o.origin_extent = float4(c.quad.xy, c.quad.zw - c.quad.xy);
        o.uv_rect = uv_px * (1.0 / 2048.0);
    }
    o.colour = col;
    o.flags = c.data.w;
}

float eval_compact_glyph(CompactGlyphOut input) {
    if ((input.flags & COMPACT_GLYPH_EXACT) != 0u) {
        float2 at = (input.position.xy + input.origin_extent.xy) * (1.0 / 2048.0);
        return sample_atlas_fixed(at).r;
    }
    float2 origin = input.origin_extent.xy;
    float2 extent = input.origin_extent.zw;
    float2 uv = (input.position.xy - origin) / extent;
    float2 at = lerp(input.uv_rect.xy, input.uv_rect.zw, uv);
    float2 lo = input.uv_rect.xy + 0.5 / 2048.0;
    float2 hi = input.uv_rect.zw - 0.5 / 2048.0;
    if ((input.flags & COMPACT_GLYPH_MINI) != 0u) {
        float2 d = 0.25 * (input.uv_rect.zw - input.uv_rect.xy) / extent;
        return 0.25 * (
            sample_atlas_fixed(clamp(at - d, lo, hi)).r +
            sample_atlas_fixed(clamp(at + float2(d.x, -d.y), lo, hi)).r +
            sample_atlas_fixed(clamp(at + float2(-d.x, d.y), lo, hi)).r +
            sample_atlas_fixed(clamp(at + d, lo, hi)).r);
    }
    return sample_atlas_fixed(clamp(at, lo, hi)).r;
}

[shader("vertex")]
CompactGlyphOut compact_glyph_vert(uint vertex : SV_VertexID, uint instance : SV_InstanceID) {
    CompactInstance c = compact_instances[frame.first + instance];
    uint corner = vertex == 3 ? 2 : vertex == 4 ? 1 : vertex == 5 ? 3 : vertex;
    float2 p = float2((corner & 1) != 0 ? c.quad.z : c.quad.x, (corner & 2) != 0 ? c.quad.w : c.quad.y);
    float2 ndc = p / frame.viewport * 2.0 - 1.0;
    CompactGlyphOut o;
    o.position = float4(ndc, 0.0, 1.0);
    fill_compact_glyph_out(c, unpack_rgba8(c.data.z), o);
    return o;
}

[shader("fragment")]
float4 compact_glyph_frag(CompactGlyphOut input) : SV_Target {
    float cover = glyph_gamma_cover(eval_compact_glyph(input), input.colour.rgb, frame.text_inv_gamma,
                                    frame.text_contrast);
    float a = input.colour.a * clamp(cover, 0.0, 1.0);
    return float4(input.colour.rgb * a, a);
}

#ifndef UMBER_VK_PAGED
[shader("vertex")]
CompactGlyphOut compact_fast_vert(uint vertex : SV_VertexID, uint instance : SV_InstanceID) {
    CompactInstance c = compact_instances[frame.first + instance];
    uint corner = vertex == 3 ? 2 : vertex == 4 ? 1 : vertex == 5 ? 3 : vertex;
    float2 p = float2((corner & 1) != 0 ? c.quad.z : c.quad.x, (corner & 2) != 0 ? c.quad.w : c.quad.y);
    float2 ndc = p / frame.viewport * 2.0 - 1.0;
    float4 col = unpack_rgba8(c.data.z);
    CompactGlyphOut o;
    o.position = float4(ndc, 0.0, 1.0);
    if ((c.data.w & COMPACT_IS_RECT) != 0u) {
        o.origin_extent = float4(0.0);
        o.uv_rect = float4(0.0);
        o.colour = float4(col.rgb * col.a, col.a);
        o.flags = c.data.w;
    } else {
        fill_compact_glyph_out(c, col, o);
    }
    return o;
}

[shader("fragment")]
float4 compact_fast_frag(CompactGlyphOut input) : SV_Target {
    if ((input.flags & COMPACT_IS_RECT) != 0u) {
        return input.colour;
    }
    float cover = glyph_gamma_cover(eval_compact_glyph(input), input.colour.rgb, frame.text_inv_gamma,
                                    frame.text_contrast);
    float a = input.colour.a * clamp(cover, 0.0, 1.0);
    return float4(input.colour.rgb * a, a);
}
#endif
#endif

static const uint INST_SHADOW = 128;

float safe_hypot(float2 v) {
    float m = max(abs(v.x), abs(v.y));
    return m > 0.0 ? m * length(v / m) : 0.0;
}

float rounded_box_safe(float2 local, float2 half_size, float4 radii) {
    float r = local.x < 0.0 ? (local.y < 0.0 ? radii.x : radii.w) : (local.y < 0.0 ? radii.y : radii.z);
    float2 q = abs(local) - half_size + r;
    return safe_hypot(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - r;
}

// Analytic signed distance and outward unit gradient of a rounded box.
void rounded_box_grad(float2 local, float2 half_size, float4 radii, out float out_d, out float2 out_g) {
    float rho0 = max(min(half_size.x, half_size.y), 0.0);
    float r = local.x < 0.0 ? (local.y < 0.0 ? radii.x : radii.w) : (local.y < 0.0 ? radii.y : radii.z);
    r = clamp(r, 0.0, rho0);
    float2 s = float2(local.x < 0.0 ? -1.0 : 1.0, local.y < 0.0 ? -1.0 : 1.0);
    float2 q = abs(local) - half_size + r;
    if (q.x > 0.0 && q.y > 0.0) {
        float m = max(q.x, q.y);
        if (m > 1e18) {
            float2 unit_scale = q / m;
            float len = length(unit_scale);
            out_d = m * len - r;
            out_g = s * (unit_scale / len);
        } else {
            float len = length(q);
            out_d = len - r;
            out_g = len > 1e-7 ? s * (q / len) : s * 0.70710678;
        }
    } else if (q.x > q.y) {
        out_d = q.x - r;
        out_g = float2(s.x, 0.0);
    } else if (q.y > q.x) {
        out_d = q.y - r;
        out_g = float2(0.0, s.y);
    } else {
        out_d = q.x - r;
        out_g = s * 0.70710678;
    }
}

#ifdef UMBER_WGSL
#define DD_PRECISE
#else
#define DD_PRECISE precise
#endif

// Double-float (hi + lo, ~48-bit mantissa) helpers for near-tangent folded silhouettes.
float2 dd_from(float a) {
    return float2(a, 0.0);
}

float2 dd_quick_two_sum(float a, float b) {
    DD_PRECISE float s = a + b;
    DD_PRECISE float e = b - (s - a);
    return float2(s, e);
}

float2 dd_two_sum(float a, float b) {
    DD_PRECISE float s = a + b;
    DD_PRECISE float bb = s - a;
    DD_PRECISE float e = (a - (s - bb)) + (b - bb);
    return float2(s, e);
}

float2 dd_two_prod(float a, float b) {
    DD_PRECISE float p = a * b;
    DD_PRECISE float e = fma(a, b, -p);
    return float2(p, e);
}

float2 dd_add(float2 a, float2 b) {
    float2 s = dd_two_sum(a.x, b.x);
    float2 t = dd_two_sum(a.y, b.y);
    DD_PRECISE float c = s.y + t.x;
    float2 v = dd_quick_two_sum(s.x, c);
    DD_PRECISE float w = t.y + v.y;
    return dd_quick_two_sum(v.x, w);
}

float2 dd_sub(float2 a, float2 b) {
    return dd_add(a, float2(-b.x, -b.y));
}

float2 dd_mul(float2 a, float2 b) {
    float2 p = dd_two_prod(a.x, b.x);
    DD_PRECISE float e = fma(a.x, b.y, a.y * b.x);
    DD_PRECISE float pe = p.y + e;
    return dd_quick_two_sum(p.x, pe);
}

float2 dd_div(float2 a, float2 b) {
    DD_PRECISE float q1 = a.x / b.x;
    float2 r = dd_sub(a, dd_mul(dd_from(q1), b));
    DD_PRECISE float q2 = r.x / b.x;
    r = dd_sub(r, dd_mul(dd_from(q2), b));
    DD_PRECISE float q3 = r.x / b.x;
    return dd_add(dd_quick_two_sum(q1, q2), dd_from(q3));
}

float2 dd_sqrt(float2 a) {
    if (!(a.x > 0.0)) {
        return float2(0.0);
    }
    float2 x0 = dd_from(sqrt(a.x));
    float2 s = dd_add(x0, dd_div(a, x0));
    return float2(0.5 * s.x, 0.5 * s.y);
}

bool dd_ge_zero(float2 a) {
    return a.x > 0.0 || (a.x == 0.0 && a.y >= 0.0);
}

bool dd_gt_zero(float2 a) {
    return a.x > 0.0 || (a.x == 0.0 && a.y > 0.0);
}

bool dd_fold_safe(float y, float4 fold_info) {
    return max(max(abs(y), abs(fold_info.x)), max(fold_info.y, fold_info.z)) < 1e36 && fold_info.z >= 1e-30;
}

bool dd_fold_eval(float y, float4 fold_info, out float2 out_w, out float2 out_w1, out float2 out_omt2,
                  out float out_abs_t, out float out_sgn) {
    out_w = float2(0.0);
    out_w1 = float2(0.0);
    out_omt2 = float2(0.0);
    out_abs_t = 0.0;
    out_sgn = 1.0;
    if (abs(y) < 65536.0 && abs(fold_info.x) < 65536.0 && abs(y - fold_info.x) > fold_info.z + 1.0) {
        return false;
    }
    float2 df = dd_sub(dd_from(y), dd_from(fold_info.x));
    bool neg = df.x < 0.0 || (df.x == 0.0 && df.y < 0.0);
    float2 adf = neg ? float2(-df.x, -df.y) : df;
    float2 rem = dd_sub(dd_from(fold_info.z), adf);
    if (!dd_gt_zero(rem)) {
        return false;
    }
    float2 om_t = dd_div(rem, dd_from(fold_info.z));
    float2 op_t = dd_sub(dd_from(2.0), om_t);
    out_omt2 = dd_mul(om_t, op_t);
    out_w1 = dd_mul(dd_from(fold_info.y), out_omt2);
    out_w = dd_mul(out_w1, out_omt2);
    out_abs_t = clamp(adf.x / fold_info.z, 0.0, 1.0);
    out_sgn = neg ? -1.0 : 1.0;
    return true;
}

float folded_side_ext_dd(float2 ay_dd, float half_x, float half_y, float r_s, float2 w_dd) {
    float2 qy_dd = dd_sub(ay_dd, dd_sub(dd_from(half_y), dd_from(r_s)));
    if (!dd_gt_zero(qy_dd)) {
        float2 slack = dd_sub(dd_from(half_x), w_dd);
        return dd_ge_zero(slack) ? max(slack.x, 0.0) : -1.0;
    }
    float2 rw_dd = dd_sub(dd_from(r_s), w_dd);
    float2 slack = dd_sub(rw_dd, qy_dd);
    if (!dd_ge_zero(slack)) {
        return -1.0;
    }
    float2 sum_dd = dd_add(rw_dd, qy_dd);
    float rem = max(slack.x, 0.0) * max(sum_dd.x, 0.0);
    return (half_x - r_s) + sqrt(rem);
}

// Horizontal distance from pixel (px, py) to the folded rounded box slice at row y.
float folded_row_dist(float px, float py, float y, float2 centre, float2 half_size, float4 radii, float4 fold_info) {
    float min_h = min(half_size.x, half_size.y);
    float ext_l = -1.0;
    float ext_r = -1.0;
    bool use_dd = dd_fold_safe(y, fold_info) && max(max(abs(centre.y), half_size.y), half_size.x) <= 1e15;
    if (use_dd) {
        float2 w_dd;
        float2 dummy_w1;
        float2 dummy_omt2;
        float dummy_abs_t;
        float dummy_sgn;
        dd_fold_eval(y, fold_info, w_dd, dummy_w1, dummy_omt2, dummy_abs_t, dummy_sgn);
        float2 ly_dd = dd_sub(dd_from(y), dd_from(centre.y));
        bool neg_ly = ly_dd.x < 0.0 || (ly_dd.x == 0.0 && ly_dd.y < 0.0);
        float2 ay_dd = neg_ly ? float2(-ly_dd.x, -ly_dd.y) : ly_dd;
        if (!dd_ge_zero(dd_sub(dd_sub(dd_from(half_size.y), ay_dd), w_dd))) {
            return 1e9;
        }
        float r_l = clamp(neg_ly ? radii.x : radii.w, 0.0, min_h);
        float r_r = clamp(neg_ly ? radii.y : radii.z, 0.0, min_h);
        ext_l = folded_side_ext_dd(ay_dd, half_size.x, half_size.y, r_l, w_dd);
        ext_r = folded_side_ext_dd(ay_dd, half_size.x, half_size.y, r_r, w_dd);
    } else {
        float w = 0.0;
        float df = y - fold_info.x;
        if (abs(df) < fold_info.z) {
            float dt = df / fold_info.z;
            float omt2 = 1.0 - dt * dt;
            w = (fold_info.y * omt2) * omt2;
        }
        float ly = y - centre.y;
        float ay = abs(ly);
        if (ay > half_size.y - w) {
            return 1e9;
        }
        float r_l = clamp(ly < 0.0 ? radii.x : radii.w, 0.0, min_h);
        float r_r = clamp(ly < 0.0 ? radii.y : radii.z, 0.0, min_h);
        if (ay <= half_size.y - r_l) {
            if (half_size.x >= w) {
                ext_l = half_size.x - w;
            }
        } else {
            float qy = ay - (half_size.y - r_l);
            float rw = r_l - w;
            if (rw >= qy) {
                ext_l = (half_size.x - r_l) + sqrt(max((rw - qy) * (rw + qy), 0.0));
            }
        }
        if (ay <= half_size.y - r_r) {
            if (half_size.x >= w) {
                ext_r = half_size.x - w;
            }
        } else {
            float qy = ay - (half_size.y - r_r);
            float rw = r_r - w;
            if (rw >= qy) {
                ext_r = (half_size.x - r_r) + sqrt(max((rw - qy) * (rw + qy), 0.0));
            }
        }
    }
    float lx = px - centre.x;
    float dx = 1e9;
    if (ext_l >= 0.0) {
        float dxl = lx < -ext_l ? -ext_l - lx : (lx > 0.0 ? lx : 0.0);
        dx = min(dx, dxl);
    }
    if (ext_r >= 0.0) {
        float dxr = lx < 0.0 ? -lx : (lx > ext_r ? lx - ext_r : 0.0);
        dx = min(dx, dxr);
    }
    return dx >= 1e8 ? 1e9 : length(float2(dx, y - py));
}

// Stationary root offset s = 1 - t in [0, 1 - 1/sqrt(3)] where |dw/dy| = 1 in double-float precision.
float2 folded_peak_s_dd(float span, float waist) {
    const float2 s_max = float2(0.422649741, -1.03624167e-8);
    const float2 g_max = float2(0.384900182, -3.02582981e-9);
    if (!(max(span, waist) < 1e36 && min(span, waist) >= 1e-30)) {
        float target = (0.25 * span) / waist;
        if (!(target > 0.0 && target < 0.38490018)) {
            return dd_from(0.0);
        }
        float lo = 0.5 * target;
        float hi = min(1.125 * target, 0.422649741);
        for (int i = 0; i < 24; i++) {
            float mid = 0.5 * (lo + hi);
            float g = mid * (1.0 - mid) * (2.0 - mid);
            if (g < target) {
                lo = mid;
            } else {
                hi = mid;
            }
        }
        return dd_from(0.5 * (lo + hi));
    }
    if (!(0.25 * span < 0.38490019 * waist)) {
        return dd_from(0.0);
    }
    float2 target = dd_div(dd_mul(dd_from(0.25), dd_from(span)), dd_from(waist));
    if (!dd_gt_zero(target) || !dd_gt_zero(dd_sub(g_max, target))) {
        return dd_from(0.0);
    }
    float2 lo = 0.5 * target;
    float2 hi = dd_mul(dd_from(1.125), target);
    if (dd_gt_zero(dd_sub(hi, s_max))) {
        hi = s_max;
    }
    for (int i = 0; i < 40; i++) {
        float2 mid = 0.5 * dd_add(lo, hi);
        float2 g = dd_mul(mid, dd_mul(dd_sub(dd_from(1.0), mid), dd_sub(dd_from(2.0), mid)));
        if (dd_gt_zero(dd_sub(target, g))) {
            lo = mid;
        } else {
            hi = mid;
        }
    }
    return 0.5 * dd_add(lo, hi);
}

// Golden-section refinement of folded_row_dist across a single y bracket [a, b].
float folded_refine_bracket(float a, float b, float fa, float fb, float px, float py, float2 centre, float2 half_size,
                            float4 radii, float4 fold_info) {
    if (b - a <= 1e-6) {
        return min(fa, fb);
    }
    const float inv_phi = 0.61803399;
    float c = b - inv_phi * (b - a);
    float d = a + inv_phi * (b - a);
    float fc = folded_row_dist(px, py, c, centre, half_size, radii, fold_info);
    float fd = folded_row_dist(px, py, d, centre, half_size, radii, fold_info);
    float best = min(min(fa, fb), min(fc, fd));
    for (int it = 0; it < 16; it++) {
        bool go_left = fc < fd || (fc >= 1e8 && fd >= 1e8 && fa < fb);
        float y_next;
        if (go_left) {
            b = d;
            fb = fd;
            d = c;
            fd = fc;
            c = b - inv_phi * (b - a);
            y_next = c;
        } else {
            a = c;
            fa = fc;
            c = d;
            fc = fd;
            d = a + inv_phi * (b - a);
            y_next = d;
        }
        float f_next = folded_row_dist(px, py, y_next, centre, half_size, radii, fold_info);
        if (go_left) {
            fc = f_next;
        } else {
            fd = f_next;
        }
        best = min(best, f_next);
    }
    return best;
}

struct FoldedCrit {
    float c0, c1, c2, c3, c4, c5, c6, c7, c8, c9, c10;
    float c11, c12, c13, c14, c15, c16, c17, c18, c19, c20;
};

// Critical y rows for exact exterior search over [lo, hi].
FoldedCrit folded_build_crit(float2 p, float lo, float hi, float2 centre, float2 half_size, float4 radii,
                             float4 fold_info) {
    float min_h = min(half_size.x, half_size.y);
    float4 r = clamp(radii, float4(0.0), float4(min_h));
    float2 s_peak = (0.25 * fold_info.z < 0.38490019 * fold_info.y) ? folded_peak_s_dd(fold_info.z, fold_info.y)
                                                                    : dd_from(0.0);
    float s_width = 0.0;
    if (fold_info.y > half_size.x && half_size.x >= 0.0) {
        float u = sqrt(half_size.x / fold_info.y);
        s_width = u / (1.0 + sqrt(max(1.0 - u, 0.0)));
    }
    float s_dx0 = 0.0;
    float rem_x = half_size.x - abs(p.x - centre.x);
    if (rem_x > 0.0 && rem_x < fold_info.y) {
        float u = sqrt(rem_x / fold_info.y);
        s_dx0 = u / (1.0 + sqrt(max(1.0 - u, 0.0)));
    }
    float edge_lo_f = fold_info.x - fold_info.z;
    float edge_hi_f = fold_info.x + fold_info.z;
    float peak_lo = edge_lo_f + fold_info.z * s_peak.x;
    float peak_hi = edge_hi_f - fold_info.z * s_peak.x;
    float width_lo = edge_lo_f + fold_info.z * s_width;
    float width_hi = edge_hi_f - fold_info.z * s_width;
    float dx0_lo = edge_lo_f + fold_info.z * s_dx0;
    float dx0_hi = edge_hi_f - fold_info.z * s_dx0;
    if (max(abs(fold_info.x), fold_info.z) < 1e36 && fold_info.z >= 1e-30) {
        float2 edge_lo = dd_sub(dd_from(fold_info.x), dd_from(fold_info.z));
        float2 edge_hi = dd_add(dd_from(fold_info.x), dd_from(fold_info.z));
        float2 span_dd = dd_from(fold_info.z);
        float2 d_peak = dd_mul(span_dd, s_peak);
        float2 d_width = dd_mul(span_dd, dd_from(s_width));
        float2 d_dx0 = dd_mul(span_dd, dd_from(s_dx0));
        edge_lo_f = edge_lo.x;
        edge_hi_f = edge_hi.x;
        peak_lo = dd_add(edge_lo, d_peak).x;
        peak_hi = dd_sub(edge_hi, d_peak).x;
        width_lo = dd_add(edge_lo, d_width).x;
        width_hi = dd_sub(edge_hi, d_width).x;
        dx0_lo = dd_add(edge_lo, d_dx0).x;
        dx0_hi = dd_sub(edge_hi, d_dx0).x;
    }
    float sh_y = half_size.y > half_size.x ? half_size.y - half_size.x : 0.0;
    FoldedCrit cr;
    cr.c0 = p.y;
    cr.c1 = centre.y;
    cr.c2 = centre.y - sh_y;
    cr.c3 = centre.y + sh_y;
    cr.c4 = fold_info.x;
    cr.c5 = edge_lo_f;
    cr.c6 = edge_hi_f;
    cr.c7 = fold_info.x - fold_info.z * 0.57735027;
    cr.c8 = fold_info.x + fold_info.z * 0.57735027;
    cr.c9 = peak_lo;
    cr.c10 = peak_hi;
    cr.c11 = width_lo;
    cr.c12 = width_hi;
    cr.c13 = dx0_lo;
    cr.c14 = dx0_hi;
    cr.c15 = centre.y - (half_size.y - r.x);
    cr.c16 = centre.y - (half_size.y - r.y);
    cr.c17 = centre.y + (half_size.y - r.z);
    cr.c18 = centre.y + (half_size.y - r.w);
    cr.c19 = lo;
    cr.c20 = hi;
    return cr;
}

float folded_crit_at(FoldedCrit cr, int idx) {
    if (idx < 10) {
        if (idx < 5) {
            return idx == 0 ? cr.c0 : (idx == 1 ? cr.c1 : (idx == 2 ? cr.c2 : (idx == 3 ? cr.c3 : cr.c4)));
        }
        return idx == 5 ? cr.c5 : (idx == 6 ? cr.c6 : (idx == 7 ? cr.c7 : (idx == 8 ? cr.c8 : cr.c9)));
    }
    if (idx < 15) {
        return idx == 10 ? cr.c10 : (idx == 11 ? cr.c11 : (idx == 12 ? cr.c12 : (idx == 13 ? cr.c13 : cr.c14)));
    }
    if (idx < 18) {
        return idx == 15 ? cr.c15 : (idx == 16 ? cr.c16 : cr.c17);
    }
    return idx == 18 ? cr.c18 : (idx == 19 ? cr.c19 : cr.c20);
}

float folded_refine_around(float best_y, float best_d, float left_y, float right_y, float2 p, float2 centre,
                           float2 half_size, float4 radii, float4 fold_info) {
    float best = best_d;
    for (int side = 0; side < 2; side++) {
        float ya = side == 0 ? left_y : best_y;
        float yb = side == 0 ? best_y : right_y;
        if (ya < yb) {
            float y_end = side == 0 ? left_y : right_y;
            float f_end = folded_row_dist(p.x, p.y, y_end, centre, half_size, radii, fold_info);
            float fa = side == 0 ? f_end : best_d;
            float fb = side == 0 ? best_d : f_end;
            best = min(best, folded_refine_bracket(ya, yb, fa, fb, p.x, p.y, centre, half_size, radii, fold_info));
        }
    }
    return best;
}

float folded_smooth_row_dist(float d_side, float py, float y, float4 fold_info) {
    float df = y - fold_info.x;
    float w = 0.0;
    if (abs(df) < fold_info.z) {
        float t = df / fold_info.z;
        float omt2 = 1.0 - t * t;
        w = fold_info.y * omt2 * omt2;
    }
    return length(float2(max(0.0, d_side + w), y - py));
}

float folded_smooth_side(float d_side, float py, float a0, float b0, float4 fold_info) {
    float a = a0;
    float b = b0;
    float y = clamp(py, a0, b0);
    float inv_s = 1.0 / fold_info.z;
    for (int it = 0; it < 5; it++) {
        float df = y - fold_info.x;
        float w = 0.0;
        float wp = 0.0;
        float wpp = 0.0;
        if (abs(df) < fold_info.z) {
            float t = df * inv_s;
            float omt2 = 1.0 - t * t;
            w = fold_info.y * omt2 * omt2;
            wp = -4.0 * fold_info.y * t * omt2 * inv_s;
            wpp = 4.0 * fold_info.y * (3.0 * t * t - 1.0) * (inv_s * inv_s);
        }
        float phi = d_side + w;
        float g = phi > 0.0 ? (phi * wp + (y - py)) : (y - py);
        float gp = phi > 0.0 ? (1.0 + wp * wp + phi * wpp) : 1.0;
        if (g > 0.0) {
            b = y;
        } else {
            a = y;
        }
        float yn = y - g / max(gp, 0.25);
        y = (yn < a || yn > b) ? 0.5 * (a + b) : yn;
    }
    float d0 = folded_smooth_row_dist(d_side, py, y, fold_info);
    float da = folded_smooth_row_dist(d_side, py, a0, fold_info);
    float db = folded_smooth_row_dist(d_side, py, b0, fold_info);
    return min(d0, min(da, db));
}

// Fast exact exterior AA distance on smooth vertical sidewalls where D^2(y) is strictly convex per side of fold_info.x.
bool folded_exterior_dist_aa_smooth(float2 p, float2 centre, float2 half_size, float4 radii, float4 fold_info,
                                    out float out_d) {
    out_d = 1.0;
    if (!(abs(p.y) < 65536.0 && abs(fold_info.x) < 65536.0 && fold_info.y < half_size.x && fold_info.z >= 1.0 &&
          8.0 * fold_info.y <= 0.5 * fold_info.z * fold_info.z && 1.54 * fold_info.y <= fold_info.z)) {
        return false;
    }
    float lo = max(centre.y - half_size.y, p.y - 0.5);
    float hi = min(centre.y + half_size.y, p.y + 0.5);
    if (hi < lo) {
        out_d = 1.0;
        return true;
    }
    float min_h = min(half_size.x, half_size.y);
    float4 r = clamp(radii, float4(0.0), float4(min_h));
    float y_top = centre.y - (half_size.y - max(max(r.x, r.y), fold_info.y));
    float y_bot = centre.y + (half_size.y - max(max(r.z, r.w), fold_info.y));
    if (lo < y_top || hi > y_bot) {
        return false;
    }
    float d_side = abs(p.x - centre.x) - half_size.x;
    float best = 1e9;
    if (lo <= fold_info.x) {
        best = min(best, folded_smooth_side(d_side, p.y, lo, min(hi, fold_info.x), fold_info));
    }
    if (hi >= fold_info.x) {
        best = min(best, folded_smooth_side(d_side, p.y, max(lo, fold_info.x), hi, fold_info));
    }
    out_d = best < 1e8 ? best : 1.0;
    return true;
}

float folded_smooth_glow_half(float d_side, float py, float a0, float b0, float4 fold_info) {
    if (b0 <= a0) {
        return folded_smooth_row_dist(d_side, py, a0, fold_info);
    }
    float span_ab = b0 - a0;
    float best_y = a0;
    float best_d = folded_smooth_row_dist(d_side, py, a0, fold_info);
    int best_i = 0;
    for (int k = 1; k <= 4; k++) {
        float y = a0 + span_ab * (float(k) * 0.25);
        float d = folded_smooth_row_dist(d_side, py, y, fold_info);
        if (d < best_d) {
            best_d = d;
            best_y = y;
            best_i = k;
        }
    }
    float a = a0 + span_ab * (float(max(0, best_i - 1)) * 0.25);
    float b = a0 + span_ab * (float(min(4, best_i + 1)) * 0.25);
    float y = best_y;
    float inv_s = 1.0 / fold_info.z;
    for (int it = 0; it < 5; it++) {
        float df = y - fold_info.x;
        float w = 0.0;
        float wp = 0.0;
        float wpp = 0.0;
        if (abs(df) < fold_info.z) {
            float t = df * inv_s;
            float omt2 = 1.0 - t * t;
            w = fold_info.y * omt2 * omt2;
            wp = -4.0 * fold_info.y * t * omt2 * inv_s;
            wpp = 4.0 * fold_info.y * (3.0 * t * t - 1.0) * (inv_s * inv_s);
        }
        float phi = d_side + w;
        float g = phi > 0.0 ? (phi * wp + (y - py)) : (y - py);
        float gp = phi > 0.0 ? (1.0 + wp * wp + phi * wpp) : 1.0;
        if (g > 0.0) {
            b = y;
        } else {
            a = y;
        }
        float yn = gp > 0.2 ? (y - g / gp) : 0.5 * (a + b);
        y = (yn < a || yn > b) ? 0.5 * (a + b) : yn;
        best_d = min(best_d, folded_smooth_row_dist(d_side, py, y, fold_info));
    }
    return best_d;
}

// Fast exact exterior distance across the full sidewall for smooth folds (shadow/glow).
bool folded_exterior_dist_glow_smooth(float2 p, float2 centre, float2 half_size, float4 radii, float4 fold_info,
                                      out float out_d) {
    out_d = 1e9;
    if (!(abs(p.y) < 65536.0 && abs(fold_info.x) < 65536.0 && fold_info.y < half_size.x && fold_info.z >= 1.0 &&
          8.0 * fold_info.y <= 0.5 * fold_info.z * fold_info.z && 1.54 * fold_info.y <= fold_info.z)) {
        return false;
    }
    float min_h = min(half_size.x, half_size.y);
    float4 r = clamp(radii, float4(0.0), float4(min_h));
    float y_top = centre.y - (half_size.y - max(max(r.x, r.y), fold_info.y));
    float y_bot = centre.y + (half_size.y - max(max(r.z, r.w), fold_info.y));
    if (y_bot < y_top) {
        return false;
    }
    float d_side = abs(p.x - centre.x) - half_size.x;
    float y_seed = clamp(p.y, y_top, y_bot);
    float bound = folded_smooth_row_dist(d_side, p.y, y_seed, fold_info);
    float lo = max(centre.y - half_size.y, p.y - bound);
    float hi = min(centre.y + half_size.y, p.y + bound);
    if (lo < y_top || hi > y_bot) {
        return false;
    }
    float best = bound;
    float el = fold_info.x - fold_info.z;
    float eh = fold_info.x + fold_info.z;
    if (lo <= el) {
        float y_flat = clamp(p.y, lo, el);
        best = min(best, length(float2(max(0.0, d_side), y_flat - p.y)));
    }
    if (hi >= eh) {
        float y_flat = clamp(p.y, eh, hi);
        best = min(best, length(float2(max(0.0, d_side), y_flat - p.y)));
    }
    float fl = max(lo, el);
    float fh = min(hi, eh);
    if (fl <= fh) {
        if (fl <= fold_info.x) {
            best = min(best, folded_smooth_glow_half(d_side, p.y, fl, min(fh, fold_info.x), fold_info));
        }
        if (fh >= fold_info.x) {
            best = min(best, folded_smooth_glow_half(d_side, p.y, max(fl, fold_info.x), fh, fold_info));
        }
    }
    out_d = best;
    return true;
}

// Exact exterior Euclidean distance to the folded outline within the 1-px AA strip [py - 0.5, py + 0.5].
float folded_exterior_dist_aa(float2 p, float2 centre, float2 half_size, float4 radii, float4 fold_info) {
    float lo = max(centre.y - half_size.y, p.y - 0.5);
    float hi = min(centre.y + half_size.y, p.y + 0.5);
    if (hi < lo) {
        return 1e9;
    }
    FoldedCrit cr = folded_build_crit(p, lo, hi, centre, half_size, radii, fold_info);
    float best_lo_d = 1e9;
    float best_lo_y = lo;
    float best_hi_d = 1e9;
    float best_hi_y = hi;
    for (int k = 0; k < 38; k++) {
        float y = k <= 16 ? lo + (hi - lo) * (float(k) / 16.0) : folded_crit_at(cr, k - 17);
        if (y >= lo && y <= hi) {
            float d = folded_row_dist(p.x, p.y, y, centre, half_size, radii, fold_info);
            if (y <= fold_info.x && d < best_lo_d) {
                best_lo_d = d;
                best_lo_y = y;
            }
            if (y >= fold_info.x && d < best_hi_d) {
                best_hi_d = d;
                best_hi_y = y;
            }
        }
    }
    float best = min(best_lo_d, best_hi_d);
    if (fold_info.z < 1e-15 && half_size.y > fold_info.z && abs(p.y - fold_info.x) < fold_info.z &&
        fold_info.x >= lo && fold_info.x <= hi) {
        float dx = folded_row_dist(p.x, fold_info.x, fold_info.x, centre, half_size, radii, float4(0.0, 0.0, 1.0, 0.0));
        if (dx < 1e8) {
            best = min(best, length(float2(dx, fold_info.z - abs(p.y - fold_info.x))));
        }
    }
    float left_lo = lo;
    float right_lo = hi;
    float left_hi = lo;
    float right_hi = hi;
    for (int k = 0; k < 38; k++) {
        float y = k <= 16 ? lo + (hi - lo) * (float(k) / 16.0) : folded_crit_at(cr, k - 17);
        if (y >= lo && y <= hi) {
            left_lo = y < best_lo_y && y > left_lo ? y : left_lo;
            right_lo = y > best_lo_y && y < right_lo ? y : right_lo;
            left_hi = y < best_hi_y && y > left_hi ? y : left_hi;
            right_hi = y > best_hi_y && y < right_hi ? y : right_hi;
        }
    }
    for (int s = 0; s < 2; s++) {
        bool run_s = s == 0 ? (best_lo_d < 1e8) : (best_hi_d < 1e8 && best_hi_y != best_lo_y);
        if (run_s) {
            float by = s == 0 ? best_lo_y : best_hi_y;
            float bd = s == 0 ? best_lo_d : best_hi_d;
            float ly = s == 0 ? left_lo : left_hi;
            float ry = s == 0 ? right_lo : right_hi;
            best = min(best, folded_refine_around(by, bd, ly, ry, p, centre, half_size, radii, fold_info));
        }
    }
    return best;
}

// Exact exterior Euclidean distance to the folded outline across the full box span for outer glow.
float folded_exterior_dist_glow(float2 p, float2 centre, float2 half_size, float4 radii, float4 fold_info) {
    float y_min = centre.y - half_size.y;
    float y_max = centre.y + half_size.y;
    if (y_max < y_min) {
        return 1e9;
    }
    FoldedCrit cr = folded_build_crit(p, y_min, y_max, centre, half_size, radii, fold_info);
    float bound = 1e9;
    for (int k = 0; k < 21; k++) {
        float y = folded_crit_at(cr, k);
        if (y >= y_min && y <= y_max) {
            bound = min(bound, folded_row_dist(p.x, p.y, y, centre, half_size, radii, fold_info));
        }
    }
    float lo = bound < 1e8 ? max(y_min, p.y - bound) : y_min;
    float hi = bound < 1e8 ? min(y_max, p.y + bound) : y_max;
    if (hi < lo) {
        return bound;
    }
    float best_lo_d = 1e9;
    float best_lo_y = lo;
    float best_hi_d = 1e9;
    float best_hi_y = hi;
    for (int k = 0; k < 46; k++) {
        float y = k <= 24 ? lo + (hi - lo) * (float(k) / 24.0) : folded_crit_at(cr, k - 25);
        if (y >= lo && y <= hi) {
            float d = folded_row_dist(p.x, p.y, y, centre, half_size, radii, fold_info);
            if (y <= fold_info.x && d < best_lo_d) {
                best_lo_d = d;
                best_lo_y = y;
            }
            if (y >= fold_info.x && d < best_hi_d) {
                best_hi_d = d;
                best_hi_y = y;
            }
        }
    }
    float best = min(bound, min(best_lo_d, best_hi_d));
    if (fold_info.z < 1e-15 && half_size.y > fold_info.z && abs(p.y - fold_info.x) < fold_info.z &&
        fold_info.x >= lo && fold_info.x <= hi) {
        float dx = folded_row_dist(p.x, fold_info.x, fold_info.x, centre, half_size, radii, float4(0.0, 0.0, 1.0, 0.0));
        if (dx < 1e8) {
            best = min(best, length(float2(dx, fold_info.z - abs(p.y - fold_info.x))));
        }
    }
    float left_lo = lo;
    float right_lo = hi;
    float left_hi = lo;
    float right_hi = hi;
    for (int k = 0; k < 46; k++) {
        float y = k <= 24 ? lo + (hi - lo) * (float(k) / 24.0) : folded_crit_at(cr, k - 25);
        if (y >= lo && y <= hi) {
            left_lo = y < best_lo_y && y > left_lo ? y : left_lo;
            right_lo = y > best_lo_y && y < right_lo ? y : right_lo;
            left_hi = y < best_hi_y && y > left_hi ? y : left_hi;
            right_hi = y > best_hi_y && y < right_hi ? y : right_hi;
        }
    }
    for (int s = 0; s < 2; s++) {
        bool run_s = s == 0 ? (best_lo_d < 1e8) : (best_hi_d < 1e8 && best_hi_y != best_lo_y);
        if (run_s) {
            float by = s == 0 ? best_lo_y : best_hi_y;
            float bd = s == 0 ? best_lo_d : best_hi_d;
            float ly = s == 0 ? left_lo : left_hi;
            float ry = s == 0 ? right_lo : right_hi;
            best = min(best, folded_refine_around(by, bd, ly, ry, p, centre, half_size, radii, fold_info));
        }
    }
    return best;
}

// Analytic folded outline distance and outward unit gradient (exterior_mode: 0 fast, 1 aa, 2 full glow).
void folded_outline_grad(float2 local, float2 centre, float2 p, float2 half_size, float4 radii, float4 fold_info,
                         int exterior_mode, bool fold_empty, out float out_d, out float2 out_unit,
                         out float out_has_grad) {
    float d_box;
    float2 g;
    rounded_box_grad(local, half_size, radii, d_box, g);
    float2 g_box = g;
    float d_fold = d_box;
    bool d_fold_pos = d_box > 0.0;
    bool has_fold = fold_info.y > 0.0 && fold_info.z > 0.0;
    bool huge_gy = false;
    float huge_sign = 0.0;
    if (has_fold) {
        if (dd_fold_safe(p.y, fold_info)) {
            float2 w;
            float2 w1;
            float2 omt2;
            float abs_t;
            float sgn;
            if (dd_fold_eval(p.y, fold_info, w, w1, omt2, abs_t, sgn)) {
                if (abs(d_box) < 1e36) {
                    float2 d_fold_dd = dd_add(dd_from(d_box), w);
                    d_fold = d_fold_dd.x;
                    d_fold_pos = dd_gt_zero(d_fold_dd);
                } else {
                    d_fold += w.x;
                    d_fold_pos = d_fold > 0.0;
                }
                if (abs_t > 0.0 && w1.x > 0.0) {
                    float q = (w1.x / fold_info.z) * (4.0 * abs_t);
                    if (!(q < 1e18)) {
                        huge_gy = true;
                        huge_sign = -sgn;
                    } else {
                        g.y += (-sgn) * q;
                    }
                }
            }
        } else {
            float df = p.y - fold_info.x;
            if (abs(df) < fold_info.z) {
                float t = df / fold_info.z;
                float omt2 = 1.0 - t * t;
                float w1 = fold_info.y * omt2;
                d_fold += w1 * omt2;
                d_fold_pos = d_fold > 0.0;
                if (t != 0.0 && w1 > 0.0) {
                    float q = (w1 / fold_info.z) * (4.0 * abs(t));
                    if (!(q < 1e18)) {
                        huge_gy = true;
                        huge_sign = t > 0.0 ? -1.0 : 1.0;
                    } else {
                        g.y += (t > 0.0 ? -1.0 : 1.0) * q;
                    }
                }
            }
        }
    }
    float d_norm = 0.0;
    out_unit = float2(0.0);
    out_has_grad = 0.0;
    if (huge_gy) {
        out_unit = float2(0.0, huge_sign);
        out_has_grad = 1.0;
    } else {
        float n = length(g);
        d_norm = d_fold / max(n, 1.0);
        if (n > 1e-7) {
            out_unit = g / n;
            out_has_grad = 1.0;
        }
    }
    if (has_fold && d_fold_pos) {
        if (exterior_mode == 0 || fold_empty || (exterior_mode == 1 && d_box >= 0.5)) {
            out_d = max(d_norm, d_box);
        } else if (exterior_mode == 1) {
            float adf = abs(p.y - fold_info.x);
            float l_w = 1.53960072 * (fold_info.y / fold_info.z);
            if (abs(p.y) < 65536.0 && abs(fold_info.x) < 65536.0 && adf > fold_info.z && (adf - fold_info.z) >= 0.505) {
                out_d = d_box;
            } else if (d_fold >= 0.5005 * (1.0 + l_w)) {
                out_d = 1.0;
            } else {
                float d_smooth;
                if (folded_exterior_dist_aa_smooth(p, centre, half_size, radii, fold_info, d_smooth)) {
                    out_d = d_smooth;
                } else {
                    float d_ext = folded_exterior_dist_aa(p, centre, half_size, radii, fold_info);
                    out_d = d_ext < 1e8 ? d_ext : 1.0;
                }
            }
        } else if (d_box >= 1e8) {
            out_d = max(d_norm, d_box);
        } else {
            float q_box_y = p.y - d_box * g_box.y;
            float d_smooth;
            if (d_box > 0.0 && abs(p.y) < 65536.0 && abs(fold_info.x) < 65536.0 &&
                abs(q_box_y - fold_info.x) >= fold_info.z + 1e-4) {
                out_d = d_box;
            } else if (folded_exterior_dist_glow_smooth(p, centre, half_size, radii, fold_info, d_smooth)) {
                out_d = d_smooth;
            } else {
                float d_ext = folded_exterior_dist_glow(p, centre, half_size, radii, fold_info);
                out_d = d_ext < 1e8 ? d_ext : max(d_norm, d_box);
            }
        }
    } else {
        out_d = d_norm;
    }
}

float smoothstep01(float x) {
    float t = clamp(x, 0.0, 1.0);
    return t * t * (3.0 - 2.0 * t);
}

float side_edge_pos(float coord, float lo, float hi) {
    float half_span = 0.5 * (hi - lo);
    if (!(half_span > 0.0) || coord <= lo || coord >= hi) {
        return 0.0;
    }
    float mid = 0.5 * (lo + hi);
    return clamp(1.0 - abs(coord - mid) / half_span, 0.0, 1.0);
}

// Continuous whole-side edge gain taper across all four sides between optical corner tangencies.
float continuous_edge_taper(float2 local, float2 half_size, float4 r, float2 n_unit, float gain) {
    float u_top = side_edge_pos(local.x, -half_size.x + r.x, half_size.x - r.y);
    float u_bot = side_edge_pos(local.x, -half_size.x + r.w, half_size.x - r.z);
    float u_left = side_edge_pos(local.y, -half_size.y + r.x, half_size.y - r.w);
    float u_right = side_edge_pos(local.y, -half_size.y + r.y, half_size.y - r.z);
    float w_top = max(-n_unit.y, 0.0);
    float w_bot = max(n_unit.y, 0.0);
    float w_left = max(-n_unit.x, 0.0);
    float w_right = max(n_unit.x, 0.0);
    float weight_pos = (w_top * w_top) * smoothstep01(u_top) + (w_bot * w_bot) * smoothstep01(u_bot) +
                       (w_left * w_left) * smoothstep01(u_left) + (w_right * w_right) * smoothstep01(u_right);
    return 1.0 - 0.45 * gain * clamp(weight_pos, 0.0, 1.0);
}

// Shared C^1 squared-distance dome geometry terms for displacement and normal evaluation.
bool eval_dome_terms(float2 local, float py, float2 half_size, float rho0, float4 fold_info, out float2 out_n,
                     out float out_dm, out bool out_has_fold_t, out float out_fold_num) {
    out_n = float2(0.0);
    out_dm = 0.0;
    out_has_fold_t = false;
    out_fold_num = 0.0;
    if (!(rho0 > 0.0)) {
        return false;
    }
    float2 d = local;
    if (half_size.x >= half_size.y) {
        float half_spine = half_size.x - half_size.y;
        d.x -= clamp(d.x, -half_spine, half_spine);
    } else {
        float half_spine = half_size.y - half_size.x;
        d.y -= clamp(d.y, -half_spine, half_spine);
    }
    float2 n = d / rho0;
    float u = dot(n, n);
    if (fold_info.y > 0.0 && fold_info.z > 0.0) {
        float wr = clamp(fold_info.y / rho0, 0.0, 1.0);
        float alpha = wr * (2.0 - wr);
        if (dd_fold_safe(py, fold_info)) {
            float2 w;
            float2 w1;
            float2 omt2;
            float abs_t;
            float sgn;
            if (dd_fold_eval(py, fold_info, w, w1, omt2, abs_t, sgn)) {
                u += alpha * (omt2.x * omt2.x);
                out_fold_num = alpha * (-4.0 * sgn * abs_t * omt2.x);
                out_has_fold_t = true;
            }
        } else {
            float df = py - fold_info.x;
            if (abs(df) < fold_info.z) {
                float t = df / fold_info.z;
                float omt2 = 1.0 - t * t;
                u += alpha * omt2 * omt2;
                out_fold_num = alpha * (-4.0 * t * omt2);
                out_has_fold_t = true;
            }
        }
    }
    float dm = max(1.0 - u, 0.0);
    if (dm <= 0.0) {
        return false;
    }
    out_n = n;
    out_dm = dm;
    return true;
}

// C^1 squared-distance dome displacement (refraction * grad_dome) from pre-evaluated dome terms.
float2 eval_dome_disp_terms(float rb, float2 n, float dm, bool has_fold_t, float fold_num, float rho0,
                            float4 fold_info) {
    if (rb == 0.0) {
        return float2(0.0);
    }
    float s = -2.0 * rb * dm;
    float2 disp_dome = (2.0 * s) * n;
    if (has_fold_t && fold_num != 0.0) {
        disp_dome.y += ((s * rho0) * fold_num) / fold_info.z;
    }
    if (!(abs(disp_dome.x) < 1e30)) {
        disp_dome.x = 0.0;
    }
    if (!(abs(disp_dome.y) < 1e30)) {
        disp_dome.y = 0.0;
    }
    return disp_dome;
}

// Analytic dome normal gradient for lighting, saturating extreme finite slopes cleanly toward nadir.
float2 eval_dome_normal_terms(float bulge, float2 n, float dm, bool has_fold_t, float fold_num, float rho0,
                              float4 fold_info) {
    float bd = bulge * dm;
    float abd = abs(bd);
    if (!(abd > 0.0)) {
        return float2(0.0);
    }
    float2 v = 2.0 * n;
    if (has_fold_t && fold_num != 0.0) {
        float span = fold_info.z;
        bool safe_rs = span >= 1e9 || rho0 < 1e29 * span;
        if (!safe_rs) {
            float fold_sgn = (bd > 0.0) == (fold_num > 0.0) ? -1.0 : 1.0;
            if (abd >= 1e16 || abd * abs(fold_num) >= 1e-13) {
                return float2(0.0, fold_sgn * 1e16);
            }
            float gy_num = -2.0 * (bd * fold_num);
            if (!(rho0 < 1e15) || !(abs(gy_num) < 1e16 * span)) {
                return float2(0.0, fold_sgn * 1e16);
            }
            float gx = -4.0 * (bd * n.x);
            float gy = -4.0 * (bd * n.y) + (gy_num / span) * rho0;
            float mg = max(abs(gx), abs(gy));
            if (mg >= 1e16) {
                return float2(gx, gy) * (1e16 / mg);
            }
            return float2(gx, gy);
        }
        v.y += (rho0 / span) * fold_num;
    }
    float mv = max(abs(v.x), abs(v.y));
    if (!(mv > 0.0)) {
        return float2(0.0);
    }
    if (mv >= 1.0 ? (abd >= 0.5e16 / mv) : (abd >= 0.5e16 && abd * mv >= 0.5e16)) {
        float sgn = bd > 0.0 ? -1.0 : 1.0;
        return (v / mv) * (sgn * 1e16);
    }
    return abd >= 1e30 ? -2.0 * (bd * v) : (-2.0 * bd) * v;
}

// C^1 squared-distance dome height for Beer-Lambert optical thickness.
float eval_dome_height_terms(float bulge, float dm, float rho0) {
    float h = (bulge * dm) * (rho0 * dm);
    return abs(h) <= 3.402823466e38 ? h : 0.0;
}

static const uint MAT_FLAG_EXACT = 1;
static const uint MAT_FLAG_ANCHOR_ELEMENT = 2;
static const uint MAT_FLAG_MITRED_CORNERS = 16;
static const uint MAT_FLAG_LEGACY = 1u << 16;

// Unified C^2 super-ellipse (Lp, p = 4 - 2u) smooth box guide for tight corners.
void smooth_box_grad(float2 local, float2 half_size, float4 r_true, float4 r_opt, float band_eff, bool mitred,
                     out float out_d, out float2 out_g, out bool out_smooth, out float2 out_q, out float out_u,
                     out float out_p) {
    float r_q_true = local.x < 0.0 ? (local.y < 0.0 ? r_true.x : r_true.w) : (local.y < 0.0 ? r_true.y : r_true.z);
    float r_q_opt = local.x < 0.0 ? (local.y < 0.0 ? r_opt.x : r_opt.w) : (local.y < 0.0 ? r_opt.y : r_opt.z);
    float r_use = mitred ? r_q_true : r_q_opt;
    float2 s = float2(local.x < 0.0 ? -1.0 : 1.0, local.y < 0.0 ? -1.0 : 1.0);
    float2 q = abs(local) - half_size + r_use;
    out_smooth = false;
    out_q = q;
    out_u = 1.0;
    out_p = 2.0;
    if (q.x > 0.0 && q.y > 0.0) {
        if (!mitred && r_q_true < band_eff) {
            float u = clamp(r_q_true / band_eff, 0.0, 1.0);
            float p = 4.0 - 2.0 * u;
            float m = max(q.x, q.y);
            float rx = q.x / m;
            float ry = q.y / m;
            float rxp = rx > 0.0 ? pow(rx, p) : 0.0;
            float ryp = ry > 0.0 ? pow(ry, p) : 0.0;
            float norm_s = pow(rxp + ryp, 1.0 / p);
            float rp = m * norm_s;
            out_d = rp - r_use;
            float ux = rx / norm_s;
            float uy = ry / norm_s;
            out_g = float2(s.x * (ux > 0.0 ? pow(ux, p - 1.0) : 0.0), s.y * (uy > 0.0 ? pow(uy, p - 1.0) : 0.0));
            out_smooth = true;
            out_u = u;
            out_p = p;
        } else {
            float len = length(q);
            out_d = len - r_use;
            out_g = len > 1e-7 ? s * (q / len) : s * 0.70710678;
        }
    } else if (q.x > q.y) {
        out_d = q.x - r_use;
        out_g = float2(s.x, 0.0);
    } else if (q.y > q.x) {
        out_d = q.y - r_use;
        out_g = float2(0.0, s.y);
    } else {
        out_d = q.x - r_use;
        out_g = s * 0.70710678;
    }
}

// Apply horizontal fold pinch to an analytic box guide distance and gradient (rim exterior).
void apply_fold_rim(float d_box, float2 g_box, float py, float4 fold_info, out float out_d, out float2 out_unit,
                    out float out_has_grad) {
    float2 g = g_box;
    float d_fold = d_box;
    bool d_fold_pos = d_box > 0.0;
    bool huge_gy = false;
    float huge_sign = 0.0;
    if (dd_fold_safe(py, fold_info)) {
        float2 w;
        float2 w1;
        float2 omt2;
        float abs_t;
        float sgn;
        if (dd_fold_eval(py, fold_info, w, w1, omt2, abs_t, sgn)) {
            if (abs(d_box) < 1e36) {
                float2 d_fold_dd = dd_add(dd_from(d_box), w);
                d_fold = d_fold_dd.x;
                d_fold_pos = dd_gt_zero(d_fold_dd);
            } else {
                d_fold += w.x;
                d_fold_pos = d_fold > 0.0;
            }
            if (abs_t > 0.0 && w1.x > 0.0) {
                float q = (w1.x / fold_info.z) * (4.0 * abs_t);
                if (!(q < 1e18)) {
                    huge_gy = true;
                    huge_sign = -sgn;
                } else {
                    g.y += (-sgn) * q;
                }
            }
        }
    } else {
        float df = py - fold_info.x;
        if (abs(df) < fold_info.z) {
            float t = df / fold_info.z;
            float omt2 = 1.0 - t * t;
            float w1 = fold_info.y * omt2;
            d_fold += w1 * omt2;
            d_fold_pos = d_fold > 0.0;
            if (t != 0.0 && w1 > 0.0) {
                float q = (w1 / fold_info.z) * (4.0 * abs(t));
                if (!(q < 1e18)) {
                    huge_gy = true;
                    huge_sign = t > 0.0 ? -1.0 : 1.0;
                } else {
                    g.y += (t > 0.0 ? -1.0 : 1.0) * q;
                }
            }
        }
    }
    float d_norm = 0.0;
    out_unit = float2(0.0);
    out_has_grad = 0.0;
    if (huge_gy) {
        out_unit = float2(0.0, huge_sign);
        out_has_grad = 1.0;
    } else {
        float n = length(g);
        d_norm = d_fold / max(n, 1.0);
        if (n > 1e-7) {
            out_unit = g / n;
            out_has_grad = 1.0;
        }
    }
    out_d = d_fold_pos ? max(d_norm, d_box) : d_norm;
}

float rim_h_prof(float k, float c, float b) {
    float k3 = k * k * k;
    return b * ((1.0 - c) * (1.0 - k3) / 3.0 + c * (1.0 - k3 * k) / 4.0);
}

// Corrected rim normal gradient, displacement gradient, inward scatter, and bevel height on the optical outline.
void eval_material_rim(GpuMaterial m, float2 local, float2 centre, float2 p, float2 half_size, float rho0,
                       float4 r_true, float4 fold_info, bool folded, float d_true, bool has_folded_grad,
                       float2 folded_u, float folded_h, out float2 grad_rim, out float2 disp_rim, out float2 smear,
                       out float out_h_rim, out float out_k) {
    grad_rim = float2(0.0);
    disp_rim = float2(0.0);
    smear = float2(0.0);
    out_h_rim = 0.0;
    out_k = 0.0;
    float band_eff = min(max(m.optics.z, 0.0), rho0);
    if (band_eff <= 1e-18) {
        return;
    }
    bool active_fold =
        folded && !(abs(p.y) < 65536.0 && abs(fold_info.x) < 65536.0 && abs(p.y - fold_info.x) >= fold_info.z + 0.51);
    if (!active_fold && -d_true >= band_eff) {
        float c = clamp(m.optics.w, 0.0, 1.0);
        out_h_rim = band_eff * ((1.0 - c) / 3.0 + c / 4.0);
        return;
    }
    bool mitred = (m.meta.x & MAT_FLAG_MITRED_CORNERS) != 0;
    float4 r_opt = min(max(r_true, float4(band_eff)), float4(rho0));
    bool in_smooth_corner = false;
    float2 q_corner = float2(0.0);
    float u_corner = 1.0;
    float p_corner = 2.0;
    float d_rim;
    float2 n_unit;
    float has_grad;
    if (active_fold && has_folded_grad && d_true <= 0.0 &&
        (mitred || (r_true.x >= band_eff && r_true.y >= band_eff && r_true.z >= band_eff && r_true.w >= band_eff))) {
        d_rim = d_true;
        n_unit = folded_u;
        has_grad = folded_h;
    } else {
        float d_box;
        float2 g_box;
        smooth_box_grad(local, half_size, r_true, r_opt, band_eff, mitred, d_box, g_box, in_smooth_corner, q_corner,
                        u_corner, p_corner);
        if (active_fold) {
            apply_fold_rim(d_box, g_box, p.y, fold_info, d_rim, n_unit, has_grad);
        } else {
            d_rim = d_box;
            float n_rim = length(g_box);
            n_unit = n_rim > 1e-7 ? g_box / n_rim : float2(0.0);
            has_grad = n_rim > 1e-7 ? 1.0 : 0.0;
        }
    }
    float s_rim = -d_rim;
    float c = clamp(m.optics.w, 0.0, 1.0);
    if (s_rim >= band_eff) {
        out_h_rim = band_eff * ((1.0 - c) / 3.0 + c / 4.0);
        return;
    }
    float k_cap = 1.0;
    if (in_smooth_corner) {
        float k_corner = pow(2.0, 1.0 / p_corner) * (1.0 - u_corner + u_corner * 0.7071067811865476);
        float cwx = q_corner.x >= 0.125 * band_eff ? 1.0 : smoothstep01((8.0 * q_corner.x) / band_eff);
        float cwy = q_corner.y >= 0.125 * band_eff ? 1.0 : smoothstep01((8.0 * q_corner.y) / band_eff);
        k_cap = 1.0 + (cwx * cwy) * (k_corner - 1.0);
    }
    float k = clamp(1.0 - s_rim / band_eff, 0.0, k_cap);
    out_k = k;
    out_h_rim = in_smooth_corner ? rim_h_prof(k, c, band_eff) : (s_rim >= 0.0 ? rim_h_prof(k, c, band_eff) : s_rim);
    if (has_grad <= 0.0 || k <= 0.0) {
        return;
    }
    float w = lerp(k * k, k * k * k, c);
    grad_rim = -w * n_unit;
    float gain = clamp(m.grade.x, 0.0, 1.0);
    float taper = gain > 0.0 ? continuous_edge_taper(local, half_size, r_opt, n_unit, gain) : 1.0;
    disp_rim = grad_rim * taper;
    float scatter_k = lerp(k, k * k, 0.5 * c) * taper;
    smear = -n_unit * m.grade.y * scatter_k;
}

float mat_srgb_to_linear_ch(float c) {
    float x = clamp(c, 0.0, 1.0);
    return x <= 0.04045 ? x / 12.92 : pow((x + 0.055) / 1.055, 2.4);
}

float3 mat_srgb_to_linear(float3 c) {
    return float3(mat_srgb_to_linear_ch(c.r), mat_srgb_to_linear_ch(c.g), mat_srgb_to_linear_ch(c.b));
}

float mat_linear_to_srgb_ch(float c) {
    float x = clamp(c, 0.0, 1.0);
    return x <= 0.0031308 ? x * 12.92 : 1.055 * pow(x, 1.0 / 2.4) - 0.055;
}

float3 mat_linear_to_srgb(float3 c) {
    return float3(mat_linear_to_srgb_ch(c.r), mat_linear_to_srgb_ch(c.g), mat_linear_to_srgb_ch(c.b));
}

float ig_dither_noise(float2 p) {
    return frac(52.9829189 * frac(dot(floor(p), float2(0.06711056, 0.00583715))));
}

float3 mat_norm3(float3 v) {
    float gmax = max(max(abs(v.x), abs(v.y)), abs(v.z));
    if (gmax > 1e15) {
        v /= gmax;
    }
    float len = length(v);
    return len > 1e-7 ? v / len : float3(0.0, 0.0, 1.0);
}

void duff_onb(float3 n, out float3 right, out float3 up) {
    float s = n.z >= 0.0 ? 1.0 : -1.0;
    float a = -1.0 / (s + n.z);
    float b = n.x * n.y * a;
    right = float3(1.0 + s * n.x * n.x * a, s * b, -s * n.x);
    up = float3(b, s + n.y * n.y * a, -n.y);
}

float eval_softbox_vis(float3 R, GpuStudioLight box, float ax, float ay, float inv_2soft) {
    float3 ldir = mat_norm3(float3(box.dir_hx.x - 0.25 * ax, box.dir_hx.y - 0.25 * ay, box.dir_hx.z));
    float3 rh = box.right_hy.xyz;
    float3 lright;
    float3 lup;
    float rmax = max(max(abs(rh.x), abs(rh.y)), abs(rh.z));
    if (!(rmax > 0.0)) {
        duff_onb(ldir, lright, lup);
    } else {
        float2 r2 = dd_add(dd_add(dd_two_prod(rh.x, rh.x), dd_two_prod(rh.y, rh.y)), dd_two_prod(rh.z, rh.z));
        float2 rlen = dd_sqrt(r2);
        float2 ux = dd_div(dd_from(rh.x), rlen);
        float2 uy = dd_div(dd_from(rh.y), rlen);
        float2 uz = dd_div(dd_from(rh.z), rlen);
        float2 proj = dd_add(dd_add(dd_mul(ux, dd_from(ldir.x)), dd_mul(uy, dd_from(ldir.y))),
                             dd_mul(uz, dd_from(ldir.z)));
        float2 ox = dd_sub(ux, dd_mul(proj, dd_from(ldir.x)));
        float2 oy = dd_sub(uy, dd_mul(proj, dd_from(ldir.y)));
        float2 oz = dd_sub(uz, dd_mul(proj, dd_from(ldir.z)));
        float2 o2 = dd_add(dd_add(dd_mul(ox, ox), dd_mul(oy, oy)), dd_mul(oz, oz));
        float olen = sqrt(max(o2.x, 0.0));
        if (!(olen > 1e-6)) {
            duff_onb(ldir, lright, lup);
        } else {
            lright = float3(ox.x, oy.x, oz.x) / olen;
            lup = cross(ldir, lright);
        }
    }
    float ax_v = abs(box.dir_hx.w);
    float ax_c = sqrt(max(1.0 - ax_v * ax_v, 0.0));
    float cx = box.dir_hx.w >= 0.0 ? ax_c : ax_v;
    float sx = box.dir_hx.w >= 0.0 ? ax_v : ax_c;
    float ay_v = abs(box.right_hy.w);
    float ay_c = sqrt(max(1.0 - ay_v * ay_v, 0.0));
    float cy = box.right_hy.w >= 0.0 ? ay_c : ay_v;
    float sy = box.right_hy.w >= 0.0 ? ay_v : ay_c;
    float r_dot_d = dot(R, ldir);
    float r_dot_r = dot(R, lright);
    float r_dot_u = dot(R, lup);
    float d_x = cx * abs(r_dot_r) - sx * r_dot_d;
    float d_y = cy * abs(r_dot_u) - sy * r_dot_d;
    float in_x = smoothstep01(0.5 - d_x * inv_2soft);
    float in_y = smoothstep01(0.5 - d_y * inv_2soft);
    return in_x * in_y;
}

float3 eval_studio(GpuMaterial m, Instance i, Out input, float2 p, float2 centre, float2 grad_normal) {
    if (m.grade.w <= 0.0) {
        return float3(0.0);
    }
    bool elem_anchor = (m.meta.x & MAT_FLAG_ANCHOR_ELEMENT) != 0;
    float2 g = grad_normal;
    if ((i.meta.w & TURNED) != 0 && !elem_anchor) {
        g = float2(i.p2.x * g.x - i.p2.y * g.y, i.p2.y * g.x + i.p2.x * g.y);
    }
    float3 R;
    if (max(abs(g.x), abs(g.y)) > 1e15) {
        R = float3(0.0, 0.0, -1.0);
    } else {
        float g2 = dot(g, g);
        float inv = 1.0 / (1.0 + g2);
        R = float3(-2.0 * g.x * inv, -2.0 * g.y * inv, (1.0 - g2) * inv);
    }
    float ax;
    float ay;
    if (elem_anchor) {
        ax = clamp(2.0 * (p.x - centre.x) / max(i.box.z, 1.0), -1.0, 1.0);
        ay = clamp(2.0 * (p.y - centre.y) / max(i.box.w, 1.0), -1.0, 1.0);
    } else {
        ax = clamp(2.0 * input.position.x / max(frame.viewport.x, 1.0) - 1.0, -1.0, 1.0);
        ay = clamp(2.0 * input.position.y / max(frame.viewport.y, 1.0) - 1.0, -1.0, 1.0);
    }
    float3 out_rgb = R.z >= 0.0 ? lerp(studio.ambient_horizon.rgb, studio.ambient_zenith.rgb, R.z)
                                : lerp(studio.ambient_horizon.rgb, studio.ambient_nadir.rgb, -R.z);
    float inv_2soft = m.surface.y;
    uint n = min(studio.meta.x, 4u);
    float3 spec_sum = float3(0.0);
    for (uint k = 0; k < n; k++) {
        float vis = eval_softbox_vis(R, studio.lights[k], ax, ay, inv_2soft);
        spec_sum += vis * studio.lights[k].radiance.rgb;
    }
    return (out_rgb + spec_sum * asfloat(m.meta.w)) * m.grade.w;
}

float3 studio_diffuse_env(float studio_gain) {
    return studio_gain > 0.0 ? asfloat(studio.meta.yzw) * studio_gain : float3(1.0);
}

float eval_absorption_channel(float a, float elev, float h_pos) {
    if (!(a > 0.0)) {
        return 1.0;
    }
    float prod = a * elev + a * h_pos;
    return prod < 88.0 ? exp(-prod) : 0.0;
}

// Per-channel Beer-Lambert optical attenuation across elevation and positive heightfield thickness.
float3 eval_absorption_atten(GpuMaterial m, float h_rim, float h_dome) {
    float3 ab = max(m.absorption_glow.xyz, float3(0.0));
    if (ab.r <= 0.0 && ab.g <= 0.0 && ab.b <= 0.0) {
        return float3(1.0);
    }
    float elev = max(m.depth_rim.x, 0.0);
    float h_pos = max(h_rim + h_dome, 0.0);
    return float3(eval_absorption_channel(ab.r, elev, h_pos), eval_absorption_channel(ab.g, elev, h_pos),
                  eval_absorption_channel(ab.b, elev, h_pos));
}

// Unified dielectric/metallic Fresnel, studio reflection, and self-emission shading in linear light.
float4 shade_material_surface(GpuMaterial m, Instance i, Out input, float2 p, float2 centre, float2 grad_normal,
                              float3 base_lin, float3 body_lin, float body_a, float noise) {
    bool has_studio = m.grade.w > 0.0;
    float f_d = 0.0;
    float schlick = 0.0;
    float3 lstudio = float3(0.0);
    if (has_studio) {
        float cos_th = 0.0;
        if (max(abs(grad_normal.x), abs(grad_normal.y)) <= 1e15) {
            cos_th = 1.0 / sqrt(1.0 + dot(grad_normal, grad_normal));
        }
        float one_m = 1.0 - cos_th;
        float one_m2 = one_m * one_m;
        schlick = one_m2 * one_m2 * one_m;
        float f0_d = m.optics.x;
        f_d = f0_d + (1.0 - f0_d) * schlick;
        lstudio = eval_studio(m, i, input, p, centre, grad_normal);
    }
    float metal = clamp(m.surface.x, 0.0, 1.0);
    float3 f_m = base_lin + (1.0 - base_lin) * schlick;
    float3 f_eff = lerp(float3(f_d), f_m, metal);
    float em_str = max(m.emission.w, 0.0);
    float3 em_lin = m.emission.xyz;
    float3 out_lin = body_lin * (1.0 - metal) * (1.0 - f_d) + f_eff * lstudio + em_lin;
    float spec_a = has_studio ? clamp(f_d, 0.0, 1.0) : 0.0;
    float sa = clamp(body_a + (1.0 - body_a) * max(max(spec_a, metal), clamp(em_str, 0.0, 1.0)), 0.0, 1.0);
    float3 enc = sa > 1e-6 ? mat_linear_to_srgb(out_lin / sa) * sa : float3(0.0);
    float3 out_rgb = clamp(enc + noise * sa, float3(0.0), float3(sa));
    return float4(out_rgb, sa);
}

// Positional specular rim highlight composited OVER the material surface.
float4 eval_rim_light(GpuMaterial m, Instance i, Out input, float2 p, float2 centre, float d_true) {
    float op = clamp(i.c0.w, 0.0, 1.0);
    if ((m.meta.x & MAT_FLAG_LEGACY) != 0 || m.depth_rim.z <= 0.0 || op <= 0.0 ||
        (m.rim_light_colour.a <= 0.0 && m.rim_light_colour2.a <= 0.0)) {
        return float4(0.0);
    }
    float thick = min(i.box.z, i.box.w);
    float cov = clamp(band_cover(-d_true, thick, m.depth_rim.z), 0.0, 1.0);
    if (cov <= 0.0) {
        return float4(0.0);
    }
    bool elem_anchor = (m.meta.x & MAT_FLAG_ANCHOR_ELEMENT) != 0;
    float2 ref_size = elem_anchor ? i.box.zw : max(frame.viewport, float2(1.0));
    float2 ref_centre = elem_anchor ? centre : 0.5 * ref_size;
    float2 rpos = (elem_anchor ? p : input.position.xy) - ref_centre;
    float rad = m.depth_rim.w * (3.14159265 / 180.0);
    float2 u = float2(cos(rad), sin(rad));
    float len = abs(ref_size.x * u.x) + abs(ref_size.y * u.y);
    float2 d_dir = len > 0.0 ? u / len : float2(0.0);
    float t = clamp(dot(rpos, d_dir) + 0.5, 0.0, 1.0);
    float lo = clamp(t / 0.38, 0.0, 1.0);
    float hi = clamp((t - 0.62) / 0.38, 0.0, 1.0);
    float tail = clamp(m.fallback_tail.w, 0.0, 1.0);
    float4 c0 = m.rim_light_colour;
    float4 c1 = m.rim_light_colour2;
    float4 col = lerp(lerp(c0, c1, lo), lerp(c1, c0, tail), hi);
    float rim_a = clamp(col.a, 0.0, 1.0) * cov * op;
    return float4(col.rgb * rim_a, rim_a);
}

float4 eval_material_shadow(GpuMaterial m, Instance i, Out input) {
    float elev = m.depth_rim.x;
    float sa_base = clamp(studio.lights[0].radiance.w * clamp(i.c0.w, 0.0, 1.0), 0.0, 1.0);
    if (!(sa_base > 1e-5)) {
        return float4(0.0);
    }
    float2 offset = float2(studio.ambient_zenith.w, studio.ambient_horizon.w) * elev;
    if (!(abs(offset.x) <= 3.402823466e38 && abs(offset.y) <= 3.402823466e38)) {
        return float4(0.0);
    }
    float blur = max(studio.ambient_nadir.w * elev, 1.0);
    float denom = blur * 0.5 * 1.41421356;
    float cov = 0.5;
    if (denom <= 3.402823466e38) {
        float2 p = input.position.xy - offset;
        if ((i.meta.w & TURNED) != 0) {
            float4 t = i.p2;
            float2 v = p - t.zw;
            p = t.zw + float2(t.x * v.x + t.y * v.y, t.x * v.y - t.y * v.x);
        }
        float2 half_size = 0.5 * i.box.zw;
        float2 centre = i.box.xy + half_size;
        float2 local = p - centre;
        if (!(abs(local.x) <= 3.402823466e38 && abs(local.y) <= 3.402823466e38)) {
            return float4(0.0);
        }
        float4 r_true = clamp(i.radii, float4(0.0), float4(min(half_size.x, half_size.y)));
        float d;
        if (i.c0.y > 0.0 && i.c0.z > 0.0) {
            float d_box_check = rounded_box_safe(local, half_size, r_true);
            if (d_box_check >= 4.0 * denom) {
                return float4(0.0);
            }
            if (abs(p.y) < 65536.0 && abs(i.c0.x) < 65536.0 &&
                abs(p.y - i.c0.x) >= i.c0.z + max(d_box_check, 0.0) + 1.0) {
                d = d_box_check;
            } else {
                float2 dummy_u;
                float dummy_h;
                bool fold_empty = (i.meta.w & INST_FOLD_EMPTY) != 0;
                folded_outline_grad(local, centre, p, half_size, r_true, i.c0, 2, fold_empty, d, dummy_u, dummy_h);
            }
        } else {
            d = rounded_box_safe(local, half_size, r_true);
        }
        cov = clamp(0.5 - 0.5 * erf_of(d / denom), 0.0, 1.0);
    }
    float a = sa_base * cov;
    return a > 1e-5 ? float4(0.0, 0.0, 0.0, a) : float4(0.0);
}

// Dedicated opaque/fallback material entry point (zero backdrop bindings).
[shader("fragment")]
float4 material_opaque_main(Out input) : SV_Target {
    Instance i = instances[input.index];
    GpuMaterial m = materials[i.meta.w >> 8];
    if ((i.meta.w & INST_SHADOW) != 0) {
        return eval_material_shadow(m, i, input);
    }
    float2 p = shape_pos(i, input);
    float2 centre = i.box.xy + 0.5 * i.box.zw;
    float2 half_size = 0.5 * i.box.zw;
    float rho0 = min(half_size.x, half_size.y);
    float op = clamp(i.c0.w, 0.0, 1.0);
    if (!(rho0 > 0.0) || !(op > 0.0)) {
        return float4(0.0);
    }
    bool folded = i.c0.y > 0.0 && i.c0.z > 0.0;
    float4 r_true = clamp(i.radii, float4(0.0), float4(rho0));
    float d_true;
    float cover;
    bool has_folded_grad = false;
    float2 folded_u = float2(0.0);
    float folded_h = 0.0;
    if (folded) {
        if ((m.meta.x & MAT_FLAG_LEGACY) != 0) {
            d_true = lens_outline(i, p);
            float2 g = float2(lens_outline(i, p + float2(0.5, 0.0)) - lens_outline(i, p - float2(0.5, 0.0)),
                              lens_outline(i, p + float2(0.0, 0.5)) - lens_outline(i, p - float2(0.0, 0.5)));
            float n = length(g);
            d_true = n > 0.0 ? d_true / n : d_true;
        } else if (abs(p.y) < 65536.0 && abs(i.c0.x) < 65536.0 && abs(p.y - i.c0.x) >= i.c0.z + 0.51) {
            d_true = rounded_box(p - centre, half_size, r_true);
        } else {
            bool fold_empty = (i.meta.w & INST_FOLD_EMPTY) != 0;
            folded_outline_grad(p - centre, centre, p, half_size, r_true, i.c0, 1, fold_empty, d_true, folded_u,
                                folded_h);
            has_folded_grad = true;
        }
        cover = clamp(0.5 - d_true, 0.0, 1.0);
    } else {
        float thick = min(i.box.z, i.box.w);
        d_true = rounded_box(p - centre, half_size, r_true);
        cover = clamp(span_over(min(-d_true, thick * 0.5), 0.0, thick), 0.0, 1.0);
    }
    float cov = cover * op;
    // Both surface and inset rim-light coverage vanish whenever d_true >= 0.5 (cov <= 0).
    if (!(cov > 0.0)) {
        return float4(0.0);
    }
    float noise = (ig_dither_noise(input.position.xy) - 0.5) * i.p0.x / 255.0;
    bool force_fallback = (i.meta.w & INST_FORCE_FALLBACK) != 0;
    bool has_studio = m.grade.w > 0.0;
    float metal = clamp(m.surface.x, 0.0, 1.0);
    float em_str = max(m.emission.w, 0.0);
    bool has_absorption = m.absorption_glow.x > 0.0 || m.absorption_glow.y > 0.0 || m.absorption_glow.z > 0.0;
    float4 surface_premul;
    if ((m.meta.x & MAT_FLAG_LEGACY) == 0 && (has_studio || metal > 0.0 || em_str > 0.0 || (force_fallback && has_absorption))) {
        float2 local = p - centre;
        float2 grad_rim = float2(0.0);
        float2 dummy_disp;
        float2 dummy_smear;
        float h_rim = 0.0;
        float dummy_k = 0.0;
        if (m.optics.z > 0.0 && (has_studio || (force_fallback && has_absorption))) {
            eval_material_rim(m, local, centre, p, half_size, rho0, r_true, i.c0, folded, d_true, has_folded_grad,
                              folded_u, folded_h, grad_rim, dummy_disp, dummy_smear, h_rim, dummy_k);
        }
        bool need_dome = m.depth_rim.y != 0.0 && (has_studio || (force_fallback && has_absorption));
        float2 dome_n = float2(0.0);
        float dome_dm = 0.0;
        bool dome_has_fold = false;
        float dome_fold_num = 0.0;
        bool dome_ok =
            need_dome && eval_dome_terms(local, p.y, half_size, rho0, i.c0, dome_n, dome_dm, dome_has_fold, dome_fold_num);
        float2 grad_dome =
            (has_studio && dome_ok)
                ? eval_dome_normal_terms(m.depth_rim.y, dome_n, dome_dm, dome_has_fold, dome_fold_num, rho0, i.c0)
                : float2(0.0);
        float2 grad_normal = has_studio ? (grad_rim + grad_dome) : float2(0.0);
        float3 base_lin = m.base_colour.rgb;
        float base_a = clamp(m.base_colour.a, 0.0, 1.0);
        float3 diff_env = has_studio ? studio_diffuse_env(m.grade.w) : float3(1.0);
        float3 body_lin;
        float body_a;
        if (force_fallback) {
            float h_dome =
                (has_absorption && dome_ok) ? eval_dome_height_terms(m.depth_rim.y, dome_dm, rho0) : 0.0;
            float3 atten = has_absorption ? eval_absorption_atten(m, h_rim, h_dome) : float3(1.0);
            float trans = clamp(m.surface.z, 0.0, 1.0);
            float f_a = (1.0 - trans) * base_a;
            float3 trgb = m.fallback_tail.rgb * atten;
            body_lin = base_lin * diff_env * f_a + (1.0 - f_a) * trgb;
            body_a = 1.0;
        } else {
            body_lin = base_lin * diff_env * base_a;
            body_a = base_a;
        }
        float4 s = shade_material_surface(m, i, input, p, centre, grad_normal, base_lin, body_lin, body_a, noise);
        surface_premul = s * cov;
    } else {
        float4 col = force_fallback ? float4(m.fallback_tail.rgb, 1.0) : m.base_colour;
        float3 rgb = clamp(col.rgb + noise, 0.0, 1.0);
        float a = clamp(col.a, 0.0, 1.0) * cov;
        surface_premul = float4(rgb * a, a);
    }
    float4 rim_premul = eval_rim_light(m, i, input, p, centre, d_true);
    return rim_premul + (1.0 - rim_premul.a) * surface_premul;
}

// Dedicated additive outer emission glow entry point (zero backdrop bindings).
[shader("fragment")]
float4 material_glow_main(Out input) : SV_Target {
    Instance i = instances[input.index];
    GpuMaterial m = materials[i.meta.w >> 8];
    float glow_r = m.absorption_glow.w;
    float em_str = max(m.emission.w, 0.0);
    float op = clamp(i.c0.w, 0.0, 1.0);
    float3 em_lin = max(m.emission.xyz, float3(0.0));
    if (!(glow_r > 0.0) || !(em_str > 0.0) || !(op > 0.0) || (em_lin.r + em_lin.g + em_lin.b) <= 0.0) {
        return float4(0.0);
    }
    float2 p = shape_pos(i, input);
    float2 centre = i.box.xy + 0.5 * i.box.zw;
    float2 half_size = 0.5 * i.box.zw;
    float rho0 = min(half_size.x, half_size.y);
    if (!(rho0 > 0.0)) {
        return float4(0.0);
    }
    float4 r_true = clamp(i.radii, float4(0.0), float4(rho0));
    float d;
    if (i.c0.y > 0.0 && i.c0.z > 0.0) {
        float d_box_check = rounded_box(p - centre, half_size, r_true);
        if (abs(p.y) < 65536.0 && abs(i.c0.x) < 65536.0 &&
            abs(p.y - i.c0.x) >= i.c0.z + max(d_box_check, 0.0) + 1.0) {
            d = d_box_check;
        } else {
            float2 dummy_u;
            float dummy_h;
            bool fold_empty = (i.meta.w & INST_FOLD_EMPTY) != 0;
            folded_outline_grad(p - centre, centre, p, half_size, r_true, i.c0, 2, fold_empty, d, dummy_u, dummy_h);
        }
    } else {
        d = rounded_box(p - centre, half_size, r_true);
    }
    float denom = glow_r * 0.5 * 1.41421356;
    float glow_cover = clamp(0.5 - 0.5 * erf_of(d / denom), 0.0, 1.0);
    if (!(glow_cover > 0.0)) {
        return float4(0.0);
    }
    float cov_op = glow_cover * op;
    float scale = em_str * cov_op;
    float3 glow_val = em_lin * cov_op;
    float3 glow_srgb = mat_linear_to_srgb(glow_val);
    float glow_peak = max(glow_srgb.r, max(glow_srgb.g, glow_srgb.b));
    float glow_a = max(clamp(scale, 0.0, 1.0), glow_peak);
    if (glow_a <= 1e-5) {
        return float4(0.0);
    }
    float noise = (ig_dither_noise(input.position.xy) - 0.5) * i.p0.x / 255.0;
    float3 out_rgb = float3(glow_val.r > 0.0 ? clamp(glow_srgb.r + noise * glow_a, 0.0, glow_a) : 0.0,
                            glow_val.g > 0.0 ? clamp(glow_srgb.g + noise * glow_a, 0.0, glow_a) : 0.0,
                            glow_val.b > 0.0 ? clamp(glow_srgb.b + noise * glow_a, 0.0, glow_a) : 0.0);
    return float4(out_rgb, glow_a);
}

// Sample a transmissive material's blurred backdrop with optional 8-tap inward scatter.
float4 sample_material_backdrop(Instance i, float2 q, float2 smear) {
    float4 region = i.p1;
#ifdef UMBER_VK_PAGED
    float4 c = page_0.SampleLevel(linear_sampler, clamp_lens_uv(i.meta.y, (q - region.xy) / region.zw), 0.0);
    if (dot(smear, smear) > 0.0) {
        for (int s = 1; s < 8; s++) {
            c += page_0.SampleLevel(linear_sampler,
                                    clamp_lens_uv(i.meta.y, (q + smear * (float(s) / 7.0) - region.xy) / region.zw),
                                    0.0);
        }
        c /= 8.0;
    }
#elif defined(UMBER_WGSL)
    uint slot = find_page(i.meta.y + frame.lens_base);
    float4 c = sample_lens_page(slot, (q - region.xy) / region.zw);
    if (dot(smear, smear) > 0.0) {
        for (int s = 1; s < 8; s++) {
            c += sample_lens_page(slot, (q + smear * (float(s) / 7.0) - region.xy) / region.zw);
        }
        c /= 8.0;
    }
#else
    uint t = i.meta.y + frame.lens_base;
    float4 c = sample_texture(t, clamp_lens_uv(i.meta.y, (q - region.xy) / region.zw));
    if (dot(smear, smear) > 0.0) {
        for (int s = 1; s < 8; s++) {
            c += sample_texture(t, clamp_lens_uv(i.meta.y, (q + smear * (float(s) / 7.0) - region.xy) / region.zw));
        }
        c /= 8.0;
    }
#endif
    return c;
}

// Sample a transmissive material's softened rim backdrop with optional 8-tap inward scatter.
float4 sample_material_rim_backdrop(Instance i, float2 q, float2 smear) {
    float4 region = i.c1;
#ifdef UMBER_VK_PAGED
    float4 c =
        page_1.SampleLevel(linear_sampler, clamp_lens_uv(i.meta.y + MAX_LENSES, (q - region.xy) / region.zw), 0.0);
    if (dot(smear, smear) > 0.0) {
        for (int s = 1; s < 8; s++) {
            c += page_1.SampleLevel(
                linear_sampler,
                clamp_lens_uv(i.meta.y + MAX_LENSES, (q + smear * (float(s) / 7.0) - region.xy) / region.zw), 0.0);
        }
        c /= 8.0;
    }
#elif defined(UMBER_WGSL)
    uint slot = find_page(i.meta.y + frame.lens_base + MAX_LENSES);
    float4 c = sample_lens_page(slot, (q - region.xy) / region.zw);
    if (dot(smear, smear) > 0.0) {
        for (int s = 1; s < 8; s++) {
            c += sample_lens_page(slot, (q + smear * (float(s) / 7.0) - region.xy) / region.zw);
        }
        c /= 8.0;
    }
#else
    uint t = i.meta.y + frame.lens_base + MAX_LENSES;
    float4 c = sample_texture(t, clamp_lens_uv(i.meta.y + MAX_LENSES, (q - region.xy) / region.zw));
    if (dot(smear, smear) > 0.0) {
        for (int s = 1; s < 8; s++) {
            c += sample_texture(
                t, clamp_lens_uv(i.meta.y + MAX_LENSES, (q + smear * (float(s) / 7.0) - region.xy) / region.zw));
        }
        c /= 8.0;
    }
#endif
    return c;
}

float2 glass_screen_vector(Instance i, float2 v) {
    return float2(i.p2.x * v.x - i.p2.y * v.y, i.p2.y * v.x + i.p2.x * v.y);
}

float eval_material_glass_cover(Out input) {
    Instance i = instances[input.index];
    GpuMaterial m = materials[i.meta.w >> 8];
    float2 p = shape_pos(i, input);
    float2 centre = i.box.xy + 0.5 * i.box.zw;
    float2 half_size = 0.5 * i.box.zw;
    float rho0 = min(half_size.x, half_size.y);
    if (!(rho0 > 0.0) || !(i.c0.w > 0.0)) {
        return 0.0;
    }
    float d;
    if ((m.meta.x & MAT_FLAG_LEGACY) != 0) {
        if (i.c0.y > 0.0) {
            d = lens_outline(i, p);
            float2 g = float2(lens_outline(i, p + float2(0.5, 0.0)) - lens_outline(i, p - float2(0.5, 0.0)),
                              lens_outline(i, p + float2(0.0, 0.5)) - lens_outline(i, p - float2(0.0, 0.5)));
            float n = length(g);
            d = n > 0.0 ? d / n : d;
        } else {
            d = rounded_box(p - centre, half_size, i.radii);
        }
        return clamp(0.5 - d, 0.0, 1.0) * i.c0.w;
    }
    float2 local = p - centre;
    float4 r_true = clamp(i.radii, float4(0.0), float4(rho0));
    if (i.c0.y > 0.0 && i.c0.z > 0.0 &&
        !(abs(p.y) < 65536.0 && abs(i.c0.x) < 65536.0 && abs(p.y - i.c0.x) >= i.c0.z + 0.51)) {
        float2 dummy_u;
        float dummy_h;
        bool fold_empty = (i.meta.w & INST_FOLD_EMPTY) != 0;
        folded_outline_grad(local, centre, p, half_size, r_true, i.c0, 1, fold_empty, d, dummy_u, dummy_h);
    } else {
        d = rounded_box(local, half_size, r_true);
    }
    float cover = clamp(0.5 - d, 0.0, 1.0) * clamp(i.c0.w, 0.0, 1.0);
    if (!(cover > 0.0)) {
        return 0.0;
    }
    float rim_a = eval_rim_light(m, i, input, p, centre, d).a;
    return cover + rim_a - cover * rim_a;
}

void eval_material_glass(Out input, out float4 out_premul, out float out_cover) {
    Instance i = instances[input.index];
    GpuMaterial m = materials[i.meta.w >> 8];
    float2 p = shape_pos(i, input);
    float opacity = i.c0.w;
    float dither = i.p0.x;
    float vivid = m.grade.z;
    float2 centre = i.box.xy + 0.5 * i.box.zw;
    float2 half_size = 0.5 * i.box.zw;
    float rho0 = min(half_size.x, half_size.y);
    if (!(rho0 > 0.0) || !(opacity > 0.0)) {
        out_premul = float4(0.0);
        out_cover = 0.0;
        return;
    }
    if ((m.meta.x & MAT_FLAG_LEGACY) != 0) {
        float reach = -m.optics.y, band = m.optics.z, scatter = m.grade.y, rim_curve = m.optics.w;
        float d;
        float2 g = float2(0.0);
        float n = 0.0;
        bool rim_active = band > 0.0 && (reach != 0.0 || scatter != 0.0);
        if (i.c0.y > 0.0) {
            d = lens_outline(i, p);
            g = float2(lens_outline(i, p + float2(0.5, 0.0)) - lens_outline(i, p - float2(0.5, 0.0)),
                       lens_outline(i, p + float2(0.0, 0.5)) - lens_outline(i, p - float2(0.0, 0.5)));
            n = length(g);
            d = n > 0.0 ? d / n : d;
        } else {
            d = rounded_box(p - centre, half_size, i.radii);
        }
        float coverage = clamp(0.5 - d, 0.0, 1.0) * opacity;
        if (!(coverage > 0.0)) {
            out_premul = float4(0.0);
            out_cover = 0.0;
            return;
        }
        if (!(i.c0.y > 0.0) && rim_active && -d < band) {
            g = float2(rounded_box(p + float2(0.5, 0.0) - centre, half_size, i.radii) - rounded_box(p - float2(0.5, 0.0) - centre, half_size, i.radii),
                       rounded_box(p + float2(0.0, 0.5) - centre, half_size, i.radii) - rounded_box(p - float2(0.0, 0.5) - centre, half_size, i.radii));
            n = length(g);
        }
        float2 q = p;
        float2 smear = float2(0.0);
        if (rim_active && -d < band) {
            float k = clamp(1.0 - (-d) / band, 0.0, 1.0);
            if (n > 0.0 && k > 0.0) {
                if (rim_curve > 0.0) {
                    float2 local = p - centre;
                    float r_corner = local.x < 0.0 ? (local.y < 0.0 ? i.radii.x : i.radii.w)
                                                   : (local.y < 0.0 ? i.radii.y : i.radii.z);
                    r_corner = min(r_corner, rho0);
                    float2 inner = max(half_size - r_corner, float2(0.0));
                    float edge_pos = 0.0;
                    if (inner.x >= inner.y) {
                        if (inner.x > 0.0 && abs(local.x) < inner.x) {
                            edge_pos = clamp(1.0 - abs(local.x) / max(inner.x, 1.0), 0.0, 1.0);
                        }
                    } else if (inner.y > 0.0 && abs(local.y) < inner.y) {
                        edge_pos = clamp(1.0 - abs(local.y) / max(inner.y, 1.0), 0.0, 1.0);
                    }
                    float taper = 1.0 - 0.45 * rim_curve * (edge_pos * edge_pos * (3.0 - 2.0 * edge_pos));
                    float bend_k = lerp(k * k, k * k * k, rim_curve) * taper;
                    float scatter_k = lerp(k, k * k, 0.5 * rim_curve) * taper;
                    q = p + g / n * reach * bend_k;
                    smear = -g / n * scatter * scatter_k;
                } else {
                    q = p + g / n * reach * k * k;
                    smear = -g / n * scatter * k;
                }
            }
        }
        if ((i.meta.w & TURNED) != 0) {
            q = input.position.xy + glass_screen_vector(i, q - p);
            smear = glass_screen_vector(i, smear);
        }
        float3 c = sample_material_backdrop(i, q, smear).rgb;
        float grey = dot(c, float3(0.213, 0.715, 0.072));
        c = clamp(grey + (c - grey) * (1.0 + vivid), 0.0, 1.0);
        c = lerp(c, m.tint.rgb, m.tint.a);
        c += (ig_dither_noise(input.position.xy) - 0.5) * dither / 255.0;
        out_cover = coverage;
        out_premul = float4(c * coverage, coverage);
        return;
    }
    float2 local = p - centre;
    float4 r_true = clamp(i.radii, float4(0.0), float4(rho0));
    bool folded = i.c0.y > 0.0 && i.c0.z > 0.0;
    bool in_fold = folded && !(abs(p.y) < 65536.0 && abs(i.c0.x) < 65536.0 && abs(p.y - i.c0.x) >= i.c0.z + 0.51);
    float d;
    float2 folded_u = float2(0.0);
    float folded_h = 0.0;
    if (in_fold) {
        bool fold_empty = (i.meta.w & INST_FOLD_EMPTY) != 0;
        folded_outline_grad(local, centre, p, half_size, r_true, i.c0, 1, fold_empty, d, folded_u, folded_h);
    } else {
        d = rounded_box(local, half_size, r_true);
    }
    float cover = clamp(0.5 - d, 0.0, 1.0) * clamp(opacity, 0.0, 1.0);
    // Both glass surface and inset rim-light coverage vanish whenever d >= 0.5 (cover <= 0).
    if (!(cover > 0.0)) {
        out_premul = float4(0.0);
        out_cover = 0.0;
        return;
    }
    bool has_studio = m.grade.w > 0.0;
    float metal = clamp(m.surface.x, 0.0, 1.0);
    float em_str = max(m.emission.w, 0.0);
    bool has_absorption = m.absorption_glow.x > 0.0 || m.absorption_glow.y > 0.0 || m.absorption_glow.z > 0.0;
    float2 grad_rim = float2(0.0);
    float2 disp_rim = float2(0.0);
    float2 smear = float2(0.0);
    float h_rim = 0.0;
    float rim_k = 0.0;
    float rim_soft = asfloat(m.meta.y);
    bool rim_soft_active = (i.meta.w & INST_RIM_SOFT) != 0 && rim_soft > 0.0;
    if (m.optics.z > 0.0 && (m.optics.y != 0.0 || m.grade.y > 0.0 || has_studio || has_absorption || rim_soft_active)) {
        eval_material_rim(m, local, centre, p, half_size, rho0, r_true, i.c0, folded, d, in_fold, folded_u, folded_h,
                          grad_rim, disp_rim, smear, h_rim, rim_k);
    }
    float dome_rb = asfloat(m.meta.z);
    bool need_dome = dome_rb != 0.0 || (m.depth_rim.y != 0.0 && (has_studio || has_absorption));
    float2 dome_n = float2(0.0);
    float dome_dm = 0.0;
    bool dome_has_fold = false;
    float dome_fold_num = 0.0;
    bool dome_ok =
        need_dome && eval_dome_terms(local, p.y, half_size, rho0, i.c0, dome_n, dome_dm, dome_has_fold, dome_fold_num);
    float2 disp_dome = dome_ok ? eval_dome_disp_terms(dome_rb, dome_n, dome_dm, dome_has_fold, dome_fold_num, rho0, i.c0)
                               : float2(0.0);
    float2 q = p + m.optics.y * disp_rim + disp_dome;
    if ((i.meta.w & TURNED) != 0) {
        q = input.position.xy + glass_screen_vector(i, m.optics.y * disp_rim + disp_dome);
        smear = glass_screen_vector(i, smear);
    }
    float4 sample;
    if (rim_soft_active && rim_k > 0.0) {
        float soft_w = smoothstep01(2.0 * rim_k) * clamp(rim_soft * 2.0, 0.0, 1.0);
        if (soft_w >= 1.0) {
            sample = sample_material_rim_backdrop(i, q, smear);
        } else if (soft_w > 0.0) {
            sample = lerp(sample_material_backdrop(i, q, smear), sample_material_rim_backdrop(i, q, smear), soft_w);
        } else {
            sample = sample_material_backdrop(i, q, smear);
        }
    } else {
        sample = sample_material_backdrop(i, q, smear);
    }
    float tra = clamp(sample.a, 0.0, 1.0);
    float3 tint_premul = clamp(m.tint.rgb, 0.0, 1.0);
    float ta = clamp(m.tint.a, 0.0, 1.0);
    bool is_exact = (m.meta.x & MAT_FLAG_EXACT) != 0;
    float trans = clamp(m.surface.z, 0.0, 1.0);
    float base_a = clamp(m.base_colour.a, 0.0, 1.0);
    float f_a = (1.0 - trans) * base_a;
    float noise = (ig_dither_noise(input.position.xy) - 0.5) * dither / 255.0;
    bool full_shade = has_studio || metal > 0.0 || em_str > 0.0;
    float4 surface_premul;
    if (is_exact && !full_shade && !has_absorption && f_a <= 0.0) {
        float3 srgb = float3(0.0);
        if (tra > 1e-6) {
            float3 st = clamp(sample.rgb / tra, 0.0, 1.0);
            float grey = dot(st, float3(0.213, 0.715, 0.072));
            st = clamp(grey + (st - grey) * (1.0 + vivid), 0.0, 1.0);
            srgb = st * tra;
        }
        srgb = tint_premul + srgb * (1.0 - ta);
        tra = clamp(ta + tra * (1.0 - ta), 0.0, 1.0);
        float sa = tra;
        float3 out_rgb = clamp(srgb + noise * sa, float3(0.0), float3(sa));
        surface_premul = float4(out_rgb * cover, sa * cover);
    } else {
        float h_dome =
            (has_absorption && dome_ok && m.depth_rim.y != 0.0) ? eval_dome_height_terms(m.depth_rim.y, dome_dm, rho0)
                                                                : 0.0;
        float3 atten = has_absorption ? eval_absorption_atten(m, h_rim, h_dome) : float3(1.0);
        float3 trgb;
        if (is_exact) {
            float3 srgb = float3(0.0);
            if (tra > 1e-6) {
                float3 st = clamp(sample.rgb / tra, 0.0, 1.0);
                float grey = dot(st, float3(0.213, 0.715, 0.072));
                st = clamp(grey + (st - grey) * (1.0 + vivid), 0.0, 1.0);
                srgb = st * tra;
            }
            srgb = tint_premul + srgb * (1.0 - ta);
            tra = clamp(ta + tra * (1.0 - ta), 0.0, 1.0);
            trgb = tra > 1e-6 ? mat_srgb_to_linear(srgb / tra) * atten * tra : float3(0.0);
        } else {
            trgb = float3(0.0);
            if (tra > 1e-6) {
                float3 st = sample.rgb / tra;
                float grey = dot(st, float3(0.213, 0.715, 0.072));
                st = max(grey + (st - grey) * (1.0 + vivid), 0.0);
                trgb = st * atten * tra;
            }
            trgb = tint_premul + trgb * (1.0 - ta);
            tra = clamp(ta + tra * (1.0 - ta), 0.0, 1.0);
        }
        float3 base_lin = m.base_colour.rgb;
        float3 diff_env = has_studio ? studio_diffuse_env(m.grade.w) : float3(1.0);
        float3 body_lin = (f_a > 0.0 ? base_lin * diff_env * f_a : float3(0.0)) + (1.0 - f_a) * trgb;
        float body_a = clamp(f_a + (1.0 - f_a) * tra, 0.0, 1.0);
        if (full_shade) {
            float2 grad_dome =
                (has_studio && dome_ok && m.depth_rim.y != 0.0)
                    ? eval_dome_normal_terms(m.depth_rim.y, dome_n, dome_dm, dome_has_fold, dome_fold_num, rho0, i.c0)
                    : float2(0.0);
            float2 grad_normal = has_studio ? (grad_rim + grad_dome) : float2(0.0);
            float4 s = shade_material_surface(m, i, input, p, centre, grad_normal, base_lin, body_lin, body_a, noise);
            surface_premul = s * cover;
        } else {
            float sa = body_a;
            float3 enc = sa > 1e-6 ? mat_linear_to_srgb(body_lin / sa) * sa : float3(0.0);
            float3 out_rgb = clamp(enc + noise * sa, float3(0.0), float3(sa));
            surface_premul = float4(out_rgb * cover, sa * cover);
        }
    }
    float4 rim_premul = eval_rim_light(m, i, input, p, centre, d);
    out_premul = rim_premul + (1.0 - rim_premul.a) * surface_premul;
    out_cover = cover + rim_premul.a - cover * rim_premul.a;
}

#ifndef UMBER_WGSL
struct GlassDualOut {
    [[vk::location(0)]] [[vk::index(0)]] float4 colour : SV_Target0;
    [[vk::location(0)]] [[vk::index(1)]] float4 cover : SV_Target1;
};

// Single-pass dual-source transmissive material entry point for Vulkan dualSrcBlend.
[shader("fragment")]
GlassDualOut material_glass_dual_main(Out input) {
    float4 premul;
    float cover;
    eval_material_glass(input, premul, cover);
    GlassDualOut o;
    o.colour = premul;
    o.cover = float4(0.0, 0.0, 0.0, cover);
    return o;
}
#endif

// Portable coverage-punch entry point for two-pass PUNCH + ADD glass compositing.
[shader("fragment")]
float4 material_glass_punch_main(Out input) : SV_Target {
    return float4(0.0, 0.0, 0.0, eval_material_glass_cover(input));
}

// Portable premultiplied-source entry point for two-pass PUNCH + ADD glass compositing.
[shader("fragment")]
float4 material_glass_main(Out input) : SV_Target {
    float4 premul;
    float cover;
    eval_material_glass(input, premul, cover);
    return premul;
}

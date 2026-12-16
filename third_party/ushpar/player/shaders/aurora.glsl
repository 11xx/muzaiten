// Dimensional rolling silk aurora backdrop.
// Included in glass.frag after bindings, constants, and ink().
// Public entry point: vec3 auroraSky(vec2 p, vec3 bg)
// Private symbols use the `au` prefix.

const float auTau = 6.28318530718;

float auPhase(float phase, float rate, float offset) {
    float period = auTau / max(rate, 1e-4);
    return mod(phase, period) * rate + offset;
}

float auHash12(vec2 p) {
    vec3 p3 = fract(vec3(p.xyx) * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return fract((p3.x + p3.y) * p3.z);
}

vec2 auHash22(vec2 p) {
    vec3 p3 = fract(vec3(p.xyx) * vec3(0.1031, 0.1030, 0.0973));
    p3 += dot(p3, p3.yzx + 33.33);
    return fract((p3.xx + p3.yz) * p3.zy);
}

float auNoise(vec2 p) {
    vec2 i = floor(p);
    vec2 f = fract(p);
    vec2 u = f * f * (3.0 - 2.0 * f);
    float a = auHash12(i);
    float b = auHash12(i + vec2(1.0, 0.0));
    float c = auHash12(i + vec2(0.0, 1.0));
    float d = auHash12(i + vec2(1.0, 1.0));
    return mix(mix(a, b, u.x), mix(c, d, u.x), u.y);
}

float auFbm(vec2 p) {
    float v = 0.0;
    float a = 0.5;
    mat2 rot = mat2(0.80, -0.60, 0.60, 0.80);
    for (int i = 0; i < 4; i++) {
        v += a * auNoise(p);
        p = rot * p * 2.04 + vec2(11.3, 7.1);
        a *= 0.5;
    }
    return v;
}

struct auPalette {
    vec3 dusk;
    vec3 warm;
    vec3 cool;
    vec3 glint;
    vec3 bridge;
    vec3 coolRim;
    vec3 warmRim;
};

struct auSheetOut {
    vec3 emission;
    vec3 absorb;
    float opacity;
    float crestField;
};

// Evaluate a single 3D sculpted, rolling, satin-woven translucent silk sheet.
// Uses cylindrical foreshortening (phi = asin(v)), 3D directional satin shading
// driven by artwork environmental light and overhead skylight, deep shadowed
// fold valleys, multi-octave flowing warp fibers, incandescent grazing rims,
// and specular-gated curvilinear woven micro-glitter.
auSheetOut auSilkSheet(
    vec2 q,
    float spineY,
    float slope,
    float halfW,
    float roll,
    float fiberFreq,
    float pleatFreq,
    float sharpness,
    float warmBias,
    float opacityScale,
    float dustAmt,
    float tFlow,
    float tSpark,
    float pxFoot,
    vec2 artDirQ,
    float artProx,
    float lightAmt,
    auPalette pal
) {
    auSheetOut o;
    o.emission = vec3(0.0);
    o.absorb = vec3(1.0);
    o.opacity = 0.0;
    o.crestField = 0.0;

    float dy = q.y - spineY;
    float invCos = inversesqrt(1.0 + slope * slope);
    float dPerp = dy * invCos;
    float w = max(halfW, 0.015);
    float v = dPerp / w;

    float absV = abs(v);
    if (absV > 2.25) {
        return o;
    }

    // Curvilinear arc-length coordinate tangent to the curved silk spine.
    float uLocal = q.x + dy * slope * invCos * invCos * 0.46;

    // Soft optical light scatter outside the silk silhouette.
    float outerHalo = exp2(-sq(max(0.0, absV - 0.90) * mix(1.7, 3.8, sharpness)));
    o.crestField = exp2(-sq((absV - 0.94) * 3.0)) * (1. - smoothstep(0.65, 1.9, absV));

    // Anti-aliased physical silk boundary.
    float aa = max(pxFoot / w * 1.35, mix(0.12, 0.012, sharpness));
    float bodyMask = (1. - smoothstep(1.0 - aa * 1.9, 1.0 + aa, absV));
    if (bodyMask <= 0.0005 && outerHalo <= 0.002) {
        return o;
    }

    // 3D cylindrical foreshortening across sheet width:
    // phi wraps [-pi/2, +pi/2], compressing warp threads around curved edges.
    float vc = clamp(v, -0.9995, 0.9995);
    float phi = asin(vc);
    float nz = sqrt(max(0.002, 1.0 - vc * vc));

    // Smooth fluid fabric undulation along the warp direction.
    float ripple = 0.13 * sin(uLocal * 3.4 + phi * 1.5 - tFlow * 0.72)
                 + 0.05 * cos(uLocal * 6.4 - phi * 2.2 + tFlow * 0.44);
    float sCoord = phi + ripple;

    // Sculpted 3D satin pleats: luminous curved ridges beside deep velvet creases.
    float pleatArg = sCoord * pleatFreq + uLocal * 2.30 + roll * 1.25 - tFlow * 0.38;
    float pleatSin = sin(pleatArg);
    float pleatCos = cos(pleatArg);
    float pleatCrest = pow(sat(0.5 + 0.5 * pleatCos), mix(2.6, 5.6, sharpness));
    float pleatTrough = smoothstep(-0.78, 0.85, pleatCos);

    // 3D surface normal N in screen-aligned space.
    vec2 perp2 = vec2(-slope, 1.0) * invCos;
    float surfSlope = vc + 0.46 * pleatSin * sharpness;
    vec3 N = normalize(vec3(perp2 * surfSlope, max(0.055, nz)));
    vec3 V = vec3(0.0, 0.0, 1.0);

    // Dual studio & environmental lighting:
    // L_art radiates warm album illumination onto nearby curved silk folds;
    // L_top sculpts upper crests with cool celestial key light.
    vec3 L_art = normalize(vec3(artDirQ, 0.42));
    vec3 L_top = normalize(vec3(-0.22, -0.84, 0.50));
    vec3 H_art = normalize(L_art + V);
    vec3 H_top = normalize(L_top + V);

    float diffArt = sat(dot(N, L_art) * 0.74 + 0.26);
    float diffTop = sat(dot(N, L_top) * 0.70 + 0.30);
    float specArt = pow(sat(dot(N, H_art)), mix(6.5, 15.0, sharpness));
    float specTop = pow(sat(dot(N, H_top)), mix(5.5, 13.0, sharpness));

    // Grazing Fresnel & sculpted rolled bevel along the silk edges (pixel-footprint floored).
    float edgeDist = 1.0 - absV;
    float pxV = pxFoot / w;
    float fresnel = pow(1.0 - nz, 3.2);
    float rimBevelW = max(mix(0.15, 0.042, sharpness), pxV * 2.2);
    float rimHotW = max(mix(0.055, 0.015, sharpness), pxV * 1.25);
    float rimBevel = exp2(-sq(edgeDist / rimBevelW));
    float rimHot = exp2(-sq(edgeDist / rimHotW)) * sat(mix(0.055, 0.015, sharpness) / rimHotW * 0.65 + 0.35);

    // Pinch energy conservation at narrow 3D twists.
    float pinchBoost = clamp(0.145 / w, 0.80, 2.55);

    // Multi-octave longitudinal flowing silk warp threads (band-limited for downsampling).
    float radPerPx = pxFoot / max(w * max(nz, 0.13), 0.0035);
    float f1 = fiberFreq * 0.36;
    float f2 = fiberFreq;
    float f3 = fiberFreq * 2.30;

    float bw1 = exp2(-sq(f1 * radPerPx * 0.44));
    float bw2 = exp2(-sq(f2 * radPerPx * 0.50));
    float bw3 = exp2(-sq(f3 * radPerPx * 0.58));

    float sw1 = 0.38 * sin(uLocal * 2.1 - tFlow * 0.80 + sCoord * 1.45);
    float sw2 = 0.25 * cos(uLocal * 4.8 + tFlow * 0.54 - sCoord * 2.85);

    float rib1 = 0.5 + 0.5 * cos(sCoord * f1 + sw1);
    float rib2 = 0.5 + 0.5 * cos(sCoord * f2 + sw2 + 0.25 * sin(uLocal * 3.0 - tFlow));
    float rib3 = 0.5 + 0.5 * cos(sCoord * f3 - sw1 * 1.35 + uLocal * 1.10);

    // Lush woven satin texture: glossy fibers catching light along curved folds.
    float weaveBroad = 0.42 + 0.58 * pow(rib1, 1.55) * bw1;
    float weaveFine = 0.54 + 0.46 * (0.60 * pow(rib2, 2.5) * bw2 + 0.40 * pow(rib3, 3.4) * bw3) * sharpness;
    float glossThreads = (0.58 * pow(rib2, 4.4) * bw2 + 0.42 * pow(rib3, 5.4) * bw3) * sharpness;

    // Rich saturated chromatic iridescence across the 3D fold.
    float rollGrad = sat(0.5 + 0.56 * sin(phi * 1.15 + roll));
    float artFace = smoothstep(-0.30, 0.70, dot(N.xy, normalize(artDirQ + vec2(1e-4)))) * artProx;
    float warmMix = sat(rollGrad * 0.66 + warmBias + 0.54 * artFace);

    vec3 shadowDye = mix(pal.dusk * 0.55, pal.cool * 0.24, 0.40);
    vec3 midDye = mix(pal.cool, pal.bridge, smoothstep(0.18, 0.72, warmMix));
    midDye = mix(midDye, pal.warm, smoothstep(0.45, 0.88, warmMix));

    // High-contrast 3D velvet chiaroscuro: deep dark troughs next to luminous ridges.
    float lit = sat(0.06 + 0.46 * diffTop + 0.56 * diffArt * (0.28 + 0.72 * artProx));
    lit *= mix(0.18, 1.16, pleatTrough);
    vec3 satinBody = mix(shadowDye, midDye, sat(lit * weaveBroad * 1.22));

    // Contrasting edge rims: pearlescent cool crest vs molten warm under-lip.
    float edgeWarmth = smoothstep(-0.26, 0.30, v * cos(roll * 0.58) + 0.40 * sin(roll * 0.58));
    edgeWarmth = sat(edgeWarmth * 0.72 + warmBias * 0.60 + 0.54 * artFace);
    vec3 edgeDye = mix(pal.cool, pal.warm, edgeWarmth);
    vec3 rimCol = mix(pal.coolRim, pal.warmRim, edgeWarmth);

    // Optical light integration:
    // 1. Deeply shaded translucent satin body
    float rimCrisp = smoothstep(0.30, 0.78, sharpness);
    vec3 sheetLight = satinBody * (0.13 + 0.37 * lit) * weaveFine * pinchBoost;
    // 2. Sculpted directional satin specular sheen & glossy warp strands
    vec3 specTint = mix(midDye, edgeDye, 0.55);
    float specEnergy = (specTop * 0.48 + specArt * (0.34 + 1.05 * artProx) + pleatCrest * 0.44) * pinchBoost;
    sheetLight += specTint * specEnergy * (0.40 + 1.15 * glossThreads) * (0.50 + 0.50 * lightAmt);
    // 3. Saturated luminous rolled bevel (glows molten warm or electric cool)
    sheetLight += mix(edgeDye, rimCol, 0.46) * (fresnel * 0.62 + rimBevel * 0.76 * mix(0.28, 1.0, rimCrisp))
                * (0.48 + 0.75 * weaveFine) * pinchBoost;
    // 4. Incandescent caustic fold edge (compresses gracefully into tonemap shoulder)
    vec3 hotCore = mix(edgeDye * 1.40, pal.glint, 0.50 + 0.38 * rimHot);
    sheetLight += hotCore * rimHot * (0.65 + 0.90 * glossThreads) * pinchBoost * rimCrisp * 1.32;

    // Ultra-fine jewel-like woven micro-glitter tightly confined to specular folds & rims.
    if (dustAmt > 0.001 && sharpness > 0.60 && bodyMask > 0.01) {
        float glitterGate = smoothstep(0.32, 0.95, rimBevel * 1.05 + pleatCrest * 0.95 + specArt * 0.95);
        if (glitterGate > 0.02) {
            vec2 gUv = vec2(uLocal * 96.0 - tFlow * 0.38, sCoord * 52.0);
            vec2 gId = floor(gUv);
            vec2 gFr = fract(gUv) - 0.5;
            vec2 rnd = auHash22(gId + vec2(fiberFreq * 0.7, warmBias * 19.1));
            vec2 jitter = (rnd - 0.5) * 0.50;
            float dSp = length(gFr - jitter);
            float baseRad = 0.044;
            float sRad = min(max(baseRad, radPerPx * 3.6), 0.13);
            float spEnergy = pow(sat(baseRad / sRad), 1.65);
            float exists = step(0.84, auHash12(gId * 1.43 + 7.3));
            float slowBreathe = 0.25 + 0.75 * sq(sin(tSpark * 0.44 + rnd.x * auTau + uLocal * 1.3));
            float sp = exists * exp2(-sq(dSp / sRad)) * slowBreathe * spEnergy;
            vec3 spCol = mix(rimCol, pal.glint, 0.65 + 0.35 * rnd.y);
            sheetLight += spCol * sp * glitterGate * (0.35 + 0.90 * glossThreads) * dustAmt * sharpness * 1.35;
        }
    }

    // Soft atmospheric optical glow bleeding off the rolled silk edge.
    vec3 haloLight = mix(edgeDye, rimCol, 0.36) * outerHalo * (0.026 + 0.048 * pinchBoost) * (1.0 - bodyMask * 0.84);

    // Rich translucent optical depth: foreground sheets shadow & tint layers behind.
    float op = bodyMask * sat(opacityScale * (0.66 + 0.25 * (1.0 - nz) + 0.09 * weaveBroad));
    o.emission = (sheetLight * bodyMask + haloLight) * (0.40 + 0.60 * lightAmt);
    o.absorb = mix(vec3(1.0), mix(pal.dusk * 0.95 + vec3(0.007), midDye * 0.22, 0.32), op * 0.86);
    o.opacity = op;
    return o;
}

// Organic, billowing silk stardust spray (2x2 neighbor lookup -> zero cell clipping).
// Strictly gated by clusterField so dark background zones stay clean obsidian velvet.
vec3 auStardustSpray(
    vec2 q,
    float scale,
    float seed,
    vec2 drift,
    float tSpark,
    float pxFoot,
    float clusterField,
    vec3 colA,
    vec3 colB,
    vec3 glint
) {
    if (clusterField <= 0.03) {
        return vec3(0.0);
    }
    vec2 p = q * scale + drift;
    vec2 baseCell = floor(p);
    vec2 f0 = fract(p);

    vec3 acc = vec3(0.0);
    float minRad = pxFoot * scale * 0.66;
    float thresh = mix(0.994, 0.32, sat(clusterField));

    for (int iy = 0; iy <= 1; iy++) {
        for (int ix = 0; ix <= 1; ix++) {
            vec2 offset = vec2(float(ix), float(iy)) - step(f0, vec2(0.5));
            vec2 cell = baseCell + offset;
            float exist = auHash12(cell * 1.73 + seed * 3.17);
            if (exist < thresh) {
                continue;
            }
            vec2 rnd = auHash22(cell + seed);
            vec2 pos = offset + 0.14 + 0.72 * rnd;
            float d = length(f0 - pos);
            if (d > 0.42) {
                continue;
            }
            float sizeRnd = auHash12(cell + seed * 8.3);
            float sizeVar = mix(0.016, 0.056, pow(sizeRnd, 5.0));
            float refR = max(sizeVar, 0.00145 * scale);
            float r = min(max(sizeVar, minRad), 0.125);
            float core = exp2(-sq(d / r));
            float halo = exp2(-sq(d / min(r * 3.2, 0.24))) * (0.18 + 0.18 * step(0.86, sizeRnd));

            // Slow, serene breathing (zero flashing).
            float breath = 0.50 + 0.50 * sin(tSpark * (0.28 + 0.20 * rnd.x) + rnd.y * auTau);
            float strength = smoothstep(thresh, 1.0, exist) * pow(clusterField, 0.82) * breath;
            // Preserve crisp pinpoint luminance at native res while conserving energy when downsampled.
            float gain = pow(sat(refR / r), 1.65);

            vec3 c = mix(colA, colB, rnd.x);
            c = mix(c, glint, 0.42 + 0.56 * core);
            acc += c * (core * 1.65 + halo) * strength * gain;
        }
    }
    return acc;
}

vec3 auroraSky(vec2 p, vec3 bg) {
    vec2 res = max(size, vec2(1.0));
    vec2 uv = p / res;
    float aspect = res.x / res.y;

    // Resolve hero artwork rect (params[4]); default square at (0.5w, 0.34h), side 0.42h.
    vec4 art = params[4];
    if (art.z <= 1.0 || art.w <= 1.0) {
        float side = 0.42 * res.y;
        art = vec4(0.5 * res.x - 0.5 * side, 0.34 * res.y - 0.5 * side, side, side);
    }
    vec2 artCenter = (art.xy + 0.5 * art.zw) / res;
    vec2 artHalf = (0.5 * art.zw) / res;

    // Unpack aurora controls with safe fallback when params[129].a is unset.
    bool hasPalette = params[129].a > 0.5;
    float pHeight = hasPalette ? clamp(params[128].x, 0.0, 2.0) : 1.0;
    float pTwist  = hasPalette ? clamp(params[128].y, 0.0, 2.0) : 1.0;
    float pLight  = hasPalette ? clamp(params[128].z, 0.0, 2.0) : 1.0;
    float pDust   = hasPalette ? clamp(params[128].w, 0.0, 2.0) : 1.0;

    float pDrive   = hasPalette ? clamp(params[133].x, -0.5, 0.5) : 0.0;
    float pAudio   = hasPalette ? clamp(params[133].y, 0.0, 1.0) : 0.30;
    float rawPhase = hasPalette ? params[133].z : clockTime;
    float pDepth   = hasPalette ? clamp(params[133].w, 0.0, 2.0) : 1.0;

    auPalette pal;
    if (hasPalette) {
        pal.dusk  = max(params[129].rgb, vec3(0.0));
        pal.warm  = max(params[130].rgb, vec3(0.0));
        pal.cool  = max(params[131].rgb, vec3(0.0));
        pal.glint = max(params[132].rgb, vec3(0.0));
    } else {
        pal.dusk  = vec3(0.022, 0.012, 0.048);
        pal.warm  = vec3(0.98, 0.36, 0.18);
        pal.cool  = vec3(0.42, 0.16, 0.92);
        pal.glint = vec3(1.00, 0.88, 0.76);
    }
    pal.bridge  = mix(pal.cool, pal.warm, 0.44);
    pal.coolRim = mix(pal.cool, pal.glint, 0.54);
    pal.warmRim = mix(pal.warm, pal.glint, 0.48);

    // Loop-free slow oscillators (safe for 24h+ continuous playback).
    float tWave  = auPhase(rawPhase, 0.145, 0.0);
    float tCross = auPhase(rawPhase, 0.102, 1.4);
    float tFlow  = auPhase(rawPhase, 0.22, 0.6);
    float tRoll  = auPhase(rawPhase, 0.082, 2.0);
    float tCloud = auPhase(rawPhase, 0.042, 0.3);
    float tSpark = auPhase(rawPhase, 0.26, 1.9);

    // Smooth continuous audio breathing & viscous shear (zero flashing).
    float breathe  = 1.0 + 0.11 * pAudio;
    float hAmp     = (0.20 + 0.80 * pHeight) * breathe;
    float twistAmt = 0.25 + 0.95 * pTwist;
    float driveX   = pDrive * 0.32;
    float driveY   = pDrive * 0.05;

    // Responsive coordinate space anchored around the hero artwork stage.
    float isLandscape = smoothstep(0.65, 1.40, aspect);
    float spanX  = mix(0.72, 1.00, isLandscape);
    float midY   = clamp(artCenter.y + mix(0.06, 0.10, isLandscape), 0.26, 0.49);
    float scaleY = mix(0.42, 0.50, isLandscape);
    vec2 q = vec2((2.0 * uv.x - 1.0) * spanX, (uv.y - midY) / scaleY);

    vec2 artQ = vec2((2.0 * artCenter.x - 1.0) * spanX, (artCenter.y - midY) / scaleY);
    vec2 artDirQ = artQ - q;

    // Downsample-aware pixel footprint in q coordinates.
    vec2 dsRatio = max(params[69].xy, vec2(1.0));
    float pxFoot = max(dsRatio.x / (res.x * 0.5 / spanX), dsRatio.y / (res.y * scaleY));

    // Smooth radial environmental proximity to hero artwork (no hard box edges).
    vec2 artDelta = (uv - artCenter) / max(artHalf, vec2(0.08));
    float artRad = length(artDelta * vec2(0.92, 0.96));
    float artRing = max(0.0, artRad - 0.82);
    float artProx = exp2(-sq(artRing * 1.05));
    float artWarmNear = exp2(-sq(artRing * 1.88));

    // --- Layer 0: Deep Obsidian-Dusk Space & Sculpted Painterly Nebula Plumes ---
    vec3 deepVoid = pal.dusk * 0.085 + bg * 0.025;
    vec3 col = deepVoid;

    // Domain-warped volumetric plumes rising behind upper-left (cool) and upper-right (warm bronze),
    // leaving the center above the artwork dark velvet for maximum contrast behind the orbit.
    vec2 cloudP = q * vec2(1.18, 1.25) + vec2(0.14 * sin(tCloud), 0.08 * cos(tCloud * 0.85));
    float n1 = auFbm(cloudP * 1.55 + vec2(1.9, -0.7));
    float n2 = auFbm(cloudP * 2.55 + vec2(-2.1, 1.3) + 0.72 * vec2(n1, -n1));
    float billow = smoothstep(0.28, 0.88, n1 * 0.42 + n2 * 0.58);
    float billowRidge = pow(sat(1.0 - abs(n2 * 2.0 - 1.0)), 2.4);

    float depthAmt = 0.25 + 0.75 * pDepth;
    float leftCloud = exp2(-sq((q.x + 0.50) * 2.05)) * exp2(-sq((q.y + 0.54) * 1.80));
    float rightCloud = exp2(-sq((q.x - 0.64) * 1.90)) * exp2(-sq((q.y + 0.48) * 1.70));
    float lowFlank = exp2(-sq((abs(q.x) - 0.54) * 2.2)) * exp2(-sq((q.y - 0.36) * 2.0));

    col += pal.cool * leftCloud * (0.012 + 0.068 * billow + 0.038 * billowRidge) * depthAmt * (0.55 + 0.45 * pLight);
    col += mix(pal.warm, pal.dusk, 0.34) * rightCloud * (0.010 + 0.060 * billow + 0.032 * billowRidge) * depthAmt * (0.55 + 0.45 * pLight);
    col += pal.cool * lowFlank * (0.006 + 0.018 * n1) * depthAmt;

    // Smooth radial environmental radiance behind the centered artwork.
    vec3 envAura = mix(pal.cool, pal.warm, sat(0.48 + 0.30 * (uv.x - artCenter.x)));
    col += envAura * exp2(-sq(artRad * 0.78)) * 0.030 * pLight * breathe;
    col += pal.warm * exp2(-sq(artRing * 1.55)) * 0.056 * pLight * breathe;

    // Smooth 3D breaking-wave crest lean: curls upper crests gently forward in x
    // for authentic overhanging rolled-silk sculpture.
    float leanL = 0.18 * exp2(-sq((q.x + 0.60) * 2.25)) * sat(-q.y + 0.18) * (0.5 + 0.5 * pTwist);
    float leanR = -0.15 * exp2(-sq((q.x - 0.52) * 2.25)) * sat(q.y + 0.25) * (0.5 + 0.5 * pTwist);
    float x = q.x + driveX * 0.65 + leanL + leanR;
    float crestField = 0.0;

    // --- Layer 1: Deep Background Atmospheric Silk Veil (depth parallax) ---
    if (pDepth > 0.02) {
        float xb = q.x * 0.94 + driveX * 0.22 + leanL * 0.5;
        float bgLeft = exp2(-sq((xb + 0.56) * 2.15));
        float yBg = 0.02
                  - 0.34 * hAmp * bgLeft
                  + 0.28 * hAmp * smoothstep(0.18, 0.96, xb)
                  + 0.055 * hAmp * sin(xb * 2.1 + tCross * 0.72 + 0.4)
                  + driveY * 0.3;
        float sBg = 0.34 * hAmp * 2.0 * 2.15 * 2.15 * (xb + 0.56) * bgLeft * 0.6931
                  + 0.28 * hAmp * 1.3 * smoothstep(0.12, 0.55, xb) * (1.0 - smoothstep(0.55, 1.0, xb))
                  + 0.055 * 2.1 * hAmp * cos(xb * 2.1 + tCross * 0.72 + 0.4);
        float wBg = (0.19 + 0.10 * bgLeft) * (0.58 + 0.42 * hAmp);
        float rBg = -0.78 + 0.68 * twistAmt * sin(xb * 1.4 + tRoll * 0.6);
        auSheetOut s1 = auSilkSheet(
            q, yBg, sBg, wBg, rBg,
            22.0, 2.6, 0.36, -0.32, 0.56 * min(1.0, pDepth),
            0.0, tFlow * 0.55, tSpark, pxFoot, artDirQ, artProx * 0.6, pLight, pal
        );
        col = col * s1.absorb + s1.emission * (0.34 + 0.46 * pDepth);
        crestField = max(crestField, s1.crestField * 0.42);
    }

    // --- Layer 2: Soft Lower Under-Fold Shadow Veil (nested under main ribbons) ---
    {
        float xl = q.x + driveX * 0.42;
        float flankMask = smoothstep(0.20, 0.58, abs(q.x));
        float leftUnder = exp2(-sq((xl + 0.58) * 2.1));
        float rightUnder = exp2(-sq((xl - 0.62) * 1.9));
        float yLow = 0.24
                   - 0.12 * hAmp * leftUnder
                   + 0.16 * hAmp * rightUnder
                   + 0.06 * hAmp * sin(xl * 2.3 - tCross * 0.75 + 0.9);
        float sLow = 0.12 * hAmp * 2.0 * 2.1 * 2.1 * (xl + 0.58) * leftUnder * 0.6931
                   - 0.16 * hAmp * 2.0 * 1.9 * 1.9 * (xl - 0.62) * rightUnder * 0.6931
                   + 0.06 * 2.3 * hAmp * cos(xl * 2.3 - tCross * 0.75 + 0.9);
        float wLow = (0.20 + 0.06 * leftUnder + 0.07 * rightUnder) * (0.56 + 0.44 * hAmp);
        float rLow = -0.72 + 0.68 * twistAmt * cos(xl * 1.6 - tRoll);
        auSheetOut s2 = auSilkSheet(
            q, yLow, sLow, wLow, rLow,
            26.0, 2.6, 0.28, -0.42, 0.58 * flankMask,
            0.0, tFlow * 0.70, tSpark, pxFoot, artDirQ, artProx * 0.35, pLight, pal
        );
        col = col * mix(vec3(1.0), s2.absorb, flankMask) + s2.emission * flankMask * 0.44;
    }

    // --- Layer 3: Sculpted Left Grand Crest & Right Deep Plunge (Pure Smooth Arch) ---
    // Single commanding arch peaking cleanly below the top margin, diving behind
    // the cover, and sweeping down-right in deep violet silk.
    {
        float leftCrest = exp2(-sq((x + 0.62) * 2.55));
        float rightPlunge = smoothstep(0.22, 0.94, x);
        float yBack = 0.07
                    - 0.44 * hAmp * leftCrest
                    + 0.48 * hAmp * rightPlunge
                    + 0.055 * hAmp * sin(x * 2.6 - tWave * 0.85 + 0.35)
                    + driveY;
        float sBack = 0.44 * hAmp * 2.0 * 2.55 * 2.55 * (x + 0.62) * leftCrest * 0.6931
                    + 0.48 * hAmp * 1.45 * smoothstep(0.16, 0.58, x) * (1.0 - smoothstep(0.60, 1.02, x))
                    + 0.055 * 2.6 * hAmp * cos(x * 2.6 - tWave * 0.85 + 0.35);
        float wBack = (0.165 + 0.135 * leftCrest + 0.07 * rightPlunge) * (0.56 + 0.44 * hAmp);
        float rBack = -1.08 + 1.32 * twistAmt * (x * 0.92 + 0.24 * sin(x * 2.2 - tRoll));
        auSheetOut s3 = auSilkSheet(
            q, yBack, sBack, wBack, rBack,
            38.0, 3.2, 0.84, -0.34 + 0.26 * smoothstep(0.08, 0.68, x), 0.90,
            pDust * 0.55, tFlow * 0.90, tSpark, pxFoot, artDirQ, artProx, pLight, pal
        );
        col = col * s3.absorb + s3.emission * 0.98;
        crestField = max(crestField, s3.crestField * 0.92);
    }

    // --- Layer 4: Braided Molten-Warm Counter-Ribbon ---
    // Sweeps up from lower-left through the left crest in molten sunset-amber/peach,
    // dives behind artwork, surges into the glowing right-hand S-crest, and fans out.
    {
        float x2 = q.x + driveX * 0.82 - leanR * 0.55;
        float leftRise  = exp2(-sq((x2 + 0.36) * 2.55));
        float rightArch = exp2(-sq((x2 - 0.46) * 2.65));
        float rightDip  = smoothstep(0.56, 1.06, x2);
        float yCross = 0.14
                     - 0.25 * hAmp * leftRise
                     - 0.25 * hAmp * rightArch
                     + 0.24 * hAmp * rightDip
                     + 0.075 * hAmp * sin(x2 * 2.75 + tCross * 0.90 - 0.85)
                     - driveY * 0.6;
        float sCross = 0.25 * hAmp * 2.0 * 2.55 * 2.55 * (x2 + 0.36) * leftRise * 0.6931
                     + 0.25 * hAmp * 2.0 * 2.65 * 2.65 * (x2 - 0.46) * rightArch * 0.6931
                     + 0.24 * hAmp * 1.55 * smoothstep(0.50, 0.80, x2) * (1.0 - smoothstep(0.82, 1.12, x2))
                     + 0.075 * 2.75 * hAmp * cos(x2 * 2.75 + tCross * 0.90 - 0.85);
        float twistEnv = 0.30 + 0.70 * sq(cos((x2 * 1.55 - 0.42) * twistAmt + tRoll * 0.72));
        float wCross = (0.058 + 0.128 * twistEnv) * (0.55 + 0.45 * hAmp);
        float rCross = 1.02 + 1.62 * twistAmt * (x2 * 1.12 - 0.22 * cos(x2 * 2.1 + tRoll));
        auSheetOut s4 = auSilkSheet(
            q, yCross, sCross, wCross, rCross,
            44.0, 3.6, 0.92, 0.48 + 0.24 * rightArch, 0.88,
            pDust * 0.85, tFlow * 1.06, tSpark + 1.3, pxFoot, artDirQ, artWarmNear * 1.38 + artProx * 0.6, pLight, pal
        );
        col = col * s4.absorb + s4.emission * 1.08;
        crestField = max(crestField, s4.crestField);
    }

    // --- Layer 5: Primary Hero Sculpted Silk Wave (Signature Left Roll & Right 180° Twist) ---
    {
        float leftBillow = exp2(-sq((x + 0.64) * 2.45));
        float midValley  = exp2(-sq((x - 0.02) * 2.25));
        float rightBump  = exp2(-sq((x - 0.36) * 2.95));
        float rightDrop  = smoothstep(0.36, 0.98, x);

        float yHero = 0.11
                    - 0.39 * hAmp * leftBillow
                    + 0.08 * hAmp * midValley
                    - 0.15 * hAmp * rightBump
                    + 0.37 * hAmp * rightDrop
                    + 0.055 * hAmp * sin(x * 2.95 - tWave + 0.15)
                    + driveY;

        float sHero = 0.39 * hAmp * 2.0 * 2.45 * 2.45 * (x + 0.64) * leftBillow * 0.6931
                    - 0.08 * hAmp * 2.0 * 2.25 * 2.25 * (x - 0.02) * midValley * 0.6931
                    + 0.15 * hAmp * 2.0 * 2.95 * 2.95 * (x - 0.36) * rightBump * 0.6931
                    + 0.37 * hAmp * 1.55 * smoothstep(0.30, 0.66, x) * (1.0 - smoothstep(0.70, 1.06, x))
                    + 0.055 * 2.95 * hAmp * cos(x * 2.95 - tWave + 0.15);

        // Tight incandescent twist waist on the right (x ~ 0.44), broad rolling left crest.
        float waist = 1.0 - 0.74 * exp2(-sq((x - 0.44) * 4.6)) * sat(0.35 + 0.65 * pTwist);
        float wHero = (0.11 + 0.165 * leftBillow + 0.09 * rightDrop + 0.02 * sin(x * 2.8 - tRoll))
                    * waist * (0.54 + 0.46 * hAmp);
        float rHero = -0.65 + 2.08 * twistAmt * (x * 1.16 + 0.22 * sin(x * 2.4 - tWave * 0.65));

        auSheetOut s5 = auSilkSheet(
            q, yHero, sHero, wHero, rHero,
            50.0, 4.0, 0.98, -0.14 + 0.50 * smoothstep(0.14, 0.56, x), 0.92,
            pDust, tFlow * 1.18, tSpark + 2.6, pxFoot, artDirQ, artWarmNear * 1.15 + artProx * 0.65, pLight, pal
        );
        col = col * s5.absorb + s5.emission * 1.16;
        crestField = max(crestField, s5.crestField * 1.15);
    }

    // --- Layer 6: Foreground Crisp Sculpted Ribbon (Molten Lip & Right Plunging Fan) ---
    {
        float x3 = q.x + driveX * 1.02 + leanL * 0.62;
        float leftLip = exp2(-sq((x3 + 0.66) * 2.85));
        float rightCurl = exp2(-sq((x3 - 0.56) * 2.90));
        float yAcc = 0.17
                   - 0.17 * hAmp * leftLip
                   - 0.19 * hAmp * rightCurl
                   + 0.30 * hAmp * smoothstep(0.56, 1.02, x3)
                   + 0.068 * hAmp * sin(x3 * 3.25 + tWave * 0.80 - 1.45)
                   - driveY * 0.45;
        float sAcc = 0.17 * hAmp * 2.0 * 2.85 * 2.85 * (x3 + 0.66) * leftLip * 0.6931
                   + 0.19 * hAmp * 2.0 * 2.90 * 2.90 * (x3 - 0.56) * rightCurl * 0.6931
                   + 0.30 * hAmp * 1.65 * smoothstep(0.50, 0.78, x3) * (1.0 - smoothstep(0.80, 1.08, x3))
                   + 0.068 * 3.25 * hAmp * cos(x3 * 3.25 + tWave * 0.80 - 1.45);
        float wAcc = (0.040 + 0.056 * sq(cos(x3 * 1.88 * twistAmt + tRoll * 0.88 + 0.3)))
                   * (0.55 + 0.45 * hAmp);
        float rAcc = 1.18 + 1.92 * twistAmt * (x3 * 1.24 + 0.18 * sin(x3 * 2.8 + tRoll));
        auSheetOut s6 = auSilkSheet(
            q, yAcc, sAcc, wAcc, rAcc,
            56.0, 2.8, 1.00, 0.40, 0.78,
            pDust * 1.05, tFlow * 1.32, tSpark + 4.1, pxFoot, artDirQ, artWarmNear * 1.40 + artProx * 0.5, pLight, pal
        );
        col = col * s6.absorb + s6.emission * 0.98;
        crestField = max(crestField, s6.crestField * 1.25);
    }

    // --- Layer 7: Swirling Billowing Stardust Plumes (Strictly Localized!) ---
    if (pDust > 0.001) {
        vec2 swP = q * 3.0 + vec2(-tCloud * 1.1, tCloud * 0.55);
        float sw1 = auFbm(swP);
        float sw2 = auFbm(swP * 1.7 + vec2(sw1 * 1.1, -sw1 * 0.8));
        float wispGate = smoothstep(0.24, 0.80, sw2);

        // Two signature cosmic stardust sprays matching reference:
        // 1. Diagonal lilac-violet & pearl spray erupting off upper-left crest.
        vec2 dl = q - vec2(-0.44, -0.50);
        vec2 dlRot = vec2(dl.x * 0.82 + dl.y * 0.57, -dl.x * 0.57 + dl.y * 0.82);
        float sprayLeft = exp2(-sq(dlRot.x * 3.1) - sq(dlRot.y * 5.0));
        // 2. Warm peach-gold spray fanning off right-hand twist.
        vec2 dr = q - vec2(0.50, -0.04);
        vec2 drRot = vec2(dr.x * 0.86 - dr.y * 0.51, dr.x * 0.51 + dr.y * 0.86);
        float sprayRight = exp2(-sq(drRot.x * 2.8) - sq(drRot.y * 4.6));

        float ribbonWake = smoothstep(0.38, 0.96, crestField) * (0.35 + 0.65 * wispGate);
        float dustMask = sat((sprayLeft * 1.50 + sprayRight * 1.42) * (0.36 + 1.05 * wispGate) + ribbonWake * 0.58);

        // Soft glowing nebula mist cradling the two dense stardust plumes.
        col += pal.cool * sprayLeft * wispGate * 0.062 * pDust * (0.45 + 0.55 * pLight);
        col += pal.warm * sprayRight * wispGate * 0.040 * pDust * (0.45 + 0.55 * pLight);

        // Keep top/bottom margins and title/transport pocket serene.
        float safeZone = (1. - smoothstep(0.56, 0.80, uv.y)) * smoothstep(0.015, 0.10, uv.y);
        float titleCalm = 1.0 - 0.92 * smoothstep(artCenter.y + artHalf.y - 0.03, artCenter.y + artHalf.y + 0.09, uv.y)
                                     * exp2(-sq((uv.x - artCenter.x) * 2.8));
        dustMask *= safeZone * titleCalm;

        float warmSide = smoothstep(-0.18, 0.34, q.x);
        vec3 dustColA = mix(pal.coolRim, pal.warmRim, warmSide * 0.90);
        vec3 dustColB = mix(pal.cool, pal.warm, sat(0.18 + 0.76 * warmSide));

        float dSlow = auPhase(rawPhase, 0.030, 0.0);
        vec3 sparks = vec3(0.0);
        sparks += auStardustSpray(q, 32.0, 11.3, vec2(-dSlow * 0.8, -dSlow * 0.32), tSpark, pxFoot, dustMask, dustColA, dustColB, pal.glint);
        sparks += auStardustSpray(q, 58.0, 29.7, vec2(-dSlow * 1.3, -dSlow * 0.52), tSpark * 1.12 + 1.5, pxFoot, dustMask * 1.15, dustColB, pal.glint, pal.glint);
        sparks += auStardustSpray(q, 94.0, 53.1, vec2(-dSlow * 1.7, -dSlow * 0.72), tSpark * 0.86 + 3.2, pxFoot, dustMask * 1.25, dustColA, pal.glint, pal.glint) * (0.4 + 0.6 * pDepth);

        col += sparks * pDust * (0.35 + 0.65 * pLight) * 1.12;
    }

    // --- Layer 8: Radial Environmental Light Bleed & Velvet Readability Pocket ---
    // Smooth radial warm bloom behind the centered cover (zero square artifacts).
    float radialArtHalo = exp2(-sq(artRing * 2.15)) * smoothstep(0.0, 0.35, artRad);
    col += mix(pal.warm, pal.glint, 0.34) * radialArtHalo * 0.088 * pLight * breathe;

    // Deep velvet contrast pocket directly below cover for readable title & artist,
    // plus calm central transport (y > 0.61) and footer (y > 0.78).
    float artBottom = artCenter.y + artHalf.y;
    float titleY = smoothstep(artBottom - 0.025, artBottom + 0.030, uv.y)
                 * (1.0 - smoothstep(artBottom + 0.16, artBottom + 0.32, uv.y));
    float titleX = exp2(-sq((uv.x - artCenter.x) / max(artHalf.x * 1.48, 0.17)));
    float titlePocket = titleY * titleX;

    float transportCalm = smoothstep(0.58, 0.74, uv.y) * exp2(-sq((uv.x - 0.5) * 1.65));
    float footerFade = smoothstep(0.76, 0.98, uv.y);

    float darken = 1.0 - 0.78 * titlePocket;
    darken *= 1.0 - 0.52 * transportCalm;
    darken *= 1.0 - 0.78 * footerFade;

    // Rich deep obsidian corner framing.
    float cornerDist = length((uv - vec2(0.5, 0.42)) * vec2(1.06, 1.32));
    darken *= 1.0 - 0.50 * smoothstep(0.46, 1.08, cornerDist);

    col = mix(pal.dusk * 0.072, col, sat(darken));
    return max(col, vec3(0.0));
}

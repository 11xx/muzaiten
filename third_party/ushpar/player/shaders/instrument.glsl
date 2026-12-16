// Procedural tactile play-button materials evaluated in native pixel space.
// Included in glass.frag after environment.glsl; depends only on bindings.glsl
// and environment.glsl (including objects.glsl). No groove/orbit dependencies.
// Entry point: instrumentFace(p, bg, box, material, hover, held, press, pointer).

const float instTau = 6.28318531;

struct instRig {
    vec3 lKey, lWarm, lCool, cKey, cWarm, cCool, art;
    float gain, rough, depth, relief, bleed, px;
};

float instHash(float n) { return fract(sin(n * 127.1 + 311.7) * 43758.5453); }
float instNoise1(float x) {
    float i = floor(x), f = fract(x);
    return mix(instHash(i), instHash(i + 1.), f * f * (3. - 2. * f));
}
// Energy-conserving anti-aliased specular hairline with Gaussian falloff.
float instEdge(float off, float w, float px) {
    float s = max(w, px * 1.15);
    return bell(off / s) * (w / s);
}
// Analytical Ward-Duer anisotropic specular lobe (energy-bounded).
float instWard(vec3 N, vec3 T, vec3 B, vec3 L, vec3 V, float ax, float ay) {
    float nl = max(dot(N, L), 0.);
    if (nl <= 1e-4) return 0.;
    float nv = max(dot(N, V), .06);
    vec3 H = normalize(L + V);
    float nh = max(dot(N, H), .06), ht = dot(H, T) / ax, hb = dot(H, B) / ay;
    return min(14., exp(max(-24., -(ht * ht + hb * hb) / (nh * nh))) / (12.56637 * ax * ay * sqrt(nl * nv))) * nl;
}
// Coherent three-point studio environment with dark-room contrast.
vec3 instEnv(vec3 R, instRig rig) {
    float k = bell((dot(R, rig.lKey) - .90) * 4.8), w = bell((dot(R, rig.lWarm) - .84) * 3.9);
    float c = bell((dot(R, rig.lCool) - .87) * 4.3), up = smoothstep(.08, .94, R.z), hz = bell(R.z * 2.8);
    return vec3(.052, .055, .062) * up + vec3(.018, .020, .024) * hz +
           rig.cKey * (.36 * k + .078 * up) + rig.cWarm * (.25 * w + .030 * hz) +
           rig.cCool * (.22 * c + .038 * up) + rig.art * rig.bleed * (.025 + .045 * hz);
}
instRig instMakeRig(float px) {
    bool opt = params[137].z > 0.;
    vec3 kRgb = opt ? max(params[122].rgb, vec3(0.)) : copper;
    vec3 fRgb = opt ? max(params[123].rgb, vec3(0.)) : ice;
    float yaw = opt ? params[124].x : 0.;
    float elev = (opt && params[124].y > .001) ? clamp(params[124].y, .18, 1.45) : .74;
    float ce = cos(elev), se = sin(elev), lamp = opt ? clamp(params[121].z, 0., 2.) : 1.;
    float azK = yaw - 2.28, azW = yaw + 1.08, azC = yaw - .58;
    instRig rig;
    rig.lKey = normalize(vec3(cos(azK) * ce, sin(azK) * ce, se));
    rig.lWarm = normalize(vec3(cos(azW) * cos(elev * .62), sin(azW) * cos(elev * .62), sin(elev * .62)));
    rig.lCool = normalize(vec3(cos(azC) * cos(elev * .74), sin(azC) * cos(elev * .74), sin(elev * .74)));
    rig.gain = opt ? clamp(params[122].w, .15, 2.5) : 1.;
    rig.bleed = opt ? clamp(params[123].w, 0., 2.) : 1.;
    rig.rough = (opt && params[124].z > .001) ? clamp(params[124].z, .20, 2.5) : 1.;
    rig.depth = (opt && params[124].w > .001) ? clamp(params[124].w, .25, 2.5) : 1.;
    rig.relief = opt ? clamp(params[121].x, 0., 2.) : 1.;
    rig.cKey = mix(pearl, kRgb, .28);
    rig.cWarm = kRgb * (.58 + .42 * lamp);
    rig.cCool = fRgb * (.62 + .38 * lamp);
    rig.art = opt ? mix(params[129].rgb, .5 * (params[130].rgb + params[131].rgb), .55) : .5 * (copper + ice);
    rig.px = px;
    return rig;
}
// Directional studio cast shadow + tight contact AO (tightens smoothly on press).
vec3 instShadow(vec2 rawQ, vec3 bg, float dep, instRig rig) {
    vec2 lxy = rig.lKey.xy / max(.42, rig.lKey.z);
    float dSh = length(rawQ + lxy * (.072 * rig.depth * (1. - .52 * dep))) - .99;
    float castSh = bell(max(dSh, 0.) / (.118 + .046 * rig.depth));
    float contactSh = bell(max(length(rawQ) - .986, 0.) / (.038 * (1. - .24 * dep)));
    return bg * (1. - .46 * castSh - .38 * contactSh);
}

// Material 1: Brushed titanium with recessed dark anodized cut groove & diamond-cut bevel.
vec3 instTitanium(vec2 q, vec2 rawQ, vec3 bg, vec3 V, float hov, float dep, instRig rig) {
    float px = rig.px, r = length(q), bodyMask = 1. - smoothstep(-px, px, r - 1.);
    vec3 outCol = instShadow(rawQ, bg, dep, rig);
    if (bodyMask <= 0.) return outCol;

    vec2 rad = q / max(1e-5, r), tanDir = vec2(-rad.y, rad.x);
    float ang = atan(q.y, q.x), inCap = 1. - smoothstep(.772, .786, r);
    float inGroove = smoothstep(.774, .788, r) * (1. - smoothstep(.866, .880, r));
    float inBevel = smoothstep(.868, .882, r) * (1. - smoothstep(.978, .990, r));
    float outerLip = smoothstep(.978, .992, r);
    float latheAA = (1. - smoothstep(.010, .042, px)), fluteAA = (1. - smoothstep(.010, .032, px));
    float centerFade = smoothstep(.02, .22, r);
    float lathe = (.58 * sin(r * 185.) + .42 * sin(r * 370. + 1.1)) * latheAA * rig.relief * centerFade;
    float grain = (instNoise1(ang * 36. + 7.3) - .5) * .32 * latheAA * rig.relief * centerFade;
    float flute = sin(ang * 128.), fluteSlope = cos(ang * 128.) * fluteAA * rig.relief;
    float tG = clamp((r - .827) / .042, -1., 1.);
    float capSlope = -.16 * r * smoothstep(.05, .68, r) + .46 * smoothstep(.72, .782, r) + .038 * lathe;
    float bevelSlope = .82 + sin((r - .88) * 140.) * .10 * fluteAA * rig.relief;
    float radSlope = (capSlope * inCap - tG * 1.25 * inGroove + bevelSlope * inBevel + 1.1 * outerLip) * rig.depth;
    vec3 N = normalize(vec3(rad * radSlope + tanDir * (inBevel * fluteSlope * .24 + inCap * grain * .028), 1.));
    vec3 T = normalize(vec3(tanDir, 0.) - N * dot(vec3(tanDir, 0.), N)), B = cross(N, T);

    // Grade-5 satin titanium reflectance (calm bright dish preserves black-glyph contrast).
    vec3 tiF0 = vec3(.78, .785, .79), anoF0 = vec3(.046, .050, .062), bevF0 = vec3(.85, .845, .835);
    vec3 F0 = mix(mix(mix(tiF0, anoF0, inGroove), bevF0, inBevel), vec3(.062, .068, .078), outerLip);
    float iso = 1. - centerFade;
    float ax = clamp(mix(mix(.15, .28, iso), .22, inGroove) * mix(1., .58, inBevel) * rig.rough, .04, .92);
    float ay = clamp(mix(mix(.44, .28, iso), .28, inGroove) * mix(1., .38, inBevel) * rig.rough, .04, .92);
    vec3 fres = F0 + (vec3(1.) - F0) * pow5(1. - sat(dot(N, V)));
    float sK = instWard(N, T, B, rig.lKey, V, ax, ay);
    float sW = instWard(N, T, B, rig.lWarm, V, ax * 1.15, ay * 1.15);
    float sC = instWard(N, T, B, rig.lCool, V, ax * 1.10, ay * 1.10);
    vec3 R = reflect(-V, N);
    vec3 env = .5 * instEnv(R, rig) + .25 * instEnv(normalize(R + B * ay * .40), rig) +
               .25 * instEnv(normalize(R - B * ay * .40), rig);

    float dK = sat(dot(N, rig.lKey) * .52 + .48), dW = sat(dot(N, rig.lWarm) * .45 + .55);
    vec3 col = tiF0 * inCap * (.33 + .22 * dK + .05 * dW) * mix(vec3(.98, .99, 1.), rig.cKey, .22) *
               (1. + .06 * hov - .08 * dep);
    col += clamp(bg, vec3(0.), vec3(.32)) * (.08 + .08 * rig.bleed) * (inCap * .45 + inBevel * .46);
    col += fres * (rig.cKey * sK * .68 + rig.cWarm * sW * .48 + rig.cCool * sC * .44 + env * (.84 - .28 * sat(ax)));
    col *= (1. - (.82 + .10 * dep) * inGroove * bell(tG * 1.9)) * (1. - inBevel * .13 * fluteAA * (.5 - .5 * flute));

    // Precision chamfer catchlights across diamond-cut bevel and anodized groove lip.
    float dirK = pow(sat(dot(rad, rig.lKey.xy) * .72 + .36), 1.4);
    float dirW = pow(sat(dot(rad, rig.lWarm.xy) * .75 + .30), 1.5);
    float dirC = pow(sat(dot(rad, rig.lCool.xy) * .75 + .25), 1.6);
    vec3 glint = rig.cKey * dirK * .82 + rig.cWarm * dirW * .48 + rig.cCool * dirC * .42;
    float cutOut = instEdge(r - .977, .012, px) * (1. + .28 * fluteAA * sat(flute));
    float cutIn = instEdge(r - .876, .013, px) * (1. + .22 * fluteAA * sat(-flute));
    col += glint * (cutOut * .92 + cutIn * .86 + instEdge(r - .780, .013, px) * (.55 + .45 * dirK) * .65) *
           (1. + .22 * hov);
    return mix(outCol, max(col * mix(1., rig.gain, .82) * (1. - .09 * dep), vec3(0.)), bodyMask);
}

// Material 2: Soft ivory porcelain enamel with vitreous glaze coat & brushed metal bezel.
vec3 instEnamel(vec2 q, vec2 rawQ, vec3 bg, vec3 V, float hov, float dep, instRig rig) {
    float px = rig.px, r = length(q), bodyMask = 1. - smoothstep(-px, px, r - 1.);
    vec3 outCol = instShadow(rawQ, bg, dep, rig);
    if (bodyMask <= 0.) return outCol;

    vec2 rad = q / max(1e-5, r), tanDir = vec2(-rad.y, rad.x);
    float ang = atan(q.y, q.x), u = sat(r / .934);
    float inBezel = smoothstep(.928, .942, r), seam = instEdge(r - .933, .012, px);
    float domeSlope = (.12 * u + 1.04 * pow(u, 4.1)) * rig.depth;
    float bezSlope = (.66 + .44 * smoothstep(.96, 1., r)) * rig.depth;
    float kiln = (instNoise1(ang * 14. + r * 5.) - .5) * .012 * rig.relief;
    vec3 N = normalize(vec3(rad * mix(domeSlope, bezSlope, inBezel) + tanDir * kiln, 1.));
    vec3 T = normalize(vec3(tanDir, 0.) - N * dot(vec3(tanDir, 0.), N)), B = cross(N, T);

    // Warm milk-ivory ceramic body with subsurface wrap & neutral daylight anchor.
    float wK = sat((dot(N, rig.lKey) + .55) / 1.55), wW = sat((dot(N, rig.lWarm) + .48) / 1.48);
    float wC = sat((dot(N, rig.lCool) + .45) / 1.45);
    vec3 studioKey = mix(vec3(.99, .97, .93), rig.cKey, .26);
    vec3 ivory = mix(vec3(.92, .895, .835), vec3(.77, .725, .645), smoothstep(.60, .96, u));
    vec3 ceramic = ivory * (studioKey * (.46 + .28 * wK) + rig.cWarm * (.03 + .05 * wW) +
                            rig.cCool * (.035 + .055 * wC) + vec3(.085, .082, .076)) +
                   mix(rig.art, clamp(bg, vec3(0.), vec3(.35)), .5) * (.032 * rig.bleed) * smoothstep(.45, .95, u);

    // Clear vitreous porcelain glaze (IOR 1.52): silky curved studio window reflection on shoulder.
    float nv = sat(dot(N, V)), F = .043 + .957 * pow5(1. - nv), gR = clamp(.105 * rig.rough, .044, .48);
    float gK = instWard(N, T, B, rig.lKey, V, gR * 1.65, gR * .84);
    float gW = instWard(N, T, B, rig.lWarm, V, gR * 1.5, gR * 1.15);
    float gC = instWard(N, T, B, rig.lCool, V, gR * 1.4, gR * 1.15);
    vec3 env = instEnv(reflect(-V, N), rig);
    float sh = smoothstep(.40, .88, u);
    vec3 enamel = ceramic * (1. - .30 * F) + (studioKey * gK * (.14 + .50 * sh) + rig.cWarm * gW * (.24 * sh) +
                  rig.cCool * gC * (.22 * sh) + env * (F * 1.90 + .012)) * (1. + .22 * hov);

    // Fine brushed platinum-champagne metal seating bezel cradling the porcelain meniscus.
    vec3 bF0 = vec3(.75, .73, .69);
    float bK = instWard(N, T, B, rig.lKey, V, clamp(.14 * rig.rough, .05, .85), clamp(.36 * rig.rough, .06, .9));
    vec3 bezel = bF0 * (.25 + .22 * wK) + (bF0 + (1. - bF0) * pow5(1. - nv)) * (rig.cKey * bK * .78 + env * .88) +
                 studioKey * instEdge(r - .988, .011, px) * sat(dot(rad, rig.lKey.xy) * .7 + .35) * .68;
    vec3 col = mix(enamel, bezel, inBezel) * (1. - (.58 + .16 * dep) * seam);
    return mix(outCol, max(col * (1. + .04 * hov - .08 * dep) * mix(1., rig.gain, .68), vec3(0.)), bodyMask);
}

// Crisp 4-point diamond star glint positioned along the crystal rim.
float instStar(vec2 q, vec2 dir, float rAnchor, float span, float px) {
    vec2 d = q - dir * rAnchor, tanD = vec2(-dir.y, dir.x);
    float dr = dot(d, dir), dt = dot(d, tanD), w = max(.0075, px * .95);
    return (bell(dr / w) * bell(dt / (span * 1.25)) + bell(dt / w) * bell(dr / span) * .85 +
            bell(length(d) / max(.016, px * 1.45)) * 1.9) * (.0075 / w);
}

// Material 3: Dark luminous crystal with amethyst-obsidian lensing & purple-gold rim sparkle.
vec3 instCrystal(vec2 q, vec2 rawQ, vec3 bg, vec3 V, vec2 tilt, float hov, float dep, instRig rig) {
    float px = rig.px, rRaw = length(rawQ);
    vec2 radRaw = rawQ / max(1e-5, rRaw);
    vec3 purp = mix(vec3(.48, .10, .98), mix(rig.cCool, params[131].rgb, .45), .20 * sat(rig.bleed));
    vec3 gold = mix(vec3(1., .54, .11), mix(rig.cKey, params[130].rgb, .45), .24 * sat(rig.bleed));
    vec3 dusk = params[137].z > 0. ? mix(vec3(.018, .007, .038), params[129].rgb * .40, .30) : vec3(.018, .007, .038);
    vec2 keyDir = normalize(rig.lKey.xy + tilt * .38 + vec2(.001, 0.));
    vec2 coolDir = normalize(rig.lCool.xy - tilt * .28 + vec2(-.001, 0.));
    vec2 warmDir = normalize(rig.lWarm.xy + tilt * .24 + vec2(0., .001));

    // Restrained dual-tone purple & gold outer luminous aura melting into the backdrop.
    float auraGold = smoothstep(-.30, .78, dot(radRaw, keyDir) * .82 + dot(radRaw, warmDir) * .38);
    float glow = (bell(max(rRaw - .99, 0.) / .15) * .16 + bell(max(rRaw - .995, 0.) / .036) * .25) *
                 (.84 + .32 * hov + .20 * dep) * rig.gain * (1. - smoothstep(.94, 1.44, rRaw));
    vec3 outCol = bg + mix(purp, gold, auraGold * .74) * glow, res = outCol;

    float r = length(q), bodyMask = 1. - smoothstep(-px, px, r - 1.);
    if (bodyMask > 0.) {
        vec2 rad = q / max(1e-5, r), tanDir = vec2(-rad.y, rad.x);
        float ang = atan(q.y, q.x), inBevel = smoothstep(.80, .88, r), facAA = (1. - smoothstep(.010, .036, px));
        float facIdx = floor(ang * 28. / instTau), facLoc = fract(ang * 28. / instTau) - .5;
        float facAng = (facIdx + .5) * instTau / 28.;
        vec2 facDir = vec2(cos(facAng), sin(facAng));
        float domeSlope = (.28 * r + .56 * pow(r, 3.6)) * rig.depth;
        float bevSlope = (1.30 + .55 * smoothstep(.88, .99, r)) * rig.depth;
        vec3 N = normalize(vec3(mix(rad * domeSlope, mix(rad, facDir, .54 * facAA) * bevSlope, inBevel), 1.));
        vec3 T = normalize(vec3(tanDir, 0.) - N * dot(vec3(tanDir, 0.), N)), B = cross(N, T);

        // Snell refraction (IOR 1.62 quartz/amethyst), Beer-Lambert absorption & outer-skirt lensing caustics.
        vec3 T_ray = refract(vec3(0., 0., -1.), N, 1. / 1.62);
        vec3 core = bg * exp(-max(.38, 1.84 - .92 * r * r) * vec3(3.3, 4.9, 2.25)) * .34 + dusk * (.82 + .18 * rig.gain);
        float skirt = smoothstep(.46, .86, r) * (1. - smoothstep(.93, 1.0, r));
        vec2 lDir = normalize(q + T_ray.xy * (.35 * rig.depth) + vec2(1e-4));
        float cGold = pow(sat(dot(lDir, -keyDir) * .74 + .32), 2.7), cPurp = pow(sat(dot(lDir, -coolDir) * .76 + .36), 2.0);
        float lensRib = bell((r - .81 + .04 * dot(rad, keyDir)) / .065);
        core += (gold * cGold * .34 + purp * cPurp * .38) * (skirt * .62 + lensRib * .58) * (1. + .28 * hov + .20 * dep);

        // Sleek curved Fresnel dome sheen (center r<=0.52 stays velvety dark for crisp white glyph).
        float nv = sat(dot(N, V)), F = .056 + .944 * pow5(1. - nv), cR = clamp(.078 * rig.rough, .034, .40);
        float sK = instWard(N, T, B, rig.lKey, V, cR * 2.1, cR * .50);
        float sC = instWard(N, T, B, rig.lCool, V, cR * 1.9, cR * .58);
        vec3 col = core + (mix(pearl, gold, .56) * sK * .58 + mix(pearl, purp, .60) * sC * .52 +
                           instEnv(reflect(-V, N), rig) * F * .85) * (.05 + .95 * smoothstep(.54, .88, r));

        // Jewel-cut dual-tone rim + steady specular-gated facet sparkles (zero time-flashing).
        float rimGold = smoothstep(-.20, .74, dot(rad, keyDir) * .85 + dot(rad, warmDir) * .38);
        vec3 rimCol = mix(purp, gold, rimGold), rimHi = mix(mix(purp, pearl, .44), mix(gold, pearl, .48), rimGold);
        float innerTIR = instEdge(r - .870, .015, px) * (.30 + .70 * smoothstep(-.4, .8, dot(rad, -keyDir)));
        float mainRim = instEdge(r - .968, .016, px), outerLip = instEdge(r - .993, .009, px);
        col += rimCol * (innerTIR * .54 + mainRim * 1.05) + rimHi * (mainRim * .36 + outerLip * .76);

        float sBand = bell((r - .938) / .042) * facAA;
        float fA1 = sat(dot(facDir, keyDir) * .65 + .45 * cos(facAng * 3. - rig.lKey.x * 2.6 + tilt.x * 3.2));
        float fA2 = sat(dot(facDir, coolDir) * .65 + .45 * sin(facAng * 4. + rig.lCool.y * 2.6 - tilt.y * 3.2));
        float spG = pow(fA1, 6.2) * smoothstep(.26, .90, instHash(facIdx * 1.37 + 5.1)) * bell(facLoc * 7.8);
        float spP = pow(fA2, 5.6) * smoothstep(.28, .92, instHash(facIdx * 2.13 + 11.7)) * bell(facLoc * 7.2);
        col += (mix(gold, pearl, .52) * spG * 2.2 + mix(purp, pearl, .46) * spP * 1.7) * sBand * (1. + .35 * hov);
        res = mix(outCol, max(col * rig.gain * (1. + .08 * hov - .06 * dep), vec3(0.)), bodyMask);
    }

    // Crisp 4-point diamond star glints crossing the crystal rim edge cleanly into the dark aura.
    float glintBoost = (1. + .35 * hov + .22 * dep) * rig.gain;
    res += mix(gold, pearl, .64) * instStar(q, keyDir, .974, .145, px) * .88 * glintBoost;
    res += mix(purp, pearl, .56) * instStar(q, coolDir, .974, .115, px) * .62 * glintBoost;
    res += mix(gold, purp, .45) * instStar(q, warmDir, .974, .090, px) * .42 * glintBoost;
    return max(res, vec3(0.));
}

vec3 instrumentFace(vec2 p, vec3 bg, vec4 box, float material, float hover, float held, float press, vec2 pointer) {
    float radius = .5 * min(box.z, box.w);
    if (radius <= .5) return bg;
    vec2 center = box.xy + .5 * box.zw, rawQ = (p - center) / radius;
    if (dot(rawQ, rawQ) > 2.25) return bg;

    float hov = sat(hover), dep = sat(max(held, press * .85));
    vec2 tilt = clamp((pointer - center) / radius, vec2(-1.25), vec2(1.25)) * sat(hov + .75 * dep);
    vec2 q = (rawQ - vec2(0., .016 * dep) + tilt * (.007 * dep)) / (1. + .009 * hov - .024 * dep);
    vec3 V = normalize(vec3(-tilt * .24, 1.));
    instRig rig = instMakeRig(1. / radius);

    int mat = clamp(int(floor(material + .5)), 1, 3);
    if (mat == 2) return instEnamel(q, rawQ, bg, V, hov, dep, rig);
    if (mat == 3) return instCrystal(q, rawQ, bg, V, tilt, hov, dep, rig);
    return instTitanium(q, rawQ, bg, V, hov, dep, rig);
}

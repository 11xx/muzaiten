// Procedural machined hardware turntable surface painted inside params[4].
// Expects linear RGB pre-tonemap input/output, physical pixel space p (top-left origin),
// and shared helpers/uniforms from glass.frag and objects.glsl.

const float grPi = 3.14159265;
const float grTau = 6.28318531;

struct grRig {
    vec3 lKey;
    vec3 lWarm;
    vec3 lCool;
    vec3 cKey;
    vec3 cWarm;
    vec3 cCool;
    vec3 artTint;
    float gain;
    float relief;
    float grooveDef;
    float lampGain;
    float wear;
    float rough;
    float depth;
    float bleed;
    float px;
};

vec2 grRot(vec2 v, float a) {
    float c = cos(a), s = sin(a);
    return vec2(c * v.x - s * v.y, s * v.x + c * v.y);
}

float grHash(vec2 p) {
    p = fract(p * vec2(123.34, 456.21));
    p += dot(p, p + 45.32);
    return fract(p.x * p.y);
}

float grHash1(float n) {
    return fract(sin(n * 127.1 + 311.7) * 43758.5453);
}

float grNoise(vec2 p) {
    vec2 i = floor(p), f = fract(p);
    f = f * f * (3. - 2. * f);
    float a = grHash(i);
    float b = grHash(i + vec2(1., 0.));
    float c = grHash(i + vec2(0., 1.));
    float d = grHash(i + vec2(1., 1.));
    return mix(mix(a, b, f.x), mix(c, d, f.x), f.y);
}

float grNoise1(float x) {
    float i = floor(x), f = fract(x);
    f = f * f * (3. - 2. * f);
    return mix(grHash1(i), grHash1(i + 1.), f);
}

// Crisp anti-aliased metallic chamfer specular hairline (exponential falloff, zero halo bloom).
float grEdgeGlint(float offset, float width, float px) {
    float w = max(width, px * 1.15);
    float energy = width / w;
    return bell(offset / w) * energy;
}

// Signed distance to a tapered capsule from a to b with radii ra and rb.
// Returns vec3(sdf, parametric t in [0,1], signed lateral u in [-1,1]).
vec3 grTaperCap(vec2 p, vec2 a, vec2 b, float ra, float rb) {
    vec2 ba = b - a;
    vec2 pa = p - a;
    float l2 = max(1e-8, dot(ba, ba));
    float h = sat(dot(pa, ba) / l2);
    vec2 perp = vec2(-ba.y, ba.x) * inversesqrt(l2);
    vec2 diff = pa - ba * h;
    float r = mix(ra, rb, h);
    float d = length(diff) - r;
    float u = clamp(dot(diff, perp) / max(1e-5, r), -1., 1.);
    return vec3(d, h, u);
}

// Signed distance to a circle segment (arc) centered at c with radius R, spanning [a0, a1]
// where a1 > a0, and tube half-width w. Returns vec3(sdf, t in [0,1], signed lateral u).
vec3 grArcTube(vec2 p, vec2 c, float R, float a0, float a1, float w) {
    vec2 d = p - c;
    float ang = atan(d.y, d.x);
    float mid = .5 * (a0 + a1);
    float halfSpan = .5 * (a1 - a0);
    float rel = mod(ang - mid + grPi, grTau) - grPi;
    float clamped = clamp(rel, -halfSpan, halfSpan);
    float t = (clamped + halfSpan) / max(1e-5, a1 - a0);
    vec2 radDir = vec2(cos(mid + clamped), sin(mid + clamped));
    vec2 closest = c + R * radDir;
    float sd = length(p - closest) - w;
    float u = clamp(dot(p - closest, radDir) / max(1e-5, w), -1., 1.);
    return vec3(sd, t, u);
}

// Studio environment reflection for brushed and polished metals.
vec3 grEnv(vec3 R, grRig rig) {
    float k = bell((dot(R, rig.lKey) - .91) * 5.2);
    float w = bell((dot(R, rig.lWarm) - .85) * 4.0);
    float c = bell((dot(R, rig.lCool) - .88) * 4.5);
    float horizon = bell(R.z * 3.0);
    float overhead = smoothstep(.18, .96, R.z);
    // Dark studio room with bright softbox strips gives authentic high-contrast metal reflections.
    vec3 sky = vec3(.011, .013, .018) * overhead + vec3(.004, .005, .008) * horizon;
    sky += rig.cKey * (.22 * k + .026 * overhead);
    sky += rig.cWarm * (.24 * w + .022 * horizon);
    sky += rig.cCool * (.16 * c + .018 * overhead);
    sky += rig.artTint * rig.bleed * (.022 + .048 * horizon);
    return sky;
}

// Anisotropic Ward-Duer brushed metal specular lobe.
float grWard(vec3 N, vec3 T, vec3 B, vec3 L, float ax, float ay) {
    vec3 V = vec3(0., 0., 1.);
    float nl = max(dot(N, L), 0.);
    if (nl <= 1e-4) return 0.;
    float nv = max(dot(N, V), .05);
    vec3 H = normalize(L + V);
    float nh = max(dot(N, H), .05);
    float ht = dot(H, T) / ax;
    float hb = dot(H, B) / ay;
    float expo = -(ht * ht + hb * hb) / (nh * nh);
    float lobe = exp(max(-24., expo)) / (12.56637 * ax * ay * sqrt(nl * nv));
    return min(16., lobe) * nl;
}

vec3 grMetal(vec3 N, vec3 T, vec3 F0, float roughT, float roughB, float metalness, grRig rig) {
    vec3 V = vec3(0., 0., 1.);
    N = normalize(N);
    T = normalize(T - N * dot(T, N));
    vec3 B = cross(N, T);
    float ax = clamp(roughT * rig.rough, .035, .95);
    float ay = clamp(roughB * rig.rough, .035, .95);
    float nv = sat(dot(N, V));
    vec3 fres = F0 + (vec3(1.) - F0) * pow5(1. - nv);

    float sK = grWard(N, T, B, rig.lKey, ax, ay);
    float sW = grWard(N, T, B, rig.lWarm, ax * 1.15, ay * 1.15);
    float sC = grWard(N, T, B, rig.lCool, ax * 1.12, ay * 1.12);

    float dK = max(dot(N, rig.lKey), 0.);
    float dW = max(dot(N, rig.lWarm), 0.);
    float dC = max(dot(N, rig.lCool), 0.);

    vec3 diff = F0 * (1. - metalness) * (
        rig.cKey * (.045 + .28 * dK) +
        rig.cWarm * (.03 + .19 * dW) +
        rig.cCool * (.02 + .13 * dC) +
        rig.artTint * rig.bleed * .018
    );

    vec3 R = reflect(-V, N);
    vec3 env0 = grEnv(R, rig);
    vec3 env1 = grEnv(normalize(R + B * (ay * .48)), rig);
    vec3 env2 = grEnv(normalize(R - B * (ay * .48)), rig);
    vec3 env = env0 * .5 + (env1 + env2) * .25;

    vec3 spec = fres * (
        rig.cKey * (sK * .88) +
        rig.cWarm * (sW * .76) +
        rig.cCool * (sC * .54) +
        env * (.68 - .40 * sat(.5 * (ax + ay)))
    );

    return (diff + spec) * rig.gain;
}

// Music band interpolation across radial normalized coordinate t in [0, 1].
float grBandAt(float t) {
    float idx = clamp(t, 0., 1.) * 7.;
    int i0 = int(floor(idx));
    int i1 = min(7, i0 + 1);
    float f = fract(idx);
    float b0 = i0 < 4 ? params[125][i0] : params[126][i0 - 4];
    float b1 = i1 < 4 ? params[125][i1] : params[126][i1 - 4];
    return mix(b0, b1, f);
}

// Compute articulated tonearm base angle (rad) and normalized lift height.
// Record center rc = (-0.015, 0.012), pivot P_piv = (0.372, -0.340)
// D = hypot(0.387, 0.352) = 0.52314, dirToCenter = atan(0.352, -0.387) = 2.4036
// Stylus tip in arm-local coords is at (0.533, 0.060) -> L_eff = 0.5364, jOffset = 0.112 rad.
vec2 grArmPose(float progress, float lift) {
    float rGroove = mix(.394, .188, sat(progress));
    float D = .52314;
    float L = .5364;
    float cosA = clamp((D * D + L * L - rGroove * rGroove) / (2. * D * L), -1., 1.);
    float playTarget = 2.4036 - acos(cosA);
    float parkTarget = 1.478; // Parked cleanly on rest cradle outside platter rim
    float swing = smoothstep(.36, 1., sat(lift));
    float targetAngle = mix(playTarget, parkTarget, swing);
    float armAngle = targetAngle - .112;
    return vec2(armAngle, sat(lift));
}

// Evaluate tonearm geometry SDF in arm-local coordinates (ax forward along shaft, ay inward).
// Returns vec4(minDist, partId, heightAboveDeck, localU).
// partId: 1=rear stub, 2=counterweight, 3=main tube, 4=bend tube, 5=collar, 6=headshell, 7=finger lift, 8=cartridge nose
vec4 grArmGeom(vec2 a, float lift) {
    float zLift = .036 * lift;
    vec4 res = vec4(1e4, 0., 0., 0.);

    // 1. Brushed steel rear counterweight shaft extending cleanly behind gimbal turret
    vec3 sStub = grTaperCap(a, vec2(-.104, 0.), vec2(0., 0.), .0072, .0092);
    if (sStub.x < res.x) res = vec4(sStub.x, 1., .022 + .4 * zLift, sStub.z);

    // 2. Machined cylindrical counterweight barrel (clearly visible behind turret, inside plinth)
    vec2 cwP = a - vec2(-.079, 0.);
    float dCw = roundBox(cwP, vec2(.024, .0205), .0038);
    if (dCw < res.x) res = vec4(dCw, 2., .025 + .35 * zLift, clamp(cwP.y / .0205, -1., 1.));

    // 3. Main straight tapered arm tube (pivot exit to J-bend elbow)
    vec3 sMain = grTaperCap(a, vec2(.022, 0.), vec2(.376, 0.), .0108, .0074);
    if (sMain.x < res.x) res = vec4(sMain.x, 3., mix(.028, .021, sMain.y) + zLift, sMain.z);

    // 4. Smooth J-bend curved tube segment into bayonet collar
    // Tangent to +x at (0.376, 0), curving inward (+y) by +22 deg (0.384 rad) with R = 0.215
    vec2 arcC = vec2(.376, .215);
    vec3 sArc = grArcTube(a, arcC, .215, -1.5708, -1.5708 + .384, .0073);
    if (sArc.x < res.x) res = vec4(sArc.x, 4., .020 + zLift, sArc.z);

    // Angled headshell frame starting at arc end:
    // arcEnd = (0.376 + 0.215 * sin(0.384), 0.215 * (1 - cos(0.384))) = (0.4566, 0.0157)
    vec2 hsOrigin = vec2(.4566, .0157);
    vec2 hs = grRot(a - hsOrigin, -.384);

    // 5. Machined knurled bayonet locking collar
    vec2 colP = hs - vec2(.009, 0.);
    float dCol = roundBox(colP, vec2(.011, .0102), .0024);
    if (dCol < res.x) res = vec4(dCol, 5., .018 + zLift, clamp(colP.y / .0102, -1., 1.));

    // 7. Curved brushed-chrome finger lift sweeping outward (-hs.y) from headshell side
    vec3 sLift = grTaperCap(hs, vec2(.046, -.011), vec2(.060, -.032), .0027, .0023);
    vec3 sLiftTip = grTaperCap(hs, vec2(.060, -.032), vec2(.070, -.030), .0023, .0020);
    float dLift = min(sLift.x, sLiftTip.x);
    float uLift = sLift.x < sLiftTip.x ? sLift.z : sLiftTip.z;
    if (dLift < res.x) res = vec4(dLift, 7., .015 + zLift, uLift);

    // 8. Copper moving-coil cartridge nose protruding ahead of headshell
    vec2 cartP = hs - vec2(.079, 0.);
    float dCart = roundBox(cartP, vec2(.012, .0112), .0028);
    if (dCart < res.x) res = vec4(dCart, 8., .0055 + 1.25 * zLift, clamp(cartP.y / .0112, -1., 1.));

    // 6. Milled anodized obsidian headshell body
    vec2 headP = hs - vec2(.048, 0.);
    float taperW = mix(.0112, .0165, smoothstep(-.030, .014, headP.x));
    float dHead = roundBox(headP, vec2(.031, taperW), .0052);
    if (dHead < res.x) res = vec4(dHead, 6., .011 + 1.15 * zLift, clamp(headP.y / taperW, -1., 1.));

    return res;
}

// Realistic dual-layer contact + cast shadow from elevated tonearm and pivot turret.
float grArmShadow(vec2 q, vec2 pPiv, float armAngle, float lift, grRig rig) {
    vec2 lxy = rig.lKey.xy / max(.38, rig.lKey.z);
    float zBase = (.020 + .034 * lift) * rig.depth;
    vec2 qs = q + lxy * zBase;
    vec2 a = grRot(qs - pPiv, -armAngle);
    vec4 g = grArmGeom(a, lift);

    // Second pass using exact local part height so headshell casts a crisp, tight contact shadow.
    float zLocal = g.z * rig.depth;
    qs = q + lxy * zLocal;
    a = grRot(qs - pPiv, -armAngle);
    g = grArmGeom(a, lift);

    float blur = max(rig.px * 1.4, .0025 + .25 * zLocal);
    float shArm = 1. - smoothstep(-blur * .4, blur * 1.45, g.x);
    float density = mix(.88, .46, sat(zLocal * 13.));

    // Tight ambient-occlusion contact shadow directly under headshell & cartridge when lowered.
    vec2 aDirect = grRot(q - pPiv, -armAngle);
    vec4 gDirect = grArmGeom(aDirect, lift);
    float lowMask = (1. - smoothstep(.005, .018, gDirect.z));
    float contactAo = (1. - smoothstep(-.002, .011, gDirect.x)) * lowMask * (1. - .82 * lift) * .78;

    // Pivot turret cast shadow onto plinth
    vec2 qPivSh = q + lxy * (.017 * rig.depth);
    float dPiv = length(qPivSh - pPiv) - .064;
    float shPiv = (1. - smoothstep(-.004, .024 * rig.depth + .007, dPiv)) * .64;

    return sat(max(max(shArm * density, contactAo), shPiv));
}

// Shade the dark milled CNC aluminum plinth.
vec3 grPlinth(vec2 q, float dPlinth, vec2 rc, grRig rig) {
    float bevel = .015;
    vec2 bHalf = vec2(.490) - .056;
    vec2 pIn = abs(q) - bHalf;
    vec2 gDir = (pIn.x > 0. && pIn.y > 0.)
        ? normalize(pIn) * sign(q)
        : (pIn.x > pIn.y ? vec2(sign(q.x), 0.) : vec2(0., sign(q.y)));

    float edgeDist = -dPlinth;
    float chamfer = 1. - smoothstep(0., bevel, edgeDist);
    float chamferPeak = bell((edgeDist - .0055) / .0042);

    // Fine horizontal linear CNC brushed aluminum grain
    float grainFine = grNoise(vec2(q.x * 26., q.y * 540.)) - .5;
    float grainMed = grNoise(vec2(q.x * 9., q.y * 170.)) - .5;
    float brush = (grainFine * .65 + grainMed * .35) * rig.relief;

    // Subtle hairline milled deck reveal groove inset from perimeter
    float dSeamRaw = roundBox(q, vec2(.466), .040);
    float dSeam = abs(dSeamRaw) - .0013;
    float seamMask = 1. - smoothstep(-rig.px, rig.px, dSeam);
    float seamEdge = smoothstep(-rig.px * 2., rig.px * 2., dSeamRaw) *
                     (1. - smoothstep(0., .005, abs(dSeam)));

    // Platter well bevel outside platter rim (r_pl in [0.449, 0.459])
    vec2 dq = q - rc;
    float rPl = length(dq);
    vec2 rad = dq / max(1e-5, rPl);
    float wellLip = bell((rPl - .4545) / .0036) * smoothstep(.448, .451, rPl);

    vec3 N = vec3(0., 0., 1.);
    N.xy += gDir * (chamfer * .56 * rig.depth);
    N.xy -= rad * (wellLip * .48 * rig.depth);
    N.y += brush * .065 * rig.depth;
    N.xy += gDir * (seamEdge * .22 * rig.depth);
    N = normalize(N);

    // Dark anodized satin gunmetal with delicate chamfer burnish wear
    float burnish = chamferPeak * rig.wear * .20;
    vec3 F0 = mix(vec3(.052, .055, .064), vec3(.21, .19, .18), burnish);
    float patina = grNoise(q * 11.) * rig.wear * .07;
    float rT = mix(.22, .14, burnish) + patina;
    float rB = mix(.54, .34, burnish) + patina;

    vec3 c = grMetal(N, vec3(1., 0., 0.), F0, rT, rB, .88, rig);

    // Crisp directional metallic glint along diamond-cut chamfer ridge (zero hazy halo)
    float trimGain = params[137].z > .5 ? clamp(params[65].y, 0., 2.) : 1.;
    float ridge = trimGain * grEdgeGlint(edgeDist - .0036, .0020, rig.px);
    float litRidge = pow(sat(dot(gDir, rig.lKey.xy)), 1.6);
    float warmRidge = pow(sat(dot(gDir, rig.lWarm.xy)), 1.8);
    float coolRidge = pow(sat(dot(gDir, rig.lCool.xy)), 2.0);
    c += (rig.cKey * litRidge * .32 + rig.cWarm * warmRidge * .18 + rig.cCool * coolRidge * .18) *
         ridge * (.65 + .35 * rig.wear) * rig.gain;

    // Darken milled perimeter reveal groove
    c = mix(c, c * .20, seamMask * .88);

    // Recessed dark shadow well surrounding platter
    float wellShadow = 1. - smoothstep(.447, .458, rPl);
    c *= mix(1., .12, wellShadow);

    // Razor-crisp directional catchlight on recessed well lip edge (zero halo bleed into well)
    float wellRim = trimGain * grEdgeGlint(rPl - .4555, .0018, rig.px);
    float wellKey = pow(sat(dot(-rad, rig.lKey.xy)), 1.6);
    float wellWarm = pow(sat(dot(-rad, rig.lWarm.xy)), 1.8);
    float wellCool = pow(sat(dot(-rad, rig.lCool.xy)), 2.0);
    c += (rig.cKey * wellKey * .26 + rig.cWarm * wellWarm * .34 + rig.cCool * wellCool * .18) *
         wellRim * rig.gain;

    return c;
}

// Shade the upper-left recessed dual-needle backlit analog VU meter.
vec3 grVuMeter(vec2 q, vec3 bg, vec2 vu, float energy, grRig rig) {
    vec2 center = vec2(-.378, -.398);
    vec2 halfSz = vec2(.074, .042);
    vec2 p = q - center;
    if (abs(p.x) > halfSz.x + .018 || abs(p.y) > halfSz.y + .018) return bg;

    float dOuter = roundBox(p, halfSz + vec2(.0055), .0125);
    float dInner = roundBox(p, halfSz, .009);
    float px = rig.px;

    float bezelMask = 1. - smoothstep(-px, px, dOuter);
    if (bezelMask <= 0.) return bg;

    // Dark machined anodized-steel recessed bezel
    vec2 gDir = normalize(p / max(vec2(1e-4), halfSz));
    vec3 nBez = normalize(vec3(gDir * .48, 1.));
    vec3 cBez = grMetal(nBez, vec3(-gDir.y, gDir.x, 0.), vec3(.085, .088, .100), .16, .38, .92, rig);
    cBez += rig.cWarm * rig.lampGain * .06 * bell(dInner / .006);

    vec3 outC = mix(bg, cBez, bezelMask);
    float innerMask = 1. - smoothstep(-px, px, dInner);
    if (innerMask <= 0.) return outC;

    vec2 uv = p / halfSz;

    // Warm tungsten backlit instrument face (smooth steady warmth, zero music flashing)
    float bulb = bell(length((uv - vec2(0., .74)) * vec2(.80, .94)) * 1.15);
    float cavityShadow = smoothstep(-.96, -.22, uv.y) * (1. - smoothstep(.70, .98, abs(uv.x)));
    float lampPower = (.26 + .74 * rig.lampGain) * (1. + .05 * sat(energy));
    vec3 backplate = rig.cWarm * lampPower * (.11 + .45 * bulb) * (.34 + .66 * cavityShadow);
    backplate += pearl * lampPower * .15 * sq(bulb) * cavityShadow;

    // Curved VU scale arc centered below meter bottom
    vec2 piv = vec2(0., .060);
    vec2 dp = p - piv;
    float rArc = length(dp);
    float ang = atan(dp.x, -dp.y);

    float arcSpan = (1. - smoothstep(.71, .79, abs(ang)));
    float arcLine = (1. - smoothstep(0., px * 1.35, abs(rArc - .074) - .0006)) * arcSpan;

    // 11 radial scale ticks along arc
    float tickPhase = ang / .135;
    float tickDist = abs(fract(tickPhase + .5) - .5) * .135 * rArc;
    float isMajor = step(.5, fract((floor(tickPhase + .5) + 5.) * .5));
    float tickLen = mix(.0055, .0092, isMajor);
    float tickBand = (1. - smoothstep(0., .001, abs(rArc - (.074 + .5 * tickLen)) - .5 * tickLen));
    float ticks = (1. - smoothstep(0., px * 1.15, tickDist - .00045)) * tickBand * arcSpan;

    // Right +dB overload zone in deep crimson-amber
    float hotZone = smoothstep(.22, .32, ang);
    vec3 scaleInk = mix(vec3(.022, .014, .009), vec3(.95, .14, .035) * lampPower, hotZone);
    backplate = mix(backplate, scaleInk, sat(arcLine * .78 + ticks * .84));

    // Dual analog VU needles driven by params[127].xy (L dark obsidian, R warm copper)
    float angL = mix(-.68, .68, sat(vu.x));
    float angR = mix(-.68, .68, sat(vu.y));
    vec2 tipL = piv + .0815 * vec2(sin(angL), -cos(angL));
    vec2 tipR = piv + .0775 * vec2(sin(angR), -cos(angR));

    float shL = 1. - smoothstep(0., .0042, grTaperCap(p + vec2(.0022, .0026), piv, tipL, .0013, .00065).x);
    float shR = 1. - smoothstep(0., .0042, grTaperCap(p + vec2(.0022, .0026), piv, tipR, .0013, .00065).x);
    backplate *= 1. - .44 * max(shL, shR * .78);

    float nL = 1. - smoothstep(-px, px, grTaperCap(p, piv, tipL, .0011, .0005).x);
    float nR = 1. - smoothstep(-px, px, grTaperCap(p, piv, tipR, .0010, .00045).x);
    backplate = mix(backplate, vec3(.95, .30, .06) * (.50 + .50 * lampPower), nR * .92);
    backplate = mix(backplate, vec3(.018, .015, .014), nL * .96);

    // Subtle miniature peak jewel indicator at top-right of meter face
    float peakVal = smoothstep(.78, .96, max(sat(vu.x), sat(vu.y)));
    float dPeak = length(p - vec2(.056, -.026));
    backplate += vec3(1., .16, .04) * lampPower * (.06 + .94 * peakVal) * bell(dPeak / .0050);

    // Lower black pivot cap
    float pivotCap = 1. - smoothstep(-px, px, length(p - vec2(0., .044)) - .014);
    backplate = mix(backplate, vec3(.010, .010, .013), pivotCap);

    // Curved protective glass window reflection & inner recess vignette
    float glassGlare = bell((uv.x * .65 + uv.y * .95 + .56) * 3.8) * (1. - smoothstep(-.2, .9, uv.y));
    float glassSpec = bell((uv.x * .4 + uv.y * 1.1 + .74) * 8.8) * (1. - smoothstep(-.8, .4, uv.y));
    backplate += (rig.cCool * .06 + pearl * .09) * glassGlare * rig.gain;
    backplate += pearl * .15 * glassSpec * rig.gain;
    backplate *= .52 + .48 * smoothstep(0., .012, -dInner);

    return mix(outC, backplate, innerMask);
}

// Shade the lower-left machined knurled Start/Stop & speed rotary knob.
vec3 grCornerKnob(vec2 q, vec3 bg, float playing, grRig rig) {
    vec2 c = vec2(-.394, .394);
    vec2 p = q - c;
    float r = length(p);
    if (r > .086) return bg;

    float px = rig.px;
    vec2 lxy = rig.lKey.xy / max(.38, rig.lKey.z);
    float dSh = length(p + lxy * (.014 * rig.depth)) - .056;
    float sh = 1. - smoothstep(-.004, .022 * rig.depth + .005, dSh);
    vec3 col = bg * (1. - .66 * sh);

    // Recessed circular well
    float wellMask = 1. - smoothstep(-px, px, r - .060);
    if (wellMask <= 0.) return col;
    col = mix(col, vec3(.005, .006, .008), wellMask * .90);

    float knobMask = 1. - smoothstep(-px, px, r - .0545);
    if (knobMask <= 0.) return col;

    float ang = atan(p.y, p.x);
    vec2 rad = p / max(1e-5, r);
    vec2 tanDir = vec2(-rad.y, rad.x);

    // Multi-tiered lathe profile: fine knurled skirt -> chamfer -> stepped groove -> brushed flat cap
    float flutes = sin(ang * 44.);
    float fluteSlope = cos(ang * 44.);
    float skirt = smoothstep(.0415, .0445, r);
    float bevel = bell((r - .0410) / .0036);
    float innerGroove = bell((r - .0342) / .0015);

    vec3 N = vec3(0., 0., 1.);
    N.xy += rad * (skirt * .62 + bevel * .42 - innerGroove * .24) * rig.depth;
    N.xy += tanDir * (skirt * fluteSlope * .30 * rig.relief);
    float lathe = (grNoise1(r * 920.) - .5) * .055 * rig.relief * (1. - skirt);
    N.xy += rad * lathe;
    N = normalize(N);

    vec3 bronze = mix(vec3(.24, .21, .19), vec3(.46, .35, .28), bevel * .70 + skirt * .30);
    vec3 cKnob = grMetal(N, vec3(tanDir, 0.), bronze, .09, .34, .96, rig);
    cKnob *= 1. - skirt * .32 * (.5 - .5 * flutes);
    cKnob *= 1. - innerGroove * .46;

    // Crisp directional specular glint along top bevel shoulder
    float rimLine = grEdgeGlint(r - .0402, .0018, px);
    float rimDir = pow(sat(dot(rad, rig.lKey.xy)), 1.5);
    float rimWarm = pow(sat(dot(rad, rig.lWarm.xy)), 1.7);
    cKnob += (rig.cKey * rimDir * .48 + rig.cWarm * rimWarm * .52) * rimLine * rig.gain;

    // Recessed status jewel dot at upper-right of knob cap
    vec2 ledPos = vec2(.017, -.017);
    float dLed = length(p - ledPos);
    float ledRing = 1. - smoothstep(-px, px, dLed - .0052);
    cKnob = mix(cKnob, vec3(.010, .010, .012), ledRing * .90);
    vec3 ledCol = mix(rig.cCool * .60, rig.cWarm * 1.55, sat(playing));
    float ledCore = 1. - smoothstep(-px, px, dLed - .0034);
    float ledGlow = bell(dLed / .010) * rig.lampGain;
    cKnob = mix(cKnob, ledCol * (.50 + .95 * rig.lampGain), ledCore);
    cKnob += ledCol * ledGlow * (.18 + .38 * sat(playing));

    return mix(col, cKnob, knobMask);
}

// Shade the lower-right machined strobe illuminator prism hood aimed cleanly toward platter dots.
vec3 grStrobeTower(vec2 q, vec3 bg, float playing, grRig rig) {
    vec2 c = vec2(.396, .396);
    vec2 p = q - c;
    float r = length(p);
    if (r > .095) return bg;

    float px = rig.px;
    vec2 toPlatter = vec2(-.707107, -.707107);
    vec2 across = vec2(.707107, -.707107);
    vec2 loc = vec2(dot(p, toPlatter), dot(p, across));

    // Directional cast shadow of hood onto plinth
    vec2 lxy = rig.lKey.xy / max(.38, rig.lKey.z);
    vec2 pSh = p + lxy * (.010 * rig.depth);
    vec2 locSh = vec2(dot(pSh, toPlatter), dot(pSh, across));
    float dSh = roundBox(locSh, vec2(.024, .021), .009);
    float sh = 1. - smoothstep(-.003, .015 * rig.depth + .004, dSh);
    vec3 col = bg * (1. - .62 * sh);

    // Narrow directional amber beam spilling ONLY forward (+loc.x > 0.015) toward the platter skirt
    float isActive = mix(.18, 1., sat(playing));
    float fwd = smoothstep(.010, .024, loc.x) * (1. - smoothstep(.032, .085, loc.x));
    float fan = bell(loc.y / (.012 + .36 * max(0., loc.x - .012)));
    col += rig.cWarm * rig.lampGain * isActive * .18 * fwd * fan;

    // Sleek chamfered dark-gunmetal machined strobe prism housing
    float dBody = roundBox(loc, vec2(.023, .020), .0085);
    float bodyMask = 1. - smoothstep(-px, px, dBody);
    if (bodyMask <= 0.) return col;

    float bev = 1. - smoothstep(0., .007, -dBody);
    vec2 gL = normalize(loc / vec2(.023, .020));
    vec2 gWorld = toPlatter * gL.x + across * gL.y;
    vec3 N = normalize(vec3(gWorld * (bev * .58 * rig.depth), 1.));
    vec3 cBody = grMetal(N, vec3(across, 0.), vec3(.11, .115, .13), .13, .36, .92, rig);

    // Recessed matte cap inset on top of strobe hood
    float dCap = roundBox(loc + vec2(.003, 0.), vec2(.014, .012), .005);
    float capMask = 1. - smoothstep(-px, px, dCap);
    cBody = mix(cBody, cBody * .68, capMask);

    // Crisp recessed warm amber optical prism slit on the inward-facing nose (+loc.x ~ 0.017)
    vec2 slitP = loc - vec2(.0165, 0.);
    float dSlit = roundBox(slitP, vec2(.0035, .0095), .0025);
    float slitMask = 1. - smoothstep(-px, px, dSlit);
    vec3 prism = rig.cWarm * rig.lampGain * isActive * (1.3 + 1.5 * bell(length(slitP) / .006));
    prism += pearl * rig.lampGain * isActive * .85 * bell(length(slitP) / .0032);
    cBody = mix(cBody, prism, slitMask);
    cBody += rig.cWarm * rig.lampGain * isActive * .18 * bell(max(dSlit, 0.) / .005);

    return mix(col, cBody, bodyMask);
}

// Shade the heavy machined platter skirt, strobe dots, rubber mat, vinyl grooves, label & weight.
vec3 grPlatterAndRecord(vec2 q, vec3 bg, vec2 rc, float diskAngle, float playing, grRig rig) {
    vec2 dq = q - rc;
    float r = length(dq);
    if (r > .452) return bg;

    float px = rig.px;
    float ang = atan(dq.y, dq.x);
    vec2 rad = dq / max(1e-5, r);
    vec2 tanDir = vec2(-rad.y, rad.x);

    // Directional strobe lamp illumination pool from lower-right prism hood at (0.396, 0.396)
    vec2 toStrobe = q - vec2(.396, .396);
    float strobeDist = length(toStrobe);
    float strobeActive = mix(.18, 1., sat(playing));
    float strobePool = bell(strobeDist / .125) * rig.lampGain * strobeActive;

    // 1. Machined Platter Skirt & Precision Strobe Dots (r in [0.422, 0.449])
    vec3 col = bg;
    float platterMask = 1. - smoothstep(-px, px, r - .449);
    if (r > .419) {
        float outerChamfer = smoothstep(.444, .449, r);
        float slopeBand = smoothstep(.427, .431, r) * (1. - outerChamfer);
        float innerShoulder = smoothstep(.422, .427, r) * (1. - slopeBand - outerChamfer);
        float latheMicro = (grNoise1(r * 1150.) - .5) * .045 * rig.relief;

        vec3 Np = vec3(0., 0., 1.);
        Np.xy += rad * (outerChamfer * .78 + slopeBand * .34 - innerShoulder * .28 + latheMicro) * rig.depth;
        Np = normalize(Np);

        // Two crisp concentric rows of diamond-cut strobe bosses rotating with diskAngle
        float rotA = ang - diskAngle;
        float dotMask = 0.;
        float dotSocket = 0.;
        vec2 dotN = vec2(0.);

        // Primary 33 1/3 RPM pitch row: 72 crisp machined circular bosses at r = 0.4362
        float n1 = 72.;
        float a1 = (fract(rotA * (n1 / grTau) + .5) - .5) * (grTau / n1);
        vec2 p1 = vec2(a1 * .4362, r - .4362);
        float d1 = length(p1) - .0032;
        float m1 = 1. - smoothstep(-px, px, d1);
        dotSocket = max(dotSocket, (1. - smoothstep(0., .0016, d1)) * (1. - m1));
        dotMask = max(dotMask, m1);
        if (m1 > .01) dotN += normalize(p1 + vec2(1e-6)) * m1;

        // Outer fine pitch row: 108 precision secondary dots at r = 0.4424
        float n2 = 108.;
        float a2 = (fract(rotA * (n2 / grTau)) - .5) * (grTau / n2);
        vec2 p2 = vec2(a2 * .4424, r - .4424);
        float d2 = length(p2) - .0018;
        float m2 = 1. - smoothstep(-px, px, d2);
        dotSocket = max(dotSocket, (1. - smoothstep(0., .0012, d2)) * (1. - m2));
        dotMask = max(dotMask, m2);
        if (m2 > .01) dotN += normalize(p2 + vec2(1e-6)) * m2;

        // Dark recessed satin-bronze strobe channel framed by bright champagne-titanium shoulders
        vec3 skirtBase = mix(vec3(.34, .27, .22), vec3(.070, .068, .074), slopeBand * .90);
        vec3 dotMetal = vec3(.78, .72, .66);
        vec3 F0p = mix(skirtBase, dotMetal, dotMask);
        vec3 Ndot = normalize(Np + vec3(dotN.x * tanDir + dotN.y * rad, 0.) * (.36 * dotMask));

        vec3 cPlatter = grMetal(Ndot, vec3(tanDir, 0.), F0p, mix(.085, .055, dotMask), mix(.34, .14, dotMask), .96, rig);
        cPlatter *= 1. - .52 * dotSocket;

        // Crisp directional specular catchlights on outer lip & upper shoulder (zero Lorentzian halo)
        float outerRim = grEdgeGlint(r - .4465, .0018, px);
        float upperRim = grEdgeGlint(r - .4275, .0017, px);
        float kSide = pow(sat(dot(rad, rig.lKey.xy)), 1.5);
        float wSide = pow(sat(dot(rad, rig.lWarm.xy)), 1.4);
        float cSide = pow(sat(dot(rad, rig.lCool.xy)), 1.8);
        vec3 rimSpec = rig.cKey * kSide * .70 + rig.cWarm * wSide * .82 + rig.cCool * cSide * .34;
        cPlatter += rimSpec * (outerRim * .88 + upperRim * .68) * rig.gain;

        // Warm amber strobe lamp reflection illuminating passing strobe dots on lower-right arc
        cPlatter += rig.cWarm * strobePool * (.14 + 1.05 * dotMask) * rig.gain;

        // Damped matte vulcanized rubber platter mat lip (r in [0.419, 0.4242])
        float matMask = 1. - smoothstep(-px, px, r - .4242);
        if (matMask > 0.) {
            float rubGrain = (grNoise(dq * 440.) - .5) * .08;
            vec3 nRub = normalize(vec3(rad * (.16 + rubGrain) * rig.depth, 1.));
            vec3 cRub = grMetal(nRub, vec3(tanDir, 0.), vec3(.015, .016, .019), .60, .66, .08, rig);
            cPlatter = mix(cPlatter, cRub, matMask);
        }

        col = mix(col, cPlatter, platterMask);
    }

    // 2. The 12-inch Vinyl Record (exact radius = 0.420)
    float recMask = 1. - smoothstep(-px, px, r - .420);
    if (recMask <= 0.) return col;

    vec3 cRec = vec3(0.);
    if (r > .153) {
        float aaFine = (1. - smoothstep(.0008, .0034, px));
        float aaMed = (1. - smoothstep(.0015, .0055, px));

        // Lead-in (0.404..0.414), active micro-groove zone (0.184..0.404), lead-out (0.155..0.184)
        float inGrooves = smoothstep(.181, .187, r) * (1. - smoothstep(.401, .407, r));

        // 5 distinct LP tracks separated by crisp glossy quiet-groove mirror bands
        float gap = 0.;
        gap = max(gap, bell((r - .362) / .0026));
        gap = max(gap, bell((r - .318) / .0025));
        gap = max(gap, bell((r - .270) / .0028));
        gap = max(gap, bell((r - .225) / .0025));
        float groovePresence = inGrooves * (1. - .92 * gap);

        // Distinct per-track pressing density (loud vs quiet passages) + smooth 8-band modulation
        float trackLevel = r > .362 ? 1.04 : r > .318 ? .88 : r > .270 ? 1.12 : r > .225 ? .82 : 1.02;
        float bandT = sat((.404 - r) / .220);
        float bandVal = grBandAt(bandT);
        float trackDensity = trackLevel * (.74 + .22 * sin(r * 58. + 1.1) * cos(r * 25.) + .14 * bandVal);
        trackDensity = clamp(trackDensity, .38, 1.38);

        // Subtle rotating spiral eccentricity so the vinyl perceptibly turns without shimmering
        float rotAng = ang - diskAngle;
        float spiralWobble = .00032 * sin(rotAng + r * 42.);
        float rEff = r + spiralWobble;

        // Clean anti-aliased multi-scale concentric grooves
        float gMacro = sin(rEff * 168. + .45 * sin(rEff * 39.)) * aaMed;
        float gMid = sin(rEff * 412. + .35 * sin(rEff * 97.)) * aaMed;
        float gFine = sin(rEff * 890.) * aaFine;
        float gSlope = (gMacro * .26 + gMid * .44 + gFine * .48) * groovePresence * trackDensity * rig.grooveDef;

        // Lead-out spiral thread & crisp lock groove ring near label
        float lockGroove = bell((r - .162) / .0010) * rig.grooveDef;
        float leadOutSpiral = sin(rotAng + r * 240.) * smoothstep(.161, .166, r) *
                              (1. - smoothstep(.179, .184, r)) * .22 * aaMed * rig.grooveDef;

        // Outer vinyl lip bevel (0.414..0.420)
        float outerLip = smoothstep(.414, .420, r);

        // Delicate rotating micro-wear patina (zero at wear=0)
        float wearArc = (grNoise(vec2(r * 120., sin(rotAng * 2.) * 1.7 + cos(rotAng * 2.) * 1.7)) - .5) *
                        rig.wear * .09;

        vec3 Nv = vec3(0., 0., 1.);
        Nv.xy += rad * ((gSlope * .32 + leadOutSpiral * .14 + outerLip * .52) * rig.depth + wearArc);
        Nv = normalize(Nv);

        vec3 V = vec3(0., 0., 1.);
        vec3 T = normalize(vec3(tanDir, 0.) - Nv * dot(vec3(tanDir, 0.), Nv));
        vec3 B = cross(Nv, T);

        float axGroove = clamp(mix(.046, .072, groovePresence) * rig.rough, .035, .85);
        float ayGroove = clamp(mix(.13, .46, groovePresence) * rig.rough, .065, .92);

        // Opposing radial anisotropic specular bowtie fans
        float bowKey = grWard(Nv, T, B, rig.lKey, axGroove, ayGroove);
        float bowWarm = grWard(Nv, T, B, rig.lWarm, axGroove * 1.15, ayGroove * 1.05);
        float bowCool = grWard(Nv, T, B, rig.lCool, axGroove * 1.12, ayGroove * 1.08);

        // Razor-crisp core specular spine along exact radial reflection axis
        float sharpKey = grWard(Nv, T, B, rig.lKey, axGroove * .40, ayGroove * .76);
        float sharpWarm = grWard(Nv, T, B, rig.lWarm, axGroove * .46, ayGroove * .80);

        float threadSparkle = .62 + .56 * (.5 + .5 * gFine * aaFine + .35 * gMid * aaMed) * groovePresence * rig.grooveDef;
        float bandContrast = .76 + .24 * trackDensity;

        // Subtle micro-groove optical dispersion tint
        vec3 dispersion = mix(rig.cWarm, rig.cCool, .5 + .5 * sin(r * 175. + rotAng * 2.)) * .065 * groovePresence;

        // Deep obsidian virgin black PVC base
        vec3 pvcBase = vec3(.0028, .0031, .0038) * (1. - .16 * gap) * (.86 + .14 * bandContrast);
        pvcBase += rig.artTint * rig.bleed * .0030;

        float Fv = .048 + .25 * groovePresence * rig.grooveDef;
        vec3 specVinyl =
            rig.cKey * (bowKey * .54 + sharpKey * .34) * threadSparkle +
            rig.cWarm * (bowWarm * .66 + sharpWarm * .38) * threadSparkle +
            rig.cCool * (bowCool * .32) * threadSparkle +
            dispersion * (bowKey + bowWarm) * .32;

        // Tight studio reflection on smooth quiet bands & lead-in/out (liquid-black mirror lacquer)
        vec3 R = reflect(-V, Nv);
        vec3 envSmooth = grEnv(R, rig) * mix(.15, .10, groovePresence);

        cRec = (pvcBase + Fv * specVinyl + envSmooth * .26) * rig.gain;

        // Delicate rotating wear micro-scuff glints
        float scuff = smoothstep(.87, .98, grNoise(vec2(r * 92., rotAng * 3.))) * rig.wear * groovePresence;
        cRec += rig.cKey * scuff * .032 * (bowKey + .14) * rig.gain;

        // Crisp directional outer record rim glint + subtle lock groove glint
        float recRim = grEdgeGlint(r - .4188, .0016, px);
        float recKey = pow(sat(dot(rad, rig.lKey.xy)), 1.5);
        float recWarm = pow(sat(dot(rad, rig.lWarm.xy)), 1.5);
        cRec += (rig.cWarm * recWarm * .46 + rig.cKey * recKey * .42) * recRim * rig.gain;
        cRec += rig.cKey * lockGroove * .07 * (bowKey + .25) * rig.gain;

        // Warm strobe lamp subtle glint on outer vinyl lip near lower-right prism
        cRec += rig.cWarm * strobePool * .045 * smoothstep(.35, .42, r) * rig.gain;

        // Die-cut label crisp recessed shadow edge onto run-out vinyl
        float labelRimSh = 1. - smoothstep(.154, .160, r);
        cRec *= mix(1., .32, labelRimSh);
    }

    // 3. Central Rotating Album-Print Die-Cut Label (radius = 0.155)
    float labelMask = 1. - smoothstep(-px, px, r - .155);
    if (labelMask > 0.) {
        vec2 lq = grRot(dq, -diskAngle);
        vec2 luv = lq / (2. * .155) + .5;
        vec3 art = printAt(0, luv);

        // Matte cardstock fiber grain & authentic circular stamper pressing impressions
        float paperGrain = (grNoise(lq * 380.) - .5) * .042;
        float outerPress = bell((r - .145) / .0022);
        float innerPress = bell((r - .074) / .0019);
        float edgeBevel = smoothstep(.150, .155, r);

        vec3 Nl = normalize(vec3(
            rad * ((edgeBevel * .40 + (outerPress - innerPress) * .17) * rig.depth + paperGrain * .22),
            1.
        ));

        float nlK = max(dot(Nl, rig.lKey), 0.);
        float nlW = max(dot(Nl, rig.lWarm), 0.);
        float nlC = max(dot(Nl, rig.lCool), 0.);

        vec3 paperLight = vec3(.72) + rig.cKey * (.28 * nlK) + rig.cWarm * (.14 * nlW) + rig.cCool * (.09 * nlC);
        vec3 cLabel = art * (1. + paperGrain) * paperLight * mix(.75, 1.05, sat(rig.gain));

        vec3 Hk = normalize(rig.lKey + vec3(0., 0., 1.));
        float paperSpec = pow(max(dot(Nl, Hk), 0.), 28.) * .060;
        cLabel += rig.cKey * paperSpec * rig.gain;

        // Stamper ring shadow contrast & tight crisp die-cut paper edge catchlight (zero bleed)
        cLabel *= 1. - .10 * innerPress - .08 * outerPress;
        float dieEdge = grEdgeGlint(r - .1542, .0014, px);
        float dieLit = pow(sat(dot(rad, rig.lKey.xy)), 1.4);
        cLabel += (rig.cKey * .22 + pearl * .12) * dieEdge * dieLit * rig.gain;

        // Realistic soft directional contact shadow cast by central record weight onto label
        vec2 lxy = rig.lKey.xy / max(.38, rig.lKey.z);
        float dWSh = length(dq + lxy * (.011 * rig.depth)) - .0445;
        float wSh = 1. - smoothstep(-.003, .016 * rig.depth + .004, dWSh);
        float wContact = (1. - smoothstep(-.001, .005, r - .0445)) * .48;
        cLabel *= 1. - max(.64 * wSh, wContact);

        cRec = mix(cRec, cLabel, labelMask);
    }

    // 4. Machined Dark-Titanium & Champagne Record Stabilizer Weight + Gleaming Spindle (r = 0.044)
    float weightMask = 1. - smoothstep(-px, px, r - .044);
    if (weightMask > 0.) {
        float rotA = ang - diskAngle;
        float knurl = sin(rotA * 48.);
        float knurlSlope = cos(rotA * 48.);

        float outerKnurl = smoothstep(.0335, .0370, r);
        float rubBand = smoothstep(.0250, .0270, r) * (1. - smoothstep(.0318, .0338, r));
        float crownStep = bell((r - .0250) / .0016);
        float lathe = (grNoise1(r * 1150.) - .5) * .055 * rig.relief;

        vec3 Nw = vec3(0., 0., 1.);
        Nw.xy += rad * (outerKnurl * .58 + crownStep * .34 + lathe) * rig.depth;
        Nw.xy += tanDir * (outerKnurl * knurlSlope * .28 * rig.relief);
        Nw = normalize(Nw);

        // Rich dark gunmetal-champagne metal with high light-to-shadow contrast
        vec3 metalF0 = mix(vec3(.30, .27, .25), vec3(.14, .125, .12), outerKnurl * .72);
        vec3 cWeight = grMetal(Nw, vec3(tanDir, 0.), metalF0, .085, .32, .96, rig);
        cWeight *= 1. - outerKnurl * .32 * (.5 - .5 * knurl);

        // Dark vulcanized elastomer rubber grip collar around weight waist
        if (rubBand > .01) {
            float rGrain = (grNoise(dq * 480.) - .5) * .08;
            vec3 nR = normalize(vec3(rad * (.14 + rGrain), 1.));
            vec3 cRub = grMetal(nR, vec3(tanDir, 0.), vec3(.014, .015, .018), .58, .64, .08, rig);
            cWeight = mix(cWeight, cRub, rubBand);
        }

        // Crisp directional chamfer catchlights
        float wKey = pow(sat(dot(rad, rig.lKey.xy)), 1.5);
        float wWarm = pow(sat(dot(rad, rig.lWarm.xy)), 1.6);
        cWeight += (rig.cKey * wKey * .52 + rig.cWarm * wWarm * .42) * grEdgeGlint(r - .0340, .0015, px) * rig.gain;
        cWeight += (rig.cKey * wKey * .44 + pearl * wKey * .28) * grEdgeGlint(r - .0248, .0014, px) * rig.gain;

        // Recessed spindle collar & gleaming chrome tapered center spindle pin (r <= 0.0110)
        float collarMask = 1. - smoothstep(-px, px, r - .0140);
        cWeight = mix(cWeight, vec3(.005, .006, .008), collarMask);

        float pinMask = 1. - smoothstep(-px, px, r - .0110);
        if (pinMask > 0.) {
            vec2 sp = dq / .0110;
            float sz = sqrt(max(.04, 1. - dot(sp, sp)));
            vec3 Ns = normalize(vec3(sp * .88, sz));
            vec3 cPin = grMetal(Ns, vec3(tanDir, 0.), vec3(.78, .76, .74), .055, .09, .99, rig);
            cPin += pearl * .95 * bell(length(sp - rig.lKey.xy * .44) * 4.0) * rig.gain;
            cWeight = mix(cWeight, cPin, pinMask);
        }

        cRec = mix(cRec, cWeight, weightMask);
    }

    return mix(col, cRec, recMask);
}

// Shade the complete articulated tonearm assembly in upper-right plinth space.
vec3 grTonearm(vec2 q, vec3 bg, vec2 pPiv, float armAngle, float lift, float playing, grRig rig) {
    float px = rig.px;
    vec3 col = bg;

    // 0. Fixed machined tonearm rest cradle on plinth (aligned dead-center with parked arm tube)
    vec2 restPos = vec2(.401, -.201);
    vec2 rp = q - restPos;
    if (length(rp) < .036) {
        vec2 lxy = rig.lKey.xy / max(.38, rig.lKey.z);
        float shR = 1. - smoothstep(-.002, .012 * rig.depth + .003, length(rp + lxy * (.009 * rig.depth)) - .014);
        col *= 1. - .54 * shR;
        float dBase = length(rp) - .0135;
        float mBase = 1. - smoothstep(-px, px, dBase);
        if (mBase > 0.) {
            vec2 rad = rp / max(1e-5, length(rp));
            vec3 nR = normalize(vec3(rad * .52, 1.));
            vec3 cR = grMetal(nR, vec3(-rad.y, rad.x, 0.), vec3(.12, .125, .14), .16, .38, .90, rig);
            float dClip = roundBox(rp, vec2(.0088, .0045), .002);
            float mClip = 1. - smoothstep(-px, px, dClip);
            cR = mix(cR, vec3(.018, .020, .024), mClip * .80);
            col = mix(col, cR, mBase);
        }
    }

    // 1. Fixed anti-skate micro-dial tucked beside pivot base
    vec2 asPos = pPiv + vec2(-.062, -.056);
    vec2 ap = q - asPos;
    float rAs = length(ap);
    if (rAs < .024) {
        float mAs = 1. - smoothstep(-px, px, rAs - .0155);
        if (mAs > 0.) {
            vec2 rad = ap / max(1e-5, rAs);
            float fl = sin(atan(ap.y, ap.x) * 24.);
            vec3 nA = normalize(vec3(rad * .45, 1.));
            vec3 cA = grMetal(nA, vec3(-rad.y, rad.x, 0.), vec3(.18, .17, .165), .12, .35, .94, rig);
            cA *= .80 + .20 * fl * smoothstep(.009, .0145, rAs);
            col = mix(col, cA, mAs);
        }
    }

    // 2. Fixed circular machined pivot mounting flange (underneath rotating gimbal)
    vec2 dp = q - pPiv;
    float rPiv = length(dp);
    if (rPiv < .070) {
        float mFlange = 1. - smoothstep(-px, px, rPiv - .064);
        if (mFlange > 0.) {
            vec2 rad = dp / max(1e-5, rPiv);
            vec2 tanDir = vec2(-rad.y, rad.x);
            float bev = smoothstep(.056, .064, rPiv);
            vec3 nF = normalize(vec3(rad * (bev * .62 * rig.depth), 1.));
            vec3 cF = grMetal(nF, vec3(tanDir, 0.), vec3(.085, .088, .098), .14, .40, .92, rig);
            float fKey = pow(sat(dot(rad, rig.lKey.xy)), 1.6);
            float fCool = pow(sat(dot(rad, rig.lCool.xy)), 1.8);
            cF += (rig.cKey * fKey * .30 + rig.cCool * fCool * .22) * grEdgeGlint(rPiv - .062, .0016, px) * rig.gain;

            // 3 micro hex mounting screws spaced 120 deg apart at r = 0.055
            float aP = atan(dp.y, dp.x) + .52;
            float sector = (fract(aP * (3. / grTau) + .5) - .5) * (grTau / 3.);
            vec2 sp = vec2(sector * .055, rPiv - .055);
            float dScr = length(sp) - .0045;
            float mScr = 1. - smoothstep(-px, px, dScr);
            if (mScr > 0.) {
                vec3 cScr = grMetal(normalize(vec3(sp * 95., 1.)), vec3(1., 0., 0.), vec3(.44, .41, .39), .12, .24, .96, rig);
                cScr *= mix(.22, 1., smoothstep(.0015, .0025, length(sp)));
                cF = mix(cF, cScr, mScr);
            }
            col = mix(col, cF, mFlange);
        }
    }

    // 3. Rotating articulated arm components (counterweight, tube, collar, headshell, cartridge)
    vec2 a = grRot(dp, -armAngle);
    vec4 g = grArmGeom(a, lift);
    float armMask = 1. - smoothstep(-px, px, g.x);

    // Subtle precision ruby/amber needle-drop target glow on vinyl grooves directly under stylus
    vec2 hsOrigin = vec2(.4566, .0157);
    vec2 hs = grRot(a - hsOrigin, -.384);
    float styDist = length(hs - vec2(.088, 0.));
    float trackingActive = sat(playing) * (1. - smoothstep(.05, .35, lift));
    if (styDist < .042 && trackingActive > .01) {
        col += rig.cWarm * rig.lampGain * trackingActive * .11 * bell(styDist / .016) * rig.gain;
    }

    if (armMask > 0.) {
        int id = int(g.y + .5);
        float u = g.w;
        float zCyl = sqrt(max(.04, 1. - u * u));

        vec2 dirMain = vec2(cos(armAngle), sin(armAngle));
        vec2 perpMain = vec2(-dirMain.y, dirMain.x);
        vec2 dirHs = vec2(cos(armAngle + .384), sin(armAngle + .384));
        vec2 perpHs = vec2(-dirHs.y, dirHs.x);

        vec3 cArm = vec3(0.);
        if (id == 1) {
            // Brushed steel rear counterweight shaft
            vec3 N = normalize(vec3(perpMain * (u * .92), zCyl));
            cArm = grMetal(N, vec3(dirMain, 0.), vec3(.44, .42, .42), .11, .26, .96, rig);
        } else if (id == 2) {
            // 3-piece machined cylindrical counterweight: rear champagne cap, dark dial ring, rubber damper
            vec2 cwP = a - vec2(-.079, 0.);
            float endBevel = smoothstep(.019, .024, abs(cwP.x));
            float dialBand = smoothstep(-.010, -.004, cwP.x) * (1. - smoothstep(.008, .013, cwP.x));
            float rearCap = (1. - smoothstep(-.014, -.008, cwP.x));
            float rubberBand = bell((cwP.x - .017) / .0022);
            float ribs = sin(u * 28.) * dialBand;

            vec3 N = normalize(vec3(
                perpMain * (u * .90 + ribs * .12 * rig.relief) + dirMain * (sign(cwP.x) * endBevel * .46),
                zCyl
            ));
            vec3 cwF0 = mix(vec3(.38, .33, .29), vec3(.14, .145, .165), dialBand * .82);
            cwF0 = mix(cwF0, vec3(.58, .48, .40), rearCap * .75);
            cArm = grMetal(N, vec3(dirMain, 0.), cwF0, .08, .24, .96, rig);
            cArm *= 1. - dialBand * .24 * (.5 - .5 * sin(u * 28.));
            cArm = mix(cArm, vec3(.014, .015, .018), rubberBand * .94);
            // Precision tracking force index hairline
            float idxLine = 1. - smoothstep(0., px * 1.3, abs(cwP.x - .002) - .0007);
            cArm += pearl * .28 * idxLine * (1. - smoothstep(.2, .85, abs(u))) * rig.gain;
        } else if (id == 3 || id == 4) {
            // Precision tapered brushed-chrome tonearm tube (straight + J-bend)
            vec2 tDir = dirMain;
            vec2 pDir = perpMain;
            if (id == 4) {
                vec2 arcC = vec2(.376, .215);
                vec2 locRad = normalize(a - arcC);
                pDir = grRot(locRad, armAngle);
                tDir = vec2(-pDir.y, pDir.x);
            }
            vec3 N = normalize(vec3(pDir * (u * .94), zCyl));
            vec3 chromeF0 = vec3(.72, .69, .68);
            cArm = grMetal(N, vec3(tDir, 0.), chromeF0, .048, .16, .99, rig);
            float spine = bell((u + .26) * 4.5);
            float darkCore = bell((u - .22) * 3.8);
            cArm = cArm * (1. - .42 * darkCore) + (pearl * .65 + rig.cKey * .32) * spine * rig.gain;
            cArm += rig.cWarm * .22 * smoothstep(.28, .95, u) * rig.gain;
        } else if (id == 5) {
            // Machined knurled bayonet locking collar
            vec2 colP = hs - vec2(.009, 0.);
            float kn = sin(u * 22.);
            vec3 N = normalize(vec3(perpHs * (u * .92 + kn * .14 * rig.relief), zCyl));
            cArm = grMetal(N, vec3(dirHs, 0.), vec3(.48, .44, .42), .10, .25, .96, rig);
            cArm *= .78 + .22 * kn;
            cArm *= 1. - .38 * bell(colP.x / .0024);
        } else if (id == 6) {
            // Milled anodized obsidian & bronze headshell with twin gold cartridge bolts
            vec2 headP = hs - vec2(.048, 0.);
            float taperW = mix(.0112, .0165, smoothstep(-.030, .014, headP.x));
            float dH = roundBox(headP, vec2(.031, taperW), .0052);
            float bevel = 1. - smoothstep(0., .0045, -dH);
            vec2 gH = normalize(vec2(headP.x / .031, headP.y / taperW));
            vec2 gWorld = dirHs * gH.x + perpHs * gH.y;

            vec3 N = normalize(vec3(gWorld * (bevel * .55 * rig.depth) + perpHs * (u * .18), 1.));
            cArm = grMetal(N, vec3(dirHs, 0.), vec3(.062, .064, .074), .15, .36, .88, rig);

            float edgeHl = grEdgeGlint(-dH - .0015, .0014, px);
            float edgeLit = .25 + .75 * sat(dot(gWorld, rig.lKey.xy));
            cArm += (rig.cWarm * .46 + rig.cKey * .42) * edgeHl * edgeLit * rig.gain;

            // Machined center relief slot & 2 miniature brushed-gold cartridge mounting screws
            float slot = 1. - smoothstep(-px, px, roundBox(headP - vec2(-.004, 0.), vec2(.0115, .0023), .0012));
            cArm = mix(cArm, vec3(.006, .007, .009), slot * .92);

            float dBolt1 = length(headP - vec2(.014, .0072)) - .0029;
            float dBolt2 = length(headP - vec2(.014, -.0072)) - .0029;
            float mBolt = 1. - smoothstep(-px, px, min(dBolt1, dBolt2));
            if (mBolt > 0.) {
                vec3 cBolt = grMetal(vec3(0., 0., 1.), vec3(dirHs, 0.), vec3(.80, .56, .28), .10, .20, .98, rig);
                cArm = mix(cArm, cBolt, mBolt);
            }
        } else if (id == 7) {
            // Curved brushed-chrome finger lift
            vec3 N = normalize(vec3(perpHs * (u * .85), zCyl));
            cArm = grMetal(N, vec3(dirHs, 0.), vec3(.66, .64, .64), .08, .22, .98, rig);
            cArm += pearl * .34 * bell(u * 2.5) * rig.gain;
        } else {
            // Matte copper-bronze moving-coil cartridge nose with refined miniature ruby stylus glint
            vec3 N = normalize(vec3(perpHs * (u * .55) + dirHs * .34, .84));
            cArm = grMetal(N, vec3(dirHs, 0.), vec3(.66, .30, .13), .13, .28, .94, rig);
            float tipGlow = bell(length(hs - vec2(.089, 0.)) / .0038) * trackingActive * rig.lampGain;
            cArm += (rig.cWarm * .95 + pearl * .35) * tipGlow;
        }

        col = mix(col, cArm, armMask);
    }

    // 4. Elevated Pivot Gimbal Turret (sleek dark-champagne machined steel layered over arm root)
    if (rPiv < .052) {
        float mTurret = 1. - smoothstep(-px, px, rPiv - .049);
        if (mTurret > 0.) {
            float angP = atan(dp.y, dp.x);
            vec2 rad = dp / max(1e-5, rPiv);
            vec2 tanDir = vec2(-rad.y, rad.x);

            float knurlRing = smoothstep(.034, .037, rPiv);
            float flutes = sin(angP * 44.);
            float fSlope = cos(angP * 44.);
            float gimbalRing = smoothstep(.020, .022, rPiv) * (1. - knurlRing);
            float capBevel = bell((rPiv - .0205) / .0022);

            vec3 Nt = vec3(0., 0., 1.);
            Nt.xy += rad * (knurlRing * .58 + capBevel * .44) * rig.depth;
            Nt.xy += tanDir * (knurlRing * fSlope * .26 * rig.relief);
            Nt = normalize(Nt);

            vec3 tF0 = mix(vec3(.34, .28, .24), vec3(.09, .094, .106), gimbalRing);
            tF0 = mix(tF0, vec3(.44, .36, .30), (1. - knurlRing) * (1. - gimbalRing));
            vec3 cTur = grMetal(Nt, vec3(tanDir, 0.), tF0, .085, .30, .96, rig);
            cTur *= 1. - knurlRing * .30 * (.5 - .5 * flutes);

            float grooveRing = bell((rPiv - .0348) / .0015);
            cTur *= 1. - .60 * grooveRing;

            float dPin = min(length(a - vec2(0., .028)), length(a - vec2(0., -.028))) - .0042;
            float mPin = 1. - smoothstep(-px, px, dPin);
            cTur = mix(cTur, vec3(.52, .48, .44) * (.45 + .55 * rig.gain), mPin * .85);

            // Crisp directional specular catchlights on turret shoulders
            float tKey = pow(sat(dot(rad, rig.lKey.xy)), 1.5);
            float tWarm = pow(sat(dot(rad, rig.lWarm.xy)), 1.5);
            float tCool = pow(sat(dot(rad, rig.lCool.xy)), 1.8);
            vec3 tSpec = rig.cKey * tKey * .56 + rig.cWarm * tWarm * .52 + rig.cCool * tCool * .26;
            cTur += tSpec * (grEdgeGlint(rPiv - .0362, .0016, px) + .85 * grEdgeGlint(rPiv - .0204, .0015, px)) * rig.gain;

            // Center machined pivot cap jewel screw (r <= 0.0078)
            float jewelMask = 1. - smoothstep(-px, px, rPiv - .0078);
            if (jewelMask > 0.) {
                vec2 jp = dp / .0078;
                vec3 Nj = normalize(vec3(jp * .80, sqrt(max(.1, 1. - dot(jp, jp)))));
                vec3 cJ = grMetal(Nj, vec3(tanDir, 0.), vec3(.72, .68, .65), .06, .12, .99, rig);
                cJ += pearl * .75 * bell(length(jp - rig.lKey.xy * .42) * 3.8) * rig.gain;
                cTur = mix(cTur, cJ, jewelMask);
            }

            col = mix(col, cTur, mTurret);
        }
    }

    return col;
}

vec3 grooveSurface(vec2 p, vec3 bg) {
    vec4 box = params[4];
    float side = min(box.z, box.w);
    if (side <= 1.) return bg;

    vec2 center = box.xy + .5 * box.zw;
    vec2 q = (p - center) / side;

    // Early exit outside plinth + outer soft shadow footprint (no geometry outside case).
    if (max(abs(q.x), abs(q.y)) > .60) return bg;

    float diskAngle = params[120].x;
    float angularVel = params[120].y;
    float needleLift = sat(params[120].z);
    float musicEnergy = sat(params[120].w);
    float playing = state.z;
    float spinActive = max(sat(playing), smoothstep(.08, .8, abs(angularVel)));
    float progress = state.x;

    grRig rig;
    rig.relief = clamp(params[121].x, 0., 2.);
    rig.grooveDef = clamp(params[121].y, 0., 2.);
    rig.lampGain = clamp(params[121].z, 0., 2.);
    rig.wear = clamp(params[121].w, 0., 2.);

    vec3 warmLamp = params[122].rgb;
    rig.gain = clamp(params[122].w, 0., 2.5);
    vec3 coolLamp = params[123].rgb;
    rig.bleed = clamp(params[123].w, 0., 2.);
    if (params[137].z > .5) rig.bleed *= clamp(params[65].z, 0., 2.);

    float yaw = params[124].x;
    float elev = params[124].y <= .001 ? .78 : clamp(params[124].y, .20, 1.45);
    rig.rough = clamp(params[124].z <= .001 ? 1. : params[124].z, .15, 2.5);
    rig.depth = clamp(params[124].w, 0., 2.5);
    rig.px = 1. / side;

    // 3-point coherent studio light rig rotating smoothly with light yaw & elevation
    float ce = cos(elev), se = sin(elev);
    float azK = yaw - 2.28; // Upper-left studio softbox key
    float azW = yaw + 1.08; // Lower-right / bottom warm copper rim bounce
    float azC = yaw - .58;  // Upper-right cool silver-ice fill kick
    rig.lKey = normalize(vec3(cos(azK) * ce, sin(azK) * ce, se));
    rig.lWarm = normalize(vec3(cos(azW) * cos(elev * .62), sin(azW) * cos(elev * .62), sin(elev * .62)));
    rig.lCool = normalize(vec3(cos(azC) * cos(elev * .74), sin(azC) * cos(elev * .74), sin(elev * .74)));

    rig.cKey = mix(pearl, warmLamp, .30);
    rig.cWarm = warmLamp * (.45 + .55 * rig.lampGain);
    rig.cCool = coolLamp * (.55 + .45 * rig.lampGain);

    // Subtle album art ambient reflection color (cheap 2-tap sample only inside deck footprint)
    rig.artTint = .5 * (printAt(0, vec2(.32, .35)) + printAt(0, vec2(.68, .64)));

    // 1. Dark milled aluminum plinth & clean soft shadow around case (strictly shadow outside plinth)
    float dPlinth = roundBox(q, vec2(.490), .056);
    vec2 lxy = rig.lKey.xy / max(.38, rig.lKey.z);
    float dCaseSh = roundBox(q + lxy * (.018 * rig.depth), vec2(.490), .056);

    float castSh = bell(max(dCaseSh, 0.) / (.042 + .018 * rig.depth));
    float contactSh = bell(max(dPlinth, 0.) / .012);
    vec3 c = bg * (1. - .56 * castSh - .34 * contactSh);

    float plinthMask = 1. - smoothstep(-rig.px, rig.px, dPlinth);
    if (plinthMask <= 0.) return c;

    vec2 rc = vec2(-.015, .012);
    vec2 pPiv = vec2(.372, -.340);

    vec3 deck = grPlinth(q, dPlinth, rc, rig);

    // 2. Corner hardware assemblies on plinth
    deck = grVuMeter(q, deck, params[127].xy, musicEnergy, rig);
    deck = grCornerKnob(q, deck, spinActive, rig);
    deck = grStrobeTower(q, deck, spinActive, rig);

    // 3. Heavy machined platter, strobe markings, rubber mat, vinyl record, rotating label & weight
    deck = grPlatterAndRecord(q, deck, rc, diskAngle, spinActive, rig);

    // 4. Articulated tonearm realistic contact & cast shadow across plinth + vinyl + label
    vec2 pose = grArmPose(progress, needleLift);
    float armAngle = pose.x;
    float lift = pose.y;
    float armSh = grArmShadow(q, pPiv, armAngle, lift, rig);
    deck *= 1. - armSh;

    // 5. Articulated tonearm hardware composited cleanly above its shadow
    deck = grTonearm(q, deck, pPiv, armAngle, lift, playing, rig);

    return mix(c, deck, plinthMask);
}

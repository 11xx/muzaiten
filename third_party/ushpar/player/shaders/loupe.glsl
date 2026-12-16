// Physical crystal magnifier and machined dark-graphite knob layer (params[122..124], [140..156]).
const float lpPi = 3.14159265, lpTau = 6.28318531;
struct lpRig { vec3 lKey, lFill, cKey, cFill; float yaw, rough, gain; };

float lpFin(float v, float fb) { return (isnan(v) || isinf(v)) ? fb : v; }
float lpPow(float b, float e) { return b > 1e-5 ? pow(b, e) : 0.; }
int lpCnt(float v) { return (isnan(v) || isinf(v) || v < .5) ? 0 : (v >= 4. ? 4 : int(v + .5)); }
bool lpOk(vec4 p) { return !(isnan(p.x) || isinf(p.x) || isnan(p.y) || isinf(p.y) || isnan(p.z) || isinf(p.z) || p.z <= 1.); }
float lpRad(float d) { return clamp(.5 * d, .5, max(max(lpFin(size.x, 1920.), lpFin(size.y, 1080.)), 64.) * 2.); }

lpRig lpLightRig() {
    lpRig r;
    float ki = lpFin(params[122].w, 0.), el = .6632;
    if (ki > 1e-4) {
        r.gain = clamp(ki, 0., 2.);
        float sk = clamp(lpFin(params[123].w, 1.), 0., 2.);
        vec3 rk = max(vec3(0.), vec3(lpFin(params[122].x, 0.), lpFin(params[122].y, 0.), lpFin(params[122].z, 0.)));
        vec3 rf = max(vec3(0.), vec3(lpFin(params[123].x, 0.), lpFin(params[123].y, 0.), lpFin(params[123].z, 0.)));
        r.cKey = max(vec3(0.), mix(vec3(dot(rk, vec3(.2126, .7152, .0722))), rk, sk)) * r.gain;
        r.cFill = max(vec3(0.), mix(vec3(dot(rf, vec3(.2126, .7152, .0722))), rf, sk)) * r.gain;
        r.yaw = clamp(lpFin(params[124].x, 0.), -lpTau, lpTau);
        float er = lpFin(params[124].y, .6632), rr = lpFin(params[124].z, 1.);
        el = clamp(er > 1e-4 ? er : .6632, .25, 1.35);
        r.rough = clamp(rr > 1e-4 ? rr : 1., .25, 2.);
    } else {
        r.cKey = vec3(1., .58, .26); r.cFill = vec3(.24, .58, .88); r.yaw = 0.; r.rough = 1.; r.gain = 1.;
    }
    float az = -2.25 + r.yaw;
    r.lKey = normalize(vec3(cos(az) * cos(el), sin(az) * cos(el), sin(el)));
    r.lFill = normalize(vec3(-r.lKey.x * .85, -r.lKey.y * .65, max(.35, r.lKey.z * .85)));
    return r;
}

float lpDomeScale(float r2, float mag) {
    float m = clamp(lpFin(mag, 0.), 0., 2.);
    if (m <= 1e-5 || r2 >= 1.) return 1.;
    float eta = 1. / (1. + .55 * m);
    return eta / max(eta, eta * r2 + sqrt(max(0., 1. - r2)) * sqrt(max(0., 1. - eta * eta * r2)));
}

vec2 loupePoint(vec2 p) {
    int nc = lpCnt(params[140].x);
    if (nc == 0) return p;
    vec2 wp = p;
    bool hit = false;
    for (int i = nc - 1; i >= 0; --i) {
        vec4 p0 = params[141 + i * 2];
        if (!lpOk(p0)) continue;
        float rad = lpRad(p0.z);
        vec2 d = wp - p0.xy;
        float r2 = dot(d, d) / (rad * rad);
        if (r2 < 1.) {
            float k = lpDomeScale(r2, p0.w);
            if (k < 1.) { wp = p0.xy + d * k; hit = true; }
        }
    }
    if (hit && lpFin(size.x, 0.) > 1. && lpFin(size.y, 0.) > 1.) wp = clamp(wp, vec2(.5), size - vec2(.5));
    return wp;
}

vec3 lpCrystal(vec2 p, vec3 bg, vec4 p0, vec4 p1, lpRig rig) {
    if (!lpOk(p0)) return bg;
    float rad = lpRad(p0.z);
    vec2 q = (p - p0.xy) / rad;
    float r2 = dot(q, q);
    if (r2 >= 1.18 * 1.18) return bg;
    float r = sqrt(r2), rimG = clamp(lpFin(p1.x, 0.), 0., 2.), dispG = clamp(lpFin(p1.y, 0.), 0., 2.), tintG = clamp(lpFin(p1.z, 0.), 0., 2.);
    vec2 uDir = r > 1e-4 ? q / r : vec2(0., -1.);
    float sd = sat(1. - max(0., r - 1.) / .16);
    vec3 outC = bg * (1. - .42 * sd * sd * (.45 + .55 * sat(dot(uDir, -rig.lKey.xy))));
    outC += mix(rig.cFill, rig.cKey, sat(.5 + .5 * dot(uDir, rig.lKey.xy))) * (.045 * bell((r - 1.02) * 14.) * (1. - smoothstep(1.09, 1.18, r)) * rimG);
    if ((r - 1.) * rad > .85) return outC;

    float rc = min(r, 1.), nz = sqrt(max(0., 1. - rc * rc));
    vec3 N = vec3(q / max(1., r), nz);
    float fres = .045 + .955 * pow5(1. - nz);
    vec3 glass = bg * mix(vec3(1.), vec3(1.05, 1.02, .98), .5 * tintG) * (.94 + .09 * nz - .14 * bell((rc - .86) * 9.)) * (1. - .36 * fres);
    vec3 R = vec3(2. * nz * N.x, 2. * nz * N.y, 2. * nz * nz - 1.);
    float rk = max(0., dot(R, rig.lKey)), rf = max(0., dot(R, rig.lFill));
    float specK = lpPow(rk, 38. / rig.rough) * .65 + lpPow(rk, 6.) * .08, specF = lpPow(rf, 16. / rig.rough) * .22;
    vec2 kH = normalize(rig.lKey.xy);
    float qu = dot(q, vec2(-kH.y, kH.x)), qv = dot(q, kH);
    float cres = bell((qv - .72 + .42 * qu * qu) * 16.) * bell(qu * 2.3) * (.30 + .70 * fres);
    glass += vec3(1., .95, .88) * rig.gain * (specK * (.35 + .65 * fres) + cres * .50) + rig.cKey * (.06 * fres + .20 * specK * tintG) + rig.cFill * (specF * (.3 + .7 * fres));

    float oRim = peak((rc - .968) * 58.), iRim = peak((rc - .905) * 34.), rm = sat(.5 + .5 * dot(q, rig.lKey.xy));
    glass += mix(rig.cFill, rig.cKey, rm) * rimG * (.38 * oRim + .12 * iRim) + vec3(1., .94, .86) * rimG * oRim * (.24 + .36 * rm);
    float ez = dispG * smoothstep(.74, .98, rc);
    glass += ez * (vec3(1.05, .34, .05) * .26 * peak((rc - .958) * 44.) * (.35 + .65 * rm) + vec3(.08, .58, 1.05) * .24 * peak((rc - .922) * 40.) * (1. - .65 * rm));
    return mix(outC, glass, smoothstep(-.75, .75, (1. - r) * rad));
}

vec3 lpKnob(vec2 p, vec3 bg, vec4 p0, vec4 p1, lpRig rig) {
    if (!lpOk(p0)) return bg;
    float rad = lpRad(p0.z);
    vec2 q = (p - p0.xy) / rad;
    float r2 = dot(q, q);
    if (r2 >= 1.42 * 1.42) return bg;
    float r = sqrt(r2), ang01 = sat(lpFin(p0.w, .5)), brush = clamp(lpFin(p1.x, 0.), 0., 2.), hov = sat(lpFin(p1.y, 0.)), prs = sat(lpFin(p1.z, 0.));
    float theta = (-1.25 + 1.5 * ang01) * lpPi, phi = atan(q.y, q.x), rel = phi + .5 * lpPi;
    if (rel > lpPi) rel -= lpTau;
    if (rel < -lpPi) rel += lpTau;
    float arcT = (rel + .75 * lpPi) / (1.5 * lpPi);
    vec2 dir = vec2(cos(theta), sin(theta)), perp = vec2(-dir.y, dir.x);
    vec3 warmC = mix(vec3(1., .44, .12), rig.cKey, .45);

    float sh = 1. - smoothstep(.94, 1.26, length(q + rig.lKey.xy * .09));
    vec3 col = bg * (1. - (.62 - .10 * prs) * sh * sh);
    float act = (1. - smoothstep(.73 * lpPi, .78 * lpPi, abs(rel))) * (1. - smoothstep(ang01 - .06, ang01 + .03, arcT));
    col += warmC * bell((r - 1.04) * 6.5) * (1. - smoothstep(1.24, 1.42, r)) * (.045 + .065 * act + .09 * hov + .14 * prs);
    if (abs(rel) <= .75 * lpPi) {
        float trkM = 1. - smoothstep(.008, .028 + 1. / rad, abs(r - 1.15));
        col = mix(col, mix(vec3(.06, .065, .075), warmC * (.65 + .35 * hov + .45 * prs), 1. - smoothstep(ang01 - .005, ang01 + .015, arcT)), trkM * .85);
    }
    float idx = clamp(floor(arcT * 10. + .5), 0., 10.), maj = (idx < .5 || abs(idx - 5.) < .5 || idx > 9.5) ? 1. : 0.;
    float tHw = max(.75, (.018 + .009 * maj) * rad), rOut = 1.29 + .06 * maj;
    float tM = (1. - smoothstep(tHw - .6, tHw + .6, abs(rel - (-.75 + .15 * idx) * lpPi) * r * rad)) * smoothstep(1.16, 1.20, r) * (1. - smoothstep(rOut - .02, rOut + .02, r));
    if (tM > .001) {
        vec3 litC = mix(warmC, vec3(1., .94, .84), .45) * (.95 + .35 * hov + .45 * prs);
        col = mix(col, mix(vec3(.22, .24, .28), litC, idx * .1 <= ang01 + .005 ? 1. : 0.), tM);
    }
    if ((r - 1.) * rad > .85) return col;

    vec2 uR = r > 1e-4 ? q / r : vec2(0., -1.);
    float bc = abs(cos(phi - (-2.25 + rig.yaw))), bfly = bc * bc * bc, sPow, sGain;
    vec3 N, alb;
    if (r >= .90) {
        float kn = .5 + .5 * cos(42. * (phi - theta)) * smoothstep(10., 26., rad);
        N = normalize(vec3(uR * (.78 + .12 * kn), .52)); alb = vec3(.022, .024, .028) * (.78 + .44 * kn); sPow = 18. / rig.rough; sGain = .18;
    } else if (r >= .79) {
        float bt = (r - .79) / .11;
        N = normalize(vec3(uR * (.30 + .42 * bt), .84 - .16 * bt)); alb = vec3(.055, .060, .068); sPow = 42. / rig.rough; sGain = .62;
    } else {
        N = normalize(vec3(q * (.14 - .06 * prs), .985));
        float bMod = 1. + brush * (.32 * bfly + .07 * (.5 * sin(r * min(96., rad * 1.4))));
        alb = vec3(.028, .031, .036) * (.88 + .18 * (1. - r)) * bMod; sPow = 18. / rig.rough; sGain = .16 + .14 * brush * bfly;
    }
    float nlK = max(0., dot(N, rig.lKey)), nlF = max(0., dot(N, rig.lFill));
    float nhK = max(0., dot(N, normalize(rig.lKey + vec3(0., 0., 1.)))), nhF = max(0., dot(N, normalize(rig.lFill + vec3(0., 0., 1.))));
    float bev = (bell((r - .80) * 38.) * .26 + bell((r - .90) * 34.) * .18) * (.45 + .55 * nlK + .45 * hov + .55 * prs);
    vec3 met = alb * (.28 + .95 * nlK * rig.cKey + .55 * nlF * rig.cFill) + (rig.cKey * lpPow(nhK, sPow) + rig.cFill * .45 * lpPow(nhF, sPow)) * sGain * (1. + .25 * hov);
    met += mix(vec3(.85, .88, .94), warmC, .35 + .35 * prs) * bev + warmC * (.08 + .92 * pow5(1. - max(0., N.z))) * (.045 + .08 * hov + .12 * prs);

    float proj = dot(q, dir), dInd = length(vec2(proj - clamp(proj, .24, .72), abs(dot(q, perp)))) * rad, iHw = max(1.1, .048 * rad);
    met *= 1. - .72 * (1. - smoothstep(iHw + .4, iHw + 2., dInd));
    met = mix(met, mix(vec3(1., .94, .84), warmC, .32 + .38 * prs) * (.95 + .35 * hov + .45 * prs), 1. - smoothstep(iHw - .65, iHw + .65, dInd));
    return mix(col, met, smoothstep(-.75, .75, (1. - r) * rad));
}

vec3 loupeShade(vec2 p, vec3 bg) {
    int nc = lpCnt(params[140].x), nk = lpCnt(params[140].y);
    if (nc == 0 && nk == 0) return bg;
    lpRig rig = lpLightRig();
    vec3 c = bg;
    for (int i = 0; i < nc; ++i) c = lpCrystal(p, c, params[141 + i * 2], params[141 + i * 2 + 1], rig);
    for (int i = 0; i < nk; ++i) c = lpKnob(p, c, params[149 + i * 2], params[149 + i * 2 + 1], rig);
    return c;
}

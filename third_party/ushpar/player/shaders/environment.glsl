layout(location=0) out vec4 frag;
#define size params[0].xy
#define unitPx params[0].z
#define clockTime params[0].w
#define state params[1]
#ifdef GW_SINGLE_STYLE
#define experience float(GW_SINGLE_STYLE)
#else
#define experience state.w
#endif
#define field params[2]
#define rule params[3]
#define playBox params[5]
#define lineY params[8].x
#define lens params[18]
const vec3 copper=vec3(1.,.246,.043);
const vec3 ice=vec3(.039,.574,.805);
const vec3 pearl=vec3(1.,.921,.818);
float sat(float v){return clamp(v,0.,1.);}
float sq(float v){return v*v;}
float bell(float v){return exp2(-v*v);}
float peak(float v){return 1./(1.+v*v);}
float pow5(float v){return v*v*v*v*v;}
vec3 colorAt(float x) {
    float t=smoothstep(-.036,.063,(x-lens.x)/size.x);
    if(params[137].z==0.)return mix(copper,ice,t);
    vec3 lamp=mix(params[122].rgb,params[123].rgb,t);
    return max(vec3(0.),mix(vec3(dot(lamp,vec3(.2126,.7152,.0722))),lamp,params[123].w))*params[122].w;
}
vec3 softbox(vec3 R,float x){
    vec3 lamp=colorAt(x);
    if(params[137].z>0.){
        float a=params[124].x;
        R.xy=mat2(cos(a),sin(a),-sin(a),cos(a))*R.xy;
        R.y+=.32*(params[124].y-.663225);
        R.xy*=1.25-.25*params[124].z;
    }
    float key=bell((R.y+.81)*18.)*(.18+.82*bell(R.x*1.9));
    float strip=bell((R.x+.75)*34.)*bell((R.y+.33)*3.);
    float kick=bell((R.y-.63)*37.)*bell((R.x-.4)*2.);
    return lamp*(.065+.9*bell((R.x-.8)*6.)+.43*bell((R.y+.29)*15.))+
           pearl*(key*5.+strip*9.+kick*3.);
}
float roundBox(vec2 p, vec2 b,float r){
    vec2 d=abs(p)-b+r;
    return min(max(d.x,d.y),0.)+length(max(d,0.))-r;
}
vec3 ink(vec2 p){
    vec2 q=p/size;
    float t=clockTime;
    float a=q.y+.09*sin(8.*q.x+t*.4)+.048*sin(15.*q.x-4.*q.y-.6*t);
    float b=abs(sin(8.*a+.8*sin(6.*q.x-15.*q.y+t*.2)));
    float c=sin(12.*q.x+11.*q.y+t*.13);
    float hem = .42*peak(24.*b)+.54*peak(4.2*b)+.26*peak(7.*(c+.8));
    float corners=.22+.78*sat(sq(2.*q.x-1.)+sq(2.*q.y-1.));
    vec3 tint=mix(vec3(.00035,.0012,.0019),vec3(.025,.053,.077),corners*hem*hem);
    return tint*(.42+.58*sq(c))+.00024*colorAt(p.x);
}

#include "aurora.glsl"
#include "fins.glsl"
// Trace through both boundaries of a solid sphere. The virtual sheet sits close
// behind the rear surface. The same transformed fin field is used on both sides.
vec3 lensShade(vec2 p,vec3 bg){
    float radius=max(.1,lens.z);
    vec2 q=(p-lens.xy)/radius;
    float r=length(q);
    if(r>=1.01)return bg;
    vec3 n=vec3(q,sqrt(max(0.,1.-dot(q,q))));
    vec3 I=vec3(0,0,-1), T=refract(I,n,1./1.26);
    vec3 exitPoint=n-2.*dot(n,T)*T;
    vec3 ray=refract(T,-exitPoint,1.26);
    vec2 image=exitPoint.xy+ray.xy*((1.02+exitPoint.z)/max(.51,-ray.z));
    // Roll the rim toward a positive radial magnification before the caustic fold.
    image=mix(image,q*(.52-.08*r*r),smoothstep(.35,.96,r));
    float held=lens.w*params[67].y;
    vec2 tilt=clamp((params[66].xy-lens.xy)/radius,vec2(-1.),vec2(1.));
    float hover=params[66].z==12.?params[67].x*bell(length(tilt)*1.32):0.;
    vec2 samplePt=lens.xy+radius*mix(q,image,min(1.22,params[65].w*(.79+.105*held)));
    vec3 base=finsAt(samplePt,ink(samplePt));
    float F=.047+.953*pow5(1.-n.z);
    float ring=peak((r-.966)*87.);
    float halo=peak((r-.849)*22.);
    vec3 rim=mix(copper,ice,.45+.45*q.x);
    vec3 R=reflect(I,n);
    vec3 highlight=softbox(R+vec3(tilt*(.11*hover+.18*held),0.),p.x);
    float soft=bell((q.y+.87-.48*q.x*q.x)*28.)*bell((q.x+.1)*1.87);
    vec3 glass=base*(1.-F)*vec3(1.14,1.04,.99)+highlight*(F*.84+.003)+rim*(.42*ring+.009*halo)+pearl*soft*.34;
    glass+=rim*.23*bell((r-.924)*41.)*pow(abs(q.x),4.);
    glass+=vec3(1.32,.52,.05)*peak((q.x+.55)*50.)*bell((q.y+.67)*20.);
    glass*=.61+.39*smoothstep(.72,.82,r)+.49*bell(r*.93);
    glass+=pearl*peak((r-.954)*120.)*bell(3.*(q.x-.32));
    glass+=rim*.124*bell((q.y-.91)*9.)+pearl*bell((q.x-.55)*31.)*bell((q.y+.65)*20.);
    glass+=pearl*(hover+.8*held)*ring*bell(2.8*length(q-tilt));
    glass+=rim*held*halo*.35;
    glass += pearl*peak((r-.997)*114.)*(.12+.34*abs(q.y));
    float a=smoothstep(-1.,1.,(1.-r)*radius);
    return mix(bg,glass,a);
}

// The two exposed interfaces of a dielectric sphere form a fold in the bundle
// of exiting rays. Sample its meridian in the incident light's coordinate frame.
// Each node stores a radius, flux coefficient, axial position and tangent.
float projectedFold(vec3 hit,vec3 L,float spread,int table){
    L=normalize(L);
    float h=dot(hit,L);
    float focus=params[table].z;
    float radial=length(cross(hit,L));
    if(h<.975||h>focus+.35||radial>.52)return 0.;
    float at=19.*sqrt(sat((focus-h)/(focus-.99)));
    int j=min(18,int(at));
    float t=at-float(j);
    vec4 a=params[table+j],b=params[table+j+1];
    float radius=mix(a.x,b.x,t*t*(3.-2.*t))+t*(1.-t)*((1.-t)*a.w-t*b.w);
    float flux=mix(a.y,b.y,t);
    float x=radius-radial;
    // Integrate the inverse square root over a finite luminous strip.
    float area=(sqrt(max(0.,x+spread))-sqrt(max(0.,x-spread)))/spread;
    float fold=flux*area/max(.028,radial);
    float core=bell(radial/max(.018,spread*2.))*peak(5.4*(focus-h))*7.4;
    return min(27.,L.y*(fold+core))*smoothstep(.975,1.,h)*(1.-smoothstep(focus+.04,focus+.35,h));
}
float poolFlux(vec2 ground,float phase,int table,float width){
    float rho=length(ground);
    if(rho>=2.4||rho<.24)return 0.;
    vec2 q=ground;
    float h=.038*sin(9.*q.x-4.*q.y+phase)+.048*sin(4.*q.x+4.*q.y-phase);
    h+=.015*cos(21.*q.x+9.*q.y-phase*.5);
    float angle=atan(q.y,q.x+.001);
    vec3 point=vec3(q.x,1.+h,q.y);
    // Integrate the visible arc of a radial strip source around the azimuth
    // of the receiver. The falloff accounts for flagging on the studio lights.
    float ca=0.;
    float tilt=1.12+.13*cos(3.*angle-.24*phase)+.071*sin(7.*angle+.4*phase);
    for(int j=-2;j<=2;j++){
        float z=angle+float(j)*.054;
        vec3 light=vec3(tilt*cos(z),1.,tilt*sin(z));
        ca+=projectedFold(point,light,width,table);
    }
    float a=sin(angle*4.+.55*sin(angle*11.)+.12*phase);
    float lamp=.05+.95*pow(abs(a),5.);
    return .008*ca*lamp;
}
#include "water.glsl"
#include "objects.glsl"

vec3 environmentAt(vec2 p){
    vec2 uv=p/size;
    vec3 c=ink(p);
    if(experience>2.5){
        c=auroraSky(p,c);
        float key=sat(.5+.5*(params[124].x/3.14159)+uv.x-.5);
        vec3 rig=mix(params[122].rgb,params[123].rgb,key);
        return c*(.87+.34*rig)*params[122].w;
    }
    if(experience==2.){
        float band=bell(2.8*(uv.y-.23+.25*(uv.x-.58)));
        vec3 warm=params[122].rgb;
        vec3 cold=params[123].rgb;
        vec2 halfCase=.5*params[4].zw;
        vec2 loc=p-params[4].xy-halfCase;
        float halo=bell(max(0.,roundBox(loc,halfCase,unitPx*23.))/(110.*unitPx));
        vec3 steel=mix(vec3(.0055,.006,.007),vec3(.021,.023,.026),band);
        float grain=fract(52.982*(fract(dot(p,vec2(.06711,.00584)))));
        steel*=.943+.114*grain+.021*sin(p.y*1.855);
        steel+=(.061*halo*warm+.021*band*cold)*params[122].w;
        steel+=.014*warm*bell((uv.x-.54)*6.)*bell((uv.y-.21)*4.);
        float vignette=1.-.34*sat(dot(uv-.5,uv-.5)*2.);
        steel*=vignette*(1.-.57*smoothstep(.64,.88,uv.y));
        return steel;
    }
    if(experience<.5){
        c=reflectedFloor(p,c);
        c=finsAt(p,c);
    }else{
        vec3 a=printAt(0,vec2(.34,.30));
        vec3 b=printAt(0,vec2(.76,.49));
        vec3 d=printAt(0,vec2(.54,.68));
        vec2 q=(p-params[4].xy)/params[4].zw-.5;
        vec3 light=mix(mix(a,b,sat(.55+q.x*.54)),d,sat(q.y+.38));
        float edge=exp2(-1.5*dot(q,q));
        float shafts=bell(4.3*(uv.y+.4*uv.x-.3+.03*sin(5.*uv.x+clockTime)));
        c=c*.46+light*params[65].z*(.013+.21*edge+.047*shafts);
        c+=pearl*.005*shafts;
    }
    return c;
}

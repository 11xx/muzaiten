#version 450
#extension GL_GOOGLE_include_directive : require
#include "bindings.glsl"

layout(location=0) out vec4 frag;
#define size params[0].xy
#define unitPx params[0].z
#define clockTime params[0].w
#define state params[1]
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
    return mix(copper,ice,smoothstep(-.036,.063,(x-lens.x)/size.x));
}
vec3 softbox(vec3 R,float x){
    vec3 lamp=colorAt(x);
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
vec3 pool(vec2 ground,float phase,int table,float width){
    float rho=length(ground);
    if(rho>=2.4||rho<.24)return vec3(0.);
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
    vec3 warmth=table==24?mix(copper,ice,.28+.16*q.x):vec3(1.,.216,.012);
    return warmth*(.008*ca*lamp);
}
#include "water.glsl"
#include "objects.glsl"
vec3 score(vec2 p,vec3 c){
    float s=unitPx,dy=p.y-rule.y-.5*rule.w;
    vec2 loc=(p-rule.xy)/rule.zw;
    if(loc.x<0.||loc.x>1.||abs(dy)>7.*s)return c;
    if (state.w>.5) {
        float stroke=1.-smoothstep(-.65,.65,abs(dy)-1.4*s);
        return mix(c,mix(vec3(.11,.10,.096),pearl,step(loc.x,state.x)),stroke);
    }
    if(params[66].z==12. && lens.w<.5){
        float dx=p.x-clamp(params[66].x,rule.x,rule.x+rule.z);
        c+=pearl*params[67].x*(.58*bell(dx/(1.2*unitPx))+.1*bell(dx/(5.*unitPx)));
    }
    float tick=abs(fract(loc.x*160.+.5)-.5)*rule.z/160.;
    float tall=4.+1.5*cos(loc.x*201.062);
    float mask=(1.-smoothstep(.15,1.05,tick))*(1.-smoothstep(-.4,.6,abs(dy)-tall*s));
    return c+mix(vec3(.45,.52,.56),vec3(1.,.6,.21),step(loc.x,state.x))*(mask+.08*bell(dy/s));
}

void main(){
    vec2 p=gl_FragCoord.xy;
    vec2 uv=p/size;
    vec3 c=ink(p);
    if(state.w<.5){
        c=reflectedFloor(p,c);
        c=finsAt(p,c);
        c=lensShade(p,c);
        float x=p.x-lens.x;
        float ray=step(lens.y-lens.z-4.*unitPx,p.y)*step(p.y,rule.y+rule.w);
        c+=(vec3(3.,1.35,.48)*bell(x/(1.65*unitPx))+.4*copper*peak(x/(6.*unitPx)))*ray;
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
    c=score(p,c);
    if(params[22].x<.5){
        float d=length(p-playBox.xy-.5*playBox.zw)-.5*playBox.z;
        c=mix(c,vec3(.079,.082,.092),1.-smoothstep(-.6,.6,d));
    }else if(state.w<.5)c=playGlass(p,c);
    else{
        float radius=playBox.z*.5;
        float d=length(p-playBox.xy-.5*playBox.zw)-radius;
        c+=pearl*.12*peak(d/(9.*unitPx));
        c=mix(c,pearl*(.79+.13*sat((p.y-playBox.y)/playBox.w)),1.-smoothstep(-.7,.7,d));
        float knob=length(p-vec2(lens.x,rule.y+rule.w*.5));
        c+=pearl*.21*peak(knob/(9.*unitPx));
        c=mix(c,pearl,1.-smoothstep(-.7,.7,knob-8.*unitPx));
    }
    if (params[17].x>0.) c=sleeve(p,c,params[4],0);
    else {
        vec4 b=params[4];
        vec2 d=(p-b.xy)/b.zw-.5;
        float r=length(d);
        if(r<.477){
            c=mix(vec3(.022,.027,.031),vec3(.08,.096,.118),sq(sin(atan(d.x,d.y+.0001)+.52)));
            c*=.94+.06*cos(351.*r);
            if(r<.16)c=copper*.43;
            if(r<.031)c=vec3(.002);
        }
    }
    int dragged=int(params[9].z);
    for(int k=0;k<int(params[8].z);k++){
        if(k+1!=dragged)c=sleeve(p,c,params[10+k],k+1);
    }
    if(dragged>0){
        vec4 origin=params[9+dragged];
        float cut=roundBox(p-origin.xy-.5*origin.zw,.5*origin.zw,.09*origin.z);
        c+=pearl*.20*bell(cut/max(1.,unitPx));
        vec4 gap=params[21];
        if(gap.z>0.){
            float x=gap.x+step(float(dragged),params[9].w)*gap.z-4.*unitPx;
            float z=clamp(p.y,gap.y+7.*unitPx,gap.y+gap.w-18.*unitPx);
            float dx=length(p-vec2(x,z));
            c+=vec3(1.,.48,.18)*(.31*peak(dx/(5.*unitPx))+1.32*bell(dx/(1.75*unitPx)));
        }
    }
    c=volumeGlass(p,c);
    for(int k=15;k<=16;k++){
        vec4 b=params[k];
        if(b.z>0.){
            float d=roundBox(p-b.xy-.5*b.zw,b.zw*.5,9.*unitPx);
            if(k==16)c+=vec3(.94,.55,.19)*bell(d/(1.35*unitPx));
            else if(b.z<.5*size.x&&params[66].z!=9.&&params[66].z!=5.&&params[66].z!=13.){
                vec2 local=(p-b.xy-.5*b.zw)/max(vec2(1.),b.zw);
                float strength=params[67].x;
                float press=params[67].y;
                vec3 lamp=mix(pearl,colorAt(p.x),.54);
                c+=lamp*strength*(.113*bell(4.*length(local-vec2(0,.18)))+.21*bell((length(local)-.39)*33.)*sat(local.y+.24));
                c+=lamp*press*.19*bell(2.8*length(local));
            }
        }
    }
    c=sqrt(max(vec3(0.),min(c,vec3(.65))+.35*(1.-exp(-max(c-.65,0.)/.35))));
    vec4 txt=textureLod(letters,uv,0.);
    c=c*(1.-txt.a)+txt.rgb;
    if(dragged>0){
        vec4 rect=params[9+dragged];rect.xy+=params[9].xy;
        float d=roundBox(p-rect.xy-.5*rect.zw-vec2(0.,4.)*unitPx,.5*rect.zw,.09*rect.z);
        c*=1.-.70*bell(max(d,0.)/(11.*unitPx));
        c=sqrt(max(sleeve(p,c*c,rect,dragged),0.));
    }
    frag=vec4(c,1.);
}

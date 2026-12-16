#version 450
#extension GL_GOOGLE_include_directive : require
#include "bindings.glsl"

#ifdef GW_RESOLVE
layout(set=2,binding=2) uniform sampler2D lowerScene;
#endif
#include "environment.glsl"
#include "groove.glsl"
#include "orbit.glsl"
#include "instrument.glsl"
#if !defined(GW_SINGLE_LOUPE) || GW_SINGLE_LOUPE
#include "loupe.glsl"
#endif
vec3 score(vec2 p,vec3 c){
    float s=unitPx,dy=p.y-rule.y-.5*rule.w;
    vec2 loc=(p-rule.xy)/rule.zw;
    if(loc.x<0.||loc.x>1.||abs(dy)>7.*s)return c;
    if (experience>.5) {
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
#if !defined(GW_SINGLE_LOUPE) || GW_SINGLE_LOUPE
    if(params[140].x>.5)p=loupePoint(p);
#endif
    vec2 uv=p/size;
#ifdef GW_RESOLVE
    vec3 c=textureLod(lowerScene,uv,0.).rgb;
#else
    vec3 c=environmentAt(p);
#endif
    if(experience<.5){
        c=lensShade(p,c);
        float x=p.x-lens.x;
        float ray=step(lens.y-lens.z-4.*unitPx,p.y)*step(p.y,rule.y+rule.w);
        c+=(vec3(3.,1.35,.48)*bell(x/(1.65*unitPx))+.4*copper*peak(x/(6.*unitPx)))*ray;
    }
    if(experience>2.5){
        c=orbitAround(p,c);
        vec2 a=p-params[138].xy-.5*params[138].zw;
        vec2 b=p-params[139].xy-.5*params[139].zw;
        vec2 reach=vec2(min(.44*size.x,490.*unitPx),66.*unitPx);
        a/=reach;
        b/=reach;
        float veil=max(bell(a.x*a.x)*bell(a.y),bell(b.x*b.x)*bell(b.y));
        c*=1.-.96*veil;
        float safe=1.-smoothstep(0.,.145,uv.y);
        float ends=smoothstep(.22,.47,abs(uv.x-.5));
        float rail=bell((p.y-rule.y-22.*unitPx)/(56.*unitPx));
        c*=1.-.84*ends*max(safe,rail);
    }
    if(experience==2.) c=grooveSurface(inCover(p),c);
    else if (params[17].x>0.) c=sleeve(inCover(p),c,params[4],0);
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
    p=gl_FragCoord.xy;
    uv=p/size;
#if !defined(GW_SINGLE_LOUPE) || GW_SINGLE_LOUPE
    if(params[140].x+params[140].y>.5)c=loupeShade(p,c);
#endif
    c=score(p,c);
    if(params[22].x<.5){
        float d=length(p-playBox.xy-.5*playBox.zw)-.5*playBox.z;
        c=mix(c,vec3(.079,.082,.092),1.-smoothstep(-.6,.6,d));
    }else if(params[136].w>=.5) {
        c=instrumentFace(p,c,playBox,params[136].w,objectHover(9.),objectPress(9.),params[67].z,params[66].xy);
    }else if(experience<.5 || experience>=1.5) c=playGlass(p,c);
    else {
        float radius=playBox.z*.5;
        float d=length(p-playBox.xy-.5*playBox.zw)-radius;
        c+=pearl*.12*peak(d/(9.*unitPx));
        c=mix(c,pearl*(.79+.13*sat((p.y-playBox.y)/playBox.w)),1.-smoothstep(-.7,.7,d));
    }
    if(experience>.5) {
        float knob=length(p-vec2(lens.x,rule.y+rule.w*.5));
        c+=pearl*.21*peak(knob/(9.*unitPx));
        c=mix(c,pearl,1.-smoothstep(-.7,.7,knob-8.*unitPx));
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

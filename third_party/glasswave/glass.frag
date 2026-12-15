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

// Each projected elliptical lamella has a sloping central axis. Evaluate its front
// interface in local coordinates and the softbox lobe in the reflected direction.
vec3 laminate(vec3 behind,vec2 p,int bank,vec3 dye,float pitch){
    float xf=p.x/pitch-.5;
    int first=clamp(int(round(xf)),0,189);
    vec4 a=finAt(bank,first);
    int k=int(round(xf-(p.y-a.x)*a.w/pitch));
    float best=-1.;
    vec2 n=vec2(0.);
    float cut=0.,longSide=0.;
    float gleam=0.;
    for(int o=-1;o<=1;o++){
        int j=clamp(k+o,0,189);
        vec4 f=finAt(bank,j);
        vec2 nxy=vec2((xf-float(j))*pitch-(p.y-f.x)*f.w,p.y-f.x)/f.zy;
        float d=1.-nxy.x*nxy.x-sq(sq(nxy.y));
        if(d>best){
            best=d;n=nxy;cut=f.z;longSide=f.y;
            gleam=f.w;
        }
    }
    if(best<=-.55)return behind;
    vec2 slope=vec2(n.x/max(.1,cut),2.*n.y*n.y*n.y/max(.1,longSide));
    float aa=clamp(1.32*length(slope)+.04,.04,.78);
    float cov=smoothstep(-aa,aa,best);
    float z=sqrt(max(0.,best));
    vec3 N=normalize(vec3(n.x,sq(n.y)*n.y*.22-n.x*gleam,z*.64)+vec3(0,0,.00001));
    vec3 R=reflect(vec3(0,0,-1),N);
    float F=.045+.955*pow5(1.-N.z);
    float ridge=peak((best-.073)*17.);
    float side=.09+.91*sat(.50-.67*n.x-.44*n.y);
    float axial=peak(22.*(n.x+.38+.44*n.y));
    float sweep=peak((R.x+.42*R.y-.18)*11.);
    float tip=sq(sq(sq(n.y)));
    float y=(p.y-lineY)/max(1.,field.w);
    float u=p.x/size.x;
    float brightness=.26+.84*sq(sin(16.*u+2.1*float(bank)+.16*clockTime));
    brightness+=.37*sq(cos(41.*u+3.*y+.43*clockTime));
    float blaze=1.9*bell((u-state.x+.21)*12.)+.6*bell((u-state.x-.26)*13.);
    float bright=(brightness+blaze)*(bank==0?1.:bank==1?.64:.42);
    vec3 edge=mix(pearl,dye,.91-.32*tip);
    vec3 shell=dye*(.048+.129*sq(n.x)+.081*axial+.18*sweep)*side;
    shell+=edge*(.90*ridge+.57*axial+.13*sweep+tip*(.34+.85*ridge))*side;
    shell+=softbox(R,p.x)*(.012+.11*F);
    shell+=edge*sq(tip)*(.16+.82*sq(sin(13.*u+2.*y+float(bank))));
    // A sharp source reflected along a curved edge remains narrow even in shadow.
    shell+=pearl*(.32*ridge+.18*axial)*sq(side);
    float shaft=peak((n.x-.73+.33*n.y)*24.);
    float stroke=bell((n.y+.62-.27*n.x)*9.);
    shell+=dye*(.11+.33*shaft+.23*stroke)*(.12+.88*bright);
    shell+=pearl*(.12+1.17*axial)*stroke*sq(sq(cos(23.*u-3.*y)));
    vec3 transmit=behind*mix(vec3(.62),dye,.35)*(1.-F);
    return mix(behind,transmit+shell*bright,cov);
}
vec3 finsAt(vec2 p,vec3 bg){
    if(p.x<0.||p.x>size.x||p.y<field.y-1.||p.y>rule.y)return bg;
    float pitch=size.x/190.;
    vec3 dye=colorAt(p.x);
    float x=(p.x-lens.x)/size.x;
    float d=(p.y-lineY)/field.w;
    float sun=peak((x+.096)*13.), cool=peak((x-.46)*10.);
    vec3 glow=dye*(.002+.12*sun+.033*cool)*bell(d*7.2);
    vec3 c=bg+glow;
    c=laminate(c,p,2,dye,pitch);
    c=laminate(c,p,1,dye,pitch);
    c=laminate(c,p,0,dye,pitch);
    return c+glow*.55;
}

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
    vec2 samplePt=lens.xy+radius*image;
    vec3 base=finsAt(samplePt,ink(samplePt));
    float F=.047+.953*pow5(1.-n.z);
    float ring=peak((r-.966)*87.);
    float halo=peak((r-.849)*22.);
    vec3 rim=mix(copper,ice,.45+.45*q.x);
    vec3 R=reflect(I,n);
    vec3 highlight=softbox(R,p.x);
    float soft=bell((q.y+.87-.48*q.x*q.x)*28.)*bell((q.x+.1)*1.87);
    vec3 glass=base*(1.-F)*vec3(1.14,1.04,.99)+highlight*(F*.84+.003)+rim*(.42*ring+.009*halo)+pearl*soft*.34;
    glass+=rim*.23*bell((r-.924)*41.)*pow(abs(q.x),4.);
    glass+=vec3(1.32,.52,.05)*peak((q.x+.55)*50.)*bell((q.y+.67)*20.);
    glass*=.61+.39*smoothstep(.72,.82,r)+.49*bell(r*.93);
    glass+=pearl*peak((r-.954)*120.)*bell(3.*(q.x-.32));
    glass+=rim*.124*bell((q.y-.91)*9.)+pearl*bell((q.x-.55)*31.)*bell((q.y+.65)*20.);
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
vec3 reflectedFloor(vec2 p,vec3 bg){
    float ground=rule.y-.165*field.w;
    float depth=(p.y-ground)/field.w;
    if(depth<-.10||depth>.43)return bg;
    float x=p.x/size.x;
    float t=clockTime;
    float waves=sin(12.*x+depth*31.+t)*.023+.01*sin(61.*x-11.*depth+.41*t);
    float dy=depth+waves;
    vec2 reflection=vec2(p.x+field.w*.036*sin(104.*x+depth*22.+t),ground-(dy*.92+.015)*field.w);
    vec3 refl=finsAt(reflection,vec3(0.));
    float dist=max(.0,depth);
    float weight=exp(-dist*13.)*smoothstep(-.085,.024,depth)*(1.-smoothstep(.20,.40,depth));
    float spark=0.;
    float beam=0.;
    for(int i=0;i<3;i++){
        float j=x*190.-.5;
        int a=clamp(int(floor(j)),0,188);
        vec4 f=mix(finAt(i,a),finAt(i,a+1),sat(j-float(a)));
        float slope=.23*f.w+.83*(f.x+f.y-lineY)/field.w;
        float ray=dy-.39*slope-.046*sin(43.*x+.51*float(i)+t);
        float ca=peak(144.*ray)+.12*peak(36.*ray);
        float mask=sin(41.*x-7.*depth+t+.6*float(i));
        spark+=ca*(.09+1.8*sq(sq(mask)));
        float r=(x-.5)*size.x;
        float focus=fract(j+dy*(r*.018+f.w*22.)+waves*1.7);
        beam+=peak((focus-.52)*17.)*sq(sq(mask))*bell((dy-slope*.27)*12.);
    }
    float shard=.3+sq(sq(sin(148.*x+dy*6.)))*sq(sin(497.*x-dy*17.));
    float shaft=pow(max(0.,sin(24.*x+sin(13.*x+t))),4.);
    vec3 focused=colorAt(p.x)*spark*(.09+.95*shaft)*bell(depth*8.)*shard;
    float dx=(p.x-lens.x)/field.w;
    float arc=length(vec2(dx,depth*2.7)+vec2(0.,-.15));
    arc+=.027*sin(66.*x+10.*dy+t)+.036*sin(99.*x-6.*dy+.68*t);
    vec3 lensLight=.19*vec3(1.,.31,.063)*(.42*peak((arc-.42)*90.)+.18*peak((arc-.25)*97.))*bell(depth*6.);
    vec2 plane=(p-vec2(lens.x,lineY+.94*lens.z))/max(1.,lens.z);
    plane.y*=3.9;
    if(abs(plane.x)<2.4)lensLight+=pool(plane,t,24,.013+1.15/max(3.,lens.z));
    return bg+(refl*.29*weight+focused*1.6+lensLight+.29*beam*colorAt(p.x))*smoothstep(-.1,.02,depth)*(1.-smoothstep(.16,.36,depth));
}
vec3 playGlass(vec2 p,vec3 bg){
    float radius=playBox.z*.5;
    vec2 q=(p-playBox.xy)/radius-1.;
    float r=length(q);
    if(r>3.1)return bg;
    float floorH=q.y-.88;
    vec2 ground=vec2(q.x,floorH*3.35);
    float rho=length(ground),angle=atan(ground.y,ground.x+.00001);
    float v=rho+.16*sin(3.*angle+.2*clockTime+rho)+.14*cos(7.*angle-1.4*rho)+.077*sin(13.*angle+.34*clockTime);
    vec3 honey=vec3(1.,.194,.0025);
    float ca=(1.47*peak((v-1.46)*39.)+.81*peak((v-1.07)*52.)+.52*peak((v-1.93)*29.));
    float capture=.054+2.16*pow(abs(sin(angle*3.+rho)),6.);
    ca+=.6*peak(70.*(v-1.70+.15*sin(12.*angle)))+.47*peak(42.*(v-1.12+.18*sin(8.*angle)));
    float halo=1.-smoothstep(2.,3.1,r);
    vec3 c=bg+halo*(honey*(.17*bell(rho*.86)+ca*capture*.55+.011*bell(r*1.2))+
           vec3(1.7,.57,.098)*bell(floorH*19.)*bell(q.x*1.3));

    if(abs(floorH)<.71)c+=pool(ground,clockTime,44,.008+.64/max(3.,radius));
    c+=honey*.31*bell(q.x*1.75)*bell((floorH-.36)*7.);
    if(r>1.035)return c;
    float z=sqrt(max(0.,1.-r*r));
    vec3 R=reflect(vec3(0,0,-1),vec3(q,z));
    float arc=peak((r-.915)*78.)+.59*peak((r-.982)*134.);
    float flank=bell((q.x-.53)*5.)*bell((q.y+.48)*6.);
    float core=.45+.21*q.x+.26*q.y+.21*z+.24*sin(R.x*2.+R.y*3.8);
    vec3 lensColor=honey*(.009+.74*core*core)+vec3(1.,.51,.079)*(.026+.04*z)*peak((r-.48)*4.);
    lensColor*=.22+.78*smoothstep(.22,.58,z);
    vec3 strip=softbox(R,p.x);
    lensColor+=mix(honey,pearl,.41)*arc*(.35+1.13*abs(q.y)) + strip*.0085 + vec3(3.5,.94,.06)*flank;
    lensColor+=honey*peak((R.y+.34)*10.)*.44;
    lensColor+=vec3(1.57,.46,.022)*bell(4.5*(q.y-.35+q.x*.48))*z;
    lensColor+=pearl*bell((q.y+.56+.37*q.x)*72.)*bell((q.x-.48)*8.);
    lensColor+=pearl*bell((q.x+.48)*22.)*bell((q.y-.65)*19.);
    lensColor*=.46+.54*smoothstep(.12,.31,z);
    lensColor+=pearl*(.32*peak((r-.99)*160.)+.44*bell((r-.84)*52.)*bell((q.y+.82)*9.));
    lensColor+=vec3(1.53,.6,.037)*bell((q.y-.69+.55*q.x*q.x)*19.)*bell((q.x+.38)*4.);
    return mix(c,lensColor,smoothstep(-.8,.8,(1.-r)*radius));
}
vec3 printAt(int i,vec2 uv){
    vec2 corner=vec2(i%3,i/3);
    vec3 c=textureLod(albums,(corner+clamp(uv,vec2(.0014),vec2(.9986)))/vec2(3.,2.),0.).rgb;
    return c*c;
}
vec3 sleeve(vec2 p,vec3 bg,vec4 b,int i){
    if(b.z<=0.)return bg;
    vec2 q=p-b.xy-.5*b.zw;
    vec2 halfB=.5*b.zw;
    float sz=b.z,bevel=max(2.,sz*(i==0?(state.w>.5?.018:.052):.069));
    float rad=max(2.,sz*(i==0&&state.w>.5?.042:.093));
    float d=roundBox(q,halfB,rad);
    if(d>sz*.18)return bg;
    float dist=-d;
    vec2 edgeUV=q/sz+.5;
    vec3 bleed=(printAt(i,.8*edgeUV+.1)+printAt(i,.74*edgeUV+.13)+printAt(i,.92*edgeUV+.04))/3.;
    vec3 c=bg+bleed*.043*bell(d/(.049*sz))*smoothstep(0.,.019*sz,d);
    if(d>1.){
        float narrow=bell((dist+1.3)/(.038*sz));
        float along=sq(sq(sin(10.*(q.x+q.y)/sz+clockTime*.6)));
        return c+bleed*(.063*along*narrow);
    }
    vec2 diag=abs(q)-halfB+rad;
    vec2 normal=normalize(max(diag,0.)*sign(q)+vec2(.00001));
    float a=clamp(dist/bevel,0.,1.);
    vec2 pick=q/(sz-1.9*bevel)+.5;
    vec3 art=printAt(i,pick-normal*.092*sq(1.-a));
    float corner=abs(normal.x*normal.y);
    float along=(q.x+q.y)/sz;
    float shine=bell((a-.34)*8.)+.32*peak((a-.91)*22.);
    float m=.5+.5*sin(7.3*along+clockTime*.6+normal.x*2.);
    vec3 rim=mix(vec3(.005),bleed,.043)+shine*mix(pearl,bleed,.46)*(.034+.35*m);
    rim+=pearl*(.44*peak((dist-.56)*2.4)+.29*bell((a-.77)*19.))*(.12+.85*m);
    rim+=vec3(.39,.69,1.)*bell((a-.59)*15.)*sq(1.-m);
    rim+=vec3(1.,.36,.12)*bell((a-.74)*29.)*sq(m);
    rim+=pearl*sq(sin(a*19.+corner*7.))*pow(sat(corner*2.),3.)*.84;
    art=mix(rim,art,smoothstep(.80,1.,a));
    return mix(c,art,smoothstep(-.85,.85,dist));
}
vec3 score(vec2 p,vec3 c){
    float s=unitPx,dy=p.y-rule.y-.5*rule.w;
    vec2 loc=(p-rule.xy)/rule.zw;
    if(loc.x<0.||loc.x>1.||abs(dy)>7.*s)return c;
    if (state.w>.5) {
        float stroke=1.-smoothstep(-.65,.65,abs(dy)-1.4*s);
        return mix(c,mix(vec3(.11,.10,.096),pearl,step(loc.x,state.x)),stroke);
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
        c=c*.46+light*(.013+.21*edge+.047*shafts);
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
    for(int k=15;k<=16;k++){
        vec4 b=params[k];
        if(b.z>0.){
            float d=roundBox(p-b.xy-.5*b.zw,b.zw*.5,9.*unitPx);
            if(k==16)c+=vec3(.94,.55,.19)*bell(d/(1.35*unitPx));
            else if(d<0.&&b.z<.5*size.x)c+=.041*pearl;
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

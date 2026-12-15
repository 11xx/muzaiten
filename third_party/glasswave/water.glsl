// Project the pool in metres. The 48 modes are sorted by wavelength. Suppress
// wavelengths smaller than the projected pixel and skip entire unresolved bands.
vec2 slopeAt(vec2 pos,float footprint,out float focus){
    vec2 slope=vec2(0.);
    float curvature=0.;
    for(int i=72;i<120;i++){
        vec4 m=params[i];
        float span=length(m.xy)*footprint;
        if(span>=3.2)break;
        float phase=dot(m.xy,pos)+m.z;
        float amp=m.w*(1.-smoothstep(1.,3.2,span));
        slope+=m.xy*(amp*cos(phase));
        curvature+=dot(m.xy,m.xy)*amp*sin(phase);
    }
    focus=curvature;
    return slope;
}
vec2 wake(vec2 d,float age){
    float r=length(d);
    float width=.043+.04*age;
    float dist=r-.55*age;
    float pulse=bell(dist/width)*exp(-1.65*age)*smoothstep(0.,.07,age);
    return pulse*.074*sin(dist/(.011+.002*age))*d/max(.01,r);
}
// Integrate the curved bright rim over a projected footprint. The water
// resolves individual fins near their base and a continuous strip farther out.
vec3 reflectedBank(vec2 p, float width){
    float j=clamp(p.x*190./size.x-.5,0.,188.999);
    int i=int(j);
    vec3 dye=colorAt(p.x);
    vec3 light=vec3(0.);
    for(int b=2;b>=0;b--){
        vec4 a=mix(finAt(b,i),finAt(b,i+1),fract(j));
        float radial=abs(p.y-a.x);
        float band=1.-smoothstep(-width,width,radial-a.y);
        float cap=bell((radial-a.y)/width);
        float cut=j-a.w*(p.y-a.x)*190./size.x;
        float side=.5+.5*cos(cut*6.2831853);
        float focus=bell((p.x-lens.x+size.x*.21)*12./size.x);
        float g=.22+.56*sq(sin(16.*p.x/size.x+2.1*float(b)+.16*clockTime))+focus;
        float key=.06+.39*cap+.14*band*side;
        vec3 glass=mix(dye,pearl,.16*cap)*(key*g);
        light=light*(1.-.52*band)+glass*mix(.44,1.,band);
    }
    return light;
}
vec3 reflectedFloor(vec2 p,vec3 bg){
    float f=max(1.,field.w);
    float ground=rule.y-.185*f;
    float depth=(p.y-ground)/f;
    if(depth<-.06||p.y>params[7].y+f*.22)return bg;
    float rise=clamp(depth+.37,.23,2.);
    float open=smoothstep(-.06,.038,depth)*(1.-smoothstep(-.05,.22,(p.y-params[7].y)/f));
    float dx=(p.x-size.x*.5)/f;
    float z=1.68/rise;
    vec2 pos=vec2(dx*z/4.,z);
    float footprint=z/(rise*f);
    float curve;
    vec2 grad=slopeAt(pos,max(.009,footprint*2.),curve);
    vec2 orb=playBox.xy+.5*playBox.zw;
    float R=playBox.z*.5;
    float contact=orb.y+.92*R;
    float orbZ=1.68/((contact-ground)/f+.37);
    float age=params[67].w;
    if(age<3.)grad+=wake(pos-vec2(0.,orbZ),age);
    float level=params[64].x;
    grad*=level*.50;
    vec3 N=normalize(vec3(-grad.x,1.,-grad.y));
    vec3 incident=normalize(vec3(pos.x,-.42,pos.y));
    vec3 reflected=reflect(incident,N);
    float fresnel=.021+.979*pow5(1.-sat(dot(-incident,N)));
    // Intersect the reflected view ray with the upright fin plane.
    const float wall=1.68/.37;
    vec2 uv=vec2(pos.x,-.42)+reflected.xy*((wall-z)/max(.32,reflected.z));
    vec2 samplePoint=vec2(size.x*.5,ground-.37*f)+uv*vec2(1.,-1.)*(4.*f/wall);
    vec3 hue=colorAt(samplePoint.x);
    float caustic=params[64].z;
    float refl=params[64].y;
    float spread=clamp(1.+curve*.26*level,.06,2.6);
    float dist=max(0.,depth);
    vec3 surface=mix(bg,vec3(.001,.004,.007),.7);
    vec3 sheen=ink(samplePoint);
    if(depth<.95){
        vec3 reflectedFins=reflectedBank(samplePoint,(.014+.075*dist)*f);
        if(dist<.135)reflectedFins=mix(finsAt(samplePoint,vec3(0.)),reflectedFins,smoothstep(.012,.135,dist));
        sheen+=reflectedFins*exp(-dist*3.9)*1.03*(1.-smoothstep(.58,.95,depth));
        vec2 q=(samplePoint-lens.xy)/max(1.,lens.z);
        float r=length(q);
        sheen+=(1.-smoothstep(.41,.87,depth))*mix(copper,ice,sat(q.x+.5))*(.48*peak(34.*(r-.98))+.12*peak(q.x*15.)*bell(r));
    }
    surface+=sheen*refl*(.28+fresnel*.62);
    // Converging rays from the three banks meet the shallow receiver below the meniscus.
    float x=(p.x+grad.x*55.*unitPx)/size.x;
    float dy=depth+grad.y*.62;
    float beam=0.;
    float spark=0.;
    if(depth<.52)for(int i=0;i<3;i++){
        float j=x*190.-.5;
        int a=clamp(int(floor(j)),0,188);
        vec4 fin=mix(finAt(i,a),finAt(i,a+1),sat(j-float(a)));
        float slope=.23*fin.w+.83*(fin.x+fin.y-lineY)/f;
        float ray=dy-.39*slope-.046*sin(43.*x+.51*float(i)+clockTime);
        float ca=peak(115.*ray)+.12*peak(36.*ray);
        float mask=sin(41.*x-7.*depth+clockTime+.6*float(i));
        spark+=ca*(.09+1.8*sq(sq(mask)));
        float focus=fract(j+dy*((x-.5)*size.x*.018+fin.w*22.)+grad.y*1.7);
        beam+=peak((focus-.52)*17.)*sq(sq(mask))*bell((dy-slope*.27)*12.);
    }
    float shaft=pow(max(0.,sin(24.*x+sin(13.*x+clockTime))),4.);
    float band=bell(depth*5.);
    surface+=hue*(spark*(.09+.95*shaft)*band+.41*beam+.016*band)*spread*caustic;
    vec2 plane=(p-vec2(lens.x,lineY+.94*lens.z))/max(1.,lens.z);
    plane.y*=3.9;
    plane+=grad*3.;
    if(abs(plane.x)<2.4)surface+=pool(plane,clockTime,24,.013+1.15/max(3.,lens.z))*caustic;
    vec2 floorPos=(p-vec2(orb.x,contact))/max(R,1.);
    vec2 q=floorPos*vec2(1.,3.35)+grad*3.8;
    q.y+=params[67].z*.17;
    float rho=length(q);
    if(rho<3.6&&params[22].x>.5){
        float angle=atan(q.y,q.x+.00001);
        vec3 honey=vec3(1.,.208,.012);
        float press=params[67].z;
        float v=rho+.09*sin(3.*angle+.2*clockTime+rho)+.13*cos(7.*angle-1.4*rho)+.056*sin(13.*angle+.34*clockTime);
        v+=.08*press;
        float arc=peak((v-1.54)*30.)+.52*peak((v-1.07)*44.)+.32*peak((v-2.07)*28.);
        float lamp=.032+1.16*pow(abs(sin(angle*3.+rho)),6.);
        vec3 aureole=pool(q,clockTime,44,.008+.64/max(3.,R));
        aureole+=honey*(arc*lamp*spread+.069*bell(rho*.77));
        float mirror=length(vec2(floorPos.x,floorPos.y-1.)+grad*2.2);
        vec3 image=honey*bell(mirror*1.5)+vec3(1.,.55,.13)*(.67*peak((mirror-1.)*41.)+.19*bell(rho*1.76));
        image*=smoothstep(-.09,.12,floorPos.y)*(1.-smoothstep(.12,.52,floorPos.y));
        surface+=(caustic*aureole+refl*image)*params[65].x*(1.-smoothstep(2.5,3.6,rho));
    }
    // Keep the time scale legible while retaining ripples underneath.
    return mix(bg,surface,open*(1.-.63*bell((p.y-rule.y)/(18.*unitPx))));
}

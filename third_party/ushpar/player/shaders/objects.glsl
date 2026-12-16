// Action values and queue slots follow gw_action and the visible cover boxes.
const float volumeAction=5.,toggleAction=9.,queueAction=13.;
float objectHover(float action){
    return params[66].z==action ? params[67].x : 0.;
}
float objectPress(float action){
    return params[66].w==action ? params[67].y : 0.;
}

// Widen specular lines smaller than a pixel and conserve their energy.
float glassLine(float offset,float sharpness,float scale){
    float weight=inversesqrt(1.+sq(.32*sharpness/scale));
    return weight*peak(offset*sharpness*weight);
}

// Trace the chord to estimate absorption, then approximate the two bright
// arcs from the rear interface with the profile of a curved strip light.
vec3 playGlass(vec2 p,vec3 bg){
    float radius=.5*playBox.z;
    if(radius<=0.)return bg;
    vec2 center=playBox.xy+.5*playBox.zw;
    vec2 q=(p-center)/radius;
    if(dot(q,q)>2.89)return bg;
    float hover=objectHover(toggleAction);
    float press=params[67].z;
    float age=params[67].w;
    float pulse=exp(-6.*age);
    float gain=params[65].x;
    float t=clockTime;
    vec2 tilt=clamp((params[66].xy-center)/radius,vec2(-1.),vec2(1.))*hover;
    q/=vec2(1.+.018*hover)-press*vec2(.050,.078);
    float r=length(q);
    float light=(.54+.46*gain)*(1.+.27*hover+.44*press+.42*pulse);
    vec3 gold=vec3(1.,.293,.014);
    vec3 halo=bg+light*mix(vec3(.40,.47,.52),gold,sat(gain))*(.021*bell((r-.96)*4.7)+.006*bell((r-1.)*2.8));
    if((r-1.)*radius>.85)return halo;
    float z=sqrt(max(0.,1.-r*r));
    vec3 n=vec3(q/max(1.,r),z);
    vec3 front=vec3(0.,0.,-1.);
    vec3 ray=refract(front,n,1./1.52);
    float chord=-2.*dot(n,ray);
    vec3 back=n+ray*chord;
    vec3 exitRay=refract(ray,-back,1.52);
    vec3 reflection=reflect(front,n);
    vec2 axis=q/max(.001,r);
    float rock=.13*sin(t*3.2)+.24*tilt.x-.34*press+.13*pulse*sin(age*26.);
    vec2 u=mat2(cos(rock),sin(rock),-sin(rock),cos(rock))*q;
    float bend=.052*sin(2.7*t)+.05*tilt.y+.04*press;
    float hem=u.y+.90*tanh(4.6*(u.x+bend))*sqrt(max(0.,.84*.84-u.x*u.x));
    float flare=bell((abs(u.x)-.51)*4.1);
    float path=bell(hem*6.7)*(.11+flare);
    float reflectionY=.38*u.y+.25*exitRay.y;
    float shadow=smoothstep(.34,.8,r);
    vec3 amber=exp(-chord*mix(vec3(.42,1.28,2.52),vec3(.27,1.1,3.45),gain*.5));
    vec3 core=amber*(.48+.49*back.y+.16*exitRay.x+.21*path+.049*sin(18.*reflectionY+bend));
    core+=light*gold*(.46*path+.065*bell(hem*3.)+.044*sq(r));
    core+=light*vec3(1.,.34,.009)*(1.28*path*flare+.4*bell(hem*27.)*flare);
    core+=light*vec3(1.,.65,.22)*3.9*bell(hem*52.)*bell((abs(u.x)-.55)*11.);
    float window=length((q+vec2(.23,.42))*vec2(1.,1.48));
    core+=vec3(1.,.60,.63)*.086*smoothstep(.51,.69,1.28-window)*bell(window*1.6);
    core*=1.-.28*shadow*sat(-q.y);
    float gap=u.y+.13*tanh((u.x+bend)*7.);
    core+=light*gold*.48*bell((gap+.13)*9.)*bell((u.x-.05)*5.);
    core+=light*gold*.58*bell((gap-.19)*11.)*bell((u.x+.05)*5.);
    core+=light*vec3(1.,.58,.18)*.24*bell(length(q-vec2(.43,.54))*4.);
    core+=vec3(1.,.65,.39)*light*bell((r-.777)*43.)*bell((axis.x-.65)*9.)*sat(axis.y)*6.9;
    // The clear shell carries the softbox and its internal reflection.
    float phase=.19*sin(t*2.5)+.13*tilt.y+.16*press;
    float top=bell((axis.x+.11+phase)*4.1)*sat(-axis.y);
    float side=bell((axis.y+.54-.45*phase)*6.2)*sat(-axis.x);
    float base=bell((axis.y-.61+.34*phase)*7.3);
    float key=top+.54*side+.57*base;
    float kick=bell((axis.x+.36-phase)*4.6)*sat(axis.y);
    float split=.5+.5*tanh(22.*axis.x+phase);
    float band=glassLine(r-.93-.012*phase,82.,radius);
    float edge=glassLine(r-.988,148.,radius);
    float inside=glassLine(r-.836,150.,radius);
    vec3 cool=vec3(.70,.83,1.);
    vec3 body=gold*light*(.018+.052*sq(axis.y)+.039*band+.51*edge);
    body*=.28+.72*sq(sin(11.*r+1.9*axis.x+1.2*axis.y+phase));
    body+=gold*light*(.23*peak((r-.884)*100.)*(1.-key)+.17*inside);
    body+=mix(cool,gold,split)*kick*(.67*peak((r-.878)*90.)+1.03*band);
    body+=cool*(band+.12*peak((r-.93)*36.))*key*1.6;
    body+=pearl*edge*(.046+3.*side+2.1*base+.46*top);
    body+=pearl*inside*(.02+.072*sq(key));
    body+=gold*light*peak((r-.963)*96.)*(.073+.83*sq(axis.y));
    body+=gold*light*sq(sin(19.*axis.x+phase))*sat(axis.y)*(.19+1.1*edge)*split;
    body+=pearl*sat(axis.y)*smoothstep(.89,.99,axis.y)*split*(.89*band+.81*edge);
    float streak=bell((axis.y-.32+.18*phase)*13.)*sat(-axis.x);
    body+=pearl*streak*(1.9*band+.88*edge+.71*peak((r-.887)*83.));
    body+=pearl*bell((axis.y+.46)*17.)*sat(axis.x)*1.66*band;
    float star=bell((axis.y+.66-.21*phase)*39.)*sat(-axis.x);
    body+=pearl*star*(.89*inside+2.9*band+edge);
    float caustic=bell((r-.92-.025*axis.x)*26.)*sat(axis.y);
    float slivers=peak((axis.x-.53+.14*phase)*45.)+peak((axis.x-.67-.24*phase)*39.);
    body+=light*gold*caustic*split*(slivers*3.+.34+.72*sat(axis.y)*sq(sin(12.*axis.x-18.*r)));
    body+=pearl*caustic*(slivers+.14*split*sat(axis.y));
    body+=light*gold*peak((r-.854)*81.)*sq(sin(9.*axis.x+4.5*axis.y+phase))*.35;
    vec3 glass=mix(core,body,smoothstep(.811,.835,r));
    glass+=vec3(.78,.88,1.)*.019*bell((reflection.y+.67-.14*phase)*4.)*bell((q.x+.3)*2.);
    glass+=gold*light*(.17+.94*key)*inside;
    glass+=gold*.39*pulse*bell((r-age*4.)*12.);
    float neutral=dot(glass,vec3(.213,.715,.072));
    glass=mix(vec3(.89,.96,1.)*neutral,glass,sat(gain));
    return mix(halo,glass,smoothstep(-.78,.78,(1.-r)*radius));
}

vec3 printAt(int i,vec2 uv){
    vec2 corner=vec2(i%3,i/3);
    vec3 c=textureLod(albums,(corner+clamp(uv,vec2(.0014),vec2(.9986)))/vec2(3.,2.),0.).rgb;
    return c*c;
}
vec3 sleeve(vec2 p,vec3 bg,vec4 b,int i){
    if(b.z<=0.)return bg;
    float sz=b.z;
    vec2 q=p-b.xy-.5*b.zw;
    if(any(greaterThan(abs(q),.71*b.zw)))return bg;
    bool carousel=i>0 && params[162].x>.5;
    vec4 pose=carousel?params[156+i]:vec4(0.);
    if(carousel) {
        float u=q.x/max(1.,b.z);
        q.y/=1.-.27*sin(pose.x)*u;
        q.x*=b.w/b.z;
        b.z=b.w;
        sz=b.w;
        bg+=mix(params[123].rgb,params[122].rgb,.6)*.065*pose.w*bell(q.x/(sz*.53))*bell((q.y-.46*sz)/(.11*sz));
    }
    bool hero=i==0,large=hero&&experience>.5;
    vec2 trim=hero||params[137].z==0.?params[65].yz:params[136].yz;
    bool drag=i!=0&&params[9].z==float(i);
    float hover=!hero&&params[68].x==float(i)?objectHover(queueAction):0.;
    float press=!hero&&params[68].y==float(i)?objectPress(queueAction):0.;
    vec2 mouse=(params[66].xy-b.xy)/sz-.5;
    float lift=drag?1.:hover-.63*press;
    float proximity=hero?1.-smoothstep(.36,.52,max(abs(mouse.x),abs(mouse.y))):sat(lift);
    q.y+=lift*sz*.018;
    q/=1.+.016*lift;
    float bevel=max(1.3,sz*(large?.022:hero?.078:.086));
    // A flat diagonal facet meets each side through a narrow rounded edge.
    vec2 local=abs(q)-.5*b.zw;
    float side=max(local.x,local.y);
    float diagonal=.707107*(local.x+local.y+1.13*bevel);
    float cut=sat(.5+(diagonal-side)/(.55*bevel));
    float d=mix(side,diagonal,cut)+.275*bevel*cut*(1.-cut);
    if(d>1.16*bevel)return bg;
    float a=-d/bevel;
    vec2 uv=q/max(.5,sz-2.*bevel)+.5;
    if(a>1.04){
        if(!carousel)return printAt(i,uv);
        float blur=pose.y*(1.-hover)*.012;
        vec3 s=printAt(i,uv)*.28;
        s+=.18*printAt(i,uv+blur*vec2(.71,.71));
        s+=.18*printAt(i,uv+blur*vec2(-.71,.71));
        s+=.18*printAt(i,uv+blur*vec2(.71,-.71));
        s+=.18*printAt(i,uv-blur*vec2(.71,.71));
        s*=1.-.42*pose.y*(1.-hover);
        return s+.045*params[122].rgb*bell(6.*(uv.x-.5+.35*sin(pose.x)))*pose.y;
    }
    if(d>0.){
        vec2 v=q/sz+.5;
        vec3 x=mix(printAt(i,vec2(.21,.29)),printAt(i,vec2(.67,.32)),sat(v.x));
        vec3 y=mix(printAt(i,vec2(.26,.62)),printAt(i,vec2(.73,.71)),sat(v.x));
        bg+=mix(x,y,sat(v.y))*trim.y*(.020+.044*sat(lift))*bell(d/(.43*bevel));
        if(d>.9)return bg;
    }
    vec2 flatNormal=local.x>local.y ? vec2(1.,0.) : vec2(0.,1.);
    vec2 n=normalize(mix(flatNormal,vec2(.707107),cut))*sign(q);
    vec2 tangent=vec2(-n.y,n.x);
    float along=dot(q,tangent)/sz;
    float phase=pose.x+.42*params[124].x+.58*sin(clockTime*1.7+.83*float(i))+.83*proximity*dot(clamp(mouse,-1.,1.),tangent);
    float edge=trim.x*(1.+.29*lift);
    float tint=trim.y;
    // The bevel sees three bands of the print. Their positions shear across
    // the glass as the pointer passes, leaving the print itself stationary.
    vec2 tap=.5+.78*q/sz+.036*tangent*(a-.5+proximity);
    vec3 bounce=(printAt(i,tap)+printAt(i,tap-.17*n)+printAt(i,tap-.31*n))*.3333;
    float seam=bell((cut-.46)*8.5);
    float slope=sin(9.*along+phase+2.*n.y+1.7*n.x);
    float key=sq(.5+.5*slope);
    float upper=sat(.18-.78*n.y+.21*n.x);
    float shine=.012+1.21*key+.19*upper;
    float outer=glassLine(a-.05,26.,bevel);
    float center=glassLine(a-.243,21.,bevel);
    float inner=glassLine(a-.918,28.,bevel);
    float fold=glassLine(a-.624-.049*slope,24.,bevel);
    vec3 base=vec3(.004,.005,.007)+.036*bounce*tint;
    vec3 silver=mix(vec3(.69,.83,1.),colorAt(p.x),.22);
    vec3 rim=base+edge*(silver*center*(.02+.98*shine)+pearl*(inner+.6*outer)*(.06+.71*key));
    float spot=bell(length(q/sz-clamp(mouse,-.45,.45))*4.);
    rim+=edge*proximity*spot*(.7*pearl*inner+.92*silver*center+.13*bounce*tint);
    rim+=edge*mix(copper,silver,.5+.5*slope)*(.024+.092*upper)*peak((a-.45)*10.);
    rim+=tint*bounce*(.065+1.85*fold)*(.18+1.07*sq(cos(5.1*along+phase)));
    rim=mix(rim,base+edge*(.11*silver*center+.34*pearl*inner+.23*copper*outer),cut*.94);
    rim+=edge*pearl*(.076+4.2*outer+2.21*inner+.062*center)*seam;
    float sparkle=bell((abs(along)-.5+1.32*bevel/sz)*sz/(.15*bevel));
    rim+=edge*pearl*sparkle*(inner+.85*center)*sq(slope);
    rim+=edge*pearl*(.029+.45*key)*outer*(.12+cut);
    rim+=edge*vec3(1.,.47,.17)*seam*peak((a-.59)*11.)*.47;
    rim+=edge*silver*cut*sq(sin(19.*along+1.9*a))*(.32*center+.62*outer)*sat(n.y);
    rim+=edge*vec3(1.,.44,.15)*cut*sat(n.y-n.x)*peak((a-.57+.92*along)*15.)*.36;
    vec3 art=printAt(i,uv);
    return mix(bg,mix(rim,art,smoothstep(.92,1.04,a)),smoothstep(-.85,.85,-d));
}

vec3 volumeRail(vec2 d,float width,float at,vec3 bg){
    float h=length(vec2(d.x-clamp(d.x,0.,width),d.y));
    vec3 rail=mix(pearl,vec3(.136,.13,.12),smoothstep(-.75,.75,d.x-at));
    return mix(bg,rail,1.-smoothstep(-.75,.75,h-1.52*unitPx));
}
vec3 volumeGlass(vec2 p,vec3 bg){
    vec4 b=params[6];
    vec2 d=p-b.xy-vec2(0.,.5*b.w);
    if(b.z<=0.||abs(d.y)>23.*unitPx||abs(d.x-.5*b.z)>.5*b.z+23.*unitPx)return bg;
    float at=b.z*state.y;
    float hover=objectHover(volumeAction),press=objectPress(volumeAction);
    float radius=max(1.,(11.6+1.8*hover+1.05*press)*unitPx);
    vec2 q=(d-vec2(at,0.))/radius;
    vec2 trim=params[70].z>.5?params[70].xy:params[65].yz;
    float r=length(q),edge=trim.x,tint=trim.y;
    vec3 c=volumeRail(d,b.z,at,bg);
    c+=copper*tint*.033*bell((r-.9)*3.4);
    if((r-1.)*radius<.85){
        // Intersect the exiting ray with a finite rail just behind the bead.
        vec3 n=vec3(q/max(1.,r),sqrt(max(0.,1.-r*r)));
        vec3 ray=refract(vec3(0.,0.,-1.),n,1./1.25);
        vec3 back=n-2.*dot(n,ray)*ray;
        vec3 outRay=refract(ray,-back,1.25);
        vec2 image=back.xy+outRay.xy*(1.03+back.z)/max(.36,-outRay.z);
        vec3 through=volumeRail(vec2(at,0.)+radius*image,b.z,at,bg);
        vec3 light=vec3(.72,.85,1.);
        float soft=bell((q.y+.67-.65*sq(q.x))*8.)*bell((q.x+.14)*3.8);
        float focus=bell((r-.78)*8.)*bell((q.y-.62+.36*q.x)*6.);
        vec3 body=.049*through+vec3(.021)+.14*light*sq(q.y);
        body+=vec3(.85,.69,.49)*.061*bell((q.y+.38)*3.6);
        body+=edge*light*(.87*soft+1.56*focus+.18*peak((r-.92)*22.));
        body+=tint*vec3(1.,.42,.11)*peak((r-.9)*18.)*sq(q.x)*1.18;
        body+=edge*pearl*1.36*bell((q.x-.72)*11.)*bell((q.y+.41)*7.);
        body+=edge*pearl*.87*bell((q.x+.8)*10.)*bell(q.y*10.);
        c=mix(c,body,smoothstep(-.8,.8,(1.-r)*radius));
    }
    return mix(bg,c,params[68].z>.5?1.:.29);
}

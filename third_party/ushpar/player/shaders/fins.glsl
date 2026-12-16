// In mount coordinates the front shell is x^2 + .18 y^2 + .82 y^8 + z^2 = 1.
// The y terms round the ends while keeping the full height of each mount.
float finSixth(float y){return sq(y*y*y);}
float finSlope(float y){return y*(.18+3.28*finSixth(y));}

struct FinHit {
    vec4 pose;
    vec2 q;
    float z2,dist,separation,rim,backlight,cap;
};

// Keep all projected rims in the pixel footprint. Where two surfaces meet,
// their combined rim is continuous even as the nearest normal switches sides.
bool finHit(vec2 p,int i,float pitch,out FinHit hit){
    float xf=p.x/pitch-.5;
    vec4 a=finAt(i,clamp(int(round(xf)),0,189));
    int k=int(round(xf-(p.y-a.x)*a.w/pitch));
    vec2 q=vec2(0.);
    float best=-2.,runnerUp=-2.,rim=0.,backlight=0.,dist=-2.,cap=0.;
    float bevel=max(.61,.066*pitch);
    for(int o=-1;o<=1;o++){
        int j=k+o;
        if(j<0||j>=190)continue;
        vec4 f=finAt(i,j);
        vec2 n=vec2((xf-float(j))*pitch-(p.y-f.x)*f.w,p.y-f.x)/f.zy;
        // Differentiate the bowed axis for the local shear.
        n.x-=3.35*f.w*sq(n.y);
        f.w+=6.7*f.w*f.z*n.y/f.y;
        float d=1.-n.x*n.x-sq(n.y)*(.18+.82*finSixth(n.y));
        if(d<=-1.8)continue;
        vec2 g=vec2(n.x,finSlope(n.y))/f.zy;
        g.y-=g.x*f.w;
        float inset=.5*d/max(.001,length(g));
        dist=max(dist,inset);
        float outline=bell((inset-.38*bevel)/bevel);
        backlight+=bell((inset-2.*bevel)/bevel)*(.5+.4*n.x);
        rim+=outline*(.51+.29*n.x);
        cap+=outline*min(1.,finSixth(n.y));
        runnerUp=max(runnerUp,min(best,d));
        if(d>best){best=d;q=n;a=f;}
    }
    if(best<=-1.8)return false;
    float separation=smoothstep(0.,1.35,(best-runnerUp)*a.z);
    hit=FinHit(a,q,best,dist,separation,rim,backlight,cap);
    return true;
}

// Sample the strip lights in the front reflection (R) and internal reflection
// (B) directions. The exit cone controls the return at grazing angles.
vec3 finLight(FinHit hit,vec2 p,int i,float pitch,vec3 dye,vec3 R,vec3 B,float F,float escape){
    vec2 q=hit.q;
    float y=q.y;
    float u=p.x/size.x;
    float t=clockTime;
    float h=(p.y-lineY)/field.w;
    float lane=float(i);
    float shade=.11+.89*sq(sin(17.*u+lane*1.51+.18*t+2.*h));
    float sun=1.44*bell((u-state.x+.205)*14.)+.44*bell((u-state.x-.26)*12.);
    float lamp=(shade+sun)*(i==0?1.:i==1?.72:.46);
    float poolLight=sq(sq(cos(21.*u-.31*t+lane*2.+2.5*h)));
    vec3 tint=dye*vec3(.94,1.15,.81);
    float streak=sq(sq(sin(25.*u+.17*t+1.2*lane+2.45*h)));
    float focus=sq(sq(cos(16.*u+.12*t+lane*.67-1.6*h)));
    float gradient=sat(.6-.53*y+.29*sin(34.*u-2.15*lane));
    float bevel=max(.83,.112*pitch);
    float edge=bell((hit.dist-.21*bevel)/(.66*bevel));
    float tip=min(1.,finSixth(y));

    float band=bell((R.z+.28*y-.18)*3.8)*smoothstep(.25,.65,-R.x);
    float strip=bell((B.x-.46-.19*y)*7.5);
    float spot=bell((B.y+.22-y*.17)*5.3);
    float arc=bell((y+.68-.37*q.x)*6.);
    float spec=peak((R.y+.25-.24*R.x)*9.)*bell(R.x*2.);
    vec3 shell=tint*(.006+.077*strip+.023*spot)+pearl*(.13*band+.084*spec)*poolLight;
    shell+=tint*(.008+.65*gradient*streak)*bell((q.x-.48+.54*y)*4.8);
    shell+=tint*(1.68+.4*spot)*sq(1.-gradient)*bell((q.x+.36-.49*y)*5.1)*poolLight;
    shell+=mix(dye,pearl,.26)*(.011+1.48*streak*gradient)*arc*(.08+sq(q.x));
    shell+=dye*(.26*sq(sq(q.x))+.68*sq(tip))*sq(spot);
    shell+=pearl*(.014+arc*.86)*band;

    vec3 glint=mix(tint,pearl,.067+.39*poolLight);
    float caustic=peak((h-.178*cos(23.*u+lane+1.4*y+.21*t))*15.);
    shell+=dye*caustic*(.53+.24*hit.backlight)*streak;
    shell+=tint*poolLight*hit.backlight*.13;
    float flare=bell((y-.56+.41*q.x+2.1*h-.26*lane)*9.);
    shell+=mix(tint,pearl,.18)*focus*flare*(1.51*strip+2.34*band+1.31*hit.rim);
    shell+=dye*(.24+.76*focus)*sq(caustic)*(.32+.51*hit.backlight)*spot;
    float side=sat(.65-.42*q.x-.22*y);
    shell+=glint*edge*(.12+.61*side+.67*tip)*(.29+.96*poolLight);
    shell+=glint*hit.rim*(.12+tip*.72)*(.29+poolLight+streak);
    shell+=pearl*hit.rim*(.3+1.17*tip)*sq(gradient)*poolLight;
    shell+=pearl*(.04+1.33*tip)*edge*(.1+streak);
    shell+=glint*tip*tip*(.22+.64*side)*(.22+poolLight);
    shell+=softbox(R,p.x)*(.12*F);
    shell+=pearl*sq(sq(streak))*peak(13.*(R.y+.13*R.x-.08))*spot*band*1.8;
    shell+=glint*(.18+.84*strip)*(1.-escape);
    vec3 seam=tint*(.054+.083*streak)+glint*(.08*hit.backlight+.17*hit.rim+.83*hit.cap);
    return lamp*mix(seam,shell,hit.separation);
}

// Follow the image formed by the rear of each bank into the next bank.
vec3 laminate(vec3 behind,vec2 p,int bank,vec3 dye,float pitch){
    const float index=1.53;
    const float criticalCos=sqrt(1.-1./(index*index));
    float aperture=.68+.06*max(0.,5.-pitch);
    vec3 light=vec3(0.),through=vec3(1.);
    for(int i=bank;i<3;i++){
        FinHit fin;
        if(!finHit(p,i,pitch,fin)||fin.dist<=-aperture)continue;
        vec4 a=fin.pose;
        vec2 q=fin.q;
        float depth=1.08*a.z*(params[137].z==0.?1.:max(.25,params[124].w));
        vec3 radii=vec3(a.zy,depth);
        vec3 surface=vec3(q,sqrt(max(.015,fin.z2)));
        vec3 grad=vec3(q.x,finSlope(q.y),surface.z)/radii;
        grad.y-=grad.x*a.w;
        float coverage=smoothstep(-aperture,aperture,fin.dist);

        vec3 N=normalize(grad);
        vec3 I=vec3(0.,0.,-1.);
        vec3 R=reflect(I,N);
        vec3 T=refract(I,N,1./index);
        // Intersect the second-order local approximation to the back surface.
        vec3 V=vec3(T.x-a.w*T.y,T.yz)/radii;
        float path=-2.*dot(grad,T)/max(1e-6,sq(V.x)+(.18+22.96*finSixth(q.y))*sq(V.y)+sq(V.z));
        vec3 hit=surface+path*V;
        vec3 rear=vec3(hit.x,finSlope(hit.y),hit.z)/radii;
        rear.y-=rear.x*a.w;
        rear=normalize(rear);
        vec3 B=reflect(T,rear);
        vec3 ray=refract(T,-rear,index);
        float escape=smoothstep(criticalCos,criticalCos+.073,dot(T,rear));
        float F=mix(sq((index-1.)/(index+1.)),1.,pow5(1.-N.z));
        light+=through*coverage*finLight(fin,p,i,pitch,dye,R,B,F,escape);

        // The unrefracted background and displaced image have disjoint
        // coverage at the silhouette. The polished rim spans both footprints.
        vec3 trans=exp2(-(.84-.42*dye)*path/depth);
        float inside=smoothstep(0.,.9,fin.dist);
        float outside=1.-smoothstep(-aperture,0.,fin.dist);
        through*=outside+trans*inside*(1.-F)*escape*fin.separation;
        // Project a finite travel distance to bound the footprint of grazing rays.
        if(fin.dist>0.)p+=(path*T.xy+ray.xy*(1.43*a.z))*(params[137].z==0.?1.:params[137].x);
    }
    return light+through*behind;
}

vec3 finsAt(vec2 p,vec3 bg){
    if(p.x<0.||p.x>size.x||p.y<field.y-1.||p.y>rule.y)return bg;
    float pitch=size.x/190.;
    vec3 dye=colorAt(p.x);
    float x=(p.x-lens.x)/size.x;
    dye=mix(dye,vec3(.19,.54,.49),.57*smoothstep(0.,.06,x)*bell((x-.122)*8.));
    float d=(p.y-lineY)/field.w;
    float sun=peak((x+.096)*13.), cool=peak((x-.46)*10.);
    vec3 glow=dye*(.002+.065*sun+.019*cool)*bell(d*7.2);
    glow*=params[137].z==0.?1.:params[137].y;
    return laminate(bg+glow,p,0,dye,pitch)+glow*.13;
}

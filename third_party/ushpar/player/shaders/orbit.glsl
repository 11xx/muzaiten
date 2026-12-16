// A travelling specular point and the arc it lights are evaluated in native
// pixels. Distance to the rim governs coverage even on a reduced background.
vec3 orbitAround(vec2 p,vec3 bg){
    vec4 box=params[135],o=params[134];
    float radius=.705*box.z*o.z;
    vec2 q=p-box.xy-.5*box.zw;
    float distanceToRing=length(q)-radius;
    float s=max(.55,box.z/342.);
    if(abs(distanceToRing)>51.*s || radius<1. || o.y<=0.)return bg;
    vec2 n=q/max(1.,length(q));
    float a=atan(n.y,n.x+1.e-8);
    float phase=o.x-.83;
    vec2 lightDir=vec2(cos(phase),sin(phase));
    vec2 x=vec2(dot(lightDir,n),dot(vec2(-lightDir.y,lightDir.x),n));
    float gleam=bell(length(q-radius*lightDir)/(3.8*s));
    float tail=smoothstep(-.5,1.,x.x)*(1.-smoothstep(-.03,.02,x.y));
    float arc=peak(4.*(x.x+.76))*smoothstep(-.42,.09,x.y);
    float d=distanceToRing/s;
    vec3 dye=mix(params[123].rgb,params[122].rgb,smoothstep(-.8,.6,n.x-.45*n.y));
    vec3 pale=mix(dye,params[132].rgb,.68);
    float lines=.071*peak(d*1.46)+.034*peak((d+6.)*1.8);
    float glow=(1.8*tail+3.*arc)*(.85*bell(d*.76)+.12*bell(d*.21)+.013*bell(d*.045));
    glow+=.18*tail*bell((d+5.+3.*sin(a*3.+phase))*.87);
    float marks=floor(170.*o.w+.5);
    float tickDistance=abs(fract(a*marks/6.2831853+.5)-.5)*6.2831853*radius/max(1.,marks);
    float hatch=step(1.,marks)*bell(tickDistance*1.33)*bell((d+11.)*.23);
    vec3 pin=pearl*7.*gleam+dye*2.*bell(length(q-radius*lightDir)/(10.*s));
    float darken=smoothstep(-.87,-.52,-n.y);
    return bg+darken*o.y*(dye*(lines+glow)+pale*(.14*hatch+.44*glow)+pin);
}

vec2 inCover(vec2 p){
    vec2 c=params[4].xy+.5*params[4].zw;
    float a=params[136].x;
    float si=sin(a),co=cos(a);
    return c+mat2(co,-si,si,co)*(p-c);
}

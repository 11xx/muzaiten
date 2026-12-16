layout(set=2,binding=0) uniform sampler2D letters;
layout(set=2,binding=1) uniform sampler2D albums;
layout(set=3,binding=0,std140) uniform Scene { vec4 params[192]; };
layout(set=3,binding=1,std140) uniform Front { vec4 front[190]; };
layout(set=3,binding=2,std140) uniform Middle { vec4 middle[190]; };
layout(set=3,binding=3,std140) uniform Back { vec4 back[190]; };
vec4 finAt(int bank,int j) {
    return bank==0?front[j]:bank==1?middle[j]:back[j];
}

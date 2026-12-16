#version 450
#extension GL_GOOGLE_include_directive : require
#include "bindings.glsl"

#include "environment.glsl"
void main(){
    vec2 p=gl_FragCoord.xy*params[69].xy;
    frag=vec4(environmentAt(p),1.);
}

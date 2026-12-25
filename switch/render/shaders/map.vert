// SPDX-License-Identifier: GPL-2.0-or-later
#version 460
// GX bytes use unsigned integer attributes except for normalized b3 colour.
layout(location=0) in uvec4 b0;
layout(location=1) in uvec4 b1;
layout(location=2) in uvec4 b2;
layout(location=3) in vec4 b3;
layout(location=4) in uvec4 b4;
layout(location=5) in uvec4 b5;
layout(location=0) out vec4 v_col0;
layout(location=1) out vec4 v_col1;
layout(location=2) out vec3 v_uv0;
layout(location=3) out vec3 v_uv1;
layout(location=4) out vec3 v_uv2;
layout(location=5) out vec3 v_uv3;
layout(location=6) out vec3 v_uv4;
layout(location=7) out vec3 v_uv5;
layout(location=8) out vec3 v_uv6;
layout(location=9) out vec3 v_uv7;
// Fog terms (see write_fog); only in the variant tools/embed_shaders.py builds with FOG.
#ifdef FOG
layout(location = 2, component = 3) out float v_fogW;
layout(location = 3, component = 3) out float v_fogD;
layout(location = 4, component = 3) out float v_fogX;
#endif
layout(std140,binding=0) uniform MapBlock {
    vec4 vp, efb, pick, fogA, fogColor, fogRange;
    vec4 pm[3], nm[3], proj[4], depth, mat, amb, flags, second;
    vec4 lp[8], lc[8], tex[15], info[5];
} V;
// Fog. GX: f = A / (B - z) * range(x) - C, with z = zw / w. Three terms that are
// linear in clip space travel in the unused fourth component of the first three
// texture coordinates: distance = x / y and range offset = z / w ratios, formed per
// pixel by apply_fog() in tools/embed_shaders.py, the way projected textures are.
// (Two locations of their own come out wrong on the console.)
#ifdef FOG
void write_fog(float zw, float w, float sx)
{
    v_fogW = w;
    v_fogD = V.fogA.w != 0.0 ? 0.0 : V.fogA.y * w - zw;
    v_fogX = V.fogA.w != 0.0 ? zw : (sx - V.fogRange.x) * V.fogRange.y * w;
}
#endif
float f32(uvec4 x) {return uintBitsToFloat((x.x<<24u)|(x.y<<16u)|(x.z<<8u)|x.w);}
float s16(uvec2 x) {
    return float(bitfieldExtract(int((x.x<<8u)|x.y),0,16));
}
vec3 coord(int i, vec3 p, vec3 n, vec3 color, vec2 a, vec2 b) {
    vec4 t=V.info[i];
    int r=int(t.x);
    vec3 v=r==0?p:r==1?n:r==2?color:r==5?vec3(a,1):r==6?vec3(b,1):vec3(0);
    if(t.y!=0.0) return vec3(v.xy,1);
    vec4 q=vec4(v.xy,t.z!=0.0?v.z:1.0,1);
    int k=3*i;
    return vec3(dot(V.tex[k],q),dot(V.tex[k+1],q),t.w!=0.0?dot(V.tex[k+2],q):1.0);
}
// The sixth set sits in the slots of lights 4-7: such draws have at most four.
vec3 coord5(vec3 p, vec3 n, vec3 color, vec2 a, vec2 b) {
    vec4 t=V.lp[7];
    int r=int(t.x);
    vec3 v=r==0?p:r==1?n:r==2?color:r==5?vec3(a,1):r==6?vec3(b,1):vec3(0);
    if(t.y!=0.0) return vec3(v.xy,1);
    vec4 q=vec4(v.xy,t.z!=0.0?v.z:1.0,1);
    return vec3(dot(V.lp[4],q),dot(V.lp[5],q),t.w!=0.0?dot(V.lp[6],q):1.0);
}
vec4 packColor(vec4 c) {return floor(clamp(c,0.0,1.0)*255.0+0.5)/255.0;}
void main() {
    bool real=V.nm[0].w==0.0;  // float positions, packed another way: see mapDraw() in gx.cpp
    vec3 p=vec3(s16(b0.xy),s16(b0.zw),s16(b1.xy))*V.nm[0].w;
    ivec3 raw=ivec3(b1.zw,b2.x);
    if(real) { p=vec3(f32(b0),f32(b1),f32(b2)); raw=ivec3(b5.xyz); }
    vec3 n=vec3(bitfieldExtract(raw,0,8))*(V.depth.z/64.0);
    bool wide=V.nm[2].w<0.0;
    if(wide) n=vec3(s16(b1.zw),s16(b2.xy),s16(b2.zw))*(V.depth.z/16384.0);
    vec2 a=vec2(s16(b4.xy),s16(b4.zw))*abs(V.nm[2].w);
    vec2 b=vec2(s16(b5.xy),s16(b5.zw))/16384.0;
    vec4 point=vec4(p,1);
    vec3 view=vec3(dot(V.pm[0],point),dot(V.pm[1],point),dot(V.pm[2],point));
    vec3 normal=vec3(dot(V.nm[0].xyz,n),dot(V.nm[1].xyz,n),dot(V.nm[2].xyz,n));
    int slot=real?0:int(b2.y);
    if(!wide && slot!=0) {
        int k=slot*6-3;
        view=vec3(dot(V.tex[k],point),dot(V.tex[k+1],point),dot(V.tex[k+2],point));
        normal=vec3(dot(V.tex[k+3].xyz,n),dot(V.tex[k+4].xyz,n),dot(V.tex[k+5].xyz,n));
    }
    vec4 col=vec4(V.flags.x!=0.0?b3.rgb:V.mat.rgb,V.flags.y!=0.0?b3.a:V.mat.a);
    if(V.flags.w!=0.0) {
        vec3 lit=V.flags.z!=0.0?b3.rgb:V.amb.rgb;
        normal/=max(length(normal),1e-6);  // as in unit_normal() in gx.cpp
        if(V.flags.w>2.5) {
            // Falloff or specular: see add_attenuated_lights() in gx.cpp.
            for(int i=0;i<int(V.depth.w);++i) {
                vec4 dir=V.lp[4+2*i];
                vec3 ca=V.lp[5+2*i].xyz, da=V.lc[4+2*i].xyz;
                vec3 l=dir.w!=0.0?V.lp[i].xyz:V.lp[i].xyz-view;
                float y=length(l);
                l/=max(y,1e-6);
                float x=max(0.0,dot(l,dir.xyz));
                if(dir.w!=0.0) { x=dot(normal,l)>=0.0?max(0.0,dot(normal,dir.xyz)):0.0; y=x; }
                float den=dot(da,vec3(1.0,y,y*y));
                float m=den!=0.0?max(0.0,dot(ca,vec3(1.0,x,x*x)))/den:0.0;
                if(V.flags.w>3.5) m*=max(0.0,dot(normal,l));
                lit+=V.lc[i].rgb*m;
            }
        } else for(int i=0;i<int(V.depth.w);++i) {
            vec3 d=V.lp[i].xyz-view;
            float m=V.flags.w==1.0?1.0:max(0.0,dot(normal,d/max(length(d),1e-6)));
            lit+=V.lc[i].rgb*m;
        }
        col.rgb*=clamp(lit,0.0,1.0);
    }
    v_col0=packColor(col);
    v_col1=packColor(V.second);
    v_uv0=V.nm[1].w>0.0?coord(0,p,n,col.rgb,a,b):vec3(0,0,1);
    v_uv1=v_uv2=v_uv3=v_uv4=v_uv5=v_uv6=v_uv7=vec3(0,0,1);
    if(V.nm[1].w>=2.0) v_uv1=coord(1,p,n,col.rgb,a,b);
    if(V.nm[1].w>=3.0) v_uv2=coord(2,p,n,col.rgb,a,b);
    if(V.nm[1].w>=4.0) v_uv3=coord(3,p,n,col.rgb,a,b);
    if(V.nm[1].w>=5.0) v_uv4=coord(4,p,n,col.rgb,a,b);
    if(V.nm[1].w>=6.0) v_uv5=coord5(p,n,col.rgb,a,b);
    if(V.pick.x==1.0) v_uv0=v_uv1;
    if(V.pick.x==2.0) v_uv0=v_uv2;
    float w=-view.z;
    vec2 xy=vec2(V.proj[0].x*view.x+V.proj[0].z*view.z,V.proj[1].y*view.y+V.proj[1].z*view.z);
    float z=V.proj[2].z*view.z+V.proj[2].w;
    // Not clamped here: a triangle that reaches behind the camera would get a tilted
    // depth. The rasterizer clamps per pixel (depthClampEnable).
    float depth=((w!=0.0?z/w:0.0)*V.depth.x+V.depth.y)/16777215.0;
    vec2 screen=V.vp.xy+(vec2(0.5)+xy*(1.0/w)*vec2(0.5,-0.5))*V.vp.zw;
    gl_Position=vec4((screen.x/V.efb.x-1.0)*w,(1.0-screen.y/264.0)*w,depth*w,w);
#ifdef FOG
    write_fog((z*V.depth.x+V.depth.y*w)/16777215.0,w,screen.x);
#endif
}

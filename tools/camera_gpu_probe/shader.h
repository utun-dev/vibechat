/* Фрагментные программы стенда. RAW и целевая геометрия передаются через uniforms.
 * position задаётся в верхней системе координат камеры; crop согласуется с фазой Bayer. */
#pragma once
static const char vertex_shader[] =
    "#version 300 es\n"
    "void main(){ vec2 p=vec2((gl_VertexID<<1)&2,gl_VertexID&2); gl_Position=vec4(p*2.-1.,0.,1.); }";
static const char raw_shader[] =
    "precision highp float; precision highp int;\n"
    "uniform ivec2 outputSize,origin,extent; uniform vec4 black,gain; uniform float white; uniform int cfa; uniform mat3 color;\n"
    "vec3 rgbAt(ivec2 cell){\n"
    "#ifdef PAIR_UPLOAD\n"
    "  ivec2 p=ivec2(cell.x,2*cell.y);vec4 raw=vec4(texelFetch(source,p,0).rg,texelFetch(source,p+ivec2(0,1),0).rg);\n"
    "#else\n"
    "  ivec2 p=2*cell; vec4 raw=vec4(rawAt(p),rawAt(p+ivec2(1,0)),rawAt(p+ivec2(0,1)),rawAt(p+ivec2(1,1)));\n"
    "#endif\n"
    "  vec4 v=max(raw-black,vec4(0.))/(vec4(white)-black);\n"
    "  if(cfa==1)v=v.yxwz; else if(cfa==2)v=v.zxwy; else if(cfa==3)v=v.wyzx;\n"
    "  v*=gain; return vec3(v.x,(v.y+v.z)*.5,v.w); }\n"
    "vec3 pixel(ivec2 xy){\n"
    "#ifdef EXACT_CELL\n"
    "  vec3 c=rgbAt(origin/2+xy);\n"
    "#else\n"
    "  vec2 pos=(vec2(origin)+(vec2(xy)+.5)*vec2(extent)/vec2(outputSize))*.5-.5;\n"
    "  ivec2 last=(origin+extent)/2-1; pos=clamp(pos,vec2(origin/2),vec2(last)); ivec2 a=ivec2(floor(pos)); vec2 f=fract(pos);\n"
    "  vec3 c=rgbAt(a); if(any(greaterThan(f,vec2(.0001)))){\n"
    "    c=mix(mix(c,rgbAt(min(a+ivec2(1,0),last)),f.x),mix(rgbAt(min(a+ivec2(0,1),last)),rgbAt(min(a+1,last)),f.x),f.y); }\n"
    "#endif\n"
    "  c=clamp(color*c,0.,1.); return mix(4.5*c,1.099*pow(c,vec3(.45))-.099,step(vec3(.018),c)); }\n"
    "vec3 toYuv(vec3 c){ float y=dot(c,vec3(.2126,.7152,.0722));\n"
    "  return vec3(16.+219.*y,128.+224.*(c.b-y)/1.8556,128.+224.*(c.r-y)/1.5748); }\n";

static const char read_uint[]="uniform highp usampler2D source; highp float rawAt(highp ivec2 p){return float(texelFetch(source,p,0).r);}\n";
static const char read_norm[]="uniform highp sampler2D source; highp float rawAt(highp ivec2 p){return floor(texelFetch(source,p,0).r*65535.+.5);}\n";

static const char packed_shader[]=
    "layout(local_size_x=8,local_size_y=8) in; layout(std430,binding=0) writeonly buffer Target { uint nv[]; };\n"
            "void main(){ ivec2 q=ivec2(gl_GlobalInvocationID.xy)*ivec2(4,2); if(any(greaterThanEqual(q,outputSize)))return;\n"
            "  uint y0=0u,y1=0u,uv=0u; vec2 sum=vec2(0); for(int k=0;k<4;k++){\n"
            "    vec3 a=toYuv(pixel(q+ivec2(k,0))),b=toYuv(pixel(q+ivec2(k,1)));\n"
            "    y0|=uint(round(a.x))<<(8*k);y1|=uint(round(b.x))<<(8*k);sum+=a.yz+b.yz;\n"
            "    if((k&1)==1){uvec2 c=uvec2(round(sum*.25));uv|=(c.x|(c.y<<8))<<(8*(k-1));sum=vec2(0);}}\n"
            "  int i=(q.y*outputSize.x+q.x)/4;nv[i]=y0;nv[i+outputSize.x/4]=y1;nv[(outputSize.y*outputSize.x+q.y/2*outputSize.x+q.x)/4]=uv;}\n";

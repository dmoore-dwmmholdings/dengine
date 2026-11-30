// shaders/sprite2d/sprite2d_common.slang: the 2D material ABI (DENG-985). A custom 2D material
// shader imports this module ("sprite2d/sprite2d_common" from a game shader) and declares:
//
//   [shader("vertex")]
//   Sprite2DVertex vs_main(uint v:SV_VertexID,uint i:SV_InstanceID,uniform Sprite2DPush p)
//   {return de_sprite2d_vertex(v,i,p);}
//   [shader("fragment")]
//   float4 ps_main(Sprite2DVertex v,uniform Sprite2DPush p):SV_Target{...}
//
// The fragment returns premultiplied colour. p.params holds the material's 64 parameter bytes,
// p.textures its four extra textures (0 = none: de_sprite2d_texture returns white), v.custom the
// quad's custom vec4, v.local the 0..1 position in the quad. In a post draw p.scene is the copy
// of the view colour (de_sprite2d_scene). Layouts match src/render/sprite/material_2d.h.
module sprite2d_common;
import bindless;
public struct Sprite2DQuad {public float4 rect,uv,color,custom;public float rotation;public uint texture,sampler,flags;};
public struct Sprite2DPush {public uint quads,first;public float width,height;public uint4 textures;public uint sampler,scene;public float white;public uint reserved;public float4 params[4];};
public struct Sprite2DVertex {public float4 position:SV_Position;public float2 uv:TEXCOORD0;public float2 local:TEXCOORD1;public float4 color:COLOR0;public float4 custom:TEXCOORD2;public nointerpolation uint index:TEXCOORD3;};
/// Quad flag: the base colour is the scene copy (post draws).
public static const uint DE_SPRITE2D_FLAG_SCENE = 1u;
public static const uint DE_SPRITE2D_FLAG_FULL = 2u; // the quad covers the whole output (posts)
public Sprite2DVertex de_sprite2d_vertex(uint vertex,uint instance,Sprite2DPush p){
 float2 c=vertex==0?float2(0,0):vertex==1?float2(1,0):vertex==2?float2(0,1):vertex==3?float2(0,1):vertex==4?float2(1,0):float2(1,1);
 uint index=p.first+instance;Sprite2DQuad q=de_robuffer<Sprite2DQuad>(p.quads)[index];
 if((q.flags&DE_SPRITE2D_FLAG_FULL)!=0) q.rect=float4(0,0,p.width,p.height);
 float2 half_size=q.rect.zw*.5;float2 d=(c-.5)*q.rect.zw;float s=sin(q.rotation),k=cos(q.rotation);
 float2 pos=q.rect.xy+half_size+float2(d.x*k-d.y*s,d.x*s+d.y*k);
 Sprite2DVertex v;v.position=float4(pos.x/p.width*2-1,1-pos.y/p.height*2,0,1);v.uv=lerp(q.uv.xy,q.uv.zw,c);
 v.local=c;v.color=q.color;v.custom=q.custom;v.index=index;return v;
}
public Sprite2DQuad de_sprite2d_quad(Sprite2DPush p,Sprite2DVertex v){return de_robuffer<Sprite2DQuad>(p.quads)[v.index];}
/// The material's texture `slot` (0..3) at `uv`; white when the slot is empty.
public float4 de_sprite2d_texture(Sprite2DPush p,uint slot,float2 uv){
 uint t=p.textures[slot&3u];if(t==DE_BINDLESS_INVALID) return float4(1,1,1,1);
 return de_tex2d(t).Sample(de_sampler(p.sampler),uv);
}
/// The scene copy at `uv` (post draws only; transparent black elsewhere).
public float4 de_sprite2d_scene(Sprite2DPush p,float2 uv){
 if(p.scene==DE_BINDLESS_INVALID) return float4(0,0,0,0);
 return de_tex2d(p.scene).Sample(de_sampler(p.sampler),uv);
}
/// The quad's texture times its colour, premultiplied (the scene copy for a post quad).
public float4 de_sprite2d_base(Sprite2DPush p,Sprite2DVertex v){
 Sprite2DQuad q=de_sprite2d_quad(p,v);
 if((q.flags&DE_SPRITE2D_FLAG_SCENE)!=0) return de_sprite2d_scene(p,v.uv)*v.color;
 float4 s=float4(1,1,1,1);
 if(q.texture!=DE_BINDLESS_INVALID) s=de_tex2d(q.texture).Sample(de_sampler(q.sampler),v.uv);
 float a=s.a*v.color.a;return float4(s.rgb*v.color.rgb*a,a);
}
/// Applies the output's white level (the UI stage's HDR paper white; 1 in the scene stage).
public float4 de_sprite2d_finish(Sprite2DPush p,float4 color){color.rgb*=p.white;return color;}

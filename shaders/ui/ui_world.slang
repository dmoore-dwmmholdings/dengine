import bindless;
import ui_common;
import "../scene/scene_types";
import "../lighting/lighting_common";
import "../materials/standard/standard";
struct WorldQuad {UiQuad quad;float4 clip;};
struct WorldRoot {float4 rows[3];float4 panel;};
struct WorldPush {uint scene,slot,lighting,entry;DeClusterLists clusters;uint data,first,roots,root;};
struct WorldVertex {
 float4 position:SV_Position;
 float2 uv:TEXCOORD0;float2 local:TEXCOORD1;float2 panel:TEXCOORD2;
 float3 world:TEXCOORD3;nointerpolation uint index:TEXCOORD4;
};
// DENG-1220: the panel's columns (rotation times scale) in render space. Billboard modes (panel.w>>1)
// swap the rotation for the camera-facing one and keep the column lengths. Must match
// de_ui__world_pose in world_pointer.c, which the pointer and picks use.
void world_basis(WorldRoot root,DeSceneConstants sc,out float3 cx,out float3 cy,out float3 cz){
 cx=float3(root.rows[0].x,root.rows[1].x,root.rows[2].x);
 cy=float3(root.rows[0].y,root.rows[1].y,root.rows[2].y);
 cz=float3(root.rows[0].z,root.rows[1].z,root.rows[2].z);
 uint mode=(((uint)root.panel.w)>>1)&3u;
 if(mode==0||mode>2)return;
 float3 s=float3(length(cx),length(cy),length(cz));
 float3 fx,fy,fz;
 if(mode==1){fx=sc.view[0].xyz;fy=sc.view[1].xyz;fz=sc.view[2].xyz;}
 else{
  float3 u=normalize(cy);
  float3 d=sc.camera_position.xyz-float3(root.rows[0].w,root.rows[1].w,root.rows[2].w);
  d-=u*dot(d,u);float l=length(d);
  if(!(l>=1e-6))return;
  fz=d/l;fy=u;fx=cross(fy,fz);
 }
 cx=fx*s.x;cy=fy*s.y;cz=fz*s.z;
}
[shader("vertex")]
WorldVertex vs_world(uint vertex:SV_VertexID,uint instance:SV_InstanceID,uniform WorldPush p){
 float2 c=vertex==0?float2(0,0):vertex==1?float2(1,0):vertex==2?float2(0,1):vertex==3?float2(0,1):vertex==4?float2(1,0):float2(1,1);
 uint index=p.first+instance;WorldQuad q=de_robuffer<WorldQuad>(p.data)[index];WorldRoot root=de_robuffer<WorldRoot>(p.roots)[p.root];
 float2 pixel=q.quad.rect.xy+c*q.quad.rect.zw;
 float4 local=float4(pixel.x/root.panel.z-root.panel.x*.5,root.panel.y*.5-pixel.y/root.panel.z,0,1);
 DeSceneConstants sc=de_robuffer<DeSceneConstants>(p.scene)[p.slot];
 float3 center=float3(root.rows[0].w,root.rows[1].w,root.rows[2].w);
 // Same arithmetic as before billboards for a flat panel, so its output does not change.
 float3 offset=float3(dot(root.rows[0].xyz,local.xyz),dot(root.rows[1].xyz,local.xyz),dot(root.rows[2].xyz,local.xyz));
 WorldVertex v;v.world=float3(dot(root.rows[0],local),dot(root.rows[1],local),dot(root.rows[2],local));
 if(((((uint)root.panel.w)>>1)&3u)!=0){
  float3 bx,by,bz;world_basis(root,sc,bx,by,bz);
  offset=bx*local.x+by*local.y;v.world=center+offset;
 }
 // Cancel the camera translation before adding subpixel glyph geometry. Combining
 // large origin-relative coordinates in view_proj loses MSDF edge precision.
 float3 relative=center-sc.camera_position.xyz;
 relative+=offset;
 float4 view=float4(dot(sc.view[0].xyz,relative),dot(sc.view[1].xyz,relative),dot(sc.view[2].xyz,relative),1);
 v.position=float4(dot(sc.proj[0],view),dot(sc.proj[1],view),dot(sc.proj[2],view),dot(sc.proj[3],view));
 // DENG-1346: panel.w bits 3+ hold the sort key as key+1024 (0: no key). The same bias as
 // DeMeshRenderer.sort_key in forward_transparent.slang; key 0 leaves the position untouched.
 uint key_bits=((uint)root.panel.w)>>3;
 if(key_bits!=0u)v.position.z*=1.0+float((int)key_bits-1024)*(1.0/8192.0);
 v.uv=lerp(q.quad.uv.xy,q.quad.uv.zw,c);v.local=c*q.quad.rect.zw;v.panel=pixel;v.index=index;return v;
}
[shader("fragment")]
float4 ps_world(WorldVertex v,uniform WorldPush p):SV_Target{
 WorldQuad q=de_robuffer<WorldQuad>(p.data)[v.index];
 if(any(v.panel<q.clip.xy)||any(v.panel>=q.clip.xy+q.clip.zw)) discard;
 float4 color;
 if(de_ui_has_mask(q.quad)){WorldQuad chain=de_robuffer<WorldQuad>(p.data)[de_ui_mask_slot(q.quad)];color=de_ui_sample_masked(q.quad,chain.quad,v.uv,v.local);}else color=de_ui_sample(q.quad,v.uv,v.local);
 if(color.a<=0) discard;
 WorldRoot root=de_robuffer<WorldRoot>(p.roots)[p.root];
 DeLightingView lv=de_robuffer<DeLightingView>(p.lighting)[p.entry];
 if((((uint)root.panel.w)&1u)!=0){
  // Opaque screen-space estimates are not measurements of this forward receiver.
  lv.inputs.ao=0;lv.inputs.rt_shadow_visibility=0;lv.inputs.rt_shadow_keys=0;
  lv.inputs.restir_diffuse=0;lv.inputs.restir_specular=0;
  if((lv.inputs.reserved0&DE_INPUT_CONTACT_METADATA)!=0){lv.inputs.contact_shadows=0;lv.inputs.reserved0&=~DE_INPUT_CONTACT_METADATA;}
  if((lv.inputs.reserved0&DE_INPUT_SPECULAR_OPAQUE)!=0)lv.inputs.indirect_specular=0;
  if((lv.inputs.reserved0&DE_INPUT_DIFFUSE_OPAQUE)!=0)lv.inputs.indirect_diffuse=0;
  lv.inputs.reserved0&=~DE_INPUT_AO_GTAO;
  DeSceneConstants sc=de_robuffer<DeSceneConstants>(p.scene)[p.slot];
  float3 view=normalize(sc.camera_position.xyz-v.world);
  float3 x,y,zb;world_basis(root,sc,x,y,zb);
  float3 normal=normalize(cross(x,y));if(dot(normal,view)<0)normal=-normal;
  SurfaceData s=de_surface_default();s.base_color=color.rgb/max(color.a,1e-6);s.normal=normal;s.specular=0;s.brdf_lut=lv.brdf_lut;
  uint2 pixel=uint2(v.position.xy);float depth=-dot(sc.view[2],float4(v.world,1));uint cluster=de_cluster_index(lv,pixel,depth);
  DeDirect direct=evaluate_direct_clustered<StandardModel>(s,v.world,view,pixel,lv,p.clusters,cluster,false);
  float3 indirect_diffuse,indirect_specular;
  evaluate_indirect_split(s,v.world,view,pixel,lv,indirect_diffuse,indirect_specular);
  color.rgb=(direct.diffuse+direct.specular+indirect_diffuse+indirect_specular)*color.a;
 }
 color.rgb*=lv.pre_exposure;return color;
}

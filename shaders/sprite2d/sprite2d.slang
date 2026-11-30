// shaders/sprite2d/sprite2d.slang: the built-in 2D material (DENG-985): the quad's texture times
// its colour, times the material's texture slot 0. See sprite2d_common.slang for the ABI.
import bindless;
import push_constants;
import sprite2d_common;
[shader("vertex")]
Sprite2DVertex vs_main(uint vertex:SV_VertexID,uint instance:SV_InstanceID,uniform Sprite2DPush p){return de_sprite2d_vertex(vertex,instance,p);}
[shader("fragment")]
float4 ps_main(Sprite2DVertex v,uniform Sprite2DPush p):SV_Target{
 float4 tint=de_sprite2d_texture(p,0,v.uv);
 return de_sprite2d_finish(p,de_sprite2d_base(p,v)*tint);
}

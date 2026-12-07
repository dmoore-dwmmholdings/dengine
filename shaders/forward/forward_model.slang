// shaders/forward/forward_model.slang: the game hook of the opaque forward path (DENG-1317).
// de_material_model_set_forward (include/dengine/de_render.h) takes a shader asset whose source
// imports this module and defines the entry point `ps_forward_model`:
//
//     import "forward/forward_model";   // relative to the source: the engine's shaders/
//     import "materials/standard/standard";
//     // The extension of Standard (as Bevy's ExtendedMaterial<StandardMaterial, E>): resolve
//     // the Standard surface, then change it.
//     struct FoilModel : IMaterialModel { ... resolve_gbuffer calls StandardModel ... }
//     [shader("fragment")]
//     float4 ps_forward_model(FwdVertex i, uniform ForwardParams pc) : SV_Target
//     { return de_forward_shade_model<FoilModel>(i, pc); }
//
// The model is the one registered with de_material_model_register (its resolve kernel serves the
// deferred path with the same type). Its load_params gets the material's raw block (rows and
// texture slots 5 and up as the game's cook wrote them); resolve_gbuffer gets the interpolated
// attributes and the texture footprint from the hardware derivatives. The surface is then lit as
// the engine lights Standard (diffuse and GGX, clear coat, sheen, the one specular lobe), exactly
// as deferred lighting lights a game model. Opaque and alpha-masked surfaces only: transmission in
// the returned features is ignored.
module forward_model;

__exported import forward_shade;
__exported import "../materials/material_interface";

/// The colour of fragment `i` with model `M` resolving its surface.
public float4 de_forward_shade_model<M : IMaterialModel>(FwdVertex i, uniform ForwardParams pc)
{
    return shade_forward<DE_FWD_COAT_SHEEN, 1, 2, M>(i, pc);
}

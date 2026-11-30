// shaders/materials/layered/layered_resolve.slang: engine shader `material_layered` (DENG-935),
// the resolve kernel of the "layered" material model (layered.slang). de_material_model_layered
// (src/render/materials/layered_material.c) registers it like a game model.
import bindless;
import push_constants;
import "../../scene/scene_types";
import "../../visbuffer/resolve_model";
import layered;

[shader("compute")]
[numthreads(64, 1, 1)]
void cs_resolve_model(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID,
                      uniform ResolveParams pc)
{
    de_resolve_tiles<LayeredModel>(group, thread.x, pc);
}

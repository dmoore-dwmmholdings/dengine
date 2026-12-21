// DENG-1402: per-light indirect dispatch arguments for the RT shadow-ray loops.
// The CPU loop runs to a capacity bound (4 directional slots + scene lights + emissive proxies);
// the real per-view counts live only in the lighting counters. Iteration i writes 24 bytes at
// i*24: the shading-kernel groups (x, y, z) then the batch-trace groups (x, y, z). A light past
// the live count gets zero groups. Its kernels would write a no-ray sentinel and return early,
// so skipping them leaves the output unchanged.
import push_constants;
struct LightArgsPush { uint counters, args, iterations, local_capacity; uint kernel_x, kernel_y, trace_x, trace_y; };
[shader("compute")]
[numthreads(64,1,1)]
void cs_light_args(uint3 id:SV_DispatchThreadID,uniform LightArgsPush p) {
    uint i=id.x;if(i>=p.iterations)return;
    bool local=i>=4;uint index=local?i-4:i;
    uint count=local?min(de_bytes(p.counters).load(0),p.local_capacity):min(de_bytes(p.counters).load(4),4u);
    bool live=index<count;
    de_rwbytes(p.args).store3(i*24,live?uint3(p.kernel_x,p.kernel_y,1):uint3(0,0,0));
    de_rwbytes(p.args).store3(i*24+12,live?uint3(p.trace_x,p.trace_y,1):uint3(0,0,0));
}

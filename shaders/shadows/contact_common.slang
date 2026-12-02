module contact_common;
import bindless;
public struct ContactLightRecord
{
    public uint2 entity;
    public uint kind;
    public uint channel;
    public float4 position_range;
    public float4 direction_radius;
    public float4 limits; // DENG-1270: x ray length, y thickness (0 = global), z opted in
};
public ContactLightRecord de_contact_record(uint metadata, uint index)
{
    // Header16 + record64 (DENG-1270 grew the record from 48 bytes); raw bytes avoid padding.
    DeBytes b = de_bytes(metadata);
    uint o = 16u + index * 64u;
    ContactLightRecord r;
    uint4 identity = b.load4(o);
    r.entity = identity.xy; r.kind = identity.z; r.channel = identity.w;
    r.position_range = asfloat(b.load4(o + 16u));
    r.direction_radius = asfloat(b.load4(o + 32u));
    r.limits = asfloat(b.load4(o + 48u));
    return r;
}
public uint de_contact_find(uint metadata, uint2 entity)
{
    if (metadata == 0u) return 0u;
    uint count = min(de_bytes(metadata).load(8u), 4u);
    for (uint i = 0u; i < count; ++i)
        if (all(de_contact_record(metadata, 1u + i).entity == entity)) return i + 1u;
    return 0u;
}

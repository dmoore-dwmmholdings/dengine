// shaders/materials/material_params.slang: the material parameter block (SPEC §12.6; DENG-302).
// One block per material instance in the GPU scene's material table (one bindless buffer, stride
// 256 bytes), read through its bindless index:
//
//     DeGpuMaterial m = de_robuffer<DeGpuMaterial>(sc.materials)[slot];
//
// scene/scene_types.slang re-exports this module, so every pass that imports scene_types sees
// DeGpuMaterial. The C mirror is the X-macro table of src/render/materials/material_params.h; the
// test render_material_instances.material_params_layout_match parses this file and compares every
// field and constant with it: change both together.
//
// Layout rules (as scene_types.slang): uint, float, uint4 and float4 fields, every 16-byte field
// at a multiple of 16, the struct a multiple of 16 bytes.
//
// The header comes first: `model` at offset 0 (material classification and the resolve read it
// there, DENG-237 / DENG-298), then the feature bits the CPU derives from the parameter values
// (DE_MATERIAL_FEATURE_* of material_interface.slang; they select the resolve permutation), the
// flags and the alpha mode. The ten float4 rows are the Standard parameters (de_standard_material),
// the last row holds the texture slots (bindless index, bit 31 the UV set) and the diffuse
// transmission colour (unorm 10:10:10). Read them with the accessors below.
module material_params;

/// DeGpuMaterial.flags
public static const uint DE_GPU_MATERIAL_READY = 1; // the material is loaded
public static const uint DE_GPU_MATERIAL_DOUBLE_SIDED = 2;
public static const uint DE_GPU_MATERIAL_UNLIT = 4;
public static const uint DE_GPU_MATERIAL_SPRITE = 8; // a DeSprite's block (atlas uv in subsurface)
// a layered material's block (DENG-935): rows specular..subsurface and texture slots 5..18 hold
// the layer stack (materials/layered/layered.slang); readers other than the layered resolve use
// de_material_standard_view
public static const uint DE_GPU_MATERIAL_LAYERED = 16;
// DENG-1179: a blended material's composite (de_material_blend; none = over). ADD adds light only;
// MULTIPLY draws in the forward pass's multiply class (forward_transparent.slang)
public static const uint DE_GPU_MATERIAL_BLEND_ADD = 32;
public static const uint DE_GPU_MATERIAL_BLEND_MULTIPLY = 64;

/// DeGpuMaterial.alpha_mode (de_cooked_alpha_mode)
public static const uint DE_GPU_MATERIAL_ALPHA_OPAQUE = 0;
public static const uint DE_GPU_MATERIAL_ALPHA_MASK = 1;
public static const uint DE_GPU_MATERIAL_ALPHA_BLEND = 2;

/// Texture slots per material (de_cooked_tex_slot): 19 words in textures[0..4], each the slot's
/// sampled bindless index (0 = none) with DE_GPU_MATERIAL_TEXTURE_UV1 set when it samples UV1
/// and the channel code in bits 22-29 (DENG-1251).
/// The 20th word (textures[4].w) holds the diffuse transmission colour as 1 - colour in unorm
/// 10:10:10 (r in bits 0-9), so a zeroed block has the KHR default, white.
public static const uint DE_GPU_MATERIAL_TEXTURES = 19;
public static const uint DE_GPU_MATERIAL_TEXTURE_UV1 = 0x80000000;
public static const uint DE_GPU_MATERIAL_TEXTURE_POINT = 0x40000000;
/// DENG-1251: bits 22-29 of a texture word hold the slot's channel code (0 = the slot's own
/// channels; render/formats/de_cooked_material.h), bits 0-21 the bindless index.
public static const uint DE_GPU_MATERIAL_TEXTURE_CHANNEL_SHIFT = 22;
public static const uint DE_GPU_MATERIAL_TEXTURE_CHANNEL_MASK = 0x3FC00000;
public static const uint DE_GPU_MATERIAL_TEXTURE_INDEX_MASK = 0x003FFFFF;

/// One material instance (256 bytes).
public struct DeGpuMaterial
{
    public uint model;         // material model id (DE_GPU_MATERIAL_MODEL_*, < DE_GPU_MATERIAL_MODELS)
    public uint features;      // DE_MATERIAL_FEATURE_* the parameters use (derived on the CPU)
    public uint flags;         // DE_GPU_MATERIAL_*
    public uint alpha_mode;    // DE_GPU_MATERIAL_ALPHA_*
    public float4 base_color;
    public float4 emissive;    // rgb, strength
    public float4 pbr;         // metallic, roughness, normal_scale, alpha_cutoff
    public float4 specular;    // specular_color rgb, specular
    public float4 clearcoat;   // clearcoat, clearcoat_roughness, ior, transmission
    public float4 sheen;       // sheen_color rgb, sheen_roughness
    public float4 volume;      // attenuation_color rgb, attenuation_distance
    public float4 extra;       // thickness, diffuse_transmission, subsurface, anisotropy
    public float4 iridescence; // iridescence, ior, thickness_min, thickness_max
    public float4 subsurface;  // subsurface_radius rgb, anisotropy_rotation
    public uint4 textures[5];  // per de_cooked_tex_slot: bindless index | UV1 bit; [4].w dt colour
};

/// The bindless index of texture slot `s` (< DE_GPU_MATERIAL_TEXTURES) of `m`, 0 = none.
#if defined(DE_SHADER_TARGET_METAL) && defined(DE_VIS_RESOLVE_INLINE)
[ForceInline]
#endif
public uint de_material_texture(DeGpuMaterial m, uint s)
{
    return m.textures[s >> 2][s & 3u] & DE_GPU_MATERIAL_TEXTURE_INDEX_MASK;
}

float de_material__channel(float4 v, uint c)
{
    return c == 0u ? v.x : (c == 1u ? v.y : (c == 2u ? v.z : v.w)); // no runtime vector index
}

/// DENG-1251: the texel `v` of texture slot `s` of `m` with the slot's channel key applied:
/// output channel i is source channel (swizzle >> 2i) & 3, swizzle = code ^ 0xE4. Code 0 (no key)
/// returns `v` unchanged.
#if defined(DE_SHADER_TARGET_METAL) && defined(DE_VIS_RESOLVE_INLINE)
[ForceInline]
#endif
public float4 de_material_channels(DeGpuMaterial m, uint s, float4 v)
{
    uint code = (m.textures[s >> 2][s & 3u] & DE_GPU_MATERIAL_TEXTURE_CHANNEL_MASK) >>
                DE_GPU_MATERIAL_TEXTURE_CHANNEL_SHIFT;
    if (code == 0u)
        return v;
    uint swz = code ^ 0xE4u;
    return float4(de_material__channel(v, swz & 3u), de_material__channel(v, (swz >> 2) & 3u),
                  de_material__channel(v, (swz >> 4) & 3u), de_material__channel(v, swz >> 6));
}

/// The UV set (0 or 1) texture slot `s` of `m` samples.
#if defined(DE_SHADER_TARGET_METAL) && defined(DE_VIS_RESOLVE_INLINE)
[ForceInline]
#endif
public uint de_material_texcoord(DeGpuMaterial m, uint s)
{
    return m.textures[s >> 2][s & 3u] >> 31;
}

/// The diffuse transmission colour factor (KHR_materials_diffuse_transmission), linear RGB.
public float3 de_material_diffuse_transmission_color(DeGpuMaterial m)
{
    uint p = m.textures[4].w;
    return 1.0 - float3(float(p & 1023u), float((p >> 10) & 1023u), float((p >> 20) & 1023u)) /
                     1023.0;
}

/// The Standard view of `m`: `m` itself, except that a layered block (DE_GPU_MATERIAL_LAYERED,
/// DENG-935) has its layer rows and layer texture slots reset to the Standard defaults, so a
/// reader that shades it with the Standard model (deferred lighting, SSS, forward, ray tracing)
/// sees a plain dielectric/metal with the block's base, emissive and pbr rows and slots 0..4.
public DeGpuMaterial de_material_standard_view(DeGpuMaterial m)
{
    if ((m.flags & DE_GPU_MATERIAL_LAYERED) == 0u)
        return m;
    m.specular = float4(1.0, 1.0, 1.0, 1.0);
    m.clearcoat = float4(0.0, 0.0, 1.5, 0.0);
    m.sheen = float4(0.0);
    m.volume = float4(1.0, 1.0, 1.0, 1e30);
    m.extra = float4(0.0);
    m.iridescence = float4(0.0, 1.3, 100.0, 400.0);
    m.subsurface = float4(0.0);
    m.textures[1].y = 0u; // slot 5
    m.textures[1].z = 0u;
    m.textures[1].w = 0u;
    m.textures[2] = uint4(0u);
    m.textures[3] = uint4(0u);
    m.textures[4] = uint4(0u); // slots 16..18 and the dt colour word (0 = white)
    return m;
}

# Layered material (DENG-935)

The engine material model `layered` is a Standard base under a stack of up to 4 layers. Each
layer has a colour, a blend, a mask channel, its own specular response and an optional cheap
thin-film iridescence. The film thickness moves with the view direction, the app's tilt vector
and an optional pattern texture.

The model is generic. It has no card or foil presets. Presets belong to the app (for Playfoil:
PFL-R100, PFL-25).

## Model

For each pixel the resolve does this:

1. It evaluates the Standard base (base colour, normal, roughness, metallic, occlusion, emissive).
2. For each layer `i` in order, it computes the coverage `c = color.a * opacity * mask[i]`.
   The mask is the mask texture's R, G, B or A channel. Without a mask, the mask value is 1.
3. It computes the layer colour `color.rgb * layer<i>_tex` and combines it with the colour below
   by the blend (`mix`, `multiply`, `add`, `screen`). Then it lerps by `c`.
4. It lerps roughness, metallic and the specular scale to the layer's values by `c`. It folds the
   clear coat into the one specular lobe (lower roughness, higher F0, weighted by `coat`).
5. If `iridescence > 0`, it evaluates the thin-film Fresnel (`de_thin_film_fresnel`) once. The
   film thickness is `lerp(thickness_min, thickness_max, t)`, where `t` comes from the effective
   view angle and the pattern texture (R scales the film, G shifts the thickness). The film hue
   tints the layer colour, and metallic rises by `k = iridescence * c`, so the hue shows in the
   specular of the deferred Standard lobe.

The effective view is `normalize(view_weight * V + (tilt.x, tilt.y, 0) in the tangent frame)`.
With `view_weight = 0`, only the app's tilt counts (for example a device's attitude). With
`view_weight = 1` and `tilt = (0, 0)`, only the real view counts.

## Textures

A layered material uses the Standard texture slots 5 to 13 for its own textures. Standard uses
these slots for clear coat, sheen, specular, transmission and thickness, which a layered material
does not use.

| Slot | `.mat.toml` key | Content |
| :- | :- | :- |
| 5 | `mask_tex` | linear; R, G, B, A cover layers 0 to 3 |
| 6 to 9 | `layer0_tex` to `layer3_tex` | sRGB colour, multiplied by the layer colour |
| 10 to 13 | `pattern0_tex` to `pattern3_tex` | linear; R film scale, G thickness shift; UV times `pattern_scale` |

Each texture key also takes `<key-without-_tex>_texcoord` (for example `layer1_texcoord = 1`).
It also takes `<key-without-_tex>_channel` (DENG-1251): `"r"`, `"g"`, `"b"`, `"a"` or a
four-letter swizzle such as `"bgra"`. Without the key, the slot reads the channels in the table.

## Authoring (`.mat.toml`)

A `[[layers]]` array makes the material layered. The importer then sets the model to `layered`
and writes a DMAT version 3 file.

```toml
base_color = [0.2, 0.2, 0.2]
tilt = [0.25, -0.5]      # -1..1 each
view_weight = 0.5        # 0..1
mask_tex = "cards/foil_mask"
layer1_tex = "cards/foil_art"
pattern1_tex = "cards/foil_noise"

[[layers]]
color = [0.9, 0.9, 0.95]     # 3 or 4 numbers; alpha (coverage) defaults to 1
metallic = 1
roughness = 0.15

[[layers]]
color = [1, 0.5, 0.2, 0.8]
blend = "screen"             # mix (default), multiply, add, screen
iridescence = 0.9
iridescence_ior = 1.6
thickness_min = 200
thickness_max = 700
pattern_scale = 3
coat = 0.5
```

Layer keys and ranges: `color` (RGB 0..65504, A 0..1), `blend`, `roughness`, `metallic`,
`specular`, `coat`, `coat_roughness`, `opacity`, `iridescence` (all 0..1), `iridescence_ior`
(1..3), `thickness_min` and `thickness_max` (nm, 0 <= min <= max <= 2000), `pattern_scale`
((0, 1024], default 1).

The importer refuses:

- more than 4 layers, or a value out of range (`layer N: <field> <value> is not in [...]`)
- an unknown key in a layer
- `model` set to anything other than `layered`
- `unlit = true` together with `[[layers]]`
- a Standard key for slots 5 to 13 (for example `clearcoat_tex`) on a layered material
- `mask_tex`, `layer<i>_tex` or `pattern<i>_tex` without `[[layers]]`

The importer version is 2, so old cooks of `.mat.toml` files are rebuilt.

## Runtime API (`de_render.h`)

- `de_layered_material_default(&lm)` fills defaults. `de_layered_material_validate(&lm, &why)`
  checks the ranges.
- `de_material_model_layered(r)` registers the model and returns its handle.
- `de_material_set_layered(r, m, &lm)` sets the stack and textures on a material instance and
  switches it to the `layered` model. NULL returns it to Standard. A GPU texture override in
  slots 5 to 13 is refused.
- `de_material_get_layered(r, m, &lm)` reads the stack back.
- `de_material_set_tilt(r, m, tilt)` updates only the tilt, for example each frame from the
  device attitude. NaN becomes 0, and the values are clamped to -1..1.

A cooked layered material renders as Standard until the model is registered with
`de_material_model_layered` or `de_material_set_layered`.

## Packing

The layers use the 256-byte material block rows that Standard uses for specular, sheen, clear
coat, transmission, subsurface and iridescence. A non-layered reader resets them through
`de_material_standard_view`.

- 6 words per layer, 24 words in total. Each word is `0x40000000 | payload` (23 bits), so it is
  always a normal float and survives float paths. Colours and thicknesses are f16. The f16
  conversion saturates to +-65504 and maps NaN to 0.
- The subsurface row holds `(tilt.x, tilt.y, view_weight, layer_count)`.
- Texture words 14 and 15 hold the pattern scales (f16). Words 16 to 19 hold the thickness
  ranges (f16 `min | max << 16`).
- The flag `DE__MATERIAL_FLAG_LAYERED` (16) is set only when the material's model is `layered`.

DMAT version 3 adds the flag `DE_COOKED_MAT_LAYERED` (bit 2) and a 272-byte layer section after
the texture table. Versions 1 and 2 still load. A version 1 or 2 file with a layer section is
refused.

## Cost

The resolve kernel is `cs_resolve_model` (64x1x1, push constants 112 bytes or less), on Metal,
Vulkan and D3D12. Per pixel:

| Work | Cost |
| :- | :- |
| Standard base | 5 texture fetches (as Standard) |
| Mask | 1 fetch |
| Each layer | 1 colour fetch, plus 1 pattern fetch with iridescence; about 15 ALU for blend and lerps |
| Each layer with `iridescence > 0` | one thin-film evaluation, about 30 ALU (9 transcendental) |
| Deferred lighting | the same as Standard (one specular lobe) |

At the worst case (4 layers, all textures, all iridescent) the resolve does 14 fetches and about
180 ALU more than Standard. A typical foil (2 layers, 1 mask, 1 pattern, 1 film) adds 3 fetches
and about 60 ALU. The loop stops at `layer_count`. A layer with coverage 0 at a pixel still
fetches its colour texture but skips the rest; the pattern is fetched only when `iridescence > 0`. The mobile target is the A14 class; the device check is a follow-up.

## Limitations

- The clear coat is folded into the one specular lobe. There is no second coat lobe.
- On dielectrics, the film raises metallic by `k` so the hue shows in the specular. This is an
  approximation of a coloured F0.
- A blended (`DE_ALPHA_BLEND`) layered material draws in the forward pass as its Standard base,
  without layers. This holds for the forward transparent pass; the opaque forward path (below)
  draws opaque and alpha-masked layered materials with their layers.
- Without mesh tangents, the tilt uses an arbitrary tangent frame around the normal.

## Forward path (DENG-1317)

A view on `DE_RENDER_PATH_FORWARD` shades an opaque or alpha-masked layered material with the same
`LayeredModel` as the deferred resolve: the same mask, pattern, tilt and strength inputs, from the
raw material block. The pixel shader is `ps_opaque_finish` (the finish tier): a fragment whose
material is layered resolves the layers, any other fragment of the instance shades as Standard with
clear coat and sheen. The lighting is Standard's, as deferred lighting. The tier costs the layered
resolve (see Cost) plus the forward Standard shading; a Standard material with anisotropy,
iridescence or volume in the same instance as a layered one takes the full Standard shader and
shades the layered surface as its Standard base.

The forward path matches the deferred path within a few units of 255 (tests/unit/render/
test_forward_layered.c compares the two at three view angles at runtime). Differences come from the
texture footprint (hardware derivatives against the resolve's analytic ones).

### Custom hook

`de_material_model_set_forward(r, model, shader)` gives a game model its own forward pixel shader
(`ps_forward_model`, built with `de_forward_shade_model<Model>` from `forward/forward_model`), so a
game extends Standard in forward as the Bevy port does with
`ExtendedMaterial<StandardMaterial, LayeredSurface>`. See the header for the contract.

### Unknown models

A game model with no forward hook cannot be shaded by the forward path. A forward view that draws
one renders with the deferred path instead and logs one line (`material model "<name>" ... has no
forward shading`). It returns to the forward path when no such material is drawn.

## Follow-ups (under DENG-922)

- A golden at 3 view angles per backend.
- The A14 device performance check.
- Per-model lighting and forward kernels for a true coat lobe and for blended layered materials.

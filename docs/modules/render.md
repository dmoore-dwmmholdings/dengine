# Renderer

## Loading GPU assets without presentation

Call `de_renderer_pump_uploads(renderer)` from the main thread while waiting for
GPU assets, followed by `de_asset_wait` or `de_asset_system_update` to publish
completed loads. It waits for any previous CPU render recording, flushes staged
copies and submits their matching graphics-queue acquires. It does not acquire a
drawable, render a scene, present, or advance frame/history state. Check the load
status as usual. Keep pumping window events and draw loading-screen frames when
the application needs them; this call only advances uploads. Do not call it from
Extract or render callbacks.
The existing upload byte limit applies per pump call; the host controls how often
to pump while keeping its loading UI responsive.

## Forward participants (DENG-322 provider)

`de_render_add_forward_participant` registers a bounded renderer-owned provider:
up to 16 registrations and 65,536 total declared items. The main-thread call
waits for CPU rendering before changing the registry. Duplicate callback/user
pairs and invalid capacities fail without allocating resources. Removal drains
both CPU rendering and GPU submissions before the caller frees its storage.

The render-thread gather callback receives a frame-owned opaque context and a
bounded output span. Its items contain a render-origin-relative centre, stable
entity identity, caller packet index, optional authored layer/order and an
always-on-top flag. Returning more than capacity, or a non-finite centre, refuses
the batch. Gather and build callbacks read immutable Extract packets; they must
not read ECS or asset state. The renderer allocates the item/sort scratch from
its fence-owned frame arena.

Ordinary meshes and participants share the existing layer/order, descending view
depth and stable entity ordering. Equal participant keys retain registration and
item order. Always-on-top participants form a final stable group. The renderer
splits ordinary mesh runs only where a participant belongs, invoking its graph
builder at that exact position. The same colour target dependencies preserve
interleaving; this also retains the existing mesh RT refraction capture path.
Sorting remains per object/root, rather than per triangle.

Participants add their own passes using `de_render_forward_color` and optional
`de_render_forward_depth`. Each pass calls `de_render_forward_declare`, which
shares the ordinary forward pass's lighting, shadow, IBL and GI resource
declarations, plus scene tables and colour ordering. Execute callbacks obtain
current bindless indices with `de_render_forward_bindings`. The shader bindings
match `lighting_common.slang`'s `DeLightingView` and `DeClusterLists`; custom
shaders reuse the existing lighting functions. UI consumers need no private
renderer C headers.

A scene containing only participants receives a real cleared reverse-Z depth
target, HDR scene colour and clustered lights. Its shared lighting-input pass
publishes constants without dispatching nonexistent deferred tiles. Opaque
screen-space RT production is skipped when no opaque G-buffer exists; forward
surfaces retain their own direct clustered shading.

## Stacked card order: DeMeshRenderer.sort_key (DENG-1320)

Thin quads that lie nearly in one plane (a fanned hand, a discard pile, a card on a card, a glint
or shadow quad over a card) need a draw order that does not depend on spawn order, camera motion
or depth noise. `DeMeshRenderer.sort_key` (i16, default 0, clamped to +-1023) gives it. A higher
key is in front of a lower one. In the forward render path (`r.render_path=forward`):

- Translucent draws (forward materials: alpha blend, transmission) sort by key, then by view depth
  back to front, then by entity. The key comes before the depth, so a glint with a higher key
  always draws over the card below it. Sprites keep `DeSprite.layer` and `order`.
- Opaque draws and translucent draws get a depth bias of key x 2^-13 of the surface's view
  distance, towards the camera (the vertex shader scales the clip depth by 1 + key / 8192; key 0
  changes nothing). A card with a higher key wins the depth test against a lower one that lies
  within that margin, whatever the camera does: at 0.5 m one key step is 0.06 mm, at 2 m 0.24 mm.
  The bias is the same in the depth prepass, the MSAA colour pass and the resolve, so a surface
  never fights its own depth. Surfaces farther apart than the margin keep their true depth order.
  Use steps of 1 for cards that are 0.05 mm or more apart and 2 or more when you want the key to
  win against a card that lies slightly on the other side.
- Equal keys fall back to the old order: depth, then entity index.

The deferred path (visibility buffer) applies the same bias (DENG-1345): the render world packs
`sort_key + 1024` into `DeGpuInstance.flags` (11 bits at `DE_GPU_INSTANCE_DEPTH_KEY_SHIFT`; 0 means
key 0, so no scale), and every vis raster vertex stage (mesh shader, compute-expansion draw, alpha
raster) scales the clip depth through `de_vis_depth_bias`. Culling keeps the true clip position, and
sprites ignore the key. Tests: `render.forward_card_stack` (`bench_table_frame`, Metal), on both
paths: 20 stacked cards, 120 frames of camera motion at MSAA 1 and 4, the card on top is the one
with the highest key at every sample point, and two static frames match.

## Transparent Standard material specialization

The renderer prewarms a base Standard pipeline alongside the full forward pipeline.
A mesh draw uses the base pipeline only when every referenced forward submesh has a
known Standard, Unlit or Sprite model and no extended/unknown feature bits. Extended
lobes, custom models and unknown bits keep the full pipeline. Eligibility is gathered
from the current material table each frame, including secondary submeshes, so material
changes switch pipelines without compiling during rendering. Mixed draws retain their
existing back-to-front order and double-sided back/front order. Participants and RT
refraction capture retain their existing paths. Material-pipeline statistics include
the additional prewarmed pipeline (six built-in pipelines instead of five).

## Host window surfaces

The host creates its window before the game's `init` callback. `[window] surface`
in `game.toml` defaults to `"auto"`: Metal on macOS, Vulkan on Linux, and no
API-specific surface for D3D12 on Windows. A game selecting another backend must
set `surface = "vulkan"`, `"metal"`, or `"none"` to match it. Headless hosts do
not create a window. Game initialization can create a device and renderer on
`engine->window` directly. Assign successful creations to `engine->gpu` and
`engine->renderer` to transfer teardown to the host; it unloads assets before
destroying the renderer, device, and window. Release game-owned load handles in
game shutdown rather than destroying an assigned renderer while its assets live.

## Native acquire diagnostics

Set `DE_GPU_ACQUIRE_TRACE=1` before launching a game to log CPU wall-time phases
of valid swapchain acquisitions. Other values, including `0`, disable it. The
GPU log category must allow Info messages. Disabled runs take no additional
clock samples, deferred-count queries, or diagnostic log writes.

`acquire_trace` records a monotonic `start_ns`, validation, completed-resource
collection and backend durations (`validate_ns`, `collect_ns`, `backend_ns`),
pending/reclaimed resource counts, and the returned result. The Metal backend
also emits `drawable_trace` around its exact `nextDrawable` call, including layer
identity, pixel dimensions and whether a drawable was returned. Backend time can
include wrapping and cleanup beyond the native call; none of these durations is
GPU execution time. This instrumentation adds no waits or resource-lifetime changes.

Combine the logs with `DE_HOST_FRAME_TRACE=/absolute/host.csv` to distinguish a
render handoff wait from event/input, asset publication and simulation work.
Frame statistics may describe earlier rendered frames; correlate monotonic
timestamps rather than treating delayed acquire counters as native-call timing.
Keep cold frames and failures, use one game instance, and retain an uninstrumented
control because diagnostic logging can perturb timings.

Generate a JSON report with
`python3 tools/diagnostics/acquire_trace_report.py --host /absolute/host.csv --log /absolute/game.log --out /absolute/report.json`.
The report includes all cold/warm host work and start-to-start intervals, phase
quantiles, failures, and calls overlapping every host interval above 50 ms. It
checks that each native call is contained in exactly one backend interval;
missing, truncated or ambiguous attribution returns exit status 2. A reused
acquired image may legitimately have no new native call. Timing overlap alone
does not establish which thread blocked the host, and a valid report does not
mean the performance acceptance passed. Keep raw traces with the report.

For Metal presentation backpressure, also set `DE_GPU_PRESENT_TRACE=1` and capture
stderr alongside the game log. Other values disable it. Each presented drawable
emits enqueue, command-buffer scheduled/completed and drawable-presented records.
Records share layer identity, drawable ID and enqueue timestamp, so reused IDs or
out-of-order callback logging do not mix presentations. Handlers capture only
immutable scalar values; they do not retain engine/device/logger pointers or the
drawable. Disabled runs install no handlers and take no presentation trace clocks.
This does not add waits or change present mode, drawable count or resource retirement.

Run
`python3 tools/diagnostics/presentation_trace_report.py --host /absolute/host.csv --log /absolute/game.log --out /absolute/presentation.json`
to retain the acquire report and associate slow native acquisitions with nearby
presentation observations, including loading acquisitions outside host CSV frames.
Callback latency is measured from CPU enqueue to CPU handler observation; it is
neither GPU execution time nor proof that an image was visible on screen. The
report preserves noncompleted command-buffer statuses and rejects missing,
duplicate or malformed event records with exit status 2. Missing callbacks during
shutdown indicate incomplete evidence, not proof of a resource leak. Run an
uninstrumented control: callback registration and stderr writes can perturb rare
stalls. A complete report does not establish that stalls are fixed.

## Stationary reflection confidence

SSR accumulates stationary reflected contribution and confidence together, then
recovers conditional radiance for the lighting override. This prevents a noisy
blend weight from undoing radiance convergence and preserves energy when colour
and coverage are correlated. Moving surfaces retain immediate confidence changes;
all-miss frames restore probe/sky fallback immediately. Existing history validity,
clipping, accumulation age, view isolation and effect-off controls still apply.
This bounds one source of stationary reflection flicker; it does not eliminate
all stochastic AO/SSR noise or implement temporal upscaling.

## Unlit sprites for exact colour (DENG-763)

Set `DeSprite.unlit = true` to draw a sprite with no lighting. Use it for pixel art that
must show each texel's exact source colour. The field defaults to false, and lit sprites
work as before.

- A lit sprite uses the Sprite material model. Its colour goes through the 8-bit sRGB
  G-buffer GB0, and that round trip changes some 8-bit values by one level (73 of the 256
  grey levels).
- An unlit sprite uses the Unlit material model. The resolve (opaque sprites) or the forward
  pass (`translucent` sprites) writes texel x `color` straight to the fp16 lighting target,
  as the final colour. GB0 is not read back.
- The atlas region (`uv_rect`), `flip_x`/`flip_y`, the alpha cutout and translucency work
  as on lit sprites. The block carries the material flag `DE_GPU_MATERIAL_SPRITE`
  (`DE__MATERIAL_FLAG_SPRITE`), and shaders test it with `de_sprite_is`
  (`shaders/sprite/sprite_vis.slang`).
- An unlit sprite binds only `texture`. It ignores `normal_tex`, `rough_metal_tex`,
  `emissive_tex` and `height_tex`. It still casts shadows when `cast_shadows` is true.

To get the exact colour at the output, set all of these:

- the camera's tonemapper is `de_tonemapper_builtin(r, DE_TM_NONE)`;
- the view exposure is 1, which is `DeCamera.exposure_ev100 = -log2(1.2)`, because
  exposure = 1 / (1.2 x 2^EV100). The Unlit model's colour is scaled by the exposure,
  like any other emission;
- bloom and grading are off (`de_post_settings.bloom_disable`, `.grading_disable`);
- the output target is sRGB (`DE_FMT_RGBA8_SRGB` or `DE_FMT_BGRA8_SRGB`), so the hardware
  does the encode. A UNORM target receives linear values;
- the palette LUT and dithering of `de_pixel_art_settings` are off.

The test `render_sprite_unlit` (`tests/unit/render/test_sprite_unlit.c`) renders an sRGB
pixel-art atlas through a pixel-art view: all 256 grey levels plus a 32-colour palette,
opaque and translucent. It reads the output back with zero tolerance. It also checks the
atlas region and the flips.

## Immutable view and pixel context

Pixel sprite snapshots retain each view's last successfully rendered camera/grid/plane.
Current and previous pivots snap independently; grid history uses absolute coordinates
across render-origin rebases. Disabling sprite snapping preserves the previously snapped
pose for that transition frame, while bounds and TLAS continue to follow only the current pose.

`de_renderer_extract_view_info` is valid after `de.render.extract_views` during
Extract. Camera matrices, double-precision render origin, layer mask, effective
settings, viewport dimensions, pixel settings and fitted content rectangle are
captured with that exact Extract token. Submission frame/ring are initially
`UINT64_MAX` / `UINT32_MAX`. Render hooks query the matching metadata with
`de_view_frame_info_get`; participant callbacks use
`de_render_forward_view_info`. Render frame/ring then refer to the actual
submission, whose slot has already passed its reuse fence.

Changing a view's grid/settings after Extract affects the next extracted frame.
The current render uses the frozen configuration, including camera snap and
scroll residual. Metadata's internal dimensions remain internal even when a
later upscale stage changes the current hook target to output resolution.
`viewport_px` locates the view in its destination; `content_px` is local to the
view output and uses the renderer's actual integer/fractional fit function.

Fractional pixel magnification holds source texel centers across interior output
pixels and blends over one output pixel at texel boundaries. Scales below one
use linear sampling. Integer scaling retains nearest sampling; letterboxing and
smooth scroll residuals use the same fitted content rectangle.

`DE_HOOK_PIXEL_UI` runs on tonemapped internal pixels immediately before palette
conversion and the existing upscale. This allows pixel UI to share scene scale,
letterbox and palette. `DE_HOOK_UI` keeps its existing output-resolution stage.
DENG-1304, 2D order against the UI: `DE_HOOK_BEFORE_UI` and `DE_HOOK_AFTER_UI` run at
output resolution before and after every `DE_HOOK_UI` hook (the retained UI draws at
`DE_HOOK_UI`), whatever order the hooks were added in. `de_draw_2d.stage` of
`DE_2D_STAGE_BELOW_UI` / `DE_2D_STAGE_ABOVE_UI` draws there, so a game puts a 2D layer between the
scene and the UI, or a drag ghost above it, on purpose; `layer` still orders draws inside a stage.
`DE_2D_STAGE_OVERLAY` keeps its old position (against the UI it depends on creation order).
`DeUiWorldPanel.layer` goes to `de_forward_item.layer`, so a world panel sorts by layer, then
depth, like a sprite (`DeSprite.layer`) and `DeMeshRenderer.sort_key`.
DENG-1346: `DeUiWorldPanel.sort_key` (clamped to +-1023) is the panel's `de_forward_item.order` and
takes the same depth bias as `DeMeshRenderer.sort_key` (ui_world.slang), so a panel keyed above a
keyed stack draws over it. Key 0 changes nothing.
A participant's callback/data must remain valid through the submission fence;
the metadata and graph context are immutable until that frame retires.

## Per-view mesh LOD inspection

`de_view_set_display` accepts an explicit cooked mesh level for inspection views:

```c
de_view_display preview = {.force_mesh_lod = true, .mesh_lod = selected_lod};
de_view_set_display(renderer, preview_view, &preview);
```

Levels 0 through 7 are valid. A mesh with a shorter chain uses its final level.
The choice bypasses the camera error metric and global LOD bias, including while
`r.cull_freeze` retains a previous camera. Clearing `force_mesh_lod` or passing
NULL restores the automatic policy. An invalid forced level leaves the accepted
view policy unchanged. Existing zero-initialized policies retain their behavior.

The policy is copied into the immutable Extract frame with the other display
settings. A change after Extract applies to the next extracted frame, and another
view retains its own policy. Visibility-buffer work lists and forward transparent
draws use the selected cooked meshlet ranges. RT requests select that level too,
but may fall back to a coarser resident BLAS; an override does not create missing
geometry. Automatic forward transparency still uses its existing LOD0 policy
(DENG-694).

DENG-693 qualifies mixed-chain selection against actual Metal work-list readback,
different transparent LOD geometry/pixels, native RT selected-level/residency
readback, and frozen/independent renderer views. Strict Windows C11 compilation
is checked; Windows linking/runtime is not qualified here. This is renderer
infrastructure for DENG-635, whose isolated model/material rendering and
before/after importer-settings service remain separate work.

## Provider verification

Focused native/CPU checks pass: seven participant tests, ten forward regression
cases, eleven view cases, three pixel cases and layering (32 total). Metal
readbacks verify a real translucent mesh / participant / mesh blend against an
independent blend oracle, participant-only clustered point lighting, opaque wall
occlusion versus no-depth overlay, exact Extract grid/origin metadata at 100 km,
and 480×270 pixels upscaled ×4 with zero output mismatches. The analytic
point-light readback is RGB 6.48438 / 0.64844 / 0.12964 versus unlit 0.83301;
depth-tested output matches the wall-only reference. Header C11/C++17 checks pass.
Vulkan and D3D12 execution remain hardware qualifications. This provider
checkpoint does not complete DENG-322's UI consumer, pointer or world/pixel UI
goldens.

Path-tracer pipelines are initialized on the render thread when a non-capture
view first selects RT path tracing. Base and raster views do not compile these
unused shaders during renderer creation. Pipelines are reused across views and
setting changes; a failed initialization releases partial handles and is retained
so later frames do not repeatedly invoke the compiler.

`de_view_layout_info` is an advisory main-thread query for PostUpdate layout;
view zero selects the renderer's main view. It uses the same fitted content
rectangle calculation as rendering. A consumer must reconcile this advisory grid
with its exact Extract metadata before publishing geometry. It must skip a
mismatched packet rather than combine next-frame layout with an older camera.

`de_render_forward_alloc` provides bounded, aligned temporary storage from the
current renderer frame arena. Zero bytes, non-power-of-two alignment, alignment
above 4096, overflow and exhaustion return NULL. The context and allocations
last through that submission's fence; callbacks must not retain them beyond it.

## Layered material (DENG-935)

The engine model `layered` puts up to 4 masked layers, each with its own blend, colour, specular
and cheap thin-film iridescence, over a Standard base. The view direction and an app tilt vector
drive the film. The model, the `.mat.toml` keys, the API, the packing, the shader cost and the
limitations are in `docs/render/layered-material.md`.

## Tonemapper select (DENG-1243)

`DeCamera.tonemap` is the reflected enum `de_builtin_tonemapper` (agx 0, aces 1, pbr_neutral 2,
reinhard 3, none 4). `de_tonemapper_register` appends each custom mapper to that enum by name
(value 5 and up, in registration order) in the renderer's type registry, so editors that read the
enum see it in the select. The built-in values and the `DeCamera` layout do not change. A value
with no registered mapper renders as AgX. Register custom mappers before loading scenes that name
them. `DeCamera.tonemapper` (the runtime handle) still wins when it is set.

## SMAA quality (DENG-1303)

`r.smaa_quality` (`de_render_settings.smaa_quality`) picks the SMAA preset used when `r.aa` is
`smaa`: `high` (the default), `low`, `medium` or `ultra`. The presets are those of the SMAA
reference:

| Preset | Edge threshold | Search steps | Diagonal steps | Corner rounding |
| :- | :- | :- | :- | :- |
| low | 0.15 | 4 | off | off |
| medium | 0.1 | 8 | off | off |
| high (default) | 0.1 | 16 | 8 | 25 |
| ultra | 0.05 | 32 | 16 | 25 |

`high` is the quality SMAA ran at before the setting existed, with the same constants, so the
output at the default is unchanged. A lower preset does fewer texture reads in the weights pass.
The value zero is `high`, so zero-initialised settings keep the default.

## Tonemap and temporal upscalers (DENG-1301)

With a temporal upscaler (TAA or MetalFX) the tonemap runs after the upscaler, at output
resolution. It is not moved to render resolution. The reasons:

- The upscalers take scene-linear HDR with the pre-exposure value. TAA weights HDR highlights by
  `1 / (1 + luma)` inside its resolve, and MetalFX is given the HDR colour and the exposure.
  Both keep their history in scene-linear space, and the history rules (DENG-1302) depend on it.
  Resolving tonemapped colour would clip bright edges (a 16 / 0 pattern resolves much darker).
  `tonemap.temporal_reconstruction_precedes_nonlinear_mapper` checks this order.
- Reversing the tonemap after the upscale gives nothing. The inverse runs at output resolution,
  and the final tonemap then runs there again, so the pass count rises and the cost is the same or
  higher. Custom mappers (`de_tonemapper_register`) have no inverse, and AgX and ACES only an
  approximate one.
- Everything between the upscaler and the tonemap expects scene-linear colour at output size:
  `text.world_overlay` (DENG-1299, drawn at order 11 after the upscaler, outside the history) and
  the `DE_HOOK_BEFORE_TONEMAP` hooks. After a move, text would be drawn into tonemapped colour
  and change look.

The tonemap is one full-screen compute pass, so the saving at a render scale of 0.67 would be
about half of a pass. If it becomes worth doing, the route is a separate tonemapped-space
resolve that keeps the scene-linear history, not moving the stage.

## Particle effect params (DENG-1195)

An effect TOML (`kind = "particle_effect"`) declares exposed params as `[[param]]` tables with
`name` and `default` (a float, or an array of 1 to 4 floats). `DeParticleSystem.params` holds up to
`DE_PARTICLE_PARAMS` (8) per-entity overrides, reflected as an array of `de_particle_param`
(`name`, `count` 0..4, `value` vec4). A slot with count 0 or an empty name is unused. The field is
appended, so scenes saved before it load with no overrides.

- `de_particle_effect_params` reads the declarations (at most 64; duplicates, missing names and
  non-finite defaults are DE_ERR_PARSE). Any thread.
- `de_particle_resolve_params` gives the values a simulation uses: the defaults, with the first
  min(override count, declared count) components replaced by the matching override. Overrides that
  name no declared param, and non-finite components, are ignored.
- `de_particle_system_set_param` and `de_particle_system_clear_param` edit the slots from game code.

There is no 3D particle simulation yet (`src/world/vfx` is a stub). The simulation calls
`de_particle_resolve_params` once per instance when it is built.

## Card-table GPU gate (DENG-1348)

`bench_table_frame --filter=table_frame.report_card_table_metal` (the DENG-1316 report) sizes the
table with `BENCH_CARDS` (52), `BENCH_CHIPS` (24), `BENCH_LIGHTS` (extra point lights, 0) and
`BENCH_MSAA` (4), applies `BENCH_CVARS` after the settings, and writes the mean GPU time of every
pass (0.05 ms or more) per workload to `benchmark.txt`. The opt-in ctest
`perf.render_card_table_gate` runs the Playfoil 21 table (2560 x 1600, MSAA 4, 52 cards, 80 chips,
the key light and 3 point lights) and fails when a workload's GPU p95 is above
`BENCH_GATE_P95_MS` (8.33 ms):

    DE_PERF_GATE=1 ctest --preset dev -R perf.render_card_table_gate

Without `DE_PERF_GATE=1` it skips, and at a load average of 8 or more it skips as UNVERIFIED. Run
it on an idle GPU: other GPU work on the machine can double `forward.opaque`.

`BENCH_STILL_S=<s>` makes the report's captures deterministic: after the sample, each workload is
drawn 8 more frames at script time `s` and then captured. Two builds' captures then compare pixel
for pixel.

### Opaque tiers per layer

The opaque forward path picks a pixel shader for each draw from its instance's materials
(`transparent_sort.c`, `forward.h`):

| Tier | Used when | Entry points |
| :- | :- | :- |
| base | every submesh needs base lobes only | `ps_opaque_base` |
| layered | clearcoat and/or sheen, nothing else | `ps_opaque_coat`, `ps_opaque_sheen`, `ps_opaque_layered` |
| finish | a layered-model material (a card finish or holo), the rest as in layered | `ps_opaque_finish_base`, `ps_opaque_finish_coat`, `ps_opaque_finish_sheen`, `ps_opaque_finish` |
| full | anything else | `ps_opaque` |

The layered and finish tiers have one pipeline for each `DE__FWD_LAYER_*` mask (the item flags
`DE__FWD_ITEM_COAT` and `DE__FWD_ITEM_SHEEN`). The combined clearcoat and sheen shader keeps both
lobes' state live across the light loop, so every pixel pays for both. The felt pays for a coat it
does not have, and the cards pay for a sheen. With a pipeline for each mask, the felt (sheen only) and
the cards and rim (clearcoat only) compile only the lobe they use. Each variant runs the same lobes
and the same maths, so the image does not change (0 pixels differ at `BENCH_STILL_S`). The finish
tier's layered fragments use the base lobes only (`LayeredModel` sets no feature), so its mask comes
from the instance's other submeshes. The forward path makes all ten colour pipelines at create time.

### Filtered energy and sheen LUT fetch

The Standard model reads the energy LUT (base lobe and clearcoat) and the sheen LUT (rows 32 to 63
of the same texture) about six times per light per pixel. `SurfaceData.brdf_sampler` holds the
bindless index of a linear clamp sampler. The forward and deferred passes set it to the LTC
sampler (`DeClusterLists.sampler`). With it, `de_brdf_lut_bilinear` (`shaders/brdf/energy.slang`)
does one `SampleLevel` at the same texel coordinate instead of four `Load`s and three lerps. The
clamp edges have weight 0, so the sheen rows never bleed into the energy rows. A pass that leaves
it at `DE_BINDLESS_INVALID` (`de_surface_default`) keeps the four `Load`s, bit for bit.

Tolerance: the texture unit filters with fixed-point weights. With 8 fraction bits (Apple GPUs and
D3D12; Vulkan reports it as `subTexelPrecisionBits`, 8 on desktop GPUs) a looked-up value moves by
at most 2^-9 of the difference between neighbouring texels.

`de_sheen_lambda` (`shaders/brdf/sheen.slang`) evaluates the Estevez-Kulla fit once for the side
of 0.5 that `mu` is on, instead of evaluating both branches and then selecting one. Each branch
computes the same expression as before.

Measured on the M5 Pro card-table report (2560 x 1600, MSAA 4, 3 point lights), with the GPU shared
with other work (UNVERIFIED as idle). Each value is the median of 3 interleaved runs:

| Workload | forward.opaque before -> after | GPU p50 before -> after |
| :- | :- | :- |
| deck-browse | 7.55 -> 6.93 ms | 9.02 -> 8.31 ms |
| table-deal | 7.32 -> 6.73 ms | 8.77 -> 8.10 ms |
| close-up-tilt | 8.47 -> 7.53 ms | 10.26 -> 9.28 ms |

The `BENCH_STILL_S` captures differ by at most 1 of 255 in any channel, in at most 0.73% of the
pixels. A
model or game hook that builds its own `SurfaceData` must start from `de_surface_default()`.

### Cascade search reads only what it tests

`csm_shadow` (`shaders/shadows/csm_sample.slang`) picks the cascade before it samples. The
search used to read the full 160-byte `CsmCascade` record of each light's first cascade and of
every cascade, and repeated the light match for each cascade. It also kept testing records after it
found a match. On the card-table report it cost about 1.1 ms of `forward.opaque`.

The search now:

- tests the identity and distance-limit match once per light, because it does not depend on the
  cascade;
- reads only the `identity` field of the light's first record and the `sphere` field of each
  cascade record;
- stops at the first covering cascade, because a later match was already ignored.

The selected cascade, the blend band and the fallback are unchanged. The two records the filter
uses are still read in full, at bounded indices, outside the divergent search.

Measured on the M5 Pro card-table report (2560 x 1600, MSAA 4, 3 point lights), with the GPU shared
with other work (UNVERIFIED as idle). Each value is the mean of 2 interleaved runs:

| Workload | forward.opaque before -> after | GPU p50 before -> after |
| :- | :- | :- |
| deck-browse | 6.57 -> 6.24 ms | 8.01 -> 7.67 ms |
| table-deal | 6.34 -> 6.02 ms | 7.73 -> 7.37 ms |
| close-up-tilt | 6.89 -> 6.34 ms | 8.63 -> 8.03 ms |

The `BENCH_STILL_S` captures are bit-identical to the captures before the change.

### Opaque inputs and the PCF-only shadow permutation

Two compile-time changes remove code that the opaque forward pass can never run. They do not change
any light, cascade, tap count or quality setting.

- When `OPAQUE` is set, `shade_forward` (`shaders/forward/forward_shade.slang`) forces
  `refraction`, `scene_color`, `rt_capture`, `rt_result`, `rt_path`, `aerial` and `fog` to 0.
  `forward_opaque.c` always writes 0 to these fields, so the compiler can now remove their paths.
- `forward_transparent` has a second permutation, `DE_SHADOW_FILTER_PCF=1`. In it,
  `shadow_filter` (`shaders/shadows/shadow_filter.slang`) keeps only the PCF and low-dither PCF
  paths. `csm.c` and `shadow_atlas.c` write the view's shadow quality into each map's filter
  state, and PCSS needs quality above Low. So at shadow quality Off or Low, PCSS is never taken,
  but its code still cost registers in every opaque shader.

`forward_opaque.c` makes the color pipelines for both permutations at create time (9 more
pipelines). Each frame it selects the PCF-only set when `settings->shadows <= DE_QUALITY_LOW`,
otherwise the full set. The depth pipelines come only from the full set. The new helper
`de__vis_shader_load_permutation` loads a numbered permutation.

Measured on the M5 Pro card-table report (`preset_simple`, so shadows are Low), with the GPU shared
with other work (UNVERIFIED as idle). Each value is the mean of the 4 calmer of 6 interleaved runs:

| Workload | forward.opaque before -> after |
| :- | :- |
| deck-browse | 6.26 -> 5.29 ms |
| table-deal | 6.01 -> 5.07 ms |
| close-up-tilt | 6.40 -> 5.63 ms |

The `BENCH_STILL_S` captures of all 3 views have 0 differing pixels against the captures before
the change.

### One shadow filter call site

Two exact changes make the shadow code that `csm_shadow` inlines into every lit shader smaller.
They do not change any light, cascade, tap count, tap order or quality setting.

- `shadow_filter` (`shaders/shadows/shadow_filter.slang`) runs both PCF fallbacks through one
  `shadow_pcf_core` call (`shadow_pcf_fallback`). The low-dither path passes its per-texel
  rotation. The plain path passes `folded = false` and `sc = (0, 1)`, which is what `shadow_pcf`
  passed. Before, each fallback inlined its own copy of the tap loop.
- `csm_shadow` (`shaders/shadows/csm_sample.slang`) evaluates the selected cascade and, in the
  blend band only, the following cascade in a loop of one or two passes with one `csm_one` call.
  Before, it inlined `csm_one` twice. Each pass still reads its record in full at a bounded index,
  outside the divergent cascade search.

Together this is one inlined copy of the tap loop per directional light evaluation instead of four.

Measured on the M5 Pro card-table report (2560 x 1600, MSAA 4, 52 cards, 80 chips, 3 point
lights), with the GPU shared with other work (UNVERIFIED as idle). Each value is the mean of 4
interleaved runs (ABBA order). The change was faster in every run:

| Workload | forward.opaque before -> after |
| :- | :- |
| deck-browse | 5.28 -> 5.19 ms |
| table-deal | 5.03 -> 4.95 ms |
| close-up-tilt | 5.52 -> 5.39 ms |

The `BENCH_STILL_S` captures of all 3 views are byte-identical to the captures before the change
(the control run is byte-identical too).

Measured and not kept (exact, but slower on this report): skipping the shadow lookups of a light
that faces away from the surface or does not reach it (+0.2 to +0.8 ms), and evaluating the
directional shadows in a separate loop before the light loop (+0.4 to +1.4 ms). With the CSM
lookup removed altogether (an ablation, not exact), forward.opaque drops by only about 0.3 to
1.0 ms, so the cascaded shadow path is no longer the main remaining cost.

### Blended surfaces that add no light (DENG-1372)

A blended surface can reflect and emit nothing: its base color is black, its specular and metallic
are 0, its emission is 0, it has no lobe feature (clearcoat, sheen, anisotropy, iridescence,
transmission, volume, diffuse transmission, subsurface) and no screen-space indirect input.
Playfoil's contact shadow under each card (`playfoil/table/shadow`) is such a surface. Its lit
result is exactly 0 for every light and probe, but `shade_forward` still ran the full light loop,
the shadow lookups and the indirect lookups for each of its fragments.

`shade_forward` now tests the surface with `fwd_zero_radiance`
(`shaders/forward/forward_shade.slang`). For a blended surface (`OPAQUE == 0`) that passes the
test, it returns the aerial-perspective result of zero radiance with the surface's alpha, which is
what the unlit path returns for no emission. The output does not change; only NaN or infinite
inputs could differ.

Test: `forward.forward_zero_radiance_matches_unlit_*` renders a black, specular-0 blended quad
lit and unlit, in the base and the full forward permutation, and requires byte-identical images.
The test also passes on the shaders before the change.

Bench: `BENCH_CONTACT_SHADOWS=1` adds one such quad under each card of the table scene.
`forward.transparent` mean, report bench, 2360 x 1640, 82 cards, MSAA 4, `r.shadow_quality=high`
(load 6 to 8, UNVERIFIED):

| View | Before -> after |
| :- | :- |
| deck-browse | 0.49 -> 0.13 ms |
| table-deal | 0.69 -> 0.16 ms |
| close-up-tilt | 1.48 -> 0.33 ms |

In the Playfoil 12-seat table bench (2360 x 1640, MSAA 4, shadows High), `forward.transparent`
drops from 4.25 to 4.72 ms to 0.38 to 0.49 ms, and the GPU frame mean from 18.5 to 19.1 ms to
14.3 ms. The `BENCH_STILL_S` captures before and after the change differ by at most 4/255 on
deck-browse and table-deal. Two runs of the same build differ by up to 5/255, so this is run-to-run
noise. close-up-tilt is byte-identical.

### Indirect lighting cost in the opaque pass (DENG-1374)

Attribution of the indirect lighting in `forward.opaque`, measured by replacing parts of
`evaluate_indirect_split` with constants in a test build (load 5 to 8, UNVERIFIED; the Playfoil
means are of 12 sampled frames and vary by about 0.2 ms between runs):

| Removed | Report bench (2560 x 1600, MSAA 4, 52 cards, 80 chips) | Playfoil 12-seat table (2360 x 1640) |
| :- | :- | :- |
| None (reference) | 6.73 / 6.35 / 6.78 ms | 11.2 to 11.5 ms |
| All indirect light | -0.9 ms on each view | -1.1 to -1.3 ms |
| Environment strip sample | -0.2 to -0.35 ms | -0.2 to -0.4 ms |
| SH9 irradiance | 0 ms | about -0.1 ms (noise) |
| GI volume, probes, energy LUT (each) | 0 to -0.1 ms | about -0.1 to -0.2 ms (noise) |

No single part dominates. The cost is spread over the strip sample and the ALU of the base and
layer lobes, which run for every covered pixel. Playfoil has no probes or GI volume, so those
branches cost only their code size.

The forward path never uses three of the screen inputs: GTAO, and the SSR and SSGI values that
describe the opaque G-buffer surface (`DE_INPUT_AO_GTAO`, `DE_INPUT_SPECULAR_OPAQUE`,
`DE_INPUT_DIFFUSE_OPAQUE`). `shade_forward` zeroed their inputs but cleared only the GTAO bit, and
only when it was set. It now clears all three bits on every path, so the compiler drops the GTAO
conversion and the producer re-evaluations (two `de_ibl_evaluate_base` and one `de_ibl_evaluate`)
from every forward pipeline. Those branches need a non-zero override, which the zeroed inputs
never give, so the image is the same: the `BENCH_STILL_S` captures (`r.shadow_quality=high`) of
all three views are byte-identical before and after.

Effect: report bench, no change (within 0.05 ms). Playfoil table, `forward.opaque` 11.27 -> 11.09
ms (mean of 4 interleaved pairs, every pair lower, -0.02 to -0.35 ms). No other exact lever in the
indirect path was found: the remaining cost is the lobes themselves.

### Shadow cost in the opaque pass (DENG-1373)

Attribution of the shadow sampling in `forward.opaque` on the Playfoil 12-seat table (2360 x
1640, MSAA 4, `r.shadow_quality` High). The ablations change the shadow shaders in a test build
and run on top of the fix below. Each value is the mean of 2 interleaved runs (17 sampled frames
each). Round 1 ran at load 6 to 10; round 2 ran at load 12 to 22 (UNVERIFIED).

| Change | `forward.opaque` | Cost of the removed part |
| :- | :- | :- |
| None (before the fix) | 11.25 / 10.87 ms | - |
| The fix (no filtering for lights without a shadow) | 8.77 / 8.77 ms | 2.3 ms of duplicated work |
| No shadow sampling at all | 5.74 / 6.74 ms | about 2.5 ms for the key light |
| One hard load instead of the filter (PCSS and PCF) | 6.70 / 6.89 ms | about 2.0 ms |
| PCSS blocker search with 1 tap | 7.74 / 7.91 ms | about 0.9 ms |
| PCSS filter with 1 tap | 8.38 / 8.00 ms | about 0.6 ms |
| No cascade blend (1 pass) | 8.79 / 8.78 ms | 0 ms |

Contact shadows cost 0 ms here: Playfoil turns them off in the forward path. Forward shading runs
once per pixel, not once per MSAA sample (no shader uses `SV_SampleIndex` or sample
interpolation), so there is no per-sample work to remove.

The lever was duplicated work between lights. `evaluate_direct_clustered` calls `csm_shadow` for
every directional light, and `atlas_shadow` for every local light. Both ran the full filter even
when the result was the fallback 1.0: `csm_shadow` ran PCSS on record 1 when no record matched
the light's identity, and `atlas_shadow` filtered receivers outside the light's map. Playfoil
has two fill directionals without shadows, so each pixel paid for three PCSS evaluations of the
key light's map. The filter now runs only when its value is used. The image cannot change: the
skipped results were always discarded.

Effect: Playfoil table, `forward.opaque` 11.25 -> 8.77 ms and the motion-frame GPU p50 14.17 ->
11.92 ms (load 6.1, round 1). The engine bench has the same rig with `BENCH_FILL_LIGHTS=2` (two
unshadowed fill directionals, as in Playfoil): report bench at 2360 x 1640, 82 cards, GPU p50
12.37 -> 8.95 ms. With `BENCH_FILL_LIGHTS=0` there is no change. The `BENCH_STILL_S=1.7` captures
of all three views, with 0 and 2 fill lights, are byte-identical before and after.

DENG-1376: the first version of the `csm_shadow` change skipped the filter per receiver (no
cascade covers it, or it is beyond the shadow distance). That broke `playfoil_parity_sample`: the
close-up render differed from the table-zone render in 64 pixels (four 16 x 2 pixel runs, at most 84
of 255 off). The close-up image changed against b0ff65e5 and 2cfcca5f; the table-zone image did not.
The cause is a lane-dependent trip count around the bindless shadow-map `Load` in screen tiles where
the lanes diverge. `csm_shadow` now skips the filter only for a light that matched no record, which
depends on the light's identity and not on the receiver, so every receiver of that light takes the
same branch. The fill lights keep their saving; receivers of a shadowed light run the filter as
before DENG-1373. The `atlas_shadow` change is unaffected (parity passes with it). The engine bench
stills (`BENCH_STILL_S=1.7`, High, 0 and 2 fill lights) are byte-identical to main d89734d5; they
do not reproduce the close-up case, so `playfoil_parity_sample` in Playfoil is the regression check.

The rest of the key light's cost is the PCSS search and filter taps themselves. Fewer taps would
change the image, so no other exact lever was found. Gather fetches were not used: each tap is one texel
`Load` at a rotated Vogel offset, and the taps are scattered, not in 2 x 2 quads, so a gather
cannot fetch them.

## Frame pacing (DENG-1321)

Target (M5 Pro, 120 Hz ProMotion display, the card-table workloads): present interval p95 under
8.8 ms and p99 under 9.5 ms, at most 1 frame over 16.67 ms per 10 s sample, main-thread CPU frame
time p95 under 3 ms. On a 60 Hz display: present interval p99 under 17.5 ms.

The swapchain uses `displaySyncEnabled` (VSYNC) with 3 drawables and the loop's pacer sleeps only
when `timing.frame_cap_hz` is set (otherwise it never waits), so with no cap the display clock sets
the rate and the engine adds no sleep of its own. The offscreen card-table bench has no present interval, so the pacing is
measured with a separate path in a running game:

    DE_PACING_REPORT=/absolute/pacing.txt <game> ...

With the variable set, the Metal swapchain records `CAMetalDrawable.presentedTime` of every frame
(the time the frame was on screen, not the time the CPU called present; mapped to the
`de_time_now_ns()` timebase) and the loop records the CPU time of each frame (frame begin to the
pacer wait). On exit the loop appends one line, after dropping the first 120 frames:

    PACING display_hz=120 paced_hz=120 present_n=... present_p50_ms=... present_p95_ms=... present_p99_ms=...
           present_max_ms=... over_16_7=... span_s=... cpu_n=... cpu_p95_ms=... cpu_p99_ms=...
           present_ok=1 cpu_ok=1

`display_hz` is the refresh rate of the window's display (`de_window_display().refresh_hz`,
DENG-1348); only when that is unknown is it read from the median interval. `paced_hz` is the rate
the intervals show (under 12.5 ms: 120, under 25 ms: 60, else 0), so a window running below the
display rate shows `display_hz=120 paced_hz=0` and fails the 120 Hz limits, instead of reporting
`display_hz=0` with no verdict. A display of 100 Hz or more uses the 120 Hz limits, 50 Hz or more
the 60 Hz limits. `present_ok` and `cpu_ok` apply the
numbers above. Unset, the feature costs nothing: no clock read, no handler, no allocation. A
backend without presented times (everything but Metal on macOS) gives `present_n=0` and only the
CPU part. Take the measurement with a load average below 8 and the display at its native 120 Hz
mode; otherwise call it UNVERIFIED. The statistics and the verdict are in
`src/platform/present_stats.[ch]` and are tested with a fake clock
(`tests/unit/platform/test_present_stats.c`).

### Measuring the card-table workloads on screen

`bench_table_frame` is offscreen (no swapchain, so no present interval). `bench_table_pacing`
(`tests/unit/render/bench_table_pacing.c`, Metal builds) runs the same three workloads
(deck-browse, table-deal, close-up-tilt) in a window through the normal host loop (`de_host_run`),
with the same scene, settings and scripts (`tests/unit/render/table_scene.h`, shared with
`bench_table_frame`: simple preset, forward path, render scale 1, MSAA 4x, 52 cards, 24 chips, the
key light and the HUD stand-in). The host's VSYNC swapchain and pacer are used and no frame cap is
set. The scene reaches the renderer through the render world from an Extract system, in place of
the ECS Extract. It is opt-in (it opens a window): a plain run skips. One workload per process,
12 s by default (`BENCH_PACING_S`; the report drops the first 120 frames):

    uptime    # load below 8
    for w in deck-browse table-deal close-up-tilt; do
      BENCH_PACING_WORKLOAD=$w DE_PACING_REPORT=/absolute/pacing.txt \
        build/dev/tests/unit/render/bench_table_pacing
    done

Each run appends one `PACING` line with the verdict flags for that workload. Set the display to its
native 120 Hz mode first; for the 60 Hz limits switch the display rate and repeat.

Measured (M5 Pro, 120 Hz, 1280 x 800 window at scale 2, load average 6 to 7, `BENCH_PACING_S` 12;
Playfoil processes were running, which is contention):

| workload | present p95 / p99 (ms) | over 16.67 ms | CPU p95 (ms) | present_ok | cpu_ok |
| :- | :- | :- | :- | :- | :- |
| deck-browse | 8.334 / 8.334 | 0 | 8.95 | 1 | 0 |
| table-deal | 8.334 / 8.334 | 0 | 8.99 | 1 | 0 |
| close-up-tilt | 8.334 / 8.334 | 0 | 9.05 | 1 | 0 |

The present interval holds 120 Hz in all three workloads. The main-thread CPU frame time does not
meet 3 ms, and the cause is the wait, not work: the render thread blocks in `nextDrawable` for
about 7.8 ms every frame (`DE_GPU_ACQUIRE_TRACE=1`, VSYNC with 3 drawables), and the main thread
waits for the render thread in the Extract step (`de__rt_wait`: one frame in flight), so the
loop's frame time (begin to pacer wait) is one display period (`DE_HOST_FRAME_TRACE`:
extract_kick 8.3 ms, every other phase under 0.1 ms). Meeting 3 ms needs the main thread to run
ahead of the render thread (a deeper handoff), which is an architecture change, not a small fix.
A window behind another app has its drawables dropped (`presentedTime` 0): keep it visible. The
60 Hz case was not run (the display rate could not be switched in this session).


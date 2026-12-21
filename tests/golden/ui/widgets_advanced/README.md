# Advanced retained controls

These two1280×720 native scenes use the actual S29 ECS/style/layout/Extract/UI pass.
`ui_widgets_advanced_text` shows selection, injected Japanese-kanji preedit and its
underline, nine password grapheme bullets, and multiline content. Committed text
remains separate from preedit. The font manifest explicitly cooks U+2022; this is a
real font glyph, not a painted stand-in. `ui_widgets_advanced_controls` shows localized
Easy/Normal/Hard options with selected state, a100000-item virtual list scrolled to
item100, real scrollbar geometry, generated tab headers, and a localized tooltip.

The existing default TOML supplies primary#3a7bff, foreground#e7edf6, surface#233044,
border#52647e,6px corners and0.12s transitions. Labels use the same real cooked NotoSans
as the other UI references, with real CJK fallback for preedit. Sequential review
checked readable hierarchy, alignment, selection/focus distinction, popup layering,
meaningful data rows, clipping and interaction feedback. Both corrected native images
were visually approved. Strict Metal comparison reports FLIP mean/p99/max0 for both.

DENG-512 and DENG-521 are fixed: runtime atlas pages expose public metadata, and list
pooling waits for a valid first-layout scale. The retained page-metadata and first-frame
virtual-list tests now pass with ASan/UBSan. The fixture still cooks a real bullet glyph
for deterministic captures. DENG-513 tracks existing thin MSDF seams.

Metal debug-layer capture/comparison passed with MTL_SHADER_VALIDATION=0. The original
validation1 capture was stopped at five minutes in the sampled Apple RT pipeline
compiler, before UI execution, matching DENG-508. Thresholds were unchanged. Vulkan
and D3D12 image references still require their target hardware (existing DENG-496).
Test-only renderer-private headers provide the unchanged S10 host-kick/readback path;
production controls use public text/input APIs and the existing CPU draw emitter.

## ui_color_picker (DENG-960)

`ui_color_picker` (1280×720, base tier, same thresholds) shows a default-styled
DeUiColorPicker at #3A8FD9 with five swatches, and three DeUiGradient nodes: four corners,
an alpha fade to transparent, and a two-stop fill inside a rounded 2px border. The HSV
area is one gradient quad and the hue strip is six (one per sector). The gradient shader
interpolates the sRGB-encoded corners bilinearly per pixel with premultiplied alpha, then
decodes to linear, so the area is exactly rgb = v·lerp(white, hue, s) with no banding
from geometry. Reference: `tests/golden/refs/metal/base/ui_color_picker.png` (native Metal).
Vulkan and D3D12 references still require their target hardware (DENG-496).

# Registry dump format ("dengine-registry")

A registry dump is a TOML file that describes every struct type and enum of a reflected type
registry (`de_type_registry`): names, versions, sizes, fields and schema hashes (DENG-875). Tools
that do not link the game's code read it to know the game's component layouts:

- `de-cook world --registry <file>` finds cross-cell entity references by type (every
  `DE_FK_ENTITY` field, also in nested structs and fixed arrays, as `"0x.."` or as an integer).
- The editor and DIDE can read the same file to show and edit components of a game that is not
  running.

This file is the reference. The code must match it:

- Writer and loader: `src/reflect/registry_dump.c` (`de_type_registry_dump`,
  `de_type_registry_load_dump`, `de_type_registry_hash`; declared in `include/dengine/de_reflect.h`).
- Game side: `src/host/host_run.c`, the option `--dump-registry`.
- Cook side: `tools/cook/world_cells.c`, the option `--registry`.

Current version: **1** (`DE_REGISTRY_DUMP_VERSION`).

## How to make a dump

Run the game executable with `--dump-registry <native file>`:

```
<game> --dump-registry build/registry.toml
de-cook world assets.toml --world main --registry build/registry.toml
```

The host starts the engine headless (the option implies `--headless`), calls the game's `init`,
`register_types` and `register_systems`, and registers the engine's components (ECS built-ins,
render, world streaming and, in a physics build, physics). Then it writes the dump and exits
without running the main loop. Exit code 0 means the file is complete.

Make the dump again each time a component type of the game or the engine changes. Do it in the
same build step that builds the game, so the dump and the game always agree.

## File layout

The file is UTF-8 TOML. It starts with two comment lines, then three keys:

| Key | Type | Value |
| :- | :- | :- |
| `format` | string | always `"dengine-registry"` |
| `format_version` | integer | `1` |
| `registry_hash` | string | the registry hash, `"0x"` and 16 hex digits (see below) |

Then come the enums, as `[[enum]]` tables sorted by name, and the struct types, as `[[type]]`
tables. Types come in dependency order: a type comes after every type that its STRUCT and
FIXED_ARRAY fields name. Between those constraints, types are sorted by name. So the same
registry always gives the same bytes.

TOML integers are signed 64-bit, so the hashes are written as `"0x.."` strings.

### `[[enum]]`

| Key | Type | Value |
| :- | :- | :- |
| `name` | string | the enum name |
| `hash` | string | its schema hash (`de_type_schema_hash`), `"0x.."` |
| `flags` | boolean | true for a bit-flag set (`DE_FK_FLAGS`) |
| `values` | array of inline tables | `{ name = "...", value = <integer> }`, in registration order |

### `[[type]]`

| Key | Type | Value |
| :- | :- | :- |
| `name` | string | the type name |
| `hash` | string | its schema hash, `"0x.."` |
| `version` | integer | `de_type_desc.version` |
| `size`, `align` | integer | bytes |
| `pod` | boolean | `de_type_desc.is_pod` |
| `fields` | array of inline tables | one per field, in declaration order |

Each field has these keys:

| Key | Type | Value |
| :- | :- | :- |
| `name` | string | the field name |
| `kind` | string | `bool`, `i8`, `i16`, `i32`, `i64`, `u8`, `u16`, `u32`, `u64`, `f32`, `f64`, `vec2`, `vec3`, `vec4`, `dvec3`, `quat`, `mat4`, `color`, `name`, `string`, `entity`, `asset`, `enum`, `flags`, `struct` or `array` (FIXED_ARRAY) |
| `offset`, `size` | integer | bytes |
| `flags` | integer | `DE_FIELD_*` bits |
| `nested` | string, optional | `attrs.nested_type`: the struct or enum name (`struct`, `enum`, `flags`), the element type (`array`; a struct, an enum or a built-in kind name), or the asset type (`asset`) |
| `count` | integer | `array` only: the element count |
| `min`, `max` | float, optional | the edit range, when `min < max` |
| `units`, `tooltip` | string, optional | editor attributes |

Hooks (constructors, migrations, custom serializers) are code. A dump does not contain them.

## Example

```toml
# DEngine reflected type registry. Generated; do not edit.
# Format: docs/formats/registry_dump.md
format = "dengine-registry"
format_version = 1
registry_hash = "0x5c0e9a7d4b13f2a1"

[[enum]]
name = "TeamColor"
hash = "0x1f2e3d4c5b6a7980"
flags = false
values = [
  { name = "red", value = 0 },
  { name = "blue", value = 1 },
]

[[type]]
name = "Slot"
hash = "0x0a1b2c3d4e5f6071"
version = 1
size = 8
align = 8
pod = true
fields = [
  { name = "who", kind = "entity", offset = 0, size = 8, flags = 1 },
]

[[type]]
name = "Squad"
hash = "0x7766554433221100"
version = 1
size = 40
align = 8
pod = true
fields = [
  { name = "leader", kind = "entity", offset = 0, size = 8, flags = 1 },
  { name = "slots", kind = "array", offset = 8, size = 32, flags = 1, nested = "Slot", count = 4 },
]
```

(The hash values in this example are not real.)

## Checks when a dump is loaded

`de_type_registry_load_dump` registers the enums and types into a registry, then checks them.
It fails when one of these is true. Types registered before the failure stay in the registry, so use a new registry for each load.

- the file is not valid TOML, or a key is missing or has the wrong type: `DE_ERR_PARSE`;
- `format` is not `"dengine-registry"` or `format_version` is not 1: `DE_ERR_UNSUPPORTED`
  ("regenerate the dump with this engine");
- the schema hash that the loader computes for a type or enum differs from its `hash`, or the
  computed registry hash differs from `registry_hash`: `DE_ERR_VERSION_MISMATCH` (the file was
  edited or is corrupt);
- a type does not register (for example, a field names a type that the file does not define).

`de-cook world --registry` makes more checks, because a scene does not record its schema:

- every engine type that the cook knows (ECS built-ins and render components) must have the same
  schema hash in the dump as in the cook. A different hash means the dump is from another engine
  version;
- every component in a scene must be a type in the dump, and every key in a component table
  must be a field of that type (`DeChildOf` and `DeChildren` are skipped, as the scene importer
  skips them).

Each of these is an error ("the registry dump is stale or from another game: regenerate it").
The cook does not write output when there is an error.

## Registry hash

`de_type_registry_hash` gives one 64-bit value for the whole registry. Sort all type and enum
names by byte value. Start with `h = 0`. For each name, in that order:

1. `h = de_hash64(name bytes and the terminating NUL byte, seed h)`;
2. `h = de_hash64(the 8 bytes of the entry's schema hash, little-endian, seed h)`.

`de_hash64` is XXH3-64 with a seed. The registry hash changes when a type or enum is added,
removed, renamed or changes its schema hash. It does not change for tooltips, units or ranges,
because the schema hash does not include them.

## Version history

| Version | Change |
| :- | :- |
| 1 | First version (DENG-875). |

# Backend dev mode: from a new game to a signed-in content upload

DENG-1045. Disegno DBE-R26.AC1 (the 8 steps of DBE section 7). Target: 30 minutes or less, on one
machine, with no account, no network and no server. Everything here uses `127.0.0.1` only.

The code is `examples/backend_dev/` (one file, `main.c`, and its `game.toml`). Copy it into your
game; the numbers below are the steps of the spec.

## What dev mode is today

`de_backend_dev_create` (`de_backend.h`) runs the server, rate limits, auth with the fake `dev`
sign-in provider, tenancy and content in one process. It binds loopback only (any other address
is `DE_ERR_INVALID_ARGUMENT`), keeps SQLite in memory unless you pass `db_path`, and has no TLS.
Your program calls `de_backend_server_poll` in its loop.

## Client integration: rate limits for loopback tests (DENG-1349)

All clients of a dev server share one loopback IP, so the built-in limits (for example 10 burst
for sign-in) return 429 `rate_limited` in a test with many clients. Set `desc.ratelimit` to a
`de_backend_ratelimit_desc`: its `defaults` are the rules and its `ceiling` is the most a tenant
config may set (a 0 field takes the built-in value, or the default for the ceiling). Leave it
NULL for today's limits. `de_backend_dev_ratelimit(dev)` returns the limiter.

```c
de_backend_ratelimit_desc rl = {0};
for (u32 c = 0; c < DE_BACKEND_CLASS_COUNT_; ++c)
    for (u32 s = 0; s < DE_BACKEND_RATE_SCOPE_COUNT_; ++s) {
        rl.defaults.rules[c][s].per_minute = DE_BACKEND_RATE_MAX / 10;
        rl.defaults.rules[c][s].burst = DE_BACKEND_RATE_MAX / 10;
        rl.ceiling.rules[c][s] = rl.defaults.rules[c][s];
    }
dev_desc.ratelimit = &rl;
```

## Client integration: cloud-save size and slot limits (DENG-1356)

Cloud saves (`saves/{slot}` routes, compare-and-set on `base_version`) limit each save to
`max_bytes` and each account to `max_slots` per tenant. A tenant without a `saves` config gets
1 MiB and 16 slots, as before. Two levels set the limits:

- The tenant config section `"saves": {"max_bytes": 3145728, "max_slots": 64}` sets them for one
  tenant. A value over the server ceiling is refused when the config is applied
  (`saves.max_bytes` or `saves.max_slots` in the errors).
- The server ceiling is `de_backend_saves_desc.limits` (`de_backend_saves_limits`): 0 means 4 MiB
  and 256 slots, which is today's behavior. Hard maximums are `DE_BACKEND_SAVE_BYTES_HARD_MAX`
  (64 MiB) and `DE_BACKEND_SAVE_SLOTS_HARD_MAX` (4096). A larger ceiling makes `de_backend_saves_create`
  fail with `DE_ERR_INVALID_ARGUMENT`. Above 6 MiB, also raise `limits.max_json_string_bytes`
  (default 8 MiB) so it covers the base64url text.

A single-body save is one request body, so memory for one request is bounded by the byte ceiling,
whatever the tenant sets. Large saves should use the chunked routes below (DENG-1359).
Over a limit the server answers 413 `save_too_large` or 422 `too_many_slots`;
the error `details` hold `{"limit": n}` with the tenant's limit. Compare-and-set and 409
`version_conflict` are unchanged.

The dev server serves the saves routes. To raise the ceilings in a test, set `desc.saves`:

```c
de_backend_saves_limits lim = {.max_bytes_ceiling = 6u << 20, .max_slots_ceiling = 512};
dev_desc.saves = &lim;  /* then apply a tenant config with "saves":{"max_bytes":6291456} */
```

## Client integration: chunked saves (DENG-1359)

A save can be uploaded and downloaded in parts, so the memory of the server and of the client for
one request is bounded by the part size (`chunk_bytes`, 256 KiB by default), not by the save. The
single-body `PUT saves/{slot}` and `GET saves/{slot}` keep working, so small saves need no change.

Upload (all calls need the access token; the base version works as in the single-body `PUT`):

1. `POST saves/{slot}/uploads` with `{"schema","base_version","size"}` (the byte count of the
   save). The answer is 201 with `upload_id`, `chunk_bytes` and `chunks`. A `size` over the
   tenant's `max_bytes` is 413 `save_too_large` with `details.limit`. A stale `base_version` is 409
   `version_conflict` at once. A new session for a slot replaces the account's older one for it;
   an account has at most 4 open sessions (409 `too_many_uploads`).
2. `PUT saves/{slot}/uploads/{id}/parts/{index}` with `{"data": "<base64url>"}` for index 0 to
   `chunks - 1` (otherwise 400 `invalid_chunk`). Every part is `chunk_bytes` long except the last (422 `invalid_chunk_size`
   with `details.expected` otherwise). Send a part again to replace it. If the bytes received
   would pass `max_bytes`, or the tenant lowered `max_bytes` during the upload, the answer is 413
   `save_too_large` and the session is dropped.
3. `POST saves/{slot}/uploads/{id}/commit` makes the whole save visible in one transaction:
   200 with the slot (`version`, `size`, `hash`, `chunk_bytes`, `chunks`). Readers see the old
   save until then, never a partial one. A save that changed since `base_version` is 409
   `version_conflict` (same body as today) and the session is dropped. A missing part is 409
   `upload_incomplete` with `details.missing`; send it and commit again.

To resume after a crash or a lost connection, `GET saves/{slot}/uploads/{id}` gives `received`
and `next_missing`. To give up, `DELETE saves/{slot}/uploads/{id}` (204). A session that gets no
part for `upload_ttl_s` (one hour by default) expires: its parts are deleted and it never counts
against `max_slots` (only a committed save takes a slot). A request for an expired session is 404
`upload_not_found`; start again.

Download: `GET saves/{slot}` answers the metadata of a chunked save with `"data": null`,
`chunk_bytes` and `chunks`. Read the parts with `GET saves/{slot}/chunks/{index}?version=n`, where
`n` is the `version` from the metadata. Each answer has `data` (base64url) for that part; if the
save changed meanwhile the answer is 409 `version_conflict`, so a client never joins parts of two
saves. Check the SHA-256 of the joined bytes against `hash`. The chunk route also works for a
save written with the single-body `PUT`.

The server settings are `de_backend_saves_limits.chunk_bytes` (4 KiB to 1 MiB) and
`.upload_ttl_s`; the dev server takes them through `desc.saves` like the ceilings. A part is a
request, so a 16 MiB save at the default part size is 64 requests: raise the `saves` class rate
rule if a game saves large files often.

## Client integration: lobbies and the auth handle (DENG-1262)

Dev mode also wires the lobbies module (the `lobbies/*` routes and matchmaking, with the tenant's
default `lobbies` config). Two accessors give game code what a table host needs:

- `de_backend_dev_auth(dev)` returns the `de_backend_auth` handle (for example to verify access tokens).
- `de_backend_dev_lobbies(dev)` returns the `de_backend_lobbies` handle. A table host uses it with
  `de_backend_lobbies_session` (seats and content of a started lobby), `de_backend_lobbies_redeem_ticket`
  and `de_backend_lobbies_close`.

Both are owned by `dev` and stay valid until `de_backend_dev_destroy`. Flow to start a table:
players sign in at `POST /v1/{tenant}/auth/dev`, one creates a lobby (`POST lobbies`), others join
by code, the host starts it (`POST lobbies/{id}/start`), then each player fetches a ticket
(`POST lobbies/{id}/ticket`) and the table host redeems it. Dev mode sets no connect key, so the
ticket route issues no connect tokens; the session host is the lobby host. The server still binds
loopback only and the `dev` provider is still refused in production configs. Playfoil can drop
`pf_table_dev` and use these accessors. The test `backend_dev.lobby_and_table_start` shows the flow.

Not there yet (so not in this walkthrough): the `de backend dev` command (dev mode is a library
call; `examples/backend_dev` is the small host), the hook worker and the session host with hot
reload (DENG-1043, DENG-1044), and a two-seat session.

## Client integration: the first turn timer of a hosted game (DENG-1360)

Session plug-in ABI 1.2 adds an optional `on_started(const void *state, de_session_plugin_result *out)`
to `de_session_plugin_api` (`include/dengine/de_session.h`). The host calls it once, right after
`create()` succeeds, and reads `timer_seat`, `timer_ms` and `clock_ms` of `out` exactly as it reads an
`apply()` result. So the first player's turn timer starts at session start, before any action.

- Declare `abi_minor = DE_SESSION_PLUGIN_ABI_MINOR` (2) and set `on_started`. The function must not
  change the game (`state` is const).
- Expiry works as for any timer: the host logs the `default_action`, applies it, and replay re-applies
  the logged action. The start request is not logged, because `create()` and `on_started()` are
  deterministic, and replay does not call `on_started`.
- ABI 1.0 and 1.1 plug-ins load unchanged and have no start-time timer. The host ignores an
  `on_started` pointer in a table that declares `abi_minor` below 2.
- The test `session.start_timer_expires_without_actions` shows the flow.

## Prerequisites

A configured dev build (`docs/building.md`). One build target is enough:

```sh
cmake --preset dev
cmake --build --preset dev --target backend_dev
B=build/dev/examples/backend_dev/backend_dev
```

## The 8 steps

**1. Add `[backend]` to `game.toml`.** Copy `examples/backend_dev/game.toml`. Set `tenant`
(`^[a-z][a-z0-9_-]{1,31}$`), `providers` and the `[backend.hooks]` limits. Dev mode forces
`environment = "dev"` and adds the `dev` provider; a production tenant config that lists `dev` is
refused (DBE-R26.AC3). Check the file at once:

```sh
$B export path/to/game.toml
```

An unknown key or a value out of range fails with `file:line: backend.<key>: <why>`.

**2. Describe each content type as a reflected struct.** `DeckMeta` in `main.c`: a struct, a
`de_field_info` array (`DE_FIELD_SERIALIZE`, plus `DE_FIELD_SEARCHABLE` or `DE_FIELD_FILTER` for
fields that appear in search filters), then `de_type_register` into a `de_type_registry`. Put the
registry and the type name in a `de_backend_content_type_desc` (`id`, `registry`, `schema_type`).
Dev mode registers it for you from `de_backend_dev_desc.types`.

**3. Write the validator hook.** `validate_deck` in `main.c`: it gets the uploaded bytes and the
metadata, and returns allow, or deny with reasons. Set it in `de_backend_content_type_desc.validate`.
With no publish hook, the tenant's `publish_default` applies.

**4. Session plug-in.** Skipped: this sample has no online session (DENG-1044).

**5. Start dev mode.** `de_backend_dev_create` with the parsed `[backend]` block, then poll. In
the sample:

```sh
rm -f stop
$B serve path/to/game.toml --port 21083 --stop-file stop &    # prints: listening 127.0.0.1:21083 ...
```

Pick any free port above 1024 (`[backend.dev] port` is the default; without it the port is
ephemeral and `serve` prints it). Use a fresh `--stop-file` name each time: an old file stops the
server at once. **Shut down** with `touch stop`; `serve` prints `stopped` and exits.

**6. Sign in and use content.** The game side is `de_backend_client_create`, `de_backend_client_sign_in`
(provider `dev`, body `{"user":"alice"}`; any name works) and `de_backend_client_call`. Every call
returns a handle at once; a game polls `de_backend_call_done`, the sample waits. The task system
needs `de_fp_env_init_thread()` on the creating thread first. Run it:

```sh
$B client path/to/game.toml --port 21083 --user alice
```

Expected: `sign in as alice: ok`, `POST items: 201`, `POST items/1/versions: 201`,
`POST items/1/publish: 200` (`"state":"public"`), then one `422 invalid_content` with the reason
from your hook (the sample uploads a bad file on purpose), then `upload ok` and exit 0.

**7. Conformance suite.** Not possible in dev mode yet: `de-backend-conformance` needs two tenants
and dev mode serves one (it answers "the suite could not run"). UNVERIFIED. Follow-up filed under
DENG-922. Run it against a real deployment of the same hooks.

**8. Tenant config for the operator.** `$B export path/to/game.toml` prints the production tenant
config (`environment` production, no `dev` provider). Give it to the operator.

## Timing (macOS, Apple silicon, local loopback, warm compiler cache)

See the table in the PR for the run. Machine time is the dominant measured part; reading and
editing your own types in steps 2 and 3 is not measured.

| Step | What | Seconds |
| :- | :- | -: |
| 0 | `cmake --preset dev` | 20 |
| 0 | build `backend_dev` | 16 |
| 1 | copy `game.toml`, `export` | under 1 |
| 5 | start `serve` | under 1 |
| 6 | `client`: sign in, upload, publish, refused upload | under 1 |
| 8 | `export` | under 1 |
| | Total machine time | about 40 |

A build with a cold compiler cache takes longer (not measured). That still leaves most of the 30
minutes for writing your own types and hooks.

## Verified and not verified

- Verified here, 2026-12-01: steps 1, 2, 3, 5, 6 and 8 on macOS, loopback only; shut down with the
  stop file.
- UNVERIFIED: step 4 (no plug-in yet), step 7 (needs two tenants), the `de backend dev` command,
  hot reload, and any real Apple, Steam or device sign-in. A manual run on Windows and Linux.

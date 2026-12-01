# Session host: capacity benchmark and headless runs

DENG-1090. Disegno PFL-R58.AC2 and PFL-R58.AC3. The headless session host is `de-session-host`
(`tools/session_host`, DENG-1089). The idle-session memory budget is a unit test
(`session.idle_sessions_memory_budget`, DBE-R16.AC3). This page covers **active** sessions and the
steps an owner runs on a Windows and a Linux machine.

## The benchmark: `bench_session`

`tests/perf/session/bench_session.c` keeps N four-seat `count21` sessions running in process over
the loopback transport. Each round, every session takes one scripted action from the seat to
move, and the four seats read the replies. A finished game is replaced at once, so N stays
constant. It prints actions per second, the peak resident set of the process (`ru_maxrss` on
POSIX, `PeakWorkingSetSize` on Windows) and the peak bytes of the host and transport (counting
allocator; plug-in state is not counted). The last line is machine-readable:

```
RESULT sessions=1000 seats=4 seconds=10.057 actions=104000 actions_per_s=10341 peak_rss_mb=12.5 peak_alloc_mb=2.97
```

Options: `--sessions N` (default 1000), `--seats 2..8` (default 4), `--ms T` (default 10000),
`--quick` (50 sessions, 0.3 s). Exit code 1 only when the host rejects an action or loses a
session. Numbers are never asserted. `ctest -R perf.session` runs the `--quick` smoke (under 1 s);
the full run is by hand only. Use a Release build for numbers and keep the machine idle.

## macOS numbers (DENG-1090, Apple Silicon, macos-release, loopback, machine under load 4 to 7)

| Sessions (4 seats) | Actions per second | Peak RSS | Peak allocation |
| :- | -: | -: | -: |
| 200 | 10,500 | 11.8 MB | 2.6 MB |
| 1,000 | 10,300 | 12.5 MB | 3.0 MB |
| 5,000 | 10,300 | 14.8 MB | 5.0 MB |

The process starts at 8.5 MB RSS. 1,000 active sessions add about 4 MB. A quiet dev-preset run
reached 24,000 actions per second at 100 to 200 sessions, so treat the rate as load-sensitive.
A profile showed the time in the loopback transport and the host's linear `find_conn` and
`find_session` lookups, not in the game plug-in.

## After the id index (DENG-1108, same machine, macos-release, `--ms 20000`, load 3 to 5)

The host now finds a connection or a session through an id-indexed hash (`session_host.c`), and
the loopback transport finds a connection by slot (id N is entry N - 1). Arrays keep their order,
so tick order, logs and replay are unchanged.

| Sessions (4 seats) | Before (actions/s) | After (actions/s) |
| :- | -: | -: |
| 200 | 7,385 | 1,305,429 |
| 1,000 | 7,303 | 1,291,030 |
| 5,000 | 6,915 | 1,202,636 |

## After reclaiming closed connections (DENG-1109, same machine, macos-release, `--ms 20000`, load 4 to 5)

The loopback transport now frees the slot of a connection that is closed and has no queued
messages. A connection id is `(generation << 32) | (slot + 1)`: the first ids are still 1, 2, 3,
and a reused slot gets a new generation, so a stale id finds nothing and never reaches the new
connection. Lookup stays a slot index. A closed connection with unread messages keeps its slot
until the client reads them. The byte count of a reclaimed connection reads 0. The session pool
finds a connection through a hash index over its ordered array (`find_conn` was a linear scan).

| Sessions (4 seats) | Actions per second | Peak allocation | Peak RSS |
| :- | -: | -: | -: |
| 200 | 1,299,579 | 0.18 MB | 8.7 MB |
| 1,000 | 1,289,532 | 0.78 MB | 9.5 MB |
| 5,000 | 1,214,919 | 4.98 MB | 14.7 MB |

Before, `peak_alloc_mb` in a 20 s run was about 640 MB; it now follows the session count, so a
long run is as meaningful as a short one. The rate is the same as after DENG-1108.

## Pool with worker processes: `bench_session_pool` (DENG-1102)

`tests/perf/session/bench_session_pool.c` measures the session pool (DENG-1087, DENG-1099) with
`--workers W` worker processes of one tenant (PROCESS isolation, POSIX only). Every round, each
session takes one `count21` action, the pool is updated once, and every seat reads its replies. A
finished game is replaced by a new lobby at once. `sessions_per_s` counts games played to the end.

```sh
cmake --build --preset dev --target bench_session_pool
./build/dev/tests/perf/session/bench_session_pool --sessions 200 --workers 4 --ms 5000
./build/dev/tests/perf/session/bench_session_pool --sessions 200 --workers 4 --ms 5000 --pipeline
```

`de_session_pool_desc.pipeline` (opt-in, default false) writes messages, disconnects and updates
to the workers without waiting, and takes the answers at the next update in worker order. Results,
log records, input logs and client bytes are the same as without it
(`tests/unit/backend/test_session_pool_pipeline.c`). Client replies then go out at the next update.

Apple Silicon, dev preset, 4 seats, 5 s runs, sync and pipeline run back to back (load 3 to 4):

| Sessions | Workers | Sync actions/s | Sync games/s | Pipeline actions/s | Pipeline games/s |
| :- | -: | -: | -: | -: | -: |
| 200 | 4 | 53,510 | 4,839 | 84,476 | 7,680 |
| 1,000 | 4 | 54,794 | 4,799 | 67,568 | 6,143 |
| 1,000 | 8 | 54,141 | 4,795 | 72,117 | 6,393 |

The synchronous path already meets the DBE NFRs with a wide margin: 200 tables per process
(PFL-R58.AC2, DBE-R16.AC3) take about 3.7 ms per round, far below the 150 ms p95 of DBE-R7. So the
pipeline stays opt-in. Under heavy load (load 13) the sync rate fell to about 24,500 actions/s.

## Windows (x64, clang-cl or MSVC)

Run in a Developer PowerShell (or any shell with `cmake`, `ninja` and `clang-cl` on the path):

```powershell
cmake --preset windows-headless-release
cmake --build --preset windows-headless-release --target de-session-host bench_session test_session test_session_udp test_session_service
ctest --preset windows-headless-release -R "session"
.\build\windows-headless-release\tools\session_host\de-session-host.exe check --config <config.toml>
.\build\windows-headless-release\tests\perf\session\bench_session.exe --sessions 1000 --ms 10000
.\build\windows-headless-release\tests\perf\session\bench_session.exe --sessions 5000 --ms 10000
```

Check: the build has no GPU, audio or UI target (headless); `ctest` reports every `session.*`
test as passed (the child-process test of `de-session-host` is POSIX only; the in-process service
tests run); `check` prints `config ok`. Record the two `RESULT` lines. The cross build from macOS
(`windows-xwin-dev`, also with `-DDE_HEADLESS=ON`) compiles and links `de-session-host.exe` and
`bench_session.exe` without warnings; it has never been run.

## Linux (x64, Clang)

```sh
cmake --preset linux-headless-release
cmake --build --preset linux-headless-release --target de-session-host bench_session test_session test_session_udp test_session_service
ctest --preset linux-headless-release -R "session"
./build/linux-headless-release/tools/session_host/de-session-host check --config <config.toml>
./build/linux-headless-release/tests/perf/session/bench_session --sessions 1000 --ms 10000
./build/linux-headless-release/tests/perf/session/bench_session --sessions 5000 --ms 10000
```

On Linux `ctest` also starts `de-session-host` as a child process (`session_service`, ports on
127.0.0.1, ephemeral). Check the same things as on Windows, then confirm that the process has no
display or GPU library: `ldd build/linux-headless-release/tools/session_host/de-session-host`
shows no `libGL`, `libvulkan`, `libX11` or `libwayland`. Record the two `RESULT` lines. No Linux
build was made for DENG-1090 (no Linux host or sysroot was available).

## Config for `check`

`de-session-host check --config <file>` parses only. A running service needs a database seeded
with the tenant (`de_backend_tenancy_apply`); the format and every key are in
`include/dengine/de_session_service.h`. A minimal file:

```toml
database = "backend.db"
signing_key_file = "sign.key"
connect_key_file = "connect.key"
public_address = "127.0.0.1:7777"
log_dir = "logs"

[[tenant]]
id = "alpha"
plugin = "count21_plugin.dll"
```

## Report back

Add the `RESULT` lines and the OS, CPU and RAM of each machine as a comment on DENG-1090.

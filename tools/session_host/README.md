# de-session-host: hosting and runbook

`de-session-host` runs the headless session host (DENG-1089, Disegno DBE-R16) as a service. It
loads one config file, opens the deployment database, loads the game plug-ins and listens for
players. On Linux, run it under systemd. On Windows, install it as a service with the commands
below. This file is the install, upgrade and rollback runbook (DENG-1107). It follows the runbook
of `de-backend-service` (`tools/backend_service/README.md`). That file also covers backups, the
reverse proxy and restore, which apply here too.

Files in `examples/`:

- `session-host.toml`: an example config.
- `de-session-host.service`: a systemd unit. The build does not install it.

## Commands

```
de-session-host [run] --config <file>
de-session-host check --config <file>
de-session-host install --name <service> --exe <path> [--display-name <text>]
    [--account <account>] [--dry-run] -- --config <file>
de-session-host reconfigure --name <service> --exe <path> [--account <account>]
    [--dry-run] -- --config <file>
de-session-host uninstall --name <service>
```

- `run` starts the service and runs until SIGTERM or SIGINT. On Windows, it also accepts a stop
  from the service control manager (SCM). It prints `<name>: http port N, udp port M` when it
  listens.
- `check` parses the config and prints the number of tenants. It does not open any file named in
  the config. Run it before every start and every upgrade.
- `install`, `reconfigure` and `uninstall` work on Windows only. They use the same helpers as
  `de-backend-service`. On other systems they stop with `DE_ERR_UNSUPPORTED`. Use systemd there.
- `install` and `reconfigure` read the config first. They stop when the config is bad, when its
  path is not absolute, or when `--name` differs from the `name` in the config. `--dry-run`
  prints the service command line and changes nothing.
- Exit codes: 0 for success, 1 when the service fails to start or run, 2 for a usage error or a
  bad config.

## Config file

The format is documented in `include/dengine/de_session_service.h`. Keep the file in a folder
that only the service account can write. Do not put secrets in it. It names key files, not keys.

The required keys are `database`, `signing_key_file` (or `signing_key_store`), `connect_key_file`,
`public_address` and `log_dir`. Each `[[tenant]]` table needs `id` and `plugin`. The parser
refuses an unknown key, a wrong type and a value out of range. The error names the line and the
key.

Notes:

- `name` is the service name. On Windows, it must match the name given to `install`.
- `database` is the deployment database that `de-backend-service` also uses. Each tenant must
  already exist in it. Create tenants in the database (`de_backend_tenancy_apply`, or the admin routes) before the first
  start.
- `http_bind` serves the health route and the lobby routes. Keep it on loopback and put the
  reverse proxy in front. `udp_bind` and `public_address` are the player-facing socket.
- `log_dir` must exist. The service writes input logs there (DBE-R20). Its account needs write
  access.
- `isolation = "process"` runs each pool worker in its own process. Use it on servers.

### Opt-in settings

- `pipeline = true` (DENG-1102, DENG-1122): a top-level boolean key. It lets the pool write calls
  to the worker processes without waiting for each answer. Results and logs stay the same, but
  client replies go out at the next update. It works with process isolation only, and the
  default is off (`false`). The parser refuses a value that is not `true` or `false`. It also
  refuses `pipeline = true` with `isolation = "in_process"`. With `isolation = "default"`, it
  takes effect only where the default is process isolation (POSIX). See
  `docs/testing/session-host.md` for the measured gain.
- `match_history` (DENG-1094): a tenant config section in the database, not in this file. It
  sets `keep_days` (1 to 3650, default 365) and `max_per_account` (1 to 10000, default 1000).
  The service stores every finished match. Players read their own matches with
  `GET /v1/{tenant}/me/matches`. Set it in the tenant config with the tenancy API or the admin routes (`de_backend.h`, DBE-R48).
  The retention runs on each new record.

## Layout on the server

Keep each release in its own folder. Do not overwrite a release in place. The previous release is
your rollback.

```
/opt/de_session_host/
  releases/1.0.0/de-session-host
  releases/1.0.1/de-session-host
  plugins/<game>.so            (game plug-ins; see "Plug-ins and upgrades")
/etc/de_session_host/
  session-host.toml
  signing.key                  (32 to 64 random bytes)
  connect.key                  (32 random bytes)
/var/lib/de_session_host/
  backend.db                   (WAL files are next to it)
  input-logs/
```

On Windows, use `C:\de_session_host\` with the same sub-folders (`releases`, `config`,
`secrets`, `data`).

## Key file permissions

`signing_key_file` and `connect_key_file` use the same reader as `de-backend-service`. The
service never prints a key. It does not start when a key is missing, has the wrong length, or
can be read by other accounts. The signing key is 32 to 64 bytes. The connect key is exactly 32
bytes. Trailing newlines are not part of the key.

- Linux and macOS: the owner is the service user and the mode is 600. Group and other bits stop
  the service. A symbolic link stops the service.

  ```
  head -c 48 /dev/urandom > /etc/de_session_host/signing.key
  head -c 32 /dev/urandom > /etc/de_session_host/connect.key
  chown de_session_host: /etc/de_session_host/*.key
  chmod 600 /etc/de_session_host/*.key
  ```

- Windows: the file is not a reparse point, the owner is the service account, and the DACL gives
  access only to the service account, `SYSTEM` and `Administrators`. Set it in an administrator
  PowerShell, for each key file:

  ```
  icacls C:\de_session_host\secrets\signing.key /setowner "NT SERVICE\de_session_host"
  icacls C:\de_session_host\secrets\signing.key /inheritance:r /grant:r `
      "NT SERVICE\de_session_host:R" "SYSTEM:F" "Administrators:F"
  icacls C:\de_session_host\secrets\signing.key
  ```

  The last command must list only those three accounts.

`signing_key_store` reads the signing key from the OS secret store. See "OS secret store" in
`tools/backend_service/README.md`. The connect key always comes from a file.

The signing key must be the same key that `de-backend-service` uses on the same database, or the
two services refuse each other's tokens. The connect key must match the `connect_key` that the
lobbies of this deployment use.

## Install on Linux (systemd)

1. Copy the release to `/opt/de_session_host/releases/<version>/`.
2. Create the service user and the folders. Create the key files as shown above.
3. Copy `examples/session-host.toml` to `/etc/de_session_host/session-host.toml`. Edit it.
4. Check the config: `/opt/de_session_host/releases/<version>/de-session-host check --config
   /etc/de_session_host/session-host.toml`.
5. Copy `examples/de-session-host.service` to `/etc/systemd/system/`. Set `ExecStart` to your
   release folder. Change `ReadWritePaths` if your data folders differ.
6. Run `systemctl daemon-reload`, then `systemctl enable --now de-session-host`.
7. Check the health route (see "Health checks").

The unit restarts the service 5 s after a failure (`Restart=on-failure`, `RestartSec=5`).

## Install on Windows (administrator PowerShell)

Windows has not yet been run on a real server for this tool. See "Current limits".

1. Copy the release to `C:\de_session_host\releases\<version>\`.
2. Check the config with `check`. Use an absolute path.
3. Dry run. It prints the command line and changes nothing:

   ```
   C:\de_session_host\releases\1.0.0\de-session-host.exe install --name de_session_host `
       --exe C:\de_session_host\releases\1.0.0\de-session-host.exe --dry-run -- `
       --config C:\de_session_host\config\session-host.toml
   ```

4. Run the same command without `--dry-run`. The service command line becomes
   `"<exe>" run --config <file>`. The install sets these:
   - The account is `NT SERVICE\de_session_host` (a virtual account). Give it full control of
     `data\` and read access to `secrets\` and `config\`. Give no access to other accounts.
   - Start type is automatic (delayed start). Recovery restarts the service after 5 s on every
     failure. The failure count resets after 1 day. Recovery also runs when the process stops
     with an error.
5. Start the service: `sc.exe start de_session_host`.
6. Check the health route.

Check the recovery settings with `sc.exe qfailure de_session_host` and
`sc.exe qfailureflag de_session_host` (the flag must be 1).

## Health checks

The service has two routes on `http_bind:http_port`. Neither route has a body that contains a
secret. Use the status code only.

| Route | 200 | 503 |
| :- | :- | :- |
| `GET /v1/_health` | `{"status":"ok","uptime_s":N}`: the database is readable. | `unavailable` |
| `GET /v1/_session_health` | `{"status":"ok", "udp_connections":N, "tenants":[...]}` | `unavailable`: a tenant has no running worker, or the pool is not up. |

`/v1/_session_health` lists these counters for each tenant: `workers`, `sessions`,
`connections`, `results`, `crashes` and `restarts`. A rising `crashes` count means a plug-in or
a worker is failing. Look in the logs.

```
curl -fsS http://127.0.0.1:8444/v1/_session_health
```

Proxy settings: check `/v1/_session_health` every 5 s, with a 2 s timeout. Two failures mark the
service down. One success marks it up. The UDP socket is not behind the HTTP proxy. Open the UDP
port in the firewall for players, and only that port.

## Logs

- The service writes status and errors to stderr, and the bound ports to stdout.
- Under systemd, read them with `journalctl -u de-session-host`. Add `-f` to follow, and
  `--since "10 min ago"` to narrow.
- On Windows, the service has no console. Start `run` from a console to see start-up errors. A
  start failure also exits with code 1, and the SCM then restarts the service.
- Input logs are files in `log_dir`. Each name starts with `s<start time>`. Keep them as long as
  your support policy needs them. Delete old ones with a scheduled job. The service does not
  delete them.
- A start failure names the cause. Common causes: a missing tenant in the database, a missing
  plug-in file, a key file with wrong permissions, a plug-in with the wrong ABI major version
  (`DE_ERR_VERSION_MISMATCH`), and a port that is in use.

## Plug-ins and upgrades

Game plug-ins are shared libraries that the host loads at start. A plug-in with another ABI
major version does not load. Deploy a new plug-in with a release, and restart the service. The
pool closes every session as aborted at a stop, so players lose open matches. Upgrade in a quiet
period, and tell the players first.

## Upgrade

1. Copy the new release to `releases/<new>/`. Do not change the current release folder.
2. Make a database backup (see `tools/backend_service/README.md`, "Backups and restore to a new server"). Write down the
   backup name. You need it to roll back after a schema change.
3. Run `check` with the new binary and the live config.
4. Write down the current command line. Linux: the `ExecStart` line. Windows:
   `sc.exe qc de_session_host`.
5. Stop the service. Linux: `systemctl stop de-session-host`. Windows:
   `sc.exe stop de_session_host`, and wait for STOPPED. Open matches end as aborted.
6. Point the service to the new release.
   - Linux: change `ExecStart` to the new folder, then `systemctl daemon-reload`.
   - Windows:

     ```
     C:\de_session_host\releases\<new>\de-session-host.exe reconfigure --name de_session_host `
         --exe C:\de_session_host\releases\<new>\de-session-host.exe -- `
         --config C:\de_session_host\config\session-host.toml
     ```
7. Start the service. Migrations of the shared database run on start.
8. Check both health routes. Open one lobby and join it from a test client.
9. If a check fails, roll back at once.

Keep the old release folder until the next upgrade.

## Rollback

Migrations only go forward. An older binary refuses a newer schema (`DE_ERR_VERSION_MISMATCH`)
and does not start. The steps depend on the schema.

When the schema did not change:

1. Stop the service.
2. Point the service back to the old release (`ExecStart`, or `reconfigure` with the old `--exe`).
3. Start the service and check both health routes.

When the schema changed (the old release does not start, or the release notes list a migration):

1. Stop the service. Stop `de-backend-service` on the same database too.
2. Restore the backup from step 2 of the upgrade (`de-backend-admin backup restore ...`). Writes
   after the backup are lost. Write the time window in the incident log.
3. Point the service back to the old release, start it and check both health routes.

## Remove

Stop the service, then remove it.

- Linux: `systemctl disable --now de-session-host`, then delete the unit file and run
  `systemctl daemon-reload`.
- Windows: `de-session-host uninstall --name de_session_host`. Uninstall refuses a running
  service.

The data, release and key folders stay on the disk.

## Current limits

- The Windows install, reconfigure and uninstall paths compile and their arguments are tested
  with `--dry-run`. No test has run them against a real service manager yet. The systemd unit
  has not run on a real Linux host either. Both need an owner check.
- Run one `de-session-host` per process. A service belongs to one thread.

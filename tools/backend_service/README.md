# de-backend-service: hosting and runbook

`de-backend-service` runs de_backend as a Windows service, or as a systemd unit on Linux. It
restarts after a failure, and it serves a health route that the reverse proxy checks. This file
is the install, upgrade and rollback runbook (DENG-995, Disegno DBE-R46).

Targets (DBE-R46):

- A crashed service is serving again in less than 30 s (AC1).
- An upgrade and a rollback each take less than 15 min from this runbook (AC2).
- Availability is 99.5% per month (about 3.6 h of outage per month).
- During an outage, clients report offline (`DE_BACKEND_CLIENT_OFFLINE`), and local play
  continues (AC3).

## What the service does

- `de-backend-service run` starts the server with the health route (`GET /v1/_health`) and the API
  spec. It also starts rate limits, sign-in, tenancy, content, profiles, lobbies, leaderboards,
  saves and the admin routes.
- On Windows, the process connects to the service control manager (SCM). When you start it from
  a console, it runs in the foreground, and Ctrl+C stops it.
- On Linux and macOS, SIGTERM or SIGINT stops it cleanly.
- The database is SQLite in WAL mode. A committed write survives a process crash. The client
  receives a reply only after the commit.
- `GET /v1/_health` returns `200 {"status":"ok","uptime_s":N}` when the service can read its
  database. Otherwise it returns `503 unavailable`. The route contains no secrets.

Current limits (follow-ups under DENG-922):

- Windows has no secret-file check yet. Thus `run` cannot read `--signing-key-file` on Windows.
  It stops with `DE_ERR_UNSUPPORTED` until the Windows secret store follow-up is done. Until then,
  use the Linux host for production.
- Hook workers (DENG-1030) and session host pools (DENG-953) do not exist yet. When they are
  built, they use the same service loop (`de_backend_service_run`) and the same recovery settings.

## Layout on the server

Keep each release in its own folder. Do not overwrite a release in place. The previous release
is your rollback.

```
C:\de_backend\
  releases\1.0.0\de-backend-service.exe
  releases\1.0.1\de-backend-service.exe
  data\backend.db             (the database; WAL files are next to it)
  secrets\signing.key         (32 to 64 random bytes)
  backups\                    (from de-backend-admin backup)
```

Linux uses `/opt/de_backend/releases/<version>/` and `/var/lib/de_backend/` in the same way.

## Install (Windows, administrator PowerShell)

1. Copy the release to `C:\de_backend\releases\<version>\`.
2. Install the service. Write the run options after `--`:

   ```
   C:\de_backend\releases\1.0.0\de-backend-service.exe install --name de_backend `
       --exe C:\de_backend\releases\1.0.0\de-backend-service.exe -- `
       --db C:\de_backend\data\backend.db --signing-key-file C:\de_backend\secrets\signing.key `
       --bind 127.0.0.1 --port 8443
   ```

   The install command sets these:
   - The account is `NT SERVICE\de_backend` (a virtual account). Give it full control of `data\`
     and read access to `secrets\`. Do not give access to other accounts.
   - Start type is automatic (delayed start). The service depends on Tcpip.
   - Recovery: restart after 5 s on the first, second and later failures. The failure count
     resets after 1 day. Recovery also runs when the process stops with an error but did not
     crash ("Enable actions for stops with errors").
3. Start the service: `sc.exe start de_backend`.
4. Check the health route:
   `Invoke-WebRequest http://127.0.0.1:8443/v1/_health` returns status 200.

To check the recovery settings, run `sc.exe qfailure de_backend` and
`sc.exe qfailureflag de_backend` (the flag must be 1).

## Reverse proxy

The proxy is the only public entry point. The service binds to loopback, or to a private address
that only the proxy can reach. Configure the proxy as follows:

- Health check: `GET /v1/_health` every 5 s, with a 2 s timeout. Two failures mark the service
  down, and one success marks it up again. Use the status code only, not the body.
- When the service is down, the proxy returns 503 at once. Do not queue requests. Clients then
  report offline and continue local play.
- Send `X-Forwarded-For`. Give the proxy address in `--trusted-proxy` if the proxy is not on
  loopback.

## Restart test (AC1)

1. Find the process ID: `sc.exe queryex de_backend`.
2. Kill the process: `taskkill /F /PID <pid>`.
3. Measure the time until `/v1/_health` returns 200 again. It must be less than 30 s: 5 s for the
   restart delay plus the start-up time.

The automatic test is `backend_service.crash_restores_within_budget` (POSIX). It kills a server
with SIGKILL, starts a new one on the same port, and measures the time until health returns 200.
It also makes sure that no acknowledged write is lost.

## Upgrade (target: less than 15 min)

1. Copy the new release to `releases\<new>\`. Do not change the current release folder.
2. Make a backup: `de-backend-admin backup run ...` (see `tools/backend_admin`). Write down the
   backup name. You need it for a rollback after a schema change.
3. Write down the current command line: `sc.exe qc de_backend` (`BINARY_PATH_NAME`).
4. Stop the service: `sc.exe stop de_backend`. Wait for the state STOPPED. While the service is
   stopped, clients are offline.
5. Point the service to the new release. Use the same run options:

   ```
   C:\de_backend\releases\<new>\de-backend-service.exe reconfigure --name de_backend `
       --exe C:\de_backend\releases\<new>\de-backend-service.exe -- <the same run options>
   ```

6. Start the service: `sc.exe start de_backend`. Migrations run on start.
7. Check that `/v1/_health` returns 200, then do one sign-in and one read through the proxy. Run
   `de-backend-conformance` against the staging server.
8. If a check fails, do the rollback at once.

Keep the old release folder until the next upgrade.

## Rollback (target: less than 15 min)

Migrations only go forward. An older binary refuses a newer schema (`DE_ERR_VERSION_MISMATCH`),
and does not start. Thus, the rollback is different when the upgrade changed the schema.

Rollback when the schema did not change:

1. Stop the service: `sc.exe stop de_backend`.
2. Point the service back to the old release, with `reconfigure` and the old `--exe`.
3. Start the service, then check `/v1/_health`.

Rollback when the schema changed (the old release does not start, or the release notes list a
migration):

1. Stop the service.
2. Restore the backup from step 2 of the upgrade: `de-backend-admin backup restore ...`. Writes
   made after the backup are lost. Write down the time window in the incident log.
3. Point the service back to the old release with `reconfigure`, then start it and check
   `/v1/_health`.

## Remove

Stop the service, then run `de-backend-service uninstall --name de_backend`. Uninstall refuses a
running service. The data and release folders stay on the disk.

## Linux (systemd)

`install`, `reconfigure` and `uninstall` are for Windows only. On Linux, use a unit file:

```
[Unit]
Description=de_backend
After=network-online.target
Wants=network-online.target

[Service]
User=de_backend
ExecStart=/opt/de_backend/releases/1.0.0/de-backend-service run --db /var/lib/de_backend/backend.db \
    --signing-key-file /etc/de_backend/signing.key --bind 127.0.0.1 --port 8443
Restart=on-failure
RestartSec=5
StartLimitIntervalSec=0
TimeoutStopSec=10

[Install]
WantedBy=multi-user.target
```

To upgrade, copy the new release to `releases/<new>/`, make a backup, stop the unit, change
`ExecStart` to the new folder, run `systemctl daemon-reload`, then start the unit. To roll back,
change `ExecStart` back (and restore the backup if the schema changed). The signing key file must be mode 600 and owned by the
service user. Otherwise the service does not start.

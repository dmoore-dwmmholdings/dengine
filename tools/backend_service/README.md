# de-backend-service: hosting and runbook

`de-backend-service` runs de_backend as a Windows service, or as a systemd unit on Linux. It
restarts after a failure, and it serves a health route that the reverse proxy checks. This file
is the install, upgrade, rollback and disaster-restore runbook (DENG-995, Disegno DBE-R46;
DENG-996, DBE-R47).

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

- The Windows secret-file check (DENG-1074) and the Credential Manager reader (DENG-1054) are
  compiled and their rules are unit-tested, but they have not yet run on a real Windows server
  (owner task DENG-1084). Until that run passes, use the Linux host for production. The Linux
  libsecret reader also waits for a native run (DENG-1085).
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

## Signing key (DBE-R31)

`run` reads the signing key (32 to 64 bytes) from one of two places. Give exactly one option:

- `--signing-key-file <file>`: a file that only the service account can read.
- `--signing-key-store <name>`: an item in the OS secret store of the service account.

The service never prints the key. It does not start when the key is missing, too short or too
long, or when other accounts can read the file. Trailing newlines are not part of the key.

### Key file

- Linux and macOS: the owner is the service user, and the mode is 600. Group and other bits stop
  the service. A symbolic link stops the service.
- Windows: all of these must be true, or the service does not start:
  - The file is not a reparse point (a symbolic link or a junction).
  - The owner is the service account (for example `NT SERVICE\de_backend`).
  - The DACL is present. It gives access only to the service account, `SYSTEM` and
    `Administrators`. Deny entries are allowed. Any other allow entry, and any other entry type,
    stops the service.

  Set the owner and the DACL in an administrator PowerShell:

  ```
  icacls C:\de_backend\secrets\signing.key /setowner "NT SERVICE\de_backend"
  icacls C:\de_backend\secrets\signing.key /inheritance:r /grant:r "NT SERVICE\de_backend:R" `
      "SYSTEM:F" "Administrators:F"
  icacls C:\de_backend\secrets\signing.key
  ```

  The last command must show only those three accounts. The check looks at the file itself, not
  at the folders above it. Thus keep `secrets\` free of links and junctions too.

### OS secret store

The item belongs to the service account, because each account has its own store.

| OS | Store | Item |
| :- | :- | :- |
| macOS | Keychain | Generic password whose service is `<name>` |
| Windows | Credential Manager | Generic credential whose target is `<name>` |
| Linux | libsecret (Secret Service) | Item with the attribute `service` = `<name>` |

- macOS: `security add-generic-password -s <name> -a de_backend -w` (it asks for the key). The
  keychain must be unlocked, and the item must let the service read it without a dialog. If a
  dialog is necessary, the read fails. The service never shows a dialog.
- Windows: as the service account, `cmdkey /generic:<name> /user:de_backend /pass` (it asks for
  the key). Credential Manager keeps text as UTF-16. The service changes ASCII text back to its
  bytes, so use a text key, for example 43 or more base64 characters. A virtual account
  (`NT SERVICE\...`) cannot sign in to run `cmdkey`. For a virtual account, use the key file.
- Linux: `secret-tool store --label="de_backend signing key" service <name>` (it asks for the
  key). The Secret Service needs a D-Bus session and an unlocked collection for the service user.
  On most servers, the key file is simpler. The store is available only if the build found
  `libsecret-1` with pkg-config. Without it, `--signing-key-store` stops with
  `DE_ERR_UNSUPPORTED`.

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
     and read access to `secrets\`. Do not give access to other accounts. Set the owner and the
     DACL of the key file as "Signing key" tells you.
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
  loopback. For a pool of load balancers, give a CIDR range, for example
  `--trusted-proxy 10.0.0.0/8` or `--trusted-proxy fd00::/8`. A range with bits set past its
  prefix, such as `10.0.0.1/8`, is refused.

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

## Backups and restore to a new server (DBE-R47)

Targets (DENG-996, Disegno DBE-R47):

- Recovery point objective (RPO): a restore loses at most 1 h of database writes. The blob store
  and the audit log are in the same database, so they meet the same 1 h (the spec asks 24 h).
- Recovery time objective (RTO): the whole deployment runs on a new server less than 4 h after
  the start of the restore, from the off-site copy, with this runbook.
- After a restore, every account reference of every tenant names an account in the restored
  account store (AC2). `de-backend-admin backup restore` checks this, and refuses a restore that
  fails it. The test is `backend_backup.restore_to_new_server_keeps_accounts_and_tenants_consistent`.

### Schedule

1. Use a `backup.toml` with two destinations: the second disk and the off-site copy. Keep
   `interval_minutes` at the default of 55. The parser refuses values above 60.
2. Run `de-backend-admin backup tick --config backup.toml --key-file <backup key>` every 5 minutes (Task Scheduler or
   cron), as the service account. `tick` makes a backup only when one is due, then prunes.
3. Monitor `de-backend-admin backup status --config backup.toml`. It returns 0 when every
   destination holds a backup that is not older than 1 h, and 3 when the RPO is missed (it
   prints `rpo: missed`). Alert on exit code 3.
4. Keep the backup key and the signing key in the owner's password manager too, not only on the
   server. Without the backup key, the off-site copy cannot be read. Without the signing key,
   every player must sign in again.

### Restore to a new server (target: less than 4 h)

Write down the start time. Write each step's time in the incident log.

1. Install the release on the new server (see Install). Do not start the service yet.
2. Copy the newest `.debk` file from the off-site copy to the new server.
3. Copy the backup key and the signing key from the password manager to the new server. Give
   access only to the service account (Linux: mode 600).
4. Check the backup: `de-backend-admin backup verify --from <file.debk> --key-file <backup key>`. It decrypts the file,
   runs `integrity_check` and the account consistency check. If it fails, use the next older
   backup and write down the extra data loss.
5. Restore: `de-backend-admin backup restore --from <file.debk> --to <data dir>/backend.db --key-file <backup key>`. The
   target must not exist.
6. Start the service and check `/v1/_health`.
7. Move the public DNS name or the reverse proxy to the new server.
8. Do one sign-in and one read for each tenant. Run `de-backend-conformance` against the server.
9. Start the backup schedule on the new server, and check that `backup status` returns 0 after
   the first `tick`.
10. Write down the end time, and the time of the backup you restored (the data loss window).

### Yearly restore drill (AC1)

Once a year, do the restore steps above on a clean server, from the off-site copy, while the
production server continues to run. Do not move DNS (step 7). Use a test host name. The drill
passes when step 8 is complete less than 4 h after the start. Record the times and the result
on the DEngine issue for the drill.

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

# LAN discovery: the two-device check

DENG-1088 (Disegno DBE-R16). LAN discovery is `include/dengine/de_session_lan.h`, built on the
DNS-SD layer `include/dengine/de_mdns.h`. The joining side (codecs, browser, join) is the library
`de_session_client`, which iOS builds too; the host is in `de_backend` (DENG-1439). The unit
tests (`ctest -R session_lan`; `session_lan_client` is the part that also runs on the iOS
simulator) and the fuzz seeds (`ctest -R fuzz_session_lan_parse`) use an in-process fake and never send multicast. This
page is the check on a real network, which only the owner runs.

## What it proves

1. The host advertises `_dengine-lan._udp` through the OS DNS-SD service (dns_sd on Apple,
   `DnsServiceRegister` on Windows, avahi-daemon on Linux), and the other device sees it.
2. The joining device gets a join ticket and a connect token over the encrypted ticket connection
   (DENG-1097 token, DENG-1105 `de_session_udp_client_create_from_ticket`), joins and gets
   WELCOME for seat 1.
3. The advert holds only public keys: `v`, `g`, `gv`, `so`, `st`, `p`. It holds no ticket and no token.
4. Host authentication (DENG-1112): the joiner types the 6-digit code that the host shows. The
   code goes into a CPace key exchange, so only the real host can seal the ticket. A wrong code is
   refused and counted, and the host locks after 5 wrong codes.

## The tool: `de-lan-probe`

`tools/lan_probe`. It hosts a `count21` session (the sample game plug-in) or browses and joins one.

```
de-lan-probe host   [--name <instance name>] [--seats 2..8] [--seconds N] [--no-auth]
                                                                  (default 300 s)
de-lan-probe browse [--seconds N]                                 (default 10 s)
de-lan-probe join   (--code <6 digits> | --no-auth) [--address <ip:port>] [--player <name>]
                    [--seconds N]                                 (default 20 s)
```

`--no-auth` is the explicit opt-out from host authentication. Use it only in step 8.

Exit codes: 0 pass, 1 fail (nothing found, refused, timed out), 2 usage error, 3 no DNS-SD on this
platform (on Linux: Avahi is not installed or avahi-daemon is not running).

## Before you start

- Two devices on the same Wi-Fi or Ethernet segment. One Mac and one Windows 10 1809 or later PC
  is best (it tests both backends). Two Macs also work.
- Guest Wi-Fi and "client isolation" block multicast. Use a home or office network.
- Allow UDP in on the host: macOS asks the first time (choose Allow). On Windows, allow
  `de-lan-probe.exe` for Private networks when the firewall asks, and make sure the network
  profile is Private.
- Build the tool on each device from the repo root:

macOS:
```sh
cmake --preset dev
cmake --build --preset dev --target de-lan-probe
# binary: build/dev/tools/lan_probe/de-lan-probe
```

Windows (Developer PowerShell for VS, or copy the cross-built exe from a Mac):
```powershell
cmake --preset windows-clang-cl-dev
cmake --build --preset windows-clang-cl-dev --target de-lan-probe
# binary: build\windows-clang-cl-dev\tools\lan_probe\de-lan-probe.exe
```
Cross build on the Mac (needs xwin), then copy the exe to the PC:
```sh
cmake --preset windows-xwin-dev
cmake --build --preset windows-xwin-dev --target de-lan-probe
# binary: build/windows-xwin-dev/tools/lan_probe/de-lan-probe.exe
```

## Steps

Run each pass twice: once with the Mac as host and once with the Windows PC as host.

1. On the host device:
   ```sh
   de-lan-probe host --name "Owner test" --seconds 300
   ```
   Expect: `HOSTING name="Owner test" port=<port> game=count21 seats=2`, then
   `CODE=<6 digits>`. Write down the code. In a game, the host's screen shows this code.

2. On the other device:
   ```sh
   de-lan-probe browse --seconds 10
   ```
   Expect: `FOUND name="Owner test" address=<host IPv4>:<port> game=count21 seats=1/2
   found_after_ms=<ms>`. Exit code 0. PFL-R89.AC2 (DENG-944): `found_after_ms` is at most 3000
   (the time from the start of the browse to the first answer). Record it.

3. The code step. On the other device, type a wrong code first (change one digit of the code
   from step 1):
   ```sh
   de-lan-probe join --code <wrong code> --player Ana --seconds 20
   ```
   Expect: `no ticket from ... (state 2, refusal 6)` (REFUSED, BAD_CODE) and exit code 1. On the
   host, expect `wrong_codes=1`.

4. On the other device, type the code from step 1:
   ```sh
   de-lan-probe join --code <code from step 1> --player Ana --seconds 20
   ```
   Expect: `FOUND ...`, `TICKET from <address> authenticated=1`,
   `JOINED seat=1 authenticated=1`. Exit code 0. On the host, expect `tickets=1 connected=1`.

5. Run step 4 again on the same session. The one remote seat is taken, so expect
   `no ticket from ... (state 2, refusal 1)` (REFUSED, FULL) and exit code 1.

6. Stop the host (Ctrl+C). Run step 2 again. Expect no `FOUND` line for "Owner test" after a few
   seconds, or `hosts=0`, and exit code 1.

7. Optional, the advert holds no secret and no code. While the host runs, on a Mac:
   ```sh
   dns-sd -B _dengine-lan._udp local.
   dns-sd -L "Owner test" _dengine-lan._udp local.
   ```
   Expect the TXT keys `v=1 g=count21 gv=1 so=1 st=2 p=...` and nothing else (not the code). Stop each with
   Ctrl+C. On Windows: `Resolve-DnsName -Name _dengine-lan._udp.local -Type PTR` does not work
   for mDNS, so use the Mac for this step.

8. Optional, join by address (no discovery), and the opt-out. Start a new host first (step 1),
   because step 4 took the only seat. Use the address and code from step 1:
   ```sh
   de-lan-probe join --no-auth --address <host IPv4>:<port> --player Bo
   ```
   Expect `refusal 5` (REFUSED, AUTH_REQUIRED): a default host refuses a join without the code.
   Then:
   ```sh
   de-lan-probe join --code <code> --address <host IPv4>:<port> --player Bo
   ```
   Expect `JOINED seat=1 authenticated=1`.

9. Optional, the attempt limit. Start a new host (step 1). Run step 3 five times with wrong
   codes, then step 4 with the right code. Expect `refusal 7` (REFUSED, LOCKED) for the right
   code: the host needs a new code (a restart of the probe, or `de_session_lan_host_new_code()` in
   a game).

10. Optional, an IPv6-only LAN (DENG-1111). Use a network or a test router with no IPv4 (or turn
    off IPv4 on both devices: macOS System Settings, Network, Details, TCP/IP, "Configure IPv4: Off";
    Windows adapter properties, untick "Internet Protocol Version 4"). Run steps 1, 2 and 4 again.
    Expect `FOUND ... address=[<IPv6>]:<port>` instead of an IPv4 address. A global or ULA address
    (`[2001:db8::5]:<port>`) is used if the host has one. Otherwise expect a link-local address with
    the interface number: `[fe80::1%4]:<port>`. Step 4 must still print `JOINED seat=1
    authenticated=1`. On a dual-stack LAN the address stays IPv4 (step 2 above). Record the
    address that `FOUND` printed.

## Linux (Avahi, DENG-1110)

The Linux backend (`src/platform/mdns_avahi.c`) loads `libavahi-client.so.3` and
`libavahi-common.so.3` at run time and talks to avahi-daemon. The build needs no Avahi package.
Without the libraries, or with the daemon stopped, `de-lan-probe` exits with code 3. The unit test
`ctest -R mdns_avahi` covers that path and the address translation, without a daemon.

Setup on the Linux machine (Debian or Ubuntu names; Fedora: `avahi`, `nss-mdns`):
```sh
sudo apt install avahi-daemon libavahi-client3
systemctl is-active avahi-daemon          # expect: active
cmake --preset linux-clang-dev
cmake --build --preset linux-clang-dev --target de-lan-probe
# binary: build/linux-clang-dev/tools/lan_probe/de-lan-probe
```
Allow UDP in on the host for the game port and for 5353 (mDNS). With ufw:
`sudo ufw allow 5353/udp` and allow the port that `de-lan-probe host` prints.

Then:

1. Run steps 1 to 6 above with the Linux machine as host and a Mac or Windows PC as joiner, and
   again the other way round.
2. While `de-lan-probe host` runs on Linux, `avahi-browse -rt _dengine-lan._udp` (package
   `avahi-utils`) lists the instance with the TXT keys of step 3 and both an IPv4 and an IPv6
   address.
3. Name collision: start `de-lan-probe host --name test` on two Linux machines (or on Linux and a
   Mac). The second one is renamed (`test #2`) and both show up in `browse`.
4. Daemon stop: `sudo systemctl stop avahi-daemon avahi-daemon.socket`, then
   `de-lan-probe browse`. Expect exit code 3 and the message "avahi-daemon is not reachable".
   Start it again with `sudo systemctl start avahi-daemon`.
5. Optional: step 10 (IPv6-only) on Linux. A link-local address carries the interface index from
   Avahi: `[fe80::...%2]:<port>`.

## Same-machine timing check (DENG-944)

`ctest -R session_lan_live` advertises and browses through the real DNS-SD service of one machine
(two backends stand for two devices) and prints the time to discovery. It sends multicast, so it
skips unless `DE_LAN_LIVE=1`, and it has the labels `lan_live` and `network` (not `unit`):

```sh
DE_LAN_LIVE=1 ctest --preset dev -L lan_live -V | grep LAN_DISCOVERY
```

Expect two lines, each at most 3000 ms (the test fails above that):
`LAN_DISCOVERY advertise_then_browse found_after_ms=<ms> ...` and
`LAN_DISCOVERY browse_then_advertise ms=<ms> ...`. The host binds 127.0.0.1, so the firewall does
not ask. This check does not replace step 2 on two devices.

## Recording the result

Comment on DENG-1088 with, for each direction (Mac host and Windows host): the OS versions, pass
or fail for steps 2 to 6, and the output of any failing step. Record the Linux run on DENG-1110:
the distribution, the Avahi version (`avahi-daemon --version`), and pass or fail for each Linux
step.

## iOS

An iOS app that uses LAN discovery passes `LAN_DISCOVERY` to `de_ios_bundle()` (or through
`de_add_game(IOS_BUNDLE LAN_DISCOVERY ...)`). This writes `NSLocalNetworkUsageDescription` and
`NSBonjourServices` (`_dengine-lan._udp`) into the Info.plist. Without both keys, iOS 14 and later
blocks the browse and the advert and shows no prompt. `LOCAL_NETWORK_USAGE "<text>"` sets the
prompt text and `BONJOUR_SERVICES <type>...` sets the types. `ctest -R ios_plist_window_keys` checks
the keys. A device run is not part of this page.

An app with its own Info.plist adds the same keys by hand (PFL-R57.AC3). The purpose string is the
text iOS shows in the permission prompt; write it for the game:

```xml
<key>NSLocalNetworkUsageDescription</key>
<string>Playfoil finds and hosts card tables on your local network.</string>
<key>NSBonjourServices</key>
<array>
    <string>_dengine-lan._udp</string>
</array>
```

List every service type the app browses or advertises (`service_type` in the LAN host and browser
descs; the default is `DE_SESSION_LAN_SERVICE_TYPE`). iOS asks once, at the first browse or
advert. When the player says no, the browse finds nothing, so a game shows
"no tables found" with a hint to allow local network access in Settings, and still offers joining
by address.

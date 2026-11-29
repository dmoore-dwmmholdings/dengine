# iOS signing, simulator runs and device installs

DENG-890, under the iOS epic DENG-884. Building for iOS is in
[`building.md`](../building.md), "iOS and iPadOS". Uploading to TestFlight is in
[`testflight.md`](testflight.md).

## Summary

| Task | Command |
|---|---|
| Run an app on a simulator, with its console | `tools/ios/sim_run.sh -- --frames 600` |
| Build for a device, signed for development | `cmake --preset ios-device-signed-debug && cmake --build --preset ios-device-signed-debug` |
| List the iPhones and iPads this Mac knows | `tools/ios/device_install.sh --list` |
| Install and launch on a device | `tools/ios/device_install.sh --launch --args "--frames 600"` |
| Install, launch and take a screenshot | `tools/ios/device_install.sh --launch --screenshot build/device.png --wait 5` |
| Archive and export an `.ipa` for TestFlight | `tools/ios/archive.sh --app <Release .app> --team <Team ID>` |

## Settings

| Cache variable | Default | Signed presets | Meaning |
|---|---|---|---|
| `DE_IOS_DEVELOPMENT_TEAM` | empty (device bundles unsigned) | `P5GS55MLHL` | the Apple Developer Team ID for automatic signing |
| `DE_IOS_BUNDLE_ID_PREFIX` | `com.dengine` | `com.dwmmholdings` | the `CFBundleIdentifier` prefix: `<prefix>.<target>`, `_` changed to `-` |
| `DE_IOS_CODESIGN_IDENTITY` | empty | empty | a codesign identity that replaces the profile's certificate; with no team, an identity to sign with and no profile (the old hook) |

The Team ID is not a secret: it is in every signed app. It is still a setting, not a constant.
The presets `ios-device-signed-debug` and `ios-device-signed-release` set the DWMM Holdings team
(`P5GS55MLHL`) and the `com.dwmmholdings` prefix. The owner gave no prefix, so the Games hub
chose `com.dwmmholdings.*` (DENG-890). For another team, override both:

```sh
cmake --preset ios-device-signed-debug -DDE_IOS_DEVELOPMENT_TEAM=ABCDE12345 \
      -DDE_IOS_BUNDLE_ID_PREFIX=com.example
```

or put a preset that inherits `ios-device-signed` in your own `CMakeUserPresets.json` (not
committed). Simulator bundles never use the team: they are always signed ad hoc.

## How device signing works

The engine builds with Ninja (`building.md`, "Generator"). Ninja cannot do Xcode's automatic
signing, so with `DE_IOS_DEVELOPMENT_TEAM` set, each device bundle is signed after the link by
`tools/ios/sign_bundle.sh`:

1. `tools/ios/provision.sh` generates the one-file Xcode project in `tools/ios/provision`, with
   `CODE_SIGN_STYLE Automatic`, `DEVELOPMENT_TEAM <team>` and the app's bundle ID, and builds it
   with `xcodebuild -allowProvisioningUpdates -allowProvisioningDeviceRegistration`. Xcode uses
   the Apple ID signed in under Xcode > Settings > Accounts. It creates the Apple Development
   certificate and the team provisioning profile when they are missing, and registers the
   connected devices.
2. From the signed stub app, the script copies the profile (`embedded.mobileprovision`), the
   entitlements Xcode signed with (`application-identifier`, the team identifier,
   `get-task-allow`) and the SHA-1 of the signing certificate to
   `<build>/ios-provision/<bundle id>/`. The results are reused while the profile is valid for
   more than one more day; `provision.sh --force` asks Xcode again. The script keeps xcodebuild's DerivedData in its own
   temporary directory (`<build>/ios-provision/<bundle id>/xcode/derived`) and removes it on exit, so
   nothing is left in `~/Library/Developer/Xcode/DerivedData`.
3. `sign_bundle.sh` adds the game's entitlements (`de_ios_bundle(ENTITLEMENTS)`, the target
   property `DE_IOS_ENTITLEMENTS`) to the profile's, copies the profile into the bundle, signs
   nested code and then the bundle, and runs `codesign --verify --strict`.

The targets also get `XCODE_ATTRIBUTE_CODE_SIGN_STYLE Automatic` and
`XCODE_ATTRIBUTE_DEVELOPMENT_TEAM`, so a project generated with `-G Xcode` signs the same way.

Nothing secret goes into the repository or the build tree: the private key stays in the login
keychain, where Xcode put it. The profile and entitlements in the build tree are build outputs;
never commit them. Never commit a certificate, a `.p12`, a profile or an App Store Connect key.

If signing fails, the build stops with the `xcodebuild` errors and the path of the full log
(`<build>/ios-provision/<bundle id>/xcodebuild.log`). The usual causes are in "Owner tasks".

## Simulator runs

`tools/ios/sim_run.sh` creates a simulator (`dengine-run-<pid>`, device type `--device`,
default "iPhone 17 Pro"), boots it headless (`--open` shows it in the Simulator app), installs
the app, and runs it with `simctl launch --console-pty`: the app's output is in the terminal,
and the script returns when the app exits, at `--limit` (default 600 s), or on Ctrl-C. Then it
deletes the simulator, unless `--keep`; `--udid` reuses one. Arguments after `--` go to the app.
For a checked run with screenshots, use `tools/ios/sim_smoke.sh`. The simulator's GPU is below
the Base tier, so the engine draws clear-only frames there; the real render needs a device.

## Device installs

`tools/ios/device_install.sh` reads the devices with `xcrun devicectl list devices`, picks the
first connected iPhone or iPad (or `--device <udid|name>`), and installs with
`xcrun devicectl device install app`. With `--launch` it starts the app
(`devicectl device process launch --terminate-existing`, `--console` to attach to its output),
and with `--screenshot` it saves the device's screen after `--wait` seconds
(`devicectl device capture screenshot`). Every `devicectl` call has a hard time limit
(`--limit`, default 180 s). Over Wi-Fi, a screenshot is more reliable without `--console`. A
locked device refuses the launch (`Locked`): unlock it and run the script again.

When no device can take the install, the script prints `device_install: FAIL: no iPhone or iPad
is connected.`, the devices the Mac knows with the reason for each (not paired, not reachable,
Developer Mode off), and exits 3. A bundle that is not signed for a device is refused with exit
status 2 before any device call.

The acceptance of DENG-890 is hello_triangle on an A14 or later device: the textured quad scene,
which the simulator cannot draw.

```sh
cmake --preset dev && cmake --build --preset dev          # host tools: cooks the packs
cmake --preset ios-device-signed-debug && cmake --build --preset ios-device-signed-debug
tools/ios/device_install.sh --launch --args "--frames 1200" --screenshot build/device-quad.png
```

## Owner tasks

These need the account owner and cannot be done by an agent. None of them puts a secret in the
repository.

1. **Apple Developer membership and Team ID.** developer.apple.com/account > Membership
   details. Done for DWMM Holdings: `P5GS55MLHL` (DENG-890 decision).
2. **Xcode account.** Xcode > Settings > Accounts: the Apple ID of that team is signed in on
   the Mac that builds, so automatic signing can create certificates and profiles. Done on the
   owner's Mac: the first signed build found the account, the certificate and the team profile.
3. **Developer Mode on each device.** Connect the iPhone or iPad by cable once, tap Trust, then
   Settings > Privacy & Security > Developer Mode > On, and restart the device. Each device is
   registered with the team the first time a signed build runs while it is connected
   (`-allowProvisioningDeviceRegistration`). A device must be unlocked for an install or a
   launch.
4. **Bundle ID prefix.** `com.dwmmholdings.*` is the hub's choice. To change it, set
   `DE_IOS_BUNDLE_ID_PREFIX` in the signed presets.

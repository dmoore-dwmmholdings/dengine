# TestFlight upload runbook

DENG-890. How to get a DEngine iOS or iPadOS game from a Release build to TestFlight. Signing
and device installs are in [`signing.md`](signing.md). Do the "Owner tasks" once per app
before the first upload.

## Owner tasks

Only the account owner (or an App Store Connect Admin) can do these. Never put a key, password,
certificate or `.p12` in the repository, in Andare or in a chat.

1. **App Store Connect app record.** appstoreconnect.apple.com > Apps > + > New App: platform
   iOS, the name, primary language, the bundle ID (`com.dwmmholdings.<game>`, for example
   `com.dwmmholdings.hello-triangle`; register it under Certificates, Identifiers & Profiles >
   Identifiers first if the list does not show it), and a SKU. An upload for a bundle ID with no
   app record is refused.
2. **An App Store Connect API key, stored outside the repository** (for `altool`; the
   Transporter app needs none). App Store Connect > Users and Access > Integrations > App Store
   Connect API > Team Keys > +, role App Manager. Download `AuthKey_<KEY_ID>.p8` once and move it
   to `~/.appstoreconnect/private_keys/` (`chmod 600`). Note the Key ID and the Issuer ID. They
   identify the key and are not secret, but keep them out of the repository too; pass them on the
   command line or from your own shell profile.
3. **Developer Mode on test devices** (for development installs; TestFlight builds do not need
   it). Settings > Privacy & Security > Developer Mode, then restart.
4. **Testers.** App Store Connect > the app > TestFlight: add internal testers (team members),
   or an external group (the first external build goes through Beta App Review).
5. **Export compliance and the privacy questions** for the app record, the first time. DEngine
   uses no encryption beyond the operating system's, so `ITSAppUsesNonExemptEncryption` can be
   `false` in the game's `Info.plist` template; the owner confirms this.

## Steps

The examples use hello_triangle. A game passes its own target and bundle.

### 1. Set the version and build number

Each upload needs a new `CFBundleVersion` for the same `CFBundleShortVersionString`. Set them
per game with `de_ios_bundle(VERSION ... BUILD_NUMBER ...)`, or for the whole build:

```sh
cmake --preset ios-device-signed-release -DDE_IOS_VERSION=1.0.0 -DDE_IOS_BUILD_NUMBER=42
```

### 2. Build a signed Release bundle

```sh
cmake --preset dev && cmake --build --preset dev     # host tools: cook the packs
cmake --build --preset ios-device-signed-release
```

The bundle is `build/ios-device-signed-release/examples/hello_triangle/hello_triangle.app`,
signed for development (signing.md). The export in step 3 re-signs it for distribution.

### 3. Archive and export the .ipa

```sh
tools/ios/archive.sh --team P5GS55MLHL \
    --app build/ios-device-signed-release/examples/hello_triangle/hello_triangle.app
```

The script lays out `build/ios-archive/hello_triangle.xcarchive` (the engine builds with Ninja,
so there is no `xcodebuild archive`), writes `build/ios-archive/ExportOptions.plist` from the
template `tools/ios/ExportOptions.plist.in` (method `app-store-connect`, the team, automatic
signing, destination `export`), and runs:

```sh
xcodebuild -exportArchive -archivePath build/ios-archive/hello_triangle.xcarchive \
    -exportOptionsPlist build/ios-archive/ExportOptions.plist \
    -exportPath build/ios-archive/export -allowProvisioningUpdates
```

Xcode creates the Apple Distribution certificate and the App Store profile when they are
missing; this needs the Admin or Account Holder role, or an existing distribution certificate.
The result is `build/ios-archive/export/hello_triangle.ipa`. `--method debugging` makes a
development `.ipa` instead (for registered devices). `--no-export` stops after the archive:
open it in Xcode (`open build/ios-archive/hello_triangle.xcarchive`) and use Organizer >
Distribute App > App Store Connect.

### 4. Validate and upload

With the API key from "Owner tasks" (the `.p8` in `~/.appstoreconnect/private_keys/`):

```sh
xcrun altool --validate-app -f build/ios-archive/export/hello_triangle.ipa -t ios \
    --apiKey <KEY_ID> --apiIssuer <ISSUER_ID>
xcrun altool --upload-app -f build/ios-archive/export/hello_triangle.ipa -t ios \
    --apiKey <KEY_ID> --apiIssuer <ISSUER_ID>
```

Or open the Transporter app (Mac App Store), sign in with the Apple ID, drag the `.ipa` in, and
click Deliver.

### 5. After the upload

App Store Connect processes the build (usually 5 to 30 minutes) and emails the account. Then,
under the app's TestFlight tab, answer the export compliance question if asked, and add the
build to a tester group. Testers install it with the TestFlight app.

## Rollback

A TestFlight build cannot be deleted, but it can be stopped: the app > TestFlight > the build >
Expire Build. Testers keep the previous build, or get the next one you upload with a higher build
number. Nothing in the repository changes in an upload, so there is nothing to revert there.

## Troubleshooting

| Error | Cause and fix |
|---|---|
| `No Accounts` or `No account for team` | Xcode > Settings > Accounts: sign in the team's Apple ID (Owner task). |
| `No signing certificate "iOS Distribution" found` | The Apple ID cannot create distribution certificates: an Admin or the Account Holder exports once, or creates the certificate. |
| `No suitable application records were found` | No app record for the bundle ID (Owner task 1). |
| `The bundle version must be higher than the previously uploaded version` | Raise `DE_IOS_BUILD_NUMBER` (step 1). |
| `Invalid Bundle. The bundle ... does not support the minimum OS Version` | The archive's app must be the device build (`iphoneos`), not a simulator build. |
| `Missing required icon file` | The game's asset catalog has no full app icon set (building.md, "iOS packaging"). |

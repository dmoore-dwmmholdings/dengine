#!/usr/bin/env bash
# archive.sh: wrap a signed iOS device .app in an .xcarchive and export an .ipa for TestFlight
# (DENG-890). The upload is a separate step: docs/ios/testflight.md.
#
#   tools/ios/archive.sh --app <path.app> --team <Team ID> [--out <dir>]
#                        [--method app-store-connect|release-testing|debugging]
#                        [--no-export] [--limit <seconds>]
#
#   --app        the device bundle, built with the ios-device-signed-release preset (it must be
#                signed: Xcode re-signs it for the export method)
#   --team       the Apple Developer Team ID (the preset's DE_IOS_DEVELOPMENT_TEAM)
#   --out        where <name>.xcarchive, ExportOptions.plist and export/<name>.ipa go
#                (default: build/ios-archive)
#   --method     the export method (default app-store-connect, for TestFlight and the App Store;
#                debugging makes a development .ipa for registered devices)
#   --no-export  only write the .xcarchive (open it in Xcode's Organizer to distribute from there)
#   --limit      hard time limit of the export (default 600 s)
#
# The engine builds with Ninja, so there is no `xcodebuild archive`: the script lays out the
# archive itself (Products/Applications/<name>.app, dSYMs/, Info.plist with
# ApplicationProperties), the layout Xcode's Organizer and `xcodebuild -exportArchive` read. The
# export uses tools/ios/ExportOptions.plist.in with automatic signing and
# `-allowProvisioningUpdates`: Xcode creates the distribution certificate and profile when they
# are missing, with the Apple ID signed in under Xcode > Settings > Accounts. No key or password
# is read or written. Exit status: 0 done, 1 the export failed, 2 usage error.
set -euo pipefail

here="$(cd "$(dirname "$0")/../.." && pwd)"
app=""
team=""
out="$here/build/ios-archive"
method="app-store-connect"
export_ipa=1
limit=600
while [[ $# -gt 0 ]]; do
    case "$1" in
    --app) app="$2"; shift 2 ;;
    --team) team="$2"; shift 2 ;;
    --out) out="$2"; shift 2 ;;
    --method) method="$2"; shift 2 ;;
    --no-export) export_ipa=0; shift ;;
    --limit) limit="$2"; shift 2 ;;
    -h|--help) sed -n '2,27p' "$0"; exit 0 ;;
    *) echo "archive: unknown argument '$1'" >&2; exit 2 ;;
    esac
done
app="${app%/}"
if [[ -z "$app" || -z "$team" ]]; then
    echo "archive: --app and --team are required" >&2
    exit 2
fi
case "$method" in
app-store-connect|release-testing|debugging|enterprise) ;;
*) echo "archive: unknown --method '$method'" >&2; exit 2 ;;
esac
if [[ ! -f "$app/Info.plist" ]] || ! codesign --verify --strict "$app" 2>/dev/null; then
    echo "archive: $app is not a signed device bundle (build it with ios-device-signed-release)" >&2
    exit 2
fi
if [[ "$(plutil -extract CFBundleSupportedPlatforms.0 raw -o - "$app/Info.plist" 2>/dev/null)" != "iPhoneOS" ]]; then
    echo "archive: $app is not a device build" >&2
    exit 2
fi

name="$(basename "$app" .app)"
plist_get() { plutil -extract "$1" raw -o - "$app/Info.plist"; }
bundle_id="$(plist_get CFBundleIdentifier)"
version="$(plist_get CFBundleShortVersionString)"
build="$(plist_get CFBundleVersion)"
identity="$(codesign -dvv "$app" 2>&1 | sed -n 's/^Authority=//p' | head -1)"

archive="$out/$name.xcarchive"
rm -rf "$archive"
mkdir -p "$archive/Products/Applications" "$archive/dSYMs"
ditto "$app" "$archive/Products/Applications/$name.app"
dsym="$(dirname "$app")/$name.app.dSYM"
[[ -d "$dsym" ]] || dsym="$(dirname "$app")/$name.dSYM"
if [[ -d "$dsym" ]]; then
    ditto "$dsym" "$archive/dSYMs/$(basename "$dsym")"
else
    # Symbols for crash reports in App Store Connect; a Release build still has them in the binary.
    dsymutil "$app/$name" -o "$archive/dSYMs/$name.app.dSYM" 2>/dev/null || true
fi
info="$archive/Info.plist"
plutil -create xml1 "$info"
plutil -insert ArchiveVersion -integer 2 "$info"
plutil -insert CreationDate -date "$(date -u +%Y-%m-%dT%H:%M:%SZ)" "$info"
plutil -insert Name -string "$name" "$info"
plutil -insert SchemeName -string "$name" "$info"
plutil -insert ApplicationProperties -dictionary "$info"
plutil -insert ApplicationProperties.ApplicationPath -string "Applications/$name.app" "$info"
plutil -insert ApplicationProperties.CFBundleIdentifier -string "$bundle_id" "$info"
plutil -insert ApplicationProperties.CFBundleShortVersionString -string "$version" "$info"
plutil -insert ApplicationProperties.CFBundleVersion -string "$build" "$info"
plutil -insert ApplicationProperties.SigningIdentity -string "$identity" "$info"
plutil -insert ApplicationProperties.Team -string "$team" "$info"
plutil -insert ApplicationProperties.Architectures -array "$info"
plutil -insert ApplicationProperties.Architectures.0 -string arm64 "$info"
echo "archive: $archive ($bundle_id $version ($build))"
[[ $export_ipa -eq 1 ]] || exit 0

opts="$out/ExportOptions.plist"
sed -e "s/@DE_TEAM@/$team/g" -e "s/@DE_METHOD@/$method/g" \
    "$here/tools/ios/ExportOptions.plist.in" > "$opts"
plutil -lint -s "$opts"
log="$out/export.log"
rm -rf "$out/export"
echo "archive: exporting ($method, team $team, automatic signing)"
if ! "$here/tools/ios/run_limited.sh" "$limit" xcodebuild -exportArchive -archivePath "$archive" \
        -exportOptionsPlist "$opts" -exportPath "$out/export" -allowProvisioningUpdates \
        > "$log" 2>&1; then
    echo "archive: FAIL: the export failed. Errors (full log: $log):" >&2
    grep -E 'error:|Error Domain|No profiles|No signing certificate|No Accounts|not allowed' "$log" \
        | sort -u | head -10 >&2 || tail -10 "$log" >&2
    exit 1
fi
ipa="$(find "$out/export" -name '*.ipa' | head -1)"
if [[ -z "$ipa" ]]; then
    # Xcode skips the packaging (IDEDistributionSkipPackagingStep in the Packaging.log) when the
    # app's Info.plist has no DT* keys: rebuild the bundle with this engine's DeIos.cmake.
    echo "archive: FAIL: the export wrote no .ipa (full log: $log; see the Packaging.log it names)" >&2
    exit 1
fi
echo "archive: $ipa"

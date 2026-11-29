#!/usr/bin/env bash
# sign_bundle.sh: sign an iOS device .app for development with the team's automatic signing
# (DENG-890). cmake/DeIos.cmake runs it after the link when DE_IOS_DEVELOPMENT_TEAM is set.
#
#   tools/ios/sign_bundle.sh --app <path.app> --team <Team ID> [--bundle-id <id>]
#                            [--entitlements <plist>] [--identity <codesign identity>]
#                            [--provision-dir <dir>]
#
#   --app            the device bundle to sign
#   --team           the Apple Developer Team ID
#   --bundle-id      CFBundleIdentifier (default: read from the bundle's Info.plist)
#   --entitlements   the game's entitlements (de_ios_bundle(ENTITLEMENTS), default: none). Its
#                    keys are added to the ones the profile gives (application-identifier, team
#                    identifier, get-task-allow); a key both have keeps the profile's value.
#   --identity       sign with this identity instead of the profile's certificate
#                    (DE_IOS_CODESIGN_IDENTITY)
#   --provision-dir  where tools/ios/provision.sh keeps its results
#                    (default: <app's directory>/ios-provision/<bundle id>)
#
# Steps: tools/ios/provision.sh (cached), embedded.mobileprovision into the bundle, nested code
# (Frameworks, PlugIns, dylibs) signed first, then the bundle, then `codesign --verify --strict`.
# Exit status: 0 signed, 1 failed, 2 usage error.
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
app=""
team=""
bundle_id=""
entitlements=""
identity=""
pdir=""
while [[ $# -gt 0 ]]; do
    case "$1" in
    --app) app="$2"; shift 2 ;;
    --team) team="$2"; shift 2 ;;
    --bundle-id) bundle_id="$2"; shift 2 ;;
    --entitlements) entitlements="$2"; shift 2 ;;
    --identity) identity="$2"; shift 2 ;;
    --provision-dir) pdir="$2"; shift 2 ;;
    -h|--help) sed -n '2,24p' "$0"; exit 0 ;;
    *) echo "sign_bundle: unknown argument '$1'" >&2; exit 2 ;;
    esac
done
if [[ -z "$app" || -z "$team" ]]; then
    echo "sign_bundle: --app and --team are required" >&2
    exit 2
fi
app="${app%/}"
if [[ ! -f "$app/Info.plist" ]]; then
    echo "sign_bundle: $app is not an app bundle (no Info.plist)" >&2
    exit 2
fi
if [[ -z "$bundle_id" ]]; then
    bundle_id="$(plutil -extract CFBundleIdentifier raw -o - "$app/Info.plist")"
fi
if [[ -z "$pdir" ]]; then
    pdir="$(dirname "$app")/ios-provision/$bundle_id"
fi

"$here/provision.sh" --team "$team" --bundle-id "$bundle_id" --out "$pdir"

ent="$pdir/signing.entitlements"
cp "$pdir/entitlements.plist" "$ent"
if [[ -n "$entitlements" ]]; then
    plutil -lint -s "$entitlements"
    /usr/libexec/PlistBuddy -c "Merge $entitlements" "$ent" >/dev/null 2>&1 || true
fi
if [[ -z "$identity" ]]; then
    identity="$(cat "$pdir/identity")"
fi

cp "$pdir/embedded.mobileprovision" "$app/embedded.mobileprovision"
# Nested code first: a bundle signature covers the signatures inside it.
while IFS= read -r -d '' nested; do
    codesign --force --sign "$identity" --timestamp=none "$nested"
done < <(find "$app" -mindepth 1 \( -name '*.framework' -o -name '*.dylib' -o -name '*.appex' \) \
             -prune -print0 2>/dev/null)
codesign --force --sign "$identity" --entitlements "$ent" --generate-entitlement-der \
    --timestamp=none "$app"
codesign --verify --strict "$app"
echo "sign_bundle: signed $(basename "$app") ($bundle_id, team $team)"

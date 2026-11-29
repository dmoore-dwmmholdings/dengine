#!/usr/bin/env bash
# provision.sh: get a development provisioning profile, the entitlements and the signing identity
# for one bundle ID from Xcode's automatic signing (DENG-890).
#
#   tools/ios/provision.sh --team <Team ID> --bundle-id <id> --out <dir> [--limit <seconds>]
#                          [--force]
#
#   --team       the Apple Developer Team ID (the build passes DE_IOS_DEVELOPMENT_TEAM)
#   --bundle-id  the app's CFBundleIdentifier
#   --out        where the results go (the build uses <build>/ios-provision/<bundle id>)
#   --limit      the hard time limit of the xcodebuild run (default 300 s)
#   --force      ask Xcode again even when the cached results are still good
#
# The engine builds with Ninja, which cannot do Xcode's automatic signing itself. So this script
# generates the one-file Xcode project in tools/ios/provision (CODE_SIGN_STYLE Automatic,
# DEVELOPMENT_TEAM <team>, PRODUCT_BUNDLE_IDENTIFIER <id>) and builds it with
# `xcodebuild -allowProvisioningUpdates -allowProvisioningDeviceRegistration`. Xcode uses the
# Apple ID signed in under Xcode > Settings > Accounts: it creates the "Apple Development"
# certificate and the team provisioning profile when they are missing, and registers connected
# devices. The script then copies out of the signed stub app:
#
#   <out>/embedded.mobileprovision  the profile (Xcode also keeps it in its own store)
#   <out>/entitlements.plist        the entitlements Xcode signed with (application-identifier,
#                                   team identifier, get-task-allow)
#   <out>/identity                  the SHA-1 of the signing certificate (for codesign --sign)
#
# These are build outputs, not secrets: the private key stays in the login keychain, where Xcode
# put it. Never commit them. The results are reused while the profile is valid for at least one
# more day and the team and bundle ID are the same. Exit status: 0 done, 1 signing failed (the
# xcodebuild errors are printed, with the full log in <out>/xcodebuild.log), 2 usage error.
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
team=""
bundle_id=""
out=""
limit=300
force=0
while [[ $# -gt 0 ]]; do
    case "$1" in
    --team) team="$2"; shift 2 ;;
    --bundle-id) bundle_id="$2"; shift 2 ;;
    --out) out="$2"; shift 2 ;;
    --limit) limit="$2"; shift 2 ;;
    --force) force=1; shift ;;
    -h|--help) sed -n '2,30p' "$0"; exit 0 ;;
    *) echo "provision: unknown argument '$1'" >&2; exit 2 ;;
    esac
done
if [[ -z "$team" || -z "$bundle_id" || -z "$out" ]]; then
    echo "provision: --team, --bundle-id and --out are required" >&2
    exit 2
fi
if [[ ! "$team" =~ ^[A-Z0-9]{10}$ ]]; then
    echo "provision: '$team' is not a Team ID (10 letters and digits, developer.apple.com > Membership)" >&2
    exit 2
fi
mkdir -p "$out"
profile="$out/embedded.mobileprovision"
stamp="$out/stamp"
want_stamp="$team $bundle_id"

# The cached results are good while the profile has more than a day left.
if [[ $force -eq 0 && -f "$profile" && -f "$out/entitlements.plist" && -f "$out/identity" \
      && -f "$stamp" && "$(cat "$stamp")" == "$want_stamp" ]]; then
    exp="$(security cms -D -i "$profile" 2>/dev/null | plutil -extract ExpirationDate raw -o - - 2>/dev/null || true)"
    if [[ -n "$exp" ]]; then
        exp_s="$(date -j -u -f '%Y-%m-%dT%H:%M:%SZ' "$exp" +%s 2>/dev/null || echo 0)"
        if [[ $exp_s -gt $(( $(date +%s) + 86400 )) ]]; then
            exit 0
        fi
    fi
fi

work="$out/xcode"
rm -rf "$work"
# DENG-890 follow-up: xcodebuild keeps its DerivedData (module cache, index, build logs) in
# ~/Library/Developer/Xcode/DerivedData by default and leaves a stub there on every run. Keep it
# in the script's own directory, and remove that directory on every exit, also on failure (the
# log and the results are outside it).
derived="$work/derived"
trap 'rm -rf "$work"' EXIT
log="$out/xcodebuild.log"
if ! cmake -G Xcode -S "$here/provision" -B "$work" -DCMAKE_SYSTEM_NAME=iOS \
        -DCMAKE_OSX_DEPLOYMENT_TARGET=17.0 -DCMAKE_OSX_ARCHITECTURES=arm64 \
        -DDE_TEAM="$team" -DDE_BUNDLE_ID="$bundle_id" > "$out/cmake.log" 2>&1; then
    echo "provision: generating the Xcode stub project failed, see $out/cmake.log" >&2
    tail -5 "$out/cmake.log" >&2
    exit 1
fi
echo "provision: asking Xcode to sign $bundle_id for team $team (automatic signing)"
set +e
"$here/run_limited.sh" "$limit" xcodebuild -project "$work/de_provision.xcodeproj" \
    -target de_provision_stub -configuration Debug -sdk iphoneos \
    -allowProvisioningUpdates -allowProvisioningDeviceRegistration \
    -derivedDataPath "$derived" \
    OBJROOT="$work/obj" build > "$log" 2>&1
rc=$?
set -e
app="$(find "$work" -maxdepth 3 -type d -name de_provision_stub.app -path '*iphoneos*' | head -1)"
if [[ $rc -ne 0 || -z "$app" || ! -f "$app/embedded.mobileprovision" ]]; then
    echo "provision: Xcode could not sign $bundle_id for team $team (xcodebuild exit $rc)." >&2
    grep -E 'error:|No Account|No profiles|No signing certificate|requires a development team|Developer Mode' "$log" \
        | sort -u | head -10 >&2 || true
    echo "provision: full log: $log. Owner steps: docs/ios/signing.md, \"Owner tasks\"." >&2
    exit 1
fi

cp "$app/embedded.mobileprovision" "$profile"
codesign -d --entitlements - --xml "$app" 2>/dev/null > "$out/entitlements.plist"
plutil -lint -s "$out/entitlements.plist"
certs="$work/certs"
mkdir -p "$certs"
(cd "$certs" && codesign -d --extract-certificates "$app" 2>/dev/null)
openssl x509 -inform DER -in "$certs/codesign0" -noout -fingerprint -sha1 \
    | sed 's/.*=//; s/://g' > "$out/identity"
subject="$(openssl x509 -inform DER -in "$certs/codesign0" -noout -subject -nameopt multiline \
    | sed -n 's/^ *commonName *= *//p')"
echo "$want_stamp" > "$stamp"
rm -rf "$work"
name="$(security cms -D -i "$profile" 2>/dev/null | plutil -extract Name raw -o - - 2>/dev/null || echo '?')"
echo "provision: $bundle_id: profile \"$name\", identity \"$subject\""

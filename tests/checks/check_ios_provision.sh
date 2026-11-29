#!/usr/bin/env bash
# check_ios_provision.sh <test dir>: the xcodebuild call of tools/ios/provision.sh (DENG-918).
#
# Xcode 27 refuses `-derivedDataPath` without `-scheme` (exit 64), which broke every signed device
# build with an empty provisioning cache. This check needs no Apple account, no device and no
# network: it runs provision.sh --dry-run (which generates the stub Xcode project and prints the
# xcodebuild arguments) and checks that
#   1. -scheme de_provision_stub is there whenever -derivedDataPath is, and -target is not;
#   2. the generated project has the shared scheme the arguments name;
#   3. SYMROOT is <work>/build, so no product goes outside the work directory;
#   4. the installed xcodebuild accepts the same arguments: they are run with -showBuildSettings
#      in place of the build action and without the provisioning flags, so nothing is built,
#      signed or sent to Apple. (With the old -target arguments Xcode 27 exits 64 here.) The
#      stub app's path (TARGET_BUILD_DIR/WRAPPER_NAME) must be where provision.sh's `find`
#      looks: under <work>, at most 3 levels down, in an iphoneos directory.
# macOS only: elsewhere it prints "ios_provision_args: SKIPPED". Exit 0 pass, 1 fail.
set -euo pipefail

if [[ "$(uname -s)" != "Darwin" ]] || ! command -v xcodebuild > /dev/null 2>&1; then
    echo "ios_provision_args: SKIPPED (needs macOS with Xcode)"
    exit 0
fi
root="$(cd "$(dirname "$0")/../.." && pwd)"
dir="${1:?usage: check_ios_provision.sh <test dir>}"
rm -rf "$dir"
mkdir -p "$dir"
out="$dir/out"
work="$out/xcode"
fail=0
bad() {
    echo "ios_provision_args: FAIL: $*" >&2
    fail=1
}

# A made-up Team ID: the dry run never uses it beyond the generated project.
if ! "$root/tools/ios/provision.sh" --team ABCDE12345 --bundle-id com.example.deprovisioncheck \
        --out "$out" --dry-run > "$dir/args.txt" 2> "$dir/dry-run.err"; then
    bad "provision.sh --dry-run failed:"
    tail -20 "$dir/dry-run.err" "$out/cmake.log" >&2 2>/dev/null || true
    exit 1
fi
args=()
while IFS= read -r line; do
    args+=("$line")
done < "$dir/args.txt"

has() { # has <argument>: exact match
    local a
    for a in "${args[@]}"; do
        [[ "$a" == "$1" ]] && return 0
    done
    return 1
}
value_after() { # value_after <flag>: the argument after it
    local i
    for ((i = 0; i + 1 < ${#args[@]}; ++i)); do
        if [[ "${args[i]}" == "$1" ]]; then
            printf '%s' "${args[i + 1]}"
            return 0
        fi
    done
    return 1
}

# 1. -derivedDataPath needs -scheme (or -testProductsPath / -xctestrun, which provision.sh never uses).
if has -derivedDataPath; then
    if ! has -scheme; then
        bad "-derivedDataPath without -scheme (xcodebuild exit 64 on Xcode 27)"
    fi
fi
has -target && bad "-target is passed; the stub is built by scheme"
scheme="$(value_after -scheme || true)"
[[ "$scheme" == "de_provision_stub" ]] || bad "-scheme is '$scheme', not de_provision_stub"
has build || bad "no build action"

# 2. The scheme exists in the generated project.
proj="$(value_after -project || true)"
[[ -f "$proj/xcshareddata/xcschemes/de_provision_stub.xcscheme" ]] \
    || bad "no shared scheme de_provision_stub in $proj (CMAKE_XCODE_GENERATE_SCHEME)"

# 3. SYMROOT keeps the stub app within `find "$work" -maxdepth 3`.
has "SYMROOT=$work/build" || bad "SYMROOT is not $work/build"

# 4. The installed xcodebuild accepts the arguments (no build, no signing, no network).
if [[ $fail -eq 0 ]]; then
    check=()
    for a in "${args[@]}"; do
        case "$a" in
        -allowProvisioningUpdates|-allowProvisioningDeviceRegistration|build) ;;
        *) check+=("$a") ;;
        esac
    done
    set +e
    "$root/tools/ios/run_limited.sh" 120 xcodebuild "${check[@]}" -showBuildSettings \
        > "$dir/settings.txt" 2>&1
    rc=$?
    set -e
    if [[ $rc -ne 0 ]]; then
        bad "xcodebuild $(xcodebuild -version | head -1) refused the arguments (exit $rc):"
        grep -E 'error:' "$dir/settings.txt" | head -5 >&2 || tail -5 "$dir/settings.txt" >&2
    else
        # Where the stub app goes: provision.sh finds it with
        # find "$work" -maxdepth 3 -name de_provision_stub.app -path '*iphoneos*'.
        tbd="$(sed -n 's/^ *TARGET_BUILD_DIR = //p' "$dir/settings.txt" | head -1)"
        wrapper="$(sed -n 's/^ *WRAPPER_NAME = //p' "$dir/settings.txt" | head -1)"
        app="$tbd/$wrapper"
        rel="${app#"$work"/}"
        slashes="${rel//[^\/]/}"
        if [[ "$wrapper" != "de_provision_stub.app" || "$rel" == "$app" \
              || ${#slashes} -gt 2 || "$rel" != *iphoneos* ]]; then
            bad "the stub app would be '$app', outside find -maxdepth 3 of $work"
        fi
    fi
fi
rm -rf "$work"
if [[ $fail -ne 0 ]]; then
    exit 1
fi
echo "ios_provision_args: ok ($(xcodebuild -version | head -1); ${#args[@]} arguments)"

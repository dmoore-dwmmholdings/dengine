#!/usr/bin/env python3
"""merge_plist.py: adds a game's Info.plist keys to its app's Info.plist (DENG-988).

de_ios_bundle() (cmake/DeIos.cmake) runs it on the configured template with the fragments and
URL schemes of de_ios_native(), before the asset catalog's keys and the DT* keys are merged in:

    merge_plist.py <Info.plist> [--fragment <plist>]... [--url-scheme <scheme>]...

Fragments are merged in order. Per top-level key (and recursively inside dictionaries):
  - a key the target does not have is added;
  - array + array: the fragment's items are appended, except those already present;
  - dict + dict: merged with these same rules;
  - anything else: the fragment's value replaces the target's.
--url-scheme adds the schemes to CFBundleURLTypes as one entry named after CFBundleIdentifier,
so the app opens for <scheme>://... URLs (de_native.h, on_open_url).

The file is rewritten as an XML plist only when its contents change, so the build does not
relink when nothing changed. Exit status 1 with a message on a bad input.
"""
import argparse
import plistlib
import re
import sys

SCHEME_RE = re.compile(r"^[A-Za-z][A-Za-z0-9+.-]*$")


def merge(dst, src):
    for key, val in src.items():
        if key not in dst:
            dst[key] = val
        elif isinstance(dst[key], list) and isinstance(val, list):
            for item in val:
                if item not in dst[key]:
                    dst[key].append(item)
        elif isinstance(dst[key], dict) and isinstance(val, dict):
            merge(dst[key], val)
        else:
            dst[key] = val


def main(argv):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("plist")
    ap.add_argument("--fragment", action="append", default=[])
    ap.add_argument("--url-scheme", action="append", default=[])
    args = ap.parse_args(argv)

    try:
        with open(args.plist, "rb") as f:
            original = f.read()
        root = plistlib.loads(original)
    except (OSError, plistlib.InvalidFileException, ValueError) as e:
        print(f"merge_plist: cannot read {args.plist}: {e}", file=sys.stderr)
        return 1
    if not isinstance(root, dict):
        print(f"merge_plist: {args.plist} is not a dictionary", file=sys.stderr)
        return 1

    for frag in args.fragment:
        try:
            with open(frag, "rb") as f:
                data = plistlib.load(f)
        except (OSError, plistlib.InvalidFileException, ValueError) as e:
            print(f"merge_plist: cannot read fragment {frag}: {e}", file=sys.stderr)
            return 1
        if not isinstance(data, dict):
            print(f"merge_plist: fragment {frag} is not a dictionary", file=sys.stderr)
            return 1
        merge(root, data)

    schemes = []
    for s in args.url_scheme:
        if not SCHEME_RE.match(s):
            print(f"merge_plist: '{s}' is not a URL scheme (a letter, then letters, digits, + - .)",
                  file=sys.stderr)
            return 1
        if s not in schemes:
            schemes.append(s)
    if schemes:
        entry = {"CFBundleURLName": str(root.get("CFBundleIdentifier", "")),
                 "CFBundleURLSchemes": schemes}
        types = root.setdefault("CFBundleURLTypes", [])
        if not isinstance(types, list):
            print("merge_plist: CFBundleURLTypes is not an array", file=sys.stderr)
            return 1
        if entry not in types:
            types.append(entry)

    out = plistlib.dumps(root, fmt=plistlib.FMT_XML, sort_keys=False)
    if out != original:
        with open(args.plist, "wb") as f:
            f.write(out)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

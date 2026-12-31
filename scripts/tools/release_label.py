#!/usr/bin/env python3
"""Release label helpers for aCompasGod.

Git tags stay numeric ("v1.8.0") so already installed firmware and GitHub
update checks keep working. The visible version replaces the numeric major
with a letter: 1.8.0 -> "aCompasGod v a.8.0", 2.0.0 -> "aCompasGod v b.0.0".
"""

import argparse
import re
import sys
from pathlib import Path

NUMBER = r"(?:0|[1-9][0-9]*)"
VERSION_RE = re.compile(r"^" + NUMBER + r"\." + NUMBER + r"\." + NUMBER + r"$")

# The pinned firmware build script validates RELEASE_LABEL before building.
FIRMWARE_LABEL_RULE = (
    "((Compas )?v[0-9]+\\.[0-9]+\\.[0-9]+|Weekly\\ Beta\\ [0-9]{4}-[0-9]{2}-[0-9]{2})"
)
COMPAS_LABEL_RULE = (
    "((aCompasGod )?v[0-9]+\\.[0-9]+\\.[0-9]+"
    "|aCompasGod\\ v\\ [a-z]\\.[0-9]+\\.[0-9]+"
    "|Weekly\\ Beta\\ [0-9]{4}-[0-9]{2}-[0-9]{2})"
)


def parse_version(version):
    if not VERSION_RE.match(version):
        raise ValueError("version must be X.Y.Z, for example 1.8.0")
    major, minor, patch = (int(part) for part in version.split("."))
    if not 1 <= major <= 26:
        raise ValueError("major version must be between 1 and 26 (a..z)")
    return major, minor, patch


def release_label(version):
    major, minor, patch = parse_version(version)
    letter = chr(ord("a") + major - 1)
    return "aCompasGod v {}.{}.{}".format(letter, minor, patch)


def patch_firmware_script(path, version):
    parse_version(version)  # validate before touching the checkout
    script = Path(path)
    text = script.read_text(encoding="utf-8")
    if COMPAS_LABEL_RULE in text:
        return
    if FIRMWARE_LABEL_RULE not in text:
        raise SystemExit("release label rule not found in {}".format(script))
    script.write_text(text.replace(FIRMWARE_LABEL_RULE, COMPAS_LABEL_RULE, 1), encoding="utf-8")


def main(argv=None):
    parser = argparse.ArgumentParser(description="aCompasGod release label helpers")
    parser.add_argument("command", choices=("label", "patch"))
    parser.add_argument("version", help="numeric release version, for example 1.8.0")
    parser.add_argument("script", nargs="?", help="firmware build script to patch")
    args = parser.parse_args(argv)
    try:
        if args.command == "label":
            print(release_label(args.version))
        else:
            if not args.script:
                parser.error("patch needs the firmware build script path")
            patch_firmware_script(args.script, args.version)
    except ValueError as error:
        print("release_label.py: {}".format(error), file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())

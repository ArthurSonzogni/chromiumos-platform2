#!/usr/bin/env python3
# Copyright 2026 The ChromiumOS Authors
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.

"""Converts libsoda's edition-2024 extended_soda_api.proto to proto2.

The libsoda tarball ships google3's speech/soda/chrome/extended_soda_api.proto,
which uses protobuf editions. ChromeOS protobuf predates editions, so ml builds
against a proto2 copy instead. The google3 file sets `enum_type = CLOSED` and
`utf8_validation = NONE`, which are proto2's defaults, and editions default to
explicit field presence, which proto2 spells `optional`. The file has no
repeated numeric fields, so packed encoding does not matter.

The output lands in an open-source repo but keeps google3's comments. Its first
line is a deliberate syntax error, so ml doesn't build until someone has
reviewed the diff for google3-internal content and deleted that line. Lines that
look internal are printed to stderr to help with that review.

Usage: convert_soda_proto.py <edition proto> <output proto> <google3 CL>
"""

import re
import sys


_REVIEW_LINE = (
    "DO NOT SUBMIT: review the diff for google3-internal content, then delete "
    "this line."
)
_INTERNAL_RE = re.compile(
    r"\bb/\d+|\bgo/|\bcl/\d+|google3|//depot|\bcorp\b|@google\.com|"
    r"\bTODO\(\w+\)|\bhttps?://(?!(?:www\.)?(?:chromium|google)\.)"
)

_FIELD_RE = re.compile(r"^(\s+)([A-Za-z_][\w.]*)(\s+[A-Za-z_]\w*\s*=\s*\d+)")
_NON_TYPES = {
    "enum",
    "extend",
    "extensions",
    "message",
    "oneof",
    "option",
    "optional",
    "repeated",
    "required",
    "reserved",
}


def header(cl: str) -> list[str]:
    """Returns the comment lines that open the generated proto."""
    return [
        "// Generated from google3 speech/soda/chrome/extended_soda_api.proto",
        f"// at cl/{cl} by convert_soda_proto.py, then reviewed for",
        "// google3-internal content. Regenerate it when uprevving",
        "// chromeos-soda/libsoda.",
    ]


def convert(text: str, cl: str) -> str:
    """Returns the proto2 version of the edition-2024 proto |text|.

    The result starts with the review line.
    """
    out = []
    saw_edition = False
    for line in text.splitlines():
        stripped = line.strip()
        if stripped.startswith("edition = "):
            out += header(cl) + ["", 'syntax = "proto2";']
            saw_edition = True
            continue
        if stripped.startswith(("import option ", "option features.")):
            continue
        m = _FIELD_RE.match(line)
        if (
            m
            and m.group(2) not in _NON_TYPES
            and not m.group(2).startswith("map<")
        ):
            line = f"{m.group(1)}optional {m.group(2)}{line[m.end(2):]}"
        out.append(line)
    if not saw_edition:
        raise ValueError("input is not an editions proto")
    body = re.sub(r"\n{3,}", "\n\n", "\n".join(out) + "\n")
    return f"{_REVIEW_LINE}\n{body}"


def internal_lines(text: str, cl: str):
    """Yields (line number, line) for lines of |text| that look internal.

    Skips the lines this script adds itself.
    """
    ours = {_REVIEW_LINE, *header(cl)}
    for number, line in enumerate(text.splitlines(), 1):
        if line not in ours and _INTERNAL_RE.search(line):
            yield number, line


def main(argv):
    src, dst, cl = argv
    with open(src, encoding="utf-8") as f:
        text = f.read()
    output = convert(text, cl)
    with open(dst, "w", encoding="utf-8") as f:
        f.write(output)
    print(
        f"Wrote {dst}. Review the diff for google3-internal content, then "
        "delete its first line.",
        file=sys.stderr,
    )
    for number, line in internal_lines(output, cl):
        print(f"{dst}:{number}: {line.strip()}", file=sys.stderr)


if __name__ == "__main__":
    main(sys.argv[1:])

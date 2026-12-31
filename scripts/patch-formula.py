#!/usr/bin/env python3
"""Point Formula/graft.rb at one source tarball, and optionally its bottles.

  patch-formula.py FORMULA --url URL --sha256 SHA --version X.Y.Z
                   [--bottles DIR --root-url URL]

Replaces the stable url / sha256 / version and drops the previous release's
bottle block; with --bottles, writes a new one from DIR/*.bottle.json. The
`brew` workflow, the bottle build and the release all patch through here, so
the formula users get is made by the same code that was tested.
"""

import argparse
import json
import re
import sys
from pathlib import Path


def sub_once(pattern, repl, text, what):
    text, n = re.subn(pattern, repl, text, count=1, flags=re.M)
    if n != 1:
        sys.exit(f"patch-formula: {what} not found in the formula")
    return text


def bottle_block(folder, root_url):
    lines = ["  bottle do", f'    root_url "{root_url}"', "    rebuild 0"]
    head = len(lines)
    for sidecar in sorted(Path(folder).glob("*.bottle.json")):
        ((_, payload),) = json.loads(sidecar.read_text(encoding="utf-8")).items()
        for tag, info in payload["bottle"]["tags"].items():
            cellar = info.get("cellar", ":any")
            cellar = cellar if cellar.startswith(":") else f'"{cellar}"'
            lines.append(f'    sha256 cellar: {cellar}, {tag}: "{info["sha256"]}"')
    if len(lines) == head:
        sys.exit(f"patch-formula: no bottle JSON in {folder}")
    return "\n".join(lines + ["  end"])


def main():
    p = argparse.ArgumentParser()
    p.add_argument("formula", type=Path)
    p.add_argument("--url", required=True)
    p.add_argument("--sha256", required=True)
    p.add_argument("--version", required=True)
    p.add_argument("--bottles")
    p.add_argument("--root-url")
    a = p.parse_args()
    if bool(a.bottles) != bool(a.root_url):
        p.error("--bottles and --root-url go together")

    t = a.formula.read_text(encoding="utf-8")
    t = re.sub(r"^  (bottle|livecheck) do\n.*?^  end\n", "", t, flags=re.M | re.S)
    # Two-space indent: the formula's own fields, not those of its resources.
    t = sub_once(r'^  url "[^"]*"$', lambda _: f'  url "{a.url}"', t, "url")
    t = sub_once(r'^  sha256 "[^"]*"$', lambda _: f'  sha256 "{a.sha256}"', t, "sha256")
    t = sub_once(r'^  version "[^"]*"$', lambda _: f'  version "{a.version}"', t, "version")
    if a.bottles:
        block = bottle_block(a.bottles, a.root_url)
        t = sub_once(r"^  depends_on ", lambda m: f"{block}\n\n{m[0]}", t, "depends_on")
    t = re.sub(r"\n{3,}", "\n\n", t)
    a.formula.write_text(t, encoding="utf-8", newline="\n")


if __name__ == "__main__":
    main()

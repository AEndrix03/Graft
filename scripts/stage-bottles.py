#!/usr/bin/env python3
"""Give Homebrew bottles the name brew downloads them by.

`brew bottle` writes `graft--X.Y.Z.<tag>.bottle.tar.gz` (two dashes), but
`brew install` requests `graft-X.Y.Z.<tag>.bottle.tar.gz` (one dash). Uploading
the local name makes every install from the bottle fail with a 404. The JSON
that `brew bottle --json` writes next to it holds both names.

  stage-bottles.py DIR VERSION          rename the bottles in DIR, then check
  stage-bottles.py --check DIR VERSION  only check, before publishing

The check fails unless DIR holds, for every bottle JSON, a file with the name
the released formula will request and the sha256 the formula will carry.
"""

import hashlib
import json
import sys
from pathlib import Path
from urllib.parse import unquote


def sha256(path):
    digest = hashlib.sha256()
    with path.open("rb") as f:
        while chunk := f.read(1 << 20):
            digest.update(chunk)
    return digest.hexdigest()


def main(argv):
    check_only = argv[:1] == ["--check"]
    argv = argv[check_only:]
    if len(argv) != 2:
        sys.exit(__doc__)
    folder, version = Path(argv[0]), argv[1]

    errors, found = [], 0
    for sidecar in sorted(folder.glob("*.bottle.json")):
        for formula in json.loads(sidecar.read_text(encoding="utf-8")).values():
            name = formula["formula"]["name"]
            for tag, info in formula["bottle"]["tags"].items():
                found += 1
                # "filename" is the URL form: percent-encoded.
                served = unquote(info["filename"])
                expected = f"{name}-{version}.{tag}.bottle.tar.gz"
                if served != expected:
                    errors.append(f"{sidecar.name}: brew asks for '{served}', "
                                  f"expected '{expected}'")
                    continue
                target = folder / served
                local = folder / info["local_filename"]
                if not check_only and local != target and local.exists():
                    local.rename(target)
                    print(f"renamed {local.name} -> {target.name}")
                if not target.is_file():
                    errors.append(f"missing '{served}', the name brew downloads")
                elif sha256(target) != info["sha256"]:
                    errors.append(f"'{served}' does not match the sha256 in {sidecar.name}")
                else:
                    print(f"ok {served}")
    if not found:
        errors.append(f"no bottle JSON in {folder}")
    for error in errors:
        print(f"::error title=Homebrew bottle::{error}")
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

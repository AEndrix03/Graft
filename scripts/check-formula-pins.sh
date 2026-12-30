#!/usr/bin/env bash
# Fails when a third-party revision pinned in Formula/graft.rb differs from the
# submodule commit. brew builds from the formula's pins, not from submodules, so
# a bump of one alone ships brew users a different library than everyone else.
set -euo pipefail
cd "$(dirname "$0")/.."
rc=0
for name in BLAKE3 llama.cpp mpack sqlite-vec; do
  want="$(git ls-tree HEAD "third_party/$name" | awk '{print $3}')"
  got="$(awk -v n="$(printf '%s' "$name" | tr '[:upper:]' '[:lower:]')" '
    $1 == "resource" { on = ($2 == "\"" n "\"") }
    on && $1 == "revision:" { gsub(/[",]/, "", $2); print $2; exit }
  ' Formula/graft.rb)"
  if [ -z "$want" ] || [ "$got" != "$want" ]; then
    echo "::error title=Formula pin mismatch::Formula/graft.rb pins $name at '$got', the submodule is at '$want'"
    rc=1
  fi
done
exit $rc

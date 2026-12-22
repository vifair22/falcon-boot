#!/usr/bin/env bash
# falcon-boot: are these the programs a release is meant to carry? Each is
# compared with its line in third-party.sha256, by the name the release gives
# it. They reach the build from a cache and a fixture store, after whatever
# checked their download.
#
# Usage: tools/release/check-third-party.sh NAME=FILE...
set -euo pipefail

SUMS=$(dirname "$0")/third-party.sha256

[[ $# -gt 0 ]] || { echo "usage: check-third-party.sh NAME=FILE..." >&2; exit 2; }
for arg in "$@"; do
    name=${arg%%=*}
    file=${arg#*=}
    want=$(awk -v n="$name" '$2 == n { print $1 }' "$SUMS")
    [[ -n $want ]] || { echo "release: $name is not in $SUMS" >&2; exit 1; }
    [[ -f $file ]] || { echo "release: no $file, for $name" >&2; exit 1; }
    got=$(sha256sum < "$file")
    [[ ${got%% *} == "$want" ]] || {
        echo "release: $file is not the $name in $SUMS" >&2
        echo "         it is ${got%% *}" >&2
        exit 1
    }
done

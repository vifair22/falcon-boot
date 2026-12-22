#!/usr/bin/env bash
# falcon-boot: sign a published release's SHA256SUMS with the release key and
# attach the signature to the release (docs/Manual.md Section 14.1).
#
# Run by the release key's holder, on the machine that keeps the key, after
# the tag's pipeline has published the release. The key never goes near CI
# and is not the pacman repository's (14.3). The script checks the tag's
# signature, fetches SHA256SUMS and the release's four files from its package
# registry, and refuses a SHA256SUMS that names anything else or is not the
# one the tag's own release job kept as its artifact: anyone who may publish
# a package can replace what the registry holds. It then signs SHA256SUMS
# (detached, armored), verifies the signature against the public key in this
# repository, tools/release/falcon-release.asc, and attaches SHA256SUMS.asc
# and that public key to the release.
#
# Usage: tools/release/sign-sums.sh vX.Y.Z
# Env:   GITLAB_HOST  default git.airies.net; glab must be logged in there
# Needs python3, and the tag fetched.
set -euo pipefail
cd "$(dirname "$0")/../.."

TAG=${1:?usage: sign-sums.sh vX.Y.Z}
[[ $TAG =~ ^v[0-9]+\.[0-9]+\.[0-9]+$ ]] || { echo "sign-sums: $TAG is not vX.Y.Z" >&2; exit 1; }
VER=${TAG#v}
PUB=$PWD/tools/release/falcon-release.asc
export GITLAB_HOST=${GITLAB_HOST:-git.airies.net}
PROJECT=261
[[ -f $PUB ]] || { echo "sign-sums: no $PUB; the release key's public half goes there" >&2; exit 1; }

git verify-tag "$TAG" || { echo "sign-sums: $TAG is not here with a good signature; git fetch --tags" >&2; exit 1; }
COMMIT=$(git rev-parse --verify "refs/tags/$TAG^{commit}")

WORK=$(mktemp -d "${TMPDIR:-/tmp}/falcon-sign.XXXXXX")
trap 'rm -rf "$WORK"' EXIT
cd "$WORK"

get() { glab api "projects/$PROJECT/packages/generic/falcon-boot/$VER/$1" > "$1"; }

get SHA256SUMS

# What release.mk puts in it, in its order, and nothing else: a name is also
# a path here.
FILES=("falcon-boot-$VER-x86_64.tar.gz" "falcon-boot-$VER-aarch64.tar.gz"
       "falcon-station-$VER.tar.gz" "falcon-jump-$VER.img")
if grep -qvE '^[0-9a-f]{64}  [^ ]+$' SHA256SUMS ||
   [[ $(cut -c67- SHA256SUMS) != "$(printf '%s\n' "${FILES[@]}")" ]]; then
    echo "sign-sums: the registry's SHA256SUMS does not name $TAG's four files and only them:" >&2
    cat -v SHA256SUMS >&2
    exit 1
fi

# The same file as the release job left it, in the pipeline of the commit
# the signed tag names.
first_id() { # the first object's id, of those with the name when one is given
    python3 -c 'import json, sys
for o in json.load(sys.stdin):
    if len(sys.argv) < 2 or o["name"] == sys.argv[1]:
        print(o["id"])
        break' "$@"
}
pipeline=$(glab api "projects/$PROJECT/pipelines?ref=$TAG&sha=$COMMIT" | first_id)
[[ -n $pipeline ]] || { echo "sign-sums: no pipeline for $TAG at $COMMIT" >&2; exit 1; }
job=$(glab api "projects/$PROJECT/pipelines/$pipeline/jobs?scope[]=success&per_page=100" |
      first_id release)
[[ -n $job ]] || { echo "sign-sums: pipeline $pipeline has no release job that passed" >&2; exit 1; }
glab api "projects/$PROJECT/jobs/$job/artifacts/release/SHA256SUMS" > built.sums
cmp built.sums SHA256SUMS || {
    echo "sign-sums: the registry's SHA256SUMS is not the one job $job built; nothing signed" >&2
    exit 1
}

for name in "${FILES[@]}"; do
    echo "== fetching $name"
    get "$name"
done
sha256sum -c SHA256SUMS

# The key is the one whose public half is in the repository: its
# fingerprint, from that file, picks the secret key gpg signs with.
fpr=$(gpg --batch --with-colons --show-keys "$PUB" |
      awk -F: '$1 == "fpr" { print $10; exit }')
[[ -n $fpr ]] || { echo "sign-sums: $PUB holds no key" >&2; exit 1; }
gpg --batch --yes --armor --detach-sign --local-user "$fpr" \
    --output SHA256SUMS.asc SHA256SUMS

# Checked as a download is (14.1): against the published key alone.
gpg --batch --dearmor < "$PUB" > release.gpg
gpgv --keyring "$WORK/release.gpg" SHA256SUMS.asc SHA256SUMS

cp "$PUB" falcon-release.asc
glab release upload "$TAG" SHA256SUMS.asc falcon-release.asc -R "vifair22/falcon-boot"
echo "sign-sums: $TAG's SHA256SUMS signed by $fpr; SHA256SUMS.asc attached"

#!/usr/bin/env bash
# Download Debian stable's kernel, the 6.12 LTS, for x86-64 and AArch64, at
# one pinned build: build/debian-kernel/<arch>/vmlinuz, and its module tree
# under build/debian-kernel/<arch>/modules/.
#
# The kernel both appliances (falcon-appliance/image/mk-appliance.sh) and
# the arm64 fixture UKI (falcon-efi/tools/mk-test-uki.sh, UKI_ARCH=aa64) are
# built on. One distribution for both architectures, so there is one source
# to keep current, and one that gets security fixes and nothing else.
#
# The signed package, not -unsigned: the kernel Debian itself boots under
# Secure Boot, with the modules that go with it. Pinned like the shims, by
# build and by digest. The security archive keeps only the latest builds, so
# a pin it has dropped comes from snapshot.debian.org, which keeps every one,
# by the file's SHA-1; the SHA-256 is what either is checked against.
#
# To move the pin: the newest linux-image-6.12.*-{amd64,arm64} in
# trixie-security, its SHA256 out of the signed archive's Packages, its SHA-1
# out of https://snapshot.debian.org/mr/binary/<package>/<version>/binfiles.
#
# A tree already at the pinned build is left as it is, so this is called
# whenever the kernel is wanted.
#
# Usage: tools/fetch-debian-kernel.sh [amd64|arm64]...  (default: both)

set -euo pipefail

cd "$(dirname "$0")/.."

VERSION=6.12.122-1
ABI=6.12.122+deb13

declare -A SHA256=(
    [amd64]=0a8bcdd2e6177a15a3226a1e0e51b9b2d1d7b8f7a4c803fbcf934534f94350f1
    [arm64]=38ed37c64600197d536b267dd11c650868f08c473b0a9b0c20b9ad90931c6911
)
declare -A SHA1=(
    [amd64]=d195dec55689e14cf82af315feefb2089f23937a
    [arm64]=a933fc48ea9f1aa9432eb2d9b49099a36afe781a
)

OUT=build/debian-kernel
PKGS=$OUT/pkgs
mkdir -p "$PKGS"

pinned() {  # pinned ARCH FILE: is FILE the pinned package?
    echo "${SHA256[$1]}  $2" | sha256sum -c --status - 2>/dev/null
}

fetch() {   # fetch ARCH -> the verified package's path
    local a=$1 deb url
    deb=linux-image-$ABI-${a}_${VERSION}_$a.deb
    if ! pinned "$a" "$PKGS/$deb"; then
        for url in \
            "https://security.debian.org/debian-security/pool/updates/main/l/linux-signed-$a/$deb" \
            "https://snapshot.debian.org/file/${SHA1[$a]}"; do
            echo "== fetching $url" >&2
            curl -sSL --fail --max-time 900 -o "$PKGS/$deb.part" "$url" ||
                continue
            pinned "$a" "$PKGS/$deb.part" && break
            echo "ERROR: that is not the pinned $deb" >&2
        done
        pinned "$a" "$PKGS/$deb.part" || exit 1
        mv "$PKGS/$deb.part" "$PKGS/$deb"
    fi
    printf '%s' "$PKGS/$deb"
}

arches=("$@")
[[ ${#arches[@]} -gt 0 ]] || arches=(amd64 arm64)

for a in "${arches[@]}"; do
    [[ -n ${SHA256[$a]:-} ]] ||
        { echo "ERROR: no pinned kernel for $a" >&2; exit 2; }
    kver=$ABI-$a
    # kver is written last, so a tree that has it is whole.
    [[ -f $OUT/$a/kver && $(<"$OUT/$a/kver") == "$kver" ]] && continue
    deb=$(fetch "$a")
    rm -rf "${OUT:?}/${a:?}"
    mkdir -p "$OUT/$a/modules"
    bsdtar -x -O -f "$deb" data.tar.xz |
        bsdtar -x -O -f - "./boot/vmlinuz-$kver" > "$OUT/$a/vmlinuz"
    bsdtar -x -O -f "$deb" data.tar.xz |
        bsdtar -x -f - -C "$OUT/$a/modules" --strip-components 5 \
            "./usr/lib/modules/$kver/modules.builtin" \
            "./usr/lib/modules/$kver/kernel"
    printf '%s\n' "$VERSION" > "$OUT/$a/version"
    printf '%s\n' "$kver" > "$OUT/$a/kver"
    echo "== $OUT/$a: $kver, vmlinuz $(stat -c%s "$OUT/$a/vmlinuz") bytes," \
         "$(find "$OUT/$a/modules" -name '*.ko.xz' | wc -l) modules"
done

#!/usr/bin/env bash
# Download Fedora's shim 16.1, what a release, the rigs and the suites use,
# and unpack the EFI binaries into build/shim/bins/ under stable names. With
# `spike`, the other shims the spike classified as well.
#
# Pinned by version and by digest. The digests of what a release carries are
# tools/release/third-party.sha256's, over the binaries.
#
# openSUSE's shim is not fetched: Tumbleweed keeps only its newest package,
# and the one classified, shim-16.1-4.2.x86_64.rpm, is gone from it. Put in
# build/shim/pkgs/, it is unpacked too.
#
# Usage: fetch-shims.sh [spike]
#
# rpm2cpio is not installed here; bsdtar reads both .rpm and .deb directly.

set -euo pipefail

cd "$(dirname "$0")/../../.."

OUT=build/shim
PKGS=$OUT/pkgs
EXTRACT=$OUT/extract
BINS=$OUT/bins

KOJI=https://kojipkgs.fedoraproject.org/packages/shim
DEBIAN=https://deb.debian.org/debian/pool/main/s/shim-signed

FEDORA_161=shim-x64-16.1-7.x86_64.rpm
# The AArch64 build of the same release. Signed by the Microsoft UEFI CA
# 2023 alone, where the x64 one carries 2011 as well.
FEDORA_161_AA64=shim-aa64-16.1-7.aarch64.rpm
FEDORA_158=shim-x64-15.8-5.x86_64.rpm
SUSE_161=shim-16.1-4.2.x86_64.rpm
DEBIAN_161=shim-signed_1.51+16.1-2_amd64.deb

declare -A SHA256=(
    [$FEDORA_161]=0a119f3488e5da27ca55c1864ee8e131afa5ecf27689385ba09b805eb00dd608
    [$FEDORA_161_AA64]=33597d27076e2dd42ef12c782538666f2993803b60b2a9761950f2129a6ed1d5
    [$FEDORA_158]=26779330196e2aaf84159d39c975310cd095e73c3eb24a82b5c3a95f6c0d2791
    [$DEBIAN_161]=993868c31cca3eab054a0c51c124a4a8b3904f49fb002feb4b09cb9415200e74
)

SPIKE=0
case ${1:-} in
    '') ;;
    spike) SPIKE=1 ;;
    *) echo "usage: fetch-shims.sh [spike]" >&2; exit 2 ;;
esac

mkdir -p "$PKGS" "$EXTRACT"

fetch() {
    local url=$1 file=$2
    if [[ ! -f $PKGS/$file ]]; then
        echo "== fetching $file"
        curl -sSL --fail --max-time 300 -o "$PKGS/$file.part" "$url/$file"
        mv "$PKGS/$file.part" "$PKGS/$file"
    fi
    echo "${SHA256[$file]}  $PKGS/$file" | sha256sum -c --quiet - || {
        echo "ERROR: $PKGS/$file is not the pinned build; delete it to fetch it again" >&2
        exit 1
    }
}

fetch "$KOJI/16.1/7/x86_64" "$FEDORA_161"
fetch "$KOJI/16.1/7/aarch64" "$FEDORA_161_AA64"
if [[ $SPIKE == 1 ]]; then
    fetch "$KOJI/15.8/5/x86_64" "$FEDORA_158"
    fetch "$DEBIAN"             "$DEBIAN_161"
fi

unpack() {
    local dir=$1 file=$2
    rm -rf "${EXTRACT:?}/$dir"
    mkdir -p "$EXTRACT/$dir"
    ( cd "$EXTRACT/$dir" && bsdtar xf "../../pkgs/$file" )
    # .deb is an ar archive whose payload needs a second pass.
    if [[ -f $EXTRACT/$dir/data.tar.xz ]]; then
        ( cd "$EXTRACT/$dir" && bsdtar xf data.tar.xz )
    fi
}

unpack fedora-16.1  "$FEDORA_161"
unpack fedora-16.1-aa64 "$FEDORA_161_AA64"

# Made only now: CI takes the directory being there for a finished fetch.
mkdir -p "$BINS"
cp "$EXTRACT/fedora-16.1/usr/lib/efi/shim/16.1-7/EFI/fedora/shimx64.efi" "$BINS/fedora-16.1-shimx64.efi"
cp "$EXTRACT/fedora-16.1/usr/lib/efi/shim/16.1-7/EFI/fedora/mmx64.efi"   "$BINS/fedora-16.1-mmx64.efi"
cp "$EXTRACT/fedora-16.1-aa64/usr/lib/efi/shim/16.1-7/EFI/fedora/shimaa64.efi" "$BINS/fedora-16.1-shimaa64.efi"
cp "$EXTRACT/fedora-16.1-aa64/usr/lib/efi/shim/16.1-7/EFI/fedora/mmaa64.efi"   "$BINS/fedora-16.1-mmaa64.efi"
if [[ $SPIKE == 1 ]]; then
    unpack fedora-15.8 "$FEDORA_158"
    unpack debian-16.1 "$DEBIAN_161"
    cp "$EXTRACT/fedora-15.8/usr/lib/efi/shim/15.8-5/EFI/fedora/shimx64.efi" "$BINS/fedora-15.8-shimx64.efi"
    cp "$EXTRACT/fedora-15.8/usr/lib/efi/shim/15.8-5/EFI/fedora/mmx64.efi"   "$BINS/fedora-15.8-mmx64.efi"
    cp "$EXTRACT/debian-16.1/usr/lib/shim/shimx64.efi.signed"                "$BINS/debian-16.1-shimx64.efi"
fi
if [[ -f $PKGS/$SUSE_161 ]]; then
    unpack suse-16.1 "$SUSE_161"
    cp "$EXTRACT/suse-16.1/usr/share/efi/x86_64/shim.efi"          "$BINS/suse-16.1-shim.efi"
    cp "$EXTRACT/suse-16.1/usr/share/efi/x86_64/shim-opensuse.efi" "$BINS/suse-16.1-shim-opensuse.efi"
    cp "$EXTRACT/suse-16.1/usr/share/efi/x86_64/MokManager.efi"    "$BINS/suse-16.1-MokManager.efi"
fi
chmod u+w "$BINS"/*.efi

echo "== staged:"
ls -la "$BINS"

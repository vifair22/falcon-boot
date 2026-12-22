#!/usr/bin/env bash
# falcon-boot: sign-sums.sh and check-third-party.sh against a made release,
# with glab, git and gpg stood in for: nothing is signed, fetched or uploaded.
# What is proven is when sign-sums.sh stops before it signs.
#
# Usage: tools/release/test-release-tools.sh      (make test-release-tools)
set -euo pipefail
cd "$(dirname "$0")/../.."

W=$(mktemp -d)
trap 'rm -rf "$W"' EXIT
export W
fail=0
ok()  { echo "PASS  $*"; }
bad() { echo "FAIL  $*"; fail=1; }

mkdir -p "$W/bin" "$W/tmp"
cat > "$W/bin/glab" <<'EOF'
#!/usr/bin/env bash
if [[ $1 == release ]]; then echo uploaded >> "$W/did"; exit 0; fi
case $2 in
    */packages/generic/*) cat "$W/registry/${2#*/packages/generic/falcon-boot/*/}" ;;
    */pipelines\?*sha=c0ffee*) cat "$W/pipelines" ;;
    */pipelines/7/jobs*) echo '[{"id":1,"name":"build"},{"id":9,"name":"release"}]' ;;
    */jobs/9/artifacts/release/SHA256SUMS) cat "$W/built.sums" ;;
    *) echo "glab stand-in: $2" >&2; exit 1 ;;
esac
EOF
cat > "$W/bin/git" <<'EOF'
#!/usr/bin/env bash
case $1 in
    verify-tag) [[ ! -e $W/bad-tag ]] ;;
    rev-parse) echo c0ffee ;;
    *) exit 1 ;;
esac
EOF
cat > "$W/bin/gpg" <<'EOF'
#!/usr/bin/env bash
case " $* " in
    *" --show-keys "*) echo "fpr:::::::::ABCD:" ;;
    *" --detach-sign "*) echo signed >> "$W/did"; echo sig > SHA256SUMS.asc ;;
    *) cat ;;
esac
EOF
printf '#!/bin/sh\nexit 0\n' > "$W/bin/gpgv"
chmod +x "$W"/bin/*

fresh() {
    rm -rf "$W/registry" "$W/did" "$W/bad-tag" "$W/tmp"
    mkdir -p "$W/registry" "$W/tmp"
    local f
    for f in falcon-boot-9.8.7-x86_64.tar.gz falcon-boot-9.8.7-aarch64.tar.gz \
             falcon-station-9.8.7.tar.gz falcon-jump-9.8.7.img; do
        echo "$f" > "$W/registry/$f"
    done
    sums
    cp "$W/registry/SHA256SUMS" "$W/built.sums"
    echo '[{"id":7}]' > "$W/pipelines"
}
sums() {
    (cd "$W/registry" && sha256sum falcon-boot-9.8.7-x86_64.tar.gz \
        falcon-boot-9.8.7-aarch64.tar.gz falcon-station-9.8.7.tar.gz \
        falcon-jump-9.8.7.img > SHA256SUMS)
}
run() {
    PATH=$W/bin:$PATH TMPDIR=$W/tmp tools/release/sign-sums.sh v9.8.7 > "$W/log" 2>&1
}
refused() { # what, the words it is refused with
    if run; then
        bad "$1: it was signed"
    elif [[ -e $W/did ]]; then
        bad "$1: refused after it had $(paste -sd, "$W/did")"
    elif ! grep -q -- "$2" "$W/log"; then
        bad "$1: $(cat "$W/log")"
    else
        ok "$1"
    fi
}

fresh
if run && [[ $(paste -sd, "$W/did") == signed,uploaded ]]; then
    ok "a good release is signed and the signature attached"
else
    bad "a good release: $(cat "$W/log")"
fi

fresh
echo changed > "$W/registry/falcon-jump-9.8.7.img"
refused "a file changed in the registry" "did NOT match"

fresh
echo changed > "$W/registry/falcon-jump-9.8.7.img"
sums
refused "a file and SHA256SUMS changed together" "is not the one job 9 built"

fresh
echo x > "$W/registry/extra"
(cd "$W/registry" && sha256sum extra >> SHA256SUMS)
cp "$W/registry/SHA256SUMS" "$W/built.sums"
refused "a fifth file" "four files and only them"

fresh
sed -i 's|falcon-jump-9.8.7.img|../outside|' "$W/registry/SHA256SUMS"
refused "a name that leaves the directory" "four files and only them"
[[ ! -e $W/tmp/outside ]] || bad "a name that leaves the directory: it was written"

fresh
sed -i '$d' "$W/registry/SHA256SUMS"
refused "a file missing from SHA256SUMS" "four files and only them"

fresh
echo '[]' > "$W/pipelines"
refused "no pipeline at the tag's commit" "no pipeline for v9.8.7"

fresh
touch "$W/bad-tag"
refused "a tag with no good signature" "good signature"

# ---- check-third-party.sh ----
C=$W/tools
mkdir -p "$C"
cp tools/release/check-third-party.sh "$C/"
echo program > "$W/program"
echo "$(sha256sum < "$W/program" | cut -c1-64)  program.efi" > "$C/third-party.sha256"
if "$C/check-third-party.sh" "program.efi=$W/program"; then
    ok "a pinned program passes"
else
    bad "a pinned program passes"
fi
for c in "program.efi=$W/log:is not the program.efi" \
         "other.efi=$W/program:is not in" "program.efi=$W/none:release: no "; do
    if "$C/check-third-party.sh" "${c%%:*}" 2> "$W/log2"; then
        bad "refused: ${c#*:}"
    elif grep -q -- "${c#*:}" "$W/log2"; then
        ok "refused: ${c#*:}"
    else
        bad "refused: $(cat "$W/log2")"
    fi
done

[[ $fail -eq 0 ]] && echo "release tools: all pass"
exit "$fail"

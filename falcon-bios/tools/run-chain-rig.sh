#!/usr/bin/env bash
# The virtual CD's rig (docs/DESIGN.md Section 11.3.8): what one boot leaves
# for the next, and what the medium is told about the memory behind it,
# booted headless under SeaBIOS and judged from serial and from the resident
# in memory.
#
# The stick is mk-rig-disk.sh's GPT one with a FAT library, as drive 0x80,
# and a blank second disk is 0x81: the shape the 2000/XP route swaps. Its
# library holds media made here, with no Windows in them:
#
#   afail.iso   an i386 tree the 2000/XP route edits, and an El Torito image
#               that asks for hard-disk emulation, which the virtual CD
#               refuses after the edits are staged
#   bxp.iso     the same tree, booting the memory probe (memprobe.S)
#   probe.iso   the memory probe alone
#
# Cases:
#
#   after-fail  afail fails and returns to the menu, then probe is
#               chainloaded: no drive swapped, no edit served
#   xp-swap     bxp boots: the drives swapped, and E820's first entry ends
#               where INT 12h does, so the swap's memory is hidden too
#
# Usage: falcon-bios/tools/run-chain-rig.sh [case...]   (default: all)
# Env:   QEMU     qemu-system-i386 (default: on PATH)
set -euo pipefail

ROOT=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
cd "$ROOT"
R=$ROOT/build/chain-rig
QEMU=${QEMU:-qemu-system-i386}
mkdir -p "$R"

# The resident's override count, from the layout it is assembled with.
NOVER=$(sed -n 's/^#define[ \t]*VCD_OFF_NOVER[ \t]*\(0x[0-9A-Fa-f]*\|[0-9]*\).*/\1/p' \
    falcon-bios/src/start/biosdefs.h)
[[ -n "$NOVER" ]] || { echo "ERROR: VCD_OFF_NOVER is not in biosdefs.h" >&2; exit 1; }

xp_tree() {   # xp_tree DIR: what the 2000/XP route looks for, and no more
    local i
    rm -rf "$1"
    mkdir -p "$1/I386"
    printf '%s\r\n' '[SourceDisksFiles]' 'atapi.sys = 1,,,,,,3_,4,1' \
        '[SCSI.Load]' 'atapi = atapi.sys,4' '[SCSI]' 'atapi = "IDE"' \
        '[HiveInfs.Fresh]' 'AddReg = hivedef.inf,AddReg' \
        '[SetupData]' 'MajorVersion = 5' 'MinorVersion = 1' \
        > "$1/I386/TXTSETUP.SIF"
    echo > "$1/I386/SETUPLDR.BIN"
    # Enough names that i386's directory is past its first block, which keeps
    # the driver's record out of the block TXTSETUP.SIF's is in.
    for ((i = 10; i < 70; i++)); do
        echo > "$1/I386/ZZ$i.TXT"
    done
}

build_stick() {
    local start len
    rm -rf "${R:?}/lib"
    mkdir -p "$R/lib"
    cp build/memprobe.iso "$R/lib/probe.iso"
    xp_tree "$R/fail"
    truncate -s 1M "$R/fail/hd.img"
    printf 'start=1, size=2047, type=6, bootable\n' |
        sfdisk -q --no-reread --no-tell-kernel "$R/fail/hd.img" >/dev/null
    xorriso -as mkisofs -quiet -o "$R/lib/afail.iso" -V AFAIL -b hd.img \
        -hard-disk-boot "$R/fail"
    xp_tree "$R/xp"
    cp build/memprobe.bin "$R/xp/"
    xorriso -as mkisofs -quiet -o "$R/lib/bxp.iso" -V BXP -b memprobe.bin \
        -no-emul-boot -boot-load-size 4 "$R/xp"

    cp build/test-bios-gpt.img "$R/stick.img"
    start=$(sgdisk -i 2 "$R/stick.img" | sed -n 's/^First sector: \([0-9]*\).*/\1/p')
    len=$(sgdisk -i 2 "$R/stick.img" | sed -n 's/^Partition size: \([0-9]*\).*/\1/p')
    # The library record names the install the stick's ESP does.
    printf 'falcon 1 library %s\n' "$(sed -n 's/^RIG_GPT_ID=//p' \
        falcon-bios/tools/mk-rig-disk.sh)" > "$R/lib/.falcon"
    rm -f "$R/lib.img"
    truncate -s $(( len * 512 )) "$R/lib.img"
    # 2 KB clusters: the virtual CD serves an ISO laid out in whole CD sectors.
    mkfs.fat -F 12 -s 4 -n FALCON-ISO "$R/lib.img" >/dev/null
    mcopy -i "$R/lib.img" "$R"/lib/*.iso "$R/lib/.falcon" ::
    dd if="$R/lib.img" of="$R/stick.img" bs=512 seek="$start" conv=notrunc \
        status=none
    rm -f "$R/disk2.img"
    truncate -s 8M "$R/disk2.img"
}

log_text() {
    [[ -f "$R/serial.log" ]] || return 0
    tr -d '\r' < "$R/serial.log" | sed 's/\x1b\[[0-9;?]*[a-zA-Z]/ /g'
}

mon() {
    printf '%s\n' "$*" | socat -t2 - UNIX-CONNECT:"$R/mon.sock" 2>/dev/null || true
}

wait_log() {  # wait_log PATTERN SECONDS
    local i
    for ((i = 0; i < $2 * 5; i++)); do
        log_text | grep -aqE -- "$1" && return 0
        sleep 0.2
    done
    echo "      no /$1/ in $2 s"
    return 1
}

start() {
    rm -f "$R/serial.log" "$R/mon.sock"
    "$QEMU" -L /usr/share/qemu -machine pc -cpu pentium3 -m 256 \
        -display none -boot c -snapshot \
        -drive file="$R/stick.img",format=raw,if=ide,index=0 \
        -drive file="$R/disk2.img",format=raw,if=ide,index=1 \
        -serial file:"$R/serial.log" \
        -monitor unix:"$R/mon.sock",server,nowait >/dev/null 2>&1 &
    QPID=$!
    wait_log 'probe\.iso' 40 && sleep 3
}

stop() {      # stop CASE
    mon quit >/dev/null
    wait "$QPID" 2>/dev/null || true
    log_text > "$R/$1.log"
}
trap 'kill "${QPID:-}" 2>/dev/null || true' EXIT

keys() {
    local k
    for k in "$@"; do mon "sendkey $k" >/dev/null; sleep 0.7; done
}

FAILED=0
pass() { printf 'PASS  %-12s %s\n' "$1" "$2"; }
fail() { printf 'FAIL  %-12s %s\n' "$1" "$2"; FAILED=1; }

CASES=("$@")
[[ ${#CASES[@]} -gt 0 ]] || CASES=(after-fail xp-swap)
build_stick

for c in "${CASES[@]}"; do
    case $c in
    after-fail)
        why= over=
        if start && keys ret && wait_log 'hard-disk emulation' 30; then
            sleep 1
            keys spc down down c
            if wait_log 'MEMPROBE DONE' 30; then
                seg=$(log_text | sed -n 's/.*on drive 0xe0 from 0x\([0-9a-f]*\).*/\1/p' | tail -1)
                over=$(mon "xp /1hx $((0x$seg + NOVER))" | tr -d '\r' |
                    sed -n 's/^[0-9a-f]*: 0x\([0-9a-f]*\).*/\1/p')
                log_text | grep -aq 'swapped with 0x80' && why="the drives are swapped"
                [[ "$over" == 0000 ]] || why="$why; overrides served: ${over:-unread}"
            else
                why="the probe did not boot"
            fi
        else
            why="afail.iso did not fail as it should"
        fi
        stop "$c"
        if [[ -z "$why" ]]; then pass "$c" "drives in order, no edit served"
        else fail "$c" "$why"; fi
        ;;
    xp-swap)
        why=
        if start && keys down ret && wait_log 'MEMPROBE DONE' 30; then
            kb=$(log_text | sed -n 's/.*MEMPROBE INT12 \([0-9A-F]*\).*/\1/p')
            low=$(log_text | sed -n 's/.*MEMPROBE E820 0000000000000000 \([0-9A-F]*\) 00000001.*/\1/p')
            log_text | grep -aq 'swapped with 0x80' || why="no drive swap"
            (( 0x${low:-0} == 0x${kb:-1} * 1024 )) ||
                why="$why; E820 says 0x$low usable, INT 12h 0x$kb KB"
        else
            why="bxp.iso did not reach the probe"
        fi
        stop "$c"
        if [[ -z "$why" ]]; then pass "$c" "swapped; E820 and INT 12h agree at 0x$kb KB"
        else fail "$c" "$why"; fi
        ;;
    *)
        echo "unknown case: $c" >&2
        exit 2
        ;;
    esac
done
exit "$FAILED"

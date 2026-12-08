#!/bin/bash
# Sweep HLE BIOS services against the real BIOS on a set of cartridges.
#
# For every ROM it runs the m0boy Neo Geo host in `--check-armed` mode: both
# machines execute the *real* BIOS from reset, only the service ports differ
# (the HLE hooks are armed on one machine).  Every frame boundary is compared;
# the first differing snapshot is the desync frame.  This is the meaningful
# "with / without BIOS" differential for an arbitrary cartridge: there are no
# frozen HLE boot blobs outside Metal Slug / Top Hunter, so a true HLE-from-
# reset boot cannot be measured for the whole corpus yet.
#
# Usage:
#   neogeo_hle_sweep.sh [--roms DIR] [--bios FILE] [--host FILE] [--frames N]
#                       [--variant euro] [--jobs N] [--report FILE] [--all]
#
#   --roms DIR     ROM directory (default: $NEOGEO_ROMS or the FBNeo set below)
#   --bios FILE    BIOS zip (default: $NEOGEO_BIOS or ~/Téléchargements/neogeo.zip)
#   --host FILE    neogeo_host binary (default: build-nolto/bin/neogeo_host)
#   --frames N     compared frames per cartridge (default 400; 0 = all)
#   --variant V    BIOS variant key (default euro)
#   --jobs N       parallel cartridges (default: number of CPUs / 2)
#   --report FILE  write a Markdown report in addition to stdout
#   --all          sample the whole directory (default: every *.zip in it)
#
# Exit status: 0 when every cartridge is bit-identical, 1 otherwise.

set -u

here=$(cd "$(dirname "$0")/../.." && pwd)
roms=${NEOGEO_ROMS:-/run/media/m/Windows/data/neogeoaesmvscomplete/Neo Geo AES - MVS/Final Burn Neo romset}
bios=${NEOGEO_BIOS:-$HOME/Téléchargements/neogeo.zip}
host=$here/build-nolto/bin/neogeo_host
frames=400
variant=euro
jobs=$(nproc 2>/dev/null || echo 4)
jobs=$((jobs / 2)); [ "$jobs" -lt 1 ] && jobs=1
report=

while [ $# -gt 0 ]; do
    case "$1" in
        --roms)    roms=$2; shift 2 ;;
        --bios)    bios=$2; shift 2 ;;
        --host)    host=$2; shift 2 ;;
        --frames)  frames=$2; shift 2 ;;
        --variant) variant=$2; shift 2 ;;
        --jobs)    jobs=$2; shift 2 ;;
        --report)  report=$2; shift 2 ;;
        --all)     shift ;;
        -h|--help) sed -n '2,30p' "$0"; exit 0 ;;
        *) echo "unknown option: $1" >&2; exit 2 ;;
    esac
done

if [ ! -x "$host" ]; then
    echo "host not found: $host (build with: cmake --build build-nolto --target neogeo_host)" >&2
    exit 2
fi
if [ ! -f "$bios" ]; then
    echo "BIOS not found: $bios" >&2
    exit 2
fi
if [ ! -d "$roms" ]; then
    echo "ROM directory not found: $roms" >&2
    exit 2
fi

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

# One cartridge: print a single TSV line.
run_one() {
    local cart=$1
    local name out verdict frame skipped reason
    name=$(basename "$cart" .zip)
    out=$(timeout 900 "$host" "$cart" "$bios" \
              --bios-key "$variant" --bios-hle="$variant" \
              --check-armed --bios-check "$frames" 2>&1)
    if printf '%s\n' "$out" | grep -q "bit-identical"; then
        skipped=$(printf '%s\n' "$out" | sed -n 's/.*(\([0-9]*\) service-straddle.*/\1/p')
        verdict=identical; frame=-
    elif printf '%s\n' "$out" | grep -q "diverged at frame"; then
        verdict=diverged; frame=$(printf '%s\n' "$out" | sed -n 's/.*diverged at frame \([0-9]*\).*/\1/p')
        skipped=-
    elif printf '%s\n' "$out" | grep -q "cycle drift .*persists"; then
        # a service path that never realigns: a real divergence, not a boot
        # failure (the machine booted; it just runs at a different point)
        verdict=diverged; frame=drift; skipped=-
        reason="cycle drift persists (service path never realigns)"
    else
        verdict=fail; frame=-
        reason=$(printf '%s\n' "$out" | grep -E "no HLE boot|never reached|halted|no frozen|P ROM without|has no program|encrypted|signature|no such file|cycle drift" | head -1)
        skipped=-
    fi
    printf '%s\t%s\t%s\t%s\t%s\n' "$name" "$verdict" "$frame" "${skipped:--}" "${reason:--}"
}
export -f run_one
export host bios frames variant

find "$roms" -maxdepth 1 -type f -name '*.zip' -print0 |
    xargs -0 -P "$jobs" -n 1 bash -c 'run_one "$1"' _ > "$work/results.tsv"

sort "$work/results.tsv" -o "$work/results.tsv"

total=$(wc -l < "$work/results.tsv")
ok=$(awk -F'\t' '$2=="identical"' "$work/results.tsv" | wc -l)
div=$(awk -F'\t' '$2=="diverged"' "$work/results.tsv" | wc -l)
fail=$(awk -F'\t' '$2=="fail"' "$work/results.tsv" | wc -l)

echo "== HLE BIOS sweep: $total cartridges, variant $variant, $frames frames"
printf '   %d bit-identical, %d diverged, %d not bootable\n' "$ok" "$div" "$fail"
echo
printf '%-12s %-10s %6s %8s  %s\n' ROM VERDICT FRAME SKIPPED REASON
awk -F'\t' '{ printf "%-12s %-10s %6s %8s  %s\n", $1, $2, $3, $4, $5 }' "$work/results.tsv"

if [ -n "$report" ]; then
    {
        echo "# Neo Geo HLE BIOS sweep"
        echo
        echo "- Date: $(date -Iseconds)"
        echo "- ROM set: \`$roms\`"
        echo "- BIOS: \`$bios\` (variant \`$variant\`)"
        echo "- Frames compared: $frames"
        echo "- Result: **$ok / $total bit-identical**, $div diverged, $fail not bootable."
        echo
        echo "| ROM | verdict | desync frame | straddle frames skipped | reason |"
        echo "|-----|---------|--------------|--------------------------|--------|"
        awk -F'\t' '{ printf "| %s | %s | %s | %s | %s |\n", $1, $2, $3, $4, $5 }' "$work/results.tsv"
    } > "$report"
    echo
    echo "report written to $report"
fi

[ "$div" -eq 0 ] && [ "$fail" -eq 0 ]

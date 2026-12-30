#!/usr/bin/env bash
set -euo pipefail

# Banc Mega Drive sur hôte : trames cadencées nulle part (le mode --frames
# ne pace pas), le md_full_frame de chaque trame chronométré dans un build
# MD_PERF.  Trois passes par ROM sur le même binaire :
#   - natif sans rendu (le harnais ne pose screen que pour la dernière
#     trame) : cost model du cœur d'émulation (68000+Z80+audio) ;
#   - natif avec MDPERF_RENDER=1 : chaque trame rendue, cost model du cœur
#     de rendu (le C de md_full_render_line, chemin de l'AKA sans l'asm) ;
#   - interpréteur : la référence d'avant recompilation.
#
#   tools/megadrive/bench_host.sh [ROM] [coverage.merged]
#   FRAMES=1800 INPUT=fichier M0RECOMP=...
#
# Chiffres à étiqueter estimation pour la carte : ce sont les instructions
# et le temps d'un hôte x86-64, pas d'un Xtensa.  Les logs vont dans logs/.

repo=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
rom=${1:-"$repo/roms/md/Sonic The Hedgehog (USA, Europe).md"}
rom=$(realpath "$rom")
cov=${2:-}
recompiler=${M0RECOMP:-"$repo/build/bin/m0recomp"}

base=$(basename "$rom"); base=${base%.*}; base=${base%% ~*}; base=${base%% (*}
slug=$(printf '%s' "$base" | tr '[:upper:]' '[:lower:]' | sed 's/[^a-z0-9]\+/-/g; s/^-//; s/-$//')
out=$(realpath -m "${3:-$repo/output/md-bench/$slug}")
frames=${FRAMES:-1800}
mkdir -p "$out"
log="$repo/logs/md-bench-$slug-fr$frames.log"
mkdir -p "$repo/logs"

input=${INPUT:-"$out/bench.input"}
if [[ ! -f $input ]]; then
  # Départ générique : Start vers la trame 600, puis le pad tient droite et
  # saute de façon périodique — la séquence des bancs de ce cœur.
  : > "$input"
  printf '600 128\n702 0\n' >> "$input"
  f=1000
  while (( f < frames )); do
    printf '%d 8\n%d 72\n%d 0\n' "$f" "$((f+2))" "$((f+20))" >> "$input"
    f=$((f+60))
  done
fi

project="$out/project"
"$recompiler" --system megadrive "$rom" --target pc ${cov:+--coverage "$cov"} -o "$project"
[[ -n $cov ]] || echo "(pas de couverture : les chiffres pèseront les fallbacks)"
cmake -G Ninja -S "$project" -B "$project/build" \
  -DCMAKE_C_FLAGS=-DMD_PERF -DCMAKE_CXX_FLAGS=-DMD_PERF \
  ${ARMOPTS:-}
ninja -C "$project/build"

exe="$project/build/md_pc"
run() { # $1: label pour les ppm, $2..: reste passé tel quel au binaire
  local label=$1; shift
  # BENCH_TASKSET=<cpus> épingle les passes (mesures sous charge parallèle)
  ${BENCH_TASKSET:+taskset -c $BENCH_TASKSET} "$exe" --frames "$frames" --input "$input" --ppm "$repo/logs/md-bench-$slug-$label.ppm" "$@" 2>&1
}
{
  echo "## $slug — $frames trames — $(date)"
  echo "bin: $exe  input: $input"
  echo "### natif"
  run native
  echo "### natif + rendu par trame"
  MDPERF_RENDER=1 run render
  echo "### interpreteur"
  run interp
  if [[ ${ABLATION:-0} = 1 ]]; then
    # ABLATION=1 : cinq passes supplémentaires, une part court-circuitée par
    # passe (MDPERF_NOAUDIO/NOZ80/NOYM/NOPSG/NOMIX).  La répartition
    # YM2612/PSG/mélange/Z80/reste est le delta de bench_ms_avg avec la passe
    # native — observations de l'outil, pas une mesure de matériel.
    for part in NOAUDIO NOZ80 NOYM NOPSG NOMIX; do
      echo "### natif + MDPERF_$part"
      # le nom de variable n'est pas développé dans un préfixe d'affectation :
      # passer par env
      env MDPERF_$part=1 "$exe" --frames "$frames" --input "$input" \
        --ppm "$repo/logs/md-bench-$slug-no-$part.ppm" 2>&1
    done
  fi
} | tee "$log"
printf 'log: %s\n' "$log"

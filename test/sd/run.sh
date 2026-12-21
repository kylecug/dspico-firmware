#!/bin/sh
# Build the simulation of the sd commands with the real src/ntrCardRomGameSd.cpp and run it with many seeds.
# Usage: test/sd/run.sh [seeds] [operations per seed]      (from the root of the firmware repo)
set -e
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
out="${TMPDIR:-/tmp}/sim_sd_build"
mkdir -p "$out"
cp "$here"/stubs/*.h "$out"/
mkdir -p "$out/hardware/structs"
cp "$here/stubs/hardware/sync.h" "$out/hardware/"
cp "$here/stubs/hardware/structs/watchdog.h" "$out/hardware/structs/"
# the handlers include "common.h" etc. from their own folder: compile a copy next to the stubs
cp "$root/src/ntrCardRomGameSd.cpp" "$out/"
${CXX:-g++} -std=c++17 -O1 -Wall -Wno-unused-function -I"$out" -o "$out/sim_sd" "$here/sim_sd.cpp" "$out/ntrCardRomGameSd.cpp"
seeds=${1:-200}
ops=${2:-2000}
fails=0
for mode in plain igm; do
    arg=""; [ "$mode" = igm ] && arg=igm
    n=0
    for seed in $(seq 1 "$seeds"); do
        if ! "$out/sim_sd" "$seed" "$ops" $arg > "$out/last.txt"; then
            echo "seed $seed ($mode):"
            cat "$out/last.txt"
            fails=$((fails + 1))
            n=$((n + 1))
            [ $n -ge 2 ] && break
        fi
    done
    echo "$mode: $n faults in $seeds seeds of $ops operations"
done
[ $fails -eq 0 ]

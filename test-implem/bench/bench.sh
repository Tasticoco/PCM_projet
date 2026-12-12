#!/usr/bin/env bash
# Measurement protocol of the project (README, "Protocole de mesure"):
#  - reference: DirectTaskRunner on the same instance, same binary
#  - threads: 1, then an arithmetic progression (STEP, 2*STEP, ...) up to MAX
#  - REPS measures per point (at least 3)
#  - time measured by the program itself (steady_clock, from the creation of
#    the threads to the end of the solve; reading the file is not counted)
#
# Usage: bench/bench.sh <file.tsp> <cities> <cutoff> [steal|stack]
# Environment (defaults):
#   STEP=16 MAX=256 REPS=3   thread counts and repetitions
#   OUT=results/<mode>-n<cities>-c<cutoff>.csv
#   TIMEOUT=3600             seconds per run
#   MEMCAP=16G               memory cap per run (only if systemd-run --user works)
#   TSP_PIN=0                disables the pinning of the threads to CPUs
#
# The CSV is appended to, and points already in it are skipped: if the run is
# interrupted, launch the same command again and it continues.
# A full run is long (3 sequential runs of 10-15 min, plus the 1-thread runs):
# start it in tmux/screen or with nohup.
#
# Then: bench/summarize.sh <csv>  and  gnuplot -e "base='<csv without .csv>'" bench/plot.gp

set -euo pipefail

if [ $# -lt 3 ]; then
	sed -n '2,25p' "$0"
	exit 1
fi

FILE=$1
CITIES=$2
CUTOFF=$3
MODE=${4:-steal}
STEP=${STEP:-16}
MAX=${MAX:-256}
REPS=${REPS:-3}
TIMEOUT=${TIMEOUT:-3600}
MEMCAP=${MEMCAP:-16G}
OUT=${OUT:-results/${MODE}-n${CITIES}-c${CUTOFF}.csv}

DIR=$(cd "$(dirname "$0")/.." && pwd)
BIN=$DIR/tsp_par
[ -x "$BIN" ] || { echo "build it first: make -C $DIR tsp_par" >&2; exit 1; }
mkdir -p "$(dirname "$OUT")"
LOG=${OUT%.csv}.log

# Memory cap: a run that uses too much memory is killed alone, instead of
# taking the session down with it.
CAP=()
if systemd-run --user --scope -q true 2>/dev/null; then
	CAP=(systemd-run --user --scope -q -p MemoryMax="$MEMCAP" -p MemorySwapMax=0)
else
	echo "note: systemd-run --user not available, runs have no memory cap" >&2
fi

[ -s "$OUT" ] || echo "mode,threads,cutoff,cities,rep,time,dist,pin" > "$OUT"

THREADS="1"
for ((t = STEP; t <= MAX; t += STEP)); do THREADS="$THREADS $t"; done

done_already() { # mode threads rep
	grep -q "^$1,$2,[^,]*,$CITIES,$3," "$OUT"
}

# runs one measure and appends it to the CSV
measure() { # mode threads rep [noref]
	local mode=$1 threads=$2 rep=$3 extra=${4:-}
	if done_already "$mode" "$threads" "$rep"; then
		return
	fi
	echo "[$(date +%T)] $mode threads=$threads rep=$rep" | tee -a "$LOG"
	local out status=0
	out=$(${CAP[@]+"${CAP[@]}"} timeout "$TIMEOUT" "$BIN" "$FILE" "$CITIES" "$threads" "$CUTOFF" "$mode" $extra 2>&1) || status=$?
	echo "$out" >> "$LOG"
	if [ $status -ne 0 ]; then
		echo "FAILED (exit $status, 137 = killed: memory cap; 124 = timeout), see $LOG" >&2
		exit 1
	fi
	local line
	line=$(echo "$out" | grep '^RESULT ') || { echo "no RESULT line, see $LOG" >&2; exit 1; }
	# RESULT mode=.. threads=.. cutoff=.. cities=.. time=.. dist=.. pin=..
	echo "$line" | awk -v rep="$rep" '{
		for (i = 2; i <= NF; i++) { split($i, kv, "="); v[kv[1]] = kv[2] }
		print v["mode"] "," v["threads"] "," v["cutoff"] "," v["cities"] "," rep "," v["time"] "," v["dist"] "," v["pin"]
	}' >> "$OUT"
}

# Reference first: the parallel results are checked against its distance.
for ((rep = 1; rep <= REPS; rep++)); do
	measure direct 1 "$rep"
done
REF=$(awk -F, -v n="$CITIES" '$1 == "direct" && $4 == n { print $7; exit }' "$OUT")
echo "reference distance: $REF"

# Repetitions in the outer loop: a slow period of the machine spreads over
# all the thread counts instead of falling on a single point.
for ((rep = 1; rep <= REPS; rep++)); do
	for t in $THREADS; do
		measure "$MODE" "$t" "$rep" noref
		d=$(awk -F, -v m="$MODE" -v t="$t" -v r="$rep" -v n="$CITIES" \
			'$1 == m && $2 == t && $5 == r && $4 == n { print $7 }' "$OUT")
		if [ "$d" != "$REF" ]; then
			echo "MISMATCH: $MODE threads=$t rep=$rep found $d, reference $REF" >&2
			exit 2
		fi
	done
done
echo "done: $OUT"
echo "next: $DIR/bench/summarize.sh $OUT"

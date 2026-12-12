#!/usr/bin/env bash
# Usage: bench/summarize.sh <results.csv>
# Writes <results>.dat for gnuplot (bench/plot.gp) and prints it.
# Per thread count: median of the times (value kept), min and max (spread).
# Reference: median time of the direct (sequential) runs.
#   speedup     = ref / median        (and ref / max, ref / min for the bars)
#   efficiency  = speedup / threads
# Only uses sort and awk (POSIX), so it also runs on the Xeon Phi.
set -euo pipefail
[ $# -eq 1 ] || { echo "Usage: $0 <results.csv>" >&2; exit 1; }
CSV=$1
DAT=${CSV%.csv}.dat

# lines sorted by mode, threads, time: the median is the middle one
tail -n +2 "$CSV" | sort -t, -k1,1 -k2,2n -k6,6g | awk -F, '
function flush() {
	if (cnt == 0) return
	if (cnt % 2) med = v[(cnt + 1) / 2]
	else med = (v[cnt / 2] + v[cnt / 2 + 1]) / 2
	key[++nk] = mode SUBSEP thr
	M[nk] = mode; T[nk] = thr; MED[nk] = med; MIN[nk] = v[1]; MAX[nk] = v[cnt]; N[nk] = cnt
	cnt = 0
}
{
	if ($1 != mode || $2 != thr) { flush(); mode = $1; thr = $2 }
	v[++cnt] = $6
}
END {
	flush()
	ref = -1
	for (i = 1; i <= nk; i++) if (M[i] == "direct") { ref = MED[i]; nref = N[i] }
	if (ref < 0) { print "no direct (reference) runs in the CSV" > "/dev/stderr"; exit 1 }
	printf "# reference (direct, median of %d): %.6f s\n", nref, ref
	printf "# threads  runs  t_median  t_min  t_max  speedup  sp_low  sp_high  efficiency  eff_low  eff_high\n"
	for (i = 1; i <= nk; i++) {
		if (M[i] == "direct") continue
		sp = ref / MED[i]; lo = ref / MAX[i]; hi = ref / MIN[i]
		printf "%d %d %.6f %.6f %.6f %.4f %.4f %.4f %.4f %.4f %.4f\n", T[i], N[i], MED[i], MIN[i], MAX[i], \
			sp, lo, hi, sp / T[i], lo / T[i], hi / T[i]
	}
}' > "$DAT"
cat "$DAT"
echo "written: $DAT"
echo "graphs:  gnuplot -e \"base='${CSV%.csv}'\" $(dirname "$0")/plot.gp"

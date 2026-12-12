# Usage: gnuplot -e "base='results/steal-n17-c8'" bench/plot.gp
# Reads <base>.dat (from bench/summarize.sh), writes <base>-speedup.pdf and
# <base>-efficiency.pdf. Linear axes, median with min-max bars, and the
# ideal speedup line (speedup = threads), as the README asks.
if (!exists("base")) base = "results/steal"
dat = base.".dat"

stats dat using 1 nooutput
tmax = STATS_max

set terminal pdfcairo enhanced font "Helvetica,11" size 16cm,11cm
set grid
set key top left
set xlabel "threads"
set xrange [0:tmax * 1.03]

set output base."-speedup.pdf"
set title "Speedup (median of the runs, bars: min-max)"
set ylabel "speedup"
set yrange [0:*]
plot x title "ideal speedup" with lines dashtype 2 lc rgb "#888888", \
     dat using 1:6:7:8 title "measured" with yerrorlines lw 2 pt 7 ps 0.5 lc rgb "#1f77b4"

set output base."-efficiency.pdf"
set title "Efficiency = speedup / threads (median, bars: min-max)"
set ylabel "efficiency"
set yrange [0:*]
plot 1 title "ideal efficiency" with lines dashtype 2 lc rgb "#888888", \
     dat using 1:9:10:11 title "measured" with yerrorlines lw 2 pt 7 ps 0.5 lc rgb "#1f77b4"

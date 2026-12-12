# Changes from the provided code

The base is the provided code in `tsptask-v4/` (Init commit). Our work is in
`test-implem/`. These files are unchanged: `tspgraph.hpp`, `tsp.cpp`,
`tspprint.cpp`, `intvecsort.cpp`, `intvecsorttask.hpp`, `dj11.tsp`.

Measurements below were taken on a laptop (AMD Ryzen AI 9 HX PRO 470,
12 cores / 24 threads), not on the Xeon Phi.

## 1. `task.hpp`: timer

- The timer uses `std::chrono::steady_clock` instead of
  `high_resolution_clock`: the README requires a monotonic clock.

## 2. `tsptask.hpp`: made safe for threads

### Task allocator (`TSPAllocator`)

- Base: one shared free list, marked "does not work with multiple threads".
- Now: one free list per thread (`thread_local`), so no lock and no ABA
  problem. A task freed by a thread goes to that thread's list. Each list is
  deleted when its thread ends.

### Bound and result

- Base: one shared `TSPPath _shortest`, read and written by `solve()`.
- Now:
  - `_bound`: an `atomic<int>`, the only variable shared during the run. It
    holds just the best **distance**, and is lowered with a CAS loop in
    `improve()`.
  - `_local`: the best **path** of each thread (`thread_local`), never shared.
  - `publish_local()`: at the end, a worker whose path has the final distance
    writes it to `_shortest`. Any shortest path is correct, but a path is many
    words, so two threads writing at once could mix two tours: the first to
    claim the `_written` flag writes, the others skip (no lock, no waiting).
  - `result()` still works for the sequential runner.

### Leaf counting (detects the end of a parallel run)

- `TSPCount`: a 128-bit counter, since 31! does not fit in 64 bits.
- `tspFactorial`: factorials 0! to 32!, computed at compile time
  (`constexpr`), so each use is one memory read.
- Each thread counts in `_counted` the leaves it explored or pruned. Pruning a
  path of s cities counts (N-s)! leaves. When the total reaches (N-1)!, all
  the work is done.
- `_accounted` prevents counting leaves twice when `split()` already pruned
  every child.
- `split()` and `solve()` prune against `bound()` and count as they go.

## 3. `paralleltask.hpp` (new): shared by both parallel runners

- **`TaskNode`**: wraps a task, links it to its parent, and holds `pending`,
  the number of unfinished children. The last child to finish merges the
  parent (`finishNode`).
- **`NodePool`**: each thread reuses finished nodes from its own free list;
  the pools are freed after the join.
  - Replaced an arena that kept every node until the end of the run: about
    19 GB at 14 cities, cutoff 5 (killed by the system), now about 4.5 MB.
- **`runNode`**: runs `split()` and pushes the children, or runs `solve()`.
  - Children are pushed in reverse order, so the search tries cities in the
    same order as the sequential version. Speedup with 1 thread (16 cities,
    cutoff 8): 0.73 before, 0.97 after.
- **`LeafCounters`**: each thread publishes its leaf count on its own cache
  line; an idle thread adds them up to know if the run is finished.
- **`CpuPinning`**: pins thread *i* to the *i*-th allowed CPU. Disabled with
  `TSP_PIN=0`.
- **`LockFreeTaskStack`**: one Treiber stack shared by all threads.
  - Its head is a (pointer, counter) pair swapped with a 16-byte CAS
    (`cmpxchg16b`), so reusing nodes cannot cause ABA (it crashed before
    this fix).
- **`ParallelTaskRunner`**: the thread pool on that shared stack (`stack` mode).

## 4. `workstealing.hpp` (new)

- **`ChaseLevDeque`**: lock-free work-stealing deque (Chase & Lev, with the
  memory orders of Lê et al., PPoPP 2013). Grows when full; 64-bit indices
  avoid ABA.
- **`WorkStealingTaskRunner`** (`steal` mode, the default): one deque per
  thread. A thread works on the newest tasks of its own deque; an idle thread
  steals the oldest task of a random other thread. Reports the number of
  successful steals.

## 5. `tsp_par.cpp` (new): test program

```
tsp_par <file.tsp> <cities> <threads> <cutoff> [steal|stack|direct] [noref]
```

- Default: runs the sequential version, then the parallel one, and checks
  that both find the same distance, plus the leaf count.
- `direct`: sequential only. `noref`: parallel only (for benchmarks, where
  the sequential reference is measured separately).
- Every run ends with a `RESULT ...` line for scripts.

## 6. Build and tools

- **`Makefile`**: new `tsp_par` target with `-mcx16 -pthread`.
- **`bench/`**:
  - `bench.sh`: the README protocol (sequential reference 3 times, then 1,
    16, 32, ... 256 threads, 3 runs each), checks every distance, writes a
    CSV, resumes if interrupted.
  - `summarize.sh`: median, min-max, speedup and efficiency (only `sort` and
    `awk`).
  - `plot.gp`: speedup and efficiency graphs in PDF, with the ideal line.
- **`.gitignore`**: build outputs, crash dumps, logs, editor files.
- **`presentation/`**: Slidev slides for the presentation.
- Outside `test-implem/`: `atomic.cpp` and `tspcc/tspfile.hpp` each gained a
  missing `#include` so they compile.

## Laptop results (16 cities, cutoff 8, median of 3 runs)

Sequential reference: 18.27 s.

| Threads | 1 | 4 | 8 | 12 | 16 | 20 | 24 |
|---|---|---|---|---|---|---|---|
| Speedup | 0.97 | 3.24 | 4.81 | 5.40 | 4.66 | 5.17 | 5.94 |

The laptop clock drops from 5.0 GHz (one busy core) to 2.8 GHz (24 busy
threads), which caps the speedup around 8x on this machine.

## Still open

1. `tspcc/dj38.tsp` says `DIMENSION: 8`: it fails beyond 8 cities until the
   line is changed to 38.
2. README rules to check with the teacher:
   - "each thread takes its tasks from the shared structure, and nowhere
     else": in `steal` mode, the structure is the set of deques.
   - "the shared structure must help detect termination": `LeafCounters`
     does it, separately from the structure.
3. One bound per thread vs one global bound: the README asks for this
   comparison; the per-thread mode does not exist yet.
4. Not run yet: ThreadSanitizer (not installed), `plot.gp` (gnuplot not
   installed), and every measurement on the Xeon Phi.
5. Possible optimizations:
   - end detection with one `done` flag set when the root is merged, instead
     of adding all the counters;
   - a good initial bound (nearest-neighbour tour) for all threads;
   - splitting only when another thread needs work;
   - backoff instead of `yield()` for idle threads;
   - in `stack` mode, pushing all the children with one CAS.

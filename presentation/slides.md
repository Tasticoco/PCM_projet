---
theme: default
title: Parallel TSP — lock-free work stealing
info: PCM project — presentation of the results
class: text-center
transition: slide-left
mdc: true
---

# Parallel TSP

## Lock-free work stealing on the Xeon Phi

Vincent Andrey · Arthur Junod · PCM · 14 December 2026

<!--
No TSP / base code recap: everyone presents the same project.
Go straight to what we built and the number.
-->

---

# In one slide

- C++ `std::thread`, no locks: tasks shared through lock-free structures
- Final runner: **one Chase-Lev deque per thread + work stealing**
- Bound: **one global atomic distance**, the best **path stays local** to each thread
- End of the run: every leaf of the search tree is counted

<br>

### Headline

Speedup **≈ 91×** with **256 threads** on the Xeon Phi
(sequential reference: **19.8 min**, **17 cities** of dj38, cutoff **10**)

<!--
91x = 1187.41 s / 12.98 s: median of 3 runs of the full benchmark
(test-implem/results/steal-n17-c10.dat). The cutoff sweep gave 97x at
cutoff 10: same setting, run-to-run variation.
-->

---

# Final design: the runner

```mermaid {scale: 0.8}
flowchart LR
  T0["thread 0 · busy"] <-->|"push / pop newest"| D0[["deque 0: oldest ··· newest"]]
  T1["thread 1 · idle"] <-->|"nothing to pop"| D1[["deque 1: empty"]]
  T2["thread 2 · busy"] <-->|"push / pop newest"| D2[["deque 2: oldest ··· newest"]]
  T1 -.->|"steal oldest (random victim)"| D0
```

- A thread pushes the sub-tasks it creates **in its own deque**, and takes the newest one: depth first, few tasks in memory
- An idle thread **steals the oldest task** of a random thread: closest to the root, so the biggest
- Chase-Lev deque: lock-free, grows when full, 64-bit indices (no ABA)

---

# Final design: the task tree

<div grid="~ cols-2 gap-6">
<div>

Each task is wrapped in a `TaskNode`:

- `parent`: the node that created it
- `pending`: sub-tasks not finished yet
- the **last child to finish merges the parent**, then goes up the tree
- finished nodes go back to a **per-thread pool** and are reused

</div>
<div>

```cpp
inline void finishNode(TaskNode* n, NodePool& pool) {
  for (;;) {
    TaskNode* p = n->parent;
    if (p == nullptr) return;   // root merged
    bool last = p->pending.fetch_sub(1,
        std::memory_order_acq_rel) == 1;
    pool.put(n);                // reused later
    if (!last) return;
    p->merge(&p->coll);         // one thread only
    n = p;
  }
}
```

</div>
</div>

---

# Final design: bound and result

<div grid="~ cols-2 gap-6">
<div>

- **Shared:** `_bound`, an `atomic<int>`, only the **distance**, used by everyone to prune
- **Local:** `_local`, the best **path** of each thread (`thread_local`)
- **At the end:** a thread whose path has the final distance writes it to the result

Any shortest path is a correct answer, but a path is ~150 bytes: two threads writing at once could **mix two tours**. The first to claim a flag writes, the others skip (no waiting).

</div>
<div>

```cpp
static void improve(const TSPPath& p) {
  int d = p.distance();
  int cur = _bound.load(relaxed);
  while (d < cur)
    if (_bound.compare_exchange_weak(cur, d)) {
      _local = p;      // path stays local
      return;
    }
}

static void publish_local() {   // end of a worker
  if (_local.distance() != _bound.load()) return;
  if (_written.exchange(true)) return;
  _shortest = _local;
}
```

<!--
Memory orders simplified on the slide: the code uses relaxed
everywhere here (join() synchronizes the final read).
-->

</div>
</div>

---

# Final design: detecting the end

- The problem has **(N-1)!** leaves (complete tours)
- Each thread counts the leaves it **explored or pruned**: pruning a path of *s* cities counts **(N-s)!** leaves
- Each thread publishes its counter (one cache line per thread); an idle thread adds them up
- When the sum reaches (N-1)!, every thread stops

<br>

- 31! does not fit in 64 bits: **128-bit** counters
- Factorials: a table computed **at compile time** (`constexpr`), one memory read each
- After the join: the sum must be **exactly** (N-1)!, otherwise error

---
layout: section
---

# What we tried, and what broke

Symptom → cause → fix → measure

---

# 1. One shared stack does not scale

First runner: **one Treiber stack** shared by all threads

| 24 threads (laptop) | 13 cities, cutoff 5 | 14 cities, cutoff 6 |
|---|---|---|
| Shared stack | ~3× **slower** than sequential | 2.4× **slower** |
| Work stealing | **8.3×** faster | **8.7×** faster |

- **Cause:** every push and pop of every thread is a CAS on **the same head**
- **Fix:** one deque per thread; a thread only touches another's deque when it has nothing to do

---

# 2. 19 GB, and the terminal died with it

- **Symptom:** at 14 cities the program was killed (out of memory), and took the whole terminal down
- **Cause:** every `TaskNode` was kept until the end of the run
  - 14 cities, cutoff 5: up to 13!/5! ≈ **52 million** nodes at the deepest level, **576 bytes** each
- **Fix:** a finished node goes back to a **per-thread pool** and is reused
  - pools freed after the join, never during the run

| 14 cities, cutoff 5 | Before | After |
|---|---|---|
| Memory | ~19 GB, killed | **4.5 MB** |

---

# 3. Reusing nodes: the ABA crash

Once nodes were reused, the **shared stack** crashed (segfault).

```mermaid {scale: 0.7}
flowchart LR
  subgraph S1["1 · A reads head = X, next = Y, then is delayed"]
    direction TB
    H1([head]) --> X1[X] --> Y1[Y] --> Z1[Z]
  end
  subgraph S2["2 · others pop X and Y; X is reused, pushed again"]
    direction TB
    H2([head]) --> X2[X] --> Z2[Z]
    Y2[Y · used by another thread]
  end
  subgraph S3["3 · A: CAS head X → Y succeeds"]
    direction TB
    H3([head]) --> Y3[Y · not in the stack]
    Z3[Z · lost]
  end
  S1 ==> S2 ==> S3
```

**Fix:** the head is a **(pointer, counter)** pair, swapped with a **16-byte CAS** (`cmpxchg16b`, `-mcx16`)
- every successful CAS increments the counter, so A's CAS fails
- `next` became atomic: a late `pop()` may read it while the node is reused

---

# 4. One thread, 27% slower than sequential

- **Symptom:** 16 cities, 1 thread: speedup **0.73**
- **Not** the overhead of the tasks: the **search order**
  - the deque returns the **last** child pushed, so cities were tried in reverse order
  - the sequential version tries 1, 2, 3, … first, and finds a good tour early on this data → it prunes more
- **Fix:** push the children in reverse order

| 16 cities, cutoff 8 (laptop) | 1 thread | 4 threads | 8 threads |
|---|---|---|---|
| Before | 0.73 | 2.38 | 3.61 |
| After | **0.97** | **3.24** | **4.81** |

---
layout: section
---

# Results on the Xeon Phi

---

# Protocol

- Machine: **Xeon Phi 7230**, **64 cores × 4 threads = 256**, 1.3 GHz (1.0–1.5)
- Instance: **dj38**, first **17** cities, sequential (`DirectTaskRunner`) **19.8 min**
  - above the 10–15 min asked: 16 cities takes 4 min, 17 the next size up
- Same binary for every run, `-O3 -march=native`
- Threads: 1, then 16, 32, … 256
- **3 runs** per point: median, bars = min–max
- Time: `steady_clock`, from the creation of the threads to the end of the solve
- Every run checked against the sequential distance

---

# Speedup

<div grid="~ cols-[3fr_1fr] gap-4" class="items-center">

<img src="/speedup.svg" class="w-full" />

<div>

17 cities, cutoff 10

- **64 threads: 48×**
- **256 threads: 91×**
- 19.8 min → **13 s**
- Every run: distance 3249

</div>
</div>

<!--
Sequential reference measured apart (direct, median of 3): 1187 s.
Almost linear up to 64 threads, then it still grows but slowly.
Raw data: test-implem/results/steal-n17-c10.csv
-->

---

# Efficiency

<div grid="~ cols-[3fr_2fr] gap-4" class="items-center">

<img src="/efficiency.svg" class="w-full" />

<div>

Efficiency = speedup / threads

- **1 thread: 1.00**: the runner costs nothing on top of the sequential code
- **16 → 64: 0.64 → 0.75**: one thread per core, it gets *better*
- **> 64: falls to 0.36**: only 64 cores, up to 4 threads share each one
- Time still goes down: 24.7 s → 13 s

</div>
</div>

<!--
Phi 7230 (lscpu): 64 cores x 4 hardware threads = 256, L2 shared by 2 cores.
Up to 64 each thread has its own core. Above, the 4 threads of a core share
its pipeline and caches: a 2nd thread on a core is not a 2nd core, so dividing
by the thread count makes efficiency fall, even if the core is better used.
Why 64 is better than 16 (hypothesis, not measured): more threads explore
more branches at the same time, so a good tour is found sooner and more of
the tree is pruned: the total work goes down.
-->

---

---

# Choosing the cutoff

Xeon Phi, 17 cities, **256 threads**, median of 3 runs (sequential: 1186 s)

| Cutoff | 8 | 9 | **10** | 11 | 12 | 13 |
|---|---|---|---|---|---|---|
| Time (s) | 13.3 | 12.8 | **12.2** | 12.4 | 19.0 | 49.1 |
| Speedup | 89 | 93 | **97** | 96 | 63 | 24 |
| Tasks (max, before pruning) | 519 M | 58 M | 5.8 M | 524 k | 44 k | 3.4 k |

- **9 to 11:** the same within the spread between runs, 10 has the best median
- **8:** many more, smaller tasks: splitting and stealing cost more
- **12–13:** too few tasks of very uneven size (pruning): at the end, a few threads work and the others wait

<!--
Tasks = 16!/c!, the number of paths at the split depth, before pruning.
Rule of thumb: many more tasks than threads, but each task big enough.
Raw runs: cutoff17.out (RESULTS_PHI.md).
-->

---

---

# Why the results vary

- **Pruning depends on timing:** the sooner a good tour is found, the less work is left
  - a lucky run can do *less* work than the sequential one
- Which thread steals what is different on every run
- **Pinning** (thread *i* on CPU *i*): TODO Phi measurement
  - on the laptop, pinned was *slower* at 24 threads (2.97–3.21 s vs 2.66–2.73 s): other programs share the cores

---

# On the laptop

| Threads | 1 | 4 | 8 | 12 | 16 | 20 | 24 |
|---|---|---|---|---|---|---|---|
| Speedup | 0.97 | 3.24 | 4.81 | 5.40 | 4.66 | 5.17 | 5.94 |

16 cities, cutoff 8, median of 3 runs

- One busy core: **5.0 GHz**; 24 busy threads: **2.8 GHz**
- So with 12 physical cores, about **8×** is the ceiling there
- The Phi's clock can only move between **1.0 and 1.5 GHz** (`lscpu`)

<!-- Backup slide: use it only if the Phi numbers are missing. -->

---

# Next step: start with a good bound

<div grid="~ cols-2 gap-8">
<div>

**Today:** `_bound` starts at `INT_MAX`
- until a first tour is found, **nobody prunes**
- threads that stole tasks far from the first branches explore bad paths for a while

**Idea:** compute a tour **before** the search; its length is the initial bound
- every thread prunes from its first node
- still exact: it only cuts paths that cannot beat a known tour

</div>
<div>

**On our 17 cities:**

| Tour | Length | vs optimum |
|---|---|---|
| Nearest neighbour | 3627 | +11.6 % |
| + 2-opt | 3416 | +5.1 % |
| Optimum | 3249 | |

- Cost: microseconds (O(N²))
- Same bound for the sequential run: fair speedup
- The heuristic tour is the initial result
- To measure: nodes visited, with and without

</div>
</div>

<!--
Hint that it matters: on the laptop, 24 threads used 60 s of CPU for
18 s of sequential work. The clock drop (5.0 -> 2.8 GHz) explains ~1.8x,
the rest is SMT sharing, idle threads looking for work, and extra work
from weaker pruning (not measured separately yet).
-->

---
layout: center
class: text-center
---

# Thank you

Questions?

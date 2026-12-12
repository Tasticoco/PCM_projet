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

TODO: names · PCM · 14 December 2026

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

Speedup **TODO×** with **TODO threads** on the Xeon Phi
(sequential reference: **TODO min**, **TODO cities**, cutoff **TODO**)

---

# Final design: the runner

```mermaid {scale: 0.8}
flowchart LR
  subgraph T0[thread 0]
    D0[(deque 0)]
  end
  subgraph T1[thread 1]
    D1[(deque 1)]
  end
  subgraph Tn[thread n]
    Dn[(deque n)]
  end
  T0 -- "push / pop (newest)" --> D0
  T1 -- "steal (oldest)" --> D0
  Tn -- "steal (oldest)" --> D1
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

Any shortest path is a correct answer, but a path is ~33 words: two threads writing at once could **mix two tours**. The first to claim a flag writes, the others skip (no waiting).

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

1. Thread A reads head = **X**, next = Y, and is delayed
2. The others pop X, pop Y, finish X; X is **reused** and pushed again: head = **X**
3. A's CAS(head: X → Y) **succeeds**, but Y is no longer in the stack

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

- Instance: **TODO** (first **TODO** cities), sequential (`DirectTaskRunner`) ≈ **TODO min**
- Same binary for every run, `-O3`
- Threads: 1, then 16, 32, … 256
- **3 runs** per point: median, bars = min–max
- Time: `steady_clock`, from the creation of the threads to the end of the solve
- Every run checked against the sequential distance

---

# Speedup

TODO: graph from `bench/plot.gp`

<!--
Slidev can't show a PDF: export a PNG too
(set terminal pngcairo in plot.gp), put it in presentation/public/,
then: <img src="/speedup.png" class="h-90 mx-auto" />
-->

---

# Efficiency

TODO: graph from `bench/plot.gp`

---

# Choosing the cutoff

Splitting too deep costs more than solving: measured, not guessed.

| 16 cities, 24 threads (laptop) | cutoff 6 | cutoff 8 | cutoff 10 | cutoff 12 |
|---|---|---|---|---|
| Speedup | 6.9 | **8.2** | 6.4 | 5.9 |

TODO: same sweep on the Phi with 256 threads

<!--
These laptop numbers are from before the search-order fix.
Rule of thumb: many more tasks than threads, but each task big enough.
-->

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
- The Phi keeps the same clock under load

<!-- Backup slide: use it only if the Phi numbers are missing. -->

---

# Next steps

1. **Cheaper end detection:** the task tree already knows when the root is merged
   - one `done` flag instead of adding 256 counters
2. **Start with a good bound:** nearest-neighbour tour before the timer
   - stealing threads would prune from the start (same bound for the sequential run)
3. **Split only when someone needs work:** no cutoff to tune per thread count

TODO: measured after the presentation?

---

# Questions for you

1. Does **an array of per-thread deques** count as *the* shared structure?
   ("each thread takes its tasks from the shared structure, and nowhere else")
2. Our end detection uses **leaf counters**, not the structure itself: is that acceptable?

---
layout: center
class: text-center
---

# Thank you

Questions?

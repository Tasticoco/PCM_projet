#pragma once

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <pthread.h>
#include <sched.h>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "task.hpp"
#include "tsptask.hpp"

/*****************************************************************
  Parts shared by the parallel runners (stack, work stealing):
  LinkedTask, TaskNode, NodePool, LeafCounters, CpuPinning, runNode(), finishNode(),
  then LockFreeTaskStack and ParallelTaskRunner (shared Treiber stack).
 *****************************************************************/

/*****************************************************************
  LinkedTask: a Task with an intrusive link, so that the shared stack
  does not need to allocate a cell for each push.
 *****************************************************************/
class LinkedTask : public Task {
public:
	// atomic: a slow pop() may read it while the node is reused and pushed
	// again by another thread (its CAS then fails, see LockFreeTaskStack)
	std::atomic<LinkedTask*> next{nullptr};
};

/*****************************************************************
  TaskNode: wraps a task during a parallel run, and links it to its
  parent. It is also a Task, so it can be stored in a TaskCollection.
   - pending: number of sub-tasks not finished yet
   - coll: holds the sub-tasks created by split(), until merge()
 *****************************************************************/
struct TaskNode : public LinkedTask {
	static const int MAXC = TSPPath::MAX_GRAPH; // max number of sub-tasks
	Task* task;
	TaskNode* parent;
	std::atomic<int> pending;
	Task* kidTasks[MAXC];
	FixedTaskStack coll;

	TaskNode(Task* t, TaskNode* p) : task(t), parent(p), pending(0), coll(kidTasks, MAXC) {}
	void reuse(Task* t, TaskNode* p) {
		task = t;
		parent = p;
		pending.store(0, std::memory_order_relaxed);
		coll.clear();
	}
	int split(TaskCollection* c) override { return task->split(c); }
	void merge(TaskCollection* c) override { task->merge(c); }
	void solve() override { task->solve(); }
	void write(std::ostream& os) const override { task->write(os); }
};

/*****************************************************************
  NodePool: free list of TaskNodes, one per thread, owned by the runner.
  A finished node goes back to the pool of the thread that finished it,
  and is reused for the next split: only the nodes not finished yet use
  memory (keeping every node until the end of the run took ~20 GB with
  14 cities). Nodes are only deleted when the pool is destroyed, after
  the threads are joined, so a node is never freed while another thread
  may still read it (a stale pop() of the shared stack reads h->next).
 *****************************************************************/
class NodePool {
private:
	std::vector<TaskNode*> _free;
public:
	NodePool() = default;
	NodePool(const NodePool&) = delete;
	NodePool& operator=(const NodePool&) = delete;
	NodePool(NodePool&&) = default;
	~NodePool() {
		for (TaskNode* n : _free)
			delete n;
	}
	TaskNode* get(Task* t, TaskNode* p) {
		if (_free.empty())
			return new TaskNode(t, p);
		TaskNode* n = _free.back();
		_free.pop_back();
		n->reuse(t, p);
		return n;
	}
	void put(TaskNode* n) { _free.push_back(n); }
};

// The node n is finished: tell its parent, give n back to the pool, and
// merge the parent if n was its last sub-task. Loops up while parents are
// finished too. n can be reused at once: it is no longer in any
// collection (it was popped or stolen), its sub-tasks are all finished,
// and its task is freed by the parent's merge().
inline void finishNode(TaskNode* n, NodePool& pool) {
	for (;;) {
		TaskNode* p = n->parent;
		if (p == nullptr)
			return; // the root is merged (it is not from a pool)
		// acq_rel: the thread that gets 1 must see everything done by
		// the other children (release), and publishes its own.
		bool last = p->pending.fetch_sub(1, std::memory_order_acq_rel) == 1;
		pool.put(n);
		if (!last)
			return;
		p->merge(&p->coll); // only one thread gets here, after all children
		n = p;
	}
}

// Runs one node: split() then the sub-tasks go to dest, or solve() if it
// does not split. The sub-nodes come from pool, and go back to a pool in
// finishNode() when they are done.
inline void runNode(TaskNode* n, TaskCollection* dest, NodePool& pool) {
	int k = n->split(&n->coll);
	if (k == 0) {
		n->solve();
		finishNode(n, pool);
		return;
	}
	// all the nodes exist, and pending is set, before the first push
	n->pending.store(k, std::memory_order_relaxed);
	TaskNode* kids[TaskNode::MAXC];
	for (int i = 0; i < k; i++)
		kids[i] = pool.get(n->coll[i], n);
	// pushed in reverse: the owner pops the last one first, so it explores
	// the sub-tasks in the same order as the sequential solve() (city 1,
	// 2, 3...), and thieves steal from the other end (the last cities).
	for (int i = k - 1; i >= 0; i--)
		dest->push(kids[i]);
	// n must not be used anymore: another thread may merge it
}

/*****************************************************************
  LeafCounters: end of the run. The problem has (N-1)! leaves. Each
  thread counts the leaves it explored or pruned (TSPTask::counted()) in
  a private counter, and publishes it after each task. A thread that
  finds no work adds the published counters: when the sum is (N-1)!,
  everything is done.
 *****************************************************************/
class LeafCounters {
private:
	// Counter published by one thread (128 bits written by its owner as two
	// words, low word first). One cache line each: no false sharing.
	struct alignas(64) Slot {
		std::atomic<uint64_t> lo{0};
		std::atomic<uint64_t> hi{0};
	};
	int _n = 0;
	TSPCount _total = 0;
	std::unique_ptr<Slot[]> _slots;
public:
	void reset(int nthreads, TSPCount total) {
		_n = nthreads;
		_total = total;
		_slots.reset(new Slot[nthreads]);
	}

	// Owner thread only. release on hi: a reader that sees this hi also
	// sees this lo (or a later one).
	void publish(int id) {
		TSPCount c = TSPTask::counted();
		_slots[id].lo.store(static_cast<uint64_t>(c), std::memory_order_relaxed);
		_slots[id].hi.store(static_cast<uint64_t>(c >> 64), std::memory_order_release);
	}

	// Each published counter only grows and never exceeds the real count,
	// so the sum can only be too small, never too big:
	// sum == (N-1)! really means that all the leaves are dealt with.
	bool finished() const {
		TSPCount sum = 0;
		for (int i = 0; i < _n; i++) {
			uint64_t hi = _slots[i].hi.load(std::memory_order_acquire);
			uint64_t lo = _slots[i].lo.load(std::memory_order_relaxed);
			sum += (static_cast<TSPCount>(hi) << 64) | lo;
		}
		return sum == _total;
	}
};

/*****************************************************************
  CpuPinning: worker i runs only on the i-th CPU this process may use
  (so taskset and cgroups are respected), modulo their number. Linux
  numbers the first hardware thread of every core before the second
  ones (Xeon Phi: CPUs 0-63, then 64-127, ...; check with lscpu -e), so
  threads 0-63 get a core each before any core gets a second thread.
  Without pinning, the scheduler may move threads, or put two on one
  core while another is idle. Disabled with the environment TSP_PIN=0.
 *****************************************************************/
class CpuPinning {
private:
	std::vector<int> _cpus; // allowed CPUs, empty if pinning is disabled
public:
	CpuPinning() {
		const char* env = std::getenv("TSP_PIN");
		if (env != nullptr && std::string(env) == "0")
			return;
		cpu_set_t set;
		CPU_ZERO(&set);
		if (sched_getaffinity(0, sizeof set, &set) != 0)
			return;
		for (int c = 0; c < CPU_SETSIZE; c++)
			if (CPU_ISSET(c, &set))
				_cpus.push_back(c);
	}
	bool enabled() const { return !_cpus.empty(); }
	// called by the worker thread itself, before it starts working
	void pin(int i) const {
		if (_cpus.empty())
			return;
		cpu_set_t set;
		CPU_ZERO(&set);
		CPU_SET(_cpus[i % _cpus.size()], &set);
		pthread_setaffinity_np(pthread_self(), sizeof set, &set);
	}
};

// Check after the join: every leaf must have been counted exactly once.
inline void checkLeafCount(const std::vector<TSPCount>& counts, TSPCount total) {
	TSPCount sum = 0;
	for (TSPCount c : counts)
		sum += c;
	if (sum != total)
		throw std::runtime_error("path accounting error: counted " +
			tspCountToString(sum) + " instead of " + tspCountToString(total));
}

/*****************************************************************
  LockFreeTaskStack: Treiber stack, shared by all threads.
  Only push() and pop() are supported concurrently.
  pop() returns nullptr if the stack is empty (it never waits).
  The elements pushed must be LinkedTask objects, and must not be freed
  while the stack is in use (they may be reused: see NodePool).

  ABA: nodes are reused, so the head can go from A to B and back to A
  between the read and the CAS of a pop(), with a different A->next.
  The head is a (pointer, stamp) pair, and every successful CAS
  increments the stamp: a CAS made with an old head always fails.
  The pair is swapped with a 16-byte CAS (cmpxchg16b, compile with
  -mcx16). __sync builtins are full barriers: push() releases the
  content of the node, pop() acquires it.
 *****************************************************************/
class LockFreeTaskStack : public TaskCollection {
private:
	typedef unsigned __int128 Head; // low 64 bits: pointer, high: stamp
	alignas(16) Head _head = 0;

	static LinkedTask* ptr(Head h) { return reinterpret_cast<LinkedTask*>(static_cast<std::uintptr_t>(h)); }
	static std::uint64_t stamp(Head h) { return static_cast<std::uint64_t>(h >> 64); }
	static Head make(LinkedTask* p, std::uint64_t s) {
		return (static_cast<Head>(s) << 64) | reinterpret_cast<std::uintptr_t>(p);
	}
	// CAS: returns the value found (== expected if it succeeded)
	Head cas(Head expected, Head desired) {
		return __sync_val_compare_and_swap(&_head, expected, desired);
	}
	// atomic 16-byte read (a CAS that changes nothing)
	Head read() { return cas(0, 0); }
public:
	void push(Task* t) override {
		LinkedTask* n = static_cast<LinkedTask*>(t);
		Head h = read();
		for (;;) {
			n->next.store(ptr(h), std::memory_order_relaxed);
			Head found = cas(h, make(n, stamp(h) + 1));
			if (found == h)
				return;
			h = found;
		}
	}
	Task* pop() override {
		Head h = read();
		for (;;) {
			LinkedTask* top = ptr(h);
			if (top == nullptr)
				return nullptr;
			// may be stale if top was popped and reused meanwhile: then
			// the stamp has changed, and the CAS fails
			LinkedTask* next = top->next.load(std::memory_order_relaxed);
			Head found = cas(h, make(next, stamp(h) + 1));
			if (found == h)
				return top;
			h = found;
		}
	}
	// Not available with concurrent threads.
	int size() const override { throw std::logic_error("size() not supported"); }
	Task* operator[](int) override { throw std::logic_error("[] not supported"); }
	void clear() override { _head = 0; } // only when no thread runs
};

/*****************************************************************
  ParallelTaskRunner: pool of threads taking tasks from ONE shared
  LockFreeTaskStack. See runNode() / finishNode() / LeafCounters.
 *****************************************************************/
class ParallelTaskRunner : public TaskRunner {
private:
	int _nthreads;
	LockFreeTaskStack _stack;
	LeafCounters _counters;

	void worker(int id, NodePool& pool) {
		for (;;) {
			Task* t = _stack.pop();
			if (t != nullptr) {
				runNode(static_cast<TaskNode*>(t), &_stack, pool);
				_counters.publish(id);
				continue;
			}
			if (_counters.finished())
				return;
			std::this_thread::yield(); // nothing now, try again
		}
	}

	ParallelTaskRunner() = delete;
public:
	ParallelTaskRunner(int nthreads) : _nthreads(nthreads) {
		if (nthreads < 1)
			throw std::invalid_argument("need at least one thread");
	}

	virtual void run(Task* t) override {
		const TSPCount total = TSPTask::total_paths();
		_counters.reset(_nthreads, total);
		_stack.clear();
		TaskNode root(t, nullptr);
		_stack.push(&root);
		std::vector<NodePool> pools(_nthreads); // freed at the end of run()
		std::vector<TSPCount> counts(_nthreads, 0);
		std::vector<std::thread> threads;
		threads.reserve(_nthreads);
		const CpuPinning pinning;

		TaskRunner::startTimer();
		for (int i = 0; i < _nthreads; i++)
			threads.emplace_back([this, i, &pools, &counts, &pinning] {
				pinning.pin(i);
				worker(i, pools[i]);
				TSPTask::publish_local(); // writes the result if shortest
				counts[i] = TSPTask::counted();
			});
		for (std::thread& th : threads)
			th.join();
		TaskRunner::stopTimer();

		checkLeafCount(counts, total);
	}
};
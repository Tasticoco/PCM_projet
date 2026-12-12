#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <thread>
#include <vector>

#include "paralleltask.hpp"

/*****************************************************************
  ChaseLevDeque: work-stealing deque (Chase & Lev), with the memory
  orders of Le, Pop, Cohen, Zappa Nardelli, "Correct and efficient
  work-stealing for weak memory models" (PPoPP 2013).

  - ONE owner thread calls push() and pop() (bottom end, LIFO).
  - ANY other thread may call steal() (top end, oldest task).
  - pop() and steal() return nullptr if there is nothing (steal() also
    returns nullptr if it lost a race with another thread).
  - None of them ever waits.
  - The array grows when full. Old arrays are kept until the deque is
    destroyed (a thief may still be reading one): no reclamation problem.

  ABA: top and bottom are 64-bit indices that never go back, so the
  compare-and-swap on top cannot succeed by mistake.
 *****************************************************************/
class ChaseLevDeque : public TaskCollection {
private:
	struct Array {
		std::int64_t size; // power of two
		std::unique_ptr<std::atomic<Task*>[]> buf;
		explicit Array(std::int64_t n) : size(n), buf(new std::atomic<Task*>[n]()) {}
		Task* get(std::int64_t i) const {
			return buf[i & (size - 1)].load(std::memory_order_relaxed);
		}
		void put(std::int64_t i, Task* x) {
			buf[i & (size - 1)].store(x, std::memory_order_relaxed);
		}
	};

	// Order of the store that publishes a pushed task. The release fence
	// before it is enough (paper). ThreadSanitizer does not understand
	// fences, so under TSan the store itself is release, which gives the
	// same guarantee in a form that it can check.
#ifdef __SANITIZE_THREAD__
	static constexpr std::memory_order kPublish = std::memory_order_release;
#else
	static constexpr std::memory_order kPublish = std::memory_order_relaxed;
#endif

	// each index on its own cache line: thieves hammer top, owner uses bottom
	alignas(64) std::atomic<std::int64_t> _top{0};
	alignas(64) std::atomic<std::int64_t> _bottom{0};
	alignas(64) std::atomic<Array*> _array{nullptr};
	std::vector<std::unique_ptr<Array>> _arrays; // all the arrays, owner only

	// Owner only: copies the tasks [t, b) in an array twice as big.
	Array* grow(Array* old, std::int64_t b, std::int64_t t) {
		_arrays.emplace_back(new Array(old->size * 2));
		Array* bigger = _arrays.back().get();
		for (std::int64_t i = t; i < b; i++)
			bigger->put(i, old->get(i));
		_array.store(bigger, std::memory_order_release);
		return bigger;
	}

public:
	ChaseLevDeque(int capacity = 256) {
		std::int64_t n = 2;
		while (n < capacity)
			n *= 2;
		_arrays.emplace_back(new Array(n));
		_array.store(_arrays.back().get(), std::memory_order_relaxed);
	}

	// owner only
	void push(Task* x) override {
		std::int64_t b = _bottom.load(std::memory_order_relaxed);
		std::int64_t t = _top.load(std::memory_order_acquire);
		Array* a = _array.load(std::memory_order_relaxed);
		if (b - t > a->size - 1)
			a = grow(a, b, t);
		a->put(b, x);
		// the content of x (and the array slot) is visible to a thief
		// that reads the new bottom
		std::atomic_thread_fence(std::memory_order_release);
		_bottom.store(b + 1, kPublish);
	}

	// owner only
	Task* pop() override {
		std::int64_t b = _bottom.load(std::memory_order_relaxed) - 1;
		Array* a = _array.load(std::memory_order_relaxed);
		_bottom.store(b, std::memory_order_relaxed);
		// total order between this write of bottom and the read of top,
		// against the same pattern in steal()
		std::atomic_thread_fence(std::memory_order_seq_cst);
		std::int64_t t = _top.load(std::memory_order_relaxed);
		Task* x = nullptr;
		if (t <= b) {
			x = a->get(b);
			if (t == b) { // last task: race with the thieves
				if (!_top.compare_exchange_strong(t, t + 1,
						std::memory_order_seq_cst, std::memory_order_relaxed))
					x = nullptr; // a thief took it
				_bottom.store(b + 1, std::memory_order_relaxed);
			}
		} else { // empty
			_bottom.store(b + 1, std::memory_order_relaxed);
		}
		return x;
	}

	// any thread
	Task* steal() {
		std::int64_t t = _top.load(std::memory_order_acquire);
		std::atomic_thread_fence(std::memory_order_seq_cst);
		std::int64_t b = _bottom.load(std::memory_order_acquire);
		if (t >= b)
			return nullptr; // empty
		Array* a = _array.load(std::memory_order_acquire);
		Task* x = a->get(t);
		if (!_top.compare_exchange_strong(t, t + 1,
				std::memory_order_seq_cst, std::memory_order_relaxed))
			return nullptr; // lost the race, x is not ours
		return x;
	}

	// approximate when other threads run
	int size() const override {
		std::int64_t n = _bottom.load(std::memory_order_relaxed) - _top.load(std::memory_order_relaxed);
		return n > 0 ? static_cast<int>(n) : 0;
	}
	Task* operator[](int) override { throw std::logic_error("[] not supported"); }
	void clear() override { // only when no thread runs
		_top.store(0);
		_bottom.store(0);
	}
};

/*****************************************************************
  WorkStealingTaskRunner: one ChaseLevDeque per thread.
   - a thread pushes the sub-tasks it creates in its own deque, and takes
     its next task from the same end (depth first: few tasks in memory);
   - a thread with an empty deque steals from the other end of a random
     victim: the oldest tasks are the closest to the root, so the biggest;
   - the end of the run is detected as in ParallelTaskRunner (LeafCounters).
 *****************************************************************/
class WorkStealingTaskRunner : public TaskRunner {
private:
	int _nthreads;
	std::unique_ptr<ChaseLevDeque[]> _deques;
	LeafCounters _counters;
	long _steals;

	void worker(int id, NodePool& pool, long& steals) {
		ChaseLevDeque& mine = _deques[id];
		std::uint32_t rng = 2463534242u + 40503u * static_cast<std::uint32_t>(id);
		for (;;) {
			Task* t = mine.pop();
			for (int tries = 0; t == nullptr && tries < _nthreads; tries++) {
				rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; // xorshift
				int victim = static_cast<int>(rng % static_cast<std::uint32_t>(_nthreads));
				if (victim == id) continue;
				t = _deques[victim].steal();
				if (t != nullptr) steals ++;
			}
			if (t != nullptr) {
				runNode(static_cast<TaskNode*>(t), &mine, pool);
				_counters.publish(id);
				continue;
			}
			if (_counters.finished())
				return;
			std::this_thread::yield();
		}
	}

	WorkStealingTaskRunner() = delete;
public:
	WorkStealingTaskRunner(int nthreads) : _nthreads(nthreads), _steals(0) {
		if (nthreads < 1)
			throw std::invalid_argument("need at least one thread");
	}

	long steals() const { return _steals; } // successful steals in the last run

	virtual void run(Task* t) override {
		const TSPCount total = TSPTask::total_paths();
		_counters.reset(_nthreads, total);
		_deques.reset(new ChaseLevDeque[_nthreads]);
		TaskNode root(t, nullptr);
		_deques[0].push(&root); // before the threads start
		std::vector<NodePool> pools(_nthreads); // freed at the end of run()
		std::vector<TSPCount> counts(_nthreads, 0);
		std::vector<long> steals(_nthreads, 0);
		std::vector<std::thread> threads;
		threads.reserve(_nthreads);
		const CpuPinning pinning;

		TaskRunner::startTimer();
		for (int i = 0; i < _nthreads; i++)
			threads.emplace_back([this, i, &pools, &counts, &steals, &pinning] {
				pinning.pin(i);
				worker(i, pools[i], steals[i]);
				TSPTask::publish_local(); // writes the result if shortest
				counts[i] = TSPTask::counted();
			});
		for (std::thread& th : threads)
			th.join();
		TaskRunner::stopTimer();

		_steals = 0;
		for (long s : steals)
			_steals += s;
		checkLeafCount(counts, total);
	}
};
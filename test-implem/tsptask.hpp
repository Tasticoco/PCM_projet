#pragma once

#include <atomic>
#include <climits>
#include <cstdint>
#include <string>
#include <iostream>
#include <stdexcept>
#include <vector>

#include "tspgraph.hpp"
#include "task.hpp"

// NOTE: this header uses C++17 inline variables.

/*****************************************************************
  TSPPath class, used in TSPTask
  Should call (static) TSPPath::setup() using a TSPGraph before
  creating TSPPath objects.
  Methods:
    maximise() sets the distance of path to maximum possible
    size() gets the number of nodes in path
    full() gets the size of a path with all nodes (== graph size)
    distance() gets the distance of the path
    contains(i) determines if path contains the node i
    tail() gets node in path tail
    push(node) adds node (and respective distance) to path tail
    pop() drops node ad path tail
 *****************************************************************/

class TSPSet {
public:
	TSPSet(): _bits(0) {}
	void reset() { _bits = 0; }
	void set(int node) { _bits |= (uint64_t(1) << node); }
	void reset(int node) { _bits &= ~(uint64_t(1) << node); }
	bool test(int node) const { return (_bits & (uint64_t(1) << node)) != 0; }
private:
	uint64_t _bits;
};

class TSPPath {
public:
	static const int FIRST_NODE = 0;
	static const int MAX_GRAPH = 32;
private:
	static inline TSPGraph* _graph = nullptr;
	// one extra slot: a full path gets FIRST_NODE pushed again at the end
	int _node[MAX_GRAPH + 1];
	int _size;
	int _distance;
	TSPSet _contents;
public:
	static void setup(TSPGraph *graph) {
		if (graph == nullptr)
			throw std::runtime_error("Null graph.");
		if (graph->size() > MAX_GRAPH)
			throw std::runtime_error("Graph bigger than MAX_GRAPH");
		_graph = graph;
	}
	static int full() { // the size of a full path
		if (_graph == nullptr)
			throw std::runtime_error("TSPPath::setup() not called.");
		return _graph->size();
	}

	TSPPath() {
		_node[0] = FIRST_NODE;
		_size = 1;
		_distance = 0;
		_contents.reset();
		_contents.set(FIRST_NODE);
	}

	void maximise() { _distance = INT_MAX; }
	int size() const { return _size; }
	int distance() const { return _distance; }
	bool contains(int i) const { return _contents.test(i); }
	int tail() const { return _node[_size-1]; }

	void push(int node) {
		if (node < 0 || node >= _graph->size())
			throw std::runtime_error("Node outside graph.");
		_distance += _graph->distance(tail(), node);
		_contents.set(node);
		_node[_size ++] = node;
	}

	void pop() {
		if (_size < 2)
			throw std::runtime_error("Empty path to pop().");
		_size --;
		int oldtail = _node[_size];
		int newtail = _node[_size-1];
		if (oldtail != FIRST_NODE)
			_contents.reset(oldtail);
		_distance -= _graph->distance(newtail, oldtail);
	}

	void write(std::ostream& os) const {
		os << "{" << _distance << ": ";
		for (int i=0; i<_size; i++) {
			if (i) os << ", ";
			os << _node[i];
		}
		os << "}";
	}
};

inline std::ostream& operator<<(std::ostream& os, const TSPPath& t) {
	t.write(os);
	return os;
}

/*****************************************************************
  Counting of the paths, used to detect the end of a parallel run.
  A path with s nodes has (N-s)! full paths ("leaves") below it, so the
  whole problem has (N-1)! leaves (the first node is fixed).
  With N up to 32, 31! does not fit in 64 bits: 128 bits are needed
  (GCC extension), and the factorials are precomputed at compile time.
 *****************************************************************/
__extension__ typedef unsigned __int128 TSPCount;

struct TSPFactorial {
	static constexpr int MAX = TSPPath::MAX_GRAPH;
	TSPCount f[MAX + 1];
	constexpr TSPFactorial() : f() {
		f[0] = 1;
		for (int i = 1; i <= MAX; i++)
			f[i] = f[i-1] * i;
	}
	constexpr TSPCount operator[](int i) const { return f[i]; }
};
inline constexpr TSPFactorial tspFactorial{};

inline std::string tspCountToString(TSPCount v) {
	if (v == 0) return "0";
	std::string s;
	while (v != 0) {
		s.insert(s.begin(), static_cast<char>('0' + static_cast<int>(v % 10)));
		v /= 10;
	}
	return s;
}

class TSPTask;

// Reuses TSPTask objects instead of new/delete.
// Member functions are defined after TSPTask, which is incomplete here.
class TSPAllocator {
public:
	TSPAllocator() = default;
	TSPAllocator(const TSPAllocator&) = delete;
	TSPAllocator& operator=(const TSPAllocator&) = delete;

	// Thread-safe because each thread has its own free list: no sharing,
	// so no lock and no ABA. A task freed by a thread goes to that
	// thread's list, whoever allocated it.
	TSPTask* reusealloc(TSPTask* task, int node);
	void reusefree(TSPTask* task);
private:
	struct FreeList {
		std::vector<TSPTask*> tasks;
		~FreeList(); // deletes what is left when the thread ends
	};
	static inline thread_local FreeList _free_list;
};

// single shared instance (one definition across all translation units)
inline TSPAllocator tspAllocator;


/*****************************************************************
  TSPTask class, extends Task
  Should call (static) TSPPath::setup() using a TSPGraph before
  creating TSPPath objects.
  Methods:
    reusealloc()/reusefree() replace new/delete (reuse tasks)
    cutoff(c) sets a cutoff size (from the end of a full path)
    result() gets the result after solve() or merge()
    publish_local() (parallel runners: each worker at its end) writes the
      thread's path to the result if it is a shortest one
    reset_result() forgets the best path (shared by all tasks), call it
      before running the same problem again

  Bound and result (one global distance, one local path per thread):
    - _bound: the only shared variable while the threads run. It holds
      just the best DISTANCE, used by every thread to prune.
    - _local: the best PATH found by each thread, never shared.
    - at the end, a thread whose _local has the final _bound distance
      writes it to _shortest. Any of them is a correct answer, so it does
      not matter which one; but a path is many words, so two threads
      writing at the same time could mix their paths: the first one to
      claim _written writes, the others skip (lock-free, no waiting).
 *****************************************************************/

class TSPTask : public Task {

private:
	// Best distance known by all threads (only used to prune).
	static inline std::atomic<int> _bound{INT_MAX};
	// Number of leaves already dealt with (explored or pruned) by this
	// thread. Not shared: the runner publishes it.
	static inline thread_local TSPCount _counted = 0;
	// Best path found by each thread (no sharing while running).
	static inline thread_local TSPPath _local = [] { TSPPath s; s.maximise(); return s; }();
	// Final result: written once, by the first worker that claims
	// _written (see publish_local()), read by the main thread after join().
	static inline TSPPath _shortest = [] { TSPPath s; s.maximise(); return s; }();
	static inline std::atomic<bool> _written{false};

	// Lowers _bound to p.distance() if it is better (CAS loop). The thread
	// that lowers it keeps the path in its own _local.
	static void improve(const TSPPath& p) {
		int d = p.distance();
		int cur = _bound.load(std::memory_order_relaxed);
		while (d < cur) {
			if (_bound.compare_exchange_weak(cur, d,
					std::memory_order_relaxed, std::memory_order_relaxed)) {
				_local = p;
				return;
			}
		}
	}
	static int bound() { return _bound.load(std::memory_order_relaxed); }

	TSPPath _path;
	int _cutoff_size;
	// true if split() pruned all the children: their leaves are already
	// counted, so solve() must do nothing (and not count them twice).
	bool _accounted;
public:
	TSPTask() { _cutoff_size = TSPPath::full(); _accounted = false; }
	~TSPTask() override = default;

	void reuse(TSPTask* task, int node) {
		_path = task->_path;
		_cutoff_size = task->_cutoff_size;
		_accounted = false;
		_path.push(node);
	}

	// cutoff set, expressed as a distance from full path
	void cutoff(int c) { _cutoff_size = TSPPath::full() - c; }
	// Result of a sequential run (the calling thread's best path is merged).
	TSPPath& result() {
		if (_local.distance() < _shortest.distance())
			_shortest = _local;
		return _shortest;
	}
	// For parallel runners: called by each worker thread when it ends
	// (all the paths are explored, so _bound is final). The thread whose
	// path has the shortest distance writes it to the result.
	// With the strict '<' of improve(), only the thread that set the final
	// bound has such a path; _written makes it safe even if several had one
	// (e.g. with a bound per thread). Reading _shortest after join() is
	// synchronized by the join.
	static void publish_local() {
		if (_local.distance() != _bound.load(std::memory_order_relaxed))
			return; // not a shortest path
		if (_written.exchange(true, std::memory_order_relaxed))
			return; // another thread with a shortest path has written it
		_shortest = _local;
	}
	// Leaves dealt with by the calling thread since reset_result().
	static TSPCount counted() { return _counted; }
	// Leaves of the whole problem: (N-1)!
	static TSPCount total_paths() { return tspFactorial[TSPPath::full() - 1]; }
	static void reset_result() {
		_counted = 0;
		_bound.store(INT_MAX);
		_local = TSPPath(); _local.maximise();
		_shortest = TSPPath(); _shortest.maximise();
		_written.store(false);
	}

	// Task interface implementation: split, merge, solve, write

	int split(TaskCollection* collection) override {
		collection->clear();
		_accounted = false;
		if (_path.size() >= _cutoff_size) return 0;
		const int n = TSPPath::full();
		int count = 0, pruned = 0;
		for (int i=0; i<n; i++) {
			if (!_path.contains(i)) {
				TSPTask* t = tspAllocator.reusealloc(this, i);
				if (t->_path.distance() >= bound()) {
					// cannot beat the best path: its leaves are done
					_counted += tspFactorial[n - t->_path.size()];
					tspAllocator.reusefree(t);
					pruned ++;
					continue;
				}
				collection->push(t);
				count ++;
			}
		}
		if (count == 0 && pruned > 0)
			_accounted = true; // everything below this task is counted
		return count;
	}

	// Results are kept in the shared _shortest, so merging only
	// has to recycle the sub-tasks.
	void merge(TaskCollection* collection) override {
		while (collection->size()) {
			TSPTask* t = (TSPTask*) collection->pop();
			tspAllocator.reusefree(t);
		}
	}

	void solve() override {
		if (_accounted) return; // split() already counted everything
		const int n = TSPPath::full();
		if (_path.distance() >= bound()) {
			_counted += tspFactorial[n - _path.size()];
			return; // cannot beat the best path
		}
		if (_path.size() == n) {
			_path.push(TSPPath::FIRST_NODE); // last node = first node
			improve(_path);
			_path.pop();
			_counted += 1; // a full path is one leaf
		} else {
			for (int i=0; i<n; i++) {
				if (!_path.contains(i)) {
					_path.push(i);
					if (_path.distance() < bound())
						solve();
					else
						_counted += tspFactorial[n - _path.size()];
					_path.pop();
				}
			}
		}
	}

	void write(std::ostream& os) const override {
		os << "Task(c=" << _cutoff_size << ')' << _path;
	}
};

inline TSPAllocator::FreeList::~FreeList() {
	for (TSPTask* t : tasks)
		delete t;
}

inline TSPTask* TSPAllocator::reusealloc(TSPTask* task, int node) {
	TSPTask* p = nullptr;
	if (_free_list.tasks.empty()) {
		p = new TSPTask();
	} else {
		p = _free_list.tasks.back();
		_free_list.tasks.pop_back();
	}
	p->reuse(task, node);
	return p;
}

inline void TSPAllocator::reusefree(TSPTask* task) {
	_free_list.tasks.push_back(task);
}
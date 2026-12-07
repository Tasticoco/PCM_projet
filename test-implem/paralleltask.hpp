#pragma once

#include <atomic>
#include <stdexcept>
#include <thread>
#include <vector>

#include "task.hpp"
#include "tsptask.hpp"

/*****************************************************************
  LinkedTask: a Task with an intrusive link, so that the shared stack
  does not need to allocate a cell for each push.
 *****************************************************************/
class LinkedTask : public Task {
public:
	LinkedTask* next = nullptr;
};

/*****************************************************************
  LockFreeTaskStack: Treiber stack, shared by all threads.
  Only push() and pop() are supported concurrently.
  pop() returns nullptr if the stack is empty (it never waits).
  The elements pushed must be LinkedTask objects, and each of them
  must be pushed only once, and not freed while the stack is in use
  (this is why there is no ABA problem, see ParallelTaskRunner).
 *****************************************************************/
class LockFreeTaskStack : public TaskCollection {
private:
	std::atomic<LinkedTask*> _head{nullptr};
public:
	void push(Task* t) override {
		LinkedTask* n = static_cast<LinkedTask*>(t);
		n->next = _head.load(std::memory_order_relaxed);
		// release: publishes the content of n (and of the task) to the
		// thread that will pop it. On failure n->next gets the new head.
		while (!_head.compare_exchange_weak(n->next, n,
				std::memory_order_release, std::memory_order_relaxed))
			;
	}
	Task* pop() override {
		LinkedTask* h = _head.load(std::memory_order_acquire);
		// acquire: sees what push() released. h->next is read again at
		// each retry, with the new h.
		while (h && !_head.compare_exchange_weak(h, h->next,
				std::memory_order_acquire, std::memory_order_acquire))
			;
		return h;
	}
	// Not available with concurrent threads.
	int size() const override { throw std::logic_error("size() not supported"); }
	Task* operator[](int) override { throw std::logic_error("[] not supported"); }
	void clear() override { _head.store(nullptr); } // only when no thread runs
};

/*****************************************************************
  ParallelTaskRunner: pool of threads taking tasks from a
  LockFreeTaskStack.
  Each task t is wrapped in a Node. A worker that pops a Node:
   - calls split(): if it returns 0, calls solve() and the node is finished;
   - otherwise creates one Node per sub-task, sets the parent's counter
     of pending children to the number of sub-tasks, and pushes them.
  A finished node decrements the counter of its parent. The thread that
  makes it reach 0 calls the parent's merge() (once, since only one thread
  sees the 1 -> 0 transition) and the parent is then finished too.
  When the root node is finished, all the work is done: flag _done.
 *****************************************************************/
class ParallelTaskRunner : public TaskRunner {
private:
	static const int MAXC = TSPPath::MAX_GRAPH; // max number of sub-tasks

	// Wraps a task; also a Task, so it can go in a TaskCollection.
	struct Node : public LinkedTask {
		Task* task;
		Node* parent;
		std::atomic<int> pending;     // sub-tasks not finished yet
		Node* kidNodes[MAXC];
		Task* kidTasks[MAXC];
		FixedTaskStack coll;          // holds the sub-tasks, until merge()
		Node(Task* t, Node* p) : task(t), parent(p), pending(0), coll(kidTasks, MAXC) {}
		int split(TaskCollection* c) override { return task->split(c); }
		void merge(TaskCollection* c) override { task->merge(c); }
		void solve() override { task->solve(); }
		void write(std::ostream& os) const override { task->write(os); }
	};

	int _nthreads;
	LockFreeTaskStack _stack;
	std::atomic<bool> _done;

	// The node n is finished: tell its parent, and merge it if n was
	// the last sub-task. Loops up while parents are finished too.
	void finish(Node* n) {
		for (;;) {
			Node* p = n->parent;
			if (p == nullptr) {
				_done.store(true, std::memory_order_release);
				return;
			}
			// acq_rel: the thread that gets 1 must see everything done
			// by the other children (release), and publishes its own.
			if (p->pending.fetch_sub(1, std::memory_order_acq_rel) != 1)
				return;
			p->merge(&p->coll);
			n = p;
		}
	}

	void process(Node* n, std::vector<Node*>& arena) {
		int k = n->split(&n->coll);
		if (k == 0) {
			n->solve();
			finish(n);
			return;
		}
		// all the nodes exist, and pending is set, before the first push
		n->pending.store(k, std::memory_order_relaxed);
		for (int i = 0; i < k; i++) {
			n->kidNodes[i] = new Node(n->coll[i], n);
			arena.push_back(n->kidNodes[i]);
		}
		for (int i = 0; i < k; i++)
			_stack.push(n->kidNodes[i]);
		// n must not be used anymore: another thread may merge it
	}

	void worker(std::vector<Node*>& arena) {
		while (!_done.load(std::memory_order_acquire)) {
			Task* t = _stack.pop();
			if (t == nullptr) {
				std::this_thread::yield(); // nothing now, try again
				continue;
			}
			process(static_cast<Node*>(t), arena);
		}
	}

	ParallelTaskRunner() = delete;
public:
	ParallelTaskRunner(int nthreads) : _nthreads(nthreads), _done(false) {
		if (nthreads < 1)
			throw std::invalid_argument("need at least one thread");
	}

	virtual void run(Task* t) override {
		_done.store(false);
		_stack.clear();
		Node root(t, nullptr);
		_stack.push(&root);
		// Nodes are only freed after the join: a node is never reused
		// while the stack is in use.
		std::vector<std::vector<Node*>> arenas(_nthreads);
		std::vector<TSPPath> bests(_nthreads);
		std::vector<std::thread> threads;
		threads.reserve(_nthreads);

		TaskRunner::startTimer();
		for (int i = 0; i < _nthreads; i++)
			threads.emplace_back([this, i, &arenas, &bests] {
				worker(arenas[i]);
				bests[i] = TSPTask::local_best(); // this thread's best path
			});
		for (std::thread& th : threads)
			th.join();
		TaskRunner::stopTimer();

		for (const TSPPath& p : bests)
			TSPTask::offer(p);
		for (std::vector<Node*>& a : arenas)
			for (Node* n : a)
				delete n;
	}
};
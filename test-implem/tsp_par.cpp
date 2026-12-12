#include <cstdlib>
#include <exception>
#include <iostream>
#include "tsptask.hpp"
#include <memory>
#include <string>
#include "paralleltask.hpp"
#include "workstealing.hpp"

/*****************************************************************
  Usage: tsp_par <file.tsp> <cities> <threads> <cutoff> [steal|stack|direct] [noref]
  steal (default): one Chase-Lev deque per thread, work stealing
  stack: one shared Treiber stack
  direct: only DirectTaskRunner (sequential reference, threads and
          cutoff are ignored)
  steal/stack first run DirectTaskRunner (reference), then the parallel
  runner, and compare the lengths found. With noref, only the parallel
  runner runs (benchmarks: the reference is measured apart, once).
  The last line is for scripts:
    RESULT mode=... threads=... cutoff=... cities=... time=... dist=... pin=...
  Environment: TSP_PIN=0 disables the pinning of the threads to CPUs.
 *****************************************************************/

static long arg(const char* s, long lo, long hi, const char* name) {
	char* end = nullptr;
	long v = std::strtol(s, &end, 10);
	if (*s == '\0' || *end != '\0' || v < lo || v > hi)
		throw std::runtime_error(std::string(name) + " must be an integer in [" +
			std::to_string(lo) + ", " + std::to_string(hi) + "]");
	return v;
}

int main(int argc, char** argv) {
	if (argc < 5) {
		std::cerr << "Usage: " << argv[0] << " <file.tsp> <cities> <threads> <cutoff> [steal|stack|direct] [noref]\n";
		return 1;
	}
	try {
		TSPGraph graph(argv[1]);
		graph.resize(arg(argv[2], 1, TSPPath::MAX_GRAPH, "cities"));
		int nthreads = arg(argv[3], 1, 1024, "threads");
		int cutoff = arg(argv[4], 0, TSPPath::MAX_GRAPH, "cutoff");
		std::string mode = argc > 5 ? argv[5] : "steal";
		if (mode != "steal" && mode != "stack" && mode != "direct")
			throw std::runtime_error("mode must be steal, stack or direct");
		std::string opt = argc > 6 ? argv[6] : "";
		if (opt != "" && opt != "noref")
			throw std::runtime_error("the last argument can only be noref");
		bool withRef = mode == "direct" || opt != "noref";
		const char* pinEnv = std::getenv("TSP_PIN");
		bool pin = !(pinEnv != nullptr && std::string(pinEnv) == "0");
		TSPPath::setup(&graph);

		int ref = -1;
		double refTime = 0;
		if (withRef) {
			TSPTask seq;
			DirectTaskRunner r0;
			r0.run(&seq);
			std::cout << "direct:   " << seq.result() << " t:" << r0.duration() << std::endl;
			ref = seq.result().distance();
			refTime = r0.duration();
			if (TSPTask::counted() != TSPTask::total_paths()) {
				std::cerr << "ACCOUNTING ERROR (direct): counted "
					  << tspCountToString(TSPTask::counted()) << " instead of "
					  << tspCountToString(TSPTask::total_paths()) << "\n";
				return 3;
			}
			if (mode == "direct") {
				std::cout << "RESULT mode=direct threads=1 cutoff=0 cities=" << graph.size()
					  << " time=" << refTime << " dist=" << ref << " pin=0" << std::endl;
				return 0;
			}
			TSPTask::reset_result();
		}

		TSPTask par;
		par.cutoff(cutoff);
		std::unique_ptr<TaskRunner> runner;
		if (mode == "steal")
			runner.reset(new WorkStealingTaskRunner(nthreads));
		else
			runner.reset(new ParallelTaskRunner(nthreads));
		TaskRunner& r1 = *runner;
		r1.run(&par);
		std::cout << "parallel: " << par.result() << " t:" << r1.duration()
			  << " threads:" << nthreads << " cutoff:" << cutoff
			  << " mode:" << mode << std::endl;
		if (auto* ws = dynamic_cast<WorkStealingTaskRunner*>(runner.get()))
			std::cout << "steals:   " << ws->steals() << std::endl;

		if (withRef) {
			double speedup = refTime / r1.duration();
			std::cout << "speedup:  " << speedup
				  << " efficiency: " << speedup / nthreads << std::endl;
			if (speedup >= 1.0)
				std::cout << "=> " << speedup << " times faster in parallel ("
					  << nthreads << " threads)" << std::endl;
			else
				std::cout << "=> " << 1.0 / speedup << " times SLOWER in parallel ("
					  << nthreads << " threads)" << std::endl;
		}
		std::cout << "RESULT mode=" << mode << " threads=" << nthreads
			  << " cutoff=" << cutoff << " cities=" << graph.size()
			  << " time=" << r1.duration() << " dist=" << par.result().distance()
			  << " pin=" << pin << std::endl;

		if (withRef && par.result().distance() != ref) {
			std::cerr << "MISMATCH: direct " << ref << " vs parallel "
				  << par.result().distance() << "\n";
			return 2;
		}
	} catch (const std::exception& e) {
		std::cerr << "error: " << e.what() << "\n";
		return 1;
	}
	return 0;
}
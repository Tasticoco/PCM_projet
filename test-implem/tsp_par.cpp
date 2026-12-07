#include <cstdlib>
#include <exception>
#include <iostream>
#include "tsptask.hpp"
#include "paralleltask.hpp"

/*****************************************************************
  Usage: tsp_par <file.tsp> <cities> <threads> <cutoff> [skip_direct]
  Runs DirectTaskRunner (reference) then ParallelTaskRunner, and
  compares the lengths found.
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
	if (argc < 3) {
		std::cerr << "Usage: " << argv[0] << " <file.tsp>  <threads>\n";
		return 1;
	}
	try {
		TSPGraph graph(argv[1]);
		int nthreads = arg(argv[2], 1, 1024, "threads");
		TSPPath::setup(&graph);

		TSPTask seq;
		DirectTaskRunner r0;
		r0.run(&seq);
		std::cout << "direct:   " << seq.result() << " t:" << r0.duration() << std::endl;
		int ref = seq.result().distance();

		TSPTask::reset_result();

		TSPTask par;
		par.cutoff(6);
		ParallelTaskRunner r1(nthreads);
		r1.run(&par);
		std::cout << "parallel: " << par.result() << " t:" << r1.duration()
			  << " threads:" << nthreads << std::endl;

		if (par.result().distance() != ref) {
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
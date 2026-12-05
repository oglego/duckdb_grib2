#pragma once

// Running a list of independent jobs on a few threads. This header uses only the standard library, so the standalone
// checks can include it.

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <exception>
#include <system_error>
#include <thread>
#include <vector>

namespace duckdb {

//! Runs job(0), job(1), ... job(count - 1) on up to `max_parallel` threads, the calling thread included. With
//! max_parallel = 1 (or 0) no thread is started. Jobs are handed out in index order and must be safe to call from
//! several threads at once.
//!
//! When a job throws, the jobs after it that have not started yet are skipped: their results would be thrown away, and
//! for a long list of remote files waiting for them is what makes an error slow to show up. Jobs before the failing one
//! still run, and jobs already running finish, so that the exception rethrown at the end is always the one from the
//! lowest failing index, as it would be if the jobs ran one after another.
template <class JOB_FN>
void RunJobsInOrder(size_t count, size_t max_parallel, JOB_FN job) {
	std::vector<std::exception_ptr> errors(count);
	std::atomic<size_t> next(0);
	// The lowest index known to have failed, or `count` while none has
	std::atomic<size_t> first_failed(count);
	const auto work = [&]() {
		while (true) {
			const size_t i = next.fetch_add(1);
			// Indices only grow, so once one is past the first failure, every later one is too
			if (i >= count || i > first_failed.load()) {
				return;
			}
			try {
				job(i);
			} catch (...) {
				errors[i] = std::current_exception();
				size_t seen = first_failed.load();
				while (i < seen && !first_failed.compare_exchange_weak(seen, i)) {
				}
			}
		}
	};

	const size_t workers = std::max<size_t>(1, std::min<size_t>(max_parallel, count));
	// The calling thread takes part, so one fewer thread is started. If the system refuses to start a thread (limits,
	// memory), carry on with the threads that did start rather than letting std::system_error escape while joinable
	// threads are alive, which would call std::terminate.
	std::vector<std::thread> threads;
	for (size_t t = 1; t < workers; t++) {
		try {
			threads.emplace_back(work);
		} catch (const std::system_error &) {
			break;
		}
	}
	work();
	for (auto &thread : threads) {
		thread.join();
	}
	for (const auto &error : errors) {
		if (error) {
			std::rethrow_exception(error);
		}
	}
}

} // namespace duckdb

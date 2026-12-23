#pragma once

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace scg {
namespace rpc {

// WorkerPool runs tasks on a fixed set of threads, in the order they were posted.
//
// Waking a sleeping thread costs far more than running a short task, so at most
// one thread is being woken at any time: having taken a task, it wakes the next if
// more are waiting. A burst of short tasks is thus handled by the few threads that
// are already awake, while tasks that block still get as many as there are.
template <typename Task>
class WorkerPool {
public:
	WorkerPool(size_t threads, std::function<void(Task&)> run)
		: run_(std::move(run))
	{
		try {
			for (size_t i = 0; i < threads; ++i) {
				threads_.emplace_back([this]() { work(); });
			}
		} catch (...) {
			join();
			throw;
		}
	}

	~WorkerPool()
	{
		join();
	}

	WorkerPool(const WorkerPool&) = delete;
	WorkerPool& operator=(const WorkerPool&) = delete;

	void post(Task&& task)
	{
		std::unique_lock<std::mutex> lock(mu_);
		tasks_.push_back(std::move(task));
		wakeOne(lock);
	}

	// join waits for every task posted so far to finish and ends the threads.
	void join()
	{
		{
			std::lock_guard<std::mutex> lock(mu_);
			stopping_ = true;
		}
		cv_.notify_all();
		for (auto& thread : threads_) {
			thread.join();
		}
		threads_.clear();
	}

private:
	// wakeOne wakes a sleeping thread, if there is one and none is on its way. It
	// releases the lock.
	void wakeOne(std::unique_lock<std::mutex>& lock)
	{
		bool wake = sleeping_ > 0 && !waking_;
		waking_ = waking_ || wake;
		lock.unlock();
		if (wake) {
			cv_.notify_one();
		}
	}

	void work()
	{
		std::unique_lock<std::mutex> lock(mu_);
		for (;;) {
			while (tasks_.empty()) {
				if (stopping_) {
					return;
				}
				++sleeping_;
				cv_.wait(lock);
				--sleeping_;
				// This may be a spurious wake-up while another thread is on its
				// way. Then one more thread than intended may be woken: harmless.
				waking_ = false;
			}
			{
				Task task = std::move(tasks_.front());
				tasks_.pop_front();
				if (tasks_.empty()) {
					lock.unlock();
				} else {
					wakeOne(lock);
				}
				run_(task);
			}
			lock.lock();
		}
	}

	std::function<void(Task&)> run_;
	std::mutex mu_;
	std::condition_variable cv_;
	std::deque<Task> tasks_;
	size_t sleeping_ = 0;
	bool waking_ = false; // a thread has been notified and has not woken yet
	bool stopping_ = false;
	std::vector<std::thread> threads_; // last: they use the members above
};

} // namespace rpc
} // namespace scg

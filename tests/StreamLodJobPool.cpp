#include "Features/StreamLOD/StreamLodJobPool.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <latch>
#include <thread>
#include <vector>

namespace
{
	using namespace std::chrono_literals;
	using streamlod::adapter::StreamLodJobPool;
	using WorkLane = StreamLodJobPool::WorkLane;

	void WaitUntil(auto predicate)
	{
		const auto deadline = std::chrono::steady_clock::now() + 10s;
		while (!predicate()) {
			if (std::chrono::steady_clock::now() >= deadline)
				std::abort();
			std::this_thread::sleep_for(1ms);
		}
	}

	void TestLazyAndFair()
	{
		StreamLodJobPool pool(1);
		std::atomic<int> busy = 0;
		std::latch releaseBackground(1);
		std::atomic<int> first = 0;
		std::atomic<int> second = 0;
		std::latch startStreaming(1);
		WorkLane a(pool, 1, [&] {
			if (first == 64)
				return false;
			++first;
			startStreaming.wait();
			return true;
		});
		WorkLane b(pool, 1, [&] {
			if (second == 64)
				return false;
			if (++second == 1)
				assert(first == 1);  // Even a perpetually ready lane yields after one item.
			return true;
		});

		a.PauseAndDrain();
		a.Kick();
		a.ResumeEmpty();
		assert(pool.ThreadCount() == 0);
		auto slow = [&] {
			++busy;
			releaseBackground.wait();
			return 42;
		};
		auto scan = pool.SubmitBackground(slow);
		auto batch = pool.SubmitBackground(slow);
		WaitUntil([&] { return busy == 2; });
		assert(pool.ThreadCount() == 2);
		a.Kick();
		WaitUntil([&] { return first == 1; });
		b.Kick();
		startStreaming.count_down();
		WaitUntil([&] { return first == 64 && second == 64; });
		assert(pool.ThreadCount() == 3);
		releaseBackground.count_down();
		assert(scan.get() == 42 && batch.get() == 42);
	}

	void TestConcurrentKicks()
	{
		StreamLodJobPool pool(5);
		constexpr int limit = 3;
		constexpr int jobs = 1024;
		std::atomic<int> running = 0;
		std::atomic<int> next = 0;
		std::atomic<int> completed = 0;
		std::latch start(1);
		WorkLane lane(pool, 1, [&] {
			const int active = ++running;
			assert(active <= limit);
			const bool ran = next++ < jobs;
			if (ran) {
				start.wait();
				std::this_thread::yield();
				++completed;
			}
			--running;
			return ran;
		});

		lane.PauseAndDrain();
		lane.ResumeEmpty(limit);
		std::vector<std::thread> producers;
		for (int i = 0; i < 8; ++i) {
			producers.emplace_back([&] {
				lane.Kick();
				start.wait();
				for (int kick = 0; kick < 1000; ++kick)
					lane.Kick();
			});
		}
		WaitUntil([&] { return running == limit; });
		assert(pool.ThreadCount() == 5);
		start.count_down();
		for (auto& producer : producers)
			producer.join();
		WaitUntil([&] { return completed == jobs; });
		lane.PauseAndDrain();
		assert(running == 0 && completed == jobs);
	}

	void TestKickDuringEmptyCheck()
	{
		StreamLodJobPool pool(1);
		std::atomic<int> probes = 0;
		std::latch finishProbe(1);
		WorkLane lane(pool, 1, [&] {
			if (++probes == 1)
				finishProbe.wait();
			return false;
		});
		lane.Kick();
		WaitUntil([&] { return probes == 1; });
		lane.Kick();  // The only slot is still busy returning false.
		finishProbe.count_down();
		WaitUntil([&] { return probes == 2; });
		lane.Shutdown();
		assert(probes == 2);
	}

	void TestBackpressure()
	{
		StreamLodJobPool pool(1);
		std::mutex queue;
		constexpr int capacity = 4;
		int remaining = 12;
		int uploads = 0;
		int blocked = 0;
		WorkLane lane(pool, 1, [&] {
			std::scoped_lock lock(queue);
			if (uploads == capacity) {
				++blocked;
				return false;
			}
			assert(remaining > 0);
			--remaining;
			++uploads;
			return true;
		});

		for (int pass = 1; pass <= 3; ++pass) {
			lane.Kick();
			WaitUntil([&] {
				std::scoped_lock lock(queue);
				return blocked == pass;
			});
			std::scoped_lock lock(queue);
			assert(uploads == capacity && remaining == (3 - pass) * capacity);
			uploads = 0;
		}
	}

	void TestPauseAndResume()
	{
		StreamLodJobPool pool(2);
		std::atomic<int> started = 0;
		std::atomic<int> completed = 0;
		std::latch release(1);
		constexpr int jobs = 48;
		// Two callbacks will be running and two more queued when draining starts.
		WorkLane lane(pool, 4, [&] {
			if (started++ >= jobs)
				return false;
			release.wait();
			++completed;
			return true;
		});
		lane.Kick();
		WaitUntil([&] { return started == 2; });

		std::atomic<bool> drained = false;
		std::thread owner([&] {
			lane.PauseAndDrain();
			drained = true;
		});
		WaitUntil([&] { return lane.IsPaused(); });
		assert(!drained);
		release.count_down();
		owner.join();
		assert(drained && completed == 2);
		for (int i = 0; i < 100; ++i)
			lane.Kick();
		lane.PauseAndDrain();
		assert(started == 2 && completed == 2);
		lane.Resume();
		WaitUntil([&] { return completed == jobs; });
		lane.Shutdown();
		const int finalProbes = started;
		lane.Resume();
		lane.Kick();
		lane.Shutdown();
		assert(started == finalProbes);
	}

	void TestDestruction()
	{
		std::future<int> result;
		{
			StreamLodJobPool pool(2);
			result = pool.SubmitBackground([] { return 123; });
			for (int i = 0; i < 40; ++i) {
				std::atomic<int> active = 0;
				std::atomic<int> ran = 0;
				{
					WorkLane lane(pool, 4, [&] {
						++active;
						++ran;
						std::this_thread::yield();
						--active;
						return true;  // Keep work pending through teardown.
					});
					lane.Kick();
					WaitUntil([&] { return ran > 0; });
					if (i % 2 == 0)
						lane.Shutdown();
				}
				assert(active == 0);
			}
		}
		assert(result.get() == 123);
	}
}

int main()
{
	TestLazyAndFair();
	TestConcurrentKicks();
	TestKickDuringEmptyCheck();
	TestBackpressure();
	TestPauseAndResume();
	TestDestruction();
	std::cout << "Dynamic LOD job pool tests passed\n";
}

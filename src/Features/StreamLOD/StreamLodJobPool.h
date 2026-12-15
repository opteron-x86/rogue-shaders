#pragma once

#include <BS_thread_pool.hpp>

#include <algorithm>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <future>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

namespace streamlod::adapter
{
	/// Dynamic LOD owns one pool pair. Lanes and their callback targets must drain before it dies.
	class StreamLodJobPool
	{
	public:
		/// Each pool starts independently on its first submission.
		explicit StreamLodJobPool(std::uint32_t streamingThreads = std::clamp(std::thread::hardware_concurrency() / 2u, 2u, 4u)) :
			streamingThreads_(std::max(1u, streamingThreads))
		{}

		/// Long jobs run separately from per-item streaming. Only the owner may wait on their futures.
		template <class F>
		[[nodiscard]] auto SubmitBackground(F&& task)
		{
			return GetPool(backgroundPool_, 2u).submit_task(std::forward<F>(task));
		}

		/// Number of threads actually started across both pools.
		[[nodiscard]] std::size_t ThreadCount() const
		{
			std::scoped_lock lock(poolMutex_);
			return (streamingPool_ ? streamingPool_->get_thread_count() : 0u) +
			       (backgroundPool_ ? backgroundPool_->get_thread_count() : 0u);
		}

		/// A bounded set of single-item tasks. The owner serializes lifecycle changes.
		/// Producers may Kick concurrently. No callback runs under the lane mutex.
		class WorkLane
		{
		public:
			/// runOne pops at most one item and returns false on empty input or a full output queue.
			WorkLane(StreamLodJobPool& pool, std::uint32_t maxInFlight, std::function<bool()> runOne) :
				pool_(pool), runOne_(std::move(runOne)), maxInFlight_(std::max(1u, maxInFlight))
			{}

			~WorkLane() { Shutdown(); }

			/// Signal new input or newly available upload capacity.
			void Kick()
			{
				std::scoped_lock lock(mutex_);
				if (!paused_)
					KickLocked();
			}

			/// Stop intake and wait for queued and running callbacks to retire.
			void PauseAndDrain() { Drain(false); }

			/// True once intake is closed, including while existing tasks are draining.
			[[nodiscard]] bool IsPaused() const
			{
				std::scoped_lock lock(mutex_);
				return paused_;
			}

			/// Probe for work accumulated while paused.
			void Resume()
			{
				std::scoped_lock lock(mutex_);
				if (!stopping_) {
					paused_ = false;
					KickLocked();
				}
			}

			/// Start a fresh, empty queue after a drain. Its first producer will kick it.
			void ResumeEmpty(std::uint32_t maxInFlight = 1u)
			{
				std::scoped_lock lock(mutex_);
				if (!stopping_) {
					maxInFlight_ = std::max(1u, maxInFlight);
					paused_ = false;
				}
			}

			/// Permanently reject new work and drain before destroying callback state.
			void Shutdown() { Drain(true); }

		private:
			void Drain(bool stop)
			{
				std::unique_lock lock(mutex_);
				stopping_ |= stop;
				paused_ = true;
				drained_.wait(lock, [this] { return inFlight_ == 0; });
			}

			void KickLocked()
			{
				++kickVersion_;
				while (inFlight_ < maxInFlight_)
					ScheduleLocked();
			}

			void ScheduleLocked()
			{
				// Count queued tasks too. The task takes mutex_ before starting, so a failed
				// submission cannot strand a reservation or race a drain.
				pool_.DetachStreaming([this] { Run(); });
				++inFlight_;
			}

			void Run()
			{
				std::unique_lock lock(mutex_);
				const auto version = kickVersion_;
				bool ran = false;
				if (!paused_) {
					lock.unlock();
					try {
						ran = runOne_();
					} catch (...) {
						// Detached tasks have no future. Retire the slot even on failure.
					}
					lock.lock();
				}

				--inFlight_;
				if (paused_) {
					if (inFlight_ == 0)
						drained_.notify_all();
				} else if (inFlight_ < maxInFlight_ && (ran || version != kickVersion_)) {
					// Requeue at the tail for fairness. A producer may have kicked a full
					// lane after our empty check, in which case we owe it another probe.
					ScheduleLocked();
				}
			}

			StreamLodJobPool& pool_;
			const std::function<bool()> runOne_;
			mutable std::mutex mutex_;
			std::condition_variable drained_;
			std::uint64_t kickVersion_ = 0;
			std::uint32_t maxInFlight_;
			std::uint32_t inFlight_ = 0;
			bool paused_ = false;
			bool stopping_ = false;
		};

	private:
		void DetachStreaming(auto task)
		{
			GetPool(streamingPool_, streamingThreads_).detach_task(std::move(task));
		}

		BS::thread_pool<>& GetPool(std::optional<BS::thread_pool<>>& pool, std::uint32_t threads)
		{
			std::scoped_lock lock(poolMutex_);
			if (!pool)
				pool.emplace(threads);
			return *pool;
		}

		const std::uint32_t streamingThreads_;
		mutable std::mutex poolMutex_;
		std::optional<BS::thread_pool<>> streamingPool_;
		std::optional<BS::thread_pool<>> backgroundPool_;
	};
}

#pragma once

// The backend's completion timeline.
//
// Metal signals one monotone value per commit on a shared event.  Every
// CPU-visible dependency -- a label the guest waits on, a query result, a
// readback, a present handover -- is a value the CPU must observe before it may
// proceed.  This header holds the policy, not the event: the wait backend and
// the clock are injected, so the signal/loss/deadline rules are unit-testable
// without a device.  command_recorder supplies the MTLSharedEvent in production.
//
// Keeping the rules here removes the ad-hoc deadline and spin loops from the
// recorder: there is one bounded wait, and one dependency queue that answers
// "would a commit make an outstanding dependency reachable?".

#include "util/types.hpp"

#include <algorithm>
#include <chrono>
#include <functional>
#include <utility>
#include <vector>

namespace mtl
{
	enum class wait_status
	{
		signaled, // the value was reached
		lost,     // the device was declared lost before it could be
		timeout,  // the caller's bounded deadline expired
	};

	struct wait_backend
	{
		// The value the GPU has signalled so far.
		std::function<u64()> signaled;
		// Block until `value` is signalled or `timeout_ms` elapses.  The caller
		// slices the timeout so a loss or the overall deadline is observed.
		std::function<void(u64 value, u64 timeout_ms)> wait_until;
		// True once the device cannot make progress.
		std::function<bool()> lost;
		// The monotone clock the deadline is measured against.
		std::function<std::chrono::steady_clock::time_point()> now;
	};

	// Wait for `value` with a bounded deadline.  This is the only place the RSX
	// thread may block on the GPU, so the loss check and the deadline live here.
	// A normal commit wakes the wait as soon as the event is signalled; the
	// two-millisecond slice is only the upper bound between loss checks.
	inline wait_status wait_for_value(const wait_backend& backend, u64 value, u32 timeout_seconds)
	{
		const auto deadline = backend.now() + std::chrono::seconds(std::max<u32>(timeout_seconds, 1u));

		while (backend.signaled() < value)
		{
			if (backend.lost())
			{
				return wait_status::lost;
			}

			const auto now = backend.now();

			if (now >= deadline)
			{
				return wait_status::timeout;
			}

			const u64 remaining_ms = static_cast<u64>(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
			backend.wait_until(value, std::min<u64>(remaining_ms, 2));
		}

		return wait_status::signaled;
	}

	// The CPU-visible dependency queue.  A dependency is a value and an optional
	// callback to run once the GPU reaches it.  A dependency that is already
	// satisfied runs inline, so the common readback path never queues.
	class dependency_timeline
	{
	public:
		using callback = std::function<void()>;

		// Publish the GPU's progress.  Monotone; a stale value is ignored.  Every
		// callback whose value has been reached runs once, before this returns.
		void advance(u64 signaled)
		{
			if (signaled > m_signaled)
			{
				m_signaled = signaled;
			}

			run_ready();
		}

		// Register a dependency.  An empty callback is a pure gate: the caller
		// only asks whether the value is outstanding.
		void request(u64 value, callback cb = {})
		{
			if (value <= m_signaled)
			{
				if (cb)
				{
					cb();
				}

				return;
			}

			m_entries.push_back(entry{value, std::move(cb)});
		}

		bool pending() const { return !m_entries.empty(); }

		// The smallest outstanding value, or zero when nothing is pending.
		u64 next_value() const
		{
			u64 value = 0;

			for (const entry& e : m_entries)
			{
				if (!value || e.value < value)
				{
					value = e.value;
				}
			}

			return value;
		}

		// True when a commit would make a pending dependency reachable: the
		// smallest outstanding value is beyond the value the open commit will
		// signal.  A dependency already inside the open commit needs no extra
		// one.
		bool commit_needed(u64 open_value) const
		{
			const u64 next = next_value();
			return next != 0 && next > open_value;
		}

		// Drop every dependency without running it (device loss, shutdown).
		void clear() { m_entries.clear(); }

		u64 signaled() const { return m_signaled; }
		usz size() const { return m_entries.size(); }

	private:
		struct entry
		{
			u64 value;
			callback cb;
		};

		void run_ready()
		{
			for (usz i = 0; i < m_entries.size();)
			{
				if (m_entries[i].value <= m_signaled)
				{
					callback cb = std::move(m_entries[i].cb);
					m_entries.erase(m_entries.begin() + i);

					if (cb)
					{
						cb();
					}
				}
				else
				{
					++i;
				}
			}
		}

		std::vector<entry> m_entries;
		u64 m_signaled = 0;
	};
}

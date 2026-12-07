#pragma once

// The backend's device-loss lifecycle (review VI section 7.3).
//
// A Metal device can disappear at any time: the removal notification arrives on
// an arbitrary thread, a wait can time out, or an allocation can fail during
// init.  Every subsystem must then release its CPU-only state without touching
// the dead device, and the renderer is replaced by a fresh one.  Before this
// header that sequence was implied by scattered booleans: `device::m_lost`,
// `command_recorder::m_device_lost`, and the two leak branches in `on_shutdown`.
//
// This header names the states and the legal transitions, so the teardown path
// can be asserted instead of remembered:
//
//   running  -> lost      a loss was reported (edge-triggered)
//   lost     -> draining  CPU-only teardown may start; external readers are done
//   draining -> replaced  CPU state released; the renderer may be discarded
//
// `begin_drain` also accepts `running`, because a teardown that abandons the
// device (a ring that will not drain) must make the same promise to its
// subsystems even when no loss was reported.  `reset` is the only backwards
// transition and exists for a fresh device after a failed init.
//
// The state is atomic because a removal notification is not delivered on the
// RSX thread.  Nothing here touches Metal, so the table is unit-tested without
// a device.

#ifdef RSX_ENABLE_METAL4

#include "util/types.hpp"

#include <atomic>

namespace mtl
{
	enum class device_state : u8
	{
		running,
		lost,
		draining,
		replaced,
	};

	// Where a loss report came from.  A CPU wait that times out while the present
	// fence is still pending may be a slow drawable, not a lost device; GPU
	// feedback is authoritative and can never be deferred (ST-1).
	enum class loss_source : u8
	{
		cpu_timeout,
		gpu_feedback,
		device_removed,
		watchdog,
	};

	enum class loss_action : u8
	{
		wait,
		latch,
	};

	// The loss policy, kept free of Metal so it is unit-tested without a device.
	//
	// G-1: a CPU wait that times out is never a loss.  A stuck drawable, a closed
	// lid or a thermally throttled frame makes a commit late, not dead, and the
	// caller keeps waiting while the timeline can still advance.  Only a Metal
	// signal -- GPU feedback or the removal notification -- may latch the loss.
	constexpr loss_action classify_loss(loss_source source, bool present_fence_ready, u32 deferred) noexcept
	{
		(void)present_fence_ready;
		(void)deferred;

		if (source == loss_source::cpu_timeout)
		{
			return loss_action::wait;
		}

		return loss_action::latch;
	}

	class device_lifecycle
	{
	public:
		device_state get() const noexcept
		{
			return m_state.load(std::memory_order_acquire);
		}

		bool running() const noexcept
		{
			return get() == device_state::running;
		}

		// True once the device must not be used for new work.  The draining and
		// replaced states are still "lost" to every caller that only asks whether
		// the device is usable.
		bool lost() const noexcept
		{
			return !running();
		}

		bool draining() const noexcept
		{
			return get() == device_state::draining;
		}

		bool replaced() const noexcept
		{
			return get() == device_state::replaced;
		}

		// Report a loss.  Edge-triggered: exactly one caller observes the
		// running -> lost transition, which is what lets the fatal log be written
		// once.  A loss reported after teardown has begun does not move the state
		// backwards.
		bool note_loss() noexcept
		{
			device_state expected = device_state::running;
			return m_state.compare_exchange_strong(expected, device_state::lost,
				std::memory_order_acq_rel, std::memory_order_acquire);
		}

		// Start the CPU-only teardown.  Accepted from running or lost; refused
		// once draining or replaced, so two teardown callers cannot both own it.
		bool begin_drain() noexcept
		{
			device_state expected = get();

			while (expected == device_state::running || expected == device_state::lost)
			{
				if (m_state.compare_exchange_weak(expected, device_state::draining,
					std::memory_order_acq_rel, std::memory_order_acquire))
				{
					return true;
				}
			}

			return false;
		}

		// The CPU state is released and the renderer may be discarded.  Only a
		// drain that actually started may complete.
		bool note_replaced() noexcept
		{
			device_state expected = device_state::draining;
			return m_state.compare_exchange_strong(expected, device_state::replaced,
				std::memory_order_acq_rel, std::memory_order_acquire);
		}

		// A fresh device after a failed init or a reset of the renderer.
		void reset() noexcept
		{
			m_state.store(device_state::running, std::memory_order_release);
		}

	private:
		std::atomic<device_state> m_state = device_state::running;
	};
}

#endif // RSX_ENABLE_METAL4

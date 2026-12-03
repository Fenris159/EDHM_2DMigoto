#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <type_traits>

#ifdef _WIN32
#include <dxgi1_2.h>
#endif

class SwapChainFrameCoordinatorCore;
class SwapChainFrameCoordinator;

// Per-swap-chain coordination state owned by HackerSwapChain. Tracks frame
// thread affinity, active outer-proxy scopes on this chain, cached vtable
// Present/Present1 observation targets, and native lifetime-tracking status.
class SwapChainFrameState
{
  public:
	SwapChainFrameState() noexcept = default;
	~SwapChainFrameState() noexcept = default;
	SwapChainFrameState(const SwapChainFrameState &) = delete;
	SwapChainFrameState &operator=(const SwapChainFrameState &) = delete;
	SwapChainFrameState(SwapChainFrameState &&) = delete;
	SwapChainFrameState &operator=(SwapChainFrameState &&) = delete;

	bool IsOwnerTracked() const noexcept
	{
		return owner_tracked_.load(std::memory_order_acquire);
	}

	uint32_t FrameThreadId() const noexcept
	{
		return frame_thread_.load(std::memory_order_acquire);
	}

	uint32_t ActiveOuterFrames() const noexcept
	{
		return active_outer_frames_.load(std::memory_order_acquire);
	}

	void *ObservedPresent() const noexcept
	{
		return observed_present_.load(std::memory_order_acquire);
	}

	void *ObservedPresent1() const noexcept
	{
		return observed_present1_.load(std::memory_order_acquire);
	}

  private:
	friend class SwapChainFrameCoordinatorCore;
	friend class SwapChainFrameCoordinator;

	std::atomic<uint32_t> frame_thread_{0};
	std::atomic<uint32_t> active_outer_frames_{0};
	std::atomic<void *> observed_present_{nullptr};
	std::atomic<void *> observed_present1_{nullptr};
	std::atomic<bool> owner_tracked_{false};
};

// Constant-initialized, trivially-destructible primary frame-owner slot.
// Native swap-chain private-data callbacks may retire an owner after DLL/CRT
// teardown, so retirement must touch only this lock-free atomic slot.
struct SwapChainFrameOwnerSlot
{
	std::atomic<const void *> owner{nullptr};

	bool TryClaim(const void *chain, bool *newly_acquired = nullptr) noexcept
	{
		if (newly_acquired)
			*newly_acquired = false;
		if (!chain)
			return false;
		const void *expected = nullptr;
		if (owner.compare_exchange_strong(expected, chain, std::memory_order_acq_rel, std::memory_order_acquire))
		{
			if (newly_acquired)
				*newly_acquired = true;
			return true;
		}
		return expected == chain;
	}

	void Retire(const void *chain) noexcept
	{
		if (!chain)
			return;
		const void *expected = chain;
		owner.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel, std::memory_order_relaxed);
	}

	const void *Current() const noexcept
	{
		return owner.load(std::memory_order_acquire);
	}
};

static_assert(std::is_trivially_destructible_v<SwapChainFrameOwnerSlot>,
              "SwapChainFrameOwnerSlot must remain trivially destructible across DLL/CRT teardown");

// Pure, adapter-driven state machine and unified Present execution seam.
// Encapsulates primary frame-owner election, per-chain forwarding suppression,
// nested outer-Present reentrancy tracking, thread affinity, vtable slot
// observation, and unified pre/protected-present/post execution so all core
// invariants can be unit-tested in-process without DXGI or child processes.
class SwapChainFrameCoordinatorCore
{
  public:
	SwapChainFrameCoordinatorCore() noexcept : owned_slot_{}, owner_slot_(&owned_slot_) {}

	explicit SwapChainFrameCoordinatorCore(SwapChainFrameOwnerSlot *external_owner_slot) noexcept
	    : owned_slot_{}, owner_slot_(external_owner_slot ? external_owner_slot : &owned_slot_)
	{
	}

	~SwapChainFrameCoordinatorCore() noexcept = default;
	SwapChainFrameCoordinatorCore(const SwapChainFrameCoordinatorCore &) = delete;
	SwapChainFrameCoordinatorCore &operator=(const SwapChainFrameCoordinatorCore &) = delete;
	SwapChainFrameCoordinatorCore(SwapChainFrameCoordinatorCore &&) = delete;
	SwapChainFrameCoordinatorCore &operator=(SwapChainFrameCoordinatorCore &&) = delete;

	bool RegisterChain(const void *chain, SwapChainFrameState &state, bool lifetime_tracked) noexcept
	{
		state.owner_tracked_.store(lifetime_tracked, std::memory_order_release);
		if (!lifetime_tracked)
			return false;
		return owner_slot_->TryClaim(chain);
	}

	void RetireChain(const void *chain) noexcept
	{
		owner_slot_->Retire(chain);
	}

	const void *PrimaryOwner() const noexcept
	{
		return owner_slot_->Current();
	}

	static void RecordFrameThread(SwapChainFrameState &state, uint32_t thread_id) noexcept
	{
		if (thread_id == 0)
			return;
		uint32_t expected = 0;
		state.frame_thread_.compare_exchange_strong(expected, thread_id, std::memory_order_acq_rel,
		                                            std::memory_order_acquire);
	}

	bool TryAcquireFrameOwner(const void *chain, SwapChainFrameState &state, uint32_t thread_id) noexcept
	{
		if (!chain || thread_id == 0 || !state.owner_tracked_.load(std::memory_order_acquire))
			return false;
		const ScopedSpinLock election_guard(election_lock_);
		uint32_t established_thread = state.frame_thread_.load(std::memory_order_acquire);
		if (established_thread != 0 && established_thread != thread_id)
			return false;
		bool newly_acquired = false;
		if (!owner_slot_->TryClaim(chain, &newly_acquired))
			return false;
		if (established_thread == 0)
		{
			if (!state.frame_thread_.compare_exchange_strong(established_thread, thread_id, std::memory_order_acq_rel,
			                                                 std::memory_order_acquire) &&
			    established_thread != thread_id)
			{
				if (newly_acquired)
					owner_slot_->Retire(chain);
				return false;
			}
		}
		return true;
	}

	static bool ShouldSuppressDirectPresent(const SwapChainFrameState &state, const void *thread_outer_chain) noexcept
	{
		return thread_outer_chain != nullptr || state.active_outer_frames_.load(std::memory_order_acquire) != 0;
	}

	template <typename HookAdapter>
	static void ObservePresentSlots(SwapChainFrameState &state, void *present_slot, void *present1_slot,
	                                HookAdapter &adapter)
	{
		if (state.observed_present_.load(std::memory_order_acquire) == present_slot &&
		    state.observed_present1_.load(std::memory_order_acquire) == present1_slot)
			return;

		if (!adapter.ResolveOwnModule())
			return;

		const bool present_foreign = present_slot != nullptr && !adapter.IsOwnModuleAddress(present_slot);
		const bool present1_foreign = present1_slot != nullptr && !adapter.IsOwnModuleAddress(present1_slot);
		if (!present_foreign && !present1_foreign)
		{
			state.observed_present_.store(present_slot, std::memory_order_release);
			state.observed_present1_.store(present1_slot, std::memory_order_release);
			return;
		}

		adapter.InstallForeignHooks(present_slot, present_foreign, present1_slot, present1_foreign);
		state.observed_present_.store(present_slot, std::memory_order_release);
		state.observed_present1_.store(present1_slot, std::memory_order_release);
	}

	template <typename PresentAdapter>
	auto ExecuteDirectPresent(SwapChainFrameState &state, bool is_test_present, PresentAdapter &adapter)
	{
		if (ShouldSuppressDirectPresent(state, adapter.GetThreadOuterChain()) ||
		    HasFallbackOuterThread(adapter.CurrentThreadId()))
			return InvokeProtectedPresent(adapter);

		if (!is_test_present)
			RecordFrameThread(state, adapter.CurrentThreadId());

		return ExecutePresentPhases(!is_test_present, adapter);
	}

	template <typename PresentAdapter>
	auto ExecuteOuterPresent(void *chain, SwapChainFrameState &state, bool is_test_present, PresentAdapter &adapter)
	{
		if (!chain)
			return adapter.InvokePresent();

		// Even a rejected, test, or secondary outer call must suppress any saved
		// Present it forwards (including on another thread). Eligibility to run
		// frame actions is evaluated separately from the forwarding-suppression scope.
		const ScopedOuterFrame<PresentAdapter> outer_scope(*this, state, adapter, chain);
		const bool run_frame = outer_scope.IsTopLevel() && !is_test_present &&
		                       TryAcquireFrameOwner(chain, state, adapter.CurrentThreadId());

		return ExecutePresentPhases(run_frame, adapter);
	}

	bool HasFallbackOuterThread(uint32_t thread_id) const noexcept
	{
		if (thread_id == 0 || fallback_outer_count_.load(std::memory_order_acquire) == 0)
			return false;
		for (const auto &slot : fallback_outer_threads_)
		{
			if (slot.load(std::memory_order_acquire) == thread_id)
				return true;
		}
		return false;
	}

  private:
	class ScopedSpinLock
	{
	  public:
		explicit ScopedSpinLock(std::atomic<bool> &lock) noexcept : lock_(lock)
		{
			while (lock_.exchange(true, std::memory_order_acquire))
			{
				while (lock_.load(std::memory_order_relaxed))
				{
#ifdef _WIN32
					YieldProcessor();
#endif
				}
			}
		}
		~ScopedSpinLock() noexcept
		{
			lock_.store(false, std::memory_order_release);
		}
		ScopedSpinLock(const ScopedSpinLock &) = delete;
		ScopedSpinLock &operator=(const ScopedSpinLock &) = delete;
		ScopedSpinLock(ScopedSpinLock &&) = delete;
		ScopedSpinLock &operator=(ScopedSpinLock &&) = delete;

	  private:
		std::atomic<bool> &lock_;
	};

	static constexpr size_t kFallbackThreadSlots = 32;
	static constexpr size_t kNoFallbackSlot = kFallbackThreadSlots;

	size_t TryAcquireFallbackOuterThread(uint32_t thread_id) noexcept
	{
		if (thread_id == 0)
			return kNoFallbackSlot;
		for (size_t i = 0; i < kFallbackThreadSlots; ++i)
		{
			uint32_t expected = 0;
			if (fallback_outer_threads_[i].compare_exchange_strong(expected, thread_id, std::memory_order_acq_rel,
			                                                       std::memory_order_relaxed))
			{
				fallback_outer_count_.fetch_add(1, std::memory_order_release);
				return i;
			}
		}
		return kNoFallbackSlot;
	}

	void ReleaseFallbackOuterThread(size_t slot) noexcept
	{
		if (slot >= kFallbackThreadSlots)
			return;
		fallback_outer_threads_[slot].store(0, std::memory_order_release);
		fallback_outer_count_.fetch_sub(1, std::memory_order_release);
	}
	template <typename PresentAdapter> class ScopedQuirkProtection
	{
	  public:
		explicit ScopedQuirkProtection(PresentAdapter &adapter) noexcept
		    : adapter_(adapter), previous_(adapter.GetHookingQuirkProtection())
		{
			adapter_.SetHookingQuirkProtection(true);
		}
		~ScopedQuirkProtection() noexcept
		{
			adapter_.SetHookingQuirkProtection(previous_);
		}
		ScopedQuirkProtection(const ScopedQuirkProtection &) = delete;
		ScopedQuirkProtection &operator=(const ScopedQuirkProtection &) = delete;
		ScopedQuirkProtection(ScopedQuirkProtection &&) = delete;
		ScopedQuirkProtection &operator=(ScopedQuirkProtection &&) = delete;

	  private:
		PresentAdapter &adapter_;
		bool previous_;
	};

	template <typename PresentAdapter> class ScopedOuterFrame
	{
	  public:
		ScopedOuterFrame(SwapChainFrameCoordinatorCore &core, SwapChainFrameState &state, PresentAdapter &adapter,
		                 void *chain) noexcept
		    : core_(core), state_(state), adapter_(adapter), previous_chain_(adapter.GetThreadOuterChain()),
		      tls_updated_(adapter.SetThreadOuterChain(chain) && adapter.GetThreadOuterChain() == chain),
		      fallback_slot_(kNoFallbackSlot), is_top_level_(false)
		{
			state_.active_outer_frames_.fetch_add(1, std::memory_order_acq_rel);
			const uint32_t thread_id = adapter_.CurrentThreadId();
			const bool already_nested = previous_chain_ != nullptr || core_.HasFallbackOuterThread(thread_id);
			if (tls_updated_)
			{
				is_top_level_ = !already_nested;
			}
			else if (!already_nested)
			{
				fallback_slot_ = core_.TryAcquireFallbackOuterThread(thread_id);
				is_top_level_ = fallback_slot_ != kNoFallbackSlot;
			}
		}
		~ScopedOuterFrame() noexcept
		{
			if (tls_updated_)
				adapter_.SetThreadOuterChain(previous_chain_);
			else if (fallback_slot_ != kNoFallbackSlot)
				core_.ReleaseFallbackOuterThread(fallback_slot_);
			state_.active_outer_frames_.fetch_sub(1, std::memory_order_acq_rel);
		}
		ScopedOuterFrame(const ScopedOuterFrame &) = delete;
		ScopedOuterFrame &operator=(const ScopedOuterFrame &) = delete;
		ScopedOuterFrame(ScopedOuterFrame &&) = delete;
		ScopedOuterFrame &operator=(ScopedOuterFrame &&) = delete;

		bool IsTopLevel() const noexcept
		{
			return is_top_level_;
		}

	  private:
		SwapChainFrameCoordinatorCore &core_;
		SwapChainFrameState &state_;
		PresentAdapter &adapter_;
		void *previous_chain_;
		bool tls_updated_;
		size_t fallback_slot_;
		bool is_top_level_;
	};

	template <typename PresentAdapter> static auto InvokeProtectedPresent(PresentAdapter &adapter)
	{
		auto call_protected = [&adapter]()
		{
			const ScopedQuirkProtection<PresentAdapter> quirk_guard(adapter);
			return adapter.InvokePresent();
		};
		const auto hr = call_protected();
		adapter.OnPresentResult(hr);
		return hr;
	}

	template <typename PresentAdapter> static auto ExecutePresentPhases(bool run_frame_actions, PresentAdapter &adapter)
	{
		if (run_frame_actions)
			adapter.RunPrePresent();

		const auto hr = InvokeProtectedPresent(adapter);

		if (run_frame_actions)
			adapter.RunPostPresent();

		return hr;
	}

	SwapChainFrameOwnerSlot owned_slot_;
	SwapChainFrameOwnerSlot *owner_slot_;
	std::atomic<bool> election_lock_{false};
	std::atomic<uint32_t> fallback_outer_count_{0};
	std::array<std::atomic<uint32_t>, kFallbackThreadSlots> fallback_outer_threads_{};
};

static_assert(std::is_trivially_destructible_v<SwapChainFrameCoordinatorCore>,
              "SwapChainFrameCoordinatorCore must remain trivially destructible");

#ifdef _WIN32
class HackerSwapChain;

// Production runtime facade connecting HackerSwapChain and the outer-proxy
// Present/Present1 detours to SwapChainFrameCoordinatorCore.
class SwapChainFrameCoordinator
{
  public:
	SwapChainFrameCoordinator() = delete;

	static void RegisterSwapChain(HackerSwapChain *chain) noexcept;
	static void RetireSwapChain(const HackerSwapChain *chain) noexcept;
	static void ObservePresentSlots(HackerSwapChain *chain) noexcept;
	static HRESULT ExecutePresent(HackerSwapChain *chain, UINT sync_interval, UINT flags);
	static HRESULT ExecutePresent1(HackerSwapChain *chain, UINT sync_interval, UINT present_flags,
	                               const DXGI_PRESENT_PARAMETERS *present_parameters);

  private:
	struct Impl;
};
#endif

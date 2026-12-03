// Include before util.h (or any header that includes util.h) to get pretty
// version of LockResourceCreationMode:
#include "lock.h"

#include "SwapChainFrameCoordinator.h"

#include "HackerDXGI.h"
#include "HookedDXGI.h"
#include "DLLMainHook.h"
#include "globals.h"
#include "CommandList.h"
#include "profiling.h"
#include "log.h"
#include "util.h"

#include <new>

// -----------------------------------------------------------------------------
// EDUP can replace the wrapper's Present and never call the saved method. Hook
// that replacement rather than treating D3D12 presents or buffer reads as frame
// ticks. Generated frames and repeated GetBuffer calls are not game frames.
namespace
{
using ProxyPresentFn = HRESULT(STDMETHODCALLTYPE *)(IDXGISwapChain *, UINT, UINT);
using ProxyPresent1Fn = HRESULT(STDMETHODCALLTYPE *)(IDXGISwapChain1 *, UINT, UINT, const DXGI_PRESENT_PARAMETERS *);

ProxyPresentFn s_proxy_present = nullptr;
ProxyPresent1Fn s_proxy_present1 = nullptr;
void *s_proxy_target = nullptr;
void *s_proxy_target1 = nullptr;
SRWLOCK s_proxy_hook_lock = SRWLOCK_INIT;

// Constant-initialized and trivially destructible so ProxyFrameOwner::Release
// remains safe even if DXGI destroys private data after DLL/CRT teardown.
SwapChainFrameOwnerSlot s_runtime_owner_slot{};

constexpr GUID kFrameOwnerGuid = {0x947bd476, 0x69e4, 0x4962, {0xbd, 0x4f, 0x46, 0x12, 0xb2, 0xd3, 0x1b, 0xe9}};

class ScopedSrwLockExclusive
{
  public:
	explicit ScopedSrwLockExclusive(SRWLOCK &lock) noexcept : lock_(lock)
	{
		AcquireSRWLockExclusive(&lock_);
	}
	~ScopedSrwLockExclusive() noexcept
	{
		ReleaseSRWLockExclusive(&lock_);
	}
	ScopedSrwLockExclusive(const ScopedSrwLockExclusive &) = delete;
	ScopedSrwLockExclusive &operator=(const ScopedSrwLockExclusive &) = delete;
	ScopedSrwLockExclusive(ScopedSrwLockExclusive &&) = delete;
	ScopedSrwLockExclusive &operator=(ScopedSrwLockExclusive &&) = delete;

  private:
	SRWLOCK &lock_;
};

// Win32 TLS slot holding the active outer-proxy chain pointer directly (no
// per-thread heap allocation, avoiding C++ thread_local delay-load hazards per
// globals.h and needing no per-thread DLL_THREAD_DETACH cleanup).
class CoordinatorTlsSlot
{
  public:
	CoordinatorTlsSlot() noexcept = default;
	~CoordinatorTlsSlot() noexcept
	{
		const DWORD index = slot_.exchange(TLS_OUT_OF_INDEXES, std::memory_order_acq_rel);
		if (index != TLS_OUT_OF_INDEXES)
			TlsFree(index);
	}
	CoordinatorTlsSlot(const CoordinatorTlsSlot &) = delete;
	CoordinatorTlsSlot &operator=(const CoordinatorTlsSlot &) = delete;
	CoordinatorTlsSlot(CoordinatorTlsSlot &&) = delete;
	CoordinatorTlsSlot &operator=(CoordinatorTlsSlot &&) = delete;

	void *Get() const noexcept
	{
		const DWORD index = slot_.load(std::memory_order_acquire);
		if (index == TLS_OUT_OF_INDEXES)
			return nullptr;
		return TlsGetValue(index);
	}

	bool Set(void *value) noexcept
	{
		DWORD index = slot_.load(std::memory_order_acquire);
		if (index == TLS_OUT_OF_INDEXES)
		{
			if (!value)
				return true;
			index = EnsureAllocated();
			if (index == TLS_OUT_OF_INDEXES)
				return false;
		}
		return TlsSetValue(index, value) != FALSE;
	}

  private:
	static BOOL WINAPI AllocateSlotCallback(PINIT_ONCE, PVOID parameter, PVOID *) noexcept
	{
		auto *self = static_cast<CoordinatorTlsSlot *>(parameter);
		const DWORD allocated = TlsAlloc();
		if (allocated == TLS_OUT_OF_INDEXES)
			return FALSE;
		self->slot_.store(allocated, std::memory_order_release);
		return TRUE;
	}

	DWORD EnsureAllocated() noexcept
	{
		static_assert(std::is_convertible_v<decltype(&AllocateSlotCallback), PINIT_ONCE_FN>,
		              "AllocateSlotCallback must match Win32 PINIT_ONCE_FN");
		InitOnceExecuteOnce(&init_once_, &AllocateSlotCallback, this, nullptr);
		return slot_.load(std::memory_order_acquire);
	}

	INIT_ONCE init_once_ = INIT_ONCE_STATIC_INIT;
	std::atomic<DWORD> slot_{TLS_OUT_OF_INDEXES};
};

CoordinatorTlsSlot s_outer_chain_tls;

// Native SwapChain2/3/4 references can outlive the wrapper's last Release. This
// callback follows the native object's lifetime. Like resource retirement, it
// must remain safe after DLL/CRT teardown: zero G, zero logging, zero STL, and
// zero CRT delete.
class ProxyFrameOwner final : public IUnknown
{
  public:
	ProxyFrameOwner(const void *owner, SwapChainFrameOwnerSlot *slot, HANDLE allocation_heap) noexcept
	    : wrapper_(owner), owner_slot_(slot), heap_(allocation_heap)
	{
	}

	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **object) override
	{
		if (!object)
			return E_POINTER;
		*object = nullptr;
		if (iid != __uuidof(IUnknown))
			return E_NOINTERFACE;
		*object = static_cast<IUnknown *>(this);
		AddRef();
		return S_OK;
	}

	ULONG STDMETHODCALLTYPE AddRef() override
	{
		return static_cast<ULONG>(InterlockedIncrement(&references_));
	}

	ULONG STDMETHODCALLTYPE Release() override
	{
		const ULONG remaining = static_cast<ULONG>(InterlockedDecrement(&references_));
		if (remaining != 0)
			return remaining;
		if (owner_slot_)
			owner_slot_->Retire(wrapper_);
		HANDLE allocation_heap = heap_;
		this->~ProxyFrameOwner();
		HeapFree(allocation_heap, 0, this);
		return 0;
	}

	ProxyFrameOwner(const ProxyFrameOwner &) = delete;
	ProxyFrameOwner &operator=(const ProxyFrameOwner &) = delete;
	ProxyFrameOwner(ProxyFrameOwner &&) = delete;
	ProxyFrameOwner &operator=(ProxyFrameOwner &&) = delete;

  private:
	~ProxyFrameOwner() noexcept = default;

	LONG references_ = 1;
	const void *wrapper_;
	SwapChainFrameOwnerSlot *owner_slot_;
	HANDLE heap_;
};

HRESULT AttachProxyFrameOwner(IDXGISwapChain1 *native, const void *wrapper, SwapChainFrameOwnerSlot *slot) noexcept
{
	if (!native || !wrapper || !slot)
		return E_INVALIDARG;
	HANDLE heap = GetProcessHeap();
	if (!heap)
		return E_OUTOFMEMORY;
	void *memory = HeapAlloc(heap, 0, sizeof(ProxyFrameOwner));
	if (!memory)
		return E_OUTOFMEMORY;
	auto *owner = new (memory) ProxyFrameOwner(wrapper, slot, heap);
	const HRESULT hr = native->SetPrivateDataInterface(kFrameOwnerGuid, owner);
	owner->Release();
	return hr;
}

void *AllocationBase(const void *address) noexcept
{
	if (!address)
		return nullptr;
	MEMORY_BASIC_INFORMATION memory{};
	return VirtualQuery(address, &memory, sizeof(memory)) ? memory.AllocationBase : nullptr;
}

// If Present reported that the device was removed, reset or hung, log the
// HRESULT and the device's removal reason once so field logs can identify
// driver resets. We deliberately still run the post-present command list:
// it restores wrapper state changed by the pre-present list, and skipping it
// blindly could leave that state corrupted for a game that recovers.
void LogPresentDeviceLossOnce(HackerDevice *device, HRESULT present_hr) noexcept
{
	if (present_hr != DXGI_ERROR_DEVICE_REMOVED && present_hr != DXGI_ERROR_DEVICE_RESET &&
	    present_hr != DXGI_ERROR_DEVICE_HUNG)
		return;

	static LONG logged = 0;
	if (InterlockedExchange(&logged, 1) != 0)
		return;

	HRESULT reason = E_FAIL;
	if (device && device->GetPassThroughOrigDevice1())
		reason = device->GetPassThroughOrigDevice1()->GetDeviceRemovedReason();

	LogInfo("*** Present returned device-loss HRESULT=0x%08lx, GetDeviceRemovedReason=0x%08lx\n",
	        static_cast<unsigned long>(present_hr), static_cast<unsigned long>(reason));
	if (LogFile)
		fflush(LogFile);
}
} // namespace

struct SwapChainFrameCoordinator::Impl
{
	static SwapChainFrameCoordinatorCore &Core() noexcept
	{
		static SwapChainFrameCoordinatorCore core(&s_runtime_owner_slot);
		return core;
	}

	template <typename PresentFn> class RuntimePresentAdapter
	{
	  public:
		RuntimePresentAdapter(HackerSwapChain *chain, PresentFn &invoke_present) noexcept
		    : chain_(chain), invoke_present_(invoke_present)
		{
		}

		void *GetThreadOuterChain() const noexcept
		{
			return s_outer_chain_tls.Get();
		}

		bool SetThreadOuterChain(void *chain) noexcept
		{
			return s_outer_chain_tls.Set(chain);
		}

		uint32_t CurrentThreadId() const noexcept
		{
			return static_cast<uint32_t>(GetCurrentThreadId());
		}

		bool GetHookingQuirkProtection() noexcept
		{
			if (!tls_)
				tls_ = get_tls();
			return tls_->hooking_quirk_protection;
		}

		void SetHookingQuirkProtection(bool value) noexcept
		{
			if (!tls_)
				tls_ = get_tls();
			tls_->hooking_quirk_protection = value;
		}

		void RunPrePresent()
		{
			Profiling::State state{};
			// Profiling::mode may change during RunFrameActions (e.g. reload), so copy it once.
			profiling_ = Profiling::mode == Profiling::Mode::SUMMARY;
			if (profiling_)
				Profiling::start(&state);

			// Every presented frame, run hunting, snapshots, input overrides, presets, transitions, and reload.
			chain_->RunFrameActions();

			if (profiling_)
				Profiling::end(&state, &Profiling::present_overhead);
		}

		HRESULT InvokePresent()
		{
			return invoke_present_();
		}

		void OnPresentResult(HRESULT hr) noexcept
		{
			LogPresentDeviceLossOnce(chain_->mHackerDevice, hr);
		}

		void RunPostPresent()
		{
			Profiling::State state{};
			if (profiling_)
				Profiling::start(&state);

			G->bb_is_upscaling_bb = !!G->SCREEN_UPSCALING && G->upscaling_command_list_using_explicit_bb_flip;

			// Run the post-present command list even when presentation fails so state
			// changed in the pre-present command list is restored cleanly.
			RunCommandList(chain_->mHackerDevice, chain_->mHackerContext, &G->post_present_command_list, nullptr, true);

			if (profiling_)
				Profiling::end(&state, &Profiling::present_overhead);
		}

	  private:
		HackerSwapChain *chain_;
		PresentFn &invoke_present_;
		TLS *tls_ = nullptr;
		bool profiling_ = false;
	};

	class RuntimeHookAdapter
	{
	  public:
		bool ResolveOwnModule() noexcept
		{
			own_module_ = AllocationBase(reinterpret_cast<void *>(&ProxyPresentBoundary));
			return own_module_ != nullptr;
		}

		bool IsOwnModuleAddress(const void *address) const noexcept
		{
			return AllocationBase(address) == own_module_;
		}

		void InstallForeignHooks(void *present_slot, bool hook_present, void *present1_slot, bool hook_present1)
		{
			static_assert(std::is_same_v<decltype(&ProxyPresentBoundary), ProxyPresentFn>,
			              "ProxyPresentBoundary signature must match IDXGISwapChain::Present");
			static_assert(std::is_same_v<decltype(&ProxyPresent1Boundary), ProxyPresent1Fn>,
			              "ProxyPresent1Boundary signature must match IDXGISwapChain1::Present1");

			const ScopedSrwLockExclusive lock(s_proxy_hook_lock);
			if (hook_present && !s_proxy_target)
			{
				SIZE_T id = 0;
				const DWORD error = cHookMgr.Hook(&id, reinterpret_cast<void **>(&s_proxy_present), present_slot,
				                                  reinterpret_cast<void *>(&ProxyPresentBoundary), 0);
				if (error == ERROR_SUCCESS)
				{
					s_proxy_target = present_slot;
					LogInfo("Outer proxy Present frame boundary installed\n");
				}
				else
				{
					LogInfo("*** Outer proxy Present hook failed: %lu\n", error);
				}
			}
			if (hook_present1 && !s_proxy_target1)
			{
				SIZE_T id = 0;
				const DWORD error = cHookMgr.Hook(&id, reinterpret_cast<void **>(&s_proxy_present1), present1_slot,
				                                  reinterpret_cast<void *>(&ProxyPresent1Boundary), 0);
				if (error == ERROR_SUCCESS)
				{
					s_proxy_target1 = present1_slot;
					LogInfo("Outer proxy Present1 frame boundary installed\n");
				}
				else
				{
					LogInfo("*** Outer proxy Present1 hook failed: %lu\n", error);
				}
			}
		}

	  private:
		void *own_module_ = nullptr;
	};

	template <typename PresentFn>
	static HRESULT ExecuteDirectPresent(HackerSwapChain *chain, UINT sync_interval, UINT flags, const char *api_name,
	                                    PresentFn &&invoke_present)
	{
		if (!chain || !chain->mOrigSwapChain1)
			return E_INVALIDARG;

		const bool log_direct = gLogDebug && !SwapChainFrameCoordinatorCore::ShouldSuppressDirectPresent(
		                                         chain->mFrameState, s_outer_chain_tls.Get());
		if (log_direct)
		{
			LogDebug("HackerSwapChain::%s(%s@%p) called\n", api_name, type_name(chain), chain);
			LogDebug("  SyncInterval = %u\n", sync_interval);
			LogDebug("  Flags = %u\n", flags);
		}

		RuntimePresentAdapter<PresentFn> adapter(chain, invoke_present);
		const bool is_test_present = (flags & DXGI_PRESENT_TEST) != 0;
		const HRESULT hr = Core().ExecuteDirectPresent(chain->mFrameState, is_test_present, adapter);

		if (log_direct)
			LogDebug("  returns %lx\n", static_cast<unsigned long>(hr));

		return hr;
	}

	template <typename PresentFn>
	static HRESULT ExecuteOuterPresent(IUnknown *object, UINT flags, PresentFn &&invoke_present)
	{
		if (!object)
			return invoke_present();

		HackerSwapChain *candidate = nullptr;
		if (FAILED(object->QueryInterface(IID_EdhmProxyFrame, reinterpret_cast<void **>(&candidate))) || !candidate)
			return invoke_present();

		class ComReleaseGuard
		{
		  public:
			explicit ComReleaseGuard(HackerSwapChain *chain) noexcept : chain_(chain) {}
			~ComReleaseGuard() noexcept
			{
				chain_->Release();
			}
			ComReleaseGuard(const ComReleaseGuard &) = delete;
			ComReleaseGuard &operator=(const ComReleaseGuard &) = delete;
			ComReleaseGuard(ComReleaseGuard &&) = delete;
			ComReleaseGuard &operator=(ComReleaseGuard &&) = delete;

		  private:
			HackerSwapChain *chain_;
		};

		const ComReleaseGuard release_guard(candidate);
		RuntimePresentAdapter<PresentFn> adapter(candidate, invoke_present);
		const bool is_test_present = (flags & DXGI_PRESENT_TEST) != 0;
		return Core().ExecuteOuterPresent(candidate, candidate->mFrameState, is_test_present, adapter);
	}

	static HRESULT STDMETHODCALLTYPE ProxyPresentBoundary(IDXGISwapChain *chain, UINT interval, UINT flags)
	{
		if (!s_proxy_present)
			return E_UNEXPECTED;
		return ExecuteOuterPresent(chain, flags,
		                           [chain, interval, flags] { return s_proxy_present(chain, interval, flags); });
	}

	static HRESULT STDMETHODCALLTYPE ProxyPresent1Boundary(IDXGISwapChain1 *chain, UINT interval, UINT flags,
	                                                       const DXGI_PRESENT_PARAMETERS *parameters)
	{
		if (!s_proxy_present1)
			return E_UNEXPECTED;
		return ExecuteOuterPresent(chain, flags, [chain, interval, flags, parameters]
		                           { return s_proxy_present1(chain, interval, flags, parameters); });
	}
};

void SwapChainFrameCoordinator::RegisterSwapChain(HackerSwapChain *chain) noexcept
{
	if (!chain || !chain->mOrigSwapChain1)
		return;
	const HRESULT tracking = AttachProxyFrameOwner(chain->mOrigSwapChain1, chain, &s_runtime_owner_slot);
	const bool tracked = SUCCEEDED(tracking);
	Impl::Core().RegisterChain(chain, chain->mFrameState, tracked);
	if (!tracked)
		LogInfo("*** Native swap-chain lifetime tracking failed: 0x%08lx\n", static_cast<unsigned long>(tracking));
}

void SwapChainFrameCoordinator::RetireSwapChain(const HackerSwapChain *chain) noexcept
{
	Impl::Core().RetireChain(chain);
}

void SwapChainFrameCoordinator::ObservePresentSlots(HackerSwapChain *chain) noexcept
{
	if (!chain)
		return;
	void *present_slot = lpvtbl_Present(chain);
	void *present1_slot = lpvtbl_Present1(chain);

	Impl::RuntimeHookAdapter hook_adapter;
	SwapChainFrameCoordinatorCore::ObservePresentSlots(chain->mFrameState, present_slot, present1_slot, hook_adapter);
}

HRESULT SwapChainFrameCoordinator::ExecutePresent(HackerSwapChain *chain, UINT sync_interval, UINT flags)
{
	return Impl::ExecuteDirectPresent(chain, sync_interval, flags, "Present", [chain, sync_interval, flags]
	                                  { return chain->mOrigSwapChain1->Present(sync_interval, flags); });
}

HRESULT SwapChainFrameCoordinator::ExecutePresent1(HackerSwapChain *chain, UINT sync_interval, UINT present_flags,
                                                   const DXGI_PRESENT_PARAMETERS *present_parameters)
{
	return Impl::ExecuteDirectPresent(
	    chain, sync_interval, present_flags, "Present1", [chain, sync_interval, present_flags, present_parameters]
	    { return chain->mOrigSwapChain1->Present1(sync_interval, present_flags, present_parameters); });
}

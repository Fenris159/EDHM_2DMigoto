#pragma once

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>
#include <vector>

// Shared helpers for CINTERFACE COM vtable hooking in HookedDevice.cpp and
// HookedContext.cpp:
//   - VtableHookOnce: thread-safe one-time hook installation backed by Win32
//     INIT_ONCE (InitOnceExecuteOnce) plus an acquire/release installed flag.
//   - SnapshotVtable: safe vtable copy bounded by BaseVtbl when the derived
//     interface (e.g. ID3D11Device1 / ID3D11DeviceContext1) is unavailable.
//   - ReentrantSrwLock / SharedHookedInterfaceLock: shared reader-writer lock
//     supporting concurrent shared lookups and re-entrant exclusive retirement.
//   - HookedInterfaceMap: lock-protected original->wrapper mapping with an
//     inline fast table so hot-path lookups avoid hashing and heap indirection.
//   - ComVtblMemberTraits: STDMETHODCALLTYPE-preserving detour and trampoline
//     thunks generated directly from CINTERFACE vtable member pointers.
//   - VtableHookInstaller: target-address deduplication and rollback so COM
//     vtable entries folded by Win32 MSVC ICF are never double-hooked.

class VtableHookOnce
{
  public:
	VtableHookOnce() = default;
	VtableHookOnce(const VtableHookOnce &) = delete;
	VtableHookOnce &operator=(const VtableHookOnce &) = delete;
	VtableHookOnce(VtableHookOnce &&) = delete;
	VtableHookOnce &operator=(VtableHookOnce &&) = delete;

	template <typename Fn> bool Execute(Fn &&install_fn)
	{
		if (installed_.load(std::memory_order_acquire))
			return true;

		using Callable = std::remove_reference_t<Fn>;
		CallbackContext<Callable> ctx{this, &install_fn};
		return InitOnceExecuteOnce(&once_, &InvokeCallback<Callable>, &ctx, nullptr) != FALSE;
	}

	bool IsInstalled() const noexcept
	{
		return installed_.load(std::memory_order_acquire);
	}

  private:
	template <typename Fn> struct CallbackContext
	{
		VtableHookOnce *self;
		Fn *fn;
	};

	template <typename Fn> static BOOL WINAPI InvokeCallback(PINIT_ONCE, PVOID parameter, PVOID *)
	{
		auto *ctx = static_cast<CallbackContext<Fn> *>(parameter);
		if constexpr (std::is_same_v<decltype((*ctx->fn)()), bool>)
		{
			if (!(*ctx->fn)())
				return FALSE;
		}
		else
		{
			(*ctx->fn)();
		}
		ctx->self->installed_.store(true, std::memory_order_release);
		return TRUE;
	}

	INIT_ONCE once_ = INIT_ONCE_STATIC_INIT;
	std::atomic<bool> installed_{false};
};

// Reader-writer lock that stays concurrent on shared lookups while allowing
// the exclusive owner thread to re-enter both shared and exclusive acquisitions
// (e.g. when orig_vtable.Release internally invokes another hooked COM method
// on the same thread). Trivially destructible so process-exit releases remain
// safe after CRT teardown.
class ReentrantSrwLock
{
  public:
	constexpr ReentrantSrwLock() noexcept = default;
	ReentrantSrwLock(const ReentrantSrwLock &) = delete;
	ReentrantSrwLock &operator=(const ReentrantSrwLock &) = delete;
	ReentrantSrwLock(ReentrantSrwLock &&) = delete;
	ReentrantSrwLock &operator=(ReentrantSrwLock &&) = delete;

	void LockShared() noexcept
	{
		if (owner_thread_.load(std::memory_order_relaxed) == GetCurrentThreadId())
		{
			++exclusive_depth_;
			return;
		}
		AcquireSRWLockShared(&lock_);
	}

	void UnlockShared() noexcept
	{
		if (owner_thread_.load(std::memory_order_relaxed) == GetCurrentThreadId())
		{
			--exclusive_depth_;
			return;
		}
		ReleaseSRWLockShared(&lock_);
	}

	void LockExclusive() noexcept
	{
		const DWORD tid = GetCurrentThreadId();
		if (owner_thread_.load(std::memory_order_relaxed) == tid)
		{
			++exclusive_depth_;
			return;
		}
		AcquireSRWLockExclusive(&lock_);
		owner_thread_.store(tid, std::memory_order_relaxed);
		exclusive_depth_ = 1;
	}

	void UnlockExclusive() noexcept
	{
		if (--exclusive_depth_ == 0)
		{
			owner_thread_.store(0, std::memory_order_relaxed);
			ReleaseSRWLockExclusive(&lock_);
		}
	}

	class SharedGuard
	{
	  public:
		explicit SharedGuard(ReentrantSrwLock &lock) noexcept : lock_(lock)
		{
			lock_.LockShared();
		}
		~SharedGuard()
		{
			lock_.UnlockShared();
		}
		SharedGuard(const SharedGuard &) = delete;
		SharedGuard &operator=(const SharedGuard &) = delete;

	  private:
		ReentrantSrwLock &lock_;
	};

	class ExclusiveGuard
	{
	  public:
		explicit ExclusiveGuard(ReentrantSrwLock &lock) noexcept : lock_(lock)
		{
			lock_.LockExclusive();
		}
		~ExclusiveGuard()
		{
			lock_.UnlockExclusive();
		}
		ExclusiveGuard(const ExclusiveGuard &) = delete;
		ExclusiveGuard &operator=(const ExclusiveGuard &) = delete;

	  private:
		ReentrantSrwLock &lock_;
	};

  private:
	SRWLOCK lock_ = SRWLOCK_INIT;
	std::atomic<DWORD> owner_thread_{0};
	uint32_t exclusive_depth_ = 0;
};

static_assert(std::is_trivially_destructible_v<ReentrantSrwLock>,
              "ReentrantSrwLock must remain trivially destructible for shutdown safety");

// Single lock shared by HookedDevice and HookedContext so cross-interface
// re-entry during orig_vtable.Release cannot form an AB/BA lock-order cycle.
inline ReentrantSrwLock &SharedHookedInterfaceLock() noexcept
{
	static ReentrantSrwLock lock;
	return lock;
}

class HookedInterfaceMap
{
  public:
	explicit HookedInterfaceMap(ReentrantSrwLock &lock) noexcept : lock_(lock) {}
	HookedInterfaceMap(const HookedInterfaceMap &) = delete;
	HookedInterfaceMap &operator=(const HookedInterfaceMap &) = delete;
	HookedInterfaceMap(HookedInterfaceMap &&) = delete;
	HookedInterfaceMap &operator=(HookedInterfaceMap &&) = delete;

	void Insert(void *orig, void *wrapper)
	{
		const ReentrantSrwLock::ExclusiveGuard guard(lock_);
		for (size_t i = 0; i < inline_count_; ++i)
		{
			if (inline_entries_[i].orig == orig)
			{
				inline_entries_[i].wrapper = wrapper;
				return;
			}
		}
		for (auto &entry : overflow_)
		{
			if (entry.orig == orig)
			{
				entry.wrapper = wrapper;
				return;
			}
		}
		if (inline_count_ < kInlineCapacity)
			inline_entries_[inline_count_++] = {orig, wrapper};
		else
			overflow_.push_back({orig, wrapper});
	}

	void *Lookup(void *orig) const noexcept
	{
		const ReentrantSrwLock::SharedGuard guard(lock_);
		for (size_t i = 0; i < inline_count_; ++i)
		{
			if (inline_entries_[i].orig == orig)
				return inline_entries_[i].wrapper;
		}
		if (!overflow_.empty())
		{
			for (const auto &entry : overflow_)
			{
				if (entry.orig == orig)
					return entry.wrapper;
			}
		}
		return nullptr;
	}

	void EraseByWrapper(void *wrapper) noexcept
	{
		const ReentrantSrwLock::ExclusiveGuard guard(lock_);
		EraseByWrapperLocked(wrapper);
	}

	// Execute the underlying COM Release and erase all entries for wrapper
	// under the same exclusive lock so another thread allocating a new COM
	// object at the freed address cannot look up and dispatch to the retiring
	// wrapper before erasure completes.
	template <typename ReleaseFn> ULONG ReleaseAndRetire(void *wrapper, ReleaseFn &&release_fn)
	{
		const ReentrantSrwLock::ExclusiveGuard guard(lock_);
		const ULONG ref = release_fn();
		if (ref == 0)
			EraseByWrapperLocked(wrapper);
		return ref;
	}

  private:
	struct Entry
	{
		void *orig = nullptr;
		void *wrapper = nullptr;
	};

	void EraseByWrapperLocked(void *wrapper) noexcept
	{
		for (size_t i = 0; i < inline_count_;)
		{
			if (inline_entries_[i].wrapper == wrapper)
				inline_entries_[i] = inline_entries_[--inline_count_];
			else
				++i;
		}
		for (size_t i = 0; i < overflow_.size();)
		{
			if (overflow_[i].wrapper == wrapper)
			{
				overflow_[i] = overflow_.back();
				overflow_.pop_back();
			}
			else
			{
				++i;
			}
		}
	}

	static constexpr size_t kInlineCapacity = 16;
	ReentrantSrwLock &lock_;
	size_t inline_count_ = 0;
	Entry inline_entries_[kInlineCapacity]{};
	std::vector<Entry> overflow_;
};

template <typename MemberPtrType> struct ComVtblMemberTraits;

template <typename Vtbl, typename R, typename Iface, typename... Args>
struct ComVtblMemberTraits<R(STDMETHODCALLTYPE *(Vtbl::*))(Iface *, Args...)>
{
	using VtblType = Vtbl;
	using ReturnType = R;
	using IfaceType = Iface;
	using FnPtrType = R(STDMETHODCALLTYPE *)(Iface *, Args...);

	template <auto MemberPtr, auto LookupFn, const Vtbl *OrigVtbl>
	static R STDMETHODCALLTYPE Detour(Iface *This, Args... args)
	{
		if (Iface *const wrapper = LookupFn(This))
			return (wrapper->lpVtbl->*MemberPtr)(wrapper, args...);
		return (OrigVtbl->*MemberPtr)(This, args...);
	}

	template <typename Trampoline, auto MemberPtr, const Vtbl *OrigVtbl>
	static R STDMETHODCALLTYPE TrampolineCall(Iface *This, Args... args)
	{
		return (OrigVtbl->*MemberPtr)(reinterpret_cast<Trampoline *>(This)->orig_this, args...);
	}
};

template <typename BaseVtbl, typename DerivedVtbl>
inline void SnapshotVtable(DerivedVtbl &orig_vtable, const DerivedVtbl *source_vtable, bool has_derived_interface)
{
	static_assert(sizeof(DerivedVtbl) >= sizeof(BaseVtbl), "Derived vtable must not be smaller than base vtable");
	std::memset(&orig_vtable, 0, sizeof(DerivedVtbl));
	if (source_vtable == nullptr)
		return;

	const size_t copy_bytes = has_derived_interface ? sizeof(DerivedVtbl) : sizeof(BaseVtbl);
	std::memcpy(&orig_vtable, source_vtable, copy_bytes);
}

template <typename HookMgr> class VtableHookInstaller
{
  public:
	explicit VtableHookInstaller(HookMgr &hook_mgr, size_t initial_capacity = 64) : hook_mgr_(hook_mgr)
	{
		hooked_targets_.reserve(initial_capacity);
	}

	bool HookSlotRaw(void *slot_storage, void *target_addr, void *detour_addr)
	{
		if (slot_storage == nullptr || target_addr == nullptr || detour_addr == nullptr)
		{
			failed_ = true;
			return false;
		}

		void *previous_ptr = nullptr;
		std::memcpy(&previous_ptr, slot_storage, sizeof(previous_ptr));
		if (const HookedTarget *const existing = FindTarget(target_addr))
		{
			std::memcpy(slot_storage, &existing->orig_trampoline, sizeof(existing->orig_trampoline));
			slot_backups_.push_back({slot_storage, previous_ptr, existing->hook_id, false});
			return true;
		}

		SIZE_T hook_id = 0;
		// Populate orig_slot in place so the hook library writes the trampoline
		// before patching the target prologue, avoiding any window where a
		// concurrent call through the detour sees the pre-hook address.
		const DWORD err = hook_mgr_.Hook(&hook_id, static_cast<LPVOID *>(slot_storage), target_addr, detour_addr);
		void *written_trampoline = nullptr;
		std::memcpy(&written_trampoline, slot_storage, sizeof(written_trampoline));
		if (err != ERROR_SUCCESS || written_trampoline == nullptr)
		{
			std::memcpy(slot_storage, &previous_ptr, sizeof(previous_ptr));
			failed_ = true;
			return false;
		}

		hooked_targets_.push_back({target_addr, written_trampoline, hook_id, true});
		slot_backups_.push_back({slot_storage, previous_ptr, hook_id, false});
		return true;
	}

	template <typename OrigFn, typename TargetFn, typename DetourFn>
	bool HookSlot(OrigFn &orig_slot, TargetFn target_fn, DetourFn detour_fn)
	{
		static_assert(sizeof(OrigFn) == sizeof(void *), "COM vtable slot must be pointer-sized");
		return HookSlotRaw(reinterpret_cast<void *>(&orig_slot), reinterpret_cast<void *>(target_fn),
		                   reinterpret_cast<void *>(detour_fn));
	}

	template <typename BaseVtbl, typename DerivedVtbl>
	bool HookVtable(DerivedVtbl &orig_vtable, const DerivedVtbl *source_vtable, const DerivedVtbl &detour_vtable,
	                bool has_derived_interface)
	{
		static_assert(std::is_standard_layout_v<BaseVtbl>, "Base vtable must be standard-layout");
		static_assert(std::is_standard_layout_v<DerivedVtbl>, "Derived vtable must be standard-layout");
		static_assert(sizeof(DerivedVtbl) >= sizeof(BaseVtbl), "Derived vtable must not be smaller than base vtable");
		static_assert(sizeof(BaseVtbl) % sizeof(void *) == 0, "Base vtable must be pointer-aligned");
		static_assert(sizeof(DerivedVtbl) % sizeof(void *) == 0, "Derived vtable must be pointer-aligned");

		if (source_vtable == nullptr)
		{
			failed_ = true;
			return false;
		}

		const size_t slot_count = (has_derived_interface ? sizeof(DerivedVtbl) : sizeof(BaseVtbl)) / sizeof(void *);
		auto *const orig_slots = reinterpret_cast<unsigned char *>(&orig_vtable);
		const auto *const live_slots = reinterpret_cast<const unsigned char *>(source_vtable);
		const auto *const detour_slots = reinterpret_cast<const unsigned char *>(&detour_vtable);
		for (size_t i = 0; i < slot_count; ++i)
		{
			const size_t offset = i * sizeof(void *);
			void *target_addr = nullptr;
			void *detour_addr = nullptr;
			std::memcpy(&target_addr, live_slots + offset, sizeof(target_addr));
			std::memcpy(&detour_addr, detour_slots + offset, sizeof(detour_addr));
			if (!HookSlotRaw(orig_slots + offset, target_addr, detour_addr))
				return false;
		}
		return true;
	}

	bool Failed() const noexcept
	{
		return failed_;
	}

	bool Rollback() noexcept
	{
		bool all_unhooked = true;
		for (auto it = hooked_targets_.rbegin(); it != hooked_targets_.rend(); ++it)
		{
			if (!it->active)
				continue;
			if (hook_mgr_.Unhook(it->hook_id) == ERROR_SUCCESS)
				it->active = false;
			else
				all_unhooked = false;
		}
		for (auto it = slot_backups_.rbegin(); it != slot_backups_.rend(); ++it)
		{
			if (it->restored || IsHookActive(it->hook_id))
				continue;
			std::memcpy(it->slot_storage, &it->previous_ptr, sizeof(it->previous_ptr));
			it->restored = true;
		}
		hooked_targets_.erase(std::remove_if(hooked_targets_.begin(), hooked_targets_.end(),
		                                     [](const HookedTarget &entry) noexcept { return !entry.active; }),
		                      hooked_targets_.end());
		slot_backups_.erase(std::remove_if(slot_backups_.begin(), slot_backups_.end(),
		                                   [](const SlotBackup &entry) noexcept { return entry.restored; }),
		                    slot_backups_.end());
		return all_unhooked;
	}

	size_t HookedTargetCount() const noexcept
	{
		return hooked_targets_.size();
	}

  private:
	struct HookedTarget
	{
		void *target_addr;
		void *orig_trampoline;
		SIZE_T hook_id;
		bool active;
	};

	struct SlotBackup
	{
		void *slot_storage;
		void *previous_ptr;
		SIZE_T hook_id;
		bool restored;
	};

	const HookedTarget *FindTarget(void *target_addr) const noexcept
	{
		for (const auto &entry : hooked_targets_)
		{
			if (entry.active && entry.target_addr == target_addr)
				return &entry;
		}
		return nullptr;
	}

	bool IsHookActive(SIZE_T hook_id) const noexcept
	{
		for (const auto &entry : hooked_targets_)
		{
			if (entry.active && entry.hook_id == hook_id)
				return true;
		}
		return false;
	}

	HookMgr &hook_mgr_;
	std::vector<HookedTarget> hooked_targets_;
	std::vector<SlotBackup> slot_backups_;
	bool failed_ = false;
};

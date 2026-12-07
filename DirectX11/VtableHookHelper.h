#pragma once

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <type_traits>
#include <vector>

// Shared helpers for CINTERFACE COM vtable hooking in HookedDevice.cpp and
// HookedContext.cpp:
//   - VtableHookOnce: thread-safe one-time hook installation backed by Win32
//     INIT_ONCE (InitOnceExecuteOnce) plus an acquire/release installed flag.
//   - SnapshotVtable: safe vtable copy bounded by BaseVtbl when the derived
//     interface (e.g. ID3D11Device1 / ID3D11DeviceContext1) is unavailable.
//   - ReentrantSrwLock: reader-writer lock supporting concurrent shared reads
//     and same-thread re-entry for the exclusive holder.
//   - HookedWrapperSlot / HookedInterfaceMap: leaf-locked original->slot map
//     with per-wrapper retirement synchronization so native Release/callbacks
//     never block lookups on independent objects while reused addresses wait
//     until erasure completes.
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

// Per-wrapper retirement gate shared by the trampoline and all map entries
// (primary pointer + QI aliases) for that wrapper. Native orig_vtable.Release()
// and its SetPrivateDataInterface callbacks execute under this per-wrapper lock
// rather than HookedInterfaceMap's lookup lock, so independent devices/contexts
// never block each other while lookups on a reused address for the retiring
// slot serialize until erasure completes.
struct HookedWrapperSlot
{
	explicit HookedWrapperSlot(void *wrapper_ptr) noexcept : wrapper(wrapper_ptr) {}
	HookedWrapperSlot(const HookedWrapperSlot &) = delete;
	HookedWrapperSlot &operator=(const HookedWrapperSlot &) = delete;

	void *const wrapper;
	ReentrantSrwLock release_lock;
	std::atomic<uint32_t> in_release{0};
	std::atomic<bool> retired{false};
};

class HookedInterfaceMap
{
  public:
	HookedInterfaceMap() noexcept = default;
	~HookedInterfaceMap() = default;
	HookedInterfaceMap(const HookedInterfaceMap &) = delete;
	HookedInterfaceMap &operator=(const HookedInterfaceMap &) = delete;
	HookedInterfaceMap(HookedInterfaceMap &&) = delete;
	HookedInterfaceMap &operator=(HookedInterfaceMap &&) = delete;

	// Create a new HookedWrapperSlot and map orig -> slot.
	std::shared_ptr<HookedWrapperSlot> Insert(void *orig, void *wrapper)
	{
		auto slot = std::make_shared<HookedWrapperSlot>(wrapper);
		InsertSlot(orig, slot);
		return slot;
	}

	void InsertSlot(void *orig, const std::shared_ptr<HookedWrapperSlot> &slot)
	{
		if (!slot)
			return;
		std::shared_ptr<HookedWrapperSlot> replaced;
		{
			const ExclusiveMapGuard guard(map_lock_);
			InsertSlotLocked(orig, slot, replaced);
		}
	}

	// Map an additional QI alias pointer onto the existing non-retired slot for
	// wrapper so primary and alias pointers share the same retirement gate.
	bool InsertAlias(void *alias_orig, void *wrapper)
	{
		std::shared_ptr<HookedWrapperSlot> replaced;
		{
			const ExclusiveMapGuard guard(map_lock_);
			const std::shared_ptr<HookedWrapperSlot> existing = FindSlotByWrapperLocked(wrapper);
			if (!existing)
				return false;
			InsertSlotLocked(alias_orig, existing, replaced);
		}
		return true;
	}

	void *Lookup(void *orig) const noexcept
	{
		std::shared_ptr<HookedWrapperSlot> contending_slot;
		{
			const SharedMapGuard guard(map_lock_);
			const std::shared_ptr<HookedWrapperSlot> *const slot = FindSlotLocked(orig);
			if (slot == nullptr)
				return nullptr;
			// Fast path: no Release() is in flight for this slot. Because
			// ReleaseAndRetire removes the slot under ExclusiveMapGuard before
			// decrementing in_release, a lookup observing a reused address
			// freed inside Release() is guaranteed to see in_release != 0 or
			// not find the slot at all.
			if ((*slot)->in_release.load(std::memory_order_acquire) == 0)
				return (*slot)->retired.load(std::memory_order_acquire) ? nullptr : (*slot)->wrapper;
			contending_slot = *slot;
		}

		// Wait on this wrapper's per-slot lock (outside map_lock_) until its
		// in-flight Release() finishes and reports whether the slot retired.
		const ReentrantSrwLock::SharedGuard release_guard(contending_slot->release_lock);
		return contending_slot->retired.load(std::memory_order_acquire) ? nullptr : contending_slot->wrapper;
	}

	void EraseBySlot(const std::shared_ptr<HookedWrapperSlot> &slot) noexcept
	{
		if (!slot)
			return;
		// Keep a local owning reference so resetting matching entries under
		// map_lock_ cannot run ~HookedWrapperSlot() while the lock is held.
		const std::shared_ptr<HookedWrapperSlot> keep_alive = slot;
		const ExclusiveMapGuard guard(map_lock_);
		for (size_t i = 0; i < inline_count_;)
		{
			if (inline_entries_[i].slot == keep_alive)
			{
				inline_entries_[i] = std::move(inline_entries_[--inline_count_]);
				inline_entries_[inline_count_] = {};
			}
			else
			{
				++i;
			}
		}
		for (size_t i = 0; i < overflow_.size();)
		{
			if (overflow_[i].slot == keep_alive)
			{
				overflow_[i] = std::move(overflow_.back());
				overflow_.pop_back();
			}
			else
			{
				++i;
			}
		}
	}

	void EraseByWrapper(void *wrapper)
	{
		std::vector<std::shared_ptr<HookedWrapperSlot>> removed;
		{
			const ExclusiveMapGuard guard(map_lock_);
			for (size_t i = 0; i < inline_count_;)
			{
				if (inline_entries_[i].slot->wrapper == wrapper)
				{
					removed.push_back(std::move(inline_entries_[i].slot));
					inline_entries_[i] = std::move(inline_entries_[--inline_count_]);
					inline_entries_[inline_count_] = {};
				}
				else
				{
					++i;
				}
			}
			for (size_t i = 0; i < overflow_.size();)
			{
				if (overflow_[i].slot->wrapper == wrapper)
				{
					removed.push_back(std::move(overflow_[i].slot));
					overflow_[i] = std::move(overflow_.back());
					overflow_.pop_back();
				}
				else
				{
					++i;
				}
			}
		}
	}

	// Execute the underlying COM Release under only this slot's lock (never
	// holding map_lock_ across native destruction or SetPrivateDataInterface
	// callbacks), then mark retired and erase all entries for this slot before
	// releasing the per-slot lock.
	template <typename ReleaseFn>
	ULONG ReleaseAndRetire(const std::shared_ptr<HookedWrapperSlot> &slot, ReleaseFn &&release_fn)
	{
		const std::shared_ptr<HookedWrapperSlot> keep_alive = slot;
		const ReentrantSrwLock::ExclusiveGuard release_guard(keep_alive->release_lock);
		struct InReleaseScope
		{
			std::atomic<uint32_t> &counter;
			explicit InReleaseScope(std::atomic<uint32_t> &c) noexcept : counter(c)
			{
				counter.fetch_add(1, std::memory_order_acq_rel);
			}
			~InReleaseScope()
			{
				counter.fetch_sub(1, std::memory_order_release);
			}
		} in_release_scope(keep_alive->in_release);

		const ULONG ref = release_fn();
		if (ref == 0)
		{
			keep_alive->retired.store(true, std::memory_order_release);
			EraseBySlot(keep_alive);
		}
		return ref;
	}

  private:
	struct Entry
	{
		void *orig = nullptr;
		std::shared_ptr<HookedWrapperSlot> slot;
	};

	class SharedMapGuard
	{
	  public:
		explicit SharedMapGuard(SRWLOCK &lock) noexcept : lock_(lock)
		{
			AcquireSRWLockShared(&lock_);
		}
		~SharedMapGuard()
		{
			ReleaseSRWLockShared(&lock_);
		}
		SharedMapGuard(const SharedMapGuard &) = delete;
		SharedMapGuard &operator=(const SharedMapGuard &) = delete;

	  private:
		SRWLOCK &lock_;
	};

	class ExclusiveMapGuard
	{
	  public:
		explicit ExclusiveMapGuard(SRWLOCK &lock) noexcept : lock_(lock)
		{
			AcquireSRWLockExclusive(&lock_);
		}
		~ExclusiveMapGuard()
		{
			ReleaseSRWLockExclusive(&lock_);
		}
		ExclusiveMapGuard(const ExclusiveMapGuard &) = delete;
		ExclusiveMapGuard &operator=(const ExclusiveMapGuard &) = delete;

	  private:
		SRWLOCK &lock_;
	};

	const std::shared_ptr<HookedWrapperSlot> *FindSlotLocked(void *orig) const noexcept
	{
		for (size_t i = 0; i < inline_count_; ++i)
		{
			if (inline_entries_[i].orig == orig)
				return &inline_entries_[i].slot;
		}
		if (!overflow_.empty())
		{
			for (const auto &entry : overflow_)
			{
				if (entry.orig == orig)
					return &entry.slot;
			}
		}
		return nullptr;
	}

	std::shared_ptr<HookedWrapperSlot> FindSlotByWrapperLocked(void *wrapper) const noexcept
	{
		for (size_t i = 0; i < inline_count_; ++i)
		{
			const auto &slot = inline_entries_[i].slot;
			if (slot->wrapper == wrapper && !slot->retired.load(std::memory_order_acquire))
				return slot;
		}
		for (const auto &entry : overflow_)
		{
			if (entry.slot->wrapper == wrapper && !entry.slot->retired.load(std::memory_order_acquire))
				return entry.slot;
		}
		return nullptr;
	}

	void InsertSlotLocked(void *orig, const std::shared_ptr<HookedWrapperSlot> &slot,
	                      std::shared_ptr<HookedWrapperSlot> &replaced)
	{
		for (size_t i = 0; i < inline_count_; ++i)
		{
			if (inline_entries_[i].orig == orig)
			{
				if (inline_entries_[i].slot == slot)
					return;
				replaced = std::move(inline_entries_[i].slot);
				inline_entries_[i].slot = slot;
				return;
			}
		}
		for (auto &entry : overflow_)
		{
			if (entry.orig == orig)
			{
				if (entry.slot == slot)
					return;
				replaced = std::move(entry.slot);
				entry.slot = slot;
				return;
			}
		}
		if (inline_count_ < kInlineCapacity)
			inline_entries_[inline_count_++] = {orig, slot};
		else
			overflow_.push_back({orig, slot});
	}

	static constexpr size_t kInlineCapacity = 16;
	mutable SRWLOCK map_lock_ = SRWLOCK_INIT;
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

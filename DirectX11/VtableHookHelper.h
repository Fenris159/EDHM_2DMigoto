#pragma once

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <type_traits>
#include <vector>

// Shared helpers for CINTERFACE COM vtable hooking in HookedDevice.cpp and
// HookedContext.cpp:
//   - VtableHookOnce: thread-safe one-time hook installation backed by Win32
//     INIT_ONCE (InitOnceExecuteOnce) plus an acquire/release installed flag.
//   - SnapshotVtable: safe vtable copy bounded by BaseVtbl when the derived
//     interface (e.g. ID3D11Device1 / ID3D11DeviceContext1) is unavailable.
//   - VtableHookInstaller: target-address deduplication so COM vtable entries
//     folded by Win32 MSVC ICF are never double-hooked.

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

	template <typename OrigFn, typename TargetFn, typename DetourFn>
	bool HookSlot(OrigFn &orig_slot, TargetFn target_fn, DetourFn detour_fn)
	{
		static_assert(sizeof(OrigFn) == sizeof(void *), "COM vtable slot must be pointer-sized");
		if (target_fn == nullptr || detour_fn == nullptr)
		{
			failed_ = true;
			return false;
		}

		void *const target_addr = reinterpret_cast<void *>(target_fn);
		void *const slot_storage = reinterpret_cast<void *>(&orig_slot);
		void *previous_ptr = nullptr;
		std::memcpy(&previous_ptr, slot_storage, sizeof(previous_ptr));
		if (const HookedTarget *const existing = FindTarget(target_addr))
		{
			orig_slot = reinterpret_cast<OrigFn>(existing->orig_trampoline);
			slot_backups_.push_back({slot_storage, previous_ptr, existing->hook_id, false});
			return true;
		}

		const OrigFn previous_slot = orig_slot;
		SIZE_T hook_id = 0;
		// Populate orig_slot in place so the hook library writes the trampoline
		// before patching the target prologue, avoiding any window where a
		// concurrent call through the detour sees the pre-hook address.
		const DWORD err = hook_mgr_.Hook(&hook_id, static_cast<LPVOID *>(slot_storage), target_addr,
		                                 reinterpret_cast<LPVOID>(detour_fn));
		void *written_trampoline = nullptr;
		std::memcpy(&written_trampoline, &orig_slot, sizeof(written_trampoline));
		if (err != ERROR_SUCCESS || written_trampoline == nullptr)
		{
			orig_slot = previous_slot;
			failed_ = true;
			return false;
		}

		hooked_targets_.push_back({target_addr, written_trampoline, hook_id, true});
		slot_backups_.push_back({slot_storage, previous_ptr, hook_id, false});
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

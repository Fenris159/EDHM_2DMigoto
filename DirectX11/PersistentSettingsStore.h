#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

#include "PersistentSettingsState.h"

class CommandListVariable;

enum class PersistentSettingsDirtyFlags : uint32_t
{
	None = 0u,
	ValueChanged = 1u << 0,
	RewriteRequired = 1u << 1,
};

constexpr PersistentSettingsDirtyFlags operator|(PersistentSettingsDirtyFlags lhs,
                                                 PersistentSettingsDirtyFlags rhs) noexcept
{
	return static_cast<PersistentSettingsDirtyFlags>(static_cast<uint32_t>(lhs) | static_cast<uint32_t>(rhs));
}

constexpr PersistentSettingsDirtyFlags operator&(PersistentSettingsDirtyFlags lhs,
                                                 PersistentSettingsDirtyFlags rhs) noexcept
{
	return static_cast<PersistentSettingsDirtyFlags>(static_cast<uint32_t>(lhs) & static_cast<uint32_t>(rhs));
}

constexpr PersistentSettingsDirtyFlags operator~(PersistentSettingsDirtyFlags value) noexcept
{
	return static_cast<PersistentSettingsDirtyFlags>(~static_cast<uint32_t>(value));
}

constexpr bool HasAnyDirtyFlags(PersistentSettingsDirtyFlags value) noexcept
{
	return static_cast<uint32_t>(value) != 0u;
}

constexpr bool HasDirtyFlag(PersistentSettingsDirtyFlags value, PersistentSettingsDirtyFlags flag) noexcept
{
	return (static_cast<uint32_t>(value) & static_cast<uint32_t>(flag)) != 0u;
}

// Narrow injectable filesystem/lock seam for deterministic tests. Any null
// callback falls back to the Win32 production implementation (wfopen_ensuring_access,
// MoveFileExW with MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH, and DeleteFileW).
struct PersistentSettingsFileOps
{
	using OpenWriteFn = FILE *(*)(const wchar_t *path, void *context);
	using ReplaceFileFn = bool (*)(const wchar_t *temporary, const wchar_t *destination, void *context);
	using DeleteFileFn = bool (*)(const wchar_t *path, bool allow_missing, void *context);
	using BeforeLockFn = void (*)(void *context);

	OpenWriteFn open_write = nullptr;
	ReplaceFileFn replace_file = nullptr;
	DeleteFileFn delete_file = nullptr;
	BeforeLockFn before_lock = nullptr;
	void *context = nullptr;
};

// Cohesive owner of the persistent-settings lifecycle:
//   - Lock-free typed dirty flags (hot-path MarkValueChanged)
//   - Synchronized persistent-variable registry
//   - Unknown-settings reload grace policy and user_config namespace filtering
//   - Atomic temp-file write + flush/commit/close + MoveFileExW replacement
//   - Explicit wipe, autosave scheduling, and RAII reload save/load transactions
class PersistentSettingsStore
{
  public:
	using Values = PersistentSettingsState::Values;

	class ScopedFileOps
	{
	  public:
		ScopedFileOps(PersistentSettingsStore &store, const PersistentSettingsFileOps &ops) noexcept;
		~ScopedFileOps() noexcept;
		ScopedFileOps(const ScopedFileOps &) = delete;
		ScopedFileOps &operator=(const ScopedFileOps &) = delete;
		ScopedFileOps(ScopedFileOps &&) = delete;
		ScopedFileOps &operator=(ScopedFileOps &&) = delete;

	  private:
		PersistentSettingsStore &store_;
		PersistentSettingsFileOps previous_;
	};

	class VariablesLockGuard
	{
	  public:
		explicit VariablesLockGuard(const PersistentSettingsStore &store) noexcept;
		~VariablesLockGuard() noexcept;
		VariablesLockGuard(const VariablesLockGuard &) = delete;
		VariablesLockGuard &operator=(const VariablesLockGuard &) = delete;
		VariablesLockGuard(VariablesLockGuard &&) = delete;
		VariablesLockGuard &operator=(VariablesLockGuard &&) = delete;

	  private:
		const PersistentSettingsStore &store_;
	};

	// RAII transaction serializing preflight wipe/save -> config load ->
	// post-reload cleanup rewrite under the store's explicit SRWLOCK.
	// Failed preflight preserves pending values and signals cancellation.
	class ReloadTransaction
	{
	  public:
		~ReloadTransaction() noexcept;
		ReloadTransaction(const ReloadTransaction &) = delete;
		ReloadTransaction &operator=(const ReloadTransaction &) = delete;
		ReloadTransaction(ReloadTransaction &&) = delete;
		ReloadTransaction &operator=(ReloadTransaction &&) = delete;

		bool Cancelled() const noexcept
		{
			return cancelled_;
		}

		bool CommitPostLoad(float now_seconds);
		bool CommitPostLoad();

	  private:
		friend class PersistentSettingsStore;
		ReloadTransaction(PersistentSettingsStore &store, bool &cancelled, float now_seconds);

		PersistentSettingsStore &store_;
		bool lock_held_ = false;
		bool cancelled_ = false;
	};

	PersistentSettingsStore() noexcept = default;
	~PersistentSettingsStore() = default;
	PersistentSettingsStore(const PersistentSettingsStore &) = delete;
	PersistentSettingsStore &operator=(const PersistentSettingsStore &) = delete;
	PersistentSettingsStore(PersistentSettingsStore &&) = delete;
	PersistentSettingsStore &operator=(PersistentSettingsStore &&) = delete;

	// Hot-path lock-free dirty-flag operations.
	void MarkValueChanged() noexcept
	{
		dirty_flags_.fetch_or(static_cast<uint32_t>(PersistentSettingsDirtyFlags::ValueChanged),
		                      std::memory_order_acq_rel);
	}

	void MarkValueChangedIf(bool changed) noexcept
	{
		if (changed)
			MarkValueChanged();
	}

	void MarkRewriteRequired() noexcept
	{
		dirty_flags_.fetch_or(static_cast<uint32_t>(PersistentSettingsDirtyFlags::RewriteRequired),
		                      std::memory_order_acq_rel);
	}

	// Clears ValueChanged after the pre-[Constants] pass runs (which includes
	// d3dx_user.ini assignments), preserving RewriteRequired for cleanup saves.
	void AcknowledgeInitialConstantsLoad() noexcept
	{
		dirty_flags_.fetch_and(~static_cast<uint32_t>(PersistentSettingsDirtyFlags::ValueChanged),
		                       std::memory_order_acq_rel);
	}

	PersistentSettingsDirtyFlags DirtyFlags() const noexcept
	{
		return static_cast<PersistentSettingsDirtyFlags>(dirty_flags_.load(std::memory_order_acquire));
	}

	bool NeedsSave() const noexcept
	{
		return dirty_flags_.load(std::memory_order_acquire) != 0u;
	}

	bool NeedsRewrite() const noexcept
	{
		return HasDirtyFlag(DirtyFlags(), PersistentSettingsDirtyFlags::RewriteRequired);
	}

	// User-config path and load/grace lifecycle.
	void BeginLoad(const std::wstring &path);
	void SetUserConfigPath(const std::wstring &path);
	const std::wstring &UserConfigPath() const noexcept
	{
		return user_config_path_;
	}

	bool IsUserConfigNamespace(const std::wstring *ini_namespace) const noexcept
	{
		return ini_namespace && !user_config_path_.empty() && *ini_namespace == user_config_path_;
	}

	// Returns true when an assignment from the active user_config targets an
	// existing variable that is no longer persistent or is locked, marking
	// RewriteRequired so the stale entry is scrubbed on the next save.
	bool HandleIneligibleUserConfigTarget(const std::wstring *ini_namespace, bool eligible) noexcept;

	// Observes an assignment originating from ini_namespace. Returns false when
	// ini_namespace is not the active user_config. Otherwise remembers a valid
	// eligible scalar entry across the reload grace window or marks RewriteRequired.
	bool ObserveUserConfigAssignment(const std::wstring *ini_namespace, const std::wstring &name, float value,
	                                 bool eligible);

	// Observes an unrecognized command-list line. Returns false if not from
	// user_config; otherwise parses a scalar float and delegates to
	// ObserveUserConfigAssignment.
	bool ObserveUnknownUserConfigEntry(const std::wstring *ini_namespace, const std::wstring &key,
	                                   const std::wstring &raw_value);

	// Finishes a config load cycle. Marks RewriteRequired and returns true when
	// an unchanged unknown-settings set expires under clear_unknown=true.
	bool FinishLoad(bool clear_unknown);
	bool FinishLoad();

	const Values &UnknownValues() const noexcept
	{
		return unknown_state_.UnknownValues();
	}

	void ClearUnknownState();

	// Policy and autosave scheduling state (seconds, matching G->gTime and
	// [System] settings_auto_save_interval).
	void SetClearUnknownSettings(bool clear_unknown) noexcept
	{
		clear_unknown_settings_.store(clear_unknown, std::memory_order_relaxed);
	}

	bool ClearUnknownSettings() const noexcept
	{
		return clear_unknown_settings_.load(std::memory_order_relaxed);
	}

	void SetAutoSaveIntervalSeconds(int interval_seconds) noexcept;
	int AutoSaveIntervalSeconds() const noexcept
	{
		return autosave_interval_seconds_.load(std::memory_order_relaxed);
	}

	float LastSaveTimeSeconds() const noexcept
	{
		return last_save_time_.load(std::memory_order_relaxed);
	}

	void SetLastSaveTimeSeconds(float time_seconds) noexcept
	{
		last_save_time_.store(time_seconds, std::memory_order_relaxed);
	}

	// Explicit wipe scheduling.
	void RequestWipe() noexcept
	{
		wipe_requested_.store(true, std::memory_order_release);
	}

	void SetWipeRequested(bool requested) noexcept
	{
		wipe_requested_.store(requested, std::memory_order_release);
	}

	bool WipeRequested() const noexcept
	{
		return wipe_requested_.load(std::memory_order_acquire);
	}

	// Synchronized persistent-variable registry.
	void RegisterVariable(CommandListVariable *variable);
	void UnregisterVariable(const CommandListVariable *variable);
	void ClearVariables();
	size_t RegisteredVariableCount() const;

	// Runs `fn` while holding the variable-registry lock so container insertion/
	// clearing or variable state mutation stays atomic with registration.
	template <typename Fn> decltype(auto) WithVariablesLock(Fn &&fn)
	{
		const VariablesLockGuard lock(*this);
		return fn();
	}

	// Locked helpers for callers already inside WithVariablesLock().
	void RegisterVariableLocked(CommandListVariable *variable);
	void UnregisterVariableLocked(const CommandListVariable *variable);
	void ClearVariablesLocked();
	void SetVariableRegisteredLocked(CommandListVariable *variable, bool persistent);

	// Atomically mutates a variable under the registry lock and reconciles its
	// persistent registration according to the boolean returned by the callback.
	template <typename Fn>
	void UpdateVariableRegistration(CommandListVariable *variable, Fn &&mutate_and_return_is_persistent)
	{
		if (!variable)
			return;
		const VariablesLockGuard lock(*this);
		const bool now_persistent = mutate_and_return_is_persistent();
		SetVariableRegisteredLocked(variable, now_persistent);
	}

	// Atomic persistence operations.
	bool Save(float now_seconds);
	bool Save();
	bool SaveIfDue(float now_seconds, int interval_seconds);
	bool SaveIfDue(float now_seconds);
	bool Wipe();

	ReloadTransaction BeginReloadTransaction(bool &cancelled, float now_seconds);
	ReloadTransaction BeginReloadTransaction(bool &cancelled);

	// Test seam for filesystem replacement/deletion and lock observation.
	PersistentSettingsFileOps SetFileOps(const PersistentSettingsFileOps &ops) noexcept;
	void ResetFileOps() noexcept;

  private:
	class ScopedSaveLock
	{
	  public:
		explicit ScopedSaveLock(PersistentSettingsStore &store) noexcept;
		~ScopedSaveLock() noexcept;
		ScopedSaveLock(const ScopedSaveLock &) = delete;
		ScopedSaveLock &operator=(const ScopedSaveLock &) = delete;
		ScopedSaveLock(ScopedSaveLock &&) = delete;
		ScopedSaveLock &operator=(ScopedSaveLock &&) = delete;

	  private:
		PersistentSettingsStore &store_;
	};

	friend PersistentSettingsStore &GetPersistentSettingsStore() noexcept;
	explicit PersistentSettingsStore(bool bind_runtime_globals) noexcept;

	void AcquireSaveLock() noexcept;
	void ReleaseSaveLock() noexcept;
	void AcquireVariablesLock() const noexcept;
	void ReleaseVariablesLock() const noexcept;

	std::vector<CommandListVariable *> &VariablesStorage() noexcept;
	const std::vector<CommandListVariable *> &VariablesStorage() const noexcept;

	float RuntimeClockSeconds() const noexcept;
	FILE *OpenWriteFileImpl(const wchar_t *path) const;
	bool ReplaceFileImpl(const wchar_t *temporary, const wchar_t *destination) const;
	bool DeleteFileImpl(const wchar_t *path, bool allow_missing) const;

	bool SaveLocked(float now_seconds);
	bool WipeLocked();

	std::atomic<uint32_t> dirty_flags_{0u};
	std::atomic<float> last_save_time_{0.0f};
	std::atomic<int> autosave_interval_seconds_{60};
	std::atomic<bool> clear_unknown_settings_{true};
	std::atomic<bool> wipe_requested_{false};

	std::wstring user_config_path_;
	PersistentSettingsState unknown_state_;
	std::vector<CommandListVariable *> owned_variables_;
	PersistentSettingsFileOps file_ops_{};
	std::atomic<PersistentSettingsFileOps::BeforeLockFn> before_lock_fn_{nullptr};
	std::atomic<void *> before_lock_context_{nullptr};

#ifdef _WIN32
	mutable SRWLOCK save_lock_ = SRWLOCK_INIT;
	mutable SRWLOCK owned_variables_lock_ = SRWLOCK_INIT;
#endif

	// True for the process singleton that reads G->gTime when no clock is supplied.
	bool bind_runtime_globals_ = false;
};

PersistentSettingsStore &GetPersistentSettingsStore() noexcept;

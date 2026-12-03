// Include before util.h (or any header that includes util.h) to get pretty
// version of LockResourceCreationMode:
#include "lock.h"

#include "PersistentSettingsStore.h"

#include <algorithm>
#include <climits>
#include <clocale>
#include <cwchar>
#include <io.h>

#include "CommandList.h"
#include "Overlay.h"
#include "globals.h"
#include "log.h"
#include "util.h"

namespace
{
constexpr const char *kUserConfigHeader =
    "; AUTOMATICALLY GENERATED FILE - DO NOT EDIT\n"
    ";\n"
    "; 3DMigoto will overwrite this file whenever any persistent settings are\n"
    "; altered by hot key or command list. Tag global variables with the \"persist\"\n"
    "; keyword to save them in this file. Use the post keyword in the [Constants]\n"
    "; command list if you need to do any intialisation after this file is loaded.\n"
    ";\n"
    "[Constants]\n";

class PendingSave
{
  public:
	explicit PendingSave(std::atomic<uint32_t> &flags) noexcept
	    : dirty_flags_(flags), claimed_(flags.exchange(0u, std::memory_order_acq_rel))
	{
	}

	~PendingSave() noexcept
	{
		if (!committed && claimed_ != 0u)
			dirty_flags_.fetch_or(claimed_, std::memory_order_acq_rel);
	}

	PendingSave(const PendingSave &) = delete;
	PendingSave &operator=(const PendingSave &) = delete;
	PendingSave(PendingSave &&) = delete;
	PendingSave &operator=(PendingSave &&) = delete;

	bool committed = false;

  private:
	std::atomic<uint32_t> &dirty_flags_;
	uint32_t claimed_ = 0u;
};

class RestoreLocale
{
  public:
	RestoreLocale()
	{
		const char *current = std::setlocale(LC_CTYPE, nullptr);
		if (current)
			previous_ = current;
	}

	~RestoreLocale()
	{
		if (!previous_.empty())
			std::setlocale(LC_CTYPE, previous_.c_str());
	}

	RestoreLocale(const RestoreLocale &) = delete;
	RestoreLocale &operator=(const RestoreLocale &) = delete;
	RestoreLocale(RestoreLocale &&) = delete;
	RestoreLocale &operator=(RestoreLocale &&) = delete;

  private:
	std::string previous_;
};

class ScopedDirectSrwLock
{
  public:
	explicit ScopedDirectSrwLock(SRWLOCK &lock) noexcept : lock_(lock)
	{
		AcquireSRWLockExclusive(&lock_);
	}

	~ScopedDirectSrwLock() noexcept
	{
		ReleaseSRWLockExclusive(&lock_);
	}

	ScopedDirectSrwLock(const ScopedDirectSrwLock &) = delete;
	ScopedDirectSrwLock &operator=(const ScopedDirectSrwLock &) = delete;
	ScopedDirectSrwLock(ScopedDirectSrwLock &&) = delete;
	ScopedDirectSrwLock &operator=(ScopedDirectSrwLock &&) = delete;

  private:
	SRWLOCK &lock_;
};
} // namespace

PersistentSettingsStore::ScopedFileOps::ScopedFileOps(PersistentSettingsStore &store,
                                                      const PersistentSettingsFileOps &ops) noexcept
    : store_(store), previous_(store.SetFileOps(ops))
{
}

PersistentSettingsStore::ScopedFileOps::~ScopedFileOps() noexcept
{
	store_.SetFileOps(previous_);
}

PersistentSettingsStore::VariablesLockGuard::VariablesLockGuard(const PersistentSettingsStore &store) noexcept
    : store_(store)
{
	store_.AcquireVariablesLock();
}

PersistentSettingsStore::VariablesLockGuard::~VariablesLockGuard() noexcept
{
	store_.ReleaseVariablesLock();
}

PersistentSettingsStore::ReloadTransaction::ReloadTransaction(PersistentSettingsStore &store, bool &cancelled,
                                                              float now_seconds)
    : store_(store)
{
	save_lock_.emplace(store_);

	// Failed saves or wipes must not be followed by a reload that discards
	// pending in-memory values and replaces them with the previous disk file.
	const bool wipe_ok = !store_.WipeRequested() || store_.WipeLocked();
	const bool save_ok = wipe_ok && store_.SaveLocked(now_seconds);
	cancelled_ = !save_ok;
	cancelled = cancelled_;
}

bool PersistentSettingsStore::ReloadTransaction::CommitPostLoad(float now_seconds)
{
	if (cancelled_)
		return false;
	if (!store_.NeedsRewrite())
		return true;
	return store_.SaveLocked(now_seconds);
}

bool PersistentSettingsStore::ReloadTransaction::CommitPostLoad()
{
	return CommitPostLoad(store_.RuntimeClockSeconds());
}

PersistentSettingsStore::PersistentSettingsStore(bool bind_runtime_globals) noexcept
    : bind_runtime_globals_(bind_runtime_globals)
{
}

void PersistentSettingsStore::AcquireSaveLock() noexcept
{
	const auto hook = before_lock_fn_.load(std::memory_order_acquire);
	if (!hook)
	{
		AcquireSRWLockExclusive(&save_lock_);
		return;
	}
	if (TryAcquireSRWLockExclusive(&save_lock_))
	{
		hook(&save_lock_, false, before_lock_context_.load(std::memory_order_acquire));
		return;
	}
	hook(&save_lock_, true, before_lock_context_.load(std::memory_order_acquire));
	AcquireSRWLockExclusive(&save_lock_);
}

void PersistentSettingsStore::ReleaseSaveLock() noexcept
{
	ReleaseSRWLockExclusive(&save_lock_);
}

void PersistentSettingsStore::AcquireVariablesLock() const noexcept
{
	AcquireSRWLockExclusive(&owned_variables_lock_);
}

void PersistentSettingsStore::ReleaseVariablesLock() const noexcept
{
	ReleaseSRWLockExclusive(&owned_variables_lock_);
}

std::vector<CommandListVariable *> &PersistentSettingsStore::VariablesStorage() noexcept
{
	return owned_variables_;
}

const std::vector<CommandListVariable *> &PersistentSettingsStore::VariablesStorage() const noexcept
{
	return owned_variables_;
}

float PersistentSettingsStore::RuntimeClockSeconds() const noexcept
{
	if (bind_runtime_globals_ && G)
		return G->gTime;
	return last_save_time_.load(std::memory_order_relaxed);
}

FILE *PersistentSettingsStore::OpenWriteFileImpl(const wchar_t *path) const
{
	if (file_ops_.open_write)
		return file_ops_.open_write(path, file_ops_.context);

	FILE *file = nullptr;
	wfopen_ensuring_access(&file, path, L"w");
	return file;
}

bool PersistentSettingsStore::ReplaceFileImpl(const wchar_t *temporary, const wchar_t *destination) const
{
	if (file_ops_.replace_file)
		return file_ops_.replace_file(temporary, destination, file_ops_.context);

	return MoveFileExW(temporary, destination, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
}

bool PersistentSettingsStore::DeleteFileImpl(const wchar_t *path, bool allow_missing) const
{
	if (file_ops_.delete_file)
		return file_ops_.delete_file(path, allow_missing, file_ops_.context);

	if (DeleteFileW(path) != FALSE)
		return true;
	if (!allow_missing)
		return false;

	const DWORD error = GetLastError();
	return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
}

void PersistentSettingsStore::BeginLoad(const std::wstring &path)
{
	user_config_path_ = path;
	unknown_state_.BeginLoad(path);
}

void PersistentSettingsStore::SetUserConfigPath(const std::wstring &path)
{
	user_config_path_ = path;
}

bool PersistentSettingsStore::HandleIneligibleUserConfigTarget(const std::wstring *ini_namespace,
                                                               bool eligible) noexcept
{
	if (eligible || !IsUserConfigNamespace(ini_namespace))
		return false;
	MarkRewriteRequired();
	return true;
}

bool PersistentSettingsStore::ObserveUserConfigAssignment(const std::wstring *ini_namespace, const std::wstring &name,
                                                          float value, bool eligible)
{
	if (!IsUserConfigNamespace(ini_namespace))
		return false;

	if (eligible && !name.empty() && name[0] == L'$')
		unknown_state_.Remember(name, value);
	else
		MarkRewriteRequired();
	return true;
}

bool PersistentSettingsStore::ObserveUnknownUserConfigEntry(const std::wstring *ini_namespace, const std::wstring &key,
                                                            const std::wstring &raw_value)
{
	if (!IsUserConfigNamespace(ini_namespace))
		return false;

	// Generated user settings contain scalar assignments only. Preserve
	// temporarily unavailable variables without executing unknown commands.
	wchar_t *end = nullptr;
	const float value = std::wcstof(raw_value.c_str(), &end);
	const bool valid_scalar = !key.empty() && key[0] == L'$' && end != raw_value.c_str() && *end == L'\0';
	return ObserveUserConfigAssignment(ini_namespace, key, value, valid_scalar);
}

bool PersistentSettingsStore::FinishLoad(bool clear_unknown)
{
	clear_unknown_settings_.store(clear_unknown, std::memory_order_relaxed);
	const bool expired = unknown_state_.FinishLoad(clear_unknown);
	if (expired)
		MarkRewriteRequired();
	return expired;
}

bool PersistentSettingsStore::FinishLoad()
{
	return FinishLoad(ClearUnknownSettings());
}

void PersistentSettingsStore::ClearUnknownState()
{
	unknown_state_.Clear();
}

void PersistentSettingsStore::SetAutoSaveIntervalSeconds(int interval_seconds) noexcept
{
	// Any negative interval disables autosave (clamped to INT_MAX for legacy parity).
	autosave_interval_seconds_.store(interval_seconds < 0 ? INT_MAX : interval_seconds, std::memory_order_relaxed);
}

void PersistentSettingsStore::RegisterVariable(CommandListVariable *variable)
{
	if (!variable)
		return;
	const VariablesLockGuard lock(*this);
	RegisterVariableLocked(variable);
}

void PersistentSettingsStore::UnregisterVariable(const CommandListVariable *variable)
{
	if (!variable)
		return;
	const VariablesLockGuard lock(*this);
	UnregisterVariableLocked(variable);
}

void PersistentSettingsStore::ClearVariables()
{
	const VariablesLockGuard lock(*this);
	ClearVariablesLocked();
}

size_t PersistentSettingsStore::RegisteredVariableCount() const
{
	const VariablesLockGuard lock(*this);
	return VariablesStorage().size();
}

void PersistentSettingsStore::RegisterVariableLocked(CommandListVariable *variable)
{
	if (!variable)
		return;
	auto [it, inserted] = owned_variables_set_.insert(variable);
	if (!inserted)
		return;
	try
	{
		VariablesStorage().push_back(variable);
	}
	catch (...)
	{
		owned_variables_set_.erase(it);
		throw;
	}
}

void PersistentSettingsStore::UnregisterVariableLocked(const CommandListVariable *variable)
{
	if (!variable)
		return;
	if (owned_variables_set_.erase(variable) == 0)
		return;
	auto &vars = VariablesStorage();
	const auto it = std::find(vars.begin(), vars.end(), variable);
	if (it != vars.end())
		vars.erase(it);
}

void PersistentSettingsStore::ClearVariablesLocked()
{
	VariablesStorage().clear();
	owned_variables_set_.clear();
}

void PersistentSettingsStore::SetVariableRegisteredLocked(CommandListVariable *variable, bool persistent)
{
	if (persistent)
		RegisterVariableLocked(variable);
	else
		UnregisterVariableLocked(variable);
}

bool PersistentSettingsStore::SaveLocked(float now_seconds)
{
	last_save_time_.store(now_seconds, std::memory_order_relaxed);
	if (!NeedsSave())
		return true;

	// Acknowledge before reading values. Commands continue to mark later
	// changes dirty, including changes made while this snapshot is collected.
	// Do not wait on the configuration lock inside a borrowed variable: reload
	// can replace that variable and its executing command while a setter waits.
	PendingSave pending(dirty_flags_);

	const std::wstring settings_path = user_config_path_;
	Values snapshot = unknown_state_.UnknownValues();
	{
		const VariablesLockGuard lock(*this);
		for (const auto *variable : VariablesStorage())
		{
			if (variable)
				snapshot[variable->name] = variable->fval.load();
		}
	}

	const RestoreLocale restore_locale;
	std::setlocale(LC_CTYPE, "en_US.UTF-8");

	wchar_t destination[MAX_PATH];
	const DWORD length =
	    GetFullPathNameW(settings_path.c_str(), static_cast<DWORD>(ARRAYSIZE(destination)), destination, nullptr);
	if (!length || length >= ARRAYSIZE(destination))
		return false;

	std::wstring directory(destination);
	const size_t slash = directory.find_last_of(L'\\');
	if (slash == std::wstring::npos)
		return false;
	directory.resize(slash + 1);

	wchar_t temporary[MAX_PATH];
	if (!GetTempFileNameW(directory.c_str(), L"edh", 0, temporary))
	{
		LogInfo("Unable to create settings temporary file for %S\n", settings_path.c_str());
		return false;
	}

	FILE *file = OpenWriteFileImpl(temporary);
	if (!file)
	{
		DeleteFileImpl(temporary, true);
		return false;
	}

	bool write_failed = std::fputs(kUserConfigHeader, file) == EOF;
	for (const auto &entry : snapshot)
	{
		if (fprintf_s(file, "%ls = %.9g\n", entry.first.c_str(), static_cast<double>(entry.second)) < 0)
			write_failed = true;
	}

	bool failed = write_failed || std::ferror(file) != 0;
	if (std::fflush(file) != 0)
		failed = true;
	if (_commit(_fileno(file)) != 0)
		failed = true;
	if (std::fclose(file) != 0)
		failed = true;

	if (!failed)
		failed = !ReplaceFileImpl(temporary, destination);
	if (failed)
	{
		DeleteFileImpl(temporary, true);
		LogInfo("Unable to replace settings in %S; pending values retained\n", settings_path.c_str());
		return false;
	}

	pending.committed = true;
	LogInfo("Saved user settings to %S\n", settings_path.c_str());
	return true;
}

bool PersistentSettingsStore::WipeLocked()
{
	if (!DeleteFileImpl(user_config_path_.c_str(), true))
		return false;

	wipe_requested_.store(false, std::memory_order_release);
	dirty_flags_.store(0u, std::memory_order_release);
	unknown_state_.Clear();
	LogOverlayW(LOG_INFO, L"> Wiped user config file d3dx_user.ini\n");
	return true;
}

PersistentSettingsStore::ScopedSaveLock::ScopedSaveLock(PersistentSettingsStore &store) noexcept : store_(store)
{
	store_.AcquireSaveLock();
}

PersistentSettingsStore::ScopedSaveLock::~ScopedSaveLock() noexcept
{
	store_.ReleaseSaveLock();
}

bool PersistentSettingsStore::Save(float now_seconds)
{
	const ScopedSaveLock lock(*this);
	return SaveLocked(now_seconds);
}

bool PersistentSettingsStore::Save()
{
	return Save(RuntimeClockSeconds());
}

bool PersistentSettingsStore::SaveIfDue(float now_seconds, int interval_seconds)
{
	if (interval_seconds < 0 || interval_seconds == INT_MAX)
		return true;
	const float last = last_save_time_.load(std::memory_order_relaxed);
	if (!(now_seconds - last > static_cast<float>(interval_seconds)))
		return true;
	if (!NeedsSave())
	{
		last_save_time_.store(now_seconds, std::memory_order_relaxed);
		return true;
	}
	return Save(now_seconds);
}

bool PersistentSettingsStore::SaveIfDue(float now_seconds)
{
	return SaveIfDue(now_seconds, AutoSaveIntervalSeconds());
}

bool PersistentSettingsStore::Wipe()
{
	const ScopedSaveLock lock(*this);
	return WipeLocked();
}

PersistentSettingsStore::ReloadTransaction PersistentSettingsStore::BeginReloadTransaction(bool &cancelled,
                                                                                           float now_seconds)
{
	return ReloadTransaction(*this, cancelled, now_seconds);
}

PersistentSettingsStore::ReloadTransaction PersistentSettingsStore::BeginReloadTransaction(bool &cancelled)
{
	return ReloadTransaction(*this, cancelled, RuntimeClockSeconds());
}

PersistentSettingsFileOps PersistentSettingsStore::SetFileOps(const PersistentSettingsFileOps &ops) noexcept
{
	const ScopedDirectSrwLock lock(save_lock_);
	const PersistentSettingsFileOps previous = file_ops_;
	before_lock_fn_.store(nullptr, std::memory_order_release);
	before_lock_context_.store(ops.context, std::memory_order_release);
	file_ops_ = ops;
	before_lock_fn_.store(ops.before_lock, std::memory_order_release);
	return previous;
}

void PersistentSettingsStore::ResetFileOps() noexcept
{
	SetFileOps(PersistentSettingsFileOps{});
}

PersistentSettingsStore &GetPersistentSettingsStore() noexcept
{
	static PersistentSettingsStore store(true);
	return store;
}

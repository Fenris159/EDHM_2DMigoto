#pragma once

#include <cstddef>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>

class HackerDevice;

// Normalizes an injectable configuration root directory path to match the
// format returned by GetMigotoDirectory(): forward slashes become backslashes
// and a single trailing backslash is guaranteed. Null or empty input yields an
// empty string (meaning "no override active").
inline std::wstring NormalizeConfigDirectoryPath(const wchar_t *directory)
{
	if (!directory || !directory[0])
		return std::wstring();

	std::wstring normalized(directory);
	for (wchar_t &ch : normalized)
	{
		if (ch == L'/')
			ch = L'\\';
	}
	if (normalized.back() != L'\\')
		normalized.push_back(L'\\');
	return normalized;
}

// Thread-safe holder for an injectable configuration root directory override.
// Production d3d11.dll leaves the override unset so GetMigotoDirectory() falls
// back identically to GetModuleFileNameW(migoto_handle, ...). Tests can bind an
// isolated temporary directory across both main-thread loads and worker-thread
// reloads via ScopedConfigDirectory.
class ConfigDirectoryOverride
{
  public:
	ConfigDirectoryOverride() = default;
	~ConfigDirectoryOverride() = default;
	ConfigDirectoryOverride(const ConfigDirectoryOverride &) = delete;
	ConfigDirectoryOverride &operator=(const ConfigDirectoryOverride &) = delete;
	ConfigDirectoryOverride(ConfigDirectoryOverride &&) = delete;
	ConfigDirectoryOverride &operator=(ConfigDirectoryOverride &&) = delete;

	std::wstring Swap(std::wstring next)
	{
		std::lock_guard<std::mutex> lock(mutex_);
		std::wstring previous = std::move(directory_);
		directory_ = std::move(next);
		return previous;
	}

	bool HasOverride() const
	{
		std::lock_guard<std::mutex> lock(mutex_);
		return !directory_.empty();
	}

	// Copies the active override (including trailing '\\' and NUL terminator)
	// into `out`. Sets `*override_active` to true iff an override is installed.
	// Returns false when no override is active OR when the active override does
	// not fit in `out_size` characters (preventing silent fallback to the DLL
	// directory).
	bool TryCopy(wchar_t *out, size_t out_size, bool *override_active) const
	{
		std::lock_guard<std::mutex> lock(mutex_);
		if (directory_.empty())
		{
			if (override_active)
				*override_active = false;
			return false;
		}

		if (override_active)
			*override_active = true;
		if (!out || out_size == 0 || directory_.size() >= out_size)
			return false;

		std::memcpy(out, directory_.c_str(), (directory_.size() + 1) * sizeof(wchar_t));
		return true;
	}

  private:
	mutable std::mutex mutex_;
	std::wstring directory_;
};

// Process-wide configuration root directory override used by GetMigotoDirectory().
inline ConfigDirectoryOverride &GetConfigDirectoryOverride()
{
	static ConfigDirectoryOverride instance;
	return instance;
}

// RAII guard installing a normalized configuration root directory override for
// the duration of its scope and restoring the previous value on exit.
class ScopedConfigDirectory
{
  public:
	explicit ScopedConfigDirectory(const wchar_t *directory)
	    : ScopedConfigDirectory(GetConfigDirectoryOverride(), directory)
	{
	}

	explicit ScopedConfigDirectory(const std::wstring &directory)
	    : ScopedConfigDirectory(GetConfigDirectoryOverride(), directory.c_str())
	{
	}

	ScopedConfigDirectory(ConfigDirectoryOverride &target, const wchar_t *directory)
	    : target_(target), previous_(target_.Swap(NormalizeConfigDirectoryPath(directory)))
	{
	}

	~ScopedConfigDirectory() noexcept
	{
		target_.Swap(std::move(previous_));
	}

	ScopedConfigDirectory(const ScopedConfigDirectory &) = delete;
	ScopedConfigDirectory &operator=(const ScopedConfigDirectory &) = delete;
	ScopedConfigDirectory(ScopedConfigDirectory &&) = delete;
	ScopedConfigDirectory &operator=(ScopedConfigDirectory &&) = delete;

  private:
	ConfigDirectoryOverride &target_;
	std::wstring previous_;
};

// Pure RAII parse-finalization lifecycle guard parameterized by callbacks so
// ordering, idempotency, and early-return/exception cleanup can be verified
// independently of Direct3D.
class BasicConfigurationParseScope
{
  public:
	using Callback = void (*)(void *);

	BasicConfigurationParseScope(Callback begin_reset, Callback finalize_parse, Callback abort_cleanup,
	                             void *context = nullptr)
	    : finalize_parse_(finalize_parse), abort_cleanup_(abort_cleanup), context_(context), finalized_(false)
	{
		if (begin_reset)
			begin_reset(context_);
	}

	~BasicConfigurationParseScope() noexcept
	{
		if (!finalized_ && abort_cleanup_)
			abort_cleanup_(context_);
	}

	BasicConfigurationParseScope(const BasicConfigurationParseScope &) = delete;
	BasicConfigurationParseScope &operator=(const BasicConfigurationParseScope &) = delete;
	BasicConfigurationParseScope(BasicConfigurationParseScope &&) = delete;
	BasicConfigurationParseScope &operator=(BasicConfigurationParseScope &&) = delete;

	void Finalize()
	{
		if (finalized_)
			return;
		if (finalize_parse_)
			finalize_parse_(context_);
		finalized_ = true;
	}

	bool IsFinalized() const noexcept
	{
		return finalized_;
	}

  private:
	Callback finalize_parse_ = nullptr;
	Callback abort_cleanup_ = nullptr;
	void *context_ = nullptr;
	bool finalized_ = false;
};

// Internal hook implemented by IniHandler.cpp to drop parsed INI section text
// storage at the end of ResetLoadedConfiguration().
void ClearParsedIniSections();

// Clears parse-only raw-pointer registries (deferred bind-flag propagation
// edges and optimizer command-list registrations).
void ClearCommandListParseRegistries();

// Unified ordered teardown of all configuration-owned runtime state. Tears down
// dependent raw-pointer caches strictly before their pointees under
// ConfigurationWriteLock. Safe to call with device == nullptr.
void ResetLoadedConfiguration(HackerDevice *device = nullptr);

// Production RAII parse-finalization session acquired during LoadConfigFile()
// and LoadConfigFromDirectory(). Runs ResetLoadedConfiguration(device) on entry,
// runs PropagateDeferredBindFlags() on explicit Finalize(), and guarantees
// parse-only pointer cleanup on any early return or exception before Finalize().
class ConfigurationParseScope
{
  public:
	explicit ConfigurationParseScope(HackerDevice *device = nullptr);
	~ConfigurationParseScope() noexcept;
	ConfigurationParseScope(const ConfigurationParseScope &) = delete;
	ConfigurationParseScope &operator=(const ConfigurationParseScope &) = delete;
	ConfigurationParseScope(ConfigurationParseScope &&) = delete;
	ConfigurationParseScope &operator=(ConfigurationParseScope &&) = delete;

	void Finalize();

	bool IsFinalized() const noexcept
	{
		return core_.IsFinalized();
	}

  private:
	BasicConfigurationParseScope core_;
};

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <set>
#include <tuple>
#include <unordered_map>
#include <d3d11_1.h>

struct TypedUavLoadInfo
{
	bool requiresAdditionalFormats = false;
	uint64_t typedLoadUavMask = 0;
};

struct TypedUavLoadShader
{
	uint64_t mask = 0;
	uint64_t hash = 0;
};

// Invalid containers return an empty result. Unknown UAV indexing checks all slots.
TypedUavLoadInfo InspectTypedUavLoads(const void *bytecode, size_t length) noexcept;
bool IsAlwaysSupportedTypedUavLoadFormat(DXGI_FORMAT format) noexcept;
bool IsConcreteTypedUav(const D3D11_UNORDERED_ACCESS_VIEW_DESC &desc) noexcept;

class TypedUavLoadGuard
{
  public:
	TypedUavLoadGuard() = default;
	~TypedUavLoadGuard() = default;

	TypedUavLoadGuard(const TypedUavLoadGuard &) = delete;
	TypedUavLoadGuard &operator=(const TypedUavLoadGuard &) = delete;
	TypedUavLoadGuard(TypedUavLoadGuard &&) = delete;
	TypedUavLoadGuard &operator=(TypedUavLoadGuard &&) = delete;

	void Initialize(ID3D11Device *device);
	void SetPassThroughDevice(ID3D11Device *device) noexcept;

	bool IsActive() const noexcept
	{
		return mGuardArmed.load(std::memory_order_relaxed) && mHasTypedLoadShaders.load(std::memory_order_relaxed);
	}

	UINT MaxSlots() const noexcept
	{
		return mMaxSlots;
	}

	bool SupportsFormat(DXGI_FORMAT format);
	bool SupportsFormat(const D3D11_UNORDERED_ACCESS_VIEW_DESC &desc);

	void ObserveUnorderedAccessView(ID3D11UnorderedAccessView *view);
	void ObserveUnorderedAccessViewDesc(const D3D11_UNORDERED_ACCESS_VIEW_DESC &desc);

	// Logs bounded diagnostics on creation failure; on success, atomically cleans
	// reused handles and registers the actual submitted PS/CS bytecode.
	void RecordShaderOutcome(HRESULT hr, ID3D11DeviceChild *shader, const void *bytecode, size_t length,
	                         const wchar_t *stage, uint64_t hash);

	bool ShouldSkip(ID3D11DeviceContext *origContext, bool compute);

	// Removes a shader handle from the shared typed-UAV registry.
	// ForgetShaderLocked requires G->mCriticalSection to be held by the caller.
	static void ForgetShaderLocked(ID3D11DeviceChild *shader);
	static void ForgetShader(ID3D11DeviceChild *shader);

  private:
	bool QueryFormatSupport(DXGI_FORMAT format);
	void LogShaderFailure(HRESULT hr, const void *bytecode, size_t length, const wchar_t *stage, uint64_t hash);
	void LogSkip(bool compute, uint64_t hash, UINT slot, DXGI_FORMAT format);

	std::atomic<ID3D11Device *> mDevice{nullptr};
	UINT mFeatureLevel = 0;
	UINT mMaxSlots = 0;
	bool mAdditionalFormats = false;
	std::atomic<bool> mGuardArmed{false};
	std::atomic<bool> mHasTypedLoadShaders{false};
	std::array<std::atomic<uint8_t>, 256> mFormats{};
	std::mutex mFormatMutex;
	std::unordered_map<UINT, bool> mOtherFormats;
	std::mutex mLogMutex;
	std::set<std::tuple<bool, uint64_t, UINT, DXGI_FORMAT>> mSkipLogs;
	std::atomic<unsigned> mFailureLogs{0};
};

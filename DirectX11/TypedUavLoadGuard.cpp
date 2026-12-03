#include "TypedUavLoadGuard.h"

#include <d3d11_3.h>
#include <cstring>
#include <cwchar>

#include "lock.h"
#include "globals.h"
#include "log.h"

namespace
{
constexpr uint32_t dxbc = 0x43425844;
constexpr uint32_t sfi0 = 0x30494653;
constexpr uint32_t shdr = 0x52444853;
constexpr uint32_t shex = 0x58454853;
constexpr uint64_t additionalFormats = 0x800;
constexpr uint32_t extended = 0x80000000;
constexpr unsigned maxFailureLogs = 16;

// Borrowed shader handles, protected by G->mCriticalSection and cleared on reuse.
std::unordered_map<ID3D11DeviceChild *, TypedUavLoadShader> &shader_registry()
{
	static std::unordered_map<ID3D11DeviceChild *, TypedUavLoadShader> shaders;
	return shaders;
}

// memcpy also accepts unaligned bytecode without violating aliasing rules.
uint32_t word(const unsigned char *bytes, size_t index) noexcept
{
	uint32_t value;
	std::memcpy(&value, bytes + index * sizeof(value), sizeof(value));
	return value;
}

bool skip_extensions(const unsigned char *code, size_t &at, size_t end, uint32_t token) noexcept
{
	while (token & extended)
	{
		if (at == end)
			return false;
		token = word(code, at++);
	}
	return true;
}

// Walk operand boundaries, including immediate constants and relative indexes.
// Looking for UAV-like words anywhere in an instruction could match literal data.
bool operand(const unsigned char *code, size_t &at, size_t end, unsigned depth = 0) noexcept
{
	if (at == end || depth > 8)
		return false;
	const uint32_t token = word(code, at++);
	if (!skip_extensions(code, at, end, token))
		return false;
	const unsigned dimensions = (token >> 20) & 3;
	for (unsigned index = 0; index < dimensions; ++index)
	{
		const unsigned representation = (token >> (22 + index * 3)) & 7;
		if (representation > 4)
			return false;
		const size_t immediate = representation == 0 || representation == 3   ? 1
		                         : representation == 1 || representation == 4 ? 2
		                                                                      : 0;
		if (immediate > end - at)
			return false;
		at += immediate;
		if (representation >= 2 && !operand(code, at, end, depth + 1))
			return false;
	}
	const unsigned type = (token >> 12) & 0xff;
	if (type == 4 || type == 5) // immediate32 / immediate64
	{
		const unsigned components = token & 3;
		if (components != 1 && components != 2)
			return false;
		const size_t count = (components == 1 ? size_t{1} : size_t{4}) * (type == 5 ? size_t{2} : size_t{1});
		if (count > end - at)
			return false;
		at += count;
	}
	return true;
}

uint64_t load_slots(const unsigned char *code, size_t at, size_t end, unsigned opcode) noexcept
{
	// ld_uav_typed: dst, address, UAV. The feedback variant adds a status dst.
	const unsigned preceding = opcode == 225 ? 3 : 2;
	for (unsigned index = 0; index < preceding; ++index)
		if (!operand(code, at, end))
			return ~uint64_t{0};
	if (at == end)
		return ~uint64_t{0};
	const uint32_t token = word(code, at++);
	if (!skip_extensions(code, at, end, token))
		return ~uint64_t{0};
	if (((token >> 12) & 0xff) != 30 || ((token >> 20) & 3) != 1 || ((token >> 22) & 7) != 0 || at == end)
		return ~uint64_t{0};
	const uint32_t slot = word(code, at);
	return slot < 64 ? uint64_t{1} << slot : ~uint64_t{0};
}

bool inspect_code(const unsigned char *code, size_t size, uint64_t &mask) noexcept
{
	if (size < 8 || size % 4 || word(code, 1) != size / 4)
		return false;
	const size_t words = size / 4;
	for (size_t at = 2; at < words;)
	{
		const uint32_t token = word(code, at);
		const unsigned opcode = token & 0x7ff;
		size_t count = (token >> 24) & 0x7f;
		if (opcode == 53) // customdata stores its length in the next word
		{
			if (words - at < 2)
				return false;
			count = word(code, at + 1);
			if (count < 2)
				return false;
		}
		if (!count || count > words - at)
			return false;
		const size_t end = at + count;
		if (opcode == 163 || opcode == 225)
		{
			size_t operands = at + 1;
			if (!skip_extensions(code, operands, end, token))
				return false;
			mask |= load_slots(code, operands, end, opcode);
		}
		at = end;
	}
	return true;
}
} // namespace

TypedUavLoadInfo InspectTypedUavLoads(const void *bytecode, size_t length) noexcept
{
	if (!bytecode || length < 32)
		return {};
	const auto *bytes = static_cast<const unsigned char *>(bytecode);
	if (word(bytes, 0) != dxbc || word(bytes, 5) != 1)
		return {};
	const size_t total = word(bytes, 6);
	const size_t chunks = word(bytes, 7);
	if (total < 32 || total > length || chunks > (total - 32) / 4)
		return {};
	const size_t tableEnd = 32 + chunks * 4;
	TypedUavLoadInfo result;
	for (size_t index = 0; index < chunks; ++index)
	{
		const size_t offset = word(bytes, 8 + index);
		if (offset < tableEnd || offset > total || total - offset < 8)
			return {};
		const auto *chunk = bytes + offset;
		const uint32_t type = word(chunk, 0);
		const size_t size = word(chunk, 1);
		if (size > total - offset - 8)
			return {};
		if (type == sfi0)
		{
			if (size < 8)
				return {};
			result.requiresAdditionalFormats |= (word(chunk, 2) & additionalFormats) != 0;
		}
		else if ((type == shex || type == shdr) && !inspect_code(chunk + 8, size, result.typedLoadUavMask))
			return {};
	}
	return result;
}

bool IsAlwaysSupportedTypedUavLoadFormat(DXGI_FORMAT format) noexcept
{
	return format == DXGI_FORMAT_R32_FLOAT || format == DXGI_FORMAT_R32_UINT || format == DXGI_FORMAT_R32_SINT;
}

bool IsConcreteTypedUav(const D3D11_UNORDERED_ACCESS_VIEW_DESC &desc) noexcept
{
	return desc.Format != DXGI_FORMAT_UNKNOWN &&
	       !(desc.ViewDimension == D3D11_UAV_DIMENSION_BUFFER && (desc.Buffer.Flags & D3D11_BUFFER_UAV_FLAG_RAW));
}

void TypedUavLoadGuard::Initialize(ID3D11Device *device)
{
	mDevice.store(device, std::memory_order_release);
	for (auto &entry : mFormats)
		entry.store(0, std::memory_order_relaxed);
	{
		std::lock_guard<std::mutex> lock(mFormatMutex);
		mOtherFormats.clear();
	}
	if (!device)
	{
		mFeatureLevel = 0;
		mMaxSlots = 0;
		mAdditionalFormats = false;
		mGuardArmed.store(false, std::memory_order_relaxed);
		return;
	}
	mFeatureLevel = static_cast<UINT>(device->GetFeatureLevel());
	mMaxSlots = mFeatureLevel >= static_cast<UINT>(D3D_FEATURE_LEVEL_11_1) ? D3D11_1_UAV_SLOT_COUNT
	                                                                       : D3D11_PS_CS_UAV_REGISTER_COUNT;
	D3D11_FEATURE_DATA_D3D11_OPTIONS2 options{};
	mAdditionalFormats =
	    SUCCEEDED(device->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS2, &options, sizeof(options))) &&
	    options.TypedUAVLoadAdditionalFormats != FALSE;
	mGuardArmed.store(!mAdditionalFormats, std::memory_order_relaxed);
	const bool rgba = SupportsFormat(DXGI_FORMAT_R32G32B32A32_FLOAT);
	LogInfo("Typed UAV loads: feature_level=0x%x TypedUAVLoadAdditionalFormats=%u "
	        "R32G32B32A32_FLOAT_UAV_TYPED_LOAD=%u guard_armed=%u\n",
	        static_cast<unsigned>(mFeatureLevel), static_cast<unsigned>(mAdditionalFormats),
	        static_cast<unsigned>(rgba), static_cast<unsigned>(mGuardArmed.load(std::memory_order_relaxed)));
}

void TypedUavLoadGuard::SetPassThroughDevice(ID3D11Device *device) noexcept
{
	mDevice.store(device, std::memory_order_release);
}

bool TypedUavLoadGuard::QueryFormatSupport(DXGI_FORMAT format)
{
	ID3D11Device *device = mDevice.load(std::memory_order_acquire);
	D3D11_FEATURE_DATA_FORMAT_SUPPORT2 support{};
	support.InFormat = format;
	if (device && SUCCEEDED(device->CheckFeatureSupport(D3D11_FEATURE_FORMAT_SUPPORT2, &support, sizeof(support))))
		return (support.OutFormatSupport2 & D3D11_FORMAT_SUPPORT2_UAV_TYPED_LOAD) != 0;
	// Old runtimes may not implement FORMAT_SUPPORT2. Only the mandatory set is
	// known in that case; optional formats must never inherit the OPTIONS2 bit.
	if (!mAdditionalFormats)
		return false;
	switch (format)
	{
	case DXGI_FORMAT_R32G32B32A32_FLOAT:
	case DXGI_FORMAT_R32G32B32A32_UINT:
	case DXGI_FORMAT_R32G32B32A32_SINT:
	case DXGI_FORMAT_R16G16B16A16_FLOAT:
	case DXGI_FORMAT_R16G16B16A16_UINT:
	case DXGI_FORMAT_R16G16B16A16_SINT:
	case DXGI_FORMAT_R8G8B8A8_UNORM:
	case DXGI_FORMAT_R8G8B8A8_UINT:
	case DXGI_FORMAT_R8G8B8A8_SINT:
	case DXGI_FORMAT_R16_FLOAT:
	case DXGI_FORMAT_R16_UINT:
	case DXGI_FORMAT_R16_SINT:
	case DXGI_FORMAT_R8_UNORM:
	case DXGI_FORMAT_R8_UINT:
	case DXGI_FORMAT_R8_SINT:
		return true;
	default:
		return false;
	}
}

bool TypedUavLoadGuard::SupportsFormat(DXGI_FORMAT format)
{
	if (format == DXGI_FORMAT_UNKNOWN || IsAlwaysSupportedTypedUavLoadFormat(format))
		return true;
	const UINT index = static_cast<UINT>(format);
	if (index < mFormats.size())
	{
		uint8_t state = mFormats[index].load(std::memory_order_relaxed);
		if (!state)
		{
			state = QueryFormatSupport(format) ? 1 : 2;
			mFormats[index].store(state, std::memory_order_relaxed);
		}
		return state == 1;
	}
	std::lock_guard<std::mutex> lock(mFormatMutex);
	const auto found = mOtherFormats.find(index);
	if (found != mOtherFormats.end())
		return found->second;
	const bool supported = QueryFormatSupport(format);
	mOtherFormats.emplace(index, supported);
	return supported;
}

bool TypedUavLoadGuard::SupportsFormat(const D3D11_UNORDERED_ACCESS_VIEW_DESC &desc)
{
	return !IsConcreteTypedUav(desc) || SupportsFormat(desc.Format);
}

void TypedUavLoadGuard::ObserveUnorderedAccessViewDesc(const D3D11_UNORDERED_ACCESS_VIEW_DESC &desc)
{
	if (!mGuardArmed.load(std::memory_order_relaxed) && !SupportsFormat(desc) &&
	    !mGuardArmed.exchange(true, std::memory_order_relaxed))
		LogInfo("Typed UAV crash guard armed: created UAV format=%u without UAV_TYPED_LOAD\n",
		        static_cast<unsigned>(desc.Format));
}

void TypedUavLoadGuard::ObserveUnorderedAccessView(ID3D11UnorderedAccessView *view)
{
	if (view && !mGuardArmed.load(std::memory_order_relaxed))
	{
		D3D11_UNORDERED_ACCESS_VIEW_DESC actual{};
		view->GetDesc(&actual);
		ObserveUnorderedAccessViewDesc(actual);
	}
}

void TypedUavLoadGuard::RecordShaderOutcome(HRESULT hr, ID3D11DeviceChild *shader, const void *bytecode, size_t length,
                                            const wchar_t *stage, uint64_t hash)
{
	if (FAILED(hr))
	{
		LogShaderFailure(hr, bytecode, length, stage, hash);
		return;
	}
	if (!shader)
		return;
	const bool tracked_stage = stage && (wcscmp(stage, L"ps") == 0 || wcscmp(stage, L"cs") == 0);
	const auto info = tracked_stage ? InspectTypedUavLoads(bytecode, length) : TypedUavLoadInfo{};
	CriticalSectionLock lock(&G->mCriticalSection);
	// Identical bytecode may return a shader that is already bound on another
	// thread. Readers must see its old metadata or the complete new record.
	CleanupShaderMaps(shader);
	if (info.typedLoadUavMask)
	{
		shader_registry()[shader] = {info.typedLoadUavMask, hash};
		mHasTypedLoadShaders.store(true, std::memory_order_relaxed);
	}
}

void TypedUavLoadGuard::LogShaderFailure(HRESULT hr, const void *bytecode, size_t length, const wchar_t *stage,
                                         uint64_t hash)
{
	if (!stage || (wcscmp(stage, L"ps") != 0 && wcscmp(stage, L"cs") != 0))
		return;
	if (mFailureLogs.load(std::memory_order_relaxed) >= maxFailureLogs)
		return;
	const auto info = InspectTypedUavLoads(bytecode, length);
	if ((info.requiresAdditionalFormats || info.typedLoadUavMask) &&
	    mFailureLogs.fetch_add(1, std::memory_order_relaxed) < maxFailureLogs)
		LogInfo("Typed UAV shader creation failed: hr=0x%08x stage=%ls hash=%016llx "
		        "feature_level=0x%x TypedUAVLoadAdditionalFormats=%u\n",
		        static_cast<unsigned>(hr), stage, static_cast<unsigned long long>(hash),
		        static_cast<unsigned>(mFeatureLevel), static_cast<unsigned>(mAdditionalFormats));
}

void TypedUavLoadGuard::LogSkip(bool compute, uint64_t hash, UINT slot, DXGI_FORMAT format)
{
	std::lock_guard<std::mutex> lock(mLogMutex);
	if (mSkipLogs.emplace(compute, hash, slot, format).second)
		LogInfo("Typed UAV crash guard skipped %s: stage=%s hash=%016llx slot=u%u format=%u\n",
		        compute ? "dispatch" : "draw", compute ? "cs" : "ps", static_cast<unsigned long long>(hash), slot,
		        static_cast<unsigned>(format));
}

bool TypedUavLoadGuard::ShouldSkip(ID3D11DeviceContext *origContext, bool compute)
{
	if (!IsActive() || !origContext)
		return false;
	// Query the effective shader after all replacements/command lists. Getters
	// return owned references; release every shader and view on every path.
	ID3D11DeviceChild *shader = nullptr;
	if (compute)
	{
		ID3D11ComputeShader *bound = nullptr;
		origContext->CSGetShader(&bound, nullptr, nullptr);
		shader = bound;
	}
	else
	{
		ID3D11PixelShader *bound = nullptr;
		origContext->PSGetShader(&bound, nullptr, nullptr);
		shader = bound;
	}
	if (!shader)
		return false;
	TypedUavLoadShader info;
	{
		CriticalSectionLock lock(&G->mCriticalSection);
		auto &shaders = shader_registry();
		const auto found = shaders.find(shader);
		if (found != shaders.end())
			info = found->second;
	}
	shader->Release();
	const UINT slots = mMaxSlots;
	if (slots == 0 || slots > D3D11_1_UAV_SLOT_COUNT)
		return false;
	const uint64_t mask = info.mask & (slots == 64 ? ~uint64_t{0} : (uint64_t{1} << slots) - 1);
	if (!mask)
		return false;
	UINT first = 0;
	UINT last = slots - 1;
	while (!(mask & (uint64_t{1} << first)))
		++first;
	while (!(mask & (uint64_t{1} << last)))
		--last;
	std::array<ID3D11UnorderedAccessView *, D3D11_1_UAV_SLOT_COUNT> views{};
	const UINT count = last - first + 1;
	if (compute)
		origContext->CSGetUnorderedAccessViews(first, count, views.data());
	else
		origContext->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, first, count, views.data());
	bool skip = false;
	for (UINT index = 0; index < count; ++index)
	{
		ID3D11UnorderedAccessView *view = views[index];
		if (!view)
			continue;
		D3D11_UNORDERED_ACCESS_VIEW_DESC desc{};
		const bool check_slot = (mask & (uint64_t{1} << (first + index))) != 0;
		if (check_slot)
			view->GetDesc(&desc);
		view->Release();
		if (check_slot && !SupportsFormat(desc))
		{
			skip = true;
			LogSkip(compute, info.hash, first + index, desc.Format);
		}
	}
	return skip;
}

void TypedUavLoadGuard::ForgetShaderLocked(ID3D11DeviceChild *shader)
{
	if (!shader)
		return;
	shader_registry().erase(shader);
}

void TypedUavLoadGuard::ForgetShader(ID3D11DeviceChild *shader)
{
	if (!shader)
		return;
	CriticalSectionLock lock(&G->mCriticalSection);
	ForgetShaderLocked(shader);
}

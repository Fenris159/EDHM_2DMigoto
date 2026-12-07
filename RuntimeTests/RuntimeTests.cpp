#include "../DirectX11/AdvancedHunting.h"
#include "../DirectX11/CommandList.h"
#include "../DirectX11/HackerContext.h"
#include "../DirectX11/FrameAnalysis.h"
#include "../DirectX11/IniHandler.h"
#include "../DirectX11/Override.h"
#include "../DirectX11/ShaderRegex.h"
#include "../DirectX11/globals.h"
#include "D3DDeviceBoundary.h"
#include "ImportBoundary.h"
#include "../DirectX11/input.h"
#include "../DirectX11/profiling.h"
#include "../DirectX11/FeatureLevelPolicy.h"
#include "../DirectX11/SwapChainFrameCoordinator.h"
#include "../DirectX11/TypedUavLoadGuard.h"
#include "../DirectX11/VtableHookHelper.h"

#include <atomic>
#include <chrono>
#include <clocale>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <new>
#include <optional>
#include <stdexcept>
#include <thread>
#include <vector>
#include <d3d11sdklayers.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

namespace
{
const std::wstring config_namespace = L"test.ini";

void require(bool result, const char *message)
{
	if (!result)
		throw std::runtime_error(message);
}

float evaluate(const wchar_t *text)
{
	CommandListExpression expression;
	const std::wstring input(text);
	float result = 0;
	require(expression.parse(&input, nullptr, nullptr), "valid expression was rejected");
	require(expression.static_evaluate(&result), "constant expression did not evaluate");
	return result;
}

void rejects_empty_groups()
{
	for (const wchar_t *text : {L"()", L"1 + (())"})
	{
		CommandListExpression expression;
		const std::wstring input(text);
		require(!expression.parse(&input, nullptr, nullptr), "empty group was accepted");
	}
	require(evaluate(L"(2 + 3) * 4") == 20.0f, "grouping changed arithmetic precedence");
}

void accepts_leading_dot_numbers()
{
	require(evaluate(L".125") == 0.125f, "leading-dot literal changed value");
	require(evaluate(L"-.125") == -0.125f, "negative leading-dot literal changed value");
	require(evaluate(L"2-.125") == 1.875f, "leading-dot literal broke subtraction");
	for (const wchar_t *text : {L".", L".1.2", L"1..2"})
	{
		CommandListExpression expression;
		const std::wstring input(text);
		require(!expression.parse(&input, nullptr, nullptr), "malformed numeric input was accepted");
	}
}

void resets_only_the_requested_pool_proxy()
{
	auto &source = customResourcePools[L"poolsource"];
	auto &proxy = customResourcePools[L"poolproxy"];
	auto &unrelated = customResourcePools[L"poolunrelated"];
	source.name = L"poolsource";
	proxy.name = L"poolproxy";
	unrelated.name = L"poolunrelated";
	source.variable_template = std::make_unique<CommandListVariable>(L"$source", 9.0f, VariableFlags::NONE);
	proxy.variable_template = std::make_unique<CommandListVariable>(L"$proxy", 3.0f, VariableFlags::NONE);
	unrelated.variable_template = std::make_unique<CommandListVariable>(L"$other", 5.0f, VariableFlags::NONE);
	source.Initialize(2);
	proxy.Initialize(2);
	unrelated.Initialize(2);
	require(proxy.SetSourcePool(&source), "could not establish pool proxy");
	CommandList commands;
	std::wstring value = L"null";
	require(ParseCommandListResourceCopyTargetDirective(L"CommandListTest", L"poolproxy", &value, &commands,
	                                                    &config_namespace),
	        "pool proxy reset was rejected");
	CommandListState state;
	HackerContext context(nullptr, nullptr);
	state.mHackerContext = &context;
	for (const auto &command : commands.commands)
		command->run(&state);
	require(proxy.GetVariable(0, false, false, false)->fval == 3.0f, "proxy did not return to its own variables");
	require(source.GetVariable(0, false, false, false)->fval == 9.0f, "proxy reset altered its source");
	require(unrelated.GetVariable(0, false, false, false)->fval == 5.0f, "proxy reset altered an unrelated pool");
	commands.clear();
	customResourcePools.clear();
}

struct D3DFixture
{
	HMODULE module = LoadLibraryExW(L"d3d11.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
	Microsoft::WRL::ComPtr<ID3D11Device1> device;
	Microsoft::WRL::ComPtr<ID3D11DeviceContext1> context;
	Microsoft::WRL::ComPtr<ID3D11InfoQueue> messages;
	Microsoft::WRL::ComPtr<D3DDeviceBoundary> boundary;
	std::unique_ptr<HackerContext> hacker_context;
	CommandListState state;

	explicit D3DFixture(bool validation = true, std::optional<D3D_FEATURE_LEVEL> required_level = std::nullopt)
	{
		require(module != nullptr, "could not load system D3D11");
		auto address = GetProcAddress(module, "D3D11CreateDevice");
		decltype(&D3D11CreateDevice) create = nullptr;
		static_assert(sizeof(create) == sizeof(address), "unexpected function pointer size");
		std::memcpy(&create, &address, sizeof(create));
		require(create != nullptr, "system D3D11CreateDevice is unavailable");
		const D3D_FEATURE_LEVEL requested = required_level.value_or(static_cast<D3D_FEATURE_LEVEL>(0));
		const D3D_FEATURE_LEVEL *levels = required_level ? &requested : nullptr;
		const UINT level_count = required_level ? 1u : 0u;
		D3D_FEATURE_LEVEL actual_level = static_cast<D3D_FEATURE_LEVEL>(0);
		Microsoft::WRL::ComPtr<ID3D11Device> base_device;
		Microsoft::WRL::ComPtr<ID3D11DeviceContext> base_context;
		HRESULT result = create(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, validation ? D3D11_CREATE_DEVICE_DEBUG : 0,
		                        levels, level_count, D3D11_SDK_VERSION, &base_device,
		                        required_level ? &actual_level : nullptr, &base_context);
		if (result == DXGI_ERROR_SDK_COMPONENT_MISSING)
		{
			std::cout << "LIMITATION D3D debug layer is unavailable\n";
			result = create(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, levels, level_count, D3D11_SDK_VERSION,
			                &base_device, required_level ? &actual_level : nullptr, &base_context);
		}
		require(SUCCEEDED(result), "could not create WARP device");
		if (required_level)
			require(actual_level == *required_level, "WARP device did not negotiate the requested feature level");
		require(SUCCEEDED(base_device.As(&device)), "D3D11.1 device unavailable");
		require(SUCCEEDED(base_context.As(&context)), "D3D11.1 context unavailable");
		state.mOrigDevice1 = device.Get();
		state.mOrigContext1 = context.Get();
		hacker_context = std::make_unique<HackerContext>(device.Get(), context.Get());
		state.mHackerContext = hacker_context.get();
		device.As(&messages);
	}

	D3DFixture(const D3DFixture &) = delete;
	D3DFixture &operator=(const D3DFixture &) = delete;
	D3DFixture(D3DFixture &&) = delete;
	D3DFixture &operator=(D3DFixture &&) = delete;

	D3DDeviceBoundary *attach_boundary(bool rebind_hacker_context = false)
	{
		boundary.Attach(new D3DDeviceBoundary(device.Get()));
		state.mOrigDevice1 = boundary.Get();
		if (rebind_hacker_context)
		{
			hacker_context = std::make_unique<HackerContext>(boundary.Get(), context.Get());
			state.mHackerContext = hacker_context.get();
		}
		return boundary.Get();
	}

	template <typename Texel> std::vector<Texel> read_texture2d(ID3D11Texture2D *texture) const
	{
		D3D11_TEXTURE2D_DESC desc{};
		texture->GetDesc(&desc);
		desc.Usage = D3D11_USAGE_STAGING;
		desc.BindFlags = 0;
		desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		desc.MiscFlags = 0;
		Microsoft::WRL::ComPtr<ID3D11Texture2D> staging;
		require(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &staging)), "staging texture creation failed");
		context->CopyResource(staging.Get(), texture);
		std::vector<Texel> texels(static_cast<size_t>(desc.Width) * desc.Height);
		const size_t row_bytes = static_cast<size_t>(desc.Width) * sizeof(Texel);
		D3D11_MAPPED_SUBRESOURCE mapped{};
		require(SUCCEEDED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)), "texture readback failed");
		const bool valid = mapped.pData != nullptr && mapped.RowPitch >= row_bytes;
		if (valid)
		{
			for (UINT row = 0; row < desc.Height; ++row)
			{
				const auto *source =
				    static_cast<const unsigned char *>(mapped.pData) + static_cast<size_t>(row) * mapped.RowPitch;
				std::memcpy(texels.data() + static_cast<size_t>(row) * desc.Width, source, row_bytes);
			}
		}
		context->Unmap(staging.Get(), 0);
		require(valid, "texture readback returned invalid pitch or data");
		return texels;
	}

	void require_no_errors()
	{
		if (!messages)
			return;
		for (UINT64 index = 0; index < messages->GetNumStoredMessagesAllowedByRetrievalFilter(); ++index)
		{
			SIZE_T size = 0;
			require(SUCCEEDED(messages->GetMessage(index, nullptr, &size)), "could not query D3D diagnostics");
			std::vector<unsigned char> storage(size);
			auto *message = reinterpret_cast<D3D11_MESSAGE *>(storage.data());
			require(SUCCEEDED(messages->GetMessage(index, message, &size)), "could not read D3D diagnostic");
			if (message->Severity == D3D11_MESSAGE_SEVERITY_ERROR ||
			    message->Severity == D3D11_MESSAGE_SEVERITY_CORRUPTION)
				throw std::runtime_error(message->pDescription);
		}
	}

	~D3DFixture()
	{
		if (context)
			context->ClearState();
		hacker_context.reset();
		boundary.Reset();
		messages.Reset();
		context.Reset();
		device.Reset();
		if (module)
			FreeLibrary(module);
	}
};

Microsoft::WRL::ComPtr<ID3DBlob> compile_typed_uav_shader(const char *source, const char *profile)
{
	Microsoft::WRL::ComPtr<ID3DBlob> code;
	Microsoft::WRL::ComPtr<ID3DBlob> errors;
	const HRESULT hr = D3DCompile(source, strlen(source), "typed-uav-test", nullptr, nullptr, "main", profile,
	                              D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
	if (FAILED(hr))
		throw std::runtime_error(errors ? static_cast<const char *>(errors->GetBufferPointer())
		                                : "typed UAV shader compilation failed");
	return code;
}

constexpr char typed_uav_pixel[] =
    "RWTexture2D<float4> image : register(u3);"
    "void main(float4 p : SV_Position) { image[uint2(0,0)] = image[uint2(0,0)] + float4(1,2,3,4); }";
constexpr char typed_uav_compute[] =
    "RWTexture2D<float4> image : register(u0);"
    "[numthreads(1,1,1)] void main() { image[uint2(0,0)] = image[uint2(0,0)] + float4(1,2,3,4); }";
constexpr char typed_uav_mixed[] = "RWTexture2D<float4> output : register(u0); RWTexture2D<float> input : register(u1);"
                                   "[numthreads(1,1,1)] void main() { output[uint2(0,0)] = input[uint2(0,0)] + 5; }";
constexpr char typed_uav_store[] = "RWTexture2D<float4> image : register(u0);"
                                   "[numthreads(1,1,1)] void main() { image[uint2(0,0)] = 9; }";

void inspects_real_typed_uav_bytecode()
{
	const struct
	{
		const char *source;
		const char *profile;
		bool additional;
		uint64_t mask;
	} cases[] = {{typed_uav_pixel, "ps_5_0", true, 0x8},
	             {typed_uav_mixed, "cs_5_0", false, 0x2},
	             {typed_uav_store, "cs_5_0", false, 0},
	             {"RWTexture2D<float> image : register(u63);"
	              "[numthreads(1,1,1)] void main() { image[uint2(0,0)] += 1; }",
	              "cs_5_0", false, 0x8000000000000000ull},
	             {"RWTexture2D<float> image : register(u3);"
	              "static const float values[4] = { 2, 3, 5, 7 };"
	              "[numthreads(1,1,1)] void main(uint3 i : SV_DispatchThreadID) { image[i.xy] += values[i.x & 3]; }",
	              "cs_5_0", false, 0x8},
	             {"RWTexture2D<float4> image : register(u7); RWTexture2D<uint> result : register(u0);"
	              "[numthreads(1,1,1)] void main() { uint status; float4 v = image.Load(uint2(0,0), status);"
	              "result[uint2(0,0)] = CheckAccessFullyMapped(status) ? asuint(v.x) : 0; }",
	              "cs_5_0", true, 0x80},
	             {"RWByteAddressBuffer raw : register(u0); RWStructuredBuffer<uint> data : register(u1);"
	              "[numthreads(1,1,1)] void main() { data[0] = raw.Load(0) + data[1]; }",
	              "cs_5_0", false, 0}};
	for (const auto &test : cases)
	{
		const auto code = compile_typed_uav_shader(test.source, test.profile);
		const auto info = InspectTypedUavLoads(code->GetBufferPointer(), code->GetBufferSize());
		require(info.requiresAdditionalFormats == test.additional, "incorrect SFI0 additional-format requirement");
		require(info.typedLoadUavMask == test.mask, "incorrect typed-load slot mask");
	}
}

void rejects_malformed_typed_uav_bytecode()
{
	const auto code = compile_typed_uav_shader(typed_uav_pixel, "ps_5_0");
	const auto *bytes = static_cast<const unsigned char *>(code->GetBufferPointer());
	for (size_t size = 0; size < code->GetBufferSize(); ++size)
	{
		const auto info = InspectTypedUavLoads(bytes, size);
		require(!info.requiresAdditionalFormats && info.typedLoadUavMask == 0, "truncated DXBC was accepted");
	}
	for (size_t field : {size_t{0}, size_t{5}, size_t{6}, size_t{7}, size_t{8}})
	{
		std::vector<unsigned char> corrupt(bytes, bytes + code->GetBufferSize());
		const uint32_t invalid = 0xffffffff;
		memcpy(corrupt.data() + field * 4, &invalid, 4);
		const auto info = InspectTypedUavLoads(corrupt.data(), corrupt.size());
		require(!info.requiresAdditionalFormats && info.typedLoadUavMask == 0, "corrupt DXBC was accepted");
	}
	const auto info = InspectTypedUavLoads(nullptr, 100);
	require(!info.requiresAdditionalFormats && info.typedLoadUavMask == 0, "null bytecode was accepted");
	// Mutate a real load's UAV index to an unknown/relative encoding. Its
	// requirements remain valid, but selecting only the old immediate slot is unsafe.
	std::vector<uint32_t> indexed(code->GetBufferSize() / 4);
	memcpy(indexed.data(), bytes, code->GetBufferSize());
	bool changed = false;
	for (size_t chunk = 0; chunk < indexed[7]; ++chunk)
	{
		const size_t offset = indexed[8 + chunk] / 4;
		if (indexed[offset] != 0x58454853 && indexed[offset] != 0x52444853)
			continue;
		const size_t start = offset + 2;
		const size_t end = start + indexed[start + 1];
		for (size_t at = start + 2; at < end;)
		{
			const unsigned opcode = indexed[at] & 0x7ff;
			const size_t count = opcode == 53 ? indexed[at + 1] : (indexed[at] >> 24) & 0x7f;
			if (opcode == 163)
			{
				indexed[at + count - 2] |= 2u << 22;
				changed = true;
			}
			at += count;
		}
	}
	require(changed, "compiler did not emit the expected typed load");
	const auto relative = InspectTypedUavLoads(indexed.data(), indexed.size() * 4);
	require(relative.requiresAdditionalFormats && relative.typedLoadUavMask == ~uint64_t{0},
	        "unrecognized UAV operand did not check every slot");
}

struct TypedUavFixture
{
	D3DFixture d3d;
	D3DDeviceBoundary *boundary;
	HackerDevice *device;
	std::unique_ptr<HackerContext> context;
	const bool old_fix_enabled = G->fix_enabled;
	const UINT old_hunting = G->hunting;
	FILE *old_log = LogFile;
	FILE *log = nullptr;
	std::vector<Microsoft::WRL::ComPtr<ID3D11DeviceChild>> shaders;

	explicit TypedUavFixture(bool additional = false, DXGI_FORMAT unsupported = DXGI_FORMAT_R32G32B32A32_FLOAT,
	                         bool fail_queries = false)
	{
		require(tmpfile_s(&log) == 0 && log, "could not capture guard diagnostics");
		LogFile = log;
		boundary = new D3DDeviceBoundary(d3d.device.Get());
		boundary->override_typed_loads = true;
		boundary->typed_load_additional_formats = additional;
		boundary->unsupported_typed_load_format = unsupported;
		boundary->fail_typed_load_queries = fail_queries;
		device = new HackerDevice(boundary, d3d.context.Get());
		context = std::make_unique<HackerContext>(boundary, d3d.context.Get());
		context->SetHackerDevice(device);
		G->fix_enabled = true;
		G->hunting = HUNTING_MODE_DISABLED;
	}

	Microsoft::WRL::ComPtr<ID3D11ComputeShader> compute(const char *source)
	{
		const auto code = compile_typed_uav_shader(source, "cs_5_0");
		Microsoft::WRL::ComPtr<ID3D11ComputeShader> shader;
		require(
		    SUCCEEDED(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &shader)),
		    "compute shader creation failed");
		shaders.emplace_back(shader);
		return shader;
	}

	Microsoft::WRL::ComPtr<ID3D11PixelShader> pixel(const char *source)
	{
		const auto code = compile_typed_uav_shader(source, "ps_5_0");
		Microsoft::WRL::ComPtr<ID3D11PixelShader> shader;
		require(SUCCEEDED(device->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &shader)),
		        "pixel shader creation failed");
		shaders.emplace_back(shader);
		return shader;
	}

	Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> texture(DXGI_FORMAT format)
	{
		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = desc.Height = desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
		desc.Format = format;
		desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
		Microsoft::WRL::ComPtr<ID3D11Texture2D> resource;
		require(SUCCEEDED(d3d.device->CreateTexture2D(&desc, nullptr, &resource)), "UAV texture creation failed");
		Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> view;
		require(SUCCEEDED(device->CreateUnorderedAccessView(resource.Get(), nullptr, &view)), "UAV creation failed");
		const float initial[] = {2, 2, 2, 2};
		d3d.context->ClearUnorderedAccessViewFloat(view.Get(), initial);
		return view;
	}

	std::array<float, 4> read(ID3D11UnorderedAccessView *view)
	{
		Microsoft::WRL::ComPtr<ID3D11Resource> resource;
		view->GetResource(&resource);
		Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
		require(SUCCEEDED(resource.As(&texture)), "UAV was not a texture");
		D3D11_TEXTURE2D_DESC desc{};
		texture->GetDesc(&desc);
		desc.Usage = D3D11_USAGE_STAGING;
		desc.BindFlags = 0;
		desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		Microsoft::WRL::ComPtr<ID3D11Texture2D> staging;
		require(SUCCEEDED(d3d.device->CreateTexture2D(&desc, nullptr, &staging)), "readback texture creation failed");
		d3d.context->CopyResource(staging.Get(), texture.Get());
		D3D11_MAPPED_SUBRESOURCE mapped{};
		require(SUCCEEDED(d3d.context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)), "UAV readback failed");
		std::array<float, 4> values{};
		memcpy(values.data(), mapped.pData, desc.Format == DXGI_FORMAT_R32_FLOAT ? 4 : 16);
		d3d.context->Unmap(staging.Get(), 0);
		return values;
	}

	std::string diagnostics()
	{
		fflush(log);
		rewind(log);
		std::string text;
		char buffer[1024];
		while (const size_t count = fread(buffer, 1, sizeof(buffer), log))
			text.append(buffer, count);
		return text;
	}

	~TypedUavFixture()
	{
		d3d.context->ClearState();
		for (const auto &shader : shaders)
			CleanupShaderMaps(shader.Get());
		shaders.clear();
		context.reset();
		device->Release(); // owns the boundary's initial reference
		G->fix_enabled = old_fix_enabled;
		G->hunting = old_hunting;
		LogFile = old_log;
		fclose(log);
	}
};

void classifies_typed_uav_formats_and_old_runtimes()
{
	TypedUavFixture fixture;
	for (const auto format : {DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32_SINT})
		require(fixture.device->GetTypedUavGuard().SupportsFormat(format), "baseline typed load format was blocked");
	D3D11_UNORDERED_ACCESS_VIEW_DESC desc{};
	desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
	desc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
	require(!fixture.device->GetTypedUavGuard().SupportsFormat(desc), "unsupported typed texture was allowed");
	desc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
	desc.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
	require(fixture.device->GetTypedUavGuard().SupportsFormat(desc), "raw UAV was blocked");
	desc.Buffer.Flags = 0;
	desc.Format = DXGI_FORMAT_UNKNOWN;
	require(fixture.device->GetTypedUavGuard().SupportsFormat(desc), "structured UAV was blocked");
	desc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
	require(fixture.device->GetTypedUavGuard().SupportsFormat(desc), "unknown inherited format was blocked");
	require(fixture.device->GetTypedUavGuard().SupportsFormat(DXGI_FORMAT_R8G8B8A8_UNORM),
	        "supported RGBA8 was blocked");
	TypedUavFixture rgba8(false, DXGI_FORMAT_R8G8B8A8_UNORM);
	require(!rgba8.device->GetTypedUavGuard().SupportsFormat(DXGI_FORMAT_R8G8B8A8_UNORM),
	        "unsupported RGBA8 was allowed");
	require(rgba8.device->GetTypedUavGuard().SupportsFormat(DXGI_FORMAT_R32G32B32A32_FLOAT),
	        "supported float4 was blocked");
	TypedUavFixture old_runtime(false, DXGI_FORMAT_UNKNOWN, true);
	require(old_runtime.device->GetTypedUavGuard().SupportsFormat(DXGI_FORMAT_R32_FLOAT),
	        "old runtime lost R32 support");
	require(!old_runtime.device->GetTypedUavGuard().SupportsFormat(DXGI_FORMAT_R32G32B32A32_FLOAT),
	        "failed format query allowed an unsupported additional format");
}

void guards_compute_typed_uav_loads()
{
	TypedUavFixture fixture;
	const auto shader = fixture.compute(typed_uav_compute);
	const auto target = fixture.texture(DXGI_FORMAT_R32G32B32A32_FLOAT);
	ID3D11UnorderedAccessView *bound = target.Get();
	const auto view_references = target->AddRef();
	target->Release();
	fixture.context->CSSetShader(shader.Get(), nullptr, 0);
	fixture.context->CSSetUnorderedAccessViews(0, 1, &bound, nullptr);
	const auto skipped = Profiling::skipped_draw_calls;
	fixture.context->Dispatch(1, 1, 1);
	D3D11_BUFFER_DESC desc{};
	desc.ByteWidth = 12;
	desc.MiscFlags = D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS;
	const UINT counts[] = {1, 1, 1};
	D3D11_SUBRESOURCE_DATA data{};
	data.pSysMem = counts;
	Microsoft::WRL::ComPtr<ID3D11Buffer> args;
	require(SUCCEEDED(fixture.d3d.device->CreateBuffer(&desc, &data, &args)), "indirect args creation failed");
	fixture.context->DispatchIndirect(args.Get(), 0);
	G->fix_enabled = false;
	fixture.context->Dispatch(1, 1, 1);
	require(fixture.read(target.Get()) == std::array<float, 4>{2, 2, 2, 2}, "unsupported dispatch changed its UAV");
	require(Profiling::skipped_draw_calls == skipped + 3, "dispatch skips were not counted exactly once");
	fixture.d3d.context->ClearState();
	require(target->AddRef() == view_references, "guard leaked a UAV reference");
	target->Release();
	const auto log = fixture.diagnostics();
	const std::string marker = "Typed UAV crash guard skipped dispatch:";
	const auto first = log.find(marker);
	require(first != std::string::npos && log.find(marker, first + 1) == std::string::npos,
	        "guard did not log exactly once per shader/slot/format");
	fixture.d3d.require_no_errors();
}

void allows_write_only_slots_beside_typed_loads()
{
	TypedUavFixture fixture;
	const auto shader = fixture.compute(typed_uav_mixed);
	const auto output = fixture.texture(DXGI_FORMAT_R32G32B32A32_FLOAT);
	const auto input = fixture.texture(DXGI_FORMAT_R32_FLOAT);
	ID3D11UnorderedAccessView *views[] = {output.Get(), input.Get()};
	fixture.context->CSSetShader(shader.Get(), nullptr, 0);
	fixture.context->CSSetUnorderedAccessViews(0, 2, views, nullptr);
	const auto skipped = Profiling::skipped_draw_calls;
	fixture.context->Dispatch(1, 1, 1);
	require(fixture.read(output.Get()) == std::array<float, 4>{7, 7, 7, 7}, "legal mixed-format dispatch was skipped");
	require(Profiling::skipped_draw_calls == skipped, "write-only slot caused a false skip");
	fixture.d3d.require_no_errors();
}

void guards_pixel_typed_uav_loads()
{
	TypedUavFixture fixture;
	const auto vertex_code = compile_typed_uav_shader(
	    "float4 main(uint i : SV_VertexID) : SV_Position { return float4(i == 2 ? 3 : -1, i == 1 ? 3 : -1, 0, 1); }",
	    "vs_5_0");
	Microsoft::WRL::ComPtr<ID3D11VertexShader> vertex;
	require(SUCCEEDED(fixture.d3d.device->CreateVertexShader(vertex_code->GetBufferPointer(),
	                                                         vertex_code->GetBufferSize(), nullptr, &vertex)),
	        "vertex shader creation failed");
	fixture.context->VSSetShader(vertex.Get(), nullptr, 0);
	fixture.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	const D3D11_VIEWPORT viewport{0, 0, 1, 1, 0, 1};
	fixture.context->RSSetViewports(1, &viewport);
	D3D11_RASTERIZER_DESC raster{};
	raster.FillMode = D3D11_FILL_SOLID;
	raster.CullMode = D3D11_CULL_NONE;
	Microsoft::WRL::ComPtr<ID3D11RasterizerState> raster_state;
	require(SUCCEEDED(fixture.d3d.device->CreateRasterizerState(&raster, &raster_state)), "rasterizer creation failed");
	fixture.context->RSSetState(raster_state.Get());
	const auto shader = fixture.pixel(typed_uav_pixel);
	const auto target = fixture.texture(DXGI_FORMAT_R32G32B32A32_FLOAT);
	ID3D11UnorderedAccessView *view = target.Get();
	fixture.context->PSSetShader(shader.Get(), nullptr, 0);
	fixture.context->OMSetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 3, 1, &view, nullptr);
	const auto skipped = Profiling::skipped_draw_calls;
	fixture.context->Draw(3, 0);
	G->fix_enabled = false;
	fixture.context->Draw(3, 0);
	require(fixture.read(target.Get()) == std::array<float, 4>{2, 2, 2, 2}, "unsafe pixel shader executed");
	require(Profiling::skipped_draw_calls == skipped + 2, "pixel skip accounting changed");
	const auto log = fixture.diagnostics();
	require(log.find("Typed UAV crash guard skipped draw: stage=ps") != std::string::npos,
	        "pixel skip diagnostic was missing");
	const auto safe_shader = fixture.pixel(
	    "RWTexture2D<float> image : register(u3); void main(float4 p : SV_Position) { image[uint2(0,0)] += 1; }");
	const auto safe = fixture.texture(DXGI_FORMAT_R32_FLOAT);
	view = safe.Get();
	fixture.context->PSSetShader(safe_shader.Get(), nullptr, 0);
	fixture.context->OMSetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 3, 1, &view, nullptr);
	fixture.context->Draw(3, 0);
	require(fixture.read(safe.Get())[0] == 3, "legal R32 pixel shader was skipped");
	fixture.d3d.require_no_errors();
}

void arms_late_and_checks_effective_shaders()
{
	TypedUavFixture fixture(true);
	const auto unsafe = fixture.compute(typed_uav_compute);
	require(!fixture.device->GetTypedUavGuard().IsActive(), "capable device armed before an unsupported UAV existed");
	const auto target = fixture.texture(DXGI_FORMAT_R32G32B32A32_FLOAT);
	require(fixture.device->GetTypedUavGuard().IsActive(), "late unsupported UAV failed to arm the guard");
	const auto safe = fixture.compute(typed_uav_store);
	ID3D11UnorderedAccessView *view = target.Get();
	fixture.context->CSSetUnorderedAccessViews(0, 1, &view, nullptr);
	fixture.context->CSSetShader(safe.Get(), nullptr, 0);
	// Mimic command-list/reload binding without updating HackerContext's shadow.
	fixture.d3d.context->CSSetShader(unsafe.Get(), nullptr, 0);
	fixture.context->Dispatch(1, 1, 1);
	require(fixture.read(target.Get()) == std::array<float, 4>{2, 2, 2, 2},
	        "effective unsafe shader escaped the guard");
	fixture.d3d.context->CSSetShader(safe.Get(), nullptr, 0);
	fixture.context->Dispatch(1, 1, 1);
	require(fixture.read(target.Get()) == std::array<float, 4>{9, 9, 9, 9}, "effective write-only shader was skipped");
	fixture.d3d.require_no_errors();
	TypedUavFixture compliant(true, DXGI_FORMAT_UNKNOWN);
	const auto supported_shader = compliant.compute(typed_uav_compute);
	const auto supported_target = compliant.texture(DXGI_FORMAT_R32G32B32A32_FLOAT);
	require(!compliant.device->GetTypedUavGuard().IsActive(), "compliant device armed the guard");
	view = supported_target.Get();
	compliant.context->CSSetUnorderedAccessViews(0, 1, &view, nullptr);
	compliant.context->CSSetShader(supported_shader.Get(), nullptr, 0);
	compliant.context->Dispatch(1, 1, 1);
	require(compliant.read(supported_target.Get()) == std::array<float, 4>{3, 4, 5, 6},
	        "compliant dispatch did not run");
	compliant.d3d.require_no_errors();
}

void cleans_typed_uav_handles_and_logs_creation_failures()
{
	TypedUavFixture fixture;
	const auto shader = fixture.compute(typed_uav_compute);
	const auto references = shader->AddRef();
	shader->Release();
	CleanupShaderMaps(shader.Get());
	const auto target = fixture.texture(DXGI_FORMAT_R32G32B32A32_FLOAT);
	ID3D11UnorderedAccessView *view = target.Get();
	fixture.context->CSSetShader(shader.Get(), nullptr, 0);
	fixture.context->CSSetUnorderedAccessViews(0, 1, &view, nullptr);
	const auto skipped = Profiling::skipped_draw_calls;
	fixture.context->Dispatch(1, 1, 1);
	require(fixture.read(target.Get()) == std::array<float, 4>{3, 4, 5, 6},
	        "cleaned handle retained stale load metadata");
	require(Profiling::skipped_draw_calls == skipped, "cleaned shader handle was falsely skipped");
	fixture.d3d.context->ClearState();
	require(shader->AddRef() == references, "guard leaked a shader reference");
	shader->Release();
	const auto code = compile_typed_uav_shader(typed_uav_compute, "cs_5_0");
	fixture.boundary->reject_typed_load_shaders = true;
	for (unsigned attempt = 0; attempt < 20; ++attempt)
	{
		Microsoft::WRL::ComPtr<ID3D11ComputeShader> rejected;
		require(fixture.device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr,
		                                            &rejected) == E_INVALIDARG &&
		            !rejected,
		        "driver rejection contract changed");
	}
	const auto log = fixture.diagnostics();
	size_t count = 0;
	for (size_t at = 0; (at = log.find("Typed UAV shader creation failed:", at)) != std::string::npos; ++at)
		++count;
	require(count == 16 && log.find("hr=0x80070057 stage=cs") != std::string::npos &&
	            log.find("TypedUAVLoadAdditionalFormats=0") != std::string::npos,
	        "creation diagnostic was missing or unbounded");
	fixture.d3d.require_no_errors();
}

void guards_command_list_resources_and_custom_shaders()
{
	TypedUavFixture fixture(true);
	CustomShader custom;
	custom.cs_bytecode = compile_typed_uav_shader(typed_uav_compute, "cs_5_0").Detach();
	custom.cs_override = true;
	custom.substantiate(fixture.boundary, fixture.device);
	require(!fixture.device->GetTypedUavGuard().IsActive(), "custom shader armed a capable device");
	fixture.d3d.context->CSSetShader(custom.cs, nullptr, 0);
	D3D11_TEXTURE2D_DESC desc{};
	desc.Width = desc.Height = desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
	desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
	desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
	Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
	require(SUCCEEDED(fixture.d3d.device->CreateTexture2D(&desc, nullptr, &texture)), "custom texture creation failed");
	CommandListState state;
	state.mHackerDevice = fixture.device;
	state.mHackerContext = fixture.context.get();
	state.mOrigDevice1 = fixture.boundary;
	state.mOrigContext1 = fixture.d3d.context.Get();
	ResourceCopyOperation bind;
	bind.options = ResourceCopyOptions::REFERENCE;
	require(bind.dst.ParseTarget(L"cs-u0", false, nullptr, nullptr), "custom UAV binding was rejected");
	bind.CopyResourceToResource(&state, texture.Get(), nullptr, 0, 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0);
	Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> view;
	fixture.d3d.context->CSGetUnorderedAccessViews(0, 1, &view);
	require(view != nullptr, "command list did not create/bind its UAV");
	require(fixture.device->GetTypedUavGuard().IsActive(), "internal UAV creation failed to arm the guard");
	const float initial[] = {2, 2, 2, 2};
	fixture.d3d.context->ClearUnorderedAccessViewFloat(view.Get(), initial);
	CommandList commands;
	std::wstring dispatch = L"1, 1, 1";
	require(ParseCommandListGeneralCommands(L"CommandListGuard", L"dispatch", &dispatch, nullptr, &commands, nullptr,
	                                        &config_namespace),
	        "custom dispatch command was rejected");
	const auto skipped = Profiling::skipped_draw_calls;
	for (const auto &command : commands.commands)
		command->run(&state);
	require(fixture.read(view.Get()) == std::array<float, 4>{2, 2, 2, 2}, "injected custom dispatch escaped the guard");
	require(Profiling::skipped_draw_calls == skipped + 1, "injected dispatch skip was not counted once");
	CleanupShaderMaps(custom.cs);
	fixture.d3d.require_no_errors();
}

void registers_actual_shaderfixes_and_retained_original_bytecode()
{
	struct ShaderFiles
	{
		std::filesystem::path root;
		std::wstring old_path = G->SHADER_PATH;
		std::wstring old_cache = G->SHADER_CACHE_PATH;
		const ShaderHashType old_hash_type = G->shader_hash_type;
		const bool old_reloadable = G->config_reloadable;
		ShaderFiles()
		{
			wchar_t temporary[MAX_PATH];
			wchar_t path[MAX_PATH];
			require(GetTempPathW(MAX_PATH, temporary) != 0 && GetTempFileNameW(temporary, L"uav", 0, path) != 0,
			        "could not reserve ShaderFixes test directory");
			root = path;
			require(DeleteFileW(path) && CreateDirectoryW(path, nullptr), "could not create ShaderFixes directory");
			wcscpy_s(G->SHADER_PATH, root.c_str());
			wcscpy_s(G->SHADER_CACHE_PATH, root.c_str());
			G->shader_hash_type = ShaderHashType::FNV;
			G->config_reloadable = true;
		}
		void replacement(ID3DBlob *original, ID3DBlob *replacement)
		{
			wchar_t filename[64];
			swprintf_s(filename, L"%016llx-cs_replace.bin",
			           fnv_64_buf(original->GetBufferPointer(), original->GetBufferSize()));
			std::ofstream output(root / filename, std::ios::binary);
			output.write(static_cast<const char *>(replacement->GetBufferPointer()),
			             static_cast<std::streamsize>(replacement->GetBufferSize()));
			require(output.good(), "could not write replacement bytecode");
		}
		~ShaderFiles()
		{
			wcscpy_s(G->SHADER_PATH, old_path.c_str());
			wcscpy_s(G->SHADER_CACHE_PATH, old_cache.c_str());
			G->shader_hash_type = old_hash_type;
			G->config_reloadable = old_reloadable;
			std::filesystem::remove_all(root);
		}
	} files;
	TypedUavFixture fixture;
	const auto safe_code = compile_typed_uav_shader(typed_uav_store, "cs_5_0");
	const auto unsafe_code = compile_typed_uav_shader(typed_uav_compute, "cs_5_0");
	files.replacement(safe_code.Get(), unsafe_code.Get());
	const auto unsafe_replacement = fixture.compute(typed_uav_store);
	const auto target = fixture.texture(DXGI_FORMAT_R32G32B32A32_FLOAT);
	ID3D11UnorderedAccessView *view = target.Get();
	fixture.context->CSSetUnorderedAccessViews(0, 1, &view, nullptr);
	fixture.context->CSSetShader(unsafe_replacement.Get(), nullptr, 0);
	fixture.context->Dispatch(1, 1, 1);
	require(fixture.read(target.Get()) == std::array<float, 4>{2, 2, 2, 2},
	        "unsafe ShaderFixes replacement was not guarded");
	files.replacement(unsafe_code.Get(), safe_code.Get());
	G->hunting = HUNTING_MODE_SOFT_DISABLED; // retain original for the normal fixes-off path
	const auto safe_replacement = fixture.compute(typed_uav_compute);
	fixture.context->CSSetShader(safe_replacement.Get(), nullptr, 0);
	fixture.context->Dispatch(1, 1, 1);
	require(fixture.read(target.Get()) == std::array<float, 4>{9, 9, 9, 9},
	        "safe ShaderFixes replacement was falsely skipped");
	G->hunting = HUNTING_MODE_ENABLED;
	G->fix_enabled = false;
	fixture.context->CSSetShader(safe_replacement.Get(), nullptr, 0);
	fixture.context->Dispatch(1, 1, 1);
	require(fixture.read(target.Get()) == std::array<float, 4>{9, 9, 9, 9},
	        "retained unsafe original escaped the guard");
	fixture.d3d.require_no_errors();
}

void guards_deferred_typed_uav_submissions()
{
	TypedUavFixture fixture;
	const auto unsafe = fixture.compute(typed_uav_compute);
	const auto safe = fixture.compute(typed_uav_store);
	const auto pixel = fixture.pixel(typed_uav_pixel);
	const auto mixed = fixture.compute(typed_uav_mixed);
	const auto scalar_pixel = fixture.pixel(
	    "RWTexture2D<float> image : register(u3); void main(float4 p : SV_Position) { image[uint2(0,0)] += 1; }");
	const auto target = fixture.texture(DXGI_FORMAT_R32G32B32A32_FLOAT);
	const auto pixel_target = fixture.texture(DXGI_FORMAT_R32G32B32A32_FLOAT);
	const auto input = fixture.texture(DXGI_FORMAT_R32_FLOAT);
	const auto scalar_target = fixture.texture(DXGI_FORMAT_R32_FLOAT);
	D3D11_BUFFER_DESC args_desc{};
	args_desc.ByteWidth = 12;
	args_desc.MiscFlags = D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS;
	const UINT groups[] = {1, 1, 1};
	D3D11_SUBRESOURCE_DATA args_data{};
	args_data.pSysMem = groups;
	Microsoft::WRL::ComPtr<ID3D11Buffer> args;
	require(SUCCEEDED(fixture.d3d.device->CreateBuffer(&args_desc, &args_data, &args)),
	        "deferred indirect args failed");
	const auto vertex_code = compile_typed_uav_shader(
	    "float4 main(uint i : SV_VertexID) : SV_Position { return float4(i == 2 ? 3 : -1, i == 1 ? 3 : -1, 0, 1); }",
	    "vs_5_0");
	Microsoft::WRL::ComPtr<ID3D11VertexShader> vertex;
	require(SUCCEEDED(fixture.d3d.device->CreateVertexShader(vertex_code->GetBufferPointer(),
	                                                         vertex_code->GetBufferSize(), nullptr, &vertex)),
	        "deferred vertex shader creation failed");
	D3D11_RASTERIZER_DESC raster{};
	raster.FillMode = D3D11_FILL_SOLID;
	raster.CullMode = D3D11_CULL_NONE;
	Microsoft::WRL::ComPtr<ID3D11RasterizerState> raster_state;
	require(SUCCEEDED(fixture.d3d.device->CreateRasterizerState(&raster, &raster_state)), "deferred rasterizer failed");
	for (bool context1 : {false, true})
	{
		Microsoft::WRL::ComPtr<ID3D11DeviceContext> deferred;
		if (context1)
		{
			Microsoft::WRL::ComPtr<ID3D11DeviceContext1> created;
			require(SUCCEEDED(fixture.device->CreateDeferredContext1(0, &created)),
			        "deferred context1 creation failed");
			deferred = created;
		}
		else
			require(SUCCEEDED(fixture.device->CreateDeferredContext(0, &deferred)), "deferred context creation failed");
		auto play = [&](BOOL restore)
		{
			Microsoft::WRL::ComPtr<ID3D11CommandList> commands;
			require(SUCCEEDED(deferred->FinishCommandList(restore, &commands)), "deferred recording failed");
			fixture.d3d.context->ExecuteCommandList(commands.Get(), FALSE);
		};
		const float initial[] = {2, 2, 2, 2};
		fixture.d3d.context->ClearUnorderedAccessViewFloat(target.Get(), initial);
		ID3D11UnorderedAccessView *view = target.Get();
		deferred->CSSetShader(unsafe.Get(), nullptr, 0);
		deferred->CSSetUnorderedAccessViews(0, 1, &view, nullptr);
		Microsoft::WRL::ComPtr<ID3D11ComputeShader> bound_compute;
		deferred->CSGetShader(&bound_compute, nullptr, nullptr);
		Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> bound_compute_view;
		deferred->CSGetUnorderedAccessViews(0, 1, &bound_compute_view);
		require(bound_compute.Get() == unsafe.Get() && bound_compute_view.Get() == target.Get(),
		        "deferred compute getters did not return the effective bindings");
		const auto skipped = Profiling::skipped_draw_calls;
		G->fix_enabled = false;
		deferred->Dispatch(1, 1, 1);
		deferred->DispatchIndirect(args.Get(), 0);
		play(TRUE);
		deferred->Dispatch(1, 1, 1); // RestoreDeferredContextState retains the unsafe binding.
		play(TRUE);
		require(fixture.read(target.Get()) == std::array<float, 4>{2, 2, 2, 2},
		        "unsafe deferred dispatch reached playback");
		require(Profiling::skipped_draw_calls == skipped + 3, "deferred dispatches were not skipped exactly once");
		deferred->CSSetShader(safe.Get(), nullptr, 0);
		deferred->Dispatch(1, 1, 1);
		play(FALSE);
		require(fixture.read(target.Get()) == std::array<float, 4>{9, 9, 9, 9}, "legal deferred store was skipped");
		ID3D11UnorderedAccessView *mixed_views[] = {target.Get(), input.Get()};
		deferred->CSSetShader(mixed.Get(), nullptr, 0);
		deferred->CSSetUnorderedAccessViews(0, 2, mixed_views, nullptr);
		deferred->Dispatch(1, 1, 1);
		play(FALSE);
		require(fixture.read(target.Get()) == std::array<float, 4>{7, 7, 7, 7},
		        "legal deferred mixed-format load was skipped");
		deferred->ClearState();
		fixture.d3d.context->ClearUnorderedAccessViewFloat(pixel_target.Get(), initial);
		view = pixel_target.Get();
		deferred->VSSetShader(vertex.Get(), nullptr, 0);
		deferred->PSSetShader(pixel.Get(), nullptr, 0);
		deferred->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		const D3D11_VIEWPORT viewport{0, 0, 1, 1, 0, 1};
		deferred->RSSetViewports(1, &viewport);
		deferred->RSSetState(raster_state.Get());
		deferred->OMSetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 3, 1, &view, nullptr);
		Microsoft::WRL::ComPtr<ID3D11PixelShader> bound_pixel;
		deferred->PSGetShader(&bound_pixel, nullptr, nullptr);
		Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> bound_pixel_view;
		deferred->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 3, 1, &bound_pixel_view);
		require(bound_pixel.Get() == pixel.Get() && bound_pixel_view.Get() == pixel_target.Get(),
		        "deferred pixel getters did not return the effective bindings");
		deferred->Draw(3, 0);
		play(TRUE);
		require(fixture.read(pixel_target.Get()) == std::array<float, 4>{2, 2, 2, 2},
		        "unsafe deferred pixel draw reached playback");
		fixture.d3d.context->ClearUnorderedAccessViewFloat(scalar_target.Get(), initial);
		view = scalar_target.Get();
		deferred->PSSetShader(scalar_pixel.Get(), nullptr, 0);
		deferred->OMSetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 3, 1, &view, nullptr);
		deferred->Draw(3, 0);
		play(FALSE);
		require(fixture.read(scalar_target.Get())[0] == 3, "legal deferred pixel draw did not execute");
		fixture.d3d.require_no_errors();
	}
}

// A guarded memory page pauses the registration scan after the driver returns.
// This is an OS-memory boundary, not a mock of shader registration or its lock.
struct ShaderRegistrationReadGate;
thread_local ShaderRegistrationReadGate *shader_registration_read_gate = nullptr;

struct ShaderRegistrationReadGate
{
	void *bytes = nullptr;
	size_t length = 0;
	HANDLE entered = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	HANDLE resume = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	PVOID handler = nullptr;
	std::atomic<bool> faulted{false};
	std::thread worker;

	static LONG CALLBACK on_exception(EXCEPTION_POINTERS *exception)
	{
		auto *gate = shader_registration_read_gate;
		if (!gate || exception->ExceptionRecord->ExceptionCode != STATUS_GUARD_PAGE_VIOLATION ||
		    exception->ExceptionRecord->NumberParameters < 2)
			return EXCEPTION_CONTINUE_SEARCH;
		const ULONG_PTR address = exception->ExceptionRecord->ExceptionInformation[1];
		const ULONG_PTR start = reinterpret_cast<ULONG_PTR>(gate->bytes);
		if (address < start || address - start >= gate->length)
			return EXCEPTION_CONTINUE_SEARCH;
		gate->faulted.store(true, std::memory_order_relaxed);
		SetEvent(gate->entered);
		WaitForSingleObject(gate->resume, INFINITE);
		return EXCEPTION_CONTINUE_EXECUTION;
	}

	explicit ShaderRegistrationReadGate(ID3DBlob *code)
	{
		length = code->GetBufferSize();
		bytes = VirtualAlloc(nullptr, length, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
		require(bytes && entered && resume, "could not create shader registration memory/events");
		memcpy(bytes, code->GetBufferPointer(), code->GetBufferSize());
		handler = AddVectoredExceptionHandler(1, on_exception);
		require(handler != nullptr, "could not register shader memory handler");
	}
	ShaderRegistrationReadGate(const ShaderRegistrationReadGate &) = delete;
	ShaderRegistrationReadGate &operator=(const ShaderRegistrationReadGate &) = delete;

	~ShaderRegistrationReadGate()
	{
		SetEvent(resume);
		if (worker.joinable())
			worker.join();
		if (handler)
			RemoveVectoredExceptionHandler(handler);
		if (bytes)
			VirtualFree(bytes, 0, MEM_RELEASE);
		CloseHandle(entered);
		CloseHandle(resume);
	}
};

void duplicate_shader_creation_keeps_live_guard_metadata()
{
	TypedUavFixture fixture;
	const auto original = fixture.compute(typed_uav_compute);
	const auto target = fixture.texture(DXGI_FORMAT_R32G32B32A32_FLOAT);
	ID3D11UnorderedAccessView *view = target.Get();
	fixture.context->CSSetShader(original.Get(), nullptr, 0);
	fixture.context->CSSetUnorderedAccessViews(0, 1, &view, nullptr);
	const auto code = compile_typed_uav_shader(typed_uav_compute, "cs_5_0");
	ShaderRegistrationReadGate gate(code.Get());
	fixture.boundary->duplicate_compute_shader = original.Get();
	fixture.boundary->compute_shader_created = [&](const void *bytes, SIZE_T length)
	{
		DWORD old_protection = 0;
		require(VirtualProtect(const_cast<void *>(bytes), length, PAGE_READONLY | PAGE_GUARD, &old_protection) != FALSE,
		        "could not guard the registration scan");
	};
	HRESULT result = E_FAIL;
	Microsoft::WRL::ComPtr<ID3D11ComputeShader> duplicate;
	gate.worker = std::thread(
	    [&]()
	    {
		    shader_registration_read_gate = &gate;
		    try
		    {
			    result = fixture.device->CreateComputeShader(gate.bytes, code->GetBufferSize(), nullptr, &duplicate);
		    }
		    catch (...)
		    {
			    result = E_FAIL;
		    }
		    shader_registration_read_gate = nullptr;
		    SetEvent(gate.entered); // Also releases the controller if creation fails before scanning.
	    });
	const DWORD waited = WaitForSingleObject(gate.entered, 30000); // Deadlock watchdog only.
	const bool paused = waited == WAIT_OBJECT_0 && gate.faulted.load(std::memory_order_relaxed);
	const auto skipped = Profiling::skipped_draw_calls;
	if (paused)
		fixture.context->Dispatch(1, 1, 1);
	SetEvent(gate.resume);
	gate.worker.join();
	fixture.boundary->compute_shader_created = {};
	fixture.boundary->duplicate_compute_shader = nullptr;
	require(paused, "duplicate creation did not reach the guarded scan");
	require(SUCCEEDED(result) && duplicate.Get() == original.Get(), "driver duplicate creation contract changed");
	require(fixture.read(target.Get()) == std::array<float, 4>{2, 2, 2, 2},
	        "duplicate creation exposed an unsafe dispatch");
	require(Profiling::skipped_draw_calls == skipped + 1, "live shader metadata disappeared during duplicate creation");
	fixture.d3d.require_no_errors();
}

void final_resource_release_removes_live_metadata()
{
	D3DFixture fixture;
	D3D11_BUFFER_DESC desc{};
	desc.ByteWidth = 16;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	Microsoft::WRL::ComPtr<ID3D11Buffer> buffer;
	require(SUCCEEDED(fixture.device->CreateBuffer(&desc, nullptr, &buffer)), "tracked buffer creation failed");
	require(SUCCEEDED(ResourceReleaseTracker::Attach(buffer.Get())), "resource tracker attachment failed");
	auto *key = buffer.Get();
	G->mResources[key].hash = 0x2468;
	D3D11_SHADER_RESOURCE_VIEW_DESC view_desc{};
	view_desc.Format = DXGI_FORMAT_R32_FLOAT;
	view_desc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
	view_desc.Buffer.NumElements = 4;
	Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> view;
	require(SUCCEEDED(fixture.device->CreateShaderResourceView(buffer.Get(), &view_desc, &view)),
	        "retained buffer view creation failed");
	buffer.Reset();
	require(G->mResources.at(key).hash == 0x2468, "live view lost its resource metadata");
	view.Reset();
	fixture.context->Flush();
	require(G->mResources.count(key) == 0, "final resource release retained stale metadata");
	fixture.require_no_errors();
}

void resource_release_survives_registry_destruction()
{
	D3DFixture fixture;
	struct RegistryOwner
	{
		Globals *previous = G;
		void *storage = VirtualAlloc(nullptr, sizeof(Globals), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
		Globals *owner = nullptr;
		explicit RegistryOwner()
		{
			require(storage != nullptr, "registry allocation failed");
			owner = new (storage) Globals();
			G = owner;
		}
		RegistryOwner(const RegistryOwner &) = delete;
		RegistryOwner &operator=(const RegistryOwner &) = delete;
		RegistryOwner(RegistryOwner &&) = delete;
		RegistryOwner &operator=(RegistryOwner &&) = delete;
		void retire()
		{
			owner->~Globals();
			owner = nullptr;
			DWORD previous_protection;
			// Make every post-destruction read, including a lock or G flag,
			// an observable failure instead of relying on freed heap contents.
			require(VirtualProtect(storage, sizeof(Globals), PAGE_NOACCESS, &previous_protection) != FALSE,
			        "retired registry protection failed");
		}
		~RegistryOwner()
		{
			if (owner)
			{
				owner->~Globals();
			}
			G = previous;
			VirtualFree(storage, 0, MEM_RELEASE);
		}
	} registry;
	D3D11_BUFFER_DESC desc{};
	desc.ByteWidth = 16;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	Microsoft::WRL::ComPtr<ID3D11Buffer> buffer;
	require(SUCCEEDED(fixture.device->CreateBuffer(&desc, nullptr, &buffer)), "late buffer creation failed");
	require(SUCCEEDED(ResourceReleaseTracker::Attach(buffer.Get())), "late tracker attachment failed");
	G->mResources[buffer.Get()].hash = 0x1357;
	D3D11_SHADER_RESOURCE_VIEW_DESC view_desc{};
	view_desc.Format = DXGI_FORMAT_R32_FLOAT;
	view_desc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
	view_desc.Buffer.NumElements = 4;
	Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> view;
	require(SUCCEEDED(fixture.device->CreateShaderResourceView(buffer.Get(), &view_desc, &view)),
	        "late buffer view creation failed");
	registry.retire();
	buffer.Reset();
	view.Reset();
	fixture.context->Flush();
	fixture.require_no_errors();
}

void recreates_structured_data_as_a_constant_buffer()
{
	D3DFixture fixture;
	auto *boundary = fixture.attach_boundary();
	const float data[] = {2.0f, 4.0f, 6.0f, 8.0f};
	D3D11_BUFFER_DESC desc{};
	desc.ByteWidth = sizeof(data);
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
	desc.StructureByteStride = 8;
	D3D11_SUBRESOURCE_DATA initial{};
	initial.pSysMem = data;
	Microsoft::WRL::ComPtr<ID3D11Buffer> source;
	require(SUCCEEDED(fixture.device->CreateBuffer(&desc, &initial, &source)), "structured source creation failed");
	ResourceCopyOperation operation;
	operation.options = ResourceCopyOptions::COPY;
	require(operation.dst.ParseTarget(L"vs-cb0", false, nullptr, nullptr), "constant buffer target was rejected");
	operation.CopyResourceToResource(&fixture.state, source.Get(), nullptr, 8, 0, DXGI_FORMAT_UNKNOWN, 16);
	require(boundary->buffer_creations == 1, "copy did not submit exactly one buffer creation");
	require(boundary->last_buffer_description.StructureByteStride == 0,
	        "runtime submitted a stale structured stride to D3D");
	Microsoft::WRL::ComPtr<ID3D11Buffer> constant;
	fixture.context->VSGetConstantBuffers(0, 1, &constant);
	require(constant != nullptr, "constant buffer was not bound");
	constant->GetDesc(&desc);
	require(desc.ByteWidth == 16, "copy changed constant buffer size");
	require(desc.MiscFlags == 0, "copy retained structured buffer flags");
	require(desc.StructureByteStride == 0, "constant buffer retained source element stride");
	desc.Usage = D3D11_USAGE_STAGING;
	desc.BindFlags = 0;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	Microsoft::WRL::ComPtr<ID3D11Buffer> staging;
	require(SUCCEEDED(fixture.device->CreateBuffer(&desc, nullptr, &staging)), "staging buffer creation failed");
	fixture.context->CopyResource(staging.Get(), constant.Get());
	D3D11_MAPPED_SUBRESOURCE mapped{};
	require(SUCCEEDED(fixture.context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)), "readback failed");
	float result[4]{};
	memcpy(result, mapped.pData, sizeof(result));
	fixture.context->Unmap(staging.Get(), 0);
	require(result[0] == 2.0f && result[1] == 4.0f && result[2] == 6.0f && result[3] == 8.0f,
	        "constant buffer copy changed the data");
	fixture.require_no_errors();
}

void preserves_store_values_when_readback_allocation_fails()
{
	D3DFixture fixture;
	auto *boundary = fixture.attach_boundary(true);
	boundary->fail_staging = true;
	const float values[] = {7, 8, 9, 10};
	D3D11_BUFFER_DESC desc{};
	desc.ByteWidth = sizeof(values);
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	D3D11_SUBRESOURCE_DATA initial{};
	initial.pSysMem = values;
	Microsoft::WRL::ComPtr<ID3D11Buffer> buffer;
	require(SUCCEEDED(fixture.device->CreateBuffer(&desc, &initial, &buffer)), "readback source creation failed");
	CustomResource source;
	source.resource = buffer.Detach();
	source.device = boundary;
	source.is_null = false;
	CommandListVariable value(L"$result", 42.0f, VariableFlags::NONE);
	StoreCommand command;
	command.src.type = ResourceCopyTargetType::CUSTOM_RESOURCE;
	command.src.SetCustomResource(&source);
	command.var = &value;
	command.offset_expression = std::make_unique<CommandListExpression>();
	const std::wstring index = L"0";
	require(command.offset_expression->parse(&index, &config_namespace, nullptr), "store index was rejected");
	command.run(&fixture.state);
	require(boundary->buffer_creations == 1, "readback failure was not exercised");
	require(value.fval == 42.0f, "failed readback allocation overwrote the previous value");
	fixture.require_no_errors();
}

struct ConfigFixture
{
	ConfigFixture() = default;
	ConfigFixture(const ConfigFixture &) = delete;
	ConfigFixture &operator=(const ConfigFixture &) = delete;
	ConfigFixture(ConfigFixture &&) = delete;
	ConfigFixture &operator=(ConfigFixture &&) = delete;

	~ConfigFixture()
	{
		ResetLoadedConfiguration();
	}
};

void parse_copy(CommandList &commands, const wchar_t *destination, const wchar_t *source)
{
	std::wstring value(source);
	require(ParseCommandListResourceCopyTargetDirective(L"CommandListTest", destination, &value, &commands,
	                                                    &config_namespace),
	        "resource command was rejected");
}

CustomResourcePool &make_pool(const wchar_t *name, float default_value)
{
	auto &pool = customResourcePools[name];
	pool.name = name;
	pool.resource_template = &customResources[pool.name + L"_template"];
	pool.resource_template->pool = &pool;
	pool.resource_template->pool_index = -1;
	pool.variable_template =
	    std::make_unique<CommandListVariable>(L"$" + pool.name, default_value, VariableFlags::NONE);
	pool.Initialize(2);
	return pool;
}

void resolves_reference_chains_in_any_order()
{
	D3DFixture fixture;
	for (bool constant_buffer : {false, true})
	{
		for (bool reverse : {false, true})
		{
			ConfigFixture resources;
			CommandList commands;
			auto &source = customResources[L"resourcesource"];
			customResources[L"resourcealias"];
			customResources[L"resourceslot"];
			const auto expected = constant_buffer ? D3D11_BIND_CONSTANT_BUFFER : D3D11_BIND_SHADER_RESOURCE;
			if (constant_buffer)
				source.bind_flags = D3D11_BIND_CONSTANT_BUFFER;
			const wchar_t *slot = constant_buffer ? L"vs-cb3" : L"ps-t3";
			if (reverse)
			{
				parse_copy(commands, slot, L"ref resourceslot");
				parse_copy(commands, L"resourceslot", L"ref resourcealias");
				parse_copy(commands, L"resourcealias", L"ref resourcesource");
			}
			else
			{
				parse_copy(commands, L"resourcealias", L"ref resourcesource");
				parse_copy(commands, L"resourceslot", L"ref resourcealias");
				parse_copy(commands, slot, L"ref resourceslot");
			}
			PropagateDeferredBindFlags();
			for (const wchar_t *name : {L"resourcesource", L"resourcealias", L"resourceslot"})
				require(customResources.at(name).bind_flags == expected,
				        "reference chain lost the final usage across order/reload");
			source.override_type = CustomResourceType::BUFFER;
			source.override_byte_width = 16;
			source.override_format = DXGI_FORMAT_R32_FLOAT;
			source.Substantiate(fixture.device.Get(), static_cast<D3D11_BIND_FLAG>(0),
			                    static_cast<D3D11_RESOURCE_MISC_FLAG>(0));
			require(source.resource != nullptr, "reference chain did not produce a usable source buffer");
			if (constant_buffer)
			{
				Microsoft::WRL::ComPtr<ID3D11Buffer> buffer;
				require(SUCCEEDED(source.resource->QueryInterface(IID_PPV_ARGS(&buffer))), "CB source is not a buffer");
				auto *binding = buffer.Get();
				fixture.context->VSSetConstantBuffers(3, 1, &binding);
				Microsoft::WRL::ComPtr<ID3D11Buffer> bound;
				fixture.context->VSGetConstantBuffers(3, 1, &bound);
				require(bound == buffer, "reference metadata prevented actual CB binding");
				fixture.context->ClearState();
			}
			else
			{
				D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
				desc.Format = DXGI_FORMAT_R32_FLOAT;
				desc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
				desc.Buffer.NumElements = 4;
				Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> view;
				require(SUCCEEDED(fixture.device->CreateShaderResourceView(source.resource, &desc, &view)),
				        "reference order prevented actual SRV creation");
			}
		}
	}
	fixture.require_no_errors();
}

void terminates_incompatible_reference_cycles()
{
	ConfigFixture resources;
	CommandList commands;
	auto &a = customResources[L"resourcea"];
	auto &b = customResources[L"resourceb"];
	parse_copy(commands, L"resourcea", L"ref resourceb");
	parse_copy(commands, L"resourceb", L"ref resourcea");
	parse_copy(commands, L"ps-t0", L"ref resourcea");
	parse_copy(commands, L"vs-cb0", L"ref resourceb");
	a.misc_flags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
	PropagateDeferredBindFlags();
	require(a.bind_flags == D3D11_BIND_SHADER_RESOURCE, "cycle corrupted SRV usage");
	require(b.bind_flags == D3D11_BIND_CONSTANT_BUFFER, "cycle corrupted constant-buffer usage");
	require(b.misc_flags == 0, "rejected incompatible reference modified constant-buffer metadata");
}

void metadata_queries_do_not_extend_pool_lifetime()
{
	D3DFixture fixture;
	ConfigFixture resources;
	auto &pool = make_pool(L"poolmetadata", 3.0f);
	pool.expiration_timeout_frames = 5;
	pool.read_refreshes_expiration = true;
	pool.Initialize(2);
	G->frame_no = 10;
	pool.GetVariable(0, false, true, true)->fval = 9.0f;
	customResources[L"resourcemissing"];
	CommandList commands;
	parse_copy(commands, L"poolmetadata[0]", L"ref unless_null resourcemissing");
	G->frame_no = 14;
	ResourceCopyTarget metadata;
	require(metadata.ParseTarget(L"poolmetadata[0]", true, &config_namespace, nullptr), "metadata target rejected");
	require(metadata.BindFlags(&fixture.state) == 0, "empty pool metadata gained binding requirements");
	for (const auto &command : commands.commands)
		command->run(&fixture.state);
	G->frame_no = 17;
	pool.read_refreshes_expiration = false;
	require(pool.GetVariable(0, false, true, false)->fval == 3.0f,
	        "cancelled unless_null copy refreshed an untouched pool element");
	auto &static_pool = make_pool(L"poolstatic", 1.0f);
	static_pool.index_type = PoolIndexType::STATIC;
	static_pool.GetResource(0, false, false, true)->bind_flags = D3D11_BIND_VERTEX_BUFFER;
	ResourceCopyTarget target;
	require(target.ParseTarget(L"poolstatic[0]", true, &config_namespace, nullptr), "static pool target was rejected");
	require(target.BindFlags(&fixture.state) == D3D11_BIND_VERTEX_BUFFER,
	        "metadata query replaced a statically resolved element with its template");
	auto &persist_src = make_pool(L"poolpersistsrc", 1.0f);
	auto &persist_dst = make_pool(L"poolpersistdst", 2.0f);
	persist_src.variable_template->flags = VariableFlags::PERSIST;
	persist_dst.variable_template->flags = VariableFlags::PERSIST;
	const size_t registered_before = GetPersistentSettingsStore().RegisteredVariableCount();
	persist_dst.CopyMetadataFrom(persist_src);
	require(GetPersistentSettingsStore().RegisteredVariableCount() == registered_before,
	        "CopyMetadataFrom registered an internal pool variable_template for persistence");
	fixture.require_no_errors();
}

void skipped_copies_do_not_evaluate_nested_destination_indexes()
{
	D3DFixture fixture;
	ConfigFixture resources;
	for (bool cached : {false, true})
	{
		const wchar_t *pool_name = cached ? L"poolcachednested" : L"poolfreshnested";
		auto &pool = make_pool(pool_name, 3.0f);
		pool.expiration_timeout_frames = 5;
		pool.read_refreshes_expiration = true;
		pool.Initialize(2);
		G->frame_no = 10;
		pool.GetVariable(0, false, true, true)->fval = 9.0f;
		const wchar_t *source_name = cached ? L"resourcecachedmissing" : L"resourcefreshmissing";
		customResources[source_name].substantiated = cached;
		CommandListScope scope;
		CommandList commands;
		commands.scope = &scope;
		const std::wstring destination = std::wstring(pool_name) + L"[$" + pool_name + L"[0]]";
		const std::wstring source = std::wstring(L"ref unless_null ") + source_name;
		parse_copy(commands, destination.c_str(), source.c_str());
		G->frame_no = 14;
		for (const auto &command : commands.commands)
			command->run(&fixture.state);
		G->frame_no = 17;
		pool.read_refreshes_expiration = false;
		require(pool.GetVariable(0, false, true, false)->fval == 3.0f,
		        "skipped copy refreshed expiration through its nested destination index");
		G->frame_no = 20;
		pool.read_refreshes_expiration = true;
		CommandListVariable *retained = pool.GetVariable(0, false, true, true);
		retained->fval = 11.0f;
		G->frame_no = 24;
		CommandListExpression normal_read;
		const std::wstring variable = std::wstring(L"$") + pool_name + L"[0]";
		require(normal_read.parse(&variable, &config_namespace, &scope), "normal pool read was rejected");
		require(normal_read.evaluate(&fixture.state) == 11.0f, "normal pool read changed the variable value");
		G->frame_no = 27;
		pool.read_refreshes_expiration = false;
		require(pool.GetVariable(0, false, true, false)->fval == 11.0f,
		        "metadata evaluation disabled expiration refresh for a subsequent normal read");
		G->frame_no = 31;
		auto preview = pool.CreateMetadataPreview();
		require(preview->GetVariable(0, false, false, false)->fval == 3.0f && retained->fval == 11.0f,
		        "metadata read did not expose the expired default without resetting stored data");
	}
	fixture.require_no_errors();
}

void missing_resource_metadata_has_no_bind_flags()
{
	CommandListState state;
	ResourceCopyTarget target;
	target.type = ResourceCopyTargetType::CUSTOM_RESOURCE;
	D3D11_RESOURCE_MISC_FLAG misc = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
	require(target.BindFlags(&state, &misc) == 0 && misc == 0,
	        "missing resource metadata did not return empty binding requirements");
}

void accepts_pool_identifier_grammar()
{
	ConfigFixture resources;
	make_pool(L"poolhyphen-name", 2.5f);
	make_pool(L"pool\\test.ini\\\u03b4-name", 4.0f);
	make_pool(L"pool\u03b4", 6.0f);
	command_list_globals.emplace(L"$pool_test", CommandListVariable(L"$pool_test", 8.0f, VariableFlags::NONE));
	CommandListState state;
	CommandListScope scope;
	const struct
	{
		const wchar_t *text;
		float expected;
	} cases[] = {{L"$poolhyphen-name[0]", 2.5f},
	             {L"$pool\\test.ini\\\u03b4-name[0]", 4.0f},
	             {L"$pool\u03b4[0]", 6.0f},
	             {L"$pool_test - 1", 7.0f}};
	for (const auto &item : cases)
	{
		CommandListExpression expression;
		const std::wstring input(item.text);
		require(expression.parse(&input, &config_namespace, &scope), "pool identifier was rejected");
		require(expression.evaluate(&state) == item.expected, "pool identifier resolved the wrong value");
	}
}

void read_store(StoreCommand &command, CommandListState &state, const wchar_t *index)
{
	command.offset_expression = std::make_unique<CommandListExpression>();
	const std::wstring text(index);
	require(command.offset_expression->parse(&text, &config_namespace, nullptr), "store index was rejected");
	command.run(&state);
}

void stores_typed_and_structured_values()
{
	D3DFixture fixture;
	for (bool structured : {false, true})
	{
		CustomResource source;
		const float values[] = {1.25f, 2.5f, 3.75f, 5.0f, 6.25f, 7.5f, 8.75f, 10.0f};
		D3D11_BUFFER_DESC desc{};
		desc.ByteWidth = sizeof(values);
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		desc.MiscFlags = structured ? D3D11_RESOURCE_MISC_BUFFER_STRUCTURED : 0;
		desc.StructureByteStride = structured ? 16 : 0;
		D3D11_SUBRESOURCE_DATA data{};
		data.pSysMem = values;
		Microsoft::WRL::ComPtr<ID3D11Buffer> buffer;
		require(SUCCEEDED(fixture.device->CreateBuffer(&desc, &data, &buffer)), "store source creation failed");
		source.resource = buffer.Detach();
		source.device = fixture.device.Get();
		source.is_null = false;
		CommandListVariable value(L"$result", -99.0f, VariableFlags::NONE);
		StoreCommand command;
		command.src.type = ResourceCopyTargetType::CUSTOM_RESOURCE;
		command.src.SetCustomResource(&source);
		command.var = &value;
		read_store(command, fixture.state, L"0");
		require(value.fval == 1.25f, "store did not read the first float");
		read_store(command, fixture.state, L"3");
		require(value.fval == 5.0f, "store did not read the final float in a structure");
		read_store(command, fixture.state, L"4");
		require(value.fval == 6.25f, "store did not cross to the next structure");
		read_store(command, fixture.state, L"7");
		require(value.fval == 10.0f, "store did not read the exact-fit final float");
		for (const wchar_t *invalid : {L"-1", L"8", L"4294967296", L"1e30", L"nan", L"inf"})
		{
			value.fval = -99.0f;
			read_store(command, fixture.state, invalid);
			require(value.fval == -99.0f, "invalid store index overwrote the previous value");
		}
	}
	fixture.require_no_errors();
}

class ViewLifetime final : public IUnknown
{
	LONG references = 1;
	std::shared_ptr<std::atomic_bool> destroyed;

  public:
	explicit ViewLifetime(std::shared_ptr<std::atomic_bool> destroyed) : destroyed(std::move(destroyed)) {}
	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **result) override
	{
		if (!result)
			return E_POINTER;
		*result = nullptr;
		if (iid != __uuidof(IUnknown))
			return E_NOINTERFACE;
		*result = static_cast<IUnknown *>(this);
		AddRef();
		return S_OK;
	}
	ULONG STDMETHODCALLTYPE AddRef() override
	{
		return static_cast<ULONG>(InterlockedIncrement(&references));
	}
	ULONG STDMETHODCALLTYPE Release() override
	{
		const ULONG remaining = static_cast<ULONG>(InterlockedDecrement(&references));
		if (!remaining)
		{
			destroyed->store(true, std::memory_order_release);
			delete this;
		}
		return remaining;
	}
};

void releases_store_views_on_success_and_failure()
{
	D3DFixture fixture;
	for (bool buffer_source : {true, false})
	{
		CustomResource source;
		Microsoft::WRL::ComPtr<ID3D11Resource> resource;
		Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> view;
		if (buffer_source)
		{
			const float values[] = {7.0f, 8.0f, 9.0f, 10.0f};
			D3D11_BUFFER_DESC desc{};
			desc.ByteWidth = sizeof(values);
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			D3D11_SUBRESOURCE_DATA initial{};
			initial.pSysMem = values;
			Microsoft::WRL::ComPtr<ID3D11Buffer> buffer;
			require(SUCCEEDED(fixture.device->CreateBuffer(&desc, &initial, &buffer)), "viewed buffer creation failed");
			require(SUCCEEDED(buffer.As(&resource)), "buffer resource interface unavailable");
			D3D11_SHADER_RESOURCE_VIEW_DESC view_desc{};
			view_desc.Format = DXGI_FORMAT_R32_FLOAT;
			view_desc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			view_desc.Buffer.NumElements = 4;
			require(SUCCEEDED(fixture.device->CreateShaderResourceView(resource.Get(), &view_desc, &view)),
			        "buffer view creation failed");
		}
		else
		{
			D3D11_TEXTURE2D_DESC desc{};
			desc.Width = desc.Height = desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
			desc.Format = DXGI_FORMAT_R32_FLOAT;
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
			require(SUCCEEDED(fixture.device->CreateTexture2D(&desc, nullptr, &texture)),
			        "texture source creation failed");
			require(SUCCEEDED(texture.As(&resource)), "texture resource interface unavailable");
			require(SUCCEEDED(fixture.device->CreateShaderResourceView(resource.Get(), nullptr, &view)),
			        "texture view creation failed");
		}
		auto destroyed = std::make_shared<std::atomic_bool>(false);
		auto *lifetime = new ViewLifetime(destroyed);
		const GUID key = {0x83e75508, 0xe509, 0x4ca9, {0x81, 0xbe, 0xec, 0x6d, 0x11, 0xa4, 0x4f, 0x18}};
		require(SUCCEEDED(view->SetPrivateDataInterface(key, lifetime)), "could not track view lifetime");
		lifetime->Release();
		source.resource = resource.Detach();
		source.device = fixture.device.Get();
		source.view = view.Detach();
		source.is_null = false;
		auto *bound = static_cast<ID3D11ShaderResourceView *>(source.view);
		fixture.context->PSSetShaderResources(0, 1, &bound);
		CommandListVariable value(L"$result", 42.0f, VariableFlags::NONE);
		StoreCommand command;
		command.src.type = ResourceCopyTargetType::CUSTOM_RESOURCE;
		command.src.SetCustomResource(&source);
		command.var = &value;
		for (int iteration = 0; iteration < 4; ++iteration)
		{
			if (iteration == 2)
			{
				command.src.type = ResourceCopyTargetType::SHADER_RESOURCE;
				command.src.shader_type = L'p';
			}
			value.fval = 42.0f;
			read_store(command, fixture.state, L"0");
			require(value.fval == (buffer_source ? 7.0f : 42.0f),
			        "store returned the wrong value or changed a failed result");
		}
		source.view->Release();
		source.view = nullptr;
		fixture.context->ClearState();
		fixture.context->Flush();
		require(destroyed->load(std::memory_order_acquire), "store retained an owned source view reference");
	}
	fixture.require_no_errors();
}

std::vector<float> read_buffer(D3DFixture &fixture, ID3D11Resource *resource)
{
	Microsoft::WRL::ComPtr<ID3D11Buffer> buffer;
	require(SUCCEEDED(resource->QueryInterface(IID_PPV_ARGS(&buffer))), "result is not a buffer");
	D3D11_BUFFER_DESC desc{};
	buffer->GetDesc(&desc);
	const UINT byte_width = desc.ByteWidth;
	desc.Usage = D3D11_USAGE_STAGING;
	desc.BindFlags = desc.MiscFlags = desc.StructureByteStride = 0;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	Microsoft::WRL::ComPtr<ID3D11Buffer> staging;
	require(SUCCEEDED(fixture.device->CreateBuffer(&desc, nullptr, &staging)), "readback buffer creation failed");
	fixture.context->CopyResource(staging.Get(), resource);
	D3D11_MAPPED_SUBRESOURCE mapped{};
	require(SUCCEEDED(fixture.context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)), "result readback failed");
	std::vector<float> result(byte_width / sizeof(float));
	memcpy(result.data(), mapped.pData, byte_width);
	fixture.context->Unmap(staging.Get(), 0);
	return result;
}

void copies_region_byte_counts_and_preserves_invalid_destinations()
{
	D3DFixture fixture;
	ConfigFixture resources;
	const float values[] = {1.25f, 2.5f, 3.75f, 5.0f, 6.25f, 7.5f, 8.75f, 10.0f};
	D3D11_BUFFER_DESC desc{};
	desc.ByteWidth = sizeof(values);
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	D3D11_SUBRESOURCE_DATA initial{};
	initial.pSysMem = values;
	Microsoft::WRL::ComPtr<ID3D11Buffer> buffer;
	require(SUCCEEDED(fixture.device->CreateBuffer(&desc, &initial, &buffer)), "region source creation failed");
	auto &source = customResources[L"resourcesource"];
	source.resource = buffer.Detach();
	source.device = fixture.device.Get();
	source.is_null = false;
	source.stride = 4;
	source.format = DXGI_FORMAT_R32_FLOAT;
	auto &destination = customResources[L"resourcedestination"];
	destination.bind_flags = D3D11_BIND_SHADER_RESOURCE;
	CommandList commands;
	parse_copy(commands, L"resourcedestination", L"copy resourcesource->region(8, 12)");
	for (const auto &command : commands.commands)
		command->run(&fixture.state);
	require(destination.resource != nullptr, "region copy did not create a destination");
	require(read_buffer(fixture, destination.resource) == std::vector<float>({3.75f, 5.0f, 6.25f}),
	        "region size was not a byte count");
	CommandList cb_copy;
	parse_copy(cb_copy, L"vs-cb2", L"copy resourcesource->region(8, 12)");
	for (const auto &command : cb_copy.commands)
		command->run(&fixture.state);
	Microsoft::WRL::ComPtr<ID3D11Buffer> copied_cb;
	fixture.context->VSGetConstantBuffers(2, 1, &copied_cb);
	require(copied_cb != nullptr, "copied region incorrectly used a ranged CB binding");
	const auto cb_values = read_buffer(fixture, copied_cb.Get());
	require(cb_values.size() == 4 && cb_values[0] == 3.75f && cb_values[1] == 5.0f && cb_values[2] == 6.25f,
	        "copied CB region did not preserve its requested bytes");
	auto *previous = destination.resource;
	for (const wchar_t *invalid : {L"resourcesource->region(-1, 4)", L"resourcesource->region(32, 1)",
	                               L"resourcesource->region(31, 2)", L"resourcesource->region(4294967295, 8)",
	                               L"resourcesource->region(1e30, 4)", L"resourcesource->region(0, 0)"})
	{
		CommandList invalid_command;
		parse_copy(invalid_command, L"resourcedestination", (L"copy " + std::wstring(invalid)).c_str());
		for (const auto &command : invalid_command.commands)
			command->run(&fixture.state);
		require(destination.resource == previous, "invalid region replaced the destination resource");
		require(read_buffer(fixture, destination.resource) == std::vector<float>({3.75f, 5.0f, 6.25f}),
		        "invalid region changed destination data");
	}
	fixture.require_no_errors();
}

void vertex_regions_use_byte_counts_instead_of_binding_stride()
{
	D3DFixture fixture;
	ConfigFixture resources;
	const float values[] = {3, 5, 7, 11, 13, 17};
	D3D11_BUFFER_DESC desc{};
	desc.ByteWidth = sizeof(values);
	desc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
	D3D11_SUBRESOURCE_DATA initial{};
	initial.pSysMem = values;
	Microsoft::WRL::ComPtr<ID3D11Buffer> buffer;
	require(SUCCEEDED(fixture.device->CreateBuffer(&desc, &initial, &buffer)), "vertex source creation failed");
	ID3D11Buffer *binding = buffer.Get();
	const UINT stride = 12, offset = 0;
	fixture.context->IASetVertexBuffers(0, 1, &binding, &stride, &offset);
	CommandList commands;
	parse_copy(commands, L"vb1", L"copy vb0->region(0,4)");
	for (const auto &command : commands.commands)
		command->run(&fixture.state);
	Microsoft::WRL::ComPtr<ID3D11Buffer> copied;
	UINT copied_stride = 0, copied_offset = 0;
	fixture.context->IAGetVertexBuffers(1, 1, &copied, &copied_stride, &copied_offset);
	require(copied != nullptr, "vertex region did not bind a destination");
	require(read_buffer(fixture, copied.Get()) == std::vector<float>({3}),
	        "vertex binding stride truncated the requested four-byte copy");
	fixture.require_no_errors();
}

void region_views_follow_changing_ranges()
{
	D3DFixture fixture;
	ConfigFixture resources;
	const float values[] = {1, 2, 3, 4, 5, 6, 7, 8};
	D3D11_BUFFER_DESC desc{};
	desc.ByteWidth = sizeof(values);
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	D3D11_SUBRESOURCE_DATA initial{};
	initial.pSysMem = values;
	Microsoft::WRL::ComPtr<ID3D11Buffer> buffer;
	require(SUCCEEDED(fixture.device->CreateBuffer(&desc, &initial, &buffer)), "view source creation failed");
	D3D11_SHADER_RESOURCE_VIEW_DESC view_desc{};
	view_desc.Format = DXGI_FORMAT_R32_FLOAT;
	view_desc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
	view_desc.Buffer.NumElements = 8;
	Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> source_view;
	require(SUCCEEDED(fixture.device->CreateShaderResourceView(buffer.Get(), &view_desc, &source_view)),
	        "full source view creation failed");
	auto *binding = source_view.Get();
	fixture.context->PSSetShaderResources(0, 1, &binding);
	auto inserted =
	    command_list_globals.emplace(L"$offset", CommandListVariable(L"$offset", 8.0f, VariableFlags::NONE));
	CommandList commands;
	parse_copy(commands, L"ps-t1", L"ref ps-t0->region($offset, 8)");
	for (float offset : {8.0f, 16.0f})
	{
		inserted.first->second.fval = offset;
		for (const auto &command : commands.commands)
			command->run(&fixture.state);
		Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> result;
		fixture.context->PSGetShaderResources(1, 1, &result);
		require(result != nullptr, "region reference did not bind a view");
		result->GetDesc(&view_desc);
		require(view_desc.Buffer.FirstElement == (offset == 8.0f ? 2U : 4U),
		        "region reference reused a stale/full view");
		require(view_desc.Buffer.NumElements == 2, "region reference exposed bytes outside its requested range");
	}
	fixture.require_no_errors();
}

void copies_cb_regions_beyond_the_bound_window()
{
	D3DFixture fixture;
	ConfigFixture resources;
	float values[256]{};
	values[128] = 11;
	values[129] = 12;
	values[255] = 77;
	D3D11_BUFFER_DESC desc{};
	desc.ByteWidth = sizeof(values);
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
	D3D11_SUBRESOURCE_DATA initial{};
	initial.pSysMem = values;
	Microsoft::WRL::ComPtr<ID3D11Buffer> buffer;
	require(SUCCEEDED(fixture.device->CreateBuffer(&desc, &initial, &buffer)), "CB backing buffer creation failed");
	auto *binding = buffer.Get();
	const UINT first = 16, count = 16;
	fixture.context->VSSetConstantBuffers1(0, 1, &binding, &first, &count);
	auto &destination = customResources[L"resourcedestination"];
	destination.bind_flags = D3D11_BIND_VERTEX_BUFFER;
	CommandList commands;
	parse_copy(commands, L"resourcedestination", L"copy vs-cb0->region(512, 512)");
	for (const auto &command : commands.commands)
		command->run(&fixture.state);
	require(destination.resource != nullptr, "CB region copy did not create a destination");
	const auto result = read_buffer(fixture, destination.resource);
	require(result.size() == 128, "explicit CB region was clamped to the visible window");
	require(result[0] == 11.0f && result[1] == 12.0f && result[127] == 77.0f,
	        "CB region copied the wrong backing bytes");
	CommandList reference;
	parse_copy(reference, L"cs-cb1", L"ref vs-cb0->region(256, 256)");
	for (const auto &command : reference.commands)
		command->run(&fixture.state);
	UINT actual_first = 0, actual_count = 0;
	Microsoft::WRL::ComPtr<ID3D11Buffer> referenced;
	fixture.context->CSGetConstantBuffers1(1, 1, &referenced, &actual_first, &actual_count);
	require(referenced == buffer && actual_first == 16 && actual_count == 16,
	        "valid CB reference did not bind the requested aligned window");
	CommandList unaligned;
	parse_copy(unaligned, L"cs-cb1", L"ref vs-cb0->region(16, 16)");
	for (const auto &command : unaligned.commands)
		command->run(&fixture.state);
	referenced.Reset();
	fixture.context->CSGetConstantBuffers1(1, 1, &referenced, &actual_first, &actual_count);
	require(referenced == buffer && actual_first == 16 && actual_count == 16,
	        "unsupported CB reference alignment changed the previous binding");
	fixture.require_no_errors();
}

void preserves_pending_save()
{
	auto &store = GetPersistentSettingsStore();
	const std::filesystem::path root = std::filesystem::current_path() / L".quality" / L"settings-test";
	std::filesystem::remove_all(root);
	std::filesystem::create_directories(root);
	struct ScopeCleanup
	{
		PersistentSettingsStore &store;
		const std::filesystem::path &root;
		~ScopeCleanup()
		{
			store.ClearVariables();
			std::error_code ignored;
			std::filesystem::remove_all(root, ignored);
		}
	} cleanup{store, root};
	const auto blocker = root / L"not-a-directory";
	std::ofstream(blocker) << "block";
	CommandListVariable variable(L"$test", 7.5f, VariableFlags::PERSIST);
	store.RegisterVariable(&variable);
	store.SetUserConfigPath((blocker / L"settings.ini").wstring());
	store.MarkValueChanged();
	store.MarkRewriteRequired();
	G->gTime = 12.0f;
	G->gDefaultLocale = "C";
	setlocale(LC_CTYPE, "C");
	SavePersistentSettings();
	const auto dirty_after_failure = store.DirtyFlags();
	const std::string locale_after_failure = setlocale(LC_CTYPE, nullptr);
	store.SetUserConfigPath((root / L"settings.ini").wstring());
	SavePersistentSettings();
	std::ifstream saved(root / L"settings.ini");
	const std::string contents((std::istreambuf_iterator<char>(saved)), std::istreambuf_iterator<char>());
	saved.close();
	const auto expected_both =
	    PersistentSettingsDirtyFlags::ValueChanged | PersistentSettingsDirtyFlags::RewriteRequired;
	require(dirty_after_failure == expected_both, "failed save discarded pending settings");
	require(locale_after_failure == "C", "failed save changed the caller's locale");
	require(contents.find("$test = 7.5\n") != std::string::npos, "retry did not save the pending value");
	require(!store.NeedsSave(), "successful save left settings dirty");
	require(store.LastSaveTimeSeconds() == 12.0f, "save scheduling changed");
}

std::string file_contents(const std::filesystem::path &path)
{
	std::ifstream input(path, std::ios::binary);
	return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}

void failed_replacement_preserves_complete_file()
{
	auto &store = GetPersistentSettingsStore();
	const auto root = std::filesystem::current_path() / L".quality" / L"atomic-settings-test";
	std::filesystem::remove_all(root);
	std::filesystem::create_directories(root);
	struct ScopeCleanup
	{
		PersistentSettingsStore &store;
		const std::filesystem::path &root;
		~ScopeCleanup()
		{
			store.ClearVariables();
			std::error_code ignored;
			std::filesystem::remove_all(root, ignored);
		}
	} cleanup{store, root};
	const auto path = root / L"settings.ini";
	std::ofstream(path, std::ios::binary) << "previous complete settings\n";
	struct FileLock
	{
		HANDLE handle = INVALID_HANDLE_VALUE;
		~FileLock()
		{
			if (handle != INVALID_HANDLE_VALUE)
				CloseHandle(handle);
		}
	} lock;
	lock.handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
	                          FILE_ATTRIBUTE_NORMAL, nullptr);
	require(lock.handle != INVALID_HANDLE_VALUE, "could not prevent destination replacement");
	CommandListVariable variable(L"$atomic", 1.25f, VariableFlags::PERSIST);
	store.RegisterVariable(&variable);
	store.SetUserConfigPath(path.wstring());
	store.MarkValueChanged();
	store.MarkRewriteRequired();
	setlocale(LC_CTYPE, "C");
	const bool failed_wipe = WipeUserConfig();
	const bool failed_save = SavePersistentSettings();
	const auto old_contents = file_contents(path);
	const auto dirty_after_failure = store.DirtyFlags();
	const std::string locale_after_failure = setlocale(LC_CTYPE, nullptr);
	CloseHandle(lock.handle);
	lock.handle = INVALID_HANDLE_VALUE;
	const bool retry = SavePersistentSettings();
	const auto saved = file_contents(path);
	const auto expected_both =
	    PersistentSettingsDirtyFlags::ValueChanged | PersistentSettingsDirtyFlags::RewriteRequired;
	require(!failed_save, "replacement unexpectedly succeeded while deletion was denied");
	require(!failed_wipe, "wipe unexpectedly succeeded while deletion was denied");
	require(old_contents == "previous complete settings\n", "failed replacement damaged the last complete file");
	require(dirty_after_failure == expected_both, "failed replacement discarded pending settings");
	require(locale_after_failure == "C", "failed replacement changed the caller locale");
	require(retry && saved.find("$atomic = 1.25") != std::string::npos, "replacement retry did not save the value");
}

struct SettingsConfigFixture
{
	std::filesystem::path directory;
	std::filesystem::path config;
	std::filesystem::path user;
	std::vector<std::filesystem::path> includes;
	std::optional<ScopedConfigDirectory> config_directory;
	FILE *old_log = LogFile;

	SettingsConfigFixture()
	{
		static std::atomic<unsigned long long> sequence{0};
		const auto unique = std::to_wstring(GetCurrentProcessId()) + L"-" +
		                    std::to_wstring(sequence.fetch_add(1, std::memory_order_relaxed));
		directory = std::filesystem::temp_directory_path() / (L"edhm-rt-" + unique);
		std::error_code error;
		std::filesystem::remove_all(directory, error);
		error.clear();
		require(std::filesystem::create_directories(directory, error) && !error,
		        "could not create isolated configuration directory");
		config = directory / L"d3dx.ini";
		user = directory / L"runtime-user.ini";
		config_directory.emplace(directory.c_str());
		write_config(true);
	}

	SettingsConfigFixture(const SettingsConfigFixture &) = delete;
	SettingsConfigFixture &operator=(const SettingsConfigFixture &) = delete;
	SettingsConfigFixture(SettingsConfigFixture &&) = delete;
	SettingsConfigFixture &operator=(SettingsConfigFixture &&) = delete;

	void write_config(bool clear_unknown)
	{
		std::ofstream(config) << "[Logging]\nenabled=0\ncalls=0\ndebug=0\nshow_warnings=0\n"
		                         "[System]\nclear_unknown_settings="
		                      << (clear_unknown ? "1" : "0")
		                      << "\n[Include]\nuser_config=runtime-user.ini\n[Constants]\n"
		                         "global persist $known = 1\nglobal $temporary = 5\n";
	}

	void load() const
	{
		LoadConfigFromDirectory(directory.c_str());
	}

	~SettingsConfigFixture()
	{
		config_directory.reset();
		if (!old_log && LogFile)
		{
			fclose(LogFile);
			LogFile = nullptr;
		}
		std::error_code error;
		std::filesystem::remove_all(directory, error);
	}
};

void deferred_initialization_preserves_unloaded_settings()
{
	D3DFixture fixture;
	ConfigFixture resources;
	SettingsConfigFixture files;
	const auto included = files.config.parent_path() / L"runtime-deferred.ini";
	files.includes.push_back(included);
	std::ofstream(included) << "namespace = deferred\n[Constants]\nglobal persist $included = 2\n";
	std::ofstream(files.user) << "[Constants]\n$boot = 7\n$\\deferred\\included = 13\n";
	std::ofstream(files.config) << "[Logging]\nenabled=0\nshow_warnings=0\n"
	                               "[System]\nskip_early_includes_load=1\n"
	                               "[Include]\nuser_config=runtime-user.ini\ninclude=runtime-deferred.ini\n"
	                               "[Constants]\nglobal persist $boot = 0\npost $boot = 1\n";
	auto &store = GetPersistentSettingsStore();
	store.SetUserConfigPath(L"");
	G->gConfigInitialized = false;
	LoadConfigFile();
	for (const auto &command : G->constants_command_list.commands)
		command->run(&fixture.state);
	store.AcknowledgeInitialConstantsLoad();
	for (const auto &command : G->post_constants_command_list.commands)
		command->run(&fixture.state);
	require(store.NeedsSave(), "post-Constants did not leave a pending startup change");
	require(SavePersistentSettings(), "unresolved settings destination blocked deferred initialization");
	G->gConfigInitialized = true;
	LoadConfigFile();
	for (const auto &command : G->constants_command_list.commands)
		command->run(&fixture.state);
	require(command_list_globals.at(L"$boot").fval == 1.0f, "deferred initialization lost the pending startup value");
	require(command_list_globals.at(L"$\\deferred\\included").fval == 13.0f,
	        "startup save overwrote a persistent value whose include had not loaded yet");
}

void saves_acknowledge_only_the_captured_settings()
{
	D3DFixture fixture;
	ConfigFixture resources;
	SettingsConfigFixture files;
	auto &store = GetPersistentSettingsStore();
	CommandListVariable variable(L"$test", 7.0f, VariableFlags::PERSIST);
	store.RegisterVariable(&variable);
	store.SetUserConfigPath(files.user.wstring());
	store.MarkValueChanged();
	VariableAssignment assignment;
	assignment.var = &variable;
	const std::wstring value = L"11";
	require(assignment.expression.parse(&value, nullptr, nullptr), "save boundary assignment rejected");
	struct ReplaceContext
	{
		VariableAssignment *assignment;
		CommandListState *state;
	} replace_context{&assignment, &fixture.state};
	PersistentSettingsFileOps ops{};
	ops.context = &replace_context;
	ops.replace_file = [](const wchar_t *temporary, const wchar_t *destination, void *ctx) -> bool
	{
		auto *rc = static_cast<ReplaceContext *>(ctx);
		rc->assignment->run(rc->state);
		return MoveFileExW(temporary, destination, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
	};
	{
		const PersistentSettingsStore::ScopedFileOps scoped_ops(store, ops);
		require(SavePersistentSettings(), "first save failed");
	}
	require(file_contents(files.user).find("$test = 7\r\n") != std::string::npos, "save did not write its snapshot");
	require(variable.fval == 11.0f && store.NeedsSave(), "completed save erased a newer pending change");
	require(SavePersistentSettings(), "save of the newer change failed");
	require(file_contents(files.user).find("$test = 11\r\n") != std::string::npos && !store.NeedsSave(),
	        "next save did not commit the newer pending value");
}

void reload_defers_until_deferred_command_batches_finish()
{
	D3DFixture fixture;
	ConfigFixture resources;
	SettingsConfigFixture files;
	std::ofstream(files.user) << "[Constants]\n$known = 7\n";
	LoadConfigFile();
	for (const auto &command : G->constants_command_list.commands)
		command->run(&fixture.state);
	HackerDevice device(fixture.device.Get(), fixture.context.Get());
	device.SetHackerContext(fixture.hacker_context.get());
	fixture.hacker_context->SetHackerDevice(&device, false);
	Microsoft::WRL::ComPtr<ID3D11DeviceContext1> deferred;
	require(SUCCEEDED(fixture.device->CreateDeferredContext1(0, &deferred)), "deferred context creation failed");
	HackerContext deferred_context(fixture.device.Get(), deferred.Get());
	CommandListState state;
	state.mHackerContext = &deferred_context;
	for (bool wipe : {false, true})
	{
		std::exception_ptr reload_error;
		{
			// This is the same batch object the production Dispatch entry point
			// creates before borrowing the ShaderOverride and its command lists.
			DispatchContext batch(1, 1, 1);
			VariableAssignment assignment;
			assignment.var = &command_list_globals.at(L"$known");
			const std::wstring value = wipe ? L"13" : L"11";
			require(assignment.expression.parse(&value, nullptr, nullptr), "deferred assignment rejected");
			assignment.run(&state);
			command_list_globals.at(L"$temporary").SetValue(9.0f);
			GetPersistentSettingsStore().SetWipeRequested(wipe);
			std::thread reload(
			    [&]()
			    {
				    try
				    {
					    ReloadConfig(&device);
				    }
				    catch (...)
				    {
					    reload_error = std::current_exception();
				    }
			    });
			reload.join();
			if (reload_error)
				std::rethrow_exception(reload_error);
			require(G->gReloadConfigPending && command_list_globals.at(L"$temporary").fval == 9.0f,
			        "reload replaced configuration owned by an active deferred batch");
			require(command_list_globals.at(L"$known").fval == (wipe ? 13.0f : 11.0f),
			        "deferred assignment changed during a deferred reload");
			require(file_contents(files.user).find(wipe ? "$known = 11" : "$known = 7") != std::string::npos,
			        "deferred reload changed the saved file before the batch finished");
		}
		ReloadConfig(&device);
		require(!G->gReloadConfigPending && command_list_globals.at(L"$temporary").fval == 5.0f,
		        "reload did not apply after the deferred batch finished");
		require(command_list_globals.at(L"$known").fval == (wipe ? 1.0f : 11.0f),
		        "reload lost its pending value or failed to apply the explicit wipe");
		if (wipe)
			require(!std::filesystem::exists(files.user), "preflight recreated settings after an explicit wipe");
	}
}

void reload_waits_for_an_inflight_autosave()
{
	D3DFixture fixture;
	ConfigFixture resources;
	SettingsConfigFixture files;
	std::ofstream(files.user) << "[Constants]\n$known = 3\n";
	LoadConfigFile();
	for (const auto &command : G->constants_command_list.commands)
		command->run(&fixture.state);
	command_list_globals.at(L"$known").SetValue(7.0f);
	HackerDevice device(fixture.device.Get(), fixture.context.Get());
	device.SetHackerContext(fixture.hacker_context.get());
	fixture.hacker_context->SetHackerDevice(&device, false);
	struct SyncState
	{
		HANDLE save_ready = nullptr;
		HANDLE finish_save = nullptr;
		std::atomic<DWORD> saving_thread{0};
		std::atomic<const void *> save_lock{nullptr};
		std::atomic<bool> reload_contended_on_save_lock{false};

		SyncState() = default;
		SyncState(const SyncState &) = delete;
		SyncState &operator=(const SyncState &) = delete;
		SyncState(SyncState &&) = delete;
		SyncState &operator=(SyncState &&) = delete;
		~SyncState()
		{
			if (save_ready)
				CloseHandle(save_ready);
			if (finish_save)
				CloseHandle(finish_save);
		}
	} sync;
	sync.save_ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	sync.finish_save = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	require(sync.save_ready && sync.finish_save, "save boundary events unavailable");
	PersistentSettingsFileOps ops{};
	ops.context = &sync;
	ops.before_lock = [](const void *lock, bool contended, void *ctx) noexcept
	{
		auto *s = static_cast<SyncState *>(ctx);
		const DWORD saving = s->saving_thread.load(std::memory_order_acquire);
		if (saving != 0 && GetCurrentThreadId() == saving)
		{
			if (!contended)
				s->save_lock.store(lock, std::memory_order_release);
			return;
		}
		if (saving != 0 && lock != nullptr && lock == s->save_lock.load(std::memory_order_acquire))
		{
			if (contended)
				s->reload_contended_on_save_lock.store(true, std::memory_order_release);
			SetEvent(s->finish_save);
		}
	};
	ops.replace_file = [](const wchar_t *temporary, const wchar_t *destination, void *ctx) -> bool
	{
		auto *s = static_cast<SyncState *>(ctx);
		if (GetCurrentThreadId() == s->saving_thread.load(std::memory_order_acquire))
		{
			SetEvent(s->save_ready);
			WaitForSingleObject(s->finish_save, INFINITE);
		}
		return MoveFileExW(temporary, destination, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
	};
	auto &store = GetPersistentSettingsStore();
	const PersistentSettingsStore::ScopedFileOps scoped_ops(store, ops);
	bool saved = false;
	std::exception_ptr save_error;
	std::thread worker(
	    [&]()
	    {
		    sync.saving_thread.store(GetCurrentThreadId(), std::memory_order_release);
		    try
		    {
			    saved = SavePersistentSettings();
		    }
		    catch (...)
		    {
			    save_error = std::current_exception();
			    SetEvent(sync.save_ready);
		    }
		    SetEvent(sync.save_ready);
	    });
	WaitForSingleObject(sync.save_ready, INFINITE);
	try
	{
		ReloadConfig(&device);
	}
	catch (...)
	{
		SetEvent(sync.finish_save);
		worker.join();
		throw;
	}
	// A bypassed preflight reaches here while the old file is still in place;
	// a correct preflight releases the file-replacement seam when it waits on
	// the store's save lock. No sleeps or clock thresholds.
	SetEvent(sync.finish_save);
	worker.join();
	if (save_error)
		std::rethrow_exception(save_error);
	require(saved && sync.reload_contended_on_save_lock.load(std::memory_order_acquire),
	        "reload did not contend on the active autosave SRWLOCK");
	require(command_list_globals.at(L"$known").fval == 7.0f, "reload read the file before the autosave committed");
	require(file_contents(files.user).find("$known = 7") != std::string::npos,
	        "autosave did not preserve its snapshot");
}

HackerDevice *analysis_reload_device = nullptr;
VariableAssignment *analysis_assignment = nullptr;
CommandListState *analysis_assignment_state = nullptr;
std::exception_ptr analysis_reload_error;
bool analysis_probe_enabled = false;
bool analysis_probe_seen = false;
decltype(&EnterCriticalSection) real_analysis_enter = nullptr;

void WINAPI reject_contended_analysis_lock(LPCRITICAL_SECTION section)
{
	if (section == &G->mCriticalSection)
	{
		// Reject the OS wait instead of hanging on the writer/global-lock
		// inversion this fixture protects. Other OS locks behave normally.
		if (!TryEnterCriticalSection(section))
			throw std::runtime_error("reload would wait behind an active frame-analysis dump");
		return;
	}
	real_analysis_enter(section);
}

HWND WINAPI poll_analysis_input()
{
	if (analysis_probe_enabled && !analysis_probe_seen)
	{
		analysis_probe_seen = true;
		try
		{
			analysis_assignment->run(analysis_assignment_state);
			std::thread reload(
			    []()
			    {
				    try
				    {
					    ReloadConfig(analysis_reload_device);
				    }
				    catch (...)
				    {
					    analysis_reload_error = std::current_exception();
				    }
			    });
			reload.join();
		}
		catch (...)
		{
			analysis_reload_error = std::current_exception();
		}
	}
	// Keep the host's actual keyboard/controllers outside this fixture.
	return nullptr;
}

void frame_analysis_input_keeps_configuration_ownership()
{
	for (int route = 0; route < 4; ++route)
	{
		D3DFixture fixture;
		ConfigFixture resources;
		SettingsConfigFixture files;
		std::ofstream(files.user) << "[Constants]\n$known = 7\n";
		LoadConfigFile();
		for (const auto &command : G->constants_command_list.commands)
			command->run(&fixture.state);
		const auto output = files.config.parent_path() / L"runtime-analysis-locks";
		std::filesystem::create_directories(output);
		struct RestoreAnalysis
		{
			std::filesystem::path directory;
			std::wstring previous_path = G->ANALYSIS_PATH;
			FrameAnalysisOptions previous_current = G->cur_analyse_options;
			FrameAnalysisOptions previous_default = G->def_analyse_options;
			bool previous_foreground = G->check_foreground_window;
			bool previous_analyzing = G->analyse_frame;
			UINT previous_hunting = G->hunting;
			ShaderMap previous_shaders = G->mShaders;
			std::set<UINT64> previous_visited = G->mVisitedComputeShaders;
			explicit RestoreAnalysis(const std::filesystem::path &directory) : directory(directory) {}
			RestoreAnalysis(const RestoreAnalysis &) = delete;
			RestoreAnalysis &operator=(const RestoreAnalysis &) = delete;
			RestoreAnalysis(RestoreAnalysis &&) = delete;
			RestoreAnalysis &operator=(RestoreAnalysis &&) = delete;
			~RestoreAnalysis()
			{
				G->analyse_frame = previous_analyzing;
				G->hunting = previous_hunting;
				G->mShaders = std::move(previous_shaders);
				G->mVisitedComputeShaders = std::move(previous_visited);
				G->cur_analyse_options = previous_current;
				G->def_analyse_options = previous_default;
				G->check_foreground_window = previous_foreground;
				wcscpy_s(G->ANALYSIS_PATH, previous_path.c_str());
				analysis_probe_enabled = analysis_probe_seen = false;
				analysis_reload_error = nullptr;
				analysis_reload_device = nullptr;
				analysis_assignment = nullptr;
				analysis_assignment_state = nullptr;
				std::error_code error;
				std::filesystem::remove_all(directory, error);
			}
		} cleanup(output);
		require(wcscpy_s(G->ANALYSIS_PATH, output.wstring().c_str()) == 0, "analysis output path is too long");
		HackerDevice device(fixture.device.Get(), fixture.context.Get());
		device.SetHackerContext(fixture.hacker_context.get());
		fixture.hacker_context->SetHackerDevice(&device, false);
		Microsoft::WRL::ComPtr<ID3D11DeviceContext1> deferred;
		require(SUCCEEDED(fixture.device->CreateDeferredContext1(0, &deferred)), "analysis deferred context failed");
		FrameAnalysisContext analysis(fixture.device.Get(), deferred.Get());
		FrameAnalysisContext playback(fixture.device.Get(), fixture.context.Get());
		analysis.SetHackerDevice(&device, false);
		playback.SetHackerDevice(&device, false);
		const char program[] = "[numthreads(1,1,1)] void main(uint3 id:SV_DispatchThreadID) {}";
		Microsoft::WRL::ComPtr<ID3DBlob> code, errors;
		require(SUCCEEDED(D3DCompile(program, sizeof(program) - 1, "analysis-lock", nullptr, nullptr, "main", "cs_5_0",
		                             0, 0, &code, &errors)),
		        "analysis compute shader compilation failed");
		Microsoft::WRL::ComPtr<ID3D11ComputeShader> shader;
		require(SUCCEEDED(fixture.device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr,
		                                                      &shader)),
		        "analysis compute shader creation failed");
		const float values[] = {1, 2, 3, 4};
		D3D11_BUFFER_DESC desc{};
		desc.ByteWidth = sizeof(values);
		desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		D3D11_SUBRESOURCE_DATA initial{};
		initial.pSysMem = values;
		Microsoft::WRL::ComPtr<ID3D11Buffer> buffer;
		require(SUCCEEDED(fixture.device->CreateBuffer(&desc, &initial, &buffer)), "analysis constant buffer failed");
		// The raw D3D fixture needs the identity normally registered by HackerDevice.
		G->mShaders[shader.Get()] = 0x1234;
		G->hunting = HUNTING_MODE_ENABLED;
		analysis.CSSetShader(shader.Get(), nullptr, 0);
		auto *binding = buffer.Get();
		analysis.CSSetConstantBuffers(0, 1, &binding);
		G->check_foreground_window = true;
		G->analyse_frame = true;
		auto options = FrameAnalysisOptions::HOLD;
		options |= FrameAnalysisOptions::DUMP_CB;
		options |= FrameAnalysisOptions::FMT_BUF_BIN;
		options |= FrameAnalysisOptions::MONO;
		options |= route == 3 ? FrameAnalysisOptions::DEFRD_CTX_DELAY : FrameAnalysisOptions::DEFRD_CTX_IMM;
		if (route == 1)
			options |= FrameAnalysisOptions::DUMP_ON_UPDATE;
		G->cur_analyse_options = G->def_analyse_options = options;
		VariableAssignment assignment;
		assignment.var = &command_list_globals.at(L"$known");
		const std::wstring value = L"11";
		require(assignment.expression.parse(&value, nullptr, nullptr), "analysis assignment rejected");
		CommandListState state;
		state.mHackerContext = &analysis;
		analysis_assignment = &assignment;
		analysis_assignment_state = &state;
		analysis_reload_device = &device;
		auto address = GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "EnterCriticalSection");
		static_assert(sizeof(address) == sizeof(real_analysis_enter));
		memcpy(&real_analysis_enter, &address, sizeof(address));
		require(real_analysis_enter != nullptr, "analysis lock boundary unavailable");
		{
			ImportBoundary foreground(GetModuleHandleW(nullptr), "GetForegroundWindow", &poll_analysis_input);
			ImportBoundary critical(GetModuleHandleW(nullptr), "EnterCriticalSection", &reject_contended_analysis_lock);
			analysis_probe_enabled = route != 3;
			if (route == 0)
				analysis.Dispatch(1, 1, 1);
			else if (route == 1)
				analysis.UpdateSubresource(buffer.Get(), 0, nullptr, values, 0, 0);
			else if (route == 2)
				analysis.FrameAnalysisDump(buffer.Get(), options, L"lock-test", DXGI_FORMAT_UNKNOWN, 0, 0);
			else
			{
				analysis.Dispatch(1, 1, 1);
				Microsoft::WRL::ComPtr<ID3D11CommandList> recorded;
				require(SUCCEEDED(analysis.FinishCommandList(FALSE, &recorded)), "analysis recording failed");
				analysis_probe_enabled = true;
				playback.ExecuteCommandList(recorded.Get(), TRUE);
			}
		}
		require(analysis_probe_seen, "analysis dump did not reach the controlled input boundary");
		if (analysis_reload_error)
			std::rethrow_exception(analysis_reload_error);
		require(G->gReloadConfigPending && command_list_globals.at(L"$known").fval == 11.0f,
		        "analysis input lost its pending assignment across reload");
		require(file_contents(files.user).find("$known = 7") != std::string::npos,
		        "reload saved or replaced configuration while analysis owned its global lock");
		fixture.require_no_errors();
		ReloadConfig(&device);
		require(command_list_globals.at(L"$known").fval == 11.0f && !G->gReloadConfigPending,
		        "analysis reload did not complete after the dump finished");
	}
}

void preserves_only_eligible_settings_across_reload()
{
	D3DFixture fixture;
	ConfigFixture resources;
	SettingsConfigFixture files;
	std::ofstream(files.user) << "[Constants]\n$known = 7\n$unknown = 9\n$temporary = 99\n";
	auto load = [&]()
	{
		LoadConfigFile();
		for (const auto &command : G->constants_command_list.commands)
			command->run(&fixture.state);
	};
	auto &store = GetPersistentSettingsStore();
	load();
	require(command_list_globals.at(L"$known").fval == 7.0f, "known persistent value was not restored");
	require(command_list_globals.at(L"$temporary").fval == 5.0f, "old value was restored after persist was removed");
	store.MarkValueChanged();
	require(SavePersistentSettings(), "first settings save failed");
	auto saved = file_contents(files.user);
	require(saved.find("$unknown = 9") != std::string::npos, "first load did not preserve unknown settings");
	require(saved.find("$temporary") == std::string::npos, "nonpersistent setting was retained on disk");
	std::ofstream(files.config, std::ios::app) << "global persist $unknown = 2\n";
	load();
	require(command_list_globals.at(L"$unknown").fval == 9.0f, "returning persistent variable lost its saved value");
	require(SavePersistentSettings(), "save after returning variable failed");
	files.write_config(true);
	load();
	store.MarkValueChanged();
	require(SavePersistentSettings(), "save after removing variable failed");
	std::ofstream(files.user) << "[Constants]\n$known = 7\n$replacement = 9\n";
	load();
	store.MarkValueChanged();
	require(SavePersistentSettings(), "renamed-unknown save failed");
	require(file_contents(files.user).find("$replacement = 9") != std::string::npos,
	        "changed unknown name with the same count lost its grace period");
	std::ofstream(files.user) << "[Constants]\n$known = 7\n$replacement = 10\n";
	load();
	store.MarkValueChanged();
	require(SavePersistentSettings(), "changed-unknown save failed");
	require(file_contents(files.user).find("$replacement = 10") != std::string::npos,
	        "changed unknown value with the same count lost its grace period");
	load();
	require(SavePersistentSettings(), "stale-unknown cleanup failed");
	require(file_contents(files.user).find("$replacement") == std::string::npos,
	        "unchanged unknown survived its grace period");
	files.write_config(false);
	std::ofstream(files.user) << "[Constants]\n$known = 7\n$unknown = 11\n";
	load();
	load();
	store.MarkValueChanged();
	require(SavePersistentSettings(), "retained-unknown save failed");
	require(file_contents(files.user).find("$unknown = 11") != std::string::npos,
	        "cleanup-disabled policy lost unknown settings");
	require(WipeUserConfig(), "explicit wipe failed");
	require(!std::filesystem::exists(files.user), "wipe left the user configuration file");
	store.MarkValueChanged();
	require(SavePersistentSettings(), "save after wipe failed");
	require(file_contents(files.user).find("$unknown") == std::string::npos, "wipe left cached unknown settings");
	fixture.require_no_errors();
}

void preserves_constants_declaration_and_execution_order()
{
	D3DFixture fixture;
	ConfigFixture resources;
	SettingsConfigFixture files;
	std::ofstream(files.config) << "[Logging]\nenabled=0\ncalls=0\nshow_warnings=0\n"
	                               "[Include]\nuser_config=runtime-user.ini\n[Constants]\n"
	                               "$second = $first + 1\nglobal $first = 2\nglobal $second = 0\n"
	                               "$first = 5\n$second = $second + 10\nglobal persist $third = 3\n"
	                               "global $first = 99\nglobal $bad-name = 4\n";
	LoadConfigFile();
	require(command_list_globals.at(L"$first").fval == 2.0f, "duplicate declaration replaced the first initializer");
	require(command_list_globals.find(L"$bad-name") == command_list_globals.end(), "invalid declaration was accepted");
	for (const auto &command : G->constants_command_list.commands)
		command->run(&fixture.state);
	require(command_list_globals.at(L"$first").fval == 5.0f, "declaration compaction changed assignments");
	require(command_list_globals.at(L"$second").fval == 13.0f, "compaction changed execution/declaration ordering");
	require(command_list_globals.at(L"$third").fval == 3.0f, "compaction discarded a trailing declaration");
}

void preserves_duplicate_sections_and_recursive_includes()
{
	ConfigFixture resources;
	SettingsConfigFixture files;
	const std::string prefix =
	    "[Logging]\nenabled=0\ncalls=0\nshow_warnings=0\n[Include]\nuser_config=runtime-user.ini\n";
	const std::string device = "[Device]\nwidth=100\nwidth=200\n[Device]\nheight=300\n";
	std::ofstream(files.config) << prefix << device;
	LoadConfigFile();
	require(GetIniInt(L"Device", L"width", -1, nullptr) == 100, "duplicate key replaced the first value");
	require(GetIniInt(L"Device", L"height", -1, nullptr) == -1, "duplicate section reused the previous section");
	const auto child = files.config.parent_path() / L"runtime-child.ini";
	const auto grandchild = files.config.parent_path() / L"runtime-grandchild.ini";
	require(!std::filesystem::exists(child) && !std::filesystem::exists(grandchild), "include fixtures already exist");
	files.includes = {child, grandchild};
	std::ofstream(child) << "[Include]\ninclude=runtime-grandchild.ini\n[Device]\nwidth=400\n";
	std::ofstream(grandchild) << "[Device]\nwidth=500\n";
	std::ofstream(files.config) << prefix << "include=runtime-child.ini\n" << device;
	LoadConfigFile();
	require(GetIniInt(L"Device", L"width", -1, nullptr) == 500, "recursive override lost its final value");
}

void preserves_static_and_dynamic_conditions_across_reload()
{
	D3DFixture fixture;
	ConfigFixture resources;
	SettingsConfigFixture files;
	auto write = [&](bool condition)
	{
		std::ofstream(files.config) << "[Logging]\nenabled=0\ncalls=0\nshow_warnings=0\n"
		                               "[Include]\nuser_config=runtime-user.ini\n[Constants]\n"
		                               "global $static_result=0\nglobal $dynamic_result=0\nglobal $gate=0\nif "
		                            << (condition ? "1" : "0")
		                            << "\n$static_result=2\nelse\n$static_result=3\nendif\n"
		                               "if $gate\n$dynamic_result=4\nelse\n$dynamic_result=5\nendif\n";
	};
	auto run = [&]()
	{
		for (const auto &command : G->constants_command_list.commands)
			command->run(&fixture.state);
	};
	write(true);
	LoadConfigFile();
	optimise_command_lists(nullptr);
	run();
	require(command_list_globals.at(L"$static_result").fval == 2.0f, "static true condition chose the wrong branch");
	require(command_list_globals.at(L"$dynamic_result").fval == 5.0f, "dynamic false condition chose the wrong branch");
	command_list_globals.at(L"$gate").fval = 1.0f;
	run();
	require(command_list_globals.at(L"$dynamic_result").fval == 4.0f, "optimizer froze a dynamic condition");
	write(false);
	LoadConfigFile();
	optimise_command_lists(nullptr);
	run();
	require(command_list_globals.at(L"$static_result").fval == 3.0f,
	        "new configuration reused the previous static condition");
	require(command_list_globals.at(L"$dynamic_result").fval == 5.0f,
	        "reload did not reset the dynamic condition state");
}

// Follow-up cases use the same production parser/interpreter and real D3D boundary.
void preserves_expression_operator_contract()
{
	const struct
	{
		const wchar_t *text;
		float expected;
	} cases[] = {{L"2 + 3 * 4", 14},
	             {L"20 - 6 - 3", 11},
	             {L"20 / 2 / 2", 5},
	             {L"2 ** 3 ** 2", 512},
	             {L"-2 ** 2", 4},
	             {L"!0 + ~0", 0},
	             {L"17 // 3 + 17 % 3", 7},
	             {L"1 + 2 << 2", 12},
	             {L"32 >> 2 + 1", 4},
	             {L"2 < 3 == 1", 1},
	             {L"2 <= 2 && 4 >= 3 && 5 > 4", 1},
	             {L"1 | 6 ^ 3 & 1", 7},
	             {L"0 && 1 || 1", 1},
	             {L"0 === -0", 0},
	             {L"0 !== -0", 1},
	             {L"2 != 3", 1},
	             {L"abs(-3) + sqrt(16)", 7},
	             {L"((2 + 3) * (7 - 4))", 15}};
	for (const auto &item : cases)
		require(evaluate(item.text) == item.expected, "expression changed documented operator behavior");
	for (const wchar_t *text : {L"1 +", L"(1 + 2", L"1 2", L"sqrt()", L"2 *** 3", L"1 + )2("})
	{
		CommandListExpression expression;
		const std::wstring input(text);
		require(!expression.parse(&input, nullptr, nullptr), "malformed expression was accepted");
	}
	ConfigFixture resources;
	command_list_globals.emplace(L"$\\test.ini\\value",
	                             CommandListVariable(L"$\\test.ini\\value", 3, VariableFlags::NONE));
	CommandListExpression expression;
	const std::wstring input = L"($\\test.ini\\value + 2) * 3";
	require(expression.parse(&input, &config_namespace, nullptr), "namespaced expression was rejected");
	CommandListState state;
	require(expression.evaluate(&state) == 15, "namespaced expression returned the wrong value");
	command_list_globals.at(L"$\\test.ini\\value").fval = 5;
	require(expression.evaluate(&state) == 21, "parsed expression froze its variable value");
}

struct ProfilingFixture
{
	bool implicit_post = G->implicit_post_checktextureoverride_used;
	std::wstring warning = Profiling::cto_warning;
	ProfilingFixture()
	{
		Profiling::mode = Profiling::Mode::NONE;
		Profiling::clear();
	}
	~ProfilingFixture()
	{
		Profiling::mode = Profiling::Mode::NONE;
		Profiling::clear();
		Profiling::text.clear();
		G->implicit_post_checktextureoverride_used = implicit_post;
		Profiling::cto_warning = warning;
	}
};

void write_recursive_profile_config(SettingsConfigFixture &files)
{
	std::ofstream(files.config)
	    << "[Logging]\nenabled=0\ncalls=0\nshow_warnings=0\n"
	       "[Include]\nuser_config=runtime-user.ini\n[Constants]\nglobal $visits=0\n"
	       "[CommandListRecursive]\n$visits=$visits+1\nif $visits < 3\nrun=CommandListRecursive\nendif\n";
	LoadConfigFile();
}

void runs_recursive_profile_list(CommandListState &state)
{
	command_list_globals.at(L"$visits").fval = 0;
	RunLinkedCommandList runner(&explicitCommandListSections.at(L"commandlistrecursive").command_list);
	runner.run(&state);
	require(command_list_globals.at(L"$visits").fval == 3, "profiling changed recursive execution");
}

void profiling_collections_follow_mode_and_window_changes()
{
	D3DFixture fixture;
	ConfigFixture resources;
	SettingsConfigFixture files;
	ProfilingFixture profiling;
	write_recursive_profile_config(files);
	for (auto expected : {Profiling::Mode::SUMMARY, Profiling::Mode::TOP_COMMAND_LISTS, Profiling::Mode::TOP_COMMANDS,
	                      Profiling::Mode::NONE})
	{
		Profiling::next_mode();
		require(Profiling::mode == expected, "monitor mode cycle changed");
		require(command_lists_profiling.empty() && command_lists_cmd_profiling.empty(),
		        "mode switch retained a collection");
		runs_recursive_profile_list(fixture.state);
		runs_recursive_profile_list(fixture.state);
		if (expected == Profiling::Mode::SUMMARY || expected == Profiling::Mode::TOP_COMMAND_LISTS)
		{
			require(command_lists_profiling.size() == 2 && command_lists_cmd_profiling.empty(),
			        "wrong list collection for selected mode");
			require(explicitCommandListSections.at(L"commandlistrecursive").command_list.executions == 6,
			        "recursive/repeated list executions were lost or counted twice");
		}
		else if (expected == Profiling::Mode::TOP_COMMANDS)
		{
			require(command_lists_cmd_profiling.size() == 3 && command_lists_profiling.empty(),
			        "wrong command collection for selected mode");
			unsigned executions = 0;
			for (auto *command : command_lists_cmd_profiling)
				executions += command->pre_executions;
			require(executions == 16, "recursive/repeated command executions changed");
		}
		else
			require(command_lists_profiling.empty() && command_lists_cmd_profiling.empty(),
			        "disabled monitor collected commands");
		Profiling::clear();
		require(command_lists_profiling.empty() && command_lists_cmd_profiling.empty(), "clear retained a collection");
		runs_recursive_profile_list(fixture.state);
		if (expected == Profiling::Mode::SUMMARY || expected == Profiling::Mode::TOP_COMMAND_LISTS)
			require(explicitCommandListSections.at(L"commandlistrecursive").command_list.executions == 3,
			        "new window inherited the previous execution count");
		if (expected == Profiling::Mode::TOP_COMMANDS)
		{
			unsigned executions = 0;
			for (auto *command : command_lists_cmd_profiling)
				executions += command->pre_executions;
			require(executions == 8, "new window inherited command counts");
			Profiling::clear();
			CommandList post;
			auto shared = explicitCommandListSections.at(L"commandlistrecursive").command_list.commands[0];
			post.commands.push_back(shared);
			RunLinkedCommandList post_runner(&post);
			fixture.state.post = true;
			post_runner.run(&fixture.state);
			post_runner.run(&fixture.state);
			fixture.state.post = false;
			require(shared->pre_executions == 0 && shared->post_executions == 2 &&
			            command_lists_cmd_profiling.size() == 1,
			        "shared post commands lost phase counts or registered more than once");
		}
	}
	G->implicit_post_checktextureoverride_used = true;
	Profiling::cto_warning = L"test warning";
	for (int i = 0; i < 4; ++i)
		Profiling::next_mode();
	require(Profiling::mode == Profiling::Mode::CTO_WARNING, "applicable warning mode was skipped");
	runs_recursive_profile_list(fixture.state);
	require(command_lists_profiling.empty() && command_lists_cmd_profiling.empty(), "warning mode collected commands");
	Profiling::next_mode();
	require(Profiling::mode == Profiling::Mode::NONE, "warning mode did not cycle to off");
}

void profiling_reload_discards_old_command_collections()
{
	D3DFixture fixture;
	ConfigFixture resources;
	SettingsConfigFixture files;
	ProfilingFixture profiling;
	write_recursive_profile_config(files);
	for (auto mode : {Profiling::Mode::SUMMARY, Profiling::Mode::TOP_COMMANDS})
	{
		Profiling::mode = mode;
		Profiling::clear();
		runs_recursive_profile_list(fixture.state);
		Profiling::text = L"previous configuration";
		LoadConfigFile();
		require(command_lists_profiling.empty() && command_lists_cmd_profiling.empty() && Profiling::text.empty(),
		        "reload retained command identities or display text from old storage");
		runs_recursive_profile_list(fixture.state);
		if (mode == Profiling::Mode::SUMMARY)
			require(explicitCommandListSections.at(L"commandlistrecursive").command_list.executions == 3,
			        "reloaded list did not start a fresh collection");
		else
			require(command_lists_cmd_profiling.size() == 3, "reloaded commands were not registered");
	}
}

void matching_diagnostics_preserve_hash_first_and_order()
{
	D3DFixture fixture;
	ProfilingFixture profiling;
	struct Cleanup
	{
		~Cleanup()
		{
			G->mFuzzyTextureOverrides.clear();
			G->mTextureOverrideMap.clear();
			G->mResources.clear();
			G->fuzzy_match_alongside_hash = false;
		}
	} cleanup;
	G->mFuzzyTextureOverrides.clear();
	G->mTextureOverrideMap.clear();
	G->mResources.clear();
	D3D11_BUFFER_DESC desc{};
	desc.ByteWidth = 32;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	Microsoft::WRL::ComPtr<ID3D11Buffer> buffer, miss;
	require(SUCCEEDED(fixture.device->CreateBuffer(&desc, nullptr, &buffer)), "matching buffer creation failed");
	desc.ByteWidth = 64;
	require(SUCCEEDED(fixture.device->CreateBuffer(&desc, nullptr, &miss)), "matching miss buffer creation failed");
	G->mResources[buffer.Get()].hash = 0x1234;
	auto &exact = G->mTextureOverrideMap[0x1234];
	exact.emplace_back();
	exact[0].ini_section = L"hash";
	for (const wchar_t *name : {L"z", L"b", L"a", L"miss"})
	{
		auto match = std::make_shared<FuzzyMatchResourceDesc>(name);
		match->set_resource_type(D3D11_RESOURCE_DIMENSION_BUFFER);
		match->ByteWidth.op = FuzzyMatchOp::EQUAL;
		match->ByteWidth.val = std::wstring(name) == L"miss" ? 128 : 32;
		match->texture_override->priority = std::wstring(name) == L"z" ? 10 : 0;
		G->mFuzzyTextureOverrides.insert(match);
	}
	for (auto mode : {Profiling::Mode::NONE, Profiling::Mode::SUMMARY, Profiling::Mode::TOP_COMMAND_LISTS,
	                  Profiling::Mode::TOP_COMMANDS, Profiling::Mode::CTO_WARNING})
	{
		Profiling::mode = mode;
		Profiling::clear();
		TextureOverrideMatches matches;
		G->fuzzy_match_alongside_hash = false;
		find_texture_overrides_for_resource(buffer.Get(), &matches, nullptr);
		require(matches.size() == 1 && matches[0]->ini_section == L"hash",
		        "hash-first matching included fuzzy overrides");
		G->fuzzy_match_alongside_hash = true;
		matches.clear();
		find_texture_overrides_for_resource(buffer.Get(), &matches, nullptr);
		require(matches.size() == 4 && matches[0]->ini_section == L"hash" && matches[1]->ini_section == L"a" &&
		            matches[2]->ini_section == L"b" && matches[3]->ini_section == L"z",
		        "dual matching changed ordered results");
		G->mResources.erase(buffer.Get());
		matches.clear();
		find_texture_overrides_for_resource(buffer.Get(), &matches, nullptr);
		require(matches.size() == 3 && matches[0]->ini_section == L"a" && matches[1]->ini_section == L"b" &&
		            matches[2]->ini_section == L"z",
		        "untracked resource lost ordered descriptor matches");
		matches.clear();
		find_texture_overrides_for_resource(miss.Get(), &matches, nullptr);
		require(matches.empty(), "unmatched resource produced a match");
		const bool collecting = mode == Profiling::Mode::SUMMARY;
		require(Profiling::texture_override_match_overhead.count == (collecting ? 4U : 0U) &&
		            Profiling::texture_override_match_overhead.hits == (collecting ? 3U : 0U) &&
		            Profiling::texture_override_fuzzy_match_overhead.count == (collecting ? 3U : 0U) &&
		            Profiling::texture_override_fuzzy_match_overhead.hits == (collecting ? 2U : 0U) &&
		            Profiling::fuzzy_candidates_tested == (collecting ? 12U : 0U),
		        "matching diagnostics collected wrong counts or mode");
		if (!collecting)
			require(Profiling::texture_override_match_overhead.cpu.QuadPart == 0 &&
			            Profiling::texture_override_fuzzy_match_overhead.cpu.QuadPart == 0,
			        "inactive matching diagnostics collected CPU time");
		Profiling::clear();
		require(Profiling::texture_override_match_overhead.count == 0 &&
		            Profiling::texture_override_fuzzy_match_overhead.count == 0 &&
		            Profiling::fuzzy_candidates_tested == 0,
		        "clear retained matching metrics");
		G->mResources[buffer.Get()].hash = 0x1234;
	}
	fixture.require_no_errors();
}

Microsoft::WRL::ComPtr<ID3D11View> bound_view(D3DFixture &fixture, ResourceCopyTargetType kind)
{
	switch (kind)
	{
	case ResourceCopyTargetType::SHADER_RESOURCE:
	{
		Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> v;
		fixture.context->PSGetShaderResources(0, 1, &v);
		return v;
	}
	case ResourceCopyTargetType::RENDER_TARGET:
	{
		Microsoft::WRL::ComPtr<ID3D11RenderTargetView> v;
		fixture.context->OMGetRenderTargets(1, &v, nullptr);
		return v;
	}
	case ResourceCopyTargetType::DEPTH_STENCIL_TARGET:
	{
		Microsoft::WRL::ComPtr<ID3D11DepthStencilView> v;
		fixture.context->OMGetRenderTargets(0, nullptr, &v);
		return v;
	}
	case ResourceCopyTargetType::UNORDERED_ACCESS_VIEW:
	{
		Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> v;
		fixture.context->CSGetUnorderedAccessViews(0, 1, &v);
		return v;
	}
	default:
		throw std::runtime_error("unsupported fixture binding");
	}
}

void require_view_resource(ID3D11View *view, ID3D11Resource *expected)
{
	require(view != nullptr, "expected pipeline view is missing");
	Microsoft::WRL::ComPtr<ID3D11Resource> resource;
	view->GetResource(&resource);
	require(resource.Get() == expected, "view refers to the wrong resource");
}

std::shared_ptr<std::atomic_bool> track_view_lifetime(ID3D11View *view)
{
	auto destroyed = std::make_shared<std::atomic_bool>(false);
	auto *lifetime = new ViewLifetime(destroyed);
	const GUID key = {0x5b6dce93, 0x77c8, 0x4d4c, {0xb4, 0x96, 0x37, 0xc1, 0x83, 0xcd, 0x86, 0xf4}};
	require(SUCCEEDED(view->SetPrivateDataInterface(key, lifetime)), "could not track copied view lifetime");
	lifetime->Release();
	return destroyed;
}

struct TextureViewFixture
{
	std::array<Microsoft::WRL::ComPtr<ID3D11Texture2D>, 2> resources;
	std::array<Microsoft::WRL::ComPtr<ID3D11View>, 2> views;
	TextureViewFixture(D3DFixture &fixture, ResourceCopyTargetType kind)
	{
		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = desc.Height = 4;
		desc.MipLevels = 2;
		desc.ArraySize = desc.SampleDesc.Count = 1;
		desc.Format =
		    kind == ResourceCopyTargetType::DEPTH_STENCIL_TARGET ? DXGI_FORMAT_D32_FLOAT : DXGI_FORMAT_R32_FLOAT;
		switch (kind)
		{
		case ResourceCopyTargetType::SHADER_RESOURCE:
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			break;
		case ResourceCopyTargetType::RENDER_TARGET:
			desc.BindFlags = D3D11_BIND_RENDER_TARGET;
			break;
		case ResourceCopyTargetType::DEPTH_STENCIL_TARGET:
			desc.BindFlags = D3D11_BIND_DEPTH_STENCIL;
			break;
		case ResourceCopyTargetType::UNORDERED_ACCESS_VIEW:
			desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
			break;
		default:
			throw std::runtime_error("unsupported fixture view");
		}
		for (size_t i = 0; i < 2; ++i)
		{
			require(SUCCEEDED(fixture.device->CreateTexture2D(&desc, nullptr, &resources[i])),
			        "texture view resource creation failed");
			switch (kind)
			{
			case ResourceCopyTargetType::SHADER_RESOURCE:
			{
				Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> v;
				require(SUCCEEDED(fixture.device->CreateShaderResourceView(resources[i].Get(), nullptr, &v)),
				        "source SRV failed");
				views[i] = v;
				break;
			}
			case ResourceCopyTargetType::RENDER_TARGET:
			{
				Microsoft::WRL::ComPtr<ID3D11RenderTargetView> v;
				require(SUCCEEDED(fixture.device->CreateRenderTargetView(resources[i].Get(), nullptr, &v)),
				        "source RTV failed");
				views[i] = v;
				break;
			}
			case ResourceCopyTargetType::DEPTH_STENCIL_TARGET:
			{
				Microsoft::WRL::ComPtr<ID3D11DepthStencilView> v;
				require(SUCCEEDED(fixture.device->CreateDepthStencilView(resources[i].Get(), nullptr, &v)),
				        "source DSV failed");
				views[i] = v;
				break;
			}
			case ResourceCopyTargetType::UNORDERED_ACCESS_VIEW:
			{
				Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> v;
				require(SUCCEEDED(fixture.device->CreateUnorderedAccessView(resources[i].Get(), nullptr, &v)),
				        "source UAV failed");
				views[i] = v;
				break;
			}
			default:
				break;
			}
		}
	}
};

void reuses_matching_views_with_owned_lifetimes()
{
	D3DFixture fixture;
	ProfilingFixture profiling;
	auto *boundary = fixture.attach_boundary();
	for (auto kind : {ResourceCopyTargetType::SHADER_RESOURCE, ResourceCopyTargetType::RENDER_TARGET,
	                  ResourceCopyTargetType::DEPTH_STENCIL_TARGET, ResourceCopyTargetType::UNORDERED_ACCESS_VIEW})
	{
		for (auto mode : {Profiling::Mode::NONE, Profiling::Mode::SUMMARY, Profiling::Mode::TOP_COMMAND_LISTS,
		                  Profiling::Mode::TOP_COMMANDS})
		{
			Profiling::mode = mode;
			Profiling::clear();
			fixture.context->ClearState();
			TextureViewFixture input(fixture, kind);
			auto first = track_view_lifetime(input.views[0].Get());
			auto last = track_view_lifetime(input.views[1].Get());
			{
				CustomResource source;
				ResourceCopyOperation operation;
				operation.options = ResourceCopyOptions::REFERENCE;
				operation.src.type = ResourceCopyTargetType::CUSTOM_RESOURCE;
				operation.src.SetCustomResource(&source);
				operation.dst.type = kind;
				operation.dst.shader_type = kind == ResourceCopyTargetType::UNORDERED_ACCESS_VIEW ? L'c' : L'p';
				boundary->view_creations = 0;
				for (size_t index : {size_t{0}, size_t{1}, size_t{0}, size_t{1}})
				{
					operation.CopyResourceToResource(
					    &fixture.state, input.resources[index].Get(), input.views[index].Get(), 0, 0,
					    kind == ResourceCopyTargetType::DEPTH_STENCIL_TARGET ? DXGI_FORMAT_D32_FLOAT
						                                                     : DXGI_FORMAT_R32_FLOAT,
					    0);
					auto bound = bound_view(fixture, kind);
					require_view_resource(bound.Get(), input.resources[index].Get());
					if (kind == ResourceCopyTargetType::SHADER_RESOURCE)
					{
						Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> typed;
						require(SUCCEEDED(bound.As(&typed)), "bound view lacks SRV interface");
						D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
						typed->GetDesc(&desc);
						require(desc.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D && desc.Texture2D.MipLevels == 2,
						        "reused SRV lost mip range");
					}
				}
				operation.CopyResourceToResource(&fixture.state, input.resources[1].Get(), input.views[1].Get(), 0, 0,
				                                 kind == ResourceCopyTargetType::DEPTH_STENCIL_TARGET
				                                     ? DXGI_FORMAT_D32_FLOAT
													 : DXGI_FORMAT_R32_FLOAT,
				                                 0);
				require(Profiling::source_views_reused == (mode == Profiling::Mode::SUMMARY ? 4U : 0U) &&
				            Profiling::cached_views_reused == (mode == Profiling::Mode::SUMMARY ? 1U : 0U),
				        "view reuse diagnostics changed mode or source/cache counts");
				require(boundary->view_creations == 0, "matching views were recreated instead of reused");
				input.views[0].Reset();
				input.views[1].Reset();
				fixture.context->ClearState();
				fixture.context->Flush();
				require(first->load() && !last->load(), "view cache has incorrect owned lifetime");
			}
			fixture.context->Flush();
			require(last->load(), "view cache leaked its queried interface");
		}
	}
	fixture.require_no_errors();
}

struct BufferViewFixture
{
	Microsoft::WRL::ComPtr<ID3D11Buffer> buffer, other;
	Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> view;
	BufferViewFixture(D3DFixture &fixture)
	{
		D3D11_BUFFER_DESC desc{};
		desc.ByteWidth = 32;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
		const float values[] = {1, 2, 3, 4, 5, 6, 7, 8};
		D3D11_SUBRESOURCE_DATA initial{};
		initial.pSysMem = values;
		require(SUCCEEDED(fixture.device->CreateBuffer(&desc, &initial, &buffer)),
		        "buffer view source creation failed");
		require(SUCCEEDED(fixture.device->CreateBuffer(&desc, &initial, &other)), "other view source creation failed");
		D3D11_SHADER_RESOURCE_VIEW_DESC vd{};
		vd.Format = DXGI_FORMAT_R32_FLOAT;
		vd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		vd.Buffer.NumElements = 8;
		require(SUCCEEDED(fixture.device->CreateShaderResourceView(buffer.Get(), &vd, &view)),
		        "buffer source view creation failed");
	}
};

void require_buffer_view(D3DFixture &fixture, ID3D11Resource *resource, DXGI_FORMAT format, UINT first, UINT count,
                         bool raw = false)
{
	auto bound = bound_view(fixture, ResourceCopyTargetType::SHADER_RESOURCE);
	require_view_resource(bound.Get(), resource);
	Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> typed;
	require(SUCCEEDED(bound.As(&typed)), "buffer view lacks SRV interface");
	D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
	typed->GetDesc(&desc);
	require(desc.Format == format &&
	            desc.ViewDimension == (raw ? D3D11_SRV_DIMENSION_BUFFEREX : D3D11_SRV_DIMENSION_BUFFER),
	        "view changed required format or dimension");
	require(desc.Buffer.FirstElement == first && desc.Buffer.NumElements == count,
	        "view exposes the wrong buffer range");
	if (raw)
		require(desc.BufferEx.Flags == D3D11_BUFFEREX_SRV_FLAG_RAW, "raw view lost its raw flag");
}

void incompatible_views_use_correct_factory_descriptors()
{
	D3DFixture fixture;
	BufferViewFixture input(fixture);
	CustomResource source;
	auto *boundary = fixture.attach_boundary();
	for (int example = 0; example < 4; ++example)
	{
		ResourceCopyOperation operation;
		operation.options = ResourceCopyOptions::REFERENCE;
		operation.src.type = ResourceCopyTargetType::CUSTOM_RESOURCE;
		operation.src.SetCustomResource(&source);
		operation.dst.type = ResourceCopyTargetType::SHADER_RESOURCE;
		operation.dst.shader_type = L'p';
		boundary->view_creations = 0;
		auto *resource = example == 1 ? input.other.Get() : input.buffer.Get();
		if (example == 3)
			operation.options |= ResourceCopyOptions::RAW_VIEW;
		operation.CopyResourceToResource(&fixture.state, resource, input.view.Get(), 4, example == 0 ? 8 : 0,
		                                 example == 2 ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R32_FLOAT,
		                                 example == 0 ? 24 : 32);
		fixture.require_no_errors();
		require_buffer_view(fixture, resource,
		                    example == 3   ? DXGI_FORMAT_R32_TYPELESS
		                    : example == 2 ? DXGI_FORMAT_R32_UINT
		                                   : DXGI_FORMAT_R32_FLOAT,
		                    example == 0 ? 2 : 0, example == 0 ? 4 : 8, example == 3);
		require(boundary->view_creations == 1, "incompatible source view bypassed required view creation");
	}
	{
		fixture.context->ClearState();
		ResourceCopyTarget current;
		current.type = ResourceCopyTargetType::UNORDERED_ACCESS_VIEW;
		current.shader_type = L'c';
		fixture.state.this_target = &current;
		ResourceCopyOperation operation;
		operation.options = ResourceCopyOptions::REFERENCE;
		operation.src.type = ResourceCopyTargetType::CUSTOM_RESOURCE;
		operation.src.SetCustomResource(&source);
		operation.dst.type = ResourceCopyTargetType::THIS_RESOURCE;
		boundary->view_creations = 0;
		operation.CopyResourceToResource(&fixture.state, input.buffer.Get(), input.view.Get(), 4, 0,
		                                 DXGI_FORMAT_R32_FLOAT, 32);
		auto bound = bound_view(fixture, ResourceCopyTargetType::UNORDERED_ACCESS_VIEW);
		require_view_resource(bound.Get(), input.buffer.Get());
		Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> typed;
		require(SUCCEEDED(bound.As(&typed)), "SRV source bypassed required UAV interface");
		D3D11_UNORDERED_ACCESS_VIEW_DESC desc{};
		typed->GetDesc(&desc);
		require(desc.Format == DXGI_FORMAT_R32_FLOAT && desc.Buffer.NumElements == 8 && desc.Buffer.Flags == 0,
		        "interface fallback changed UAV descriptor");
		fixture.context->ClearState();
		current.type = ResourceCopyTargetType::SHADER_RESOURCE;
		current.shader_type = L'p';
		operation.CopyResourceToResource(&fixture.state, input.buffer.Get(), input.view.Get(), 4, 0,
		                                 DXGI_FORMAT_R32_FLOAT, 32);
		require_buffer_view(fixture, input.buffer.Get(), DXGI_FORMAT_R32_FLOAT, 0, 8);
		require(boundary->view_creations == 1,
		        "changing this target reused a wrong-kind view or recreated a compatible source");
		fixture.state.this_target = nullptr;
	}
	CustomResource destination;
	destination.override_format = DXGI_FORMAT_R32_UINT;
	destination.override_stride = 8;
	ResourceCopyOperation operation;
	operation.options = ResourceCopyOptions::REFERENCE;
	operation.src.type = ResourceCopyTargetType::CUSTOM_RESOURCE;
	operation.src.SetCustomResource(&source);
	operation.dst.type = ResourceCopyTargetType::CUSTOM_RESOURCE;
	operation.dst.SetCustomResource(&destination);
	operation.CopyResourceToResource(&fixture.state, input.buffer.Get(), input.view.Get(), 4, 0, DXGI_FORMAT_R32_FLOAT,
	                                 32);
	// A custom resource may retain metadata without a view until a concrete
	// pipeline target requests its interface. Observe that actual binding.
	ResourceCopyOperation bind;
	bind.options = ResourceCopyOptions::REFERENCE;
	bind.src.type = ResourceCopyTargetType::CUSTOM_RESOURCE;
	bind.src.SetCustomResource(&destination);
	bind.dst.type = ResourceCopyTargetType::SHADER_RESOURCE;
	bind.dst.shader_type = L'p';
	fixture.context->ClearState();
	bind.run(&fixture.state);
	require_buffer_view(fixture, input.buffer.Get(), DXGI_FORMAT_R32_UINT, 0, 8);
	auto final_view = bound_view(fixture, ResourceCopyTargetType::SHADER_RESOURCE);

	Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> typed;
	require(SUCCEEDED(final_view->QueryInterface(IID_PPV_ARGS(&typed))), "override view lacks required interface");
	D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
	typed->GetDesc(&desc);
	require(desc.Format == DXGI_FORMAT_R32_UINT && desc.Buffer.NumElements == 8 && destination.stride == 8,
	        "custom destination override was bypassed");
	fixture.require_no_errors();
}

void custom_references_retain_only_destination_ownership()
{
	D3DFixture fixture;
	BufferViewFixture input(fixture);
	auto destroyed = track_view_lifetime(input.view.Get());
	{
		CustomResource destination;
		ResourceCopyOperation operation;
		operation.options = ResourceCopyOptions::REFERENCE;
		operation.src.type = ResourceCopyTargetType::SHADER_RESOURCE;
		operation.src.shader_type = L'p';
		operation.dst.type = ResourceCopyTargetType::CUSTOM_RESOURCE;
		operation.dst.SetCustomResource(&destination);
		for (int i = 0; i < 3; ++i)
			operation.CopyResourceToResource(&fixture.state, input.buffer.Get(), input.view.Get(), 4, 0,
			                                 DXGI_FORMAT_R32_FLOAT, 32);
		require_view_resource(destination.view, input.buffer.Get());
		input.view.Reset();
		fixture.context->ClearState();
		fixture.context->Flush();
		require(!destroyed->load(), "custom destination did not retain its source view");
	}
	fixture.context->Flush();
	require(destroyed->load(), "custom reference leaked an owned queried view");
	fixture.require_no_errors();
}

void cached_views_follow_changing_source_metadata()
{
	D3DFixture fixture;
	BufferViewFixture input(fixture);
	CustomResource source;
	ResourceCopyOperation operation;
	operation.options = ResourceCopyOptions::REFERENCE;
	operation.src.type = ResourceCopyTargetType::CUSTOM_RESOURCE;
	operation.src.SetCustomResource(&source);
	operation.dst.type = ResourceCopyTargetType::SHADER_RESOURCE;
	operation.dst.shader_type = L'p';
	operation.CopyResourceToResource(&fixture.state, input.buffer.Get(), input.view.Get(), 4, 0, DXGI_FORMAT_R32_FLOAT,
	                                 32);
	require_buffer_view(fixture, input.buffer.Get(), DXGI_FORMAT_R32_FLOAT, 0, 8);
	operation.CopyResourceToResource(&fixture.state, input.buffer.Get(), input.view.Get(), 4, 8, DXGI_FORMAT_R32_FLOAT,
	                                 24);
	require_buffer_view(fixture, input.buffer.Get(), DXGI_FORMAT_R32_FLOAT, 2, 4);
	operation.CopyResourceToResource(&fixture.state, input.buffer.Get(), input.view.Get(), 4, 0, DXGI_FORMAT_R32_UINT,
	                                 32);
	require_buffer_view(fixture, input.buffer.Get(), DXGI_FORMAT_R32_UINT, 0, 8);
	fixture.require_no_errors();
}

void failed_view_creation_preserves_bindings_and_selected_metrics()
{
	D3DFixture fixture;
	ProfilingFixture profiling;
	auto *boundary = fixture.attach_boundary();
	for (auto kind : {ResourceCopyTargetType::SHADER_RESOURCE, ResourceCopyTargetType::RENDER_TARGET,
	                  ResourceCopyTargetType::DEPTH_STENCIL_TARGET, ResourceCopyTargetType::UNORDERED_ACCESS_VIEW})
	{
		fixture.context->ClearState();
		TextureViewFixture input(fixture, kind);
		for (auto mode : {Profiling::Mode::NONE, Profiling::Mode::SUMMARY, Profiling::Mode::TOP_COMMAND_LISTS,
		                  Profiling::Mode::TOP_COMMANDS})
		{
			Profiling::mode = mode;
			Profiling::clear();
			ResourceCopyOperation operation;
			CustomResource source;
			operation.options = ResourceCopyOptions::REFERENCE;
			operation.src.type = ResourceCopyTargetType::CUSTOM_RESOURCE;
			operation.src.SetCustomResource(&source);
			operation.dst.type = kind;
			operation.dst.shader_type = kind == ResourceCopyTargetType::UNORDERED_ACCESS_VIEW ? L'c' : L'p';
			operation.dst.SetResource(&fixture.state, input.resources[0].Get(), input.views[0].Get(), 0, 0,
			                          DXGI_FORMAT_UNKNOWN, 0);
			boundary->fail_views = true;
			boundary->view_creations = 0;
			operation.CopyResourceToResource(
			    &fixture.state, input.resources[1].Get(), nullptr, 0, 0,
			    kind == ResourceCopyTargetType::DEPTH_STENCIL_TARGET ? DXGI_FORMAT_D32_FLOAT : DXGI_FORMAT_R32_FLOAT,
			    0);
			auto bound = bound_view(fixture, kind);
			require_view_resource(bound.Get(), input.resources[0].Get());
			require(boundary->view_creations == 1, "required view failure was not exercised");
			require(Profiling::resource_view_creation_overhead.count == (mode == Profiling::Mode::SUMMARY ? 1U : 0U) &&
			            Profiling::resource_view_creation_overhead.hits == 0,
			        "failed view diagnostics changed mode/counts");
			boundary->fail_views = false;
			operation.CopyResourceToResource(
			    &fixture.state, input.resources[1].Get(), nullptr, 0, 0,
			    kind == ResourceCopyTargetType::DEPTH_STENCIL_TARGET ? DXGI_FORMAT_D32_FLOAT : DXGI_FORMAT_R32_FLOAT,
			    0);
			bound = bound_view(fixture, kind);
			require_view_resource(bound.Get(), input.resources[1].Get());
			require(Profiling::resource_view_creation_overhead.count == (mode == Profiling::Mode::SUMMARY ? 2U : 0U) &&
			            Profiling::resource_view_creation_overhead.hits == (mode == Profiling::Mode::SUMMARY ? 1U : 0U),
			        "successful view diagnostics changed mode/counts");
			if (mode != Profiling::Mode::SUMMARY)
				require(Profiling::resource_view_creation_overhead.cpu.QuadPart == 0,
				        "inactive view diagnostics collected CPU time");
			Profiling::clear();
			require(Profiling::resource_view_creation_overhead.count == 0 &&
			            Profiling::resource_view_creation_overhead.hits == 0,
			        "clear retained view diagnostics");
		}
	}
	fixture.require_no_errors();
}

// Mechanism benchmarks use real interpreter/D3D boundaries. They are separate
// from regression cases and keep timings out of pass/fail expectations.

void copies_smaller_constant_buffer_regions()
{
	D3DFixture fixture;
	ConfigFixture resources;
	float values[256]{};
	values[0] = 3;
	values[63] = 7;
	values[64] = 11;
	values[127] = 13;
	D3D11_BUFFER_DESC desc{};
	desc.ByteWidth = sizeof(values);
	desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
	D3D11_SUBRESOURCE_DATA initial{};
	initial.pSysMem = values;
	Microsoft::WRL::ComPtr<ID3D11Buffer> buffer;
	require(SUCCEEDED(fixture.device->CreateBuffer(&desc, &initial, &buffer)), "small-region source CB failed");
	auto *binding = buffer.Get();
	fixture.context->VSSetConstantBuffers(0, 1, &binding);
	for (bool offset : {false, true})
	{
		CommandList commands;
		parse_copy(commands, L"cs-cb1", offset ? L"copy vs-cb0->region(256,256)" : L"copy vs-cb0->region(0,256)");
		for (const auto &command : commands.commands)
			command->run(&fixture.state);
		Microsoft::WRL::ComPtr<ID3D11Buffer> copied;
		fixture.context->CSGetConstantBuffers(1, 1, &copied);
		require(copied != nullptr, "small CB region did not bind a destination");
		std::vector<float> expected(64, 0.0f);
		expected.front() = offset ? 11.0f : 3.0f;
		expected.back() = offset ? 13.0f : 7.0f;
		require(read_buffer(fixture, copied.Get()) == expected, "small CB region did not copy the requested bytes");
	}
	fixture.require_no_errors();
}

void clears_saved_shader_resource_contents()
{
	D3DFixture fixture;
	ConfigFixture resources;
	customResources[L"resourcesaved"];
	for (UINT writable : {UINT(D3D11_BIND_RENDER_TARGET), UINT(D3D11_BIND_UNORDERED_ACCESS)})
	{
		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = desc.Height = 2;
		desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
		desc.Format = DXGI_FORMAT_R32_FLOAT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | writable;
		const float values[] = {2, 3, 5, 7};
		D3D11_SUBRESOURCE_DATA initial{};
		initial.pSysMem = values;
		initial.SysMemPitch = 8;
		Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
		require(SUCCEEDED(fixture.device->CreateTexture2D(&desc, &initial, &texture)), "clear source texture failed");
		Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
		require(SUCCEEDED(fixture.device->CreateShaderResourceView(texture.Get(), nullptr, &srv)),
		        "clear source SRV failed");
		auto *binding = srv.Get();
		fixture.context->PSSetShaderResources(0, 1, &binding);
		CommandList commands;
		parse_copy(commands, L"resourcesaved", L"ref ps-t0");
		for (const auto &command : commands.commands)
			command->run(&fixture.state);
		binding = nullptr;
		fixture.context->PSSetShaderResources(0, 1, &binding);
		ClearViewCommand clear;
		require(clear.target.ParseTarget(L"resourcesaved", true, &config_namespace, nullptr),
		        "saved clear target rejected");
		clear.fval[0] = 9.0f;
		clear.run(&fixture.state);
		require(fixture.read_texture2d<float>(texture.Get()) == std::vector<float>{9.0f, 9.0f, 9.0f, 9.0f},
		        "saved SRV prevented clearing the underlying writable resource");
	}
	fixture.require_no_errors();
}

void integer_clears_override_saved_render_target_views()
{
	D3DFixture fixture;
	ConfigFixture resources;
	customResources[L"resourcesaved"];
	D3D11_TEXTURE2D_DESC desc{};
	desc.Width = desc.Height = 2;
	desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
	desc.Format = DXGI_FORMAT_R32_UINT;
	desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS;
	Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
	require(SUCCEEDED(fixture.device->CreateTexture2D(&desc, nullptr, &texture)), "integer clear texture failed");
	Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv;
	require(SUCCEEDED(fixture.device->CreateRenderTargetView(texture.Get(), nullptr, &rtv)), "integer RTV failed");
	auto *binding = rtv.Get();
	fixture.context->OMSetRenderTargets(1, &binding, nullptr);
	CommandList commands;
	parse_copy(commands, L"resourcesaved", L"ref o0");
	for (const auto &command : commands.commands)
		command->run(&fixture.state);
	fixture.context->OMSetRenderTargets(0, nullptr, nullptr);
	ClearViewCommand clear;
	require(clear.target.ParseTarget(L"resourcesaved", true, &config_namespace, nullptr),
	        "integer clear target rejected");
	clear.clear_uav_uint = true;
	clear.uval[0] = 0x3f800000;
	clear.fval[0] = 1.0f;
	clear.run(&fixture.state);
	require(fixture.read_texture2d<UINT>(texture.Get()) ==
	            std::vector<UINT>{0x3f800000, 0x3f800000, 0x3f800000, 0x3f800000},
	        "saved RTV converted an explicit integer clear instead of using the UAV");
	fixture.require_no_errors();
}

void hexadecimal_stencil_clear_keeps_its_explicit_view_kind()
{
	D3DFixture fixture;
	ConfigFixture resources;
	SettingsConfigFixture files;
	std::ofstream(files.config) << "[Logging]\nenabled=0\nshow_warnings=0\n"
	                               "[Include]\nuser_config=runtime-user.ini\n"
	                               "[CommandListStencil]\nclear = od stencil 0xff\n";
	LoadConfigFile();
	D3D11_TEXTURE2D_DESC desc{};
	desc.Width = desc.Height = 2;
	desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
	desc.Format = DXGI_FORMAT_R24G8_TYPELESS;
	desc.BindFlags = D3D11_BIND_DEPTH_STENCIL;
	Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
	require(SUCCEEDED(fixture.device->CreateTexture2D(&desc, nullptr, &texture)), "stencil source texture failed");
	D3D11_DEPTH_STENCIL_VIEW_DESC view_desc{};
	view_desc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
	view_desc.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
	Microsoft::WRL::ComPtr<ID3D11DepthStencilView> view;
	require(SUCCEEDED(fixture.device->CreateDepthStencilView(texture.Get(), &view_desc, &view)), "stencil view failed");
	fixture.context->ClearDepthStencilView(view.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.0f, 0x12);
	fixture.context->OMSetRenderTargets(0, nullptr, view.Get());
	RunLinkedCommandList clear(&explicitCommandListSections.at(L"commandliststencil").command_list);
	clear.run(&fixture.state);
	fixture.context->OMSetRenderTargets(0, nullptr, nullptr);
	require(fixture.read_texture2d<UINT>(texture.Get()) ==
	            std::vector<UINT>{0xff000000, 0xff000000, 0xff000000, 0xff000000},
	        "hexadecimal stencil clear was treated as an integer UAV request or changed depth");
	fixture.require_no_errors();
}

void preserves_learned_pool_flags_during_copy()
{
	D3DFixture fixture;
	ConfigFixture resources;
	auto &pool = make_pool(L"poollearned", 0.0f);
	pool.resource_template->override_type = CustomResourceType::BUFFER;
	pool.resource_template->override_format = DXGI_FORMAT_R32_FLOAT;
	pool.resource_template->override_array = 4;
	ResourceCopyTarget current;
	current.type = ResourceCopyTargetType::SHADER_RESOURCE;
	current.shader_type = L'p';
	fixture.state.this_target = &current;
	CommandList reference;
	parse_copy(reference, L"this", L"ref poollearned[0]");
	for (const auto &command : reference.commands)
		command->run(&fixture.state);
	Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> first;
	fixture.context->PSGetShaderResources(0, 1, &first);
	require(first != nullptr, "pool element failed to learn its initial SRV usage");
	const float values[] = {2, 3, 5, 7};
	D3D11_BUFFER_DESC desc{};
	desc.ByteWidth = sizeof(values);
	desc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
	D3D11_SUBRESOURCE_DATA initial{};
	initial.pSysMem = values;
	Microsoft::WRL::ComPtr<ID3D11Buffer> source;
	require(SUCCEEDED(fixture.device->CreateBuffer(&desc, &initial, &source)), "pool VB source failed");
	auto *binding = source.Get();
	const UINT stride = 4, offset = 0;
	fixture.context->IASetVertexBuffers(0, 1, &binding, &stride, &offset);
	CommandList copy;
	parse_copy(copy, L"poollearned[0]", L"copy vb0");
	for (const auto &command : copy.commands)
		command->run(&fixture.state);
	ID3D11ShaderResourceView *empty = nullptr;
	fixture.context->PSSetShaderResources(0, 1, &empty);
	for (const auto &command : reference.commands)
		command->run(&fixture.state);
	Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> result;
	fixture.context->PSGetShaderResources(0, 1, &result);
	require(result != nullptr, "pool copy discarded runtime-learned SRV binding support");
	Microsoft::WRL::ComPtr<ID3D11Resource> resource;
	result->GetResource(&resource);
	require(read_buffer(fixture, resource.Get()) == std::vector<float>({2, 3, 5, 7}),
	        "pool rebind exposed stale copied values");
	auto &fresh = customResources[L"resourcefreshpoolreference"];
	fresh.override_type = CustomResourceType::BUFFER;
	fresh.override_format = DXGI_FORMAT_R32_FLOAT;
	fresh.override_array = 4;
	const float fresh_values[] = {11, 13, 17, 19};
	fresh.initial_data = malloc(sizeof(fresh_values));
	require(fresh.initial_data != nullptr, "initial reference data allocation failed");
	memcpy(fresh.initial_data, fresh_values, sizeof(fresh_values));
	fresh.initial_data_size = sizeof(fresh_values);
	CommandList fresh_reference;
	parse_copy(fresh_reference, L"poollearned[0]", L"ref resourcefreshpoolreference");
	for (const auto &command : fresh_reference.commands)
		command->run(&fixture.state);
	fixture.context->PSSetShaderResources(0, 1, &empty);
	for (const auto &command : reference.commands)
		command->run(&fixture.state);
	result.Reset();
	fixture.context->PSGetShaderResources(0, 1, &result);
	require(result != nullptr, "initial source creation lost the destination's learned binding requirements");
	resource.Reset();
	result->GetResource(&resource);
	require(resource.Get() == fresh.resource &&
	            read_buffer(fixture, resource.Get()) == std::vector<float>({11, 13, 17, 19}),
	        "newly substantiated pool reference exposed the wrong resource or data");
	customResources[L"resourceemptythenpopulated"].override_format = DXGI_FORMAT_R32_FLOAT;
	CommandList empty_reference;
	parse_copy(empty_reference, L"poollearned[0]", L"ref unless_null resourceemptythenpopulated");
	for (const auto &command : empty_reference.commands)
		command->run(&fixture.state);
	CommandList populate;
	parse_copy(populate, L"resourceemptythenpopulated", L"copy vb0");
	for (const auto &command : populate.commands)
		command->run(&fixture.state);
	CommandList populated_reference;
	parse_copy(populated_reference, L"poollearned[0]", L"ref resourceemptythenpopulated");
	for (const auto &command : populated_reference.commands)
		command->run(&fixture.state);
	fixture.context->PSSetShaderResources(0, 1, &empty);
	for (const auto &command : reference.commands)
		command->run(&fixture.state);
	result.Reset();
	fixture.context->PSGetShaderResources(0, 1, &result);
	require(result != nullptr, "an initially empty reference lost future binding requirements");
	resource.Reset();
	result->GetResource(&resource);
	require(read_buffer(fixture, resource.Get()) == std::vector<float>({2, 3, 5, 7}),
	        "populating a previously empty reference exposed stale data");
	fixture.state.this_target = nullptr;
	fixture.require_no_errors();
}

struct MetadataFixture
{
	D3DFixture d3d;
	ConfigFixture resources;
	ResourceCopyTarget current;

	MetadataFixture()
	{
		current.type = ResourceCopyTargetType::SHADER_RESOURCE;
		current.shader_type = L'p';
		d3d.state.this_target = &current;
	}
	~MetadataFixture()
	{
		d3d.state.this_target = nullptr;
	}

	static void configure_buffer(CustomResource &resource)
	{
		resource.override_type = CustomResourceType::BUFFER;
		resource.override_format = DXGI_FORMAT_R32_FLOAT;
		resource.override_array = 4;
		const float values[] = {11, 13, 17, 19};
		resource.initial_data = malloc(sizeof(values));
		require(resource.initial_data != nullptr, "metadata fixture data allocation failed");
		memcpy(resource.initial_data, values, sizeof(values));
		resource.initial_data_size = sizeof(values);
	}

	void execute(const wchar_t *destination, const wchar_t *source)
	{
		CommandListScope scope;
		CommandList commands;
		commands.scope = &scope;
		parse_copy(commands, destination, source);
		for (const auto &command : commands.commands)
			command->run(&d3d.state);
	}

	void require_binding(CustomResource *expected = nullptr)
	{
		Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> view;
		d3d.context->PSGetShaderResources(0, 1, &view);
		require(view != nullptr, "metadata preview prevented a later SRV binding");
		Microsoft::WRL::ComPtr<ID3D11Resource> resource;
		view->GetResource(&resource);
		require(!expected || resource.Get() == expected->resource,
		        "preview and assignment selected different resources");
		require(read_buffer(d3d, resource.Get()) == std::vector<float>({11, 13, 17, 19}),
		        "metadata preview changed the bound values");
	}

	void prepare_outer(const wchar_t *learned)
	{
		auto &outer = make_pool(L"poolouter", 0.0f);
		configure_buffer(*outer.resource_template);
		execute(L"this", learned);
		ID3D11ShaderResourceView *empty = nullptr;
		d3d.context->PSSetShaderResources(0, 1, &empty);
		configure_buffer(customResources[L"resourcepreviewfresh"]);
	}

	void require_fresh_flags()
	{
		auto *resource = customResources[L"resourcepreviewfresh"].resource;
		require(resource != nullptr, "preview source was not created");
		D3D11_BUFFER_DESC desc{};
		static_cast<ID3D11Buffer *>(resource)->GetDesc(&desc);
		require((desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0,
		        "preview selected flags from a different destination than assignment");
	}
};

void metadata_resource_reads_preserve_lazy_templates()
{
	MetadataFixture fixture;
	auto &keys = make_pool(L"poolkeys", 0.0f);
	keys.index_type = PoolIndexType::FIFO;
	keys.Initialize(2);
	MetadataFixture::configure_buffer(*keys.resource_template);
	keys.GetVariable(1, false, false, true)->fval = 1;
	make_pool(L"poolouter", 0.0f);
	customResources[L"resourcepreviewempty"];
	fixture.execute(L"poolouter[@poolkeys[1]]", L"ref unless_null resourcepreviewempty");
	fixture.execute(L"this", L"ref poolkeys[2]");
	fixture.require_binding();
	fixture.d3d.require_no_errors();
}

void metadata_lazy_indexes_match_assignment()
{
	MetadataFixture fixture;
	make_pool(L"poolinner", 0.0f);
	fixture.prepare_outer(L"ref poolouter[0]");
	fixture.execute(L"poolouter[#poolinner[0]]", L"ref resourcepreviewfresh");
	fixture.require_fresh_flags();
	fixture.execute(L"this", L"ref poolouter[0]");
	fixture.require_binding(&customResources[L"resourcepreviewfresh"]);
	fixture.d3d.require_no_errors();
}

void metadata_resource_identities_survive_acceptance()
{
	MetadataFixture fixture;
	auto *boundary = fixture.d3d.attach_boundary(true);
	auto &keys = make_pool(L"poolkeys", 0.0f);
	keys.index_type = PoolIndexType::FIFO;
	keys.Initialize(2);
	MetadataFixture::configure_buffer(*keys.resource_template);
	keys.GetVariable(1, false, false, true)->fval = 1;
	auto &outer = make_pool(L"poolouter", 0.0f);
	outer.index_type = PoolIndexType::FIFO;
	outer.Initialize(2);
	auto &fresh = customResources[L"resourcepreviewfresh"];
	MetadataFixture::configure_buffer(fresh);
	fresh.bind_flags = D3D11_BIND_SHADER_RESOURCE;
	fixture.execute(L"poolouter[@poolkeys[1]]", L"ref resourcepreviewfresh");
	require(boundary->buffer_creations == 2, "accepted preview created a second GPU identity for its nested resource");
	fixture.execute(L"this", L"ref poolouter[@poolkeys[1]]");
	fixture.require_binding(&fresh);
	auto &self = customResources[L"resourcepreviewself"];
	MetadataFixture::configure_buffer(self);
	self.bind_flags = D3D11_BIND_SHADER_RESOURCE;
	fixture.execute(L"poolouter[@resourcepreviewself]", L"ref resourcepreviewself");
	require(boundary->buffer_creations == 3, "self-indexed source creation changed its GPU identity");
	fixture.execute(L"this", L"ref poolouter[@resourcepreviewself]");
	fixture.require_binding(&self);
	fixture.d3d.require_no_errors();
}

void metadata_fifo_reads_match_allocation_order()
{
	MetadataFixture fixture;
	auto &ids = make_pool(L"poolids", 0.0f);
	ids.index_type = PoolIndexType::FIFO;
	ids.allocate_slot_on_missing = true;
	ids.Initialize(2);
	ids.GetVariable(1, false, false, true)->fval = 0;
	ids.GetVariable(2, false, false, true)->fval = 1;
	fixture.prepare_outer(L"ref poolouter[1]");
	fixture.execute(L"poolouter[$poolids[3]+$poolids[4]]", L"ref resourcepreviewfresh");
	fixture.require_fresh_flags();
	fixture.execute(L"this", L"ref poolouter[1]");
	fixture.require_binding(&customResources[L"resourcepreviewfresh"]);
	fixture.d3d.require_no_errors();
}

void metadata_hot_resources_keep_their_identity()
{
	MetadataFixture fixture;
	auto &key = customResources[L"resourcehotkey"];
	MetadataFixture::configure_buffer(key);
	fixture.execute(L"this", L"ref resourcehotkey");
	Microsoft::WRL::ComPtr<ID3D11Resource> original = key.resource;
	require(original != nullptr, "hot key was not created");
	auto &outer = make_pool(L"poolouter", 0.0f);
	outer.index_type = PoolIndexType::FIFO;
	outer.Initialize(2);
	auto &fresh = customResources[L"resourcepreviewfresh"];
	MetadataFixture::configure_buffer(fresh);
	fresh.bind_flags = D3D11_BIND_SHADER_RESOURCE;
	fixture.execute(L"poolouter[@resourcehotkey]", L"ref resourcepreviewfresh");
	require(key.resource == original.Get(), "metadata adoption destroyed an already-created key resource");
	fixture.execute(L"this", L"ref resourcehotkey");
	fixture.require_binding(&key);
	fixture.d3d.require_no_errors();
}

void metadata_spatial_reads_preserve_cached_ranges()
{
	MetadataFixture fixture;
	auto &key = customResources[L"resourcecachedkey"];
	const float coordinates[] = {64, 2, 3};
	D3D11_BUFFER_DESC desc{};
	desc.ByteWidth = sizeof(coordinates);
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	D3D11_SUBRESOURCE_DATA initial{};
	initial.pSysMem = coordinates;
	Microsoft::WRL::ComPtr<ID3D11Buffer> buffer;
	require(SUCCEEDED(fixture.d3d.device->CreateBuffer(&desc, &initial, &buffer)), "cached key buffer failed");
	key.resource = buffer.Detach();
	key.device = fixture.d3d.device.Get();
	key.substantiated = true;
	key.is_null = false;
	key.format = DXGI_FORMAT_R32_FLOAT;
	key.stride = 4;
	key.buf_size = 12;
	ResourceHandleInfo source_cache;
	const float cached[] = {99, 64, 2, 3};
	source_cache.SetDataCache(cached, sizeof(cached));
	key.handle_info = std::make_unique<ResourceHandleInfo>();
	key.handle_info->InitializeDataCache(12, 4);
	key.handle_info->cached_data = source_cache.cached_data;
	CommandListScope scope;
	CommandListExpression query, coarse_query;
	const std::wstring expression = L"resourcecachedkey->spatialhash(0,1,2,1)";
	require(query.parse(&expression, &config_namespace, &scope), "cached spatial query was rejected");
	const std::wstring coarse = L"resourcecachedkey->spatialhash(0,1,2,2)";
	require(coarse_query.parse(&coarse, &config_namespace, &scope), "coarse cached query was rejected");
	require(BitCastToUint(coarse_query.evaluate(&fixture.d3d.state)) == 0x02001001U,
	        "cached spatial fixture has the wrong key");
	auto &outer = make_pool(L"poolouter", 0.0f);
	outer.index_type = PoolIndexType::FIFO;
	MetadataFixture::configure_buffer(*outer.resource_template);
	outer.Initialize(2);
	// Dropping the cache offset reads (99,64,2); that key must have no SRV support.
	outer.GetResource(BitCastToFloat(0x06340002U), false, false, true);
	CustomResource *correct = outer.GetResource(BitCastToFloat(0x04002003U), false, false, true);
	ResourceCopyOperation learn;
	learn.src.type = ResourceCopyTargetType::CUSTOM_RESOURCE;
	learn.src.SetCustomResource(correct);
	learn.dst.type = ResourceCopyTargetType::THIS_RESOURCE;
	learn.options = ResourceCopyOptions::REFERENCE;
	learn.run(&fixture.d3d.state);
	MetadataFixture::configure_buffer(customResources[L"resourcepreviewfresh"]);
	fixture.execute(L"poolouter[resourcecachedkey->spatialhash(0,1,2,1)]", L"ref resourcepreviewfresh");
	fixture.require_fresh_flags();
	// Unit cells at (64,2,3), packed into the 12/8/12-bit grid.
	require(BitCastToUint(query.evaluate(&fixture.d3d.state)) == 0x04002003U,
	        "metadata adoption lost cached data ownership or its range");
	fixture.execute(L"this", L"ref poolouter[resourcecachedkey->spatialhash(0,1,2,1)]");
	fixture.require_binding(&customResources[L"resourcepreviewfresh"]);
	fixture.d3d.require_no_errors();
}

void metadata_static_resources_remain_pinned_after_proxy_changes()
{
	MetadataFixture fixture;
	auto &pinned = make_pool(L"poolstaticpin", 0.0f);
	pinned.index_type = PoolIndexType::STATIC;
	auto &other = make_pool(L"poolother", 0.0f);
	fixture.prepare_outer(L"ref poolouter[0]");
	customResourcePools[L"poolouter"].Initialize(4);
	CommandListScope scope;
	CommandList commands;
	commands.scope = &scope;
	parse_copy(commands, L"poolouter[#poolstaticpin[0]]", L"ref resourcepreviewfresh");
	require(pinned.SetSourcePool(&other), "static pool proxy was rejected");
	for (const auto &command : commands.commands)
		command->run(&fixture.d3d.state);
	fixture.require_fresh_flags();
	fixture.execute(L"this", L"ref poolouter[0]");
	fixture.require_binding(&customResources[L"resourcepreviewfresh"]);
	fixture.d3d.require_no_errors();
}

void verify_shared_alias(bool expire_on_dynamic_read, bool reverse_operands = false)
{
	MetadataFixture fixture;
	G->frame_no = 10;
	auto *boundary = fixture.d3d.attach_boundary(true);
	auto &pinned = make_pool(L"poolstaticalias", 0.0f);
	pinned.index_type = PoolIndexType::STATIC;
	MetadataFixture::configure_buffer(*pinned.resource_template);
	if (expire_on_dynamic_read)
	{
		pinned.expiration_timeout_frames = 5;
		pinned.Initialize(2);
		pinned.GetResource(0, false, false, true);
	}
	auto &dynamic = make_pool(L"pooldynamicalias", 0.0f);
	require(dynamic.SetSourcePool(&pinned), "dynamic alias was rejected");
	if (expire_on_dynamic_read)
	{
		auto &outer = make_pool(L"poolouter", 0.0f);
		MetadataFixture::configure_buffer(*outer.resource_template);
		outer.GetResource(0, false, false, true)->bind_flags = D3D11_BIND_SHADER_RESOURCE;
		outer.GetResource(1, false, false, true)->bind_flags = D3D11_BIND_UNORDERED_ACCESS;
		MetadataFixture::configure_buffer(customResources[L"resourcepreviewfresh"]);
	}
	else
		fixture.prepare_outer(L"ref poolouter[1]");
	CommandListScope scope;
	CommandList commands;
	commands.scope = &scope;
	parse_copy(commands,
	           reverse_operands ? L"poolouter[!(@pooldynamicalias[0] - @poolstaticalias[0])]"
	                            : L"poolouter[!(@poolstaticalias[0] - @pooldynamicalias[0])]",
	           L"ref resourcepreviewfresh");
	G->frame_no = expire_on_dynamic_read ? 17 : 10;
	for (const auto &command : commands.commands)
		command->run(&fixture.d3d.state);
	require(boundary->buffer_creations == (expire_on_dynamic_read ? 2U : 3U),
	        "aliases created separate provisional GPU resources for one slot");
	auto &fresh = customResources[L"resourcepreviewfresh"];
	if (expire_on_dynamic_read)
	{
		auto &outer = customResourcePools[L"poolouter"];
		const bool slot0 = outer.GetResource(0, false, false, false)->resource == fresh.resource;
		const bool slot1 = outer.GetResource(1, false, false, false)->resource == fresh.resource;
		require(fresh.resource != nullptr && slot0 != slot1, "expiring alias copy did not write one destination");
		D3D11_BUFFER_DESC desc{};
		static_cast<ID3D11Buffer *>(fresh.resource)->GetDesc(&desc);
		require(desc.BindFlags == static_cast<UINT>(slot0 ? D3D11_BIND_SHADER_RESOURCE : D3D11_BIND_UNORDERED_ACCESS),
		        "expiring alias preview omitted its actual destination's binding capability");
		if (slot1)
		{
			fixture.current.type = ResourceCopyTargetType::UNORDERED_ACCESS_VIEW;
			fixture.current.shader_type = L'c';
			fixture.execute(L"this", L"ref poolouter[1]");
			Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> view;
			fixture.d3d.context->CSGetUnorderedAccessViews(0, 1, &view);
			require_view_resource(view.Get(), fresh.resource);
			require(read_buffer(fixture.d3d, fresh.resource) == std::vector<float>({11, 13, 17, 19}),
			        "expiring alias UAV exposed the wrong data");
		}
		else
		{
			fixture.execute(L"this", L"ref poolouter[0]");
			fixture.require_binding(&fresh);
		}
	}
	else
	{
		fixture.require_fresh_flags();
		fixture.execute(L"this", L"ref poolouter[1]");
		fixture.require_binding(&fresh);
	}
	fixture.d3d.require_no_errors();
}

void metadata_static_and_dynamic_aliases_share_one_resource()
{
	verify_shared_alias(false);
}

void metadata_aliases_preserve_expiration_order()
{
	for (bool reverse : {false, true})
		verify_shared_alias(true, reverse);
}

void verify_destination_key_after_source_lookup(bool spatial)
{
	MetadataFixture fixture;
	auto &pool = make_pool(L"poolkeycommit", 0.0f);
	pool.index_type = spatial ? PoolIndexType::SPATIAL : PoolIndexType::FIFO;
	pool.spatial_radius = 1;
	pool.allocate_slot_on_missing = !spatial;
	pool.Initialize(1);
	const float source = spatial ? BitCastToFloat(0x04000000U) : 1.0f;
	const float destination = spatial ? BitCastToFloat(0x04100000U) : 2.0f;
	const float probe = spatial ? BitCastToFloat(0x04200000U) : 2.0f;
	command_list_globals.emplace(L"$s", CommandListVariable(L"$s", source, VariableFlags::NONE));
	command_list_globals.emplace(L"$d", CommandListVariable(L"$d", destination, VariableFlags::NONE));
	command_list_globals.emplace(L"$e", CommandListVariable(L"$e", probe, VariableFlags::NONE));
	auto &seed = customResources[L"resourcekeyseed"];
	MetadataFixture::configure_buffer(seed);
	seed.bind_flags = D3D11_BIND_SHADER_RESOURCE;
	fixture.execute(L"poolkeycommit[$s]", L"ref resourcekeyseed");
	fixture.execute(L"this", L"ref poolkeycommit[$s]");
	fixture.require_binding(&seed);
	fixture.execute(L"poolkeycommit[$d]", L"ref poolkeycommit[$s]");
	pool.allocate_slot_on_missing = false;
	fixture.execute(L"this", L"ref poolkeycommit[$e]");
	fixture.require_binding(&seed);
	fixture.d3d.require_no_errors();
}

void spatial_copy_keeps_its_destination_key()
{
	verify_destination_key_after_source_lookup(true);
}

void fifo_copy_keeps_its_destination_key()
{
	verify_destination_key_after_source_lookup(false);
}

void metadata_expiration_matches_same_frame_reset()
{
	MetadataFixture fixture;
	auto &ids = make_pool(L"poolids", 0.0f);
	ids.expiration_timeout_frames = 5;
	ids.Initialize(2);
	G->frame_no = 100;
	ids.GetVariable(0, false, false, true)->fval = 1;
	ids.ResetPool(false);
	fixture.prepare_outer(L"ref poolouter[1]");
	fixture.execute(L"poolouter[$poolids[0]]", L"ref resourcepreviewfresh");
	fixture.require_fresh_flags();
	fixture.execute(L"this", L"ref poolouter[1]");
	fixture.require_binding(&customResources[L"resourcepreviewfresh"]);
	fixture.d3d.require_no_errors();
}

void verify_static_variable_metadata(bool reverse_operands)
{
	MetadataFixture fixture;
	G->frame_no = 10;
	auto &pinned = make_pool(L"poolstaticvars", 0.0f);
	pinned.index_type = PoolIndexType::STATIC;
	pinned.expiration_timeout_frames = 5;
	pinned.Initialize(2);
	pinned.GetVariable(0, false, false, true)->fval = 1.0f;
	auto &dynamic = make_pool(L"pooldynamicvars", 0.0f);
	require(dynamic.SetSourcePool(&pinned), "variable alias was rejected");
	auto &outer = make_pool(L"poolouter", 0.0f);
	MetadataFixture::configure_buffer(*outer.resource_template);
	outer.GetResource(0, false, false, true)->bind_flags = D3D11_BIND_SHADER_RESOURCE;
	outer.GetResource(1, false, false, true)->bind_flags = D3D11_BIND_UNORDERED_ACCESS;
	MetadataFixture::configure_buffer(customResources[L"resourcepreviewfresh"]);
	CommandListScope scope;
	CommandList commands;
	commands.scope = &scope;
	parse_copy(commands,
	           reverse_operands ? L"poolouter[$poolstaticvars[0] + $pooldynamicvars[0]]"
	                            : L"poolouter[$pooldynamicvars[0] + $poolstaticvars[0]]",
	           L"ref resourcepreviewfresh");
	G->frame_no = 17;
	for (const auto &command : commands.commands)
		command->run(&fixture.d3d.state);
	auto *fresh = customResources[L"resourcepreviewfresh"].resource;
	const bool slot0 = outer.GetResource(0, false, false, false)->resource == fresh;
	const bool slot1 = outer.GetResource(1, false, false, false)->resource == fresh;
	require(fresh != nullptr && slot0 != slot1, "ordinary variable reads did not select one destination");
	D3D11_BUFFER_DESC desc{};
	static_cast<ID3D11Buffer *>(fresh)->GetDesc(&desc);
	require(desc.BindFlags == static_cast<UINT>(slot0 ? D3D11_BIND_SHADER_RESOURCE : D3D11_BIND_UNORDERED_ACCESS),
	        "STATIC variable metadata read stale live state instead of the shared expired preview");
	fixture.d3d.require_no_errors();
}

void static_variable_metadata_matches_expiring_dynamic_aliases()
{
	for (bool reverse : {false, true})
		verify_static_variable_metadata(reverse);
	MetadataFixture fixture;
	auto &pinned = make_pool(L"poolpinnedvars", 0.0f);
	pinned.index_type = PoolIndexType::STATIC;
	pinned.GetVariable(0, false, false, true)->fval = 1.0f;
	auto &other = make_pool(L"poolothervars", 0.0f);
	auto &outer = make_pool(L"poolouter", 0.0f);
	MetadataFixture::configure_buffer(*outer.resource_template);
	outer.GetResource(0, false, false, true)->bind_flags = D3D11_BIND_UNORDERED_ACCESS;
	outer.GetResource(1, false, false, true)->bind_flags = D3D11_BIND_SHADER_RESOURCE;
	MetadataFixture::configure_buffer(customResources[L"resourcepreviewfresh"]);
	CommandListScope scope;
	CommandList commands;
	commands.scope = &scope;
	parse_copy(commands, L"poolouter[$poolpinnedvars[0]]", L"ref resourcepreviewfresh");
	require(pinned.SetSourcePool(&other), "STATIC variable proxy change rejected");
	for (const auto &command : commands.commands)
		command->run(&fixture.d3d.state);
	fixture.execute(L"this", L"ref poolouter[1]");
	fixture.require_binding(&customResources[L"resourcepreviewfresh"]);
	fixture.d3d.require_no_errors();
}

void scalar_variables_keep_precedence_over_pool_names()
{
	ConfigFixture resources;
	make_pool(L"poolfoo", 2.0f);
	command_list_globals.emplace(L"$poolfoo", CommandListVariable(L"$poolfoo", 7.0f, VariableFlags::NONE));
	CommandListVariable local(L"$poolfoo", 11.0f, VariableFlags::NONE);
	CommandListScope scope;
	scope.emplace_front();
	scope.front().emplace(L"$poolfoo", &local);
	CommandListState state;
	CommandListExpression local_expression, global_expression, indexed_expression;
	const std::wstring plain = L"$poolfoo", indexed = L"$poolfoo[0]";
	require(local_expression.parse(&plain, &config_namespace, &scope), "local pool-prefixed scalar was rejected");
	require(local_expression.evaluate(&state) == 11.0f, "pool name shadowed a local scalar");
	scope.clear();
	require(global_expression.parse(&plain, &config_namespace, &scope), "global pool-prefixed scalar was rejected");
	require(global_expression.evaluate(&state) == 7.0f, "pool name shadowed a global scalar");
	require(indexed_expression.parse(&indexed, &config_namespace, &scope), "indexed pool variable was rejected");
	require(indexed_expression.evaluate(&state) == 2.0f, "indexed pool variable lost precedence");
}

void this_references_reuse_views_until_the_kind_changes()
{
	D3DFixture fixture;
	BufferViewFixture input(fixture);
	CustomResource source;
	auto *boundary = fixture.attach_boundary();
	ResourceCopyTarget current;
	current.type = ResourceCopyTargetType::SHADER_RESOURCE;
	current.shader_type = L'p';
	fixture.state.this_target = &current;
	ResourceCopyOperation operation;
	operation.options = ResourceCopyOptions::REFERENCE;
	operation.src.type = ResourceCopyTargetType::CUSTOM_RESOURCE;
	operation.src.SetCustomResource(&source);
	operation.dst.type = ResourceCopyTargetType::THIS_RESOURCE;
	for (int i = 0; i < 3; ++i)
		operation.CopyResourceToResource(&fixture.state, input.buffer.Get(), nullptr, 4, 0, DXGI_FORMAT_R32_FLOAT, 32);
	require_buffer_view(fixture, input.buffer.Get(), DXGI_FORMAT_R32_FLOAT, 0, 8);
	require(boundary->view_creations == 1, "stable this references recreated a matching view");
	fixture.context->ClearState();
	current.type = ResourceCopyTargetType::UNORDERED_ACCESS_VIEW;
	current.shader_type = L'c';
	operation.CopyResourceToResource(&fixture.state, input.buffer.Get(), nullptr, 4, 0, DXGI_FORMAT_R32_FLOAT, 32);
	auto bound = bound_view(fixture, ResourceCopyTargetType::UNORDERED_ACCESS_VIEW);
	require_view_resource(bound.Get(), input.buffer.Get());
	Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> uav;
	require(SUCCEEDED(bound.As(&uav)), "this reference retained the prior wrong-kind view");
	require(boundary->view_creations == 2, "this kind change did not create exactly one required replacement view");
	fixture.state.this_target = nullptr;
	fixture.require_no_errors();
}

void zero_frame_updates_preserve_reload_measurements()
{
	D3DFixture fixture;
	ConfigFixture resources;
	SettingsConfigFixture files;
	ProfilingFixture profiling;
	std::ofstream(files.config) << "[Constants]\nglobal $initialized = 0\n$initialized = 7\n";
	for (auto mode : {Profiling::Mode::SUMMARY, Profiling::Mode::TOP_COMMAND_LISTS, Profiling::Mode::TOP_COMMANDS})
	{
		Profiling::mode = mode;
		LoadConfigFile();
		RunLinkedCommandList initialization(&G->constants_command_list);
		initialization.run(&fixture.state);
		require(command_list_globals.at(L"$initialized").fval == 7.0f, "reload initialization did not execute");
		Profiling::resource_full_copies = 3;
		Profiling::update_txt();
		require(Profiling::resource_full_copies == 3, "zero-frame overlay update discarded resource measurements");
		if (mode == Profiling::Mode::TOP_COMMANDS)
		{
			require(command_lists_cmd_profiling.size() == 1,
			        "zero-frame overlay update discarded initialized command registrations");
			require(G->constants_command_list.commands.at(0)->pre_executions == 1,
			        "zero-frame overlay update discarded active command measurements");
		}
		else
			require(G->constants_command_list.executions == 1,
			        "zero-frame overlay update discarded active list measurements");
	}
}

void benchmark_command_lists(int samples)
{
	HackerContext context(nullptr, nullptr);
	CommandListState state;
	state.mHackerContext = &context;
	auto inserted =
	    command_list_globals.emplace(L"$benchmark", CommandListVariable(L"$benchmark", 0.0f, VariableFlags::NONE));
	auto &value = inserted.first->second;
	std::array<CommandList, 64> lists;
	std::vector<RunLinkedCommandList> runners;
	for (auto &list : lists)
	{
		auto assignment = std::make_shared<VariableAssignment>();
		assignment->var = &value;
		const std::wstring expression = L"$benchmark + 1";
		require(assignment->expression.parse(&expression, &config_namespace, nullptr), "benchmark expression rejected");
		list.commands.push_back(assignment);
		runners.emplace_back(&list);
	}
	constexpr int iterations = 500000;
	std::cout << "mode,sample,iterations,ns_per_run,registered_lists,registered_commands,value\n";
	for (const auto selected_mode : {Profiling::Mode::NONE, Profiling::Mode::SUMMARY,
	                                 Profiling::Mode::TOP_COMMAND_LISTS, Profiling::Mode::TOP_COMMANDS})
	{
		Profiling::mode = selected_mode;
		for (int sample = 0; sample < samples; ++sample)
		{
			Profiling::clear();
			value.fval = 0;
			const auto begin = std::chrono::steady_clock::now();
			for (int i = 0; i < iterations; ++i)
				runners[static_cast<size_t>(i) % runners.size()].run(&state);
			const auto elapsed = std::chrono::steady_clock::now() - begin;
			std::cout << static_cast<int>(selected_mode) << ',' << sample << ',' << iterations << ','
			          << std::chrono::duration<double, std::nano>(elapsed).count() / iterations << ','
			          << command_lists_profiling.size() << ',' << command_lists_cmd_profiling.size() << ','
			          << value.fval << '\n';
		}
	}
	Profiling::mode = Profiling::Mode::NONE;
	Profiling::clear();
}

void benchmark_resource_views(int samples)
{
	D3DFixture fixture(false);
	auto *boundary = fixture.attach_boundary();
	std::array<Microsoft::WRL::ComPtr<ID3D11Buffer>, 32> buffers;
	std::array<Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>, 32> views;
	D3D11_BUFFER_DESC desc{};
	desc.ByteWidth = 64;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	D3D11_SHADER_RESOURCE_VIEW_DESC view_desc{};
	view_desc.Format = DXGI_FORMAT_R32_FLOAT;
	view_desc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
	view_desc.Buffer.NumElements = 16;
	for (size_t i = 0; i < buffers.size(); ++i)
	{
		require(SUCCEEDED(fixture.device->CreateBuffer(&desc, nullptr, &buffers[i])), "benchmark buffer failed");
		require(SUCCEEDED(fixture.device->CreateShaderResourceView(buffers[i].Get(), &view_desc, &views[i])),
		        "benchmark source view failed");
	}
	CustomResource source;
	constexpr int iterations = 10000;
	std::cout << "workload,mode,sample,iterations,ns_per_run,create_calls,bound_resource_matches\n";
	for (const auto selected_mode : {Profiling::Mode::NONE, Profiling::Mode::SUMMARY})
	{
		Profiling::mode = selected_mode;
		for (const size_t resources : {size_t{1}, size_t{32}})
		{
			for (int sample = 0; sample < samples; ++sample)
			{
				ResourceCopyOperation operation;
				operation.options = ResourceCopyOptions::REFERENCE;
				operation.src.type = ResourceCopyTargetType::CUSTOM_RESOURCE;
				operation.src.SetCustomResource(&source);
				operation.dst.type = ResourceCopyTargetType::SHADER_RESOURCE;
				operation.dst.shader_type = L'p';
				operation.dst.slot = 0;
				boundary->view_creations = 0;
				Profiling::clear();
				const auto begin = std::chrono::steady_clock::now();
				for (int i = 0; i < iterations; ++i)
				{
					const size_t index = static_cast<size_t>(i) % resources;
					operation.CopyResourceToResource(&fixture.state, buffers[index].Get(), views[index].Get(), 4, 0,
					                                 DXGI_FORMAT_R32_FLOAT, 64);
				}
				const auto elapsed = std::chrono::steady_clock::now() - begin;
				Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> bound;
				fixture.context->PSGetShaderResources(0, 1, &bound);
				Microsoft::WRL::ComPtr<ID3D11Resource> bound_resource;
				if (bound)
					bound->GetResource(&bound_resource);
				const auto last = static_cast<size_t>(iterations - 1) % resources;
				std::cout << (resources == 1 ? "stable" : "churn") << ',' << static_cast<int>(selected_mode) << ','
				          << sample << ',' << iterations << ','
				          << std::chrono::duration<double, std::nano>(elapsed).count() / iterations << ','
				          << boundary->view_creations << ',' << (bound_resource.Get() == buffers[last].Get()) << '\n';
			}
		}
	}
	Profiling::mode = Profiling::Mode::NONE;
	Profiling::clear();
}

void save_om_state_preserves_fl11_1_uavs()
{
	D3DFixture fixture(true, D3D_FEATURE_LEVEL_11_1);

	D3D11_TEXTURE2D_DESC tex_desc = {};
	tex_desc.Width = 4;
	tex_desc.Height = 4;
	tex_desc.MipLevels = 1;
	tex_desc.ArraySize = 1;
	tex_desc.Format = DXGI_FORMAT_R32_UINT;
	tex_desc.SampleDesc.Count = 1;
	tex_desc.Usage = D3D11_USAGE_DEFAULT;
	tex_desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
	Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
	require(SUCCEEDED(fixture.device->CreateTexture2D(&tex_desc, nullptr, &texture)), "could not create UAV texture");

	Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> uav;
	require(SUCCEEDED(fixture.device->CreateUnorderedAccessView(texture.Get(), nullptr, &uav)), "could not create UAV");

	const UINT keep_count = static_cast<UINT>(-1);
	ID3D11UnorderedAccessView *const bound_uav = uav.Get();
	fixture.context->OMSetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 10, 1, &bound_uav, &keep_count);

	OMState saved = {};
	save_om_state(fixture.context.Get(), &saved);
	require(saved.UAVStartSlot == 0 && saved.NumUAVs == D3D11_1_UAV_SLOT_COUNT,
	        "save_om_state did not capture 64 FL 11.1 UAV slots");
	require(saved.uavs[10] == uav.Get(), "save_om_state missed UAV bound at slot 10");

	fixture.context->ClearState();
	Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> cleared;
	fixture.context->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 10, 1, &cleared);
	require(cleared == nullptr, "ClearState did not unbind UAV slot 10");

	restore_om_state(fixture.context.Get(), &saved);
	Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> restored;
	fixture.context->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 10, 1, &restored);
	require(restored.Get() == uav.Get(), "restore_om_state did not restore UAV at slot 10");

	fixture.require_no_errors();
}

void verifies_feature_level_policy_modes_and_step_down()
{
	const D3D_FEATURE_LEVEL downlevel[] = {D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
	const auto rejected = EvaluateFeatureLevelPolicy(0, downlevel, 2);
	require(rejected.Rejected() && rejected.decision == FeatureLevelDecision::RejectAllDownlevel,
	        "mode 0 did not reject all-downlevel requests");
	const auto allowed = EvaluateFeatureLevelPolicy(1, downlevel, 2);
	require(!allowed.Rejected() && allowed.Levels() == downlevel && allowed.Count() == 2,
	        "mode 1 altered caller feature levels");
	const auto forced = EvaluateFeatureLevelPolicy(2, downlevel, 2);
	require(forced.decision == FeatureLevelDecision::ForcedTo11_0 && forced.Count() == 1 &&
	            forced.Levels()[0] == D3D_FEATURE_LEVEL_11_0,
	        "mode 2 did not upgrade downlevel requests to 11.0");
	const D3D_FEATURE_LEVEL mixed[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_10_0};
	const auto filtered0 = EvaluateFeatureLevelPolicy(0, mixed, 2);
	require(filtered0.Count() == 1 && filtered0.Levels()[0] == D3D_FEATURE_LEVEL_11_1,
	        "mode 0 mixed filtering changed");
	const auto filtered2 = EvaluateFeatureLevelPolicy(2, mixed, 2);
	require(filtered2.Count() == 2 && filtered2.Levels()[0] == D3D_FEATURE_LEVEL_11_1 &&
	            filtered2.Levels()[1] == D3D_FEATURE_LEVEL_11_0,
	        "mode 2 mixed filtering did not append 11.0 fallback");
	const D3D_FEATURE_LEVEL higher[] = {static_cast<D3D_FEATURE_LEVEL>(0xf000), D3D_FEATURE_LEVEL_11_1,
	                                    D3D_FEATURE_LEVEL_11_0};
	std::vector<D3D_FEATURE_LEVEL> retry;
	require(BuildNextMode2RetryLevels(higher, 3, retry) && retry.size() == 2 && retry[0] == D3D_FEATURE_LEVEL_11_1 &&
	            retry[1] == D3D_FEATURE_LEVEL_11_0,
	        "mode 2 step-down did not preserve intermediate 11.1 level");
	require(BuildNextMode2RetryLevels(retry.data(), static_cast<UINT>(retry.size()), retry) && retry.size() == 1 &&
	            retry[0] == D3D_FEATURE_LEVEL_11_0,
	        "mode 2 step-down did not reach 11.0");
	require(!BuildNextMode2RetryLevels(retry.data(), static_cast<UINT>(retry.size()), retry),
	        "mode 2 step-down continued past 11.0");
}

void verifies_swap_chain_frame_coordinator_invariants()
{
	struct FakePresentAdapter
	{
		uint32_t thread_id = 1;
		void *thread_outer = nullptr;
		bool quirk = true;
		bool quirk_during_present = false;
		HRESULT result = S_OK;
		int pre_count = 0;
		int post_count = 0;
		int result_count = 0;
		SwapChainFrameCoordinatorCore *core = nullptr;
		SwapChainFrameState *forward_state = nullptr;

		uint32_t CurrentThreadId() const noexcept
		{
			return thread_id;
		}
		void *GetThreadOuterChain() const noexcept
		{
			return thread_outer;
		}
		bool SetThreadOuterChain(void *chain) noexcept
		{
			thread_outer = chain;
			return true;
		}
		bool GetHookingQuirkProtection() const noexcept
		{
			return quirk;
		}
		void SetHookingQuirkProtection(bool value) noexcept
		{
			quirk = value;
		}
		void RunPrePresent()
		{
			++pre_count;
		}
		void RunPostPresent()
		{
			++post_count;
		}
		void OnPresentResult(HRESULT)
		{
			++result_count;
		}
		HRESULT InvokePresent()
		{
			quirk_during_present = quirk;
			if (core && forward_state)
			{
				SwapChainFrameState *target = forward_state;
				forward_state = nullptr;
				core->ExecuteDirectPresent(*target, false, *this);
			}
			return result;
		}
	};

	SwapChainFrameCoordinatorCore core;
	SwapChainFrameState primary_state;
	SwapChainFrameState secondary_state;
	int primary_tag = 0;
	int secondary_tag = 0;
	require(core.RegisterChain(&primary_tag, primary_state, true), "primary chain claim failed");
	require(!core.RegisterChain(&secondary_tag, secondary_state, true), "secondary chain stole primary ownership");

	FakePresentAdapter adapter;
	adapter.quirk = true;
	adapter.result = E_FAIL;
	adapter.core = &core;
	adapter.forward_state = &primary_state;
	require(core.ExecuteOuterPresent(&primary_tag, primary_state, false, adapter) == E_FAIL,
	        "outer Present did not propagate failure HRESULT");
	require(adapter.pre_count == 1 && adapter.post_count == 1 && adapter.result_count == 2 &&
	            adapter.quirk_during_present && adapter.quirk,
	        "outer Present lost failure post-commands, forwarding suppression, or quirk preservation");

	adapter.core = nullptr;
	adapter.result = S_OK;
	adapter.thread_id = 2;
	core.ExecuteOuterPresent(&primary_tag, primary_state, false, adapter);
	require(adapter.pre_count == 1 && adapter.post_count == 1, "foreign thread advanced primary frame");

	// A rejected secondary call on helper thread 4 must not advance the frame or
	// pin the secondary chain's thread affinity before it actually acquires
	// ownership.
	SwapChainFrameState deferred_takeover_state;
	int deferred_takeover_tag = 0;
	require(!core.RegisterChain(&deferred_takeover_tag, deferred_takeover_state, true),
	        "deferred takeover chain stole primary ownership");
	adapter.thread_id = 4;
	core.ExecuteOuterPresent(&secondary_tag, secondary_state, false, adapter);
	require(adapter.pre_count == 1 && adapter.post_count == 1 && secondary_state.FrameThreadId() == 0,
	        "rejected secondary chain advanced primary frame or pinned thread affinity");
	core.ExecuteOuterPresent(&deferred_takeover_tag, deferred_takeover_state, false, adapter);
	require(adapter.pre_count == 1 && adapter.post_count == 1 && deferred_takeover_state.FrameThreadId() == 0,
	        "rejected secondary chain pinned affinity on helper thread");

	core.RetireChain(&primary_tag);

	// A chain whose frame thread is already established (e.g. T1) must not claim
	// ownership when rejected on a different thread (T2), leaving replacement
	// chains free to acquire ownership.
	SwapChainFrameCoordinatorCore::RecordFrameThread(secondary_state, 1);
	adapter.thread_id = 2;
	core.ExecuteOuterPresent(&secondary_tag, secondary_state, false, adapter);
	require(adapter.pre_count == 1 && adapter.post_count == 1 && core.PrimaryOwner() == nullptr,
	        "thread-rejected secondary chain claimed primary ownership");

	// The previously rejected secondary chain (rejected on helper thread 4) must
	// cleanly acquire ownership on its actual render thread (thread 5).
	adapter.thread_id = 5;
	core.ExecuteOuterPresent(&deferred_takeover_tag, deferred_takeover_state, false, adapter);
	require(adapter.pre_count == 2 && adapter.post_count == 2 && core.PrimaryOwner() == &deferred_takeover_tag &&
	            deferred_takeover_state.FrameThreadId() == 5,
	        "previously rejected secondary chain could not take over on a different render thread");
	core.RetireChain(&deferred_takeover_tag);

	SwapChainFrameState replacement_state;
	int replacement_tag = 0;
	require(core.RegisterChain(&replacement_tag, replacement_state, true),
	        "replacement chain could not claim ownership after deferred takeover retirement");
	adapter.thread_id = 3;
	core.ExecuteOuterPresent(&replacement_tag, replacement_state, false, adapter);
	require(adapter.pre_count == 3 && adapter.post_count == 3,
	        "replacement chain did not advance frame after primary retirement");

	core.RetireChain(&replacement_tag);
	adapter.thread_id = 1;
	core.ExecuteOuterPresent(&secondary_tag, secondary_state, false, adapter);
	require(adapter.pre_count == 4 && adapter.post_count == 4,
	        "secondary chain did not acquire ownership on its established frame thread");

	// When TLS is unavailable (SetThreadOuterChain returns false), the first
	// outer Present must still run primary frame actions while both same-chain
	// and cross-chain nested outer/direct Presents on the same thread remain
	// suppressed.
	struct NoTlsPresentAdapter : FakePresentAdapter
	{
		void *forward_outer_chain = nullptr;
		SwapChainFrameState *forward_outer_state = nullptr;

		bool SetThreadOuterChain(void *) noexcept
		{
			return false;
		}
		HRESULT InvokePresent()
		{
			quirk_during_present = quirk;
			if (core && forward_outer_chain && forward_outer_state)
			{
				void *outer_chain = forward_outer_chain;
				SwapChainFrameState *outer_state = forward_outer_state;
				forward_outer_chain = nullptr;
				forward_outer_state = nullptr;
				core->ExecuteOuterPresent(outer_chain, *outer_state, false, *this);
			}
			else if (core && forward_state)
			{
				SwapChainFrameState *target = forward_state;
				forward_state = nullptr;
				core->ExecuteDirectPresent(*target, false, *this);
			}
			return result;
		}
	};

	SwapChainFrameState cross_state;
	int cross_tag = 0;
	require(!core.RegisterChain(&cross_tag, cross_state, true), "cross chain stole primary ownership");

	{
		NoTlsPresentAdapter cross_outer_adapter;
		cross_outer_adapter.thread_id = 1;
		cross_outer_adapter.core = &core;
		cross_outer_adapter.forward_outer_chain = &secondary_tag;
		cross_outer_adapter.forward_outer_state = &secondary_state;
		core.ExecuteOuterPresent(&cross_tag, cross_state, false, cross_outer_adapter);
		require(cross_outer_adapter.pre_count == 0 && cross_outer_adapter.post_count == 0 &&
		            cross_outer_adapter.result_count == 2,
		        "TLS-unavailable fallback failed to suppress cross-chain nested outer Present on primary chain");
	}
	{
		NoTlsPresentAdapter cross_direct_adapter;
		cross_direct_adapter.thread_id = 1;
		cross_direct_adapter.core = &core;
		cross_direct_adapter.forward_state = &secondary_state;
		core.ExecuteOuterPresent(&cross_tag, cross_state, false, cross_direct_adapter);
		require(cross_direct_adapter.pre_count == 0 && cross_direct_adapter.post_count == 0 &&
		            cross_direct_adapter.result_count == 2,
		        "TLS-unavailable fallback failed to suppress cross-chain nested direct Present on primary chain");
	}
	{
		NoTlsPresentAdapter no_tls_adapter;
		no_tls_adapter.thread_id = 1;
		no_tls_adapter.core = &core;
		no_tls_adapter.forward_state = &secondary_state;
		core.ExecuteOuterPresent(&secondary_tag, secondary_state, false, no_tls_adapter);
		require(no_tls_adapter.pre_count == 1 && no_tls_adapter.post_count == 1 && no_tls_adapter.result_count == 2,
		        "TLS-unavailable fallback failed to preserve primary frame actions or suppress direct Present");
	}

	// Even when SetThreadOuterChain reports true without publishing to OS TLS
	// (so a fresh nested adapter still reads nullptr), ScopedOuterFrame must
	// detect the unpublished marker and engage the per-thread fallback.
	struct UnpublishedTlsAdapter : FakePresentAdapter
	{
		void *forward_outer_chain = nullptr;
		SwapChainFrameState *forward_outer_state = nullptr;
		int *shared_pre_count = nullptr;
		int *shared_post_count = nullptr;
		int *shared_result_count = nullptr;

		void *GetThreadOuterChain() const noexcept
		{
			return nullptr;
		}
		bool SetThreadOuterChain(void *) noexcept
		{
			return true;
		}
		void RunPrePresent()
		{
			++pre_count;
			if (shared_pre_count)
				++(*shared_pre_count);
		}
		void RunPostPresent()
		{
			++post_count;
			if (shared_post_count)
				++(*shared_post_count);
		}
		void OnPresentResult(HRESULT)
		{
			++result_count;
			if (shared_result_count)
				++(*shared_result_count);
		}
		HRESULT InvokePresent()
		{
			if (core && forward_outer_chain && forward_outer_state)
			{
				UnpublishedTlsAdapter nested_adapter;
				nested_adapter.thread_id = thread_id;
				nested_adapter.shared_pre_count = shared_pre_count;
				nested_adapter.shared_post_count = shared_post_count;
				nested_adapter.shared_result_count = shared_result_count;
				core->ExecuteOuterPresent(forward_outer_chain, *forward_outer_state, false, nested_adapter);
			}
			else if (core && forward_state)
			{
				UnpublishedTlsAdapter nested_adapter;
				nested_adapter.thread_id = thread_id;
				nested_adapter.shared_pre_count = shared_pre_count;
				nested_adapter.shared_post_count = shared_post_count;
				nested_adapter.shared_result_count = shared_result_count;
				core->ExecuteDirectPresent(*forward_state, false, nested_adapter);
			}
			return result;
		}
	};
	{
		int pre = 0;
		int post = 0;
		int results = 0;
		UnpublishedTlsAdapter outer_adapter;
		outer_adapter.thread_id = 1;
		outer_adapter.core = &core;
		outer_adapter.forward_outer_chain = &secondary_tag;
		outer_adapter.forward_outer_state = &secondary_state;
		outer_adapter.shared_pre_count = &pre;
		outer_adapter.shared_post_count = &post;
		outer_adapter.shared_result_count = &results;
		core.ExecuteOuterPresent(&cross_tag, cross_state, false, outer_adapter);
		require(pre == 0 && post == 0 && results == 2,
		        "unpublished TLS marker failed to suppress cross-chain nested outer Present on a fresh adapter");
	}
	{
		int pre = 0;
		int post = 0;
		int results = 0;
		UnpublishedTlsAdapter outer_adapter;
		outer_adapter.thread_id = 1;
		outer_adapter.core = &core;
		outer_adapter.forward_state = &secondary_state;
		outer_adapter.shared_pre_count = &pre;
		outer_adapter.shared_post_count = &post;
		outer_adapter.shared_result_count = &results;
		core.ExecuteOuterPresent(&cross_tag, cross_state, false, outer_adapter);
		require(pre == 0 && post == 0 && results == 2,
		        "unpublished TLS marker failed to suppress cross-chain nested direct Present on a fresh adapter");
	}
}

struct MockComIface;

struct MockComBaseVtbl
{
	HRESULT(STDMETHODCALLTYPE *Add)(MockComIface *This, int a, int b, int *out);
	void(STDMETHODCALLTYPE *Touch)(MockComIface *This, int delta);
};

struct MockComDerivedVtbl
{
	HRESULT(STDMETHODCALLTYPE *Add)(MockComIface *This, int a, int b, int *out);
	void(STDMETHODCALLTYPE *Touch)(MockComIface *This, int delta);
	HRESULT(STDMETHODCALLTYPE *Extra)(MockComIface *This, int value);
};

struct MockComIface
{
	const MockComDerivedVtbl *lpVtbl;
	int tag;
	int touched;
};

struct MockComTrampoline
{
	const MockComDerivedVtbl *lpVtbl;
	MockComIface *orig_this;
	MockComIface *hacker_this;
};

HookedInterfaceMap mock_hook_map;
MockComDerivedVtbl mock_orig_vtable{};

MockComIface *mock_lookup_iface(MockComIface *orig)
{
	return static_cast<MockComIface *>(mock_hook_map.Lookup(orig));
}

HRESULT STDMETHODCALLTYPE mock_orig_add(MockComIface *This, int a, int b, int *out)
{
	*out = This->tag + a + b;
	return S_OK;
}

void STDMETHODCALLTYPE mock_orig_touch(MockComIface *This, int delta)
{
	This->touched += delta;
}

HRESULT STDMETHODCALLTYPE mock_orig_extra(MockComIface *This, int value)
{
	return This->tag == value ? S_OK : S_FALSE;
}

HRESULT STDMETHODCALLTYPE mock_wrapper_add(MockComIface *This, int a, int b, int *out)
{
	*out = This->tag + (a + b) * 10;
	return S_OK;
}

void STDMETHODCALLTYPE mock_wrapper_touch(MockComIface *This, int delta)
{
	This->touched += delta * 100;
}

HRESULT STDMETHODCALLTYPE mock_wrapper_extra(MockComIface *This, int value)
{
	return This->tag + value == 100 ? S_OK : E_FAIL;
}

struct FakeHookMgr
{
	SIZE_T next_id = 1;
	size_t fail_on_call = 0;
	size_t hook_calls = 0;
	size_t unhook_calls = 0;
	std::vector<SIZE_T> active_ids;

	DWORD Hook(SIZE_T *hook_id, LPVOID *orig_slot, LPVOID target, LPVOID)
	{
		++hook_calls;
		if (fail_on_call != 0 && hook_calls == fail_on_call)
			return ERROR_ACCESS_DENIED;
		*hook_id = next_id++;
		*orig_slot = target;
		active_ids.push_back(*hook_id);
		return ERROR_SUCCESS;
	}

	DWORD Unhook(SIZE_T hook_id)
	{
		++unhook_calls;
		active_ids.erase(std::remove(active_ids.begin(), active_ids.end(), hook_id), active_ids.end());
		return ERROR_SUCCESS;
	}
};

void verifies_vtable_hook_helper_thunks_and_map()
{
	// Verify HookedInterfaceMap inline storage, overwrite, >16 overflow, and multi-alias erase.
	{
		HookedInterfaceMap map;
		int keys[24]{};
		int wrapper_a = 1;
		int wrapper_b = 2;
		for (int i = 0; i < 20; ++i)
			map.Insert(&keys[i], i % 2 == 0 ? &wrapper_a : &wrapper_b);
		map.Insert(&keys[0], &wrapper_b);
		require(map.Lookup(&keys[0]) == &wrapper_b, "HookedInterfaceMap overwrite failed");
		require(map.Lookup(&keys[19]) == &wrapper_b, "HookedInterfaceMap overflow lookup failed");
		require(map.Lookup(&keys[21]) == nullptr, "HookedInterfaceMap returned non-null for absent key");

		map.EraseByWrapper(&wrapper_a);
		for (int i = 0; i < 20; ++i)
		{
			void *expected = (i == 0 || i % 2 == 1) ? &wrapper_b : nullptr;
			require(map.Lookup(&keys[i]) == expected, "HookedInterfaceMap EraseByWrapper mismatched");
		}
		map.EraseByWrapper(&wrapper_b);
		require(map.Lookup(&keys[0]) == nullptr && map.Lookup(&keys[19]) == nullptr,
		        "HookedInterfaceMap did not erase remaining entries");
	}

	// Verify per-slot ReleaseAndRetire:
	//  1. Independent live device B can be looked up while holding an external
	//     mutex M that device A's native Release callback needs (no lock inversion).
	//  2. Concurrent Lookup on device A's reused address waits until erasure and
	//     returns nullptr (never the retiring wrapper), while primary + QI aliases
	//     retire together and same-thread re-entry does not deadlock.
	{
		HookedInterfaceMap dev_map;
		HookedInterfaceMap ctx_map;
		int reused_orig = 1;
		int alias_orig = 2;
		int live_orig_b = 3;
		int sibling_orig = 4;
		int retiring_wrapper = 10;
		int live_wrapper_b = 11;
		int sibling_wrapper = 20;

		const auto slot_a = dev_map.Insert(&reused_orig, &retiring_wrapper);
		require(dev_map.InsertAlias(&alias_orig, &retiring_wrapper), "InsertAlias failed for active wrapper");
		const auto slot_b = dev_map.Insert(&live_orig_b, &live_wrapper_b);
		const auto slot_ctx = ctx_map.Insert(&sibling_orig, &sibling_wrapper);

		// Non-zero refcount preserves mappings.
		const ULONG non_final = dev_map.ReleaseAndRetire(slot_a, [] { return 1UL; });
		require(non_final == 1 && dev_map.Lookup(&reused_orig) == &retiring_wrapper &&
		            dev_map.Lookup(&alias_orig) == &retiring_wrapper,
		        "ReleaseAndRetire erased entries on non-zero refcount");

		std::mutex app_mutex;
		std::atomic<bool> mutex_locked{false};
		std::atomic<bool> release_entered{false};
		std::atomic<bool> reused_lookup_started{false};
		std::atomic<void *> live_b_lookup_result{nullptr};
		std::atomic<void *> reused_lookup_result{&retiring_wrapper};

		// Thread 2 holds app_mutex while looking up independent live device B.
		std::thread live_b_thread(
		    [&]
		    {
			    const std::lock_guard<std::mutex> guard(app_mutex);
			    mutex_locked.store(true, std::memory_order_release);
			    while (!release_entered.load(std::memory_order_acquire))
				    std::this_thread::yield();
			    live_b_lookup_result.store(dev_map.Lookup(&live_orig_b), std::memory_order_release);
		    });

		// Thread 3 looks up device A's reused address while A is in final Release.
		std::thread reused_addr_thread(
		    [&]
		    {
			    while (!release_entered.load(std::memory_order_acquire))
				    std::this_thread::yield();
			    reused_lookup_started.store(true, std::memory_order_release);
			    reused_lookup_result.store(dev_map.Lookup(&reused_orig), std::memory_order_release);
		    });

		while (!mutex_locked.load(std::memory_order_acquire))
			std::this_thread::yield();

		void *same_thread_lookup = nullptr;
		ULONG nested_ref = 99;
		const ULONG final_ref =
		    dev_map.ReleaseAndRetire(slot_a,
			                         [&]
			                         {
			                             release_entered.store(true, std::memory_order_release);
			                             // Simulates a SetPrivateDataInterface Release callback acquiring app_mutex
			                             // while Thread 2 holds app_mutex and looks up live device B.
			                             const std::lock_guard<std::mutex> callback_guard(app_mutex);
			                             while (!reused_lookup_started.load(std::memory_order_acquire))
				                             std::this_thread::yield();
			                             // Allow Thread 3 to enter Lookup(&reused_orig) and block on slot_a.
			                             Sleep(15);
			                             // Same-thread re-entrant Lookup on slot_a and nested sibling release succeed.
			                             same_thread_lookup = dev_map.Lookup(&reused_orig);
			                             nested_ref = ctx_map.ReleaseAndRetire(slot_ctx, [] { return 0UL; });
			                             return 0UL;
		                             });
		live_b_thread.join();
		reused_addr_thread.join();

		require(final_ref == 0 && nested_ref == 0, "ReleaseAndRetire returned unexpected refcount");
		require(live_b_lookup_result.load(std::memory_order_acquire) == &live_wrapper_b,
		        "Independent live device Lookup failed during sibling ReleaseAndRetire");
		require(same_thread_lookup == &retiring_wrapper,
		        "Same-thread re-entrant Lookup failed during ReleaseAndRetire");
		require(reused_lookup_result.load(std::memory_order_acquire) == nullptr,
		        "Concurrent Lookup observed retiring wrapper on reused address");
		require(dev_map.Lookup(&reused_orig) == nullptr && dev_map.Lookup(&alias_orig) == nullptr &&
		            ctx_map.Lookup(&sibling_orig) == nullptr,
		        "ReleaseAndRetire did not erase all wrapper and alias entries");
		require(dev_map.Lookup(&live_orig_b) == &live_wrapper_b, "ReleaseAndRetire disturbed unrelated device mapping");
		dev_map.EraseBySlot(slot_b);
	}

	// Verify ComVtblMemberTraits STDMETHODCALLTYPE detour and trampoline dispatch.
	const MockComDerivedVtbl live_orig_vtable{&mock_orig_add, &mock_orig_touch, &mock_orig_extra};
	const MockComDerivedVtbl wrapper_vtable{&mock_wrapper_add, &mock_wrapper_touch, &mock_wrapper_extra};
	const MockComDerivedVtbl detour_vtable{
	    &ComVtblMemberTraits<decltype(&MockComDerivedVtbl::Add)>::Detour<&MockComDerivedVtbl::Add, &mock_lookup_iface,
		                                                                 &mock_orig_vtable>,
	    &ComVtblMemberTraits<decltype(&MockComDerivedVtbl::Touch)>::Detour<&MockComDerivedVtbl::Touch,
		                                                                   &mock_lookup_iface, &mock_orig_vtable>,
	    &ComVtblMemberTraits<decltype(&MockComDerivedVtbl::Extra)>::Detour<&MockComDerivedVtbl::Extra,
		                                                                   &mock_lookup_iface, &mock_orig_vtable>,
	};
	const MockComDerivedVtbl trampoline_vtable{
	    &ComVtblMemberTraits<decltype(&MockComDerivedVtbl::Add)>::TrampolineCall<
	        MockComTrampoline, &MockComDerivedVtbl::Add, &mock_orig_vtable>,
	    &ComVtblMemberTraits<decltype(&MockComDerivedVtbl::Touch)>::TrampolineCall<
	        MockComTrampoline, &MockComDerivedVtbl::Touch, &mock_orig_vtable>,
	    &ComVtblMemberTraits<decltype(&MockComDerivedVtbl::Extra)>::TrampolineCall<
	        MockComTrampoline, &MockComDerivedVtbl::Extra, &mock_orig_vtable>,
	};

	SnapshotVtable<MockComBaseVtbl>(mock_orig_vtable, &live_orig_vtable, true);
	MockComIface orig_obj{&live_orig_vtable, 7, 0};
	MockComIface wrapper_obj{&wrapper_vtable, 40, 0};
	MockComTrampoline tramp_obj{&trampoline_vtable, &orig_obj, &wrapper_obj};

	// Unmapped object falls through to orig_vtable.
	int sum = 0;
	require(detour_vtable.Add(&orig_obj, 2, 3, &sum) == S_OK && sum == 12,
	        "ComVtblMemberTraits detour miss did not forward to orig_vtable");
	detour_vtable.Touch(&orig_obj, 5);
	require(orig_obj.touched == 5 && wrapper_obj.touched == 0,
	        "ComVtblMemberTraits void detour miss did not forward to orig_vtable");

	// Mapped object dispatches through wrapper->lpVtbl.
	const auto mock_slot = mock_hook_map.Insert(&orig_obj, &wrapper_obj);
	require(detour_vtable.Add(&orig_obj, 2, 3, &sum) == S_OK && sum == 90,
	        "ComVtblMemberTraits detour hit did not dispatch to wrapper");
	detour_vtable.Touch(&orig_obj, 4);
	require(wrapper_obj.touched == 400 && orig_obj.touched == 5,
	        "ComVtblMemberTraits void detour hit did not dispatch to wrapper");
	require(detour_vtable.Extra(&orig_obj, 60) == S_OK,
	        "ComVtblMemberTraits derived detour hit did not dispatch to wrapper");

	// Trampoline always invokes orig_vtable with orig_this, bypassing wrapper.
	auto *tramp_as_iface = reinterpret_cast<MockComIface *>(&tramp_obj);
	require(tramp_as_iface->lpVtbl->Add(tramp_as_iface, 2, 3, &sum) == S_OK && sum == 12,
	        "ComVtblMemberTraits trampoline did not invoke orig_vtable with orig_this");
	tramp_as_iface->lpVtbl->Touch(tramp_as_iface, 3);
	require(orig_obj.touched == 8 && wrapper_obj.touched == 400,
	        "ComVtblMemberTraits void trampoline did not invoke orig_vtable with orig_this");
	mock_hook_map.EraseBySlot(mock_slot);

	// Verify VtableHookInstaller::HookVtable base boundary, ICF deduplication, and rollback.
	{
		FakeHookMgr mgr;
		MockComDerivedVtbl snapped{};
		const MockComDerivedVtbl icf_live{&mock_orig_add, &mock_orig_touch,
		                                  reinterpret_cast<decltype(MockComDerivedVtbl::Extra)>(&mock_orig_add)};
		SnapshotVtable<MockComBaseVtbl>(snapped, &icf_live, false);
		require(snapped.Extra == nullptr, "SnapshotVtable read past base vtable boundary");

		VtableHookInstaller<FakeHookMgr> base_installer(mgr, 4);
		require(base_installer.HookVtable<MockComBaseVtbl>(snapped, &icf_live, detour_vtable, false),
		        "HookVtable failed for base interface");
		require(base_installer.HookedTargetCount() == 2 && mgr.hook_calls == 2,
		        "HookVtable hooked past base slot count");

		// Derived interface with ICF-folded 3rd slot deduplicates target address.
		FakeHookMgr icf_mgr;
		SnapshotVtable<MockComBaseVtbl>(snapped, &icf_live, true);
		VtableHookInstaller<FakeHookMgr> icf_installer(icf_mgr, 4);
		require(icf_installer.HookVtable<MockComBaseVtbl>(snapped, &icf_live, detour_vtable, true),
		        "HookVtable failed with ICF-folded slot");
		require(icf_installer.HookedTargetCount() == 2 && icf_mgr.hook_calls == 2,
		        "HookVtable double-hooked an ICF-folded target");

		// Hook failure triggers clean rollback of previously hooked slots.
		FakeHookMgr fail_mgr;
		fail_mgr.fail_on_call = 2;
		SnapshotVtable<MockComBaseVtbl>(snapped, &live_orig_vtable, true);
		VtableHookInstaller<FakeHookMgr> fail_installer(fail_mgr, 4);
		require(!fail_installer.HookVtable<MockComBaseVtbl>(snapped, &live_orig_vtable, detour_vtable, true),
		        "HookVtable did not report failure");
		require(fail_installer.Failed(), "VtableHookInstaller did not mark failed_");
		require(fail_installer.Rollback() && fail_mgr.active_ids.empty() && fail_installer.HookedTargetCount() == 0,
		        "VtableHookInstaller rollback left active hooks");
	}

	// Verify unhooked HackerDevice falls back to wrapper identity even when
	// EnableHooks::DEVICE is configured (e.g. after rolled-back HookDevice failure).
	{
		struct HooksRestoreGuard
		{
			EnableHooks saved = G->enable_hooks;
			~HooksRestoreGuard()
			{
				G->enable_hooks = saved;
			}
		} hooks_guard;
		G->enable_hooks = EnableHooks::DEVICE;

		D3DFixture d3d(false);
		d3d.messages.Reset();
		d3d.hacker_context.reset();
		ID3D11Device1 *raw_device = d3d.device.Detach();
		auto *wrapper = new HackerDevice(raw_device, d3d.context.Get());
		require(!wrapper->IsHooked(), "Unhooked HackerDevice unexpectedly reported IsHooked()");

		ID3D11Device *qi_device = nullptr;
		const HRESULT qi_hr = wrapper->QueryInterface(__uuidof(ID3D11Device), reinterpret_cast<void **>(&qi_device));
		require(SUCCEEDED(qi_hr) && qi_device == wrapper,
		        "Unhooked HackerDevice::QueryInterface did not fall back to wrapper");
		qi_device->Release();

		{
			HackerContext ctx(raw_device, d3d.context.Get());
			ctx.SetHackerDevice(wrapper, false);
			ID3D11Device *ctx_device = nullptr;
			ctx.GetDevice(&ctx_device);
			require(ctx_device == wrapper, "HackerContext::GetDevice did not fall back to unhooked HackerDevice");
			ctx_device->Release();
		}

		d3d.context.Reset();
		require(wrapper->Release() == 0, "Unhooked HackerDevice final release did not reach zero");
	}
}

void clears_compute_shader_hash_on_clear_state()
{
	struct InspectContext : HackerContext
	{
		InspectContext(ID3D11Device1 *dev, ID3D11DeviceContext1 *ctx) : HackerContext(dev, ctx) {}
		UINT64 CurrentComputeShaderHash() const noexcept
		{
			return mCurrentComputeShader;
		}
	};

	D3DFixture fixture;
	const char program[] = "[numthreads(1,1,1)] void main(uint3 id:SV_DispatchThreadID) {}";
	Microsoft::WRL::ComPtr<ID3DBlob> code;
	Microsoft::WRL::ComPtr<ID3DBlob> errors;
	require(SUCCEEDED(D3DCompile(program, sizeof(program) - 1, "clear-state-cs", nullptr, nullptr, "main", "cs_5_0", 0,
	                             0, &code, &errors)),
	        "compute shader compilation failed");
	Microsoft::WRL::ComPtr<ID3D11ComputeShader> shader;
	require(SUCCEEDED(
	            fixture.device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &shader)),
	        "compute shader creation failed");

	const UINT hunting_backup = G->hunting;
	G->hunting = HUNTING_MODE_ENABLED;
	G->mShaders[shader.Get()] = 0xfeedfaceULL;

	InspectContext ctx(fixture.device.Get(), fixture.context.Get());
	ctx.CSSetShader(shader.Get(), nullptr, 0);
	require(ctx.CurrentComputeShaderHash() == 0xfeedfaceULL && ctx.mCurrentComputeShaderHandle == shader.Get(),
	        "CSSetShader did not track compute shader hash and handle");

	ctx.ClearState();
	const UINT64 cleared_hash = ctx.CurrentComputeShaderHash();
	ID3D11ComputeShader *cleared_handle = ctx.mCurrentComputeShaderHandle;

	G->mShaders.erase(shader.Get());
	G->hunting = hunting_backup;

	require(cleared_hash == 0 && cleared_handle == nullptr,
	        "ClearState did not reset mCurrentComputeShader and mCurrentComputeShaderHandle");
}

void verifies_wave3_spatial_l2_cache_and_readback()
{
	D3DFixture fixture;
	HackerDevice device(fixture.device.Get(), fixture.context.Get());
	device.SetHackerContext(fixture.hacker_context.get());
	fixture.hacker_context->SetHackerDevice(&device, false);

	// 128 floats (512 bytes = 2 cache pages of 256 bytes each).
	float initial_coords[128] = {};
	initial_coords[0] = 0.0f; // Origin cell (0,0,0) -> packed hash == 0
	initial_coords[1] = 0.0f;
	initial_coords[2] = 0.0f;
	initial_coords[4] = 10.5f; // Page 0 non-zero cell
	initial_coords[5] = 20.5f;
	initial_coords[6] = 30.5f;
	initial_coords[70] = 5.25f; // Page 1 (byte offset 280 >= 256)
	initial_coords[71] = 15.25f;
	initial_coords[72] = 25.25f;

	D3D11_BUFFER_DESC desc{};
	desc.ByteWidth = sizeof(initial_coords);
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
	D3D11_SUBRESOURCE_DATA init{};
	init.pSysMem = initial_coords;

	Microsoft::WRL::ComPtr<ID3D11Buffer> buffer;
	require(SUCCEEDED(fixture.device->CreateBuffer(&desc, &init, &buffer)), "spatial cache buffer creation failed");

	struct CleanupResource
	{
		ID3D11Resource *res;
		~CleanupResource()
		{
			AcquireSRWLockExclusive(&G->mResourcesLock);
			G->mResources.erase(res);
			ReleaseSRWLockExclusive(&G->mResourcesLock);
		}
	} cleanup{buffer.Get()};

	{
		AcquireSRWLockExclusive(&G->mResourcesLock);
		ResourceHandleInfo info{};
		info.type = D3D11_RESOURCE_DIMENSION_BUFFER;
		info.hash = 0x12345678u;
		info.orig_hash = 0x12345678u;
		G->mResources[buffer.Get()] = std::move(info);
		ReleaseSRWLockExclusive(&G->mResourcesLock);
	}

	// First call triggers CacheBufferData single-allocation GPU readback + caches in L2.
	const uint32_t origin_hash = GetSpatialHash(fixture.hacker_context.get(), buffer.Get(), 0, 1, 2, 1.0f, nullptr);
	require(origin_hash == 0u, "origin spatial hash was not 0");

	const uint32_t h_page0 = GetSpatialHash(fixture.hacker_context.get(), buffer.Get(), 4, 5, 6, 2.0f, nullptr);
	const GridPos pos_page0 = UnpackCellCoords(h_page0);
	require(pos_page0.x == 5u && pos_page0.y == 10u && pos_page0.z == 15u && h_page0 != 0u,
	        "page 0 spatial hash mismatch");

	const uint32_t h_page1 = GetSpatialHash(fixture.hacker_context.get(), buffer.Get(), 70, 71, 72, 1.0f, nullptr);
	const GridPos pos_page1 = UnpackCellCoords(h_page1);
	require(pos_page1.x == 5u && pos_page1.y == 15u && pos_page1.z == 25u && h_page1 != 0u,
	        "page 1 spatial hash mismatch");

	// Distinct cell size must not collide in L2 cache.
	const uint32_t h_page0_cell4 = GetSpatialHash(fixture.hacker_context.get(), buffer.Get(), 4, 5, 6, 4.0f, nullptr);
	const GridPos pos_page0_cell4 = UnpackCellCoords(h_page0_cell4);
	require(pos_page0_cell4.x == 2u && pos_page0_cell4.y == 5u && pos_page0_cell4.z == 7u && h_page0_cell4 != h_page0,
	        "distinct spatial cell sizes collided in L2 cache");

	ResourceHandleInfo *info = GetResourceHandleInfo(buffer.Get());
	require(info != nullptr && info->region_hashes_cache != nullptr, "handle info missing region cache");
	require(info->region_hashes_cache->GetSize() == 4, "GetSpatialHash did not populate L2 cache entries");

	// Verify L2 cache hit actually returns cached value even for origin hash == 0
	// (mutate raw cached bytes behind the cache without invalidating version to prove cache hit).
	{
		auto *raw_floats = reinterpret_cast<float *>(info->GetCachedData());
		raw_floats[0] = 999.0f;
		raw_floats[4] = 999.0f;
		require(GetSpatialHash(fixture.hacker_context.get(), buffer.Get(), 0, 1, 2, 1.0f, nullptr) == 0u,
		        "GetSpatialHash did not serve cached zero origin hash from L2");
		require(GetSpatialHash(fixture.hacker_context.get(), buffer.Get(), 4, 5, 6, 2.0f, nullptr) == h_page0,
		        "GetSpatialHash did not serve cached non-zero hash from L2");
		raw_floats[0] = 0.0f;
		raw_floats[4] = 10.5f;
	}

	// Updating only page 0 via SetDataCacheRegion must invalidate page 0 entries while keeping page 1 valid.
	const float updated_page0[3] = {50.5f, 60.5f, 70.5f};
	info->SetDataCacheRegion(updated_page0, sizeof(updated_page0), 4 * sizeof(float));
	const uint32_t h_page0_updated = GetSpatialHash(fixture.hacker_context.get(), buffer.Get(), 4, 5, 6, 2.0f, nullptr);
	const GridPos pos_page0_updated = UnpackCellCoords(h_page0_updated);
	require(pos_page0_updated.x == 25u && pos_page0_updated.y == 30u && pos_page0_updated.z == 35u,
	        "SetDataCacheRegion did not invalidate spatial L2 entry on page 0");
	require(GetSpatialHash(fixture.hacker_context.get(), buffer.Get(), 70, 71, 72, 1.0f, nullptr) == h_page1,
	        "page 0 invalidation broke page 1 spatial hash");

	// CustomResource alias sharing cached_data via SetHandleInfo() must immediately observe
	// subsequent SetDataCacheRegion() updates to the backing buffer rather than returning stale L2 keys.
	{
		CustomResource alias;
		alias.SetHandleInfo(buffer.Get(), 0, sizeof(initial_coords));
		const uint32_t alias_before = GetSpatialHash(fixture.hacker_context.get(), buffer.Get(), 4, 5, 6, 2.0f, &alias);
		require(alias_before == h_page0_updated, "alias initial spatial hash mismatch");

		const float updated_again[3] = {100.5f, 120.5f, 140.5f};
		info->SetDataCacheRegion(updated_again, sizeof(updated_again), 4 * sizeof(float));
		const uint32_t alias_after = GetSpatialHash(fixture.hacker_context.get(), buffer.Get(), 4, 5, 6, 2.0f, &alias);
		const GridPos pos_after = UnpackCellCoords(alias_after);
		require(pos_after.x == 50u && pos_after.y == 60u && pos_after.z == 70u,
		        "CustomResource alias returned stale spatial key after backing SetDataCacheRegion");
	}
	fixture.require_no_errors();
}

bool fake_cycle_f12_down = false;
unsigned fake_cycle_key_queries = 0;

SHORT WINAPI fake_cycle_get_async_key_state(int vkey)
{
	++fake_cycle_key_queries;
	return (vkey == VK_F12 && fake_cycle_f12_down) ? static_cast<SHORT>(0x8000) : static_cast<SHORT>(0);
}

void verifies_wave3_override_cycle_and_tex3d_depth()
{
	D3DFixture fixture;
	ConfigFixture resources;
	SettingsConfigFixture files;

	// UTF-8 BOM + CRLF exercises bulk MultiByteToWideChar INI parsing too.
	{
		std::ofstream out(files.config, std::ios::binary);
		const unsigned char bom[3] = {0xEF, 0xBB, 0xBF};
		out.write(reinterpret_cast<const char *>(bom), 3);
		out << "[Constants]\r\n"
		    << "global $a = 0\r\n"
		    << "global $b = 0\r\n"
		    << "global $c = 0\r\n"
		    << "[CommandListA]\r\n"
		    << "$a = $a + 1\r\n"
		    << "[CommandListB]\r\n"
		    << "$b = $b + 1\r\n"
		    << "[CommandListC]\r\n"
		    << "$c = $c + 1\r\n"
		    << "[KeyCycleRunTest]\r\n"
		    << "key = no_modifiers F12\r\n"
		    << "type = cycle\r\n"
		    << "smart = false\r\n"
		    << "run = CommandListA, CommandListB, CommandListC\r\n";
	}
	LoadConfigFile();
	optimise_command_lists(nullptr);

	HackerDevice device(fixture.device.Get(), fixture.context.Get());
	device.SetHackerContext(fixture.hacker_context.get());
	fixture.hacker_context->SetHackerDevice(&device, false);

	// Exercise the full end-to-end LoadConfigFile -> ParseKeySections -> KeyOverrideCycle ->
	// DispatchInputEvents -> UpdateTransitions path via a controlled GetAsyncKeyState boundary.
	const bool saved_fg = G->check_foreground_window;
	G->check_foreground_window = false;
	struct RestoreInputTestState
	{
		bool fg;
		~RestoreInputTestState()
		{
			G->check_foreground_window = fg;
			ClearKeyBindings();
		}
	} restore_input{saved_fg};

	{
		ImportBoundary key_state(GetModuleHandleW(nullptr), "GetAsyncKeyState", &fake_cycle_get_async_key_state);

		// Idle poll: trigger-first ordering must check F12 first and short-circuit (1 query, not 6).
		fake_cycle_f12_down = false;
		fake_cycle_key_queries = 0;
		require(!DispatchInputEvents(&device), "idle DispatchInputEvents reported input");
		require(fake_cycle_key_queries == 1, "InputButtonList did not short-circuit on unpressed trigger key first");

		auto press_and_release = [&]
		{
			fake_cycle_f12_down = true;
			require(DispatchInputEvents(&device), "KeyCycleRunTest down event did not fire");
			CurrentTransition.UpdateTransitions(&device);
			fake_cycle_f12_down = false;
			DispatchInputEvents(&device);
		};

		// Cycle 1 -> only CommandListA runs.
		press_and_release();
		require(command_list_globals.at(L"$a").fval == 1.0f && command_list_globals.at(L"$b").fval == 0.0f &&
		            command_list_globals.at(L"$c").fval == 0.0f,
		        "KeyOverrideCycle cycle 1 did not run only CommandListA");

		// Cycle 2 -> only CommandListB runs (must NOT leak CommandListA from cycle 1).
		press_and_release();
		require(command_list_globals.at(L"$a").fval == 1.0f && command_list_globals.at(L"$b").fval == 1.0f &&
		            command_list_globals.at(L"$c").fval == 0.0f,
		        "KeyOverrideCycle cycle 2 leaked CommandListA from cycle 1");

		// Cycle 3 -> only CommandListC runs.
		press_and_release();
		require(command_list_globals.at(L"$a").fval == 1.0f && command_list_globals.at(L"$b").fval == 1.0f &&
		            command_list_globals.at(L"$c").fval == 1.0f,
		        "KeyOverrideCycle cycle 3 leaked prior cycle commands");
	}

	// Verify 3D texture CustomResource::OverrideTexDesc writes Depth instead of clobbering Height.
	CustomResource tex3d;
	tex3d.override_width = 32;
	tex3d.override_height = 64;
	tex3d.override_depth = 16;
	D3D11_TEXTURE3D_DESC desc3d{};
	desc3d.Width = 4;
	desc3d.Height = 8;
	desc3d.Depth = 2;
	tex3d.OverrideTexDesc(&desc3d);
	require(desc3d.Width == 32 && desc3d.Height == 64 && desc3d.Depth == 16,
	        "CustomResource::OverrideTexDesc(D3D11_TEXTURE3D_DESC*) clobbered Height instead of setting Depth");
}

void verifies_wave3_regex_stencil_and_input()
{
	// 1. find_dcl_end npos+1 wraparound + reusable thread-local PCRE2 match_data.
	{
		ShaderRegexGroup group;
		group.declarations.push_back("dcl_resource_texture2d (float,float,float,float) t120");
		group.temp_regs.insert("tmp0");

		std::string no_dcl_asm = "ps_5_0\nmov o0, v0\nret\n";
		const std::string original = no_dcl_asm;
		bool matched = false;
		bool patched = false;
		group.apply_regex_patterns(&no_dcl_asm, &matched, &patched);
		require(matched && !patched && no_dcl_asm == original,
		        "ShaderRegex corrupted assembly lacking dcl_ declarations");

		ShaderRegexPattern pat;
		std::string expr = "(mov)\\s+(o0),\\s+(v0)";
		require(pat.compile(&expr), "ShaderRegexPattern failed to compile");
		pat.replace = "mov $tmp0, $3\\n$1 $2, $tmp0";
		pat.do_replace = true;
		group.patterns.emplace(L"p1", std::move(pat));

		std::string valid_asm = "ps_5_0\ndcl_input_ps linear v0.xyzw\ndcl_output o0.xyzw\nmov o0, v0\nret\n";
		group.apply_regex_patterns(&valid_asm, &matched, &patched);
		require(matched && patched, "ShaderRegex failed to patch valid assembly");
		require(valid_asm.find("\ndcl_temps 1\n") != std::string::npos,
		        "ShaderRegex did not insert dcl_temps after declarations");
		require(valid_asm.find("\ndcl_resource_texture2d (float,float,float,float) t120\n") != std::string::npos,
		        "ShaderRegex did not insert declaration after dcl_ block");

		// Repeated match exercises thread-local PCRE2 match_data reuse.
		ShaderRegexPattern pat_match;
		std::string expr2 = "(dcl_temps)\\s+(\\d+)";
		require(pat_match.compile(&expr2), "second ShaderRegexPattern failed to compile");
		require(pat_match.matches(&valid_asm), "reused PCRE2 match_data failed positive match");
		std::string non_matching = "ret\n";
		require(!pat_match.matches(&non_matching), "reused PCRE2 match_data produced false positive");
	}

	// 2. ParseStencilOp with malformed and valid stencil_front / stencil_back (no uninitialized key buffer).
	{
		ConfigFixture resources;
		SettingsConfigFixture files;
		const bool saved_warnings = G->gShowWarnings;
		G->gShowWarnings = true;
		struct RestoreWarnings
		{
			bool saved;
			~RestoreWarnings()
			{
				G->gShowWarnings = saved;
			}
		} warn_guard{saved_warnings};

		std::ofstream(files.config) << "[CustomShaderStencilTest]\n"
		                            << "stencil_enable = true\n"
		                            << "stencil_front = bad_token\n"
		                            << "stencil_back = ALWAYS REPLACE KEEP INCR\n";
		LoadConfigFile();
		optimise_command_lists(nullptr);

		const auto it = customShaders.find(L"customshaderstenciltest");
		require(it != customShaders.end(), "CustomShaderStencilTest was not parsed");
		require(it->second.depth_stencil_desc.BackFace.StencilFunc == D3D11_COMPARISON_ALWAYS &&
		            it->second.depth_stencil_desc.BackFace.StencilPassOp == D3D11_STENCIL_OP_REPLACE &&
		            it->second.depth_stencil_desc.BackFace.StencilDepthFailOp == D3D11_STENCIL_OP_KEEP &&
		            it->second.depth_stencil_desc.BackFace.StencilFailOp == D3D11_STENCIL_OP_INCR,
		        "stencil_back did not parse expected D3D11_DEPTH_STENCILOP_DESC values");
	}

	// 3. XInputButton trigger prefix length bounds + controller masks + InputButtonList ordering.
	{
		for (const wchar_t *bad : {L"XB_LEFT_TRIGGE", L"XB_RIGHT_TRIGGE", L"XB_LEFT_TRIGGER_EXTRA"})
		{
			bool threw = false;
			try
			{
				XInputButton invalid(bad);
			}
			catch (const std::exception &)
			{
				threw = true;
			}
			require(threw, "XInputButton accepted truncated or malformed trigger name");
		}

		XInputButton lt(L"XB_LEFT_TRIGGER");
		XInputButton lt_thresh(L"XB2_LEFT_TRIGGER > 128");
		XInputButton rt_thresh(L"XB3_RIGHT_TRIGGER>64");
		VKInputButton vk(L"F1");
		require(lt.XInputControllerMask() == 0x0Fu, "unqualified XInputButton mask was not 0x0F");
		require(lt_thresh.XInputControllerMask() == 0x02u, "XB2 trigger mask was not controller 1");
		require(rt_thresh.XInputControllerMask() == 0x04u, "XB3 trigger mask was not controller 2");
		require(vk.XInputControllerMask() == 0u, "VKInputButton unexpectedly reported XInput mask");

		InputButtonList list(L"no_modifiers F1");
		require(list.XInputControllerMask() == 0u, "VK-only InputButtonList reported XInput mask");
		InputButtonList mixed(L"no_modifiers XB1_A");
		require(mixed.XInputControllerMask() == 0x01u, "mixed InputButtonList missed XInput controller mask");
	}
}

void verifies_wave3_hotpaths_and_realign()
{
	D3DFixture fixture;
	ConfigFixture resources;
	SettingsConfigFixture files;

	// 1. Verify active_clear_hooks bitmask, ClearRenderTargetView hook, and InputLayout offset realignment.
	std::ofstream(files.config) << "[Constants]\n"
	                            << "global $cleared = 0\n"
	                            << "[ClearRenderTargetView]\n"
	                            << "$cleared = $cleared + 1\n"
	                            << "[CommandListRealign]\n"
	                            << "vb0->ElementFormat(POSITION, 0) = R16G16B16A16_FLOAT\n";
	LoadConfigFile();
	optimise_command_lists(nullptr);

	require((G->active_clear_hooks.load(std::memory_order_acquire) & Globals::CLEAR_HOOK_RTV) != 0,
	        "active_clear_hooks did not set CLEAR_HOOK_RTV");
	require((G->active_clear_hooks.load(std::memory_order_acquire) & Globals::CLEAR_HOOK_DSV) == 0,
	        "active_clear_hooks unexpectedly set CLEAR_HOOK_DSV");

	HackerDevice device(fixture.device.Get(), fixture.context.Get());
	device.SetHackerContext(fixture.hacker_context.get());
	fixture.hacker_context->SetHackerDevice(&device, false);

	D3D11_TEXTURE2D_DESC rt_desc{};
	rt_desc.Width = 4;
	rt_desc.Height = 4;
	rt_desc.MipLevels = 1;
	rt_desc.ArraySize = 1;
	rt_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	rt_desc.SampleDesc.Count = 1;
	rt_desc.Usage = D3D11_USAGE_DEFAULT;
	rt_desc.BindFlags = D3D11_BIND_RENDER_TARGET;
	Microsoft::WRL::ComPtr<ID3D11Texture2D> rt_tex;
	Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv;
	require(SUCCEEDED(fixture.device->CreateTexture2D(&rt_desc, nullptr, &rt_tex)), "RTV texture creation failed");
	require(SUCCEEDED(fixture.device->CreateRenderTargetView(rt_tex.Get(), nullptr, &rtv)), "RTV creation failed");
	const float clear_color[4] = {0, 0, 0, 1};
	fixture.hacker_context->ClearRenderTargetView(rtv.Get(), clear_color);
	require(command_list_globals.at(L"$cleared").fval == 1.0f,
	        "ClearRenderTargetView fast path skipped populated ClearRenderTargetView command list");

	// 2. Verify RealignInputLayoutOffsets shifts TEXCOORD0 from 12->8 and COLOR0 from 20->16
	// when POSITION0 (DXGI_FORMAT_R32G32B32_FLOAT = enum 6, size 12, offset 0) shrinks to 8 bytes.
	const char vs_src[] = "struct VSIn { float3 p : POSITION0; float2 uv : TEXCOORD0; float4 c : COLOR0; };\n"
	                      "float4 main(VSIn i) : SV_Position { return float4(i.p + float3(i.uv, 0), 1) + i.c; }\n";
	Microsoft::WRL::ComPtr<ID3DBlob> vs_blob;
	Microsoft::WRL::ComPtr<ID3DBlob> vs_err;
	require(SUCCEEDED(D3DCompile(vs_src, sizeof(vs_src) - 1, "realign-vs", nullptr, nullptr, "main", "vs_5_0", 0, 0,
	                             &vs_blob, &vs_err)),
	        "realign vertex shader compile failed");
	const D3D11_INPUT_ELEMENT_DESC orig_elements[3] = {
	    {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
	    {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0},
	    {"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 20, D3D11_INPUT_PER_VERTEX_DATA, 0},
	};
	Microsoft::WRL::ComPtr<ID3D11InputLayout> orig_layout;
	require(SUCCEEDED(device.CreateInputLayout(orig_elements, 3, vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(),
	                                           &orig_layout)),
	        "HackerDevice::CreateInputLayout failed");
	fixture.hacker_context->IASetInputLayout(orig_layout.Get());

	auto cmd_it = explicitCommandListSections.find(L"commandlistrealign");
	require(cmd_it != explicitCommandListSections.end(), "CommandListRealign was not parsed");
	RunCommandList(&device, fixture.hacker_context.get(), &cmd_it->second.command_list, nullptr, false);
	fixture.hacker_context->OverrideInputLayout();

	Microsoft::WRL::ComPtr<ID3D11InputLayout> overridden_layout;
	fixture.context->IAGetInputLayout(&overridden_layout);
	require(overridden_layout != nullptr && overridden_layout.Get() != orig_layout.Get(),
	        "OverrideInputLayout did not bind modified input layout");
	HackerInputLayout *overridden_sc = HackerInputLayout::FromLayout(overridden_layout.Get());
	require(overridden_sc != nullptr && overridden_sc->GetElementCount() == 3,
	        "Modified input layout side-car missing");
	const D3D11_INPUT_ELEMENT_DESC *realigned = overridden_sc->GetElements();
	require(realigned[0].Format == DXGI_FORMAT_R16G16B16A16_FLOAT && realigned[0].AlignedByteOffset == 0 &&
	            realigned[1].AlignedByteOffset == 8 && realigned[2].AlignedByteOffset == 16,
	        "RealignInputLayoutOffsets computed wrong byte offsets");
	overridden_sc->Release();

	fixture.hacker_context->RestoreInputLayout();
	Microsoft::WRL::ComPtr<ID3D11InputLayout> restored_layout;
	fixture.context->IAGetInputLayout(&restored_layout);
	require(restored_layout.Get() == orig_layout.Get(), "RestoreInputLayout did not restore original input layout");

	// 3. Verify mResourcesLock SRWLOCK concurrent readers + writer stability.
	{
		D3D11_BUFFER_DESC bdesc{};
		bdesc.ByteWidth = 16;
		bdesc.Usage = D3D11_USAGE_DEFAULT;
		bdesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		Microsoft::WRL::ComPtr<ID3D11Buffer> probe_buf;
		require(SUCCEEDED(fixture.device->CreateBuffer(&bdesc, nullptr, &probe_buf)), "SRW probe buffer failed");

		std::atomic<bool> stop{false};
		std::thread writer(
		    [&]
		    {
			    for (uint32_t iter = 1; iter <= 200; ++iter)
			    {
				    AcquireSRWLockExclusive(&G->mResourcesLock);
				    ResourceHandleInfo info{};
				    info.hash = iter;
				    info.orig_hash = iter ^ 0x55AAu;
				    G->mResources[probe_buf.Get()] = std::move(info);
				    ReleaseSRWLockExclusive(&G->mResourcesLock);

				    AcquireSRWLockExclusive(&G->mResourcesLock);
				    G->mResources.erase(probe_buf.Get());
				    ReleaseSRWLockExclusive(&G->mResourcesLock);
			    }
			    stop.store(true, std::memory_order_release);
		    });
		std::thread reader(
		    [&]
		    {
			    while (!stop.load(std::memory_order_acquire))
			    {
				    const uint32_t h = GetResourceHash(probe_buf.Get());
				    const uint32_t oh = GetOrigResourceHash(probe_buf.Get());
				    (void)h;
				    (void)oh;
			    }
		    });
		writer.join();
		reader.join();
	}

	// 4. Verify shader_regex_epoch bumps across ReloadConfig (MarkAllShadersDeferredUnprocessed).
	{
		const uint64_t before_epoch = G->shader_regex_epoch.load(std::memory_order_acquire);
		ReloadConfig(&device);
		const uint64_t after_epoch = G->shader_regex_epoch.load(std::memory_order_acquire);
		require(after_epoch > before_epoch, "ReloadConfig did not advance shader_regex_epoch");
	}

	// 5. Verify HackerContextFactory preserves FrameAnalysisContext for explicit hunting=2
	// while using plain HackerContext for release hunting=0, and BackfillResourceInfoFromLiveResources
	// restores mResourceInfo entries for resources created while hunting=0.
	{
		const UINT saved_hunting = G->hunting;
		const bool saved_configured = G->hunting_configured.load(std::memory_order_acquire);
		const bool saved_fa_reg = G->frame_analysis_registered;
		const bool saved_log_debug = gLogDebug;
		struct RestoreFactoryFlags
		{
			UINT hunting;
			bool configured;
			bool fa_reg;
			bool log_debug;
			~RestoreFactoryFlags()
			{
				G->hunting = hunting;
				G->hunting_configured.store(configured, std::memory_order_release);
				G->frame_analysis_registered = fa_reg;
				gLogDebug = log_debug;
			}
		} restore_flags{saved_hunting, saved_configured, saved_fa_reg, saved_log_debug};

		G->frame_analysis_registered = false;
		gLogDebug = false;

		struct HackerContextDeleter
		{
			void operator()(HackerContext *ctx) const noexcept
			{
				if (auto *fa = dynamic_cast<FrameAnalysisContext *>(ctx))
					delete fa;
				else
					delete ctx;
			}
		};
		using UniqueHackerContext = std::unique_ptr<HackerContext, HackerContextDeleter>;

		// hunting=0 (release mode) -> plain HackerContext
		G->hunting = HUNTING_MODE_DISABLED;
		G->hunting_configured.store(false, std::memory_order_release);
		UniqueHackerContext release_ctx(HackerContextFactory(fixture.device.Get(), fixture.context.Get()));
		require(dynamic_cast<FrameAnalysisContext *>(release_ctx.get()) == nullptr,
		        "HackerContextFactory created FrameAnalysisContext under release hunting=0");

		// Explicit hunting=2 (soft-disabled) -> FrameAnalysisContext so live reload can enable frame analysis
		G->hunting = HUNTING_MODE_SOFT_DISABLED;
		G->hunting_configured.store(true, std::memory_order_release);
		UniqueHackerContext soft_ctx(HackerContextFactory(fixture.device.Get(), fixture.context.Get()));
		require(dynamic_cast<FrameAnalysisContext *>(soft_ctx.get()) != nullptr,
		        "HackerContextFactory failed to create FrameAnalysisContext under explicit hunting=2");

		// Resource created while hunting=0 receives mResourceInfo upon live reload to hunting=1.
		G->hunting = HUNTING_MODE_DISABLED;
		G->hunting_configured.store(false, std::memory_order_release);
		D3D11_BUFFER_DESC bdesc{};
		bdesc.ByteWidth = 64;
		bdesc.Usage = D3D11_USAGE_DEFAULT;
		bdesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		Microsoft::WRL::ComPtr<ID3D11Buffer> created_buf;
		require(SUCCEEDED(device.CreateBuffer(&bdesc, nullptr, &created_buf)),
		        "HackerDevice::CreateBuffer failed for hunting backfill test");
		const uint32_t created_hash = GetOrigResourceHash(created_buf.Get());
		require(created_hash != 0u, "created buffer did not receive a resource hash");
		{
			EnterCriticalSectionPretty(&G->mCriticalSection);
			G->mResourceInfo.erase(created_hash);
			LeaveCriticalSection(&G->mCriticalSection);
		}
		BackfillResourceInfoFromLiveResources();
		{
			EnterCriticalSectionPretty(&G->mCriticalSection);
			const auto it = G->mResourceInfo.find(created_hash);
			const bool found = (it != G->mResourceInfo.end() && it->second.type == D3D11_RESOURCE_DIMENSION_BUFFER &&
			                    it->second.buf_desc.ByteWidth == 64u);
			LeaveCriticalSection(&G->mCriticalSection);
			require(found, "BackfillResourceInfoFromLiveResources did not restore original buffer descriptor");
		}
	}
	ClearKeyBindings();
	fixture.require_no_errors();
}

}

int main(int argc, char **argv)
{
	std::cout << std::unitbuf;
	std::cerr << std::unitbuf;
	G->gShowWarnings = false;
	InitializeCriticalSection(&G->mCriticalSection);
	if (argc > 1 && (std::string(argv[1]) == "benchmark-lists" || std::string(argv[1]) == "benchmark-views"))
	{
		const int samples = argc > 2 ? std::stoi(argv[2]) : 11;
		if (samples < 1 || samples > 1000)
			return 1;
		if (std::string(argv[1]) == "benchmark-lists")
			benchmark_command_lists(samples);
		else
			benchmark_resource_views(samples);
		return 0;
	}
	const bool startup_benchmark = argc > 1 && std::string(argv[1]) == "benchmark-startup";
	if (argc > 1 && (std::string(argv[1]) == "benchmark-load" || startup_benchmark))
	{
		const int runs = argc > 2 ? std::stoi(argv[2]) : 21;
		if (runs < 1 || runs > 1000)
			return 1;
		std::cout << "sample,load_us," << (startup_benchmark ? "optimize_us," : "") << "globals,constants_commands\n";
		for (int sample = 0; sample < runs; ++sample)
		{
			ClearKeyBindings();
			G->iniParamsReserved = 0;
			const auto start = std::chrono::steady_clock::now();
			LoadConfigFile();
			const auto elapsed = std::chrono::steady_clock::now() - start;
			std::cout << sample << ',' << std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count() << ',';
			if (startup_benchmark)
			{
				const auto optimize_start = std::chrono::steady_clock::now();
				optimise_command_lists(nullptr);
				const auto optimize_elapsed = std::chrono::steady_clock::now() - optimize_start;
				std::cout << std::chrono::duration_cast<std::chrono::microseconds>(optimize_elapsed).count() << ',';
			}
			else
			{
				// Complete the normal load lifecycle so optimizer-owned lists do
				// not accumulate across parse-only timing samples.
				optimise_command_lists(nullptr);
			}
			std::cout << command_list_globals.size() << ',' << G->constants_command_list.commands.size() << '\n';
		}
		return 0;
	}
	const struct
	{
		const char *name;
		void (*run)();
	} tests[] = {{"typed-uav-scan", inspects_real_typed_uav_bytecode},
	             {"typed-uav-malformed", rejects_malformed_typed_uav_bytecode},
	             {"typed-uav-formats", classifies_typed_uav_formats_and_old_runtimes},
	             {"typed-uav-compute", guards_compute_typed_uav_loads},
	             {"typed-uav-mixed", allows_write_only_slots_beside_typed_loads},
	             {"typed-uav-pixel", guards_pixel_typed_uav_loads},
	             {"typed-uav-effective", arms_late_and_checks_effective_shaders},
	             {"typed-uav-lifetime", cleans_typed_uav_handles_and_logs_creation_failures},
	             {"typed-uav-commands", guards_command_list_resources_and_custom_shaders},
	             {"typed-uav-replacement", registers_actual_shaderfixes_and_retained_original_bytecode},
	             {"typed-uav-deferred", guards_deferred_typed_uav_submissions},
	             {"typed-uav-duplicate", duplicate_shader_creation_keeps_live_guard_metadata},
	             {"empty-groups", rejects_empty_groups},
	             {"leading-dot", accepts_leading_dot_numbers},
	             {"pending-save", preserves_pending_save},
	             {"pool-reset", resets_only_the_requested_pool_proxy},
	             {"constant-stride", recreates_structured_data_as_a_constant_buffer},
	             {"reference-order", resolves_reference_chains_in_any_order},
	             {"reference-cycles", terminates_incompatible_reference_cycles},
	             {"pool-metadata", metadata_queries_do_not_extend_pool_lifetime},
	             {"missing-metadata", missing_resource_metadata_has_no_bind_flags},
	             {"nested-metadata", skipped_copies_do_not_evaluate_nested_destination_indexes},
	             {"metadata-resource", metadata_resource_reads_preserve_lazy_templates},
	             {"metadata-resource-identity", metadata_resource_identities_survive_acceptance},
	             {"metadata-lazy-index", metadata_lazy_indexes_match_assignment},
	             {"metadata-fifo", metadata_fifo_reads_match_allocation_order},
	             {"metadata-expiration", metadata_expiration_matches_same_frame_reset},
	             {"metadata-hot-identity", metadata_hot_resources_keep_their_identity},
	             {"metadata-cached-spatial", metadata_spatial_reads_preserve_cached_ranges},
	             {"metadata-static-pin", metadata_static_resources_remain_pinned_after_proxy_changes},
	             {"metadata-alias", metadata_static_and_dynamic_aliases_share_one_resource},
	             {"metadata-alias-expiration", metadata_aliases_preserve_expiration_order},
	             {"metadata-destination-key-spatial", spatial_copy_keeps_its_destination_key},
	             {"metadata-destination-key-fifo", fifo_copy_keeps_its_destination_key},
	             {"pool-identifiers", accepts_pool_identifier_grammar},
	             {"store-values", stores_typed_and_structured_values},
	             {"store-views", releases_store_views_on_success_and_failure},
	             {"store-failure", preserves_store_values_when_readback_allocation_fails},
	             {"region-copy", copies_region_byte_counts_and_preserves_invalid_destinations},
	             {"region-vertex-bytes", vertex_regions_use_byte_counts_instead_of_binding_stride},
	             {"region-views", region_views_follow_changing_ranges},
	             {"region-cb", copies_cb_regions_beyond_the_bound_window},
	             {"settings-atomic", failed_replacement_preserves_complete_file},
	             {"settings-lifecycle", preserves_only_eligible_settings_across_reload},
	             {"settings-deferred", deferred_initialization_preserves_unloaded_settings},
	             {"settings-save-update", saves_acknowledge_only_the_captured_settings},
	             {"settings-batch-reload", reload_defers_until_deferred_command_batches_finish},
	             {"settings-save-reload", reload_waits_for_an_inflight_autosave},
	             {"analysis-reload", frame_analysis_input_keeps_configuration_ownership},
	             {"constants-order", preserves_constants_declaration_and_execution_order},
	             {"ini-sections", preserves_duplicate_sections_and_recursive_includes},
	             {"if-conditions", preserves_static_and_dynamic_conditions_across_reload},
	             {"expression-grammar", preserves_expression_operator_contract},
	             {"profiling-collections", profiling_collections_follow_mode_and_window_changes},
	             {"profiling-reload", profiling_reload_discards_old_command_collections},
	             {"matching-diagnostics", matching_diagnostics_preserve_hash_first_and_order},
	             {"view-reuse", reuses_matching_views_with_owned_lifetimes},
	             {"view-descriptors", incompatible_views_use_correct_factory_descriptors},
	             {"view-cache-metadata", cached_views_follow_changing_source_metadata},
	             {"view-ownership", custom_references_retain_only_destination_ownership},
	             {"view-failure", failed_view_creation_preserves_bindings_and_selected_metrics},
	             {"region-cb-small", copies_smaller_constant_buffer_regions},
	             {"view-clear", clears_saved_shader_resource_contents},
	             {"view-clear-integer", integer_clears_override_saved_render_target_views},
	             {"view-clear-stencil", hexadecimal_stencil_clear_keeps_its_explicit_view_kind},
	             {"metadata-static-variable", static_variable_metadata_matches_expiring_dynamic_aliases},
	             {"pool-learned-flags", preserves_learned_pool_flags_during_copy},
	             {"pool-scalar-precedence", scalar_variables_keep_precedence_over_pool_names},
	             {"view-this-cache", this_references_reuse_views_until_the_kind_changes},
	             {"profiling-zero-frame", zero_frame_updates_preserve_reload_measurements},
	             {"resource-final-release", final_resource_release_removes_live_metadata},
	             {"save-om-state-uavs", save_om_state_preserves_fl11_1_uavs},
	             {"feature-level-policy", verifies_feature_level_policy_modes_and_step_down},
	             {"proxy-frame-coordinator", verifies_swap_chain_frame_coordinator_invariants},
	             {"vtable-hook-helper", verifies_vtable_hook_helper_thunks_and_map},
	             {"clear-state-compute-hash", clears_compute_shader_hash_on_clear_state},
	             {"wave3-spatial-l2-cache", verifies_wave3_spatial_l2_cache_and_readback},
	             {"wave3-override-cycle-and-tex3d-depth", verifies_wave3_override_cycle_and_tex3d_depth},
	             {"wave3-regex-stencil-and-input", verifies_wave3_regex_stencil_and_input},
	             {"wave3-hotpaths-and-realign", verifies_wave3_hotpaths_and_realign},
	             // Keep resource-retirement last: retiring the global registry is irreversible in-process.
	             {"resource-retirement", resource_release_survives_registry_destruction}};
	if (argc == 2 && std::string(argv[1]) == "--list")
	{
		for (const auto &test : tests)
			std::cout << test.name << '\n';
		return 0;
	}
	int failures = 0;
	int selected = 0;
	for (const auto &test : tests)
	{
		if (argc > 1 && std::string(argv[1]) != test.name)
			continue;
		try
		{
			++selected;
			std::cout << "RUN " << test.name << '\n';
			test.run();
			std::cout << "PASS " << test.name << '\n';
		}
		catch (const std::exception &error)
		{
			std::cerr << "FAIL " << test.name << ": " << error.what() << '\n';
			++failures;
		}
	}
	return failures || selected == 0 ? 1 : 0;
}

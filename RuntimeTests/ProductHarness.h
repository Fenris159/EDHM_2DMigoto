#pragma once

#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>
#include "ImportBoundary.h"

#include <array>
#include <atomic>
#include <cstring>
#include <stdexcept>
#include <string>

namespace product_harness
{
inline void require(bool condition, const char *message)
{
	if (!condition)
		throw std::runtime_error(message);
}

template <typename T> inline T exported(HMODULE module, const char *name, const char *message = nullptr)
{
	FARPROC address = GetProcAddress(module, name);
	T result = nullptr;
	static_assert(sizeof(result) == sizeof(address));
	std::memcpy(&result, &address, sizeof(result));
	require(result != nullptr, message ? message : name);
	return result;
}

inline std::wstring SystemDirectory()
{
	std::wstring dir(MAX_PATH, L'\0');
	UINT length = GetSystemDirectoryW(dir.data(), static_cast<UINT>(dir.size()));
	if (length >= dir.size())
	{
		dir.resize(length);
		length = GetSystemDirectoryW(dir.data(), static_cast<UINT>(dir.size()));
	}
	require(length != 0 && length < dir.size(), "system directory unavailable");
	dir.resize(length);
	if (dir.back() != L'\\')
		dir.push_back(L'\\');
	return dir;
}

inline std::wstring ExecutableDirectory()
{
	std::wstring path(MAX_PATH, L'\0');
	for (;;)
	{
		const DWORD length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
		require(length != 0, "executable path unavailable");
		if (length < path.size())
		{
			path.resize(length);
			break;
		}
		require(path.size() < 32768, "executable path overflow");
		path.resize(path.size() * 2);
	}
	const size_t slash = path.find_last_of(L"\\/");
	require(slash != std::wstring::npos, "executable directory unavailable");
	return path.substr(0, slash + 1);
}

inline std::wstring SystemPath(const wchar_t *name)
{
	return SystemDirectory() + name;
}

inline std::wstring ExecutablePath(const wchar_t *name)
{
	return ExecutableDirectory() + name;
}

inline HMODULE LoadSystemModule(const wchar_t *name, const char *message = "could not load system graphics module")
{
	HMODULE module = LoadLibraryW(SystemPath(name).c_str());
	require(module != nullptr, message);
	return module;
}

inline HMODULE LoadExecutableModule(const wchar_t *name, const char *message = "could not load executable-local module")
{
	HMODULE module = LoadLibraryW(ExecutablePath(name).c_str());
	require(module != nullptr, message);
	return module;
}

class HiddenWindow
{
	HINSTANCE instance = nullptr;
	std::wstring class_name;
	ATOM atom = 0;
	HWND hwnd = nullptr;

  public:
	HiddenWindow(const wchar_t *window_class_name, const wchar_t *title, int width, int height)
	    : instance(GetModuleHandleW(nullptr)), class_name(window_class_name)
	{
		WNDCLASSW wc{};
		wc.lpfnWndProc = DefWindowProcW;
		wc.hInstance = instance;
		wc.lpszClassName = class_name.c_str();
		atom = RegisterClassW(&wc);
		require(atom != 0, "window registration failed");
		hwnd = CreateWindowW(class_name.c_str(), title, WS_OVERLAPPEDWINDOW, 0, 0, width, height, nullptr, nullptr,
		                     instance, nullptr);
		if (!hwnd)
		{
			UnregisterClassW(class_name.c_str(), instance);
			atom = 0;
			throw std::runtime_error("hidden test window unavailable");
		}
	}

	HiddenWindow(const HiddenWindow &) = delete;
	HiddenWindow &operator=(const HiddenWindow &) = delete;
	HiddenWindow(HiddenWindow &&) = delete;
	HiddenWindow &operator=(HiddenWindow &&) = delete;

	HWND get() const
	{
		return hwnd;
	}

	operator HWND() const
	{
		return hwnd;
	}

	void reset()
	{
		if (hwnd)
		{
			DestroyWindow(hwnd);
			hwnd = nullptr;
		}
		if (atom)
		{
			UnregisterClassW(class_name.c_str(), instance);
			atom = 0;
		}
	}

	~HiddenWindow()
	{
		reset();
	}
};

struct IniParamsSnapshot
{
	D3D11_TEXTURE1D_DESC desc{};
	std::array<float, 4> values{};
	Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
};

inline IniParamsSnapshot ReadIniParams(ID3D11Device *device, ID3D11DeviceContext *context, UINT slot = 120)
{
	IniParamsSnapshot snapshot;
	context->PSGetShaderResources(slot, 1, &snapshot.srv);
	require(snapshot.srv != nullptr, "IniParams SRV is not bound");
	Microsoft::WRL::ComPtr<ID3D11Resource> resource;
	snapshot.srv->GetResource(&resource);
	require(resource != nullptr, "IniParams SRV has no backing resource");
	Microsoft::WRL::ComPtr<ID3D11Texture1D> texture;
	require(SUCCEEDED(resource.As(&texture)) && texture != nullptr, "IniParams resource is not a Texture1D");
	texture->GetDesc(&snapshot.desc);
	require(snapshot.desc.Width >= 1 && snapshot.desc.Format == DXGI_FORMAT_R32G32B32A32_FLOAT,
	        "unexpected IniParams texture descriptor");
	D3D11_TEXTURE1D_DESC staging_desc = snapshot.desc;
	staging_desc.Usage = D3D11_USAGE_STAGING;
	staging_desc.BindFlags = 0;
	staging_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	staging_desc.MiscFlags = 0;
	Microsoft::WRL::ComPtr<ID3D11Texture1D> staging;
	require(SUCCEEDED(device->CreateTexture1D(&staging_desc, nullptr, &staging)) && staging != nullptr,
	        "could not create IniParams staging texture");
	context->CopyResource(staging.Get(), texture.Get());
	D3D11_MAPPED_SUBRESOURCE mapped{};
	require(SUCCEEDED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)),
	        "could not map IniParams staging texture");
	const bool has_data = mapped.pData != nullptr;
	if (has_data)
		std::memcpy(snapshot.values.data(), mapped.pData, sizeof(snapshot.values));
	context->Unmap(staging.Get(), 0);
	require(has_data, "IniParams staging readback returned null data");
	return snapshot;
}

// Replace only the product DLL's GetTickCount64 import via ImportBoundary.
// Driver/OS clocks stay real; tests see one deterministic frozen tick that
// they may advance explicitly without sleeping.
class FrozenClock
{
	inline static std::atomic<ULONGLONG> current_tick{0};

	static ULONGLONG WINAPI now()
	{
		return current_tick.load(std::memory_order_acquire);
	}

	static HMODULE prepare(HMODULE module, ULONGLONG initial_tick)
	{
		// Initialization completed before this sample. No amount of warm
		// startup can make the frozen product tick equal its launch tick.
		current_tick.store(initial_tick, std::memory_order_release);
		return module;
	}

	ImportBoundary boundary;

  public:
	explicit FrozenClock(HMODULE module, ULONGLONG initial_tick = GetTickCount64() + 1)
	    : boundary(prepare(module, initial_tick), "GetTickCount64", &now)
	{
	}

	FrozenClock(const FrozenClock &) = delete;
	FrozenClock &operator=(const FrozenClock &) = delete;
	FrozenClock(FrozenClock &&) = delete;
	FrozenClock &operator=(FrozenClock &&) = delete;

	void advance(ULONGLONG delta)
	{
		current_tick.fetch_add(delta, std::memory_order_acq_rel);
	}
};
} // namespace product_harness

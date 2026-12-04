// Hooked version of D3D11Device. The goal in this file is just to manage the
// business of hooking the calls and calling the original functions. We still
// call into the HackerDevice for all the hard work - so as not to duplicate
// any functional code.
//
// Since the HackerDevice will need to call into the original device and not
// have those calls hooked we take care of that too - we create a trampoline
// interface that will call the original functions with the original this
// pointer and pass that back to the HackerDevice for it to use in place of the
// original device.
//
// CINTERFACE gives us the plain C ID3D11Device1Vtbl struct of function pointers
// so detours, trampolines, and slot hooking are generated directly from the SDK
// vtable layout without including C++ HackerDevice/HackerContext headers.

#define CINTERFACE
#define D3D11_NO_HELPERS
#define COBJMACROS
#include <d3d11_1.h>
#undef COBJMACROS
#undef D3D11_NO_HELPERS
#undef CINTERFACE

#include <atomic>

#include "HookedDevice.h"
#include "DLLMainHook.h"
#include "VtableHookHelper.h"
#include "log.h"

namespace
{
// Holds all the function pointers that we need to call into the real original
// device:
struct ID3D11Device1Vtbl orig_vtable;

// This provides another ID3D11Device1 interface for calling the original
// functions in orig_vtable. This replaces mOrigDevice1 in HackerDevice and
// lets 3DMigoto call back into the real device without re-entering our hooks.
struct ID3D11Device1Trampoline
{
	CONST_VTBL struct ID3D11Device1Vtbl *lpVtbl = nullptr;
	ID3D11Device1 *orig_this = nullptr;
	std::shared_ptr<HookedWrapperSlot> slot;
};

HookedInterfaceMap device_map;
VtableHookOnce hooks_once;
std::atomic<bool> hooks_rollback_incomplete{false};

ULONG STDMETHODCALLTYPE TrampolineRelease(ID3D11Device1 *This)
{
	auto *trampoline = reinterpret_cast<ID3D11Device1Trampoline *>(This);
	ID3D11Device1 *orig_this = trampoline->orig_this;
	const std::shared_ptr<HookedWrapperSlot> slot = trampoline->slot;

	// Serialize retirement per wrapper slot (outside device_map's lookup lock)
	// so native destruction and SetPrivateDataInterface callbacks never block
	// lookups on independent devices/contexts, while lookups on a reused address
	// for this slot wait until erasure completes.
	const ULONG ref = device_map.ReleaseAndRetire(slot, [orig_this] { return orig_vtable.Release(orig_this); });
	if (!ref)
		delete trampoline;

	return ref;
}

template <auto MemberPtr> constexpr auto DeviceDetour() noexcept
{
	return &ComVtblMemberTraits<decltype(MemberPtr)>::template Detour<MemberPtr, &lookup_hooked_device, &orig_vtable>;
}

template <auto MemberPtr> constexpr auto DeviceTrampoline() noexcept
{
	return &ComVtblMemberTraits<decltype(MemberPtr)>::template TrampolineCall<ID3D11Device1Trampoline, MemberPtr,
	                                                                          &orig_vtable>;
}

#define HOOKED_DEVICE_VTABLE_ENTRIES(SLOT, RELEASE_SLOT)                                                               \
	SLOT(QueryInterface), SLOT(AddRef), RELEASE_SLOT, SLOT(CreateBuffer), SLOT(CreateTexture1D),                       \
	    SLOT(CreateTexture2D), SLOT(CreateTexture3D), SLOT(CreateShaderResourceView), SLOT(CreateUnorderedAccessView), \
	    SLOT(CreateRenderTargetView), SLOT(CreateDepthStencilView), SLOT(CreateInputLayout), SLOT(CreateVertexShader), \
	    SLOT(CreateGeometryShader), SLOT(CreateGeometryShaderWithStreamOutput), SLOT(CreatePixelShader),               \
	    SLOT(CreateHullShader), SLOT(CreateDomainShader), SLOT(CreateComputeShader), SLOT(CreateClassLinkage),         \
	    SLOT(CreateBlendState), SLOT(CreateDepthStencilState), SLOT(CreateRasterizerState), SLOT(CreateSamplerState),  \
	    SLOT(CreateQuery), SLOT(CreatePredicate), SLOT(CreateCounter), SLOT(CreateDeferredContext),                    \
	    SLOT(OpenSharedResource), SLOT(CheckFormatSupport), SLOT(CheckMultisampleQualityLevels),                       \
	    SLOT(CheckCounterInfo), SLOT(CheckCounter), SLOT(CheckFeatureSupport), SLOT(GetPrivateData),                   \
	    SLOT(SetPrivateData), SLOT(SetPrivateDataInterface), SLOT(GetFeatureLevel), SLOT(GetCreationFlags),            \
	    SLOT(GetDeviceRemovedReason), SLOT(GetImmediateContext), SLOT(SetExceptionMode), SLOT(GetExceptionMode),       \
	    SLOT(GetImmediateContext1), SLOT(CreateDeferredContext1), SLOT(CreateBlendState1),                             \
	    SLOT(CreateRasterizerState1), SLOT(CreateDeviceContextState), SLOT(OpenSharedResource1),                       \
	    SLOT(OpenSharedResourceByName)

#define HOOKED_DEVICE_DETOUR(Method) DeviceDetour<&ID3D11Device1Vtbl::Method>()
#define HOOKED_DEVICE_TRAMPOLINE(Method) DeviceTrampoline<&ID3D11Device1Vtbl::Method>()
#define HOOKED_DEVICE_COUNT_ONE(Method) 1

constexpr int kDeviceSlotCheck[] = {HOOKED_DEVICE_VTABLE_ENTRIES(HOOKED_DEVICE_COUNT_ONE, 1)};
static_assert(sizeof(kDeviceSlotCheck) / sizeof(kDeviceSlotCheck[0]) == sizeof(ID3D11Device1Vtbl) / sizeof(void *),
              "ID3D11Device1Vtbl slot table does not match SDK vtable layout");

// Detour Release forwards to HackerDevice::Release without holding device_map's
// lock; TrampolineRelease performs map erasure before HackerDevice deletes this.
const struct ID3D11Device1Vtbl detour_vtable = {
    HOOKED_DEVICE_VTABLE_ENTRIES(HOOKED_DEVICE_DETOUR, DeviceDetour<&ID3D11Device1Vtbl::Release>())};

CONST_VTBL struct ID3D11Device1Vtbl trampoline_vtable = {
    HOOKED_DEVICE_VTABLE_ENTRIES(HOOKED_DEVICE_TRAMPOLINE, TrampolineRelease)};

#undef HOOKED_DEVICE_COUNT_ONE
#undef HOOKED_DEVICE_TRAMPOLINE
#undef HOOKED_DEVICE_DETOUR
#undef HOOKED_DEVICE_VTABLE_ENTRIES

bool install_hooks(ID3D11Device1 *device, bool has_device1)
{
	if (device == nullptr || device->lpVtbl == nullptr)
		return false;
	if (hooks_rollback_incomplete.load(std::memory_order_acquire))
		return false;

	// Hooks should only be installed once as they will affect all devices.
	return hooks_once.Execute(
	    [device, has_device1]() -> bool
	    {
		    if (hooks_rollback_incomplete.load(std::memory_order_acquire))
			    return false;

		    // Fill orig_vtable up to the actual interface boundary so downlevel
		    // ID3D11Device vtables are never read past sizeof(ID3D11DeviceVtbl).
		    SnapshotVtable<struct ID3D11DeviceVtbl>(orig_vtable, device->lpVtbl, has_device1);

		    // Deduplicate COM target addresses so Win32 MSVC ICF entry points
		    // shared between ID3D11Device and ID3D11Device1 (e.g.
		    // GetImmediateContext/GetImmediateContext1 or
		    // CreateDeferredContext/CreateDeferredContext1) are never hooked twice.
		    VtableHookInstaller<CNktHookLib> installer(cHookMgr, 56);
		    installer.HookVtable<struct ID3D11DeviceVtbl>(orig_vtable, device->lpVtbl, detour_vtable, has_device1);
		    if (installer.Failed())
		    {
			    if (!installer.Rollback())
			    {
				    hooks_rollback_incomplete.store(true, std::memory_order_release);
				    LogInfo("HookedDevice::install_hooks: partial rollback left %zu active hook(s); disabling retry\n",
					        installer.HookedTargetCount());
			    }
			    return false;
		    }
		    return true;
	    });
}
} // namespace

ID3D11Device1 *lookup_hooked_device(ID3D11Device1 *orig_device)
{
	if (!hooks_once.IsInstalled())
		return nullptr;

	return static_cast<ID3D11Device1 *>(device_map.Lookup(orig_device));
}

ID3D11Device1 *hook_device(ID3D11Device1 *orig_device, ID3D11Device1 *hacker_device, bool has_device1)
{
	if (!orig_device || !hacker_device || !install_hooks(orig_device, has_device1))
		return nullptr;

	auto slot = device_map.Insert(orig_device, hacker_device);
	auto *trampoline_device = new ID3D11Device1Trampoline();
	trampoline_device->lpVtbl = &trampoline_vtable;
	trampoline_device->orig_this = orig_device;
	trampoline_device->slot = std::move(slot);

	return reinterpret_cast<ID3D11Device1 *>(trampoline_device);
}

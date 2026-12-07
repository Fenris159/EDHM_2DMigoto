// Hooked version of D3D11DeviceContext. The goal in this file is just to
// manage the business of hooking the calls and calling the original functions.
// We still call into the HackerContext for all the hard work - so as not to
// duplicate any functional code.
//
// Since the HackerContext will need to call into the original context and not
// have those calls hooked we take care of that too - we create a trampoline
// interface that will call the original functions with the original this
// pointer and pass that back to the HackerContext for it to use in place of
// the original context.
//
// This is all necessary for MGSV:GZ, which doesn't like us passing it a
// deferred context (device and immediate context are fine) with an unusual
// vtable - changes to IUnknown functions seem ok, but not to ID3D11DeviceChild
// or ID3D11DeviceContext1 functions. Quite bizarre that it is so picky.
//
// CINTERFACE gives us the plain C ID3D11DeviceContext1Vtbl struct of function
// pointers so detours, trampolines, and slot hooking are generated directly
// from the SDK vtable layout without including C++ HackerDevice/HackerContext
// headers.

#define CINTERFACE
#define D3D11_NO_HELPERS
#define COBJMACROS
#include <d3d11_1.h>
#undef COBJMACROS
#undef D3D11_NO_HELPERS
#undef CINTERFACE

#include <atomic>

#include "HookedContext.h"
#include "DLLMainHook.h"
#include "VtableHookHelper.h"
#include "log.h"

namespace
{
// Holds all the function pointers that we need to call into the real original
// context:
struct ID3D11DeviceContext1Vtbl orig_vtable;

// This provides another ID3D11DeviceContext1 interface for calling the original
// functions in orig_vtable. This replaces mOrigContext1 in HackerContext and
// lets 3DMigoto call back into the real context without re-entering our hooks.
struct ID3D11DeviceContext1Trampoline
{
	CONST_VTBL struct ID3D11DeviceContext1Vtbl *lpVtbl = nullptr;
	ID3D11DeviceContext1 *orig_this = nullptr;
	std::shared_ptr<HookedWrapperSlot> slot;
};

HookedInterfaceMap context_map;
VtableHookOnce hooks_once;
std::atomic<bool> hooks_rollback_incomplete{false};

ULONG STDMETHODCALLTYPE TrampolineRelease(ID3D11DeviceContext1 *This)
{
	auto *trampoline = reinterpret_cast<ID3D11DeviceContext1Trampoline *>(This);
	ID3D11DeviceContext1 *orig_this = trampoline->orig_this;
	const std::shared_ptr<HookedWrapperSlot> slot = trampoline->slot;

	// Serialize retirement per wrapper slot (outside context_map's lookup lock)
	// so native destruction and SetPrivateDataInterface callbacks never block
	// lookups on independent devices/contexts, while lookups on a reused address
	// for this slot wait until erasure completes.
	const ULONG ref = context_map.ReleaseAndRetire(slot, [orig_this] { return orig_vtable.Release(orig_this); });
	if (!ref)
		delete trampoline;

	return ref;
}

template <auto MemberPtr> constexpr auto ContextDetour() noexcept
{
	return &ComVtblMemberTraits<decltype(MemberPtr)>::template Detour<MemberPtr, &lookup_hooked_context, &orig_vtable>;
}

template <auto MemberPtr> constexpr auto ContextTrampoline() noexcept
{
	return &ComVtblMemberTraits<decltype(MemberPtr)>::template TrampolineCall<ID3D11DeviceContext1Trampoline, MemberPtr,
	                                                                          &orig_vtable>;
}

#define HOOKED_CONTEXT_VTABLE_ENTRIES(SLOT, RELEASE_SLOT)                                                              \
	SLOT(QueryInterface), SLOT(AddRef), RELEASE_SLOT, SLOT(GetDevice), SLOT(GetPrivateData), SLOT(SetPrivateData),     \
	    SLOT(SetPrivateDataInterface), SLOT(VSSetConstantBuffers), SLOT(PSSetShaderResources), SLOT(PSSetShader),      \
	    SLOT(PSSetSamplers), SLOT(VSSetShader), SLOT(DrawIndexed), SLOT(Draw), SLOT(Map), SLOT(Unmap),                 \
	    SLOT(PSSetConstantBuffers), SLOT(IASetInputLayout), SLOT(IASetVertexBuffers), SLOT(IASetIndexBuffer),          \
	    SLOT(DrawIndexedInstanced), SLOT(DrawInstanced), SLOT(GSSetConstantBuffers), SLOT(GSSetShader),                \
	    SLOT(IASetPrimitiveTopology), SLOT(VSSetShaderResources), SLOT(VSSetSamplers), SLOT(Begin), SLOT(End),         \
	    SLOT(GetData), SLOT(SetPredication), SLOT(GSSetShaderResources), SLOT(GSSetSamplers),                          \
	    SLOT(OMSetRenderTargets), SLOT(OMSetRenderTargetsAndUnorderedAccessViews), SLOT(OMSetBlendState),              \
	    SLOT(OMSetDepthStencilState), SLOT(SOSetTargets), SLOT(DrawAuto), SLOT(DrawIndexedInstancedIndirect),          \
	    SLOT(DrawInstancedIndirect), SLOT(Dispatch), SLOT(DispatchIndirect), SLOT(RSSetState), SLOT(RSSetViewports),   \
	    SLOT(RSSetScissorRects), SLOT(CopySubresourceRegion), SLOT(CopyResource), SLOT(UpdateSubresource),             \
	    SLOT(CopyStructureCount), SLOT(ClearRenderTargetView), SLOT(ClearUnorderedAccessViewUint),                     \
	    SLOT(ClearUnorderedAccessViewFloat), SLOT(ClearDepthStencilView), SLOT(GenerateMips), SLOT(SetResourceMinLOD), \
	    SLOT(GetResourceMinLOD), SLOT(ResolveSubresource), SLOT(ExecuteCommandList), SLOT(HSSetShaderResources),       \
	    SLOT(HSSetShader), SLOT(HSSetSamplers), SLOT(HSSetConstantBuffers), SLOT(DSSetShaderResources),                \
	    SLOT(DSSetShader), SLOT(DSSetSamplers), SLOT(DSSetConstantBuffers), SLOT(CSSetShaderResources),                \
	    SLOT(CSSetUnorderedAccessViews), SLOT(CSSetShader), SLOT(CSSetSamplers), SLOT(CSSetConstantBuffers),           \
	    SLOT(VSGetConstantBuffers), SLOT(PSGetShaderResources), SLOT(PSGetShader), SLOT(PSGetSamplers),                \
	    SLOT(VSGetShader), SLOT(PSGetConstantBuffers), SLOT(IAGetInputLayout), SLOT(IAGetVertexBuffers),               \
	    SLOT(IAGetIndexBuffer), SLOT(GSGetConstantBuffers), SLOT(GSGetShader), SLOT(IAGetPrimitiveTopology),           \
	    SLOT(VSGetShaderResources), SLOT(VSGetSamplers), SLOT(GetPredication), SLOT(GSGetShaderResources),             \
	    SLOT(GSGetSamplers), SLOT(OMGetRenderTargets), SLOT(OMGetRenderTargetsAndUnorderedAccessViews),                \
	    SLOT(OMGetBlendState), SLOT(OMGetDepthStencilState), SLOT(SOGetTargets), SLOT(RSGetState),                     \
	    SLOT(RSGetViewports), SLOT(RSGetScissorRects), SLOT(HSGetShaderResources), SLOT(HSGetShader),                  \
	    SLOT(HSGetSamplers), SLOT(HSGetConstantBuffers), SLOT(DSGetShaderResources), SLOT(DSGetShader),                \
	    SLOT(DSGetSamplers), SLOT(DSGetConstantBuffers), SLOT(CSGetShaderResources), SLOT(CSGetUnorderedAccessViews),  \
	    SLOT(CSGetShader), SLOT(CSGetSamplers), SLOT(CSGetConstantBuffers), SLOT(ClearState), SLOT(Flush),             \
	    SLOT(GetType), SLOT(GetContextFlags), SLOT(FinishCommandList), SLOT(CopySubresourceRegion1),                   \
	    SLOT(UpdateSubresource1), SLOT(DiscardResource), SLOT(DiscardView), SLOT(VSSetConstantBuffers1),               \
	    SLOT(HSSetConstantBuffers1), SLOT(DSSetConstantBuffers1), SLOT(GSSetConstantBuffers1),                         \
	    SLOT(PSSetConstantBuffers1), SLOT(CSSetConstantBuffers1), SLOT(VSGetConstantBuffers1),                         \
	    SLOT(HSGetConstantBuffers1), SLOT(DSGetConstantBuffers1), SLOT(GSGetConstantBuffers1),                         \
	    SLOT(PSGetConstantBuffers1), SLOT(CSGetConstantBuffers1), SLOT(SwapDeviceContextState), SLOT(ClearView),       \
	    SLOT(DiscardView1)

#define HOOKED_CONTEXT_DETOUR(Method) ContextDetour<&ID3D11DeviceContext1Vtbl::Method>()
#define HOOKED_CONTEXT_TRAMPOLINE(Method) ContextTrampoline<&ID3D11DeviceContext1Vtbl::Method>()
#define HOOKED_CONTEXT_COUNT_ONE(Method) 1

constexpr int kContextSlotCheck[] = {HOOKED_CONTEXT_VTABLE_ENTRIES(HOOKED_CONTEXT_COUNT_ONE, 1)};
static_assert(sizeof(kContextSlotCheck) / sizeof(kContextSlotCheck[0]) ==
                  sizeof(ID3D11DeviceContext1Vtbl) / sizeof(void *),
              "ID3D11DeviceContext1Vtbl slot table does not match SDK vtable layout");

// Detour Release forwards to HackerContext::Release without holding
// context_map's lock; TrampolineRelease erases entries before delete this.
const struct ID3D11DeviceContext1Vtbl detour_vtable = {
    HOOKED_CONTEXT_VTABLE_ENTRIES(HOOKED_CONTEXT_DETOUR, ContextDetour<&ID3D11DeviceContext1Vtbl::Release>())};

CONST_VTBL struct ID3D11DeviceContext1Vtbl trampoline_vtable = {
    HOOKED_CONTEXT_VTABLE_ENTRIES(HOOKED_CONTEXT_TRAMPOLINE, TrampolineRelease)};

#undef HOOKED_CONTEXT_COUNT_ONE
#undef HOOKED_CONTEXT_TRAMPOLINE
#undef HOOKED_CONTEXT_DETOUR
#undef HOOKED_CONTEXT_VTABLE_ENTRIES

bool supports_context1(ID3D11DeviceContext1 *context)
{
	if (context == nullptr || context->lpVtbl == nullptr || context->lpVtbl->QueryInterface == nullptr)
		return false;

	ID3D11DeviceContext1 *context1_probe = nullptr;
	const HRESULT hr =
	    context->lpVtbl->QueryInterface(context, IID_ID3D11DeviceContext1, reinterpret_cast<void **>(&context1_probe));
	if (SUCCEEDED(hr) && context1_probe != nullptr)
	{
		context1_probe->lpVtbl->Release(context1_probe);
		return true;
	}
	return false;
}

bool install_hooks(ID3D11DeviceContext1 *context)
{
	if (context == nullptr || context->lpVtbl == nullptr)
		return false;
	if (hooks_rollback_incomplete.load(std::memory_order_acquire))
		return false;

	// Hooks should only be installed once as they will affect all contexts.
	return hooks_once.Execute(
	    [context]() -> bool
	    {
		    if (hooks_rollback_incomplete.load(std::memory_order_acquire))
			    return false;

		    // Probe whether the underlying context actually implements
		    // ID3D11DeviceContext1 so downlevel ID3D11DeviceContext vtables are
		    // never read past sizeof(ID3D11DeviceContextVtbl).
		    const bool has_context1 = supports_context1(context);
		    SnapshotVtable<struct ID3D11DeviceContextVtbl>(orig_vtable, context->lpVtbl, has_context1);

		    // Deduplicate COM target addresses so Win32 MSVC ICF entry points
		    // folded across vtable slots are never hooked twice.
		    VtableHookInstaller<CNktHookLib> installer(cHookMgr, 144);
		    installer.HookVtable<struct ID3D11DeviceContextVtbl>(orig_vtable, context->lpVtbl, detour_vtable,
			                                                     has_context1);
		    if (installer.Failed())
		    {
			    if (!installer.Rollback())
			    {
				    hooks_rollback_incomplete.store(true, std::memory_order_release);
				    LogInfo("HookedContext::install_hooks: partial rollback left %zu active hook(s); disabling retry\n",
					        installer.HookedTargetCount());
			    }
			    return false;
		    }
		    return true;
	    });
}
} // namespace

void register_hooked_context_alias(ID3D11DeviceContext1 *orig_context, ID3D11DeviceContext1 *hacker_context)
{
	if (!hooks_once.IsInstalled() || !orig_context || !hacker_context)
		return;

	context_map.InsertAlias(orig_context, hacker_context);
}

ID3D11DeviceContext1 *lookup_hooked_context(ID3D11DeviceContext1 *orig_context)
{
	if (!hooks_once.IsInstalled())
		return nullptr;

	return static_cast<ID3D11DeviceContext1 *>(context_map.Lookup(orig_context));
}

ID3D11DeviceContext1 *hook_context(ID3D11DeviceContext1 *orig_context, ID3D11DeviceContext1 *hacker_context)
{
	if (!orig_context || !hacker_context || !install_hooks(orig_context))
		return nullptr;

	auto slot = context_map.Insert(orig_context, hacker_context);
	auto *trampoline_context = new ID3D11DeviceContext1Trampoline();
	trampoline_context->lpVtbl = &trampoline_vtable;
	trampoline_context->orig_this = orig_context;
	trampoline_context->slot = std::move(slot);

	return reinterpret_cast<ID3D11DeviceContext1 *>(trampoline_context);
}

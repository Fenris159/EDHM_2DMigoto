// Include before util.h (or any header that includes util.h) to get pretty
// version of LockResourceCreationMode:
#include "lock.h"

#include "ConfigurationSession.h"

#include "CommandList.h"
#include "ConfigurationLifetime.h"
#include "Hunting.h"
#include "Override.h"
#include "PersistentSettingsStore.h"
#include "ShaderRegex.h"
#include "globals.h"
#include "input.h"
#include "profiling.h"

namespace
{
void ResetCommandList(CommandList &list)
{
	list.SetSourceCommandList(nullptr);
	list.clear();
}

void BeginParseResetCallback(void *context)
{
	ResetLoadedConfiguration(static_cast<HackerDevice *>(context));
}

void FinalizeParseCallback(void *)
{
	PropagateDeferredBindFlags();
	RefreshRuntimeFeatureFlags();
}

void AbortParseCleanupCallback(void *)
{
	ClearCommandListParseRegistries();
}
} // namespace

void ClearCommandListParseRegistries()
{
	ResetCommandListParseRegistries();
}

void ResetLoadedConfiguration(HackerDevice *device)
{
	const ConfigurationWriteLock configuration;
	if (!configuration.owns_lock())
		return;

	// Drop profiling pointers before parsing can replace command storage.
	Profiling::clear();
	Profiling::text.clear();

	// Clear override saves, active transitions, and pending post command lists
	// before destroying key bindings, presets, or global variables.
	OverrideSave.Reset(device);
	ClearPendingShaderRegexUnlinks();

	// Clear key bindings (whose KeyOverride listeners own command lists and
	// hold raw CommandListVariable / CustomResource pointers).
	ClearKeyBindings();

	// Clear parse-only raw-pointer registries before any command lists or
	// custom resources are cleared.
	ClearCommandListParseRegistries();

	// Clear derived index caches and command-list-bearing config containers
	// strictly before their pointees (ShaderRegex groups, pools, resources,
	// and global variables).
	if (G)
	{
		G->mTextureOverrideDrawIndexMap.clear();
		G->mTextureOverrideDrawVertexMap.clear();
		G->mFuzzyTextureOverrides.clear();

		ResetCommandList(G->present_command_list);
		ResetCommandList(G->post_present_command_list);
		ResetCommandList(G->clear_rtv_command_list);
		ResetCommandList(G->post_clear_rtv_command_list);
		ResetCommandList(G->clear_dsv_command_list);
		ResetCommandList(G->post_clear_dsv_command_list);
		ResetCommandList(G->clear_uav_uint_command_list);
		ResetCommandList(G->post_clear_uav_uint_command_list);
		ResetCommandList(G->clear_uav_float_command_list);
		ResetCommandList(G->post_clear_uav_float_command_list);
		ResetCommandList(G->constants_command_list);
		ResetCommandList(G->post_constants_command_list);

		G->mTextureOverrideMap.clear();
		// Clear ShaderOverrides before ShaderRegex groups because regex-linked
		// command lists inside mShaderOverrideMap point into shader_regex_groups.
		G->mShaderOverrideMap.clear();
	}

	shader_regex_group_index.clear();
	shader_regex_groups.clear();
	shader_regex_hash = 0;

	explicitCommandListSections.clear();
	customShaders.clear();
	presetOverrides.clear();

	// Clear pools strictly before customResources and command_list_globals:
	// PoolElement holds raw pointers into both registries.
	customResourcePools.clear();
	customResources.clear();

	auto &settings_store = GetPersistentSettingsStore();
	settings_store.WithVariablesLock(
	    [&]
	    {
		    settings_store.ClearVariablesLocked();
		    command_list_globals.clear();
	    });

	ClearParsedIniSections();

	if (G)
	{
		G->iniParamsReserved = 0;
		G->implicit_post_checktextureoverride_used = false;
		RefreshRuntimeFeatureFlags();
	}
}

ConfigurationParseScope::ConfigurationParseScope(HackerDevice *device)
    : core_(&BeginParseResetCallback, &FinalizeParseCallback, &AbortParseCleanupCallback, device)
{
}

ConfigurationParseScope::~ConfigurationParseScope() noexcept = default;

void ConfigurationParseScope::Finalize()
{
	core_.Finalize();
}

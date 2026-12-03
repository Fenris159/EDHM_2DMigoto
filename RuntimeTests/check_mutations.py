"""Verify regression sensitivity against real native runtime behavior."""

from __future__ import annotations

from pathlib import Path

from mutation_engine import MutationSpec, RuntimeTestsExeTarget, SuiteConfig, run_suite


ROOT = Path(__file__).resolve().parent.parent


def get_mutations(root: Path = ROOT) -> tuple[MutationSpec, ...]:
    directx = root / "DirectX11"
    command_list = directx / "CommandList.cpp"
    pool_preview_overlay = directx / "PoolPreviewOverlay.h"
    view_resolver = directx / "ResourceViewResolver.cpp"
    settings = directx / "IniHandler.cpp"
    settings_store = directx / "PersistentSettingsStore.cpp"
    config_session = directx / "ConfigurationSession.cpp"
    profiling = directx / "profiling.cpp"
    resource_hash = directx / "ResourceHash.cpp"
    globals_header = directx / "globals.h"
    context_header = directx / "HackerContext.h"
    frame_analysis = directx / "FrameAnalysis.cpp"
    return (
        MutationSpec(
            "empty-groups",
            command_list,
            '\tif (tree->tokens.empty())\n\t\tthrow CommandListSyntaxError(L"Expression inside parentheses must not be empty", 0);',
            "",
        ),
        MutationSpec(
            "resource-final-release",
            resource_hash,
            "\t\t\tG->mResources.erase(resource);",
            "\t\t\t// Deliberate break: leave stale metadata after final release.",
        ),
        MutationSpec(
            "resource-retirement--state",
            resource_hash,
            "resource_registry_active.store(false);",
            "resource_registry_active.store(true);",
        ),
        MutationSpec(
            "resource-retirement--owner",
            globals_header,
            "\t\tRetireResourceRegistry();",
            "\t\t// Deliberate break: destroy registry without retiring callbacks.",
        ),
        MutationSpec(
            "leading-dot",
            command_list,
            "std::isdigit(remain[0]) || remain[0] == L'.'",
            "std::isdigit(remain[0])",
        ),
        MutationSpec(
            "pending-save",
            settings_store,
            "\tlast_save_time_.store(now_seconds, std::memory_order_relaxed);\n\tif (!NeedsSave())\n\t\treturn true;",
            "\tlast_save_time_.store(now_seconds, std::memory_order_relaxed);\n\tif (!NeedsSave())\n\t\treturn true;\n\tdirty_flags_.store(0u, std::memory_order_relaxed);",
        ),
        MutationSpec(
            "pool-reset",
            command_list,
            "src.type == ResourceCopyTargetType::POOL || src.type == ResourceCopyTargetType::EMPTY",
            "src.type == ResourceCopyTargetType::POOL",
        ),
        MutationSpec(
            "constant-stride",
            command_list,
            "new_desc.StructureByteStride = 0;",
            "new_desc.StructureByteStride = 8;",
        ),
        MutationSpec(
            "reference-order",
            command_list,
            "DeferBindFlagsPropagation(src_custom_resource, dst.GetCustomResource(nullptr));",
            "DeferBindFlagsPropagation(nullptr, nullptr);",
        ),
        MutationSpec(
            "reference-cycles",
            command_list,
            "return pool->PropagateFlags(extra_bind_flags, extra_misc_flags);",
            "return pool->PropagateFlags(extra_bind_flags, extra_misc_flags);\n"
            "\tmisc_flags = (D3D11_RESOURCE_MISC_FLAG)(misc_flags | extra_misc_flags);",
        ),
        MutationSpec(
            "pool-metadata",
            command_list,
            "metadata_query.Overlay().ResolvePoolResource(custom_resource_pool, id, false, true);",
            "custom_resource_pool->GetResource(id, false, false, false);",
        ),
        MutationSpec(
            "pool-identifiers",
            command_list,
            "const size_t pool_length = FindResourceCopyTargetTokenEnd(remain, 1);",
            "const size_t pool_length = FindVariableTokenEnd(remain, 1);",
        ),
        MutationSpec(
            "store-values",
            command_list,
            "copy_end = ((value_end + stride - 1) / stride) * stride;",
            "copy_offset = value_offset;\n\t\tcopy_end = value_end;",
        ),
        MutationSpec(
            "store-views",
            command_list,
            "src_resource.Attach(src.GetResource(state, src_view.GetAddressOf(), nullptr, nullptr, nullptr, nullptr, nullptr));",
            "src_resource.Attach(src.GetResource(state, src_view.GetAddressOf(), nullptr, nullptr, nullptr, nullptr, nullptr));\n"
            "\tif (src_view)\n\t\tsrc_view->AddRef();",
        ),
        MutationSpec(
            "store-failure",
            command_list,
            'LogInfo("StoreCommand: Failed to acquire readback buffer\\n");',
            'LogInfo("StoreCommand: Failed to acquire readback buffer\\n");\n\t\tvar->fval = 0;',
        ),
        MutationSpec(
            "region-copy",
            command_list,
            "UINT buf_dst_size = region_size;",
            "UINT buf_dst_size = 0;",
        ),
        MutationSpec(
            "region-views",
            command_list,
            "view_request.allow_source_view_reuse = !region_size && !has_custom_overrides;",
            "view_request.explicit_region = false;\n\t\tview_request.allow_source_view_reuse = !has_custom_overrides;",
        ),
        MutationSpec(
            "region-cb",
            command_list,
            "buf_src_size = region_extent;",
            "buf_src_size = region_extent;\n"
            "\t\tif (src.type == ResourceCopyTargetType::CONSTANT_BUFFER)\n"
            "\t\t\tbuf_dst_size = min(buf_dst_size, 256U);",
        ),
        MutationSpec(
            "settings-lifecycle",
            settings_store,
            "unknown_state_.Remember(name, value);",
            'unknown_state_.Remember(L"$wrong", value);',
        ),
        MutationSpec(
            "settings-atomic",
            settings_store,
            "if (failed)\n\t{\n\t\tDeleteFileImpl(temporary, true);",
            "if (failed)\n\t{\n"
            "\t\tHANDLE damaged = CreateFileW(destination, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, "
            "nullptr, TRUNCATE_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);\n"
            "\t\tif (damaged != INVALID_HANDLE_VALUE)\n\t\t\tCloseHandle(damaged);\n"
            "\t\tDeleteFileImpl(temporary, true);",
        ),
        MutationSpec(
            "constants-order",
            settings,
            'ParseCommandList(L"Constants", &G->constants_command_list, &G->post_constants_command_list, nullptr);',
            'ParseCommandList(L"Constants", &G->constants_command_list, &G->post_constants_command_list, nullptr);\n'
            "\tstd::reverse(G->constants_command_list.commands.begin(), G->constants_command_list.commands.end());",
        ),
        MutationSpec(
            "ini-sections",
            settings,
            "if (warn_duplicates == 2)",
            "if (warn_duplicates != 2)",
        ),
        MutationSpec(
            "if-conditions",
            command_list,
            "if (expression.evaluate(state) != 0.0f)",
            "if (expression.evaluate(state) == 0.0f)",
        ),
        MutationSpec(
            "expression-grammar",
            command_list,
            "transform_operators_recursive(&tree, exponent_operators, ARRAYSIZE(exponent_operators), true, false);",
            "transform_operators_recursive(&tree, exponent_operators, ARRAYSIZE(exponent_operators), false, false);",
        ),
        MutationSpec(
            "profiling-collections",
            profiling,
            "Profiling::text.clear();\n\tProfiling::clear();\n}",
            "Profiling::text.clear();\n}",
        ),
        MutationSpec(
            "profiling-reload",
            config_session,
            "// Drop profiling pointers before parsing can replace command storage.\n\tProfiling::clear();",
            "// Deliberate break: retain old profiling pointers during reload.",
        ),
        MutationSpec(
            "matching-diagnostics",
            resource_hash,
            "if (matches->empty() || G->fuzzy_match_alongside_hash)",
            "if (matches->empty())",
        ),
        MutationSpec(
            "view-reuse",
            view_resolver,
            "\treturn typed;\n}",
            "\treturn {};\n}",
        ),
        MutationSpec(
            "view-descriptors",
            view_resolver,
            "if (!ResourceViewResolver::SameViewDesc(actual, expected))",
            "if (actual.Format == DXGI_FORMAT_UNKNOWN && !ResourceViewResolver::SameViewDesc(actual, expected))",
        ),
        MutationSpec(
            "view-cache-metadata",
            view_resolver,
            "if (key_.has_value() && *key_ == requested_key && ResourceViewResolver::ViewMatchesResource(view_, resource))\n"
            "\t\t{\n\t\t\tif (Profiling::mode == Profiling::Mode::SUMMARY)",
            "if (key_.has_value() && key_->target_kind == requested_key.target_kind && ResourceViewResolver::ViewMatchesResource(view_, resource))\n"
            "\t\t{\n\t\t\tif (Profiling::mode == Profiling::Mode::SUMMARY)",
        ),
        MutationSpec(
            "view-ownership",
            view_resolver,
            "\treturn typed;\n}",
            "\ttyped->AddRef();\n\treturn typed;\n}",
        ),
        MutationSpec(
            "view-failure",
            command_list,
            "if (!resolved_view && ResourceViewResolver::RequiresPipelineView(effective_target))\n\t\treturn;",
            "if (!resolved_view && dst_custom_resource && ResourceViewResolver::RequiresPipelineView(effective_target))\n\t\treturn;",
        ),
        MutationSpec(
            "region-cb-small",
            command_list,
            "else if (buf_dst_size)",
            "else if (buf_dst_size && offset)",
        ),
        MutationSpec(
            "view-clear",
            view_resolver,
            "\t\tif (!explicit_dsv)\n"
            "\t\t{\n"
            "\t\t\tMicrosoft::WRL::ComPtr<ID3D11UnorderedAccessView> uav;\n"
            "\t\t\tif (SUCCEEDED(existing_view->QueryInterface(IID_PPV_ARGS(&uav))))\n"
            "\t\t\t\treturn WritableClearView{WritableViewKind::UnorderedAccess, ResolvedView::Owned(uav.Detach())};\n"
            "\t\t}\n"
            "\t}",
            "\t\tif (!explicit_dsv)\n"
            "\t\t{\n"
            "\t\t\tMicrosoft::WRL::ComPtr<ID3D11UnorderedAccessView> uav;\n"
            "\t\t\tif (SUCCEEDED(existing_view->QueryInterface(IID_PPV_ARGS(&uav))))\n"
            "\t\t\t\treturn WritableClearView{WritableViewKind::UnorderedAccess, ResolvedView::Owned(uav.Detach())};\n"
            "\t\t}\n"
            "\t\treturn {};\n"
            "\t}",
        ),
        MutationSpec(
            "pool-learned-flags",
            command_list,
            "const CustomResource *custom_resource = resolved_dst.resource;",
            "const CustomResource *custom_resource = GetCustomResource(nullptr);",
        ),
        MutationSpec(
            "pool-scalar-precedence",
            command_list,
            "if (pool_length && remain[pool_length - 1] == L']')",
            "if (pool_length)",
        ),
        MutationSpec(
            "view-this-cache",
            command_list,
            "const bool allow_cache = !(options & ResourceCopyOptions::NO_VIEW_CACHE) && !src.forbid_view_cache;",
            "const bool allow_cache = dst.type != ResourceCopyTargetType::THIS_RESOURCE && !(options & ResourceCopyOptions::NO_VIEW_CACHE) && !src.forbid_view_cache;",
        ),
        MutationSpec(
            "profiling-zero-frame",
            profiling,
            "if (freeze || !frames)",
            "if (freeze)",
        ),
        MutationSpec(
            "profiling-zero-frame--commands",
            profiling,
            "if (freeze || !frames)\n\t\treturn;",
            "if (freeze || !frames)\n\t{\n\t\tfor (auto *command : command_lists_cmd_profiling)\n"
            "\t\t\tcommand->pre_executions = 0;\n\t\treturn;\n\t}",
        ),
        MutationSpec(
            "settings-deferred",
            settings,
            "\tGetUserConfigPath(migoto_path);",
            "\tif (G->gConfigInitialized || !G->gSkipEarlyIncludesLoad)\n\t\tGetUserConfigPath(migoto_path);",
        ),
        MutationSpec(
            "settings-save-update",
            settings_store,
            "pending.committed = true;",
            "dirty_flags_.store(0u, std::memory_order_relaxed);\n\tpending.committed = true;",
        ),
        MutationSpec(
            "region-vertex-bytes",
            command_list,
            "src_box.right = *src_offset + copy_size;",
            "src_box.right = *src_offset;",
        ),
        MutationSpec(
            "view-clear-integer",
            view_resolver,
            "if (!explicit_uav_uint && !explicit_dsv)",
            "if (!explicit_dsv)",
        ),
        MutationSpec(
            "metadata-static-variable",
            pool_preview_overlay,
            "\t\tif (state && state->pool_metadata_query && state->pool_preview_overlay)\n"
            "\t\t\treturn state->pool_preview_overlay->ResolveVariable(owner, live_variable);\n",
            "\t\t(void)state;\n\t\t(void)owner;\n",
        ),
        MutationSpec(
            "settings-batch-reload",
            context_header,
            "struct DispatchContext\n{\n\tConfigurationReadLock configuration;",
            "struct DispatchContext\n{",
        ),
        MutationSpec(
            "settings-save-reload",
            settings_store,
            "\tsave_lock_.emplace(store_);",
            "\t// Deliberate break: skip synchronization with an in-flight autosave.",
        ),
        MutationSpec(
            "view-clear-stencil",
            view_resolver,
            "const bool explicit_uav_uint = clear_spec.clear_uav_uint && !clear_spec.clear_depth && !clear_spec.clear_stencil;",
            "const bool explicit_uav_uint = clear_spec.clear_uav_uint;",
        ),
        MutationSpec(
            "analysis-reload--draw",
            frame_analysis,
            "\tconst ConfigurationReadLock configuration;\n\tupdate_per_draw_analyse_options();",
            "\tupdate_per_draw_analyse_options();",
        ),
        MutationSpec(
            "analysis-reload--update",
            frame_analysis,
            "\tconst ConfigurationReadLock configuration;\n\twchar_t filename[MAX_PATH];\n\tHRESULT hr;\n\n\tanalyse_options = G->cur_analyse_options;",
            "\twchar_t filename[MAX_PATH];\n\tHRESULT hr;\n\n\tanalyse_options = G->cur_analyse_options;",
        ),
        MutationSpec(
            "analysis-reload--explicit",
            frame_analysis,
            "\tconst ConfigurationReadLock configuration;\n\twchar_t filename[MAX_PATH];\n\tHRESULT hr;\n\n\tanalyse_options = options;",
            "\twchar_t filename[MAX_PATH];\n\tHRESULT hr;\n\n\tanalyse_options = options;",
        ),
        MutationSpec(
            "analysis-reload--playback",
            frame_analysis,
            "\tconst ConfigurationReadLock configuration;\n\tFrameAnalysisDeferredBuffersPtr deferred_buffers = nullptr;",
            "\tFrameAnalysisDeferredBuffersPtr deferred_buffers = nullptr;",
        ),
        MutationSpec(
            "missing-metadata",
            command_list,
            "*misc_flags = custom_resource ? custom_resource->misc_flags : static_cast<D3D11_RESOURCE_MISC_FLAG>(0);",
            "*misc_flags = custom_resource->misc_flags;",
        ),
        MutationSpec(
            "nested-metadata",
            pool_preview_overlay,
            "\t\t\tstate_.pool_metadata_query = true;",
            "\t\t\t// Deliberate break: evaluate nested indexes with ordinary pool reads.",
        ),
        MutationSpec(
            "metadata-resource",
            pool_preview_overlay,
            "\t\tif (state && state->pool_metadata_query && state->pool_preview_overlay)\n"
            "\t\t\treturn state->pool_preview_overlay->ResolvePoolResource(pool, id, template_lookup, is_assignment);",
            "\t\tif (state && state->pool_metadata_query && state->pool_preview_overlay)\n"
            "\t\t\treturn pool->resource_template;",
        ),
        MutationSpec(
            "metadata-lazy-index",
            pool_preview_overlay,
            "record->resource.pool_index = static_cast<int>(pool_index);",
            "record->resource.pool_index = -1;",
        ),
        MutationSpec(
            "metadata-fifo",
            pool_preview_overlay,
            "preview.allocate_slot_on_missing = live_root.allocate_slot_on_missing;",
            "preview.allocate_slot_on_missing = false;",
        ),
        MutationSpec(
            "metadata-expiration",
            pool_preview_overlay,
            "preview.last_expiration_run = live_root.last_expiration_run;",
            "preview.last_expiration_run = UINT32_MAX;",
        ),
        MutationSpec(
            "metadata-resource-identity",
            pool_preview_overlay,
            "record->AdoptInto(*live_resource);",
            "static_cast<void>(record);",
        ),
        MutationSpec(
            "metadata-hot-identity",
            pool_preview_overlay,
            "\t\t\tif (adopted || !resource.substantiated || live.resource != original_resource ||\n"
            "\t\t\t    live.view != original_view || live.device != original_device ||\n"
            "\t\t\t    live.substantiated != original_substantiated)\n"
            "\t\t\t\treturn;\n"
            "\t\t\tadopted = true;\n"
            "\t\t\t// Existing GPU objects and their live caches stay in place. Only\n"
            "\t\t\t// provisionally created or replaced runtime state needs transferring.\n"
            "\t\t\tif ((live.resource || live.view) && live.resource == resource.resource && live.view == resource.view)\n"
            "\t\t\t\treturn;\n",
            "\t\t\tif (!resource.substantiated || live.resource != original_resource ||\n"
            "\t\t\t    live.view != original_view || live.device != original_device ||\n"
            "\t\t\t    live.substantiated != original_substantiated)\n"
            "\t\t\t\treturn;\n",
        ),
        MutationSpec(
            "metadata-cached-spatial",
            pool_preview_overlay,
            "cached.cached_data_offset = source.handle_info->cached_data_offset;",
            "cached.cached_data_offset = 0;",
        ),
        MutationSpec(
            "metadata-static-pin",
            pool_preview_overlay,
            "if (owner && owner->ResolvePool() == owner && PoolOwnsResource(*owner, live_resource))",
            "if (owner)",
        ),
        MutationSpec(
            "metadata-alias",
            pool_preview_overlay,
            "\t\tCustomResourcePool *owner = live_resource->pool;\n"
            "\t\tif (owner && owner->ResolvePool() == owner && PoolOwnsResource(*owner, live_resource))\n"
            "\t\t\treturn GetPool(owner)->ResourceForIndex(live_resource->pool_index);\n",
            "",
        ),
        MutationSpec(
            "metadata-alias-expiration",
            pool_preview_overlay,
            "const CreationInfo created = creation_info.value_or(",
            "creation_info.reset();\n\t\t\tconst CreationInfo created = creation_info.value_or(",
        ),
        MutationSpec(
            "metadata-alias-expiration--destination",
            command_list,
            "\t\tCustomResource *custom_resource = resolved_dst.resource;\n\t\tif (!custom_resource)\n\t\t\treturn;\n",
            "\t\tCustomResource *custom_resource = GetCustomResource(state, true);\n\t\tif (!custom_resource)\n\t\t\treturn;\n",
        ),
        MutationSpec(
            "metadata-destination-key-spatial",
            command_list,
            "\t\tresolved_dst.CommitDestinationKey();",
            "\t\t// Deliberate break: skip destination key restoration.",
        ),
        MutationSpec(
            "metadata-destination-key-fifo",
            command_list,
            "\t\tresolved_dst.CommitDestinationKey();",
            "\t\t// Deliberate break: skip destination key restoration.",
        ),
    )


def build_config(root: Path = ROOT) -> SuiteConfig:
    resolved_root = Path(root).resolve()
    return SuiteConfig(
        root=resolved_root,
        output_dir=resolved_root / ".quality" / "runtime-mutations",
        target=RuntimeTestsExeTarget.default(resolved_root),
        mutations=get_mutations(resolved_root),
    )


def main() -> None:
    run_suite(build_config())


if __name__ == "__main__":
    main()

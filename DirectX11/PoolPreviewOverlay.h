#pragma once

#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

#include "CommandList.h"

// Lazy, self-contained preview overlay for pool metadata queries.
//
// A cold `ref` copy source may query its destination's bind/misc flags before
// substantiating, while the destination's dynamic pool index can evaluate nested
// pool variables, pool resources, spatial/region hashes, and STATIC aliases.
// Evaluating those expressions against detached clones keeps live pool elements,
// mappings, expiration state, and templates untouched (including when an
// `unless_null` copy is skipped), while preserving provisional GPU resources for
// one-time adoption if the copy is accepted.
//
// On the normal hot path no overlay is allocated: CommandListState::pool_preview_overlay
// stays nullptr unless a cold metadata query actually runs.
class PoolPreviewOverlay
{
  public:
	// Stack guard installed by ResourceCopyOperation::run(). Keeps hot-path cost
	// to saving/restoring two pointers with zero heap allocation; if a cold
	// metadata query materializes an overlay, this scope keeps it alive until the
	// copy finishes so accepted copies can adopt provisional GPU resources and
	// skipped copies automatically release them.
	class Scope
	{
	  public:
		explicit Scope(CommandListState &state) noexcept
		    : state_(state), previous_overlay_(state.pool_preview_overlay), previous_slot_(state.pool_preview_slot)
		{
			if (!state_.pool_metadata_query)
			{
				state_.pool_preview_overlay = nullptr;
				state_.pool_preview_slot = &owned_overlay_;
			}
		}

		~Scope()
		{
			state_.pool_preview_overlay = previous_overlay_;
			state_.pool_preview_slot = previous_slot_;
		}

		Scope(const Scope &) = delete;
		Scope &operator=(const Scope &) = delete;
		Scope(Scope &&) = delete;
		Scope &operator=(Scope &&) = delete;

	  private:
		CommandListState &state_;
		PoolPreviewOverlay *previous_overlay_;
		std::unique_ptr<PoolPreviewOverlay> *previous_slot_;
		std::unique_ptr<PoolPreviewOverlay> owned_overlay_;
	};

	// Stack guard installed around a metadata query (e.g. ResourceCopyTarget::BindFlags
	// on a dynamically indexed pool target). Lazily allocates the overlay into the
	// enclosing Scope slot when present, or owns it locally for standalone queries.
	class QueryScope
	{
	  public:
		explicit QueryScope(CommandListState &state)
		    : state_(state), previous_query_(state.pool_metadata_query), previous_overlay_(state.pool_preview_overlay)
		{
			if (!state_.pool_preview_overlay)
			{
				auto overlay = std::make_unique<PoolPreviewOverlay>();
				state_.pool_preview_overlay = overlay.get();
				if (state_.pool_preview_slot)
					*state_.pool_preview_slot = std::move(overlay);
				else
					local_overlay_ = std::move(overlay);
			}
			state_.pool_metadata_query = true;
		}

		~QueryScope()
		{
			state_.pool_metadata_query = previous_query_;
			if (local_overlay_)
				state_.pool_preview_overlay = previous_overlay_;
		}

		QueryScope(const QueryScope &) = delete;
		QueryScope &operator=(const QueryScope &) = delete;
		QueryScope(QueryScope &&) = delete;
		QueryScope &operator=(QueryScope &&) = delete;

		PoolPreviewOverlay &Overlay() const noexcept
		{
			return *state_.pool_preview_overlay;
		}

	  private:
		CommandListState &state_;
		bool previous_query_;
		PoolPreviewOverlay *previous_overlay_;
		std::unique_ptr<PoolPreviewOverlay> local_overlay_;
	};

	PoolPreviewOverlay() = default;
	~PoolPreviewOverlay() = default;
	PoolPreviewOverlay(const PoolPreviewOverlay &) = delete;
	PoolPreviewOverlay &operator=(const PoolPreviewOverlay &) = delete;
	PoolPreviewOverlay(PoolPreviewOverlay &&) = delete;
	PoolPreviewOverlay &operator=(PoolPreviewOverlay &&) = delete;

	// Create a standalone detached preview pool snapshot (used by CustomResourcePool::CreateMetadataPreview).
	static std::unique_ptr<CustomResourcePool> CreateDetachedPool(const CustomResourcePool &pool)
	{
		const CustomResourcePool *root = ResolveConstRoot(pool);
		auto preview = std::make_unique<PreviewPool>(nullptr);
		PopulatePreviewPool(*preview, *root);
		return preview;
	}

	// Unified access seam for ResourceCopyTarget: routes metadata queries through
	// the active overlay, adopts provisional GPU resources on normal reads when an
	// overlay was materialized, and stays a single null-check on the hot path.
	static CustomResource *AccessStaticResource(CommandListState *state, CustomResource *live_resource,
	                                            bool is_assignment)
	{
		if (!live_resource || !state || !state->pool_preview_overlay)
			return live_resource;
		if (state->pool_metadata_query)
			return state->pool_preview_overlay->ResolveResource(live_resource);
		if (!is_assignment)
			state->pool_preview_overlay->AdoptResource(live_resource);
		return live_resource;
	}

	static CustomResource *AccessPoolResource(CommandListState *state, CustomResourcePool *pool, float id,
	                                          bool template_lookup, bool is_assignment)
	{
		if (state && state->pool_metadata_query && state->pool_preview_overlay)
			return state->pool_preview_overlay->ResolvePoolResource(pool, id, template_lookup, is_assignment);
		CustomResource *resource = pool->GetResource(id, template_lookup, false, is_assignment);
		if (state && !is_assignment && state->pool_preview_overlay)
			state->pool_preview_overlay->AdoptResource(resource);
		return resource;
	}

	static CommandListVariable *AccessStaticVariable(CommandListState *state, CustomResourcePool *owner,
	                                                 CommandListVariable *live_variable)
	{
		if (state && state->pool_metadata_query && state->pool_preview_overlay)
			return state->pool_preview_overlay->ResolveVariable(owner, live_variable);
		return live_variable;
	}

	static CommandListVariable *AccessPoolVariable(CommandListState *state, CustomResourcePool *pool, float id,
	                                               bool template_lookup, bool is_assignment)
	{
		if (state && state->pool_metadata_query && state->pool_preview_overlay)
			return state->pool_preview_overlay->ResolvePoolVariable(pool, id, template_lookup, is_assignment);
		return pool->GetVariable(id, template_lookup, false, is_assignment);
	}

	static unsigned AccessLastFrame(CommandListState *state, CustomResourcePool *pool, float id, bool use_ring_index)
	{
		if (state && state->pool_metadata_query && state->pool_preview_overlay)
			return state->pool_preview_overlay->ResolveLastFrame(pool, id, use_ring_index);
		return pool->GetLastUpdateFrame(id, use_ring_index);
	}

	CustomResource *ResolveResource(CustomResource *live_resource)
	{
		if (!live_resource)
			return nullptr;
		CustomResourcePool *owner = live_resource->pool;
		if (owner && owner->ResolvePool() == owner && PoolOwnsResource(*owner, live_resource))
			return GetPool(owner)->ResourceForIndex(live_resource->pool_index);
		auto &record = standalone_resources_[live_resource];
		if (!record)
		{
			record = std::make_unique<PreviewResourceRecord>(*live_resource, true);
			records_by_preview_[&record->resource] = record.get();
		}
		return &record->resource;
	}

	CustomResource *ResolvePoolResource(CustomResourcePool *pool, float id, bool template_lookup, bool is_assignment)
	{
		return GetPool(pool)->GetResource(id, template_lookup, false, is_assignment);
	}

	CommandListVariable *ResolveVariable(CustomResourcePool *owner, CommandListVariable *live_variable)
	{
		if (!live_variable)
			return nullptr;
		if (owner && owner->ResolvePool() == owner)
		{
			if (CommandListVariable *preview = FindMatchingVariable(*GetPool(owner), live_variable, *owner))
				return preview;
		}
		// A pin whose owning pool became a proxy still names the old physical
		// variable, just as ordinary STATIC evaluation does.
		auto &preview = standalone_variables_[live_variable];
		if (!preview)
			preview = live_variable->CloneForMetadata();
		return preview.get();
	}

	CommandListVariable *ResolvePoolVariable(CustomResourcePool *pool, float id, bool template_lookup,
	                                         bool is_assignment)
	{
		return GetPool(pool)->GetVariable(id, template_lookup, false, is_assignment);
	}

	unsigned ResolveLastFrame(CustomResourcePool *pool, float id, bool use_ring_index)
	{
		return GetPool(pool)->GetLastUpdateFrame(id, use_ring_index);
	}

	void ExpirePreviewResource(CustomResource *preview_resource, ID3D11Device *device, ID3D11DeviceContext *context)
	{
		if (!preview_resource)
			return;
		const bool will_expire =
		    preview_resource->resource && !preview_resource->is_null && preview_resource->device != device;
		preview_resource->expire(device, context);
		if (will_expire)
		{
			if (PreviewResourceRecord *record = FindRecord(preview_resource))
				record->CaptureCreationInfo();
		}
	}

	void SubstantiatePreviewResource(CustomResource *preview_resource, ID3D11Device *device, D3D11_BIND_FLAG bind_flags,
	                                 D3D11_RESOURCE_MISC_FLAG misc_flags)
	{
		if (!preview_resource)
			return;
		const bool will_create =
		    !preview_resource->substantiated && !preview_resource->resource && !preview_resource->view;
		PreviewResourceRecord *record = will_create ? FindRecord(preview_resource) : nullptr;
		if (record)
			record->PrepareInitialData();
		preview_resource->Substantiate(device, bind_flags, misc_flags);
		if (record)
			record->CaptureCreationInfo();
	}

	void AdoptResource(CustomResource *live_resource)
	{
		if (!live_resource)
			return;
		PreviewResourceRecord *record = nullptr;
		const auto pinned = standalone_resources_.find(live_resource);
		if (pinned != standalone_resources_.end())
			record = pinned->second.get();
		else if (live_resource->pool)
		{
			const auto found = pools_.find(live_resource->pool);
			if (found != pools_.end())
				record = found->second->RecordForIndex(live_resource->pool_index);
		}
		if (record)
			record->AdoptInto(*live_resource);
	}

  private:
	struct PreviewResourceRecord
	{
		struct CreationInfo
		{
			UINT stride = 0;
			UINT offset = 0;
			UINT buf_size = 0;
			DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
			bool is_null = true;
		};

		CustomResource resource;
		bool owns_initial_data = false;
		ID3D11Resource *original_resource = nullptr;
		ID3D11View *original_view = nullptr;
		ID3D11Device *original_device = nullptr;
		bool original_substantiated = false;
		bool adopted = false;
		std::optional<CreationInfo> creation_info;

		PreviewResourceRecord(const CustomResource &source, bool include_runtime)
		{
			resource.CopyMetadataFrom(source);
			resource.name = source.name;
			resource.pool = source.pool;
			resource.pool_index = source.pool_index;
			if (!include_runtime)
				return;
			original_resource = source.resource;
			original_view = source.view;
			original_device = source.device;
			original_substantiated = source.substantiated;
			resource.resource = source.resource;
			if (resource.resource)
				resource.resource->AddRef();
			resource.view = source.view;
			if (resource.view)
				resource.view->AddRef();
			resource.device = source.device;
			resource.is_null = source.is_null;
			resource.substantiated = source.substantiated;
			resource.stride = source.stride;
			resource.offset = source.offset;
			resource.buf_size = source.buf_size;
			resource.format = source.format;
			resource.source_stride = source.source_stride;
			if (source.handle_info)
			{
				resource.handle_info = std::make_unique<ResourceHandleInfo>();
				auto &cached = *resource.handle_info;
				cached.type = source.handle_info->type;
				cached.hash = source.handle_info->hash;
				cached.orig_hash = source.handle_info->orig_hash;
				cached.data_hash = source.handle_info->data_hash;
				cached.cached_data = source.handle_info->cached_data;
				cached.cached_data_offset = source.handle_info->cached_data_offset;
				cached.cached_data_size = source.handle_info->cached_data_size;
				if (cached.type == D3D11_RESOURCE_DIMENSION_TEXTURE2D)
					cached.desc2D = source.handle_info->desc2D;
				else if (cached.type == D3D11_RESOURCE_DIMENSION_TEXTURE3D)
					cached.desc3D = source.handle_info->desc3D;
			}
		}

		~PreviewResourceRecord()
		{
			if (owns_initial_data)
				free(resource.initial_data);
			// Prevent CustomResource::~CustomResource() from freeing borrowed
			// live initial_data or double-freeing our owned preview buffer.
			resource.initial_data = nullptr;
			resource.initial_data_size = 0;
		}

		PreviewResourceRecord(const PreviewResourceRecord &) = delete;
		PreviewResourceRecord &operator=(const PreviewResourceRecord &) = delete;
		PreviewResourceRecord(PreviewResourceRecord &&) = delete;
		PreviewResourceRecord &operator=(PreviewResourceRecord &&) = delete;

		void PrepareInitialData()
		{
			if (owns_initial_data)
				return;
			const void *borrowed = resource.initial_data;
			resource.initial_data = nullptr;
			owns_initial_data = true;
			if (borrowed && resource.initial_data_size)
			{
				resource.initial_data = malloc(resource.initial_data_size);
				if (!resource.initial_data)
					throw std::bad_alloc();
				memcpy(resource.initial_data, borrowed, resource.initial_data_size);
			}
		}

		void CaptureCreationInfo() noexcept
		{
			creation_info =
			    CreationInfo{resource.stride, resource.offset, resource.buf_size, resource.format, resource.is_null};
		}

		void AdoptInto(CustomResource &live)
		{
			if (adopted || !resource.substantiated || live.resource != original_resource ||
			    live.view != original_view || live.device != original_device ||
			    live.substantiated != original_substantiated)
				return;
			adopted = true;
			// Existing GPU objects and their live caches stay in place. Only
			// provisionally created or replaced runtime state needs transferring.
			if ((live.resource || live.view) && live.resource == resource.resource && live.view == resource.view)
				return;
			const CreationInfo created = creation_info.value_or(
			    CreationInfo{resource.stride, resource.offset, resource.buf_size, resource.format, resource.is_null});
			if (live.resource)
				live.resource->Release();
			if (live.view)
				live.view->Release();
			live.resource = resource.resource;
			resource.resource = nullptr;
			live.view = resource.view;
			resource.view = nullptr;
			if (resource.handle_info && !live.GetHandleInfo())
				live.handle_info = std::move(resource.handle_info);
			live.device = resource.device;
			live.is_null = created.is_null;
			live.substantiated = resource.substantiated;
			live.bind_flags = resource.bind_flags;
			live.misc_flags = resource.misc_flags;
			live.stride = created.stride;
			live.offset = created.offset;
			live.buf_size = created.buf_size;
			live.format = created.format;
			live.source_stride = resource.source_stride;
		}
	};

	using RecordRegistry = std::unordered_map<const CustomResource *, PreviewResourceRecord *>;

	class PreviewPool final : public CustomResourcePool
	{
	  public:
		explicit PreviewPool(RecordRegistry *record_registry) noexcept : record_registry_(record_registry) {}

		~PreviewPool() override = default;
		PreviewPool(const PreviewPool &) = delete;
		PreviewPool &operator=(const PreviewPool &) = delete;
		PreviewPool(PreviewPool &&) = delete;
		PreviewPool &operator=(PreviewPool &&) = delete;

		PreviewResourceRecord *RecordForIndex(int index) const noexcept
		{
			if (index < 0)
				return template_record_.get();
			const size_t slot = static_cast<size_t>(index);
			return slot < slot_records_.size() ? slot_records_[slot].get() : nullptr;
		}

		CustomResource *ResourceForIndex(int index) const noexcept
		{
			if (PreviewResourceRecord *record = RecordForIndex(index))
				return &record->resource;
			return nullptr;
		}

	  protected:
		CustomResource *AllocateElementResource(size_t pool_index, const wstring &resource_id) override
		{
			if (!resource_template)
				return nullptr;
			if (pool_index >= slot_records_.size())
				slot_records_.resize(pool_index + 1);
			auto record = std::make_unique<PreviewResourceRecord>(*resource_template, false);
			record->resource.name = resource_id;
			record->resource.pool = this;
			record->resource.pool_index = static_cast<int>(pool_index);
			CustomResource *result = &record->resource;
			RegisterRecord(record.get());
			slot_records_[pool_index] = std::move(record);
			return result;
		}

		CommandListVariable *AllocateElementVariable(const wstring &variable_id) override
		{
			if (!variable_template)
				return nullptr;
			auto variable = std::make_unique<CommandListVariable>(variable_id, variable_template->fval.load(),
			                                                      variable_template->flags);
			CommandListVariable *result = variable.get();
			owned_variables_.push_back(std::move(variable));
			return result;
		}

	  private:
		friend class PoolPreviewOverlay;

		void RegisterRecord(PreviewResourceRecord *record)
		{
			if (record_registry_ && record)
				(*record_registry_)[&record->resource] = record;
		}

		RecordRegistry *record_registry_ = nullptr;
		std::unique_ptr<PreviewResourceRecord> template_record_;
		std::vector<std::unique_ptr<PreviewResourceRecord>> slot_records_;
		std::vector<std::unique_ptr<CommandListVariable>> owned_variables_;
	};

	static const CustomResourcePool *ResolveConstRoot(const CustomResourcePool &pool) noexcept
	{
		const CustomResourcePool *root = &pool;
		while (root->source_pool)
			root = root->source_pool;
		return root;
	}

	static bool PoolOwnsResource(const CustomResourcePool &owner, const CustomResource *resource) noexcept
	{
		if (!resource)
			return false;
		if (resource->pool_index < 0)
			return owner.resource_template == resource;
		const size_t slot = static_cast<size_t>(resource->pool_index);
		return slot < owner.elements.size() && owner.elements[slot].resource == resource;
	}

	static CommandListVariable *FindMatchingVariable(const PreviewPool &preview,
	                                                 const CommandListVariable *live_variable,
	                                                 const CustomResourcePool &live_root) noexcept
	{
		if (live_variable == live_root.variable_template.get())
			return preview.variable_template.get();
		const size_t count =
		    (live_root.elements.size() < preview.elements.size()) ? live_root.elements.size() : preview.elements.size();
		for (size_t i = 0; i < count; ++i)
		{
			if (live_variable == live_root.elements[i].variable)
				return preview.elements[i].variable;
		}
		return nullptr;
	}

	static void PopulatePreviewPool(PreviewPool &preview, const CustomResourcePool &live_root)
	{
		preview.name = live_root.name;
		preview.index_type = live_root.index_type;
		preview.lazy_initialization = live_root.lazy_initialization;
		preview.element_type_switch_reset = live_root.element_type_switch_reset;
		preview.allocate_slot_on_missing = live_root.allocate_slot_on_missing;
		preview.expiration_timeout_frames = live_root.expiration_timeout_frames;
		preview.reset_expired_elements = live_root.reset_expired_elements;
		preview.read_refreshes_expiration = live_root.read_refreshes_expiration;
		preview.spatial_radius = live_root.spatial_radius;
		preview.pool_size = live_root.pool_size;
		preview.index_table = live_root.index_table;
		if (live_root.index_map)
			preview.index_map = std::make_unique<FlatHashMap<uint32_t, size_t>>(*live_root.index_map);
		preview.last_replacement_index = live_root.last_replacement_index;
		preview.last_expiration_run = live_root.last_expiration_run;

		if (live_root.resource_template)
		{
			preview.template_record_ = std::make_unique<PreviewResourceRecord>(*live_root.resource_template, true);
			preview.template_record_->resource.pool = &preview;
			preview.resource_template = &preview.template_record_->resource;
			preview.RegisterRecord(preview.template_record_.get());
		}
		if (live_root.variable_template)
			preview.variable_template = live_root.variable_template->CloneForMetadata();

		preview.elements = live_root.elements;
		preview.slot_records_.resize(preview.elements.size());
		for (size_t i = 0; i < preview.elements.size(); ++i)
		{
			PoolElement &element = preview.elements[i];
			if (element.resource)
			{
				preview.slot_records_[i] = std::make_unique<PreviewResourceRecord>(*element.resource, true);
				preview.slot_records_[i]->resource.pool = &preview;
				element.resource = &preview.slot_records_[i]->resource;
				preview.RegisterRecord(preview.slot_records_[i].get());
			}
			if (element.variable)
			{
				auto variable = element.variable->CloneForMetadata();
				element.variable = variable.get();
				preview.owned_variables_.push_back(std::move(variable));
			}
		}
	}

	PreviewPool *GetPool(CustomResourcePool *pool)
	{
		CustomResourcePool *root = pool->ResolvePool();
		auto &preview = pools_[root];
		if (!preview)
		{
			preview = std::make_unique<PreviewPool>(&records_by_preview_);
			PopulatePreviewPool(*preview, *root);
		}
		return preview.get();
	}

	PreviewResourceRecord *FindRecord(const CustomResource *preview_resource) const noexcept
	{
		const auto it = records_by_preview_.find(preview_resource);
		return it != records_by_preview_.end() ? it->second : nullptr;
	}

	std::unordered_map<CustomResourcePool *, std::unique_ptr<PreviewPool>> pools_;
	std::unordered_map<CustomResource *, std::unique_ptr<PreviewResourceRecord>> standalone_resources_;
	std::unordered_map<CommandListVariable *, std::unique_ptr<CommandListVariable>> standalone_variables_;
	RecordRegistry records_by_preview_;
};

#pragma once

#include <d3d11_1.h>
#include <climits>
#include <cstdint>
#include <optional>
#include <utility>

class HackerDevice;
enum class ResourceCopyTargetType : uint32_t;

// Compact value key capturing all view-descriptor inputs for an operation-owned
// ViewCacheSlot. A warm cache hit compares this key and resource identity with
// zero AddRef/Release and zero GetDesc() calls.
struct ViewCacheKey
{
	UINT stride = 0;
	UINT offset = 0;
	UINT extent = 0;
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
	ResourceCopyTargetType target_kind{};
	bool raw_mode = false;

	bool operator==(const ViewCacheKey &other) const noexcept
	{
		return stride == other.stride && offset == other.offset && extent == other.extent && format == other.format &&
		       target_kind == other.target_kind && raw_mode == other.raw_mode;
	}

	bool operator!=(const ViewCacheKey &other) const noexcept
	{
		return !(*this == other);
	}
};

// Bundles all view-resolution parameters with explicit, unambiguous buffer extent
// units: `offset` is the inclusive start byte offset and `exclusive_extent` is
// the exclusive end byte offset (the exposed byte range is [offset, exclusive_extent)).
struct ResourceViewRequest
{
	ResourceCopyTargetType target_kind{};
	UINT stride = 0;
	UINT offset = 0;
	UINT exclusive_extent = 0;
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
	bool raw_mode = false;
	bool allow_cache = true;
	bool explicit_region = false;
	bool allow_source_view_reuse = true;
	bool direct_source_borrow = false;
	bool verify_direct_borrow_resource = false;

	static ResourceViewRequest FromExclusiveExtent(ResourceCopyTargetType kind, UINT elem_stride, UINT byte_offset,
	                                               UINT end_extent, DXGI_FORMAT view_format, bool raw, bool cacheable,
	                                               bool is_region = false) noexcept
	{
		ResourceViewRequest req;
		req.target_kind = kind;
		req.stride = elem_stride;
		req.offset = byte_offset;
		req.exclusive_extent = end_extent;
		req.format = view_format;
		req.raw_mode = raw;
		req.allow_cache = cacheable;
		req.explicit_region = is_region;
		req.allow_source_view_reuse = !is_region;
		return req;
	}

	static ResourceViewRequest FromByteRange(ResourceCopyTargetType kind, UINT elem_stride, UINT byte_offset,
	                                         UINT byte_count, DXGI_FORMAT view_format, bool raw, bool cacheable,
	                                         bool is_region = true) noexcept
	{
		const UINT end_extent = (byte_count > UINT_MAX - byte_offset) ? UINT_MAX : (byte_offset + byte_count);
		return FromExclusiveExtent(kind, elem_stride, byte_offset, end_extent, view_format, raw, cacheable, is_region);
	}

	ViewCacheKey CacheKey() const noexcept
	{
		return ViewCacheKey{stride, offset, exclusive_extent, format, target_kind, raw_mode};
	}

	void NormalizeForResource(ResourceCopyTargetType source_kind, ID3D11Resource *resource, ID3D11View *source_view,
	                          UINT fallback_stride = 0) noexcept;
};

// Stack-allocated RAII handle for a resolved D3D11 view.
// Borrowed handles (warm cache hits and directly borrowed source views) perform
// zero heap allocation and zero AddRef/Release. Owned handles (NO_VIEW_CACHE,
// forbid_view_cache, explicit regions, or ephemeral clear views) deterministically
// Release() on scope exit.
class ResolvedView
{
  public:
	ResolvedView() noexcept = default;

	static ResolvedView Borrowed(ID3D11View *view) noexcept
	{
		return ResolvedView(view, false);
	}

	static ResolvedView Owned(ID3D11View *view) noexcept
	{
		return ResolvedView(view, view != nullptr);
	}

	~ResolvedView() noexcept
	{
		Reset();
	}

	ResolvedView(const ResolvedView &) = delete;
	ResolvedView &operator=(const ResolvedView &) = delete;

	ResolvedView(ResolvedView &&other) noexcept : view_(other.view_), owned_(other.owned_)
	{
		other.view_ = nullptr;
		other.owned_ = false;
	}

	ResolvedView &operator=(ResolvedView &&other) noexcept
	{
		if (this != &other)
		{
			Reset();
			view_ = other.view_;
			owned_ = other.owned_;
			other.view_ = nullptr;
			other.owned_ = false;
		}
		return *this;
	}

	ID3D11View *Get() const noexcept
	{
		return view_;
	}

	bool IsOwned() const noexcept
	{
		return owned_;
	}

	explicit operator bool() const noexcept
	{
		return view_ != nullptr;
	}

	ID3D11View *ReleaseOwnership() noexcept
	{
		ID3D11View *released = view_;
		view_ = nullptr;
		owned_ = false;
		return released;
	}

	void Reset() noexcept
	{
		if (owned_ && view_)
			view_->Release();
		view_ = nullptr;
		owned_ = false;
	}

  private:
	ResolvedView(ID3D11View *view, bool owned) noexcept : view_(view), owned_(owned) {}

	ID3D11View *view_ = nullptr;
	bool owned_ = false;
};

// Operation-owned RAII view cache slot (Rule of Five). Replaces raw cached_view
// pointers, ViewCacheParameters, and manual cleanup in ResourceCopyOperation.
class ViewCacheSlot
{
  public:
	ViewCacheSlot() noexcept = default;

	~ViewCacheSlot() noexcept
	{
		Invalidate();
	}

	ViewCacheSlot(const ViewCacheSlot &) = delete;
	ViewCacheSlot &operator=(const ViewCacheSlot &) = delete;

	ViewCacheSlot(ViewCacheSlot &&other) noexcept : view_(other.view_), key_(std::move(other.key_))
	{
		other.view_ = nullptr;
		other.key_.reset();
	}

	ViewCacheSlot &operator=(ViewCacheSlot &&other) noexcept
	{
		if (this != &other)
		{
			Invalidate();
			view_ = other.view_;
			key_ = std::move(other.key_);
			other.view_ = nullptr;
			other.key_.reset();
		}
		return *this;
	}

	void Invalidate() noexcept
	{
		if (view_)
		{
			view_->Release();
			view_ = nullptr;
		}
		key_.reset();
	}

	ID3D11View *Peek() const noexcept
	{
		return view_;
	}

	const std::optional<ViewCacheKey> &CachedKey() const noexcept
	{
		return key_;
	}

	// Reference-copy resolution: checks direct borrow, warm cache fast path
	// (single key compare + resource identity, zero AddRef/Release/GetDesc),
	// compatible source view reuse, and device factory creation.
	ResolvedView Resolve(ID3D11Device *device, HackerDevice *hacker_device, ID3D11Resource *resource,
	                     ID3D11View *src_view, const ResourceViewRequest &req);

	// Copy-destination resolution: reuses a matching cached view of the copied
	// resource or creates a compatible view through the device factory.
	ResolvedView ResolveForCopy(ID3D11Device *device, HackerDevice *hacker_device, ID3D11Resource *resource,
	                            const ResourceViewRequest &req);

  private:
	ID3D11View *view_ = nullptr;
	std::optional<ViewCacheKey> key_;
};

enum class WritableViewKind : uint8_t
{
	None = 0,
	RenderTarget,
	DepthStencil,
	UnorderedAccess,
};

struct ClearViewSpec
{
	bool clear_depth = false;
	bool clear_stencil = false;
	bool clear_uav_uint = false;
	ResourceCopyTargetType target_type{};
	UINT stride = 0;
	UINT offset = 0;
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
	UINT exclusive_extent = 0;
};

struct WritableClearView
{
	WritableViewKind kind = WritableViewKind::None;
	ResolvedView view;

	explicit operator bool() const noexcept
	{
		return kind != WritableViewKind::None && static_cast<bool>(view);
	}

	ID3D11RenderTargetView *AsRtv() const noexcept
	{
		return kind == WritableViewKind::RenderTarget ? static_cast<ID3D11RenderTargetView *>(view.Get()) : nullptr;
	}

	ID3D11DepthStencilView *AsDsv() const noexcept
	{
		return kind == WritableViewKind::DepthStencil ? static_cast<ID3D11DepthStencilView *>(view.Get()) : nullptr;
	}

	ID3D11UnorderedAccessView *AsUav() const noexcept
	{
		return kind == WritableViewKind::UnorderedAccess ? static_cast<ID3D11UnorderedAccessView *>(view.Get())
		                                                 : nullptr;
	}

	void Reset() noexcept
	{
		view.Reset();
		kind = WritableViewKind::None;
	}
};

namespace ResourceViewResolver
{
void NormalizeMetadata(ResourceCopyTargetType source_kind, ID3D11Resource *resource, ID3D11View *view, UINT &stride,
                       UINT &offset, UINT &exclusive_extent, DXGI_FORMAT &format, UINT fallback_stride = 0) noexcept;

ResourceCopyTargetType EquivTarget(ResourceCopyTargetType type) noexcept;
ResourceCopyTargetType EffectiveTarget(ResourceCopyTargetType target_type,
                                       ResourceCopyTargetType this_target_type) noexcept;
bool RequiresPipelineView(ResourceCopyTargetType target_kind) noexcept;
bool ViewMatchesResource(ID3D11View *view, ID3D11Resource *resource) noexcept;
bool IsPlanarVideoFormat(DXGI_FORMAT format) noexcept;
DXGI_FORMAT MakeDSVFormat(DXGI_FORMAT format) noexcept;
DXGI_FORMAT MakeNonDSVFormat(DXGI_FORMAT format) noexcept;
bool UAVSupportsFloatClear(ID3D11UnorderedAccessView *uav) noexcept;

D3D11_SHADER_RESOURCE_VIEW_DESC *FillResourceViewDesc(ID3D11Resource *resource,
                                                      D3D11_SHADER_RESOURCE_VIEW_DESC &view_desc,
                                                      const ResourceViewRequest &req, bool *planar = nullptr) noexcept;
D3D11_RENDER_TARGET_VIEW_DESC *FillResourceViewDesc(ID3D11Resource *resource, D3D11_RENDER_TARGET_VIEW_DESC &view_desc,
                                                    const ResourceViewRequest &req, bool *planar = nullptr) noexcept;
D3D11_DEPTH_STENCIL_VIEW_DESC *FillResourceViewDesc(ID3D11Resource *resource, D3D11_DEPTH_STENCIL_VIEW_DESC &view_desc,
                                                    const ResourceViewRequest &req, bool *planar = nullptr) noexcept;
D3D11_UNORDERED_ACCESS_VIEW_DESC *FillResourceViewDesc(ID3D11Resource *resource,
                                                       D3D11_UNORDERED_ACCESS_VIEW_DESC &view_desc,
                                                       const ResourceViewRequest &req, bool *planar = nullptr) noexcept;

void CanonicalizeViewDesc(D3D11_SHADER_RESOURCE_VIEW_DESC &desc, ID3D11Resource *resource) noexcept;
void CanonicalizeViewDesc(D3D11_RENDER_TARGET_VIEW_DESC &desc, ID3D11Resource *resource) noexcept;
void CanonicalizeViewDesc(D3D11_DEPTH_STENCIL_VIEW_DESC &desc, ID3D11Resource *resource) noexcept;
void CanonicalizeViewDesc(D3D11_UNORDERED_ACCESS_VIEW_DESC &desc, ID3D11Resource *resource) noexcept;

bool SameViewDesc(const D3D11_SHADER_RESOURCE_VIEW_DESC &a, const D3D11_SHADER_RESOURCE_VIEW_DESC &b) noexcept;
bool SameViewDesc(const D3D11_RENDER_TARGET_VIEW_DESC &a, const D3D11_RENDER_TARGET_VIEW_DESC &b) noexcept;
bool SameViewDesc(const D3D11_DEPTH_STENCIL_VIEW_DESC &a, const D3D11_DEPTH_STENCIL_VIEW_DESC &b) noexcept;
bool SameViewDesc(const D3D11_UNORDERED_ACCESS_VIEW_DESC &a, const D3D11_UNORDERED_ACCESS_VIEW_DESC &b) noexcept;

inline void ResetSharedView(ID3D11View *&shared_view) noexcept
{
	if (shared_view)
	{
		shared_view->Release();
		shared_view = nullptr;
	}
}

// Shared CustomResource::view resolution. Validates any retained shared view
// against active D3D11 descriptors because other commands may mutate it.
ResolvedView ResolveSharedView(ID3D11Device *device, HackerDevice *hacker_device, ID3D11Resource *resource,
                               ID3D11View *&shared_view, ID3D11View *src_view, const ResourceViewRequest &req);

// Probing and fallback synthesis of a writable RTV/DSV/UAV for ClearViewCommand.
WritableClearView AcquireWritableView(ID3D11Device *device, HackerDevice *hacker_device, ID3D11Resource *resource,
                                      ID3D11View *existing_view, const ClearViewSpec &clear_spec);
} // namespace ResourceViewResolver

// Include before util.h (or any header that includes util.h) to get pretty
// version of LockResourceCreationMode:
#include "lock.h"

#include "ResourceViewResolver.h"

#include <algorithm>
#include <climits>
#include <type_traits>
#include <wrl/client.h>

#include "CommandList.h"
#include "HackerDevice.h"
#include "ResourceHash.h"
#include "profiling.h"
#include "log.h"
#include "util.h"

namespace
{
template <typename DescType>
void FillOutBufferDescCommon(DescType *desc, UINT stride, UINT offset, DXGI_FORMAT format,
                             UINT exclusive_extent) noexcept
{
	// DX11 never uses ElementWidth (the element size comes from the DXGI format
	// or the buffer's StructureByteStride), only FirstElement and NumElements.
	if (stride)
	{
		// For typed buffer views, the view element size is determined by the
		// DXGI format, not by the buffer's original vertex/structure stride.
		if (format != DXGI_FORMAT_FORCE_UINT && format != DXGI_FORMAT_UNKNOWN)
		{
			stride = dxgi_format_size(format);
		}
		if (!stride)
		{
			// Unsupported typed formats have no element size. The view factory
			// rejects this empty descriptor without a CPU division by zero.
			desc->FirstElement = 0;
			desc->NumElements = 0;
			return;
		}
		desc->FirstElement = offset / stride;
		desc->NumElements = exclusive_extent > offset ? (exclusive_extent - offset) / stride : 0;
	}
	else
	{
		desc->FirstElement = 0;
		desc->NumElements = 1;
	}
}

bool RequiresRawView(ID3D11Buffer *buf, DXGI_FORMAT format) noexcept
{
	D3D11_BUFFER_DESC buf_desc{};

	buf->GetDesc(&buf_desc);
	if (!(buf_desc.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS))
		return false;

	// The buffer allows raw views, but that does not forbid typed access.
	// If the data format is unknown or R32_TYPELESS, raw access is required.
	switch (format)
	{
	case DXGI_FORMAT_UNKNOWN:
	case DXGI_FORMAT_R32_TYPELESS:
		return true;
	default:
		return false;
	}
}

D3D11_SHADER_RESOURCE_VIEW_DESC *FillOutBufferDesc(ID3D11Buffer *buf, D3D11_SHADER_RESOURCE_VIEW_DESC *desc,
                                                   const ResourceViewRequest &req) noexcept
{
	UINT stride = req.stride;
	if (req.raw_mode || RequiresRawView(buf, desc->Format))
	{
		desc->ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
		desc->BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
		desc->Format = DXGI_FORMAT_R32_TYPELESS;
		stride = 4;
		FillOutBufferDescCommon<D3D11_BUFFEREX_SRV>(&desc->BufferEx, stride, req.offset, desc->Format,
		                                            req.exclusive_extent);
	}
	else
	{
		desc->ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		FillOutBufferDescCommon<D3D11_BUFFER_SRV>(&desc->Buffer, stride, req.offset, desc->Format,
		                                          req.exclusive_extent);
	}
	return desc;
}

D3D11_RENDER_TARGET_VIEW_DESC *FillOutBufferDesc(ID3D11Buffer * /*buf*/, D3D11_RENDER_TARGET_VIEW_DESC *desc,
                                                 const ResourceViewRequest &req) noexcept
{
	desc->ViewDimension = D3D11_RTV_DIMENSION_BUFFER;
	FillOutBufferDescCommon<D3D11_BUFFER_RTV>(&desc->Buffer, req.stride, req.offset, desc->Format,
	                                          req.exclusive_extent);
	return desc;
}

D3D11_UNORDERED_ACCESS_VIEW_DESC *FillOutBufferDesc(ID3D11Buffer *buf, D3D11_UNORDERED_ACCESS_VIEW_DESC *desc,
                                                    const ResourceViewRequest &req) noexcept
{
	UINT stride = req.stride;
	desc->ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
	desc->Buffer.Flags = 0;

	if (req.raw_mode || RequiresRawView(buf, desc->Format))
	{
		desc->Buffer.Flags |= D3D11_BUFFER_UAV_FLAG_RAW;
		desc->Format = DXGI_FORMAT_R32_TYPELESS;
		stride = 4;
	}

	FillOutBufferDescCommon<D3D11_BUFFER_UAV>(&desc->Buffer, stride, req.offset, desc->Format, req.exclusive_extent);
	return desc;
}

D3D11_DEPTH_STENCIL_VIEW_DESC *FillOutBufferDesc(ID3D11Buffer * /*buf*/, D3D11_DEPTH_STENCIL_VIEW_DESC * /*desc*/,
                                                 const ResourceViewRequest & /*req*/) noexcept
{
	// Depth views do not support buffers.
	return nullptr;
}

D3D11_SHADER_RESOURCE_VIEW_DESC *FillOutTex1DDesc(D3D11_SHADER_RESOURCE_VIEW_DESC *view_desc,
                                                  const D3D11_TEXTURE1D_DESC *resource_desc,
                                                  DXGI_FORMAT format) noexcept
{
	view_desc->Format = ResourceViewResolver::MakeNonDSVFormat(format);

	if (resource_desc->ArraySize == 1)
	{
		view_desc->ViewDimension = D3D11_SRV_DIMENSION_TEXTURE1D;
		view_desc->Texture1D.MostDetailedMip = 0;
		view_desc->Texture1D.MipLevels = UINT_MAX;
	}
	else
	{
		view_desc->ViewDimension = D3D11_SRV_DIMENSION_TEXTURE1DARRAY;
		view_desc->Texture1DArray.MostDetailedMip = 0;
		view_desc->Texture1DArray.MipLevels = UINT_MAX;
		view_desc->Texture1DArray.FirstArraySlice = 0;
		view_desc->Texture1DArray.ArraySize = resource_desc->ArraySize;
	}

	return view_desc;
}

D3D11_RENDER_TARGET_VIEW_DESC *FillOutTex1DDesc(D3D11_RENDER_TARGET_VIEW_DESC *view_desc,
                                                const D3D11_TEXTURE1D_DESC *resource_desc, DXGI_FORMAT format) noexcept
{
	view_desc->Format = ResourceViewResolver::MakeNonDSVFormat(format);

	if (resource_desc->ArraySize == 1)
	{
		view_desc->ViewDimension = D3D11_RTV_DIMENSION_TEXTURE1D;
		view_desc->Texture1D.MipSlice = 0;
	}
	else
	{
		view_desc->ViewDimension = D3D11_RTV_DIMENSION_TEXTURE1DARRAY;
		view_desc->Texture1DArray.MipSlice = 0;
		view_desc->Texture1DArray.FirstArraySlice = 0;
		view_desc->Texture1DArray.ArraySize = resource_desc->ArraySize;
	}

	return view_desc;
}

D3D11_DEPTH_STENCIL_VIEW_DESC *FillOutTex1DDesc(D3D11_DEPTH_STENCIL_VIEW_DESC *view_desc,
                                                const D3D11_TEXTURE1D_DESC *resource_desc, DXGI_FORMAT format) noexcept
{
	view_desc->Format = ResourceViewResolver::MakeDSVFormat(format);

	if (resource_desc->ArraySize == 1)
	{
		view_desc->ViewDimension = D3D11_DSV_DIMENSION_TEXTURE1D;
		view_desc->Texture1D.MipSlice = 0;
	}
	else
	{
		view_desc->ViewDimension = D3D11_DSV_DIMENSION_TEXTURE1DARRAY;
		view_desc->Texture1DArray.MipSlice = 0;
		view_desc->Texture1DArray.FirstArraySlice = 0;
		view_desc->Texture1DArray.ArraySize = resource_desc->ArraySize;
	}

	return view_desc;
}

D3D11_UNORDERED_ACCESS_VIEW_DESC *FillOutTex1DDesc(D3D11_UNORDERED_ACCESS_VIEW_DESC *view_desc,
                                                   const D3D11_TEXTURE1D_DESC *resource_desc,
                                                   DXGI_FORMAT format) noexcept
{
	view_desc->Format = ResourceViewResolver::MakeNonDSVFormat(format);

	if (resource_desc->ArraySize == 1)
	{
		view_desc->ViewDimension = D3D11_UAV_DIMENSION_TEXTURE1D;
		view_desc->Texture1D.MipSlice = 0;
	}
	else
	{
		view_desc->ViewDimension = D3D11_UAV_DIMENSION_TEXTURE1DARRAY;
		view_desc->Texture1DArray.MipSlice = 0;
		view_desc->Texture1DArray.FirstArraySlice = 0;
		view_desc->Texture1DArray.ArraySize = resource_desc->ArraySize;
	}

	return view_desc;
}

D3D11_SHADER_RESOURCE_VIEW_DESC *FillOutTex2DDesc(D3D11_SHADER_RESOURCE_VIEW_DESC *view_desc,
                                                  const D3D11_TEXTURE2D_DESC *resource_desc,
                                                  DXGI_FORMAT format) noexcept
{
	view_desc->Format = ResourceViewResolver::MakeNonDSVFormat(format);

	if (resource_desc->MiscFlags & D3D11_RESOURCE_MISC_TEXTURECUBE)
	{
		if (resource_desc->ArraySize == 1)
		{
			view_desc->ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBE;
			view_desc->TextureCube.MostDetailedMip = 0;
			view_desc->TextureCube.MipLevels = UINT_MAX;
		}
		else
		{
			view_desc->ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBEARRAY;
			view_desc->TextureCubeArray.MostDetailedMip = 0;
			view_desc->TextureCubeArray.MipLevels = UINT_MAX;
			view_desc->TextureCubeArray.First2DArrayFace = 0;
			view_desc->TextureCubeArray.NumCubes = resource_desc->ArraySize / 6;
		}
	}
	else if (resource_desc->SampleDesc.Count == 1)
	{
		if (resource_desc->ArraySize == 1)
		{
			view_desc->ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			view_desc->Texture2D.MostDetailedMip = 0;
			view_desc->Texture2D.MipLevels = UINT_MAX;
		}
		else
		{
			view_desc->ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
			view_desc->Texture2DArray.MostDetailedMip = 0;
			view_desc->Texture2DArray.MipLevels = UINT_MAX;
			view_desc->Texture2DArray.FirstArraySlice = 0;
			view_desc->Texture2DArray.ArraySize = resource_desc->ArraySize;
		}
	}
	else
	{
		if (resource_desc->ArraySize == 1)
		{
			view_desc->ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMS;
		}
		else
		{
			view_desc->ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY;
			view_desc->Texture2DMSArray.FirstArraySlice = 0;
			view_desc->Texture2DMSArray.ArraySize = resource_desc->ArraySize;
		}
	}

	return view_desc;
}

D3D11_RENDER_TARGET_VIEW_DESC *FillOutTex2DDesc(D3D11_RENDER_TARGET_VIEW_DESC *view_desc,
                                                const D3D11_TEXTURE2D_DESC *resource_desc, DXGI_FORMAT format) noexcept
{
	view_desc->Format = ResourceViewResolver::MakeNonDSVFormat(format);

	if (resource_desc->SampleDesc.Count == 1)
	{
		if (resource_desc->ArraySize == 1)
		{
			view_desc->ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
			view_desc->Texture2D.MipSlice = 0;
		}
		else
		{
			view_desc->ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
			view_desc->Texture2DArray.MipSlice = 0;
			view_desc->Texture2DArray.FirstArraySlice = 0;
			view_desc->Texture2DArray.ArraySize = resource_desc->ArraySize;
		}
	}
	else
	{
		if (resource_desc->ArraySize == 1)
		{
			view_desc->ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DMS;
		}
		else
		{
			view_desc->ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY;
			view_desc->Texture2DMSArray.FirstArraySlice = 0;
			view_desc->Texture2DMSArray.ArraySize = resource_desc->ArraySize;
		}
	}

	return view_desc;
}

D3D11_DEPTH_STENCIL_VIEW_DESC *FillOutTex2DDesc(D3D11_DEPTH_STENCIL_VIEW_DESC *view_desc,
                                                const D3D11_TEXTURE2D_DESC *resource_desc, DXGI_FORMAT format) noexcept
{
	view_desc->Format = ResourceViewResolver::MakeDSVFormat(format);
	view_desc->Flags = 0;

	if (resource_desc->SampleDesc.Count == 1)
	{
		if (resource_desc->ArraySize == 1)
		{
			view_desc->ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
			view_desc->Texture2D.MipSlice = 0;
		}
		else
		{
			view_desc->ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DARRAY;
			view_desc->Texture2DArray.MipSlice = 0;
			view_desc->Texture2DArray.FirstArraySlice = 0;
			view_desc->Texture2DArray.ArraySize = resource_desc->ArraySize;
		}
	}
	else
	{
		if (resource_desc->ArraySize == 1)
		{
			view_desc->ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMS;
		}
		else
		{
			view_desc->ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY;
			view_desc->Texture2DMSArray.FirstArraySlice = 0;
			view_desc->Texture2DMSArray.ArraySize = resource_desc->ArraySize;
		}
	}

	return view_desc;
}

D3D11_UNORDERED_ACCESS_VIEW_DESC *FillOutTex2DDesc(D3D11_UNORDERED_ACCESS_VIEW_DESC *view_desc,
                                                   const D3D11_TEXTURE2D_DESC *resource_desc,
                                                   DXGI_FORMAT format) noexcept
{
	view_desc->Format = ResourceViewResolver::MakeNonDSVFormat(format);

	if (resource_desc->ArraySize == 1)
	{
		view_desc->ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
		view_desc->Texture2D.MipSlice = 0;
	}
	else
	{
		view_desc->ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
		view_desc->Texture2DArray.MipSlice = 0;
		view_desc->Texture2DArray.FirstArraySlice = 0;
		view_desc->Texture2DArray.ArraySize = resource_desc->ArraySize;
	}

	return view_desc;
}

D3D11_SHADER_RESOURCE_VIEW_DESC *FillOutTex3DDesc(D3D11_SHADER_RESOURCE_VIEW_DESC *view_desc,
                                                  DXGI_FORMAT format) noexcept
{
	view_desc->Format = ResourceViewResolver::MakeNonDSVFormat(format);

	view_desc->ViewDimension = D3D11_SRV_DIMENSION_TEXTURE3D;
	view_desc->Texture3D.MostDetailedMip = 0;
	view_desc->Texture3D.MipLevels = UINT_MAX;

	return view_desc;
}

D3D11_RENDER_TARGET_VIEW_DESC *FillOutTex3DDesc(D3D11_RENDER_TARGET_VIEW_DESC *view_desc, DXGI_FORMAT format) noexcept
{
	view_desc->Format = ResourceViewResolver::MakeNonDSVFormat(format);

	view_desc->ViewDimension = D3D11_RTV_DIMENSION_TEXTURE3D;
	view_desc->Texture3D.MipSlice = 0;
	view_desc->Texture3D.FirstWSlice = 0;
	view_desc->Texture3D.WSize = UINT_MAX;

	return view_desc;
}

D3D11_DEPTH_STENCIL_VIEW_DESC *FillOutTex3DDesc(D3D11_DEPTH_STENCIL_VIEW_DESC * /*view_desc*/,
                                                DXGI_FORMAT /*format*/) noexcept
{
	// DSV cannot be a Texture3D.
	return nullptr;
}

D3D11_UNORDERED_ACCESS_VIEW_DESC *FillOutTex3DDesc(D3D11_UNORDERED_ACCESS_VIEW_DESC *view_desc,
                                                   DXGI_FORMAT format) noexcept
{
	view_desc->Format = ResourceViewResolver::MakeNonDSVFormat(format);

	view_desc->ViewDimension = D3D11_UAV_DIMENSION_TEXTURE3D;
	view_desc->Texture3D.MipSlice = 0;
	view_desc->Texture3D.FirstWSlice = 0;
	view_desc->Texture3D.WSize = UINT_MAX;

	return view_desc;
}

template <typename DescType>
DescType *FillResourceViewDescImpl(ID3D11Resource *resource, DescType &view_desc, const ResourceViewRequest &req,
                                   bool *planar) noexcept
{
	if (!resource)
		return nullptr;

	D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
	DescType *pDesc = nullptr;
	resource->GetType(&dimension);

	switch (dimension)
	{
	case D3D11_RESOURCE_DIMENSION_BUFFER:
	{
		view_desc.Format = req.format;
		pDesc = FillOutBufferDesc(static_cast<ID3D11Buffer *>(resource), &view_desc, req);
		break;
	}
	case D3D11_RESOURCE_DIMENSION_TEXTURE1D:
	{
		D3D11_TEXTURE1D_DESC tex1d_desc{};
		static_cast<ID3D11Texture1D *>(resource)->GetDesc(&tex1d_desc);
		pDesc = FillOutTex1DDesc(&view_desc, &tex1d_desc, req.format);
		break;
	}
	case D3D11_RESOURCE_DIMENSION_TEXTURE2D:
	{
		D3D11_TEXTURE2D_DESC tex2d_desc{};
		static_cast<ID3D11Texture2D *>(resource)->GetDesc(&tex2d_desc);
		if (planar)
			*planar = ResourceViewResolver::IsPlanarVideoFormat(tex2d_desc.Format);
		pDesc = FillOutTex2DDesc(&view_desc, &tex2d_desc, req.format);
		break;
	}
	case D3D11_RESOURCE_DIMENSION_TEXTURE3D:
	{
		pDesc = FillOutTex3DDesc(&view_desc, req.format);
		break;
	}
	default:
		break;
	}

	return pDesc;
}

template <typename T> bool SameBufferElements(const T &a, const T &b) noexcept
{
	return a.FirstElement == b.FirstElement && a.NumElements == b.NumElements;
}

template <typename T> bool SameMipRange(const T &a, const T &b) noexcept
{
	return a.MostDetailedMip == b.MostDetailedMip && a.MipLevels == b.MipLevels;
}

template <typename T> bool SameArrayRange(const T &a, const T &b) noexcept
{
	return a.FirstArraySlice == b.FirstArraySlice && a.ArraySize == b.ArraySize;
}

template <typename T> bool SameMipArray(const T &a, const T &b) noexcept
{
	return a.MipSlice == b.MipSlice && SameArrayRange(a, b);
}

template <typename T> bool SameVolumeSlice(const T &a, const T &b) noexcept
{
	return a.MipSlice == b.MipSlice && a.FirstWSlice == b.FirstWSlice && a.WSize == b.WSize;
}

UINT GetResourceBindFlags(ID3D11Resource *resource) noexcept
{
	if (!resource)
		return 0;

	D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
	resource->GetType(&dimension);

	switch (dimension)
	{
	case D3D11_RESOURCE_DIMENSION_BUFFER:
	{
		D3D11_BUFFER_DESC desc{};
		static_cast<ID3D11Buffer *>(resource)->GetDesc(&desc);
		return desc.BindFlags;
	}
	case D3D11_RESOURCE_DIMENSION_TEXTURE1D:
	{
		D3D11_TEXTURE1D_DESC desc{};
		static_cast<ID3D11Texture1D *>(resource)->GetDesc(&desc);
		return desc.BindFlags;
	}
	case D3D11_RESOURCE_DIMENSION_TEXTURE2D:
	{
		D3D11_TEXTURE2D_DESC desc{};
		static_cast<ID3D11Texture2D *>(resource)->GetDesc(&desc);
		return desc.BindFlags;
	}
	case D3D11_RESOURCE_DIMENSION_TEXTURE3D:
	{
		D3D11_TEXTURE3D_DESC desc{};
		static_cast<ID3D11Texture3D *>(resource)->GetDesc(&desc);
		return desc.BindFlags;
	}
	default:
		return 0;
	}
}

HRESULT CreateDeviceView(ID3D11Device *device, ID3D11Resource *resource, const D3D11_SHADER_RESOURCE_VIEW_DESC *desc,
                         ID3D11ShaderResourceView **view)
{
	return device->CreateShaderResourceView(resource, desc, view);
}

HRESULT CreateDeviceView(ID3D11Device *device, ID3D11Resource *resource, const D3D11_RENDER_TARGET_VIEW_DESC *desc,
                         ID3D11RenderTargetView **view)
{
	return device->CreateRenderTargetView(resource, desc, view);
}

HRESULT CreateDeviceView(ID3D11Device *device, ID3D11Resource *resource, const D3D11_DEPTH_STENCIL_VIEW_DESC *desc,
                         ID3D11DepthStencilView **view)
{
	return device->CreateDepthStencilView(resource, desc, view);
}

HRESULT CreateDeviceView(ID3D11Device *device, ID3D11Resource *resource, const D3D11_UNORDERED_ACCESS_VIEW_DESC *desc,
                         ID3D11UnorderedAccessView **view)
{
	return device->CreateUnorderedAccessView(resource, desc, view);
}

template <typename ViewType, typename DescType>
ID3D11View *CreateTypedCompatibleView(ID3D11Device *device, HackerDevice *hacker_device, ID3D11Resource *resource,
                                      const ResourceViewRequest &req)
{
	if (!device || !resource)
		return nullptr;

	ViewType *view = nullptr;
	DescType view_desc{};
	DescType *pDesc = ResourceViewResolver::FillResourceViewDesc(resource, view_desc, req);

	const bool profile = Profiling::mode == Profiling::Mode::SUMMARY;
	Profiling::State timing{};
	if (profile)
	{
		++Profiling::resource_view_creation_overhead.count;
		Profiling::start(&timing);
	}
	const HRESULT hr = CreateDeviceView(device, resource, pDesc, &view);
	if (profile)
	{
		Profiling::end(&timing, &Profiling::resource_view_creation_overhead);
		if (SUCCEEDED(hr))
			++Profiling::resource_view_creation_overhead.hits;
	}
	if (FAILED(hr))
	{
		LogInfo("Resource copy CreateCompatibleView failed: %x\n", hr);
		if (pDesc)
			LogViewDesc(pDesc);
		LogResourceDesc(resource);
		return nullptr;
	}

	if (pDesc)
		LogDebugViewDesc(pDesc);
	if constexpr (std::is_same_v<ViewType, ID3D11UnorderedAccessView>)
	{
		if (hacker_device)
			hacker_device->GetTypedUavGuard().ObserveUnorderedAccessView(view);
	}

	return view;
}

ID3D11View *CreateCompatibleView(ID3D11Device *device, HackerDevice *hacker_device, ID3D11Resource *resource,
                                 const ResourceViewRequest &req)
{
	switch (req.target_kind)
	{
	case ResourceCopyTargetType::SHADER_RESOURCE:
		return CreateTypedCompatibleView<ID3D11ShaderResourceView, D3D11_SHADER_RESOURCE_VIEW_DESC>(
		    device, hacker_device, resource, req);
	case ResourceCopyTargetType::RENDER_TARGET:
		return CreateTypedCompatibleView<ID3D11RenderTargetView, D3D11_RENDER_TARGET_VIEW_DESC>(device, hacker_device,
		                                                                                        resource, req);
	case ResourceCopyTargetType::DEPTH_STENCIL_TARGET:
		return CreateTypedCompatibleView<ID3D11DepthStencilView, D3D11_DEPTH_STENCIL_VIEW_DESC>(device, hacker_device,
		                                                                                        resource, req);
	case ResourceCopyTargetType::UNORDERED_ACCESS_VIEW:
		return CreateTypedCompatibleView<ID3D11UnorderedAccessView, D3D11_UNORDERED_ACCESS_VIEW_DESC>(
		    device, hacker_device, resource, req);
	default:
		return nullptr;
	}
}

template <typename ViewType, typename DescType>
Microsoft::WRL::ComPtr<ID3D11View> CompatibleSourceViewTyped(ID3D11View *source_view, ID3D11Resource *resource,
                                                             const ResourceViewRequest &req)
{
	Microsoft::WRL::ComPtr<ViewType> typed;
	if (FAILED(source_view->QueryInterface(IID_PPV_ARGS(&typed))))
		return {};

	DescType expected{};
	DescType actual{};
	bool planar = false;
	if (!ResourceViewResolver::FillResourceViewDesc(resource, expected, req, &planar) || planar)
		return {};

	ResourceViewResolver::CanonicalizeViewDesc(expected, resource);
	typed->GetDesc(&actual);
	// Compare only fields belonging to the active view dimension.
	if (!ResourceViewResolver::SameViewDesc(actual, expected))
		return {};
	return typed;
}

Microsoft::WRL::ComPtr<ID3D11View> CompatibleSourceView(ResourceCopyTargetType target_kind, ID3D11View *view,
                                                        ID3D11Resource *resource, const ResourceViewRequest &req)
{
	if (!view || !ResourceViewResolver::ViewMatchesResource(view, resource))
		return {};

	switch (target_kind)
	{
	case ResourceCopyTargetType::SHADER_RESOURCE:
		return CompatibleSourceViewTyped<ID3D11ShaderResourceView, D3D11_SHADER_RESOURCE_VIEW_DESC>(view, resource,
		                                                                                            req);
	case ResourceCopyTargetType::RENDER_TARGET:
		return CompatibleSourceViewTyped<ID3D11RenderTargetView, D3D11_RENDER_TARGET_VIEW_DESC>(view, resource, req);
	case ResourceCopyTargetType::DEPTH_STENCIL_TARGET:
		return CompatibleSourceViewTyped<ID3D11DepthStencilView, D3D11_DEPTH_STENCIL_VIEW_DESC>(view, resource, req);
	case ResourceCopyTargetType::UNORDERED_ACCESS_VIEW:
		return CompatibleSourceViewTyped<ID3D11UnorderedAccessView, D3D11_UNORDERED_ACCESS_VIEW_DESC>(view, resource,
		                                                                                              req);
	case ResourceCopyTargetType::CUSTOM_RESOURCE:
		for (const auto kind :
		     {ResourceCopyTargetType::SHADER_RESOURCE, ResourceCopyTargetType::RENDER_TARGET,
		      ResourceCopyTargetType::DEPTH_STENCIL_TARGET, ResourceCopyTargetType::UNORDERED_ACCESS_VIEW})
		{
			auto compatible = CompatibleSourceView(kind, view, resource, req);
			if (compatible)
				return compatible;
		}
		return {};
	default:
		return {};
	}
}
} // namespace

void ResourceViewRequest::NormalizeForResource(ResourceCopyTargetType source_kind, ID3D11Resource *resource,
                                               ID3D11View *source_view, UINT fallback_stride) noexcept
{
	ResourceViewResolver::NormalizeMetadata(source_kind, resource, source_view, stride, offset, exclusive_extent,
	                                        format, fallback_stride);
}

ResolvedView ViewCacheSlot::Resolve(ID3D11Device *device, HackerDevice *hacker_device, ID3D11Resource *resource,
                                    ID3D11View *src_view, const ResourceViewRequest &req)
{
	if (!resource)
		return {};

	// Explicit regions or disabled caching cannot reuse or retain a cached view.
	if (req.explicit_region || !req.allow_cache)
		Invalidate();

	// Fast path: direct source-view borrow when source and destination share
	// an equivalent target kind with no region, raw override, or custom override.
	if (req.direct_source_borrow && !req.explicit_region && !req.raw_mode && req.allow_source_view_reuse && src_view &&
	    (!req.verify_direct_borrow_resource || ResourceViewResolver::ViewMatchesResource(src_view, resource)))
	{
		if (Profiling::mode == Profiling::Mode::SUMMARY)
			++Profiling::source_views_reused;
		return ResolvedView::Borrowed(src_view);
	}

	const ViewCacheKey requested_key = req.CacheKey();

	// Warm cache fast path: single key compare + resource identity check with
	// zero AddRef/Release and zero GetDesc() calls.
	if (view_)
	{
		if (key_.has_value() && *key_ == requested_key && ResourceViewResolver::ViewMatchesResource(view_, resource))
		{
			if (Profiling::mode == Profiling::Mode::SUMMARY)
				++Profiling::cached_views_reused;
			return ResolvedView::Borrowed(view_);
		}
		LogDebug("Resource copying: Releasing stale view cache\n");
		Invalidate();
	}

	// Compatible source-view reuse across different target kinds (e.g. CustomResource -> SRV).
	if (req.allow_source_view_reuse && !req.explicit_region && src_view)
	{
		Microsoft::WRL::ComPtr<ID3D11View> compatible = CompatibleSourceView(req.target_kind, src_view, resource, req);
		if (compatible)
		{
			if (Profiling::mode == Profiling::Mode::SUMMARY)
				++Profiling::source_views_reused;
			if (req.allow_cache)
			{
				view_ = compatible.Detach();
				key_ = requested_key;
				return ResolvedView::Borrowed(view_);
			}
			return ResolvedView::Owned(compatible.Detach());
		}
	}

	// Factory fallback: create a compatible view for the requested target kind.
	ID3D11View *created = CreateCompatibleView(device, hacker_device, resource, req);
	if (!created)
		return {};

	if (req.allow_cache && !req.explicit_region)
	{
		view_ = created;
		key_ = requested_key;
		return ResolvedView::Borrowed(view_);
	}
	return ResolvedView::Owned(created);
}

ResolvedView ViewCacheSlot::ResolveForCopy(ID3D11Device *device, HackerDevice *hacker_device, ID3D11Resource *resource,
                                           const ResourceViewRequest &req)
{
	if (!resource)
		return {};

	if (!req.allow_cache || req.explicit_region)
		Invalidate();

	const ViewCacheKey requested_key = req.CacheKey();
	if (view_)
	{
		if (key_.has_value() && *key_ == requested_key && ResourceViewResolver::ViewMatchesResource(view_, resource))
			return ResolvedView::Borrowed(view_);
		LogDebug("Resource copying: Releasing stale view cache\n");
		Invalidate();
	}

	ID3D11View *created = CreateCompatibleView(device, hacker_device, resource, req);
	if (!created)
		return {};

	if (req.allow_cache && !req.explicit_region)
	{
		view_ = created;
		key_ = requested_key;
		return ResolvedView::Borrowed(view_);
	}
	return ResolvedView::Owned(created);
}

namespace ResourceViewResolver
{
void NormalizeMetadata(ResourceCopyTargetType source_kind, ID3D11Resource *resource, ID3D11View *view, UINT &stride,
                       UINT &offset, UINT &exclusive_extent, DXGI_FORMAT &format, UINT fallback_stride) noexcept
{
	if (!resource)
		return;

	D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
	resource->GetType(&dimension);

	if (dimension == D3D11_RESOURCE_DIMENSION_BUFFER)
	{
		D3D11_BUFFER_DESC buf_desc{};
		static_cast<ID3D11Buffer *>(resource)->GetDesc(&buf_desc);

		if (exclusive_extent)
			exclusive_extent = (std::min)(exclusive_extent, buf_desc.ByteWidth);
		else
			exclusive_extent = buf_desc.ByteWidth;

		if (!stride)
			stride = buf_desc.StructureByteStride;
	}

	if (view)
	{
		switch (source_kind)
		{
		case ResourceCopyTargetType::SHADER_RESOURCE:
		{
			D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
			static_cast<ID3D11ShaderResourceView *>(view)->GetDesc(&desc);
			if (format == DXGI_FORMAT_UNKNOWN)
				format = desc.Format;
			if (!stride)
				stride = dxgi_format_size(format);
			if (!offset)
				offset = desc.Buffer.FirstElement * stride;
			if (!exclusive_extent)
				exclusive_extent = desc.Buffer.NumElements * stride + offset;
			break;
		}
		case ResourceCopyTargetType::RENDER_TARGET:
		{
			D3D11_RENDER_TARGET_VIEW_DESC desc{};
			static_cast<ID3D11RenderTargetView *>(view)->GetDesc(&desc);
			if (format == DXGI_FORMAT_UNKNOWN)
				format = desc.Format;
			if (!stride)
				stride = dxgi_format_size(format);
			if (!offset)
				offset = desc.Buffer.FirstElement * stride;
			if (!exclusive_extent)
				exclusive_extent = desc.Buffer.NumElements * stride + offset;
			break;
		}
		case ResourceCopyTargetType::DEPTH_STENCIL_TARGET:
		{
			D3D11_DEPTH_STENCIL_VIEW_DESC desc{};
			static_cast<ID3D11DepthStencilView *>(view)->GetDesc(&desc);
			if (format == DXGI_FORMAT_UNKNOWN)
				format = desc.Format;
			if (!stride)
				stride = dxgi_format_size(format);
			// Depth stencil targets cannot be buffers.
			break;
		}
		case ResourceCopyTargetType::UNORDERED_ACCESS_VIEW:
		{
			D3D11_UNORDERED_ACCESS_VIEW_DESC desc{};
			static_cast<ID3D11UnorderedAccessView *>(view)->GetDesc(&desc);
			if (format == DXGI_FORMAT_UNKNOWN)
				format = desc.Format;
			if (!stride)
				stride = dxgi_format_size(format);
			if (!offset)
				offset = desc.Buffer.FirstElement * stride;
			if (!exclusive_extent)
				exclusive_extent = desc.Buffer.NumElements * stride + offset;
			break;
		}
		default:
			break;
		}
	}
	else if (format == DXGI_FORMAT_UNKNOWN)
	{
		// Fall back to the texture resource description when no view is available
		// (for example, back buffers).
		switch (dimension)
		{
		case D3D11_RESOURCE_DIMENSION_TEXTURE1D:
		{
			D3D11_TEXTURE1D_DESC desc{};
			static_cast<ID3D11Texture1D *>(resource)->GetDesc(&desc);
			format = desc.Format;
			break;
		}
		case D3D11_RESOURCE_DIMENSION_TEXTURE2D:
		{
			D3D11_TEXTURE2D_DESC desc{};
			static_cast<ID3D11Texture2D *>(resource)->GetDesc(&desc);
			format = desc.Format;
			break;
		}
		case D3D11_RESOURCE_DIMENSION_TEXTURE3D:
		{
			D3D11_TEXTURE3D_DESC desc{};
			static_cast<ID3D11Texture3D *>(resource)->GetDesc(&desc);
			format = desc.Format;
			break;
		}
		default:
			break;
		}
	}

	if (!stride)
	{
		// Index buffers are unstructured and lack a view, but carry a DXGI format.
		stride = dxgi_format_size(format);

		// Constant buffers have neither a view nor a format; use the selected
		// region byte count when available, or the whole buffer extent otherwise.
		if (!stride)
			stride = fallback_stride ? fallback_stride : exclusive_extent;
	}
}

ResourceCopyTargetType EquivTarget(ResourceCopyTargetType type) noexcept
{
	switch (type)
	{
	case ResourceCopyTargetType::INI_PARAMS:
	case ResourceCopyTargetType::CURSOR_MASK:
	case ResourceCopyTargetType::CURSOR_COLOR:
		return ResourceCopyTargetType::SHADER_RESOURCE;
	case ResourceCopyTargetType::POOL:
		return ResourceCopyTargetType::CUSTOM_RESOURCE;
	default:
		return type;
	}
}

ResourceCopyTargetType EffectiveTarget(ResourceCopyTargetType target_type,
                                       ResourceCopyTargetType this_target_type) noexcept
{
	if (target_type == ResourceCopyTargetType::THIS_RESOURCE && this_target_type != ResourceCopyTargetType::INVALID)
		return EquivTarget(this_target_type);
	return EquivTarget(target_type);
}

bool RequiresPipelineView(ResourceCopyTargetType target_kind) noexcept
{
	return target_kind == ResourceCopyTargetType::SHADER_RESOURCE ||
	       target_kind == ResourceCopyTargetType::RENDER_TARGET ||
	       target_kind == ResourceCopyTargetType::DEPTH_STENCIL_TARGET ||
	       target_kind == ResourceCopyTargetType::UNORDERED_ACCESS_VIEW;
}

bool ViewMatchesResource(ID3D11View *view, ID3D11Resource *resource) noexcept
{
	if (!view || !resource)
		return false;

	ID3D11Resource *tmp_resource = nullptr;
	view->GetResource(&tmp_resource);
	if (!tmp_resource)
		return false;
	tmp_resource->Release();

	return tmp_resource == resource;
}

bool IsPlanarVideoFormat(DXGI_FORMAT format) noexcept
{
	switch (format)
	{
	case DXGI_FORMAT_NV12:
	case DXGI_FORMAT_P010:
	case DXGI_FORMAT_P016:
	case DXGI_FORMAT_420_OPAQUE:
	case DXGI_FORMAT_NV11:
	case DXGI_FORMAT_P208:
	case DXGI_FORMAT_V208:
	case DXGI_FORMAT_V408:
		return true;
	default:
		return false;
	}
}

DXGI_FORMAT MakeDSVFormat(DXGI_FORMAT format) noexcept
{
	switch (format)
	{
	case DXGI_FORMAT_R32G8X24_TYPELESS:
	case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
	case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
	case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
		return DXGI_FORMAT_D32_FLOAT_S8X24_UINT;

	case DXGI_FORMAT_R32_TYPELESS:
	case DXGI_FORMAT_D32_FLOAT:
	case DXGI_FORMAT_R32_FLOAT:
		return DXGI_FORMAT_D32_FLOAT;

	case DXGI_FORMAT_R24G8_TYPELESS:
	case DXGI_FORMAT_D24_UNORM_S8_UINT:
	case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
	case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
		return DXGI_FORMAT_D24_UNORM_S8_UINT;

	case DXGI_FORMAT_R16_TYPELESS:
	case DXGI_FORMAT_D16_UNORM:
	case DXGI_FORMAT_R16_UNORM:
		return DXGI_FORMAT_D16_UNORM;

	default:
		return EnsureNotTypeless(format);
	}
}

DXGI_FORMAT MakeNonDSVFormat(DXGI_FORMAT format) noexcept
{
	switch (format)
	{
	case DXGI_FORMAT_R32G8X24_TYPELESS:
	case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
	case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
	case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
		return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;

	case DXGI_FORMAT_R32_TYPELESS:
	case DXGI_FORMAT_D32_FLOAT:
	case DXGI_FORMAT_R32_FLOAT:
		return DXGI_FORMAT_R32_FLOAT;

	case DXGI_FORMAT_R24G8_TYPELESS:
	case DXGI_FORMAT_D24_UNORM_S8_UINT:
	case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
	case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
		return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;

	case DXGI_FORMAT_R16_TYPELESS:
	case DXGI_FORMAT_D16_UNORM:
	case DXGI_FORMAT_R16_UNORM:
		return DXGI_FORMAT_R16_UNORM;

	default:
		return EnsureNotTypeless(format);
	}
}

bool UAVSupportsFloatClear(ID3D11UnorderedAccessView *uav) noexcept
{
	if (!uav)
		return false;

	D3D11_UNORDERED_ACCESS_VIEW_DESC desc{};
	uav->GetDesc(&desc);

	switch (desc.Format)
	{
	case DXGI_FORMAT_UNKNOWN:
		return false;
	case DXGI_FORMAT_R32G32B32A32_FLOAT:
	case DXGI_FORMAT_R32G32B32_FLOAT:
	case DXGI_FORMAT_R16G16B16A16_FLOAT:
	case DXGI_FORMAT_R16G16B16A16_UNORM:
	case DXGI_FORMAT_R16G16B16A16_SNORM:
	case DXGI_FORMAT_R32G32_FLOAT:
	case DXGI_FORMAT_R10G10B10A2_UNORM:
	case DXGI_FORMAT_R11G11B10_FLOAT:
	case DXGI_FORMAT_R8G8B8A8_UNORM:
	case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
	case DXGI_FORMAT_R8G8B8A8_SNORM:
	case DXGI_FORMAT_R16G16_FLOAT:
	case DXGI_FORMAT_R16G16_UNORM:
	case DXGI_FORMAT_R16G16_SNORM:
	case DXGI_FORMAT_D32_FLOAT:
	case DXGI_FORMAT_R32_FLOAT:
	case DXGI_FORMAT_R8G8_UNORM:
	case DXGI_FORMAT_R8G8_SNORM:
	case DXGI_FORMAT_R16_FLOAT:
	case DXGI_FORMAT_D16_UNORM:
	case DXGI_FORMAT_R16_UNORM:
	case DXGI_FORMAT_R16_SNORM:
	case DXGI_FORMAT_R8_UNORM:
	case DXGI_FORMAT_R8_SNORM:
	case DXGI_FORMAT_A8_UNORM:
	case DXGI_FORMAT_R1_UNORM:
	case DXGI_FORMAT_R8G8_B8G8_UNORM:
	case DXGI_FORMAT_G8R8_G8B8_UNORM:
	case DXGI_FORMAT_B5G6R5_UNORM:
	case DXGI_FORMAT_B5G5R5A1_UNORM:
	case DXGI_FORMAT_B8G8R8A8_UNORM:
	case DXGI_FORMAT_B8G8R8X8_UNORM:
	case DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM:
	case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
	case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
	case DXGI_FORMAT_B4G4R4A4_UNORM:
		return true;
	default:
		return false;
	}
}

D3D11_SHADER_RESOURCE_VIEW_DESC *FillResourceViewDesc(ID3D11Resource *resource,
                                                      D3D11_SHADER_RESOURCE_VIEW_DESC &view_desc,
                                                      const ResourceViewRequest &req, bool *planar) noexcept
{
	return FillResourceViewDescImpl(resource, view_desc, req, planar);
}

D3D11_RENDER_TARGET_VIEW_DESC *FillResourceViewDesc(ID3D11Resource *resource, D3D11_RENDER_TARGET_VIEW_DESC &view_desc,
                                                    const ResourceViewRequest &req, bool *planar) noexcept
{
	return FillResourceViewDescImpl(resource, view_desc, req, planar);
}

D3D11_DEPTH_STENCIL_VIEW_DESC *FillResourceViewDesc(ID3D11Resource *resource, D3D11_DEPTH_STENCIL_VIEW_DESC &view_desc,
                                                    const ResourceViewRequest &req, bool *planar) noexcept
{
	return FillResourceViewDescImpl(resource, view_desc, req, planar);
}

D3D11_UNORDERED_ACCESS_VIEW_DESC *FillResourceViewDesc(ID3D11Resource *resource,
                                                       D3D11_UNORDERED_ACCESS_VIEW_DESC &view_desc,
                                                       const ResourceViewRequest &req, bool *planar) noexcept
{
	return FillResourceViewDescImpl(resource, view_desc, req, planar);
}

void CanonicalizeViewDesc(D3D11_SHADER_RESOURCE_VIEW_DESC &desc, ID3D11Resource *resource) noexcept
{
	if (!resource)
		return;

	if (desc.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE1D || desc.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE1DARRAY)
	{
		D3D11_TEXTURE1D_DESC texture{};
		static_cast<ID3D11Texture1D *>(resource)->GetDesc(&texture);
		if (desc.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE1D)
		{
			if (desc.Texture1D.MipLevels == UINT_MAX && texture.MipLevels > desc.Texture1D.MostDetailedMip)
				desc.Texture1D.MipLevels = texture.MipLevels - desc.Texture1D.MostDetailedMip;
		}
		else if (desc.Texture1DArray.MipLevels == UINT_MAX && texture.MipLevels > desc.Texture1DArray.MostDetailedMip)
		{
			desc.Texture1DArray.MipLevels = texture.MipLevels - desc.Texture1DArray.MostDetailedMip;
		}
	}
	else if (desc.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D ||
	         desc.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DARRAY ||
	         desc.ViewDimension == D3D11_SRV_DIMENSION_TEXTURECUBE ||
	         desc.ViewDimension == D3D11_SRV_DIMENSION_TEXTURECUBEARRAY)
	{
		D3D11_TEXTURE2D_DESC texture{};
		static_cast<ID3D11Texture2D *>(resource)->GetDesc(&texture);
		switch (desc.ViewDimension)
		{
		case D3D11_SRV_DIMENSION_TEXTURE2D:
			if (desc.Texture2D.MipLevels == UINT_MAX && texture.MipLevels > desc.Texture2D.MostDetailedMip)
				desc.Texture2D.MipLevels = texture.MipLevels - desc.Texture2D.MostDetailedMip;
			break;
		case D3D11_SRV_DIMENSION_TEXTURE2DARRAY:
			if (desc.Texture2DArray.MipLevels == UINT_MAX && texture.MipLevels > desc.Texture2DArray.MostDetailedMip)
				desc.Texture2DArray.MipLevels = texture.MipLevels - desc.Texture2DArray.MostDetailedMip;
			break;
		case D3D11_SRV_DIMENSION_TEXTURECUBE:
			if (desc.TextureCube.MipLevels == UINT_MAX && texture.MipLevels > desc.TextureCube.MostDetailedMip)
				desc.TextureCube.MipLevels = texture.MipLevels - desc.TextureCube.MostDetailedMip;
			break;
		case D3D11_SRV_DIMENSION_TEXTURECUBEARRAY:
			if (desc.TextureCubeArray.MipLevels == UINT_MAX &&
			    texture.MipLevels > desc.TextureCubeArray.MostDetailedMip)
				desc.TextureCubeArray.MipLevels = texture.MipLevels - desc.TextureCubeArray.MostDetailedMip;
			break;
		default:
			break;
		}
	}
	else if (desc.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE3D)
	{
		D3D11_TEXTURE3D_DESC texture{};
		static_cast<ID3D11Texture3D *>(resource)->GetDesc(&texture);
		if (desc.Texture3D.MipLevels == UINT_MAX && texture.MipLevels > desc.Texture3D.MostDetailedMip)
			desc.Texture3D.MipLevels = texture.MipLevels - desc.Texture3D.MostDetailedMip;
	}
}

void CanonicalizeViewDesc(D3D11_RENDER_TARGET_VIEW_DESC & /*desc*/, ID3D11Resource * /*resource*/) noexcept {}

void CanonicalizeViewDesc(D3D11_DEPTH_STENCIL_VIEW_DESC & /*desc*/, ID3D11Resource * /*resource*/) noexcept {}

void CanonicalizeViewDesc(D3D11_UNORDERED_ACCESS_VIEW_DESC & /*desc*/, ID3D11Resource * /*resource*/) noexcept {}

bool SameViewDesc(const D3D11_SHADER_RESOURCE_VIEW_DESC &a, const D3D11_SHADER_RESOURCE_VIEW_DESC &b) noexcept
{
	if (a.Format != b.Format || a.ViewDimension != b.ViewDimension)
		return false;
	switch (a.ViewDimension)
	{
	case D3D11_SRV_DIMENSION_BUFFER:
		return SameBufferElements(a.Buffer, b.Buffer);
	case D3D11_SRV_DIMENSION_BUFFEREX:
		return SameBufferElements(a.BufferEx, b.BufferEx) && a.BufferEx.Flags == b.BufferEx.Flags;
	case D3D11_SRV_DIMENSION_TEXTURE1D:
		return SameMipRange(a.Texture1D, b.Texture1D);
	case D3D11_SRV_DIMENSION_TEXTURE1DARRAY:
		return SameMipRange(a.Texture1DArray, b.Texture1DArray) && SameArrayRange(a.Texture1DArray, b.Texture1DArray);
	case D3D11_SRV_DIMENSION_TEXTURE2D:
		return SameMipRange(a.Texture2D, b.Texture2D);
	case D3D11_SRV_DIMENSION_TEXTURE2DARRAY:
		return SameMipRange(a.Texture2DArray, b.Texture2DArray) && SameArrayRange(a.Texture2DArray, b.Texture2DArray);
	case D3D11_SRV_DIMENSION_TEXTURE2DMS:
		return true;
	case D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY:
		return SameArrayRange(a.Texture2DMSArray, b.Texture2DMSArray);
	case D3D11_SRV_DIMENSION_TEXTURE3D:
		return SameMipRange(a.Texture3D, b.Texture3D);
	case D3D11_SRV_DIMENSION_TEXTURECUBE:
		return SameMipRange(a.TextureCube, b.TextureCube);
	case D3D11_SRV_DIMENSION_TEXTURECUBEARRAY:
		return SameMipRange(a.TextureCubeArray, b.TextureCubeArray) &&
		       a.TextureCubeArray.First2DArrayFace == b.TextureCubeArray.First2DArrayFace &&
		       a.TextureCubeArray.NumCubes == b.TextureCubeArray.NumCubes;
	default:
		return false;
	}
}

bool SameViewDesc(const D3D11_RENDER_TARGET_VIEW_DESC &a, const D3D11_RENDER_TARGET_VIEW_DESC &b) noexcept
{
	if (a.Format != b.Format || a.ViewDimension != b.ViewDimension)
		return false;
	switch (a.ViewDimension)
	{
	case D3D11_RTV_DIMENSION_BUFFER:
		return SameBufferElements(a.Buffer, b.Buffer);
	case D3D11_RTV_DIMENSION_TEXTURE1D:
		return a.Texture1D.MipSlice == b.Texture1D.MipSlice;
	case D3D11_RTV_DIMENSION_TEXTURE1DARRAY:
		return SameMipArray(a.Texture1DArray, b.Texture1DArray);
	case D3D11_RTV_DIMENSION_TEXTURE2D:
		return a.Texture2D.MipSlice == b.Texture2D.MipSlice;
	case D3D11_RTV_DIMENSION_TEXTURE2DARRAY:
		return SameMipArray(a.Texture2DArray, b.Texture2DArray);
	case D3D11_RTV_DIMENSION_TEXTURE2DMS:
		return true;
	case D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY:
		return SameArrayRange(a.Texture2DMSArray, b.Texture2DMSArray);
	case D3D11_RTV_DIMENSION_TEXTURE3D:
		return SameVolumeSlice(a.Texture3D, b.Texture3D);
	default:
		return false;
	}
}

bool SameViewDesc(const D3D11_DEPTH_STENCIL_VIEW_DESC &a, const D3D11_DEPTH_STENCIL_VIEW_DESC &b) noexcept
{
	if (a.Format != b.Format || a.ViewDimension != b.ViewDimension || a.Flags != b.Flags)
		return false;
	switch (a.ViewDimension)
	{
	case D3D11_DSV_DIMENSION_TEXTURE1D:
		return a.Texture1D.MipSlice == b.Texture1D.MipSlice;
	case D3D11_DSV_DIMENSION_TEXTURE1DARRAY:
		return SameMipArray(a.Texture1DArray, b.Texture1DArray);
	case D3D11_DSV_DIMENSION_TEXTURE2D:
		return a.Texture2D.MipSlice == b.Texture2D.MipSlice;
	case D3D11_DSV_DIMENSION_TEXTURE2DARRAY:
		return SameMipArray(a.Texture2DArray, b.Texture2DArray);
	case D3D11_DSV_DIMENSION_TEXTURE2DMS:
		return true;
	case D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY:
		return SameArrayRange(a.Texture2DMSArray, b.Texture2DMSArray);
	default:
		return false;
	}
}

bool SameViewDesc(const D3D11_UNORDERED_ACCESS_VIEW_DESC &a, const D3D11_UNORDERED_ACCESS_VIEW_DESC &b) noexcept
{
	if (a.Format != b.Format || a.ViewDimension != b.ViewDimension)
		return false;
	switch (a.ViewDimension)
	{
	case D3D11_UAV_DIMENSION_BUFFER:
		return SameBufferElements(a.Buffer, b.Buffer) && a.Buffer.Flags == b.Buffer.Flags;
	case D3D11_UAV_DIMENSION_TEXTURE1D:
		return a.Texture1D.MipSlice == b.Texture1D.MipSlice;
	case D3D11_UAV_DIMENSION_TEXTURE1DARRAY:
		return SameMipArray(a.Texture1DArray, b.Texture1DArray);
	case D3D11_UAV_DIMENSION_TEXTURE2D:
		return a.Texture2D.MipSlice == b.Texture2D.MipSlice;
	case D3D11_UAV_DIMENSION_TEXTURE2DARRAY:
		return SameMipArray(a.Texture2DArray, b.Texture2DArray);
	case D3D11_UAV_DIMENSION_TEXTURE3D:
		return SameVolumeSlice(a.Texture3D, b.Texture3D);
	default:
		return false;
	}
}

ResolvedView ResolveSharedView(ID3D11Device *device, HackerDevice *hacker_device, ID3D11Resource *resource,
                               ID3D11View *&shared_view, ID3D11View *src_view, const ResourceViewRequest &req)
{
	if (!resource)
		return {};

	// Explicit regions, custom format/stride overrides, or disabled caching
	// cannot retain a previous shared view.
	if (req.explicit_region || !req.allow_source_view_reuse || !req.allow_cache)
		ResetSharedView(shared_view);

	// Fast path: direct source-view borrow when source and destination share
	// an equivalent target kind with no region, raw override, or custom override.
	if (req.direct_source_borrow && !req.explicit_region && !req.raw_mode && req.allow_source_view_reuse && src_view &&
	    (!req.verify_direct_borrow_resource || ViewMatchesResource(src_view, resource)))
	{
		if (Profiling::mode == Profiling::Mode::SUMMARY)
			++Profiling::source_views_reused;
		if (!req.allow_cache)
		{
			ResetSharedView(shared_view);
			return req.target_kind == ResourceCopyTargetType::CUSTOM_RESOURCE ? ResolvedView{}
			                                                                  : ResolvedView::Borrowed(src_view);
		}
		if (shared_view != src_view)
		{
			ResetSharedView(shared_view);
			shared_view = src_view;
			shared_view->AddRef();
		}
		return ResolvedView::Borrowed(shared_view);
	}

	// Custom resources share their view across commands. Validate the current
	// active descriptor rather than trusting an operation-local cache key.
	if (shared_view)
	{
		Microsoft::WRL::ComPtr<ID3D11View> compatible =
		    CompatibleSourceView(req.target_kind, shared_view, resource, req);
		if (compatible)
		{
			if (Profiling::mode == Profiling::Mode::SUMMARY)
				++Profiling::cached_views_reused;
			if (compatible.Get() != shared_view)
			{
				ResetSharedView(shared_view);
				shared_view = compatible.Detach();
			}
			return ResolvedView::Borrowed(shared_view);
		}
		LogDebug("Resource copying: Releasing stale view cache\n");
		ResetSharedView(shared_view);
	}

	// Try reusing a compatible source view.
	if (req.allow_source_view_reuse && !req.explicit_region && src_view)
	{
		Microsoft::WRL::ComPtr<ID3D11View> compatible = CompatibleSourceView(req.target_kind, src_view, resource, req);
		if (compatible)
		{
			if (Profiling::mode == Profiling::Mode::SUMMARY)
				++Profiling::source_views_reused;
			if (req.allow_cache)
			{
				ResetSharedView(shared_view);
				shared_view = compatible.Detach();
				return ResolvedView::Borrowed(shared_view);
			}
			if (req.target_kind == ResourceCopyTargetType::CUSTOM_RESOURCE)
				return {};
			return ResolvedView::Owned(compatible.Detach());
		}
	}

	// Factory fallback (returns nullptr for CUSTOM_RESOURCE, which retains
	// metadata until a concrete pipeline target requests its interface).
	ID3D11View *created = CreateCompatibleView(device, hacker_device, resource, req);
	if (!created)
		return {};

	if (req.allow_cache && !req.explicit_region)
	{
		ResetSharedView(shared_view);
		shared_view = created;
		return ResolvedView::Borrowed(shared_view);
	}
	return ResolvedView::Owned(created);
}

WritableClearView AcquireWritableView(ID3D11Device *device, HackerDevice *hacker_device, ID3D11Resource *resource,
                                      ID3D11View *existing_view, const ClearViewSpec &clear_spec)
{
	if (!resource)
		return {};

	// Hexadecimal clear values set clear_uav_uint during INI parsing even when
	// the command explicitly targets depth or stencil. Explicit depth/stencil
	// selection therefore takes precedence over clear_uav_uint.
	const bool explicit_uav_uint = clear_spec.clear_uav_uint && !clear_spec.clear_depth && !clear_spec.clear_stencil;
	const bool explicit_dsv = !explicit_uav_uint && (clear_spec.clear_depth || clear_spec.clear_stencil);

	// Custom resources may retain readable or writable views. Probe only the
	// writable interfaces permitted by the clear specification.
	if (existing_view)
	{
		if (!explicit_uav_uint && !explicit_dsv)
		{
			Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv;
			if (SUCCEEDED(existing_view->QueryInterface(IID_PPV_ARGS(&rtv))))
				return WritableClearView{WritableViewKind::RenderTarget, ResolvedView::Owned(rtv.Detach())};
		}
		if (!explicit_uav_uint)
		{
			Microsoft::WRL::ComPtr<ID3D11DepthStencilView> dsv;
			if (SUCCEEDED(existing_view->QueryInterface(IID_PPV_ARGS(&dsv))))
				return WritableClearView{WritableViewKind::DepthStencil, ResolvedView::Owned(dsv.Detach())};
		}
		if (!explicit_dsv)
		{
			Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> uav;
			if (SUCCEEDED(existing_view->QueryInterface(IID_PPV_ARGS(&uav))))
				return WritableClearView{WritableViewKind::UnorderedAccess, ResolvedView::Owned(uav.Detach())};
		}
	}

	// No usable writable view was present (for example, a retained SRV or an
	// RTV under an explicit integer UAV clear). Synthesize one through the
	// unified view descriptor and factory path.
	UINT stride = clear_spec.stride;
	UINT offset = clear_spec.offset;
	UINT exclusive_extent = clear_spec.exclusive_extent;
	DXGI_FORMAT format = clear_spec.format;
	NormalizeMetadata(clear_spec.target_type, resource, nullptr, stride, offset, exclusive_extent, format);

	ResourceCopyTargetType target_kind = ResourceCopyTargetType::INVALID;
	WritableViewKind writable_kind = WritableViewKind::None;

	if (explicit_dsv)
	{
		target_kind = ResourceCopyTargetType::DEPTH_STENCIL_TARGET;
		writable_kind = WritableViewKind::DepthStencil;
	}
	else if (explicit_uav_uint)
	{
		target_kind = ResourceCopyTargetType::UNORDERED_ACCESS_VIEW;
		writable_kind = WritableViewKind::UnorderedAccess;
	}
	else
	{
		const UINT bind_flags = GetResourceBindFlags(resource);
		if (bind_flags & D3D11_BIND_DEPTH_STENCIL)
		{
			target_kind = ResourceCopyTargetType::DEPTH_STENCIL_TARGET;
			writable_kind = WritableViewKind::DepthStencil;
		}
		else if (bind_flags & D3D11_BIND_UNORDERED_ACCESS)
		{
			target_kind = ResourceCopyTargetType::UNORDERED_ACCESS_VIEW;
			writable_kind = WritableViewKind::UnorderedAccess;
		}
		else if (bind_flags & D3D11_BIND_RENDER_TARGET)
		{
			target_kind = ResourceCopyTargetType::RENDER_TARGET;
			writable_kind = WritableViewKind::RenderTarget;
		}
		else
		{
			return {};
		}
	}

	const ResourceViewRequest req = ResourceViewRequest::FromExclusiveExtent(
	    target_kind, stride, offset, exclusive_extent, format, false, false, false);
	ID3D11View *created = CreateCompatibleView(device, hacker_device, resource, req);
	if (!created)
		return {};

	return WritableClearView{writable_kind, ResolvedView::Owned(created)};
}
} // namespace ResourceViewResolver

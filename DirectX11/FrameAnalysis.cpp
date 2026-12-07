// Include before util.h (or any header that includes util.h) to get pretty
// version of LockResourceCreationMode:

#include "lock.h"

#include "D3D11Wrapper.h"
#include "FrameAnalysis.h"
#include "Globals.h"
#include "input.h"

#include <ScreenGrab.h>
#include <wincodec.h>
#include <Strsafe.h>
#include <stdarg.h>
#include <Shlwapi.h>

#include <locale>

// For windows shortcuts:
#include <shobjidl.h>
#include <shlguid.h>

#include <cstring>

// Flag introduced in Windows 10 Fall Creators Update
// Someone was clearly on crack when they decided this flag was necessary
#ifndef SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE
#define SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE 0x2
#endif

static unordered_map<ID3D11CommandList *, FrameAnalysisDeferredBuffersPtr> frame_analysis_deferred_buffer_lists;
static unordered_map<ID3D11CommandList *, FrameAnalysisDeferredTex2DPtr> frame_analysis_deferred_tex2d_lists;

FrameAnalysisContext::FrameAnalysisContext(ID3D11Device1 *pDevice, ID3D11DeviceContext1 *pContext)
    : HackerContext(pDevice, pContext)
{
	analyse_options = FrameAnalysisOptions::INVALID;
	oneshot_analyse_options = FrameAnalysisOptions::INVALID;
	oneshot_valid = false;
	frame_analysis_log = nullptr;
	draw_call = 0;
	non_draw_call_dump_counter = 0;
}

FrameAnalysisContext::~FrameAnalysisContext()
{
	if (frame_analysis_log)
		fclose(frame_analysis_log);
}

static inline bool ShouldLogFrameAnalysis(const FILE *log) noexcept
{
	return G->analyse_frame || gLogDebug || log != nullptr;
}

bool FrameAnalysisContext::PrepareFrameAnalysisLog()
{
	if (!G->analyse_frame)
	{
		if (frame_analysis_log)
			fclose(frame_analysis_log);
		frame_analysis_log = nullptr;
		return false;
	}

	// Using the global analyse options here as the local copy in the
	// context is only updated after draw calls, and we want to log calls
	// for deferred contexts here as well.
	if (!frame_analysis_log)
	{
		wchar_t filename[MAX_PATH];
		// Use the original context to check the type, otherwise we
		// will recursively call ourselves:
		if (GetPassThroughOrigContext1()->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE)
			swprintf_s(filename, MAX_PATH, L"%ls\\log.txt", G->ANALYSIS_PATH);
		else
			swprintf_s(filename, MAX_PATH, L"%ls\\log-0x%p.txt", G->ANALYSIS_PATH, this);

		frame_analysis_log = _wfsopen(filename, L"w", _SH_DENYNO);
		if (!frame_analysis_log)
		{
			LogInfoW(L"Error opening %s\n", filename);
			return false;
		}
		draw_call = 1;

		fprintf(frame_analysis_log, "analyse_options: %08x\n", G->cur_analyse_options);
	}

	// We don't allow hold to be changed mid-frame due to potential
	// for filename conflicts, so use def_analyse_options:
	if (G->def_analyse_options & FrameAnalysisOptions::HOLD)
		fprintf(frame_analysis_log, "%u.", G->analyse_frame_no);
	fprintf(frame_analysis_log, "%06u ", draw_call);
	return true;
}

void FrameAnalysisContext::vFrameAnalysisLog(const char *fmt, va_list ap)
{
	LogDebugNoNL("FrameAnalysisContext(%s@%p)::", type_name(this), this);
	vLogDebug(fmt, ap);

	if (!PrepareFrameAnalysisLog())
		return;

	vfprintf(frame_analysis_log, fmt, ap);
}

void FrameAnalysisContext::vFrameAnalysisLogW(const wchar_t *fmt, va_list ap)
{
	LogDebugNoNL("FrameAnalysisContext(%s@%p)::", type_name(this), this);
	vLogDebugW(fmt, ap);

	if (!PrepareFrameAnalysisLog())
		return;

	vfwprintf(frame_analysis_log, fmt, ap);
}

void FrameAnalysisContext::FrameAnalysisLog(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vFrameAnalysisLog(fmt, ap);
	va_end(ap);
}

void FrameAnalysisContext::FrameAnalysisLogW(const wchar_t *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vFrameAnalysisLogW(fmt, ap);
	va_end(ap);
}

#define FALogInfo(fmt, ...)                                                                                            \
	do                                                                                                                 \
	{                                                                                                                  \
		FrameAnalysisLogW("3DMigoto " fmt, __VA_ARGS__);                                                               \
	} while (0)

#define FALogErr(fmt, ...)                                                                                             \
	do                                                                                                                 \
	{                                                                                                                  \
		LogInfoW("Frame Analysis: " fmt, __VA_ARGS__);                                                                 \
		FrameAnalysisLogW("3DMigoto " fmt, __VA_ARGS__);                                                               \
	} while (0)

static void FrameAnalysisLogSlot(FILE *frame_analysis_log, int slot, const char *slot_name)
{
	if (slot_name)
		fprintf(frame_analysis_log, "       %s:", slot_name);
	else if (slot != -1)
		fprintf(frame_analysis_log, "       %u:", slot);
}

void FrameAnalysisContext::FrameAnalysisLogShaderHash(ID3D11DeviceChild *shader)
{
	ShaderMap::iterator hash;

	// Always complete the line in the debug log:
	LogDebug("\n");

	if (!G->analyse_frame || !frame_analysis_log)
		return;

	if (!shader)
	{
		fprintf(frame_analysis_log, "\n");
		return;
	}

	EnterCriticalSectionPretty(&G->mCriticalSection);

	hash = lookup_shader_hash(shader);
	if (hash != end(G->mShaders))
		fprintf(frame_analysis_log, " hash=%016llx", hash->second);

	LeaveCriticalSection(&G->mCriticalSection);

	fprintf(frame_analysis_log, "\n");
}

void FrameAnalysisContext::FrameAnalysisLogResourceHashInline(ID3D11Resource *resource)
{
	if (!G->analyse_frame || !frame_analysis_log || !resource)
		return;

	EnterCriticalSectionPretty(&G->mCriticalSection);
	EnterCriticalSectionPretty(&G->mResourcesLock);

	const auto res_it = G->mResources.find(resource);
	if (res_it != G->mResources.end())
	{
		const uint32_t hash = res_it->second.hash;
		const uint32_t orig_hash = res_it->second.orig_hash;
		if (hash)
			fprintf(frame_analysis_log, " hash=%08x", hash);
		if (orig_hash != hash)
			fprintf(frame_analysis_log, " orig_hash=%08x", orig_hash);

		const auto info_it = G->mResourceInfo.find(orig_hash);
		if (info_it != G->mResourceInfo.end() && info_it->second.hash_contaminated)
		{
			const ResourceHashInfo &info = info_it->second;
			fprintf(frame_analysis_log, " hash_contamination=");
			if (!info.map_contamination.empty())
				fprintf(frame_analysis_log, "Map,");
			if (!info.update_contamination.empty())
				fprintf(frame_analysis_log, "UpdateSubresource,");
			if (!info.copy_contamination.empty())
				fprintf(frame_analysis_log, "CopyResource,");
			if (!info.region_contamination.empty())
				fprintf(frame_analysis_log, "UpdateSubresourceRegion,");
		}
		else if (info_it == G->mResourceInfo.end())
		{
			LogDebug("Frame analysis resource metadata was unavailable\n");
		}
	}
	else
	{
		LogDebug("Frame analysis resource metadata was unavailable\n");
	}

	LeaveCriticalSection(&G->mResourcesLock);
	LeaveCriticalSection(&G->mCriticalSection);
}

void FrameAnalysisContext::FrameAnalysisLogResourceHash(ID3D11Resource *resource)
{
	// Always complete the line in the debug log:
	LogDebug("\n");

	if (!G->analyse_frame || !frame_analysis_log)
		return;

	FrameAnalysisLogResourceHashInline(resource);

	fprintf(frame_analysis_log, "\n");
}

void FrameAnalysisContext::FrameAnalysisLogResource(int slot, const char *slot_name, ID3D11Resource *resource)
{
	if (!resource || !G->analyse_frame || !frame_analysis_log)
		return;

	FrameAnalysisLogSlot(frame_analysis_log, slot, slot_name);
	fprintf(frame_analysis_log, " resource=0x%p", resource);

	FrameAnalysisLogResourceHash(resource);
}

void FrameAnalysisContext::FrameAnalysisLogView(int slot, const char *slot_name, ID3D11View *view)
{
	ID3D11Resource *resource;

	if (!view || !G->analyse_frame || !frame_analysis_log)
		return;

	FrameAnalysisLogSlot(frame_analysis_log, slot, slot_name);
	fprintf(frame_analysis_log, " view=0x%p", view);

	view->GetResource(&resource);
	if (!resource)
		return;

	FrameAnalysisLogResource(-1, nullptr, resource);

	resource->Release();
}

void FrameAnalysisContext::FrameAnalysisLogResourceArray(UINT start, UINT len, ID3D11Resource *const *ppResources)
{
	UINT i;

	if (!ppResources || !G->analyse_frame || !frame_analysis_log)
		return;

	for (i = 0; i < len; i++)
		FrameAnalysisLogResource(static_cast<int>(start + i), nullptr, ppResources[i]);
}

void FrameAnalysisContext::FrameAnalysisLogViewArray(UINT start, UINT len, ID3D11View *const *ppViews)
{
	UINT i;

	if (!ppViews || !G->analyse_frame || !frame_analysis_log)
		return;

	for (i = 0; i < len; i++)
		FrameAnalysisLogView(static_cast<int>(start + i), nullptr, ppViews[i]);
}

void FrameAnalysisContext::FrameAnalysisLogMiscArray(UINT start, UINT len, void *const *array)
{
	UINT i;
	void *item;

	if (!array || !G->analyse_frame || !frame_analysis_log)
		return;

	for (i = 0; i < len; i++)
	{
		item = array[i];
		if (item)
		{
			FrameAnalysisLogSlot(frame_analysis_log, static_cast<int>(start + i), nullptr);
			fprintf(frame_analysis_log, " handle=0x%p\n", item);
		}
	}
}

void FrameAnalysisContext::FrameAnalysisLogAsyncQuery(ID3D11Asynchronous *async)
{
	AsyncQueryType type;
	ID3D11Query *query;
	ID3D11Predicate *predicate;
	D3D11_QUERY_DESC desc;

	// Always complete the line in the debug log:
	LogDebug("\n");

	if (!G->analyse_frame || !frame_analysis_log)
		return;

	if (!async)
	{
		fprintf(frame_analysis_log, "\n");
		return;
	}

	EnterCriticalSectionPretty(&G->mCriticalSection);
	auto query_type = G->mQueryTypes.find(async);
	if (query_type == G->mQueryTypes.end())
	{
		LeaveCriticalSection(&G->mCriticalSection);
		return;
	}
	type = query_type->second;
	LeaveCriticalSection(&G->mCriticalSection);

	switch (type)
	{
	case AsyncQueryType::QUERY:
		fprintf(frame_analysis_log, " type=query query=");
		query = (ID3D11Query *)async;
		query->GetDesc(&desc);
		break;
	case AsyncQueryType::PREDICATE:
		fprintf(frame_analysis_log, " type=predicate query=");
		predicate = (ID3D11Predicate *)async;
		predicate->GetDesc(&desc);
		break;
	case AsyncQueryType::COUNTER:
		fprintf(frame_analysis_log, " type=performance\n");
		// Don't care about this, and it's a different DESC
		return;
	default:
		// Should not happen
		return;
	}

	static constexpr const char *kQueryNames[] = {
	    "event",
	    "occlusion",
	    "timestamp",
	    "timestamp_disjoint",
	    "pipeline_statistics",
	    "occlusion_predicate",
	    "so_statistics",
	    "so_overflow_predicate",
	    "so_statistics_stream0",
	    "so_overflow_predicate_stream0",
	    "so_statistics_stream1",
	    "so_overflow_predicate_stream1",
	    "so_statistics_stream2",
	    "so_overflow_predicate_stream2",
	    "so_statistics_stream3",
	    "so_overflow_predicate_stream3",
	};
	const auto query_idx = static_cast<size_t>(desc.Query);
	const char *query_name =
	    (desc.Query >= D3D11_QUERY_EVENT && query_idx < std::size(kQueryNames)) ? kQueryNames[query_idx] : "?";
	fprintf(frame_analysis_log, "%s MiscFlags=0x%x\n", query_name, desc.MiscFlags);
}

void FrameAnalysisContext::FrameAnalysisLogData(void *buf, UINT size)
{
	auto *ptr = (unsigned char *)buf;
	UINT i;

	if (!buf || !size || !G->analyse_frame || !frame_analysis_log)
		return;

	fprintf(frame_analysis_log, "    data: ");
	for (i = 0; i < size; i++, ptr++)
		fprintf(frame_analysis_log, "%02x", *ptr);
	fprintf(frame_analysis_log, "\n");
}

void FrameAnalysisContext::FrameAnalysisLogConstantBuffer(int slot, const char *slot_name, ID3D11Resource *resource,
                                                          UINT first_constant, UINT num_constants)
{
	if (!resource || !G->analyse_frame || !frame_analysis_log)
		return;

	FrameAnalysisLogSlot(frame_analysis_log, slot, slot_name);
	fprintf(frame_analysis_log, " resource=0x%p", resource);

	FrameAnalysisLogResourceHashInline(resource);

	fprintf(frame_analysis_log, " first_constant=%u num_constants=%u", first_constant, num_constants);

	fprintf(frame_analysis_log, "\n");
	LogDebug("\n");
}

void FrameAnalysisContext::FrameAnalysisLogConstantBufferArray(UINT start, UINT len, ID3D11Resource *const *ppResources,
                                                               const UINT *pFirstConstant, const UINT *pNumConstants)
{
	UINT i;

	if (!ppResources || !G->analyse_frame || !frame_analysis_log)
		return;

	for (i = 0; i < len; i++)
		FrameAnalysisLogConstantBuffer(static_cast<int>(start + i), nullptr, ppResources[i],
		                               pFirstConstant ? pFirstConstant[i] : 0, pNumConstants ? pNumConstants[i] : 0);
}

ID3D11DeviceContext *FrameAnalysisContext::GetDumpingContext()
{
	if (GetPassThroughOrigContext1()->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE)
		return GetPassThroughOrigContext1();

	if (analyse_options & FrameAnalysisOptions::DEFRD_CTX_IMM)
	{
		// XXX Experimental deferred context support: Use the immediate
		// context to stage a resource back to the CPU and dump it to
		// disk, before the deferred command list has executed. This
		// may not be thread safe.
		return GetHackerDevice()->GetPassThroughOrigContext1();
	}

	// XXX Alternate experiemental deferred context support - in this mode
	// we are back to using the current context, but we will delay CPU
	// reads until the command list is executed in the immediate context.
	return GetPassThroughOrigContext1();
}

void FrameAnalysisContext::Dump2DResourceImmediateCtx(ID3D11Texture2D *staging, wstring filename,
                                                      D3D11_TEXTURE2D_DESC *orig_desc, DXGI_FORMAT format)
{
	HRESULT hr = S_OK;
	wchar_t dedupe_filename[MAX_PATH];
	wstring save_filename;
	const wchar_t *wic_ext = L".jpg";
	size_t ext;
	size_t save_ext;

	save_filename = dedupe_tex2d_filename(staging, orig_desc, dedupe_filename, MAX_PATH, filename.c_str(), format);

	ext = filename.find_last_of(L'.');
	save_ext = save_filename.find_last_of(L'.');
	if (ext == wstring::npos || save_ext == wstring::npos)
	{
		FALogErr(L"Dump2DResource: Filename missing extension\n");
		return;
	}

	// Needs to be called at some point before SaveXXXTextureToFile:
	EnsureCOM();

	if ((analyse_options & FrameAnalysisOptions::FMT_2D_JPS) || (analyse_options & FrameAnalysisOptions::FMT_2D_AUTO))
	{
		// save a JPS file. This will be missing extra channels (e.g.
		// transparency, depth buffer, specular power, etc) or bit depth that
		// can be found in the DDS file, but is generally easier to work with.
		//
		// Not all formats can be saved as JPS with this function - if
		// only dump_rt was specified (as opposed to dump_rt_jps) we
		// will dump out DDS files for those instead.
		filename.replace(ext, wstring::npos, wic_ext);
		save_filename.replace(save_ext, wstring::npos, wic_ext);
		FALogInfo(L"Dumping Texture2D %ls -> %ls\n", filename.c_str(), save_filename.c_str());

		hr = S_OK;
		if (GetFileAttributes(save_filename.c_str()) == INVALID_FILE_ATTRIBUTES)
			hr = DirectX::SaveWICTextureToFile(GetDumpingContext(), staging, GUID_ContainerFormatJpeg,
			                                   save_filename.c_str());
		link_deduplicated_files(filename.c_str(), save_filename.c_str());
	}

	if ((analyse_options & FrameAnalysisOptions::FMT_2D_DDS) ||
	    ((analyse_options & FrameAnalysisOptions::FMT_2D_AUTO) && FAILED(hr)))
	{
		filename.replace(ext, wstring::npos, L".dds");
		save_filename.replace(save_ext, wstring::npos, L".dds");
		FALogInfo(L"Dumping Texture2D %ls -> %ls\n", filename.c_str(), save_filename.c_str());

		hr = S_OK;
		if (GetFileAttributes(save_filename.c_str()) == INVALID_FILE_ATTRIBUTES)
			hr = DirectX::SaveDDSTextureToFile(GetDumpingContext(), staging, save_filename.c_str());
		link_deduplicated_files(filename.c_str(), save_filename.c_str());
	}

	if (FAILED(hr))
		FALogErr(L"Failed to dump Texture2D %ls -> %ls: 0x%x\n", filename.c_str(), save_filename.c_str(), hr);

	if (analyse_options & FrameAnalysisOptions::FMT_DESC)
	{
		filename.replace(ext, wstring::npos, L".dsc");
		save_filename.replace(save_ext, wstring::npos, L".dsc");
		FALogInfo(L"Dumping Texture2D %ls -> %ls\n", filename.c_str(), save_filename.c_str());

		if (GetFileAttributes(save_filename.c_str()) == INVALID_FILE_ATTRIBUTES)
			DumpDesc(orig_desc, save_filename.c_str());
		link_deduplicated_files(filename.c_str(), save_filename.c_str());
	}
}

void FrameAnalysisContext::Dump2DResource(ID3D11Texture2D *resource, wchar_t *filename, D3D11_TEXTURE2D_DESC *orig_desc,
                                          DXGI_FORMAT format)
{
	HRESULT hr = S_OK;
	ID3D11Texture2D *staging = resource;
	D3D11_TEXTURE2D_DESC staging_desc;
	D3D11_TEXTURE2D_DESC *desc = orig_desc;

	// In order to de-dupe Texture2D resources, we need to compare their
	// contents before dumping them to a file, so we copy them into a
	// staging resource (if we did not already do so earlier for the
	// reverse stereo blit). DirectXTK will notice this has been done and
	// skip doing it again.
	resource->GetDesc(&staging_desc);
	if ((staging_desc.Usage != D3D11_USAGE_STAGING) || !(staging_desc.CPUAccessFlags & D3D11_CPU_ACCESS_READ) ||
	    (staging_desc.Format != format))
	{
		hr = StageResource(resource, &staging_desc, &staging, format);
		if (FAILED(hr))
			return;
	}

	if (!orig_desc)
		desc = &staging_desc;

	if (!DeferDump2DResource(staging, filename, desc, format))
		Dump2DResourceImmediateCtx(staging, filename, desc, format);

	if (staging != resource)
		staging->Release();
}

HRESULT FrameAnalysisContext::CreateStagingResource(ID3D11Texture2D **resource, D3D11_TEXTURE2D_DESC desc, bool msaa,
                                                    DXGI_FORMAT format)
{
	HRESULT hr;

	// NOTE: desc is passed by value - this is intentional so we don't
	// modify desc in the caller

	if (msaa)
	{
		// Resolving MSAA requires these flags:
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.CPUAccessFlags = 0;
	}
	else
	{
		// Make this a staging resource to save DirectXTK having to create it's
		// own staging resource.
		desc.Usage = D3D11_USAGE_STAGING;
		desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	}

	// Clear out bind flags that may prevent the copy from working:
	desc.BindFlags = 0;

	// Mip maps requires bind flags, but we set them to 0:
	// XXX: Possibly want a whilelist instead? DirectXTK only allows
	// D3D11_RESOURCE_MISC_TEXTURECUBE
	desc.MiscFlags &= ~D3D11_RESOURCE_MISC_GENERATE_MIPS;

	// Must resolve MSAA surfaces before the reverse stereo blit:
	desc.SampleDesc.Count = 1;
	desc.SampleDesc.Quality = 0;

	// We want the staging resource to be fully typed if possible, to
	// maximise compatibility with other programs that won't necessarily
	// know what to do with a typeless resource (including texconv from
	// DirectXTex). Since views must be fully typed, we can usually use the
	// format from the view used to obtain this resource.
	if (format != DXGI_FORMAT_UNKNOWN)
		desc.Format = format;

	LockResourceCreationMode();

	hr = GetHackerDevice()->GetPassThroughOrigDevice1()->CreateTexture2D(&desc, nullptr, resource);

	UnlockResourceCreationMode();

	return hr;
}

HRESULT FrameAnalysisContext::ResolveMSAA(ID3D11Texture2D *src, D3D11_TEXTURE2D_DESC *srcDesc, ID3D11Texture2D **dst,
                                          DXGI_FORMAT format)
{
	ID3D11Texture2D *resolved = nullptr;
	UINT item;
	UINT level;
	UINT index;
	HRESULT hr;

	*dst = nullptr;

	if (srcDesc->SampleDesc.Count <= 1)
		return S_OK;

	// Resolve MSAA surfaces. Procedure copied from DirectXTK
	// These need to have D3D11_USAGE_DEFAULT to resolve,
	// so we need yet another intermediate texture:
	hr = CreateStagingResource(&resolved, *srcDesc, true, format);
	if (FAILED(hr))
	{
		FALogErr(L"ResolveMSAA failed to create intermediate texture: 0x%x\n", hr);
		return hr;
	}

	DXGI_FORMAT fmt = EnsureNotTypeless(srcDesc->Format);
	UINT support = 0;

	hr = GetHackerDevice()->GetPassThroughOrigDevice1()->CheckFormatSupport(fmt, &support);
	if (FAILED(hr) || !(support & D3D11_FORMAT_SUPPORT_MULTISAMPLE_RESOLVE))
	{
		FALogErr(L"ResolveMSAA cannot resolve MSAA format %d\n", fmt);
		goto err_release;
	}

	for (item = 0; item < srcDesc->ArraySize; item++)
	{
		for (level = 0; level < srcDesc->MipLevels; level++)
		{
			index = D3D11CalcSubresource(level, item, max(srcDesc->MipLevels, 1));
			GetDumpingContext()->ResolveSubresource(resolved, index, src, index, fmt);
		}
	}

	*dst = resolved;
	return S_OK;

err_release:
	resolved->Release();
	return hr;
}

HRESULT FrameAnalysisContext::StageResource(ID3D11Texture2D *src, D3D11_TEXTURE2D_DESC *srcDesc, ID3D11Texture2D **dst,
                                            DXGI_FORMAT format)
{
	ID3D11Texture2D *staging = nullptr;
	ID3D11Texture2D *resolved = nullptr;
	HRESULT hr;

	*dst = nullptr;

	hr = CreateStagingResource(&staging, *srcDesc, false, format);
	if (FAILED(hr))
	{
		FALogErr(L"StageResource failed to create intermediate texture: 0x%x\n", hr);
		return hr;
	}

	hr = ResolveMSAA(src, srcDesc, &resolved, format);
	if (FAILED(hr))
		goto err_release;
	if (resolved)
		src = resolved;

	GetDumpingContext()->CopyResource(staging, src);

	if (resolved)
		resolved->Release();

	*dst = staging;
	return S_OK;

err_release:
	if (staging)
		staging->Release();
	return hr;
}

static void copy_until_extension(wchar_t *txt_filename, const wchar_t *bin_filename, size_t size, wchar_t **pos,
                                 size_t *rem)
{
	size_t ext_pos;
	const wchar_t *ext;

	ext = wcsrchr(bin_filename, L'.');
	if (ext)
		ext_pos = ext - bin_filename;
	else
		ext_pos = wcslen(bin_filename);

	StringCchPrintfExW(txt_filename, size, pos, rem, 0, L"%.*s", (int)ext_pos, bin_filename);
}

void FrameAnalysisContext::dedupe_buf_filename_txt(const wchar_t *bin_filename, wchar_t *txt_filename,
                                                   size_t size [[maybe_unused]], char type, int idx, UINT stride,
                                                   UINT offset)
{
	wchar_t *pos;
	size_t rem;

	copy_until_extension(txt_filename, bin_filename, MAX_PATH, &pos, &rem);

	if (idx != -1)
		StringCchPrintfExW(pos, rem, &pos, &rem, 0, L"-%cb%i", type, idx);

	if (offset)
		StringCchPrintfExW(pos, rem, &pos, &rem, 0, L"-offset=%u", offset);

	if (stride)
		StringCchPrintfExW(pos, rem, &pos, &rem, 0, L"-stride=%u", stride);

	if (FAILED(StringCchPrintfW(pos, rem, L".txt")))
		FALogErr(L"Failed to create buffer filename\n");
}

/*
 * This just treats the buffer as an array of float4s. In the future we might
 * try to use the reflection information in the shaders to add names and
 * correct types.
 */
void FrameAnalysisContext::DumpBufferTxt(wchar_t *filename, D3D11_MAPPED_SUBRESOURCE *map, UINT size, char type,
                                         int idx, UINT stride, UINT offset)
{
	FILE *fd = nullptr;
	const char *components = "xyzw";
	auto *buf = (float *)map->pData;
	UINT i;
	UINT c;
	errno_t err;

	err = wfopen_ensuring_access(&fd, filename, L"w");
	if (!fd)
	{
		FALogErr(L"Unable to create %ls: %u\n", filename, err);
		return;
	}

	if (offset)
		fprintf(fd, "offset: %u\n", offset);
	if (stride)
		fprintf(fd, "stride: %u\n", stride);

	for (i = offset / 16; i < size / 16; i++)
	{
		for (c = offset % 4; c < 4; c++)
		{
			if (idx == -1)
				fprintf(fd, "buf[%d].%c: %.9g\n", i, components[c], buf[i * 4 + c]);
			else
				fprintf(fd, "%cb%i[%d].%c: %.9g\n", type, idx, i, components[c], buf[i * 4 + c]);
		}
	}

	fclose(fd);
}

static const char *TopologyStr(D3D11_PRIMITIVE_TOPOLOGY topology)
{
	switch (topology)
	{
	case D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED:
		return "undefined";
	case D3D11_PRIMITIVE_TOPOLOGY_POINTLIST:
		return "pointlist";
	case D3D11_PRIMITIVE_TOPOLOGY_LINELIST:
		return "linelist";
	case D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP:
		return "linestrip";
	case D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST:
		return "trianglelist";
	case D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP:
		return "trianglestrip";
	case D3D11_PRIMITIVE_TOPOLOGY_LINELIST_ADJ:
		return "linelist_adj";
	case D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ:
		return "linestrip_adj";
	case D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ:
		return "trianglelist_adj";
	case D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ:
		return "trianglestrip_adj";
	default:
		break;
	}
	if (topology >= D3D11_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST &&
	    topology <= D3D11_PRIMITIVE_TOPOLOGY_32_CONTROL_POINT_PATCHLIST)
	{
		static constexpr const char *kPatchlistNames[32] = {
		    "1_control_point_patchlist",  "2_control_point_patchlist",  "3_control_point_patchlist",
		    "4_control_point_patchlist",  "5_control_point_patchlist",  "6_control_point_patchlist",
		    "7_control_point_patchlist",  "8_control_point_patchlist",  "9_control_point_patchlist",
		    "10_control_point_patchlist", "11_control_point_patchlist", "12_control_point_patchlist",
		    "13_control_point_patchlist", "14_control_point_patchlist", "15_control_point_patchlist",
		    "16_control_point_patchlist", "17_control_point_patchlist", "18_control_point_patchlist",
		    "19_control_point_patchlist", "20_control_point_patchlist", "21_control_point_patchlist",
		    "22_control_point_patchlist", "23_control_point_patchlist", "24_control_point_patchlist",
		    "25_control_point_patchlist", "26_control_point_patchlist", "27_control_point_patchlist",
		    "28_control_point_patchlist", "29_control_point_patchlist", "30_control_point_patchlist",
		    "31_control_point_patchlist", "32_control_point_patchlist",
		};
		return kPatchlistNames[topology - D3D11_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST];
	}
	return "invalid";
}

void FrameAnalysisContext::dedupe_buf_filename_vb_txt(const wchar_t *bin_filename, wchar_t *txt_filename,
                                                      size_t size [[maybe_unused]], int idx, UINT stride, UINT offset,
                                                      UINT first, UINT count, HackerInputLayout *layout,
                                                      D3D11_PRIMITIVE_TOPOLOGY topology, DrawCallInfo *call_info)
{
	wchar_t *pos;
	size_t rem;

	copy_until_extension(txt_filename, bin_filename, MAX_PATH, &pos, &rem);

	StringCchPrintfExW(pos, rem, &pos, &rem, 0, L"-vb%i", idx);

	if (layout)
	{
		uint32_t layout_hash = layout->GetLayoutHash();
		StringCchPrintfExW(pos, rem, &pos, &rem, 0, L"-layout=%08x", layout_hash);
	}

	if (topology != D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED)
		StringCchPrintfExW(pos, rem, &pos, &rem, 0, L"-topology=%S", TopologyStr(topology));

	if (offset)
		StringCchPrintfExW(pos, rem, &pos, &rem, 0, L"-offset=%u", offset);

	if (stride)
		StringCchPrintfExW(pos, rem, &pos, &rem, 0, L"-stride=%u", stride);

	if (first)
		StringCchPrintfExW(pos, rem, &pos, &rem, 0, L"-first=%u", first);

	if (count)
		StringCchPrintfExW(pos, rem, &pos, &rem, 0, L"-count=%u", count);

	if (call_info && call_info->FirstInstance)
		StringCchPrintfExW(pos, rem, &pos, &rem, 0, L"-first_inst=%u", call_info->FirstInstance);

	if (call_info && call_info->InstanceCount)
		StringCchPrintfExW(pos, rem, &pos, &rem, 0, L"-inst_count=%u", call_info->InstanceCount);

	if (FAILED(StringCchPrintfW(pos, rem, L".txt")))
		FALogErr(L"Failed to create vertex buffer filename\n");
}

static void dump_ia_layout(FILE *fd, const D3D11_INPUT_ELEMENT_DESC *layout_desc, size_t layout_elements, int slot,
                           bool *per_vert, bool *per_inst)
{
	UINT i;

	for (i = 0; i < layout_elements; i++)
	{
		fprintf(fd, "element[%i]:\n", i);
		fprintf(fd, "  SemanticName: %s\n", layout_desc[i].SemanticName);
		fprintf(fd, "  SemanticIndex: %u\n", layout_desc[i].SemanticIndex);
		fprintf(fd, "  Format: %s\n", TexFormatStr(layout_desc[i].Format));
		fprintf(fd, "  InputSlot: %u\n", layout_desc[i].InputSlot);
		if (layout_desc[i].AlignedByteOffset == D3D11_APPEND_ALIGNED_ELEMENT)
			fprintf(fd, "  AlignedByteOffset: append\n");
		else
			fprintf(fd, "  AlignedByteOffset: %u\n", layout_desc[i].AlignedByteOffset);
		switch (layout_desc[i].InputSlotClass)
		{
		case D3D11_INPUT_PER_VERTEX_DATA:
			fprintf(fd, "  InputSlotClass: per-vertex\n");
			if (slot >= 0 && layout_desc[i].InputSlot == static_cast<UINT>(slot))
				*per_vert = true;
			break;
		case D3D11_INPUT_PER_INSTANCE_DATA:
			fprintf(fd, "  InputSlotClass: per-instance\n");
			if (slot >= 0 && layout_desc[i].InputSlot == static_cast<UINT>(slot))
				*per_inst = true;
			break;
		default:
			fprintf(fd, "  InputSlotClass: %u\n", layout_desc[i].InputSlotClass);
			break;
		}
		fprintf(fd, "  InstanceDataStepRate: %u\n", layout_desc[i].InstanceDataStepRate);
	}
}

static void dump_vb_unknown_layout(FILE *fd, D3D11_MAPPED_SUBRESOURCE *map, UINT size, int slot, UINT offset,
                                   UINT first, UINT count, UINT stride)
{
	auto *buff = (float *)map->pData;
	auto *buf32 = (uint32_t *)map->pData;
	auto *buf8 = (uint8_t *)map->pData;
	UINT vertex;
	UINT j;
	UINT start;
	UINT end;
	UINT buf_idx;

	start = offset / stride + first;
	end = size / stride;
	if (count)
		end = min(end, start + count);

	for (vertex = start; vertex < end; vertex++)
	{
		fprintf(fd, "\n");

		for (j = 0; j < stride / 4; j++)
		{
			buf_idx = vertex * stride / 4 + j;
			fprintf(fd, "vb%i[%u]+%03u: 0x%08x %.9g\n", slot, vertex - start, j * 4, buf32[buf_idx], buff[buf_idx]);
		}

		// In case we find one that is not a 32bit multiple finish off one byte at a time:
		for (j = j * 4; j < stride; j++)
		{
			buf_idx = vertex * stride + j;
			fprintf(fd, "vb%i[%u]+%03u: 0x%02x\n", slot, vertex - start, j, buf8[buf_idx]);
		}
	}
}

static UINT dxgi_format_alignment(DXGI_FORMAT format)
{
	// I'm not positive what the alignment constraints actually are - MSDN
	// mentions they exist, but I don't think they go so far as being
	// aligned to the size of the full format (I'm seeing vertex buffers
	// that clearly are not). For now I'm going with the assumption that
	// the alignment must match the individual components, and skipping
	// those with variable sized components or unusual formats.
	switch (format)
	{
	case DXGI_FORMAT_R32G32B32A32_TYPELESS:
	case DXGI_FORMAT_R32G32B32A32_FLOAT:
	case DXGI_FORMAT_R32G32B32A32_UINT:
	case DXGI_FORMAT_R32G32B32A32_SINT:
	case DXGI_FORMAT_R32G32B32_TYPELESS:
	case DXGI_FORMAT_R32G32B32_FLOAT:
	case DXGI_FORMAT_R32G32B32_UINT:
	case DXGI_FORMAT_R32G32B32_SINT:
	case DXGI_FORMAT_R32G32_TYPELESS:
	case DXGI_FORMAT_R32G32_FLOAT:
	case DXGI_FORMAT_R32G32_UINT:
	case DXGI_FORMAT_R32G32_SINT:
	case DXGI_FORMAT_R32_TYPELESS:
	case DXGI_FORMAT_D32_FLOAT:
	case DXGI_FORMAT_R32_FLOAT:
	case DXGI_FORMAT_R32_UINT:
	case DXGI_FORMAT_R32_SINT:
		return 4;
	case DXGI_FORMAT_R16G16B16A16_TYPELESS:
	case DXGI_FORMAT_R16G16B16A16_FLOAT:
	case DXGI_FORMAT_R16G16B16A16_UNORM:
	case DXGI_FORMAT_R16G16B16A16_UINT:
	case DXGI_FORMAT_R16G16B16A16_SNORM:
	case DXGI_FORMAT_R16G16B16A16_SINT:
	case DXGI_FORMAT_R16G16_TYPELESS:
	case DXGI_FORMAT_R16G16_FLOAT:
	case DXGI_FORMAT_R16G16_UNORM:
	case DXGI_FORMAT_R16G16_UINT:
	case DXGI_FORMAT_R16G16_SNORM:
	case DXGI_FORMAT_R16G16_SINT:
	case DXGI_FORMAT_R16_TYPELESS:
	case DXGI_FORMAT_R16_FLOAT:
	case DXGI_FORMAT_D16_UNORM:
	case DXGI_FORMAT_R16_UNORM:
	case DXGI_FORMAT_R16_UINT:
	case DXGI_FORMAT_R16_SNORM:
	case DXGI_FORMAT_R16_SINT:
		return 2;
	case DXGI_FORMAT_R8G8B8A8_TYPELESS:
	case DXGI_FORMAT_R8G8B8A8_UNORM:
	case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
	case DXGI_FORMAT_R8G8B8A8_UINT:
	case DXGI_FORMAT_R8G8B8A8_SNORM:
	case DXGI_FORMAT_R8G8B8A8_SINT:
	case DXGI_FORMAT_R8G8_TYPELESS:
	case DXGI_FORMAT_R8G8_UNORM:
	case DXGI_FORMAT_R8G8_UINT:
	case DXGI_FORMAT_R8G8_SNORM:
	case DXGI_FORMAT_R8G8_SINT:
	case DXGI_FORMAT_R8_TYPELESS:
	case DXGI_FORMAT_R8_UNORM:
	case DXGI_FORMAT_R8_UINT:
	case DXGI_FORMAT_R8_SNORM:
	case DXGI_FORMAT_R8_SINT:
	case DXGI_FORMAT_A8_UNORM:
	case DXGI_FORMAT_B8G8R8A8_UNORM:
	case DXGI_FORMAT_B8G8R8X8_UNORM:
	case DXGI_FORMAT_B8G8R8A8_TYPELESS:
	case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
	case DXGI_FORMAT_B8G8R8X8_TYPELESS:
	case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
		return 1;
	}
	return 0;
}

static float float16(uint16_t f16)
{
	// Shift sign and mantissa to new positions:
	uint32_t f32 = ((f16 & 0x8000) << 16) | ((f16 & 0x3ff) << 13);
	// Need to check special cases of the biased exponent:
	int biased_exponent = (f16 & 0x7c00) >> 10;

	if (biased_exponent == 0)
	{
		// Zero / subnormal: New biased exponent remains zero
	}
	else if (biased_exponent == 0x1f)
	{
		// Infinity / NaN: New biased exponent is filled with 1s
		f32 |= 0x7f800000;
	}
	else
	{
		// Normal number: Adjust the exponent bias:
		biased_exponent = biased_exponent - 15 + 127;
		f32 |= biased_exponent << 23;
	}

	float result = 0.0f;
	std::memcpy(&result, &f32, sizeof(result));
	return result;
}

static float unorm24(uint32_t val)
{
	return (float)val / (float)0xffffff;
}

static float unorm16(uint16_t val)
{
	return (float)val / (float)0xffff;
}

static float snorm16(int16_t val)
{
	return (float)val / (float)0x7fff;
}

static float unorm8(uint8_t val)
{
	return (float)val / (float)0xff;
}

static float snorm8(int8_t val)
{
	return (float)val / (float)0x7f;
}

namespace
{
enum class FormatComponentKind : uint8_t
{
	Unknown,
	U32Hex,
	F32,
	U32,
	S32,
	U16Hex,
	F16,
	UNorm16,
	SNorm16,
	U16,
	S16,
	U8Hex,
	UNorm8,
	SNorm8,
	U8,
	S8,
};

struct FormatComponentSpec
{
	FormatComponentKind kind;
	uint8_t count;
};

FormatComponentSpec DescribeSimpleDxgiFormat(DXGI_FORMAT format) noexcept
{
	switch (format)
	{
	// --- 32-bit ---
	case DXGI_FORMAT_R32G32B32A32_TYPELESS:
		return {FormatComponentKind::U32Hex, 4};
	case DXGI_FORMAT_R32G32B32_TYPELESS:
		return {FormatComponentKind::U32Hex, 3};
	case DXGI_FORMAT_R32G32_TYPELESS:
		return {FormatComponentKind::U32Hex, 2};
	case DXGI_FORMAT_R32_TYPELESS:
		return {FormatComponentKind::U32Hex, 1};
	case DXGI_FORMAT_R32G32B32A32_FLOAT:
		return {FormatComponentKind::F32, 4};
	case DXGI_FORMAT_R32G32B32_FLOAT:
		return {FormatComponentKind::F32, 3};
	case DXGI_FORMAT_R32G32_FLOAT:
		return {FormatComponentKind::F32, 2};
	case DXGI_FORMAT_D32_FLOAT:
	case DXGI_FORMAT_R32_FLOAT:
		return {FormatComponentKind::F32, 1};
	case DXGI_FORMAT_R32G32B32A32_UINT:
		return {FormatComponentKind::U32, 4};
	case DXGI_FORMAT_R32G32B32_UINT:
		return {FormatComponentKind::U32, 3};
	case DXGI_FORMAT_R32G32_UINT:
		return {FormatComponentKind::U32, 2};
	case DXGI_FORMAT_R32_UINT:
		return {FormatComponentKind::U32, 1};
	case DXGI_FORMAT_R32G32B32A32_SINT:
		return {FormatComponentKind::S32, 4};
	case DXGI_FORMAT_R32G32B32_SINT:
		return {FormatComponentKind::S32, 3};
	case DXGI_FORMAT_R32G32_SINT:
		return {FormatComponentKind::S32, 2};
	case DXGI_FORMAT_R32_SINT:
		return {FormatComponentKind::S32, 1};

	// --- 16-bit ---
	case DXGI_FORMAT_R16G16B16A16_TYPELESS:
		return {FormatComponentKind::U16Hex, 4};
	case DXGI_FORMAT_R16G16_TYPELESS:
		return {FormatComponentKind::U16Hex, 2};
	case DXGI_FORMAT_R16_TYPELESS:
		return {FormatComponentKind::U16Hex, 1};
	case DXGI_FORMAT_R16G16B16A16_FLOAT:
		return {FormatComponentKind::F16, 4};
	case DXGI_FORMAT_R16G16_FLOAT:
		return {FormatComponentKind::F16, 2};
	case DXGI_FORMAT_R16_FLOAT:
		return {FormatComponentKind::F16, 1};
	case DXGI_FORMAT_R16G16B16A16_UNORM:
		return {FormatComponentKind::UNorm16, 4};
	case DXGI_FORMAT_R16G16_UNORM:
		return {FormatComponentKind::UNorm16, 2};
	case DXGI_FORMAT_D16_UNORM:
	case DXGI_FORMAT_R16_UNORM:
		return {FormatComponentKind::UNorm16, 1};
	case DXGI_FORMAT_R16G16B16A16_SNORM:
		return {FormatComponentKind::SNorm16, 4};
	case DXGI_FORMAT_R16G16_SNORM:
		return {FormatComponentKind::SNorm16, 2};
	case DXGI_FORMAT_R16_SNORM:
		return {FormatComponentKind::SNorm16, 1};
	case DXGI_FORMAT_R16G16B16A16_UINT:
		return {FormatComponentKind::U16, 4};
	case DXGI_FORMAT_R16G16_UINT:
		return {FormatComponentKind::U16, 2};
	case DXGI_FORMAT_R16_UINT:
		return {FormatComponentKind::U16, 1};
	case DXGI_FORMAT_R16G16B16A16_SINT:
		return {FormatComponentKind::S16, 4};
	case DXGI_FORMAT_R16G16_SINT:
		return {FormatComponentKind::S16, 2};
	case DXGI_FORMAT_R16_SINT:
		return {FormatComponentKind::S16, 1};

	// --- 8-bit ---
	case DXGI_FORMAT_R8G8B8A8_TYPELESS:
	case DXGI_FORMAT_B8G8R8A8_TYPELESS:
		return {FormatComponentKind::U8Hex, 4};
	case DXGI_FORMAT_B8G8R8X8_TYPELESS:
		return {FormatComponentKind::U8Hex, 3};
	case DXGI_FORMAT_R8G8_TYPELESS:
		return {FormatComponentKind::U8Hex, 2};
	case DXGI_FORMAT_R8_TYPELESS:
		return {FormatComponentKind::U8Hex, 1};
	case DXGI_FORMAT_R8G8B8A8_UNORM:
	case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
	case DXGI_FORMAT_B8G8R8A8_UNORM:
	case DXGI_FORMAT_B8G8R8X8_UNORM:
	case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
	case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
	case DXGI_FORMAT_R8G8_B8G8_UNORM:
	case DXGI_FORMAT_G8R8_G8B8_UNORM:
		return {FormatComponentKind::UNorm8, 4};
	case DXGI_FORMAT_R8G8_UNORM:
		return {FormatComponentKind::UNorm8, 2};
	case DXGI_FORMAT_R8_UNORM:
	case DXGI_FORMAT_A8_UNORM:
		return {FormatComponentKind::UNorm8, 1};
	case DXGI_FORMAT_R8G8B8A8_SNORM:
		return {FormatComponentKind::SNorm8, 4};
	case DXGI_FORMAT_R8G8_SNORM:
		return {FormatComponentKind::SNorm8, 2};
	case DXGI_FORMAT_R8_SNORM:
		return {FormatComponentKind::SNorm8, 1};
	case DXGI_FORMAT_R8G8B8A8_UINT:
		return {FormatComponentKind::U8, 4};
	case DXGI_FORMAT_R8G8_UINT:
		return {FormatComponentKind::U8, 2};
	case DXGI_FORMAT_R8_UINT:
		return {FormatComponentKind::U8, 1};
	case DXGI_FORMAT_R8G8B8A8_SINT:
		return {FormatComponentKind::S8, 4};
	case DXGI_FORMAT_R8G8_SINT:
		return {FormatComponentKind::S8, 2};
	case DXGI_FORMAT_R8_SINT:
		return {FormatComponentKind::S8, 1};
	default:
		return {FormatComponentKind::Unknown, 0};
	}
}
} // namespace

static void fprint_dxgi_format(FILE *fd, DXGI_FORMAT format, const uint8_t *buf)
{
	const FormatComponentSpec spec = DescribeSimpleDxgiFormat(format);
	if (spec.kind != FormatComponentKind::Unknown)
	{
		const auto *f = reinterpret_cast<const float *>(buf);
		const auto *u32 = reinterpret_cast<const uint32_t *>(buf);
		const auto *s32 = reinterpret_cast<const int32_t *>(buf);
		const auto *u16 = reinterpret_cast<const uint16_t *>(buf);
		const auto *s16 = reinterpret_cast<const int16_t *>(buf);
		const auto *u8 = buf;
		const auto *s8 = reinterpret_cast<const int8_t *>(buf);
		for (uint8_t c = 0; c < spec.count; ++c)
		{
			if (c > 0)
				fputs(", ", fd);
			switch (spec.kind)
			{
			case FormatComponentKind::U32Hex:
				fprintf(fd, "%08x", u32[c]);
				break;
			case FormatComponentKind::F32:
				fprintf(fd, "%.9g", f[c]);
				break;
			case FormatComponentKind::U32:
				fprintf(fd, "%u", u32[c]);
				break;
			case FormatComponentKind::S32:
				fprintf(fd, "%d", s32[c]);
				break;
			case FormatComponentKind::U16Hex:
				fprintf(fd, "%04x", u16[c]);
				break;
			case FormatComponentKind::F16:
				fprintf(fd, "%.9g", float16(u16[c]));
				break;
			case FormatComponentKind::UNorm16:
				fprintf(fd, "%.9g", unorm16(u16[c]));
				break;
			case FormatComponentKind::SNorm16:
				fprintf(fd, "%.9g", snorm16(s16[c]));
				break;
			case FormatComponentKind::U16:
				fprintf(fd, "%u", u16[c]);
				break;
			case FormatComponentKind::S16:
				fprintf(fd, "%d", s16[c]);
				break;
			case FormatComponentKind::U8Hex:
				fprintf(fd, "%02x", u8[c]);
				break;
			case FormatComponentKind::UNorm8:
				fprintf(fd, "%.9g", unorm8(u8[c]));
				break;
			case FormatComponentKind::SNorm8:
				fprintf(fd, "%.9g", snorm8(s8[c]));
				break;
			case FormatComponentKind::U8:
				fprintf(fd, "%u", u8[c]);
				break;
			case FormatComponentKind::S8:
				fprintf(fd, "%d", s8[c]);
				break;
			case FormatComponentKind::Unknown:
				break;
			}
		}
		return;
	}

	switch (format)
	{
	case DXGI_FORMAT_R32G8X24_TYPELESS:
	case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
	case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
	case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
		fprintf(fd, "%.9g, %d", *reinterpret_cast<const float *>(buf), buf[4]);
		return;

	case DXGI_FORMAT_R24G8_TYPELESS:
	case DXGI_FORMAT_D24_UNORM_S8_UINT:
	case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
	case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
		fprintf(fd, "%.9g, %d", unorm24(*reinterpret_cast<const uint32_t *>(buf) & 0xffffff), buf[3]);
		return;
	default:
		break;
	}

	for (unsigned i = 0; i < dxgi_format_size(format); i++)
		fprintf(fd, "%02x", buf[i]);
}

static void dump_vb_elem(FILE *fd, uint8_t *buf, const D3D11_INPUT_ELEMENT_DESC *layout_desc,
                         size_t layout_elements [[maybe_unused]], int slot, UINT vb_idx, UINT elem, UINT stride)
{
	UINT offset = 0;
	UINT alignment;
	UINT size;

	if (slot < 0 || layout_desc[elem].InputSlot != static_cast<UINT>(slot))
		return;

	if (layout_desc[elem].AlignedByteOffset != D3D11_APPEND_ALIGNED_ELEMENT)
	{
		offset = layout_desc[elem].AlignedByteOffset;
	}
	else
	{
		alignment = dxgi_format_alignment(layout_desc[elem].Format);
		if (!alignment)
		{
			fprintf(fd, "# WARNING: Unknown format alignment, vertex buffer may be decoded incorrectly\n");
		}
		else if (offset % alignment)
		{
			fprintf(fd,
			        "# WARNING: Untested alignment code in use, please report incorrectly decoded vertex buffers\n");
			// XXX: Also, what if the entire vertex is misaligned in the buffer?
			offset += alignment - (offset % alignment);
		}
	}

	fprintf(fd, "vb%i[%u]+%03u %s", slot, vb_idx, offset, layout_desc[elem].SemanticName);
	if (layout_desc[elem].SemanticIndex)
		fprintf(fd, "%u", layout_desc[elem].SemanticIndex);
	fprintf(fd, ": ");

	fprint_dxgi_format(fd, layout_desc[elem].Format, buf + offset);
	fprintf(fd, "\n");

	size = dxgi_format_size(layout_desc[elem].Format);
	if (!size)
		fprintf(fd, "# WARNING: Unknown format size, vertex buffer may be decoded incorrectly\n");
	offset += size;
	if (offset > stride)
		fprintf(fd, "# WARNING: Offset exceeded stride, vertex buffer may be decoded incorrectly\n");
}

static void dump_vb_known_layout(FILE *fd, D3D11_MAPPED_SUBRESOURCE *map, const D3D11_INPUT_ELEMENT_DESC *layout_desc,
                                 size_t layout_elements, UINT size, int slot, UINT offset, UINT first, UINT count,
                                 UINT stride)
{
	UINT vertex;
	UINT elem;
	UINT start;
	UINT end;

	start = offset / stride + first;
	end = size / stride;
	if (count)
		end = min(end, start + count);

	for (vertex = start; vertex < end; vertex++)
	{
		fprintf(fd, "\n");
		for (elem = 0; elem < layout_elements; elem++)
		{
			if (layout_desc[elem].InputSlotClass != D3D11_INPUT_PER_VERTEX_DATA)
				continue;

			dump_vb_elem(fd, (uint8_t *)map->pData + static_cast<size_t>(stride) * vertex, layout_desc, layout_elements,
			             slot, vertex - start, elem, stride);
		}
	}
}

static void dump_vb_instance_data(FILE *fd, D3D11_MAPPED_SUBRESOURCE *map, const D3D11_INPUT_ELEMENT_DESC *layout_desc,
                                  size_t layout_elements, UINT size, int slot, UINT offset, UINT first, UINT count,
                                  UINT stride)
{
	UINT instance;
	UINT idx;
	UINT elem;
	UINT start;
	UINT end;

	start = offset / stride + first;
	end = size / stride;
	if (count)
		end = min(end, start + count);

	for (instance = start; instance < end; instance++)
	{
		fprintf(fd, "\n");
		for (elem = 0; elem < layout_elements; elem++)
		{
			if (layout_desc[elem].InputSlotClass != D3D11_INPUT_PER_INSTANCE_DATA)
				continue;

			if (layout_desc[elem].InstanceDataStepRate)
				idx = (instance - start) / layout_desc[elem].InstanceDataStepRate + start;
			else
				idx = instance;

			dump_vb_elem(fd, (uint8_t *)map->pData + static_cast<size_t>(stride) * idx, layout_desc, layout_elements,
			             slot, idx - start, elem, stride);
		}
	}
}

/*
 * Dumps the vertex buffer in several formats.
 * Known limitation: We should wrap the input layout object to get the correct format (and
 * other info like the semantic).
 */
void FrameAnalysisContext::DumpVBTxt(wchar_t *filename, D3D11_MAPPED_SUBRESOURCE *map, UINT size, int slot, UINT stride,
                                     UINT offset, UINT first, UINT count, HackerInputLayout *layout,
                                     D3D11_PRIMITIVE_TOPOLOGY topology, DrawCallInfo *call_info)
{
	FILE *fd = nullptr;
	errno_t err;
	const D3D11_INPUT_ELEMENT_DESC *layout_desc = nullptr;
	size_t layout_elements = 0;
	bool per_vert = false;
	bool per_inst = false;

	err = wfopen_ensuring_access(&fd, filename, L"w");
	if (!fd)
	{
		FALogErr(L"Unable to create %ls: %u\n", filename, err);
		return;
	}

	if (offset)
		fprintf(fd, "byte offset: %u\n", offset);
	fprintf(fd, "stride: %u\n", stride);
	if (first || count)
	{
		fprintf(fd, "first vertex: %u\n", first);
		fprintf(fd, "vertex count: %u\n", count);
	}
	if (call_info && (call_info->FirstInstance || call_info->InstanceCount))
	{
		fprintf(fd, "first instance: %u\n", call_info->FirstInstance);
		fprintf(fd, "instance count: %u\n", call_info->InstanceCount);
	}
	if (topology != D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED)
		fprintf(fd, "topology: %s\n", TopologyStr(topology));
	if (layout)
	{
		layout_desc = layout->GetElements();
		layout_elements = layout->GetElementCount();
		dump_ia_layout(fd, layout_desc, layout_elements, slot, &per_vert, &per_inst);
	}
	if (!stride)
	{
		FALogErr(L"Cannot dump vertex buffer with stride=0\n");
		goto out_close;
	}

	if (layout_desc)
	{
		if (per_vert)
		{
			fprintf(fd, "\nvertex-data:\n");
			dump_vb_known_layout(fd, map, layout_desc, layout_elements, size, slot, offset, first, count, stride);
		}

		if (per_inst && call_info)
		{
			fprintf(fd, "\ninstance-data:\n");
			dump_vb_instance_data(fd, map, layout_desc, layout_elements, size, slot, offset, call_info->FirstInstance,
			                      call_info->InstanceCount, stride);
		}
	}
	else
	{
		dump_vb_unknown_layout(fd, map, size, slot, offset, first, count, stride);
	}

out_close:
	fclose(fd);
}

void FrameAnalysisContext::dedupe_buf_filename_ib_txt(const wchar_t *bin_filename, wchar_t *txt_filename,
                                                      size_t size [[maybe_unused]], DXGI_FORMAT ib_fmt, UINT offset,
                                                      UINT first, UINT count, D3D11_PRIMITIVE_TOPOLOGY topology)
{
	wchar_t *pos;
	size_t rem;

	copy_until_extension(txt_filename, bin_filename, MAX_PATH, &pos, &rem);

	StringCchPrintfExW(pos, rem, &pos, &rem, 0, L"-ib");

	if (ib_fmt != DXGI_FORMAT_UNKNOWN)
		StringCchPrintfExW(pos, rem, &pos, &rem, 0, L"-format=%S", TexFormatStr(ib_fmt));

	if (topology != D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED)
		StringCchPrintfExW(pos, rem, &pos, &rem, 0, L"-topology=%S", TopologyStr(topology));

	if (offset)
		StringCchPrintfExW(pos, rem, &pos, &rem, 0, L"-offset=%u", offset);

	if (first)
		StringCchPrintfExW(pos, rem, &pos, &rem, 0, L"-first=%u", first);

	if (count)
		StringCchPrintfExW(pos, rem, &pos, &rem, 0, L"-count=%u", count);

	if (FAILED(StringCchPrintfW(pos, rem, L".txt")))
		FALogErr(L"Failed to create index buffer filename\n");
}

template <typename IndexT>
static void dump_ib_values(FILE *fd, const void *data, UINT size, UINT offset, UINT first, UINT count, int grouping)
{
	const auto *buf = static_cast<const IndexT *>(data);
	const UINT start = offset / sizeof(IndexT) + first;
	UINT end = size / sizeof(IndexT);
	if (count)
		end = min(end, start + count);

	for (UINT i = start; i < end; i++)
	{
		fputc((i - start) % grouping == 0 ? '\n' : ' ', fd);
		fprintf(fd, "%u", static_cast<unsigned>(buf[i]));
	}
	fputc('\n', fd);
}

void FrameAnalysisContext::DumpIBTxt(wchar_t *filename, D3D11_MAPPED_SUBRESOURCE *map, UINT size, DXGI_FORMAT format,
                                     UINT offset, UINT first, UINT count, D3D11_PRIMITIVE_TOPOLOGY topology)
{
	FILE *fd = nullptr;
	errno_t err;
	int grouping = 1;

	err = wfopen_ensuring_access(&fd, filename, L"w");
	if (!fd)
	{
		FALogErr(L"Unable to create %ls: %u\n", filename, err);
		return;
	}

	fprintf(fd, "byte offset: %u\n", offset);
	if (first || count)
	{
		fprintf(fd, "first index: %u\n", first);
		fprintf(fd, "index count: %u\n", count);
	}

	if (topology != D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED)
		fprintf(fd, "topology: %s\n", TopologyStr(topology));
	switch (topology)
	{
	case D3D11_PRIMITIVE_TOPOLOGY_LINELIST:
		grouping = 2;
		break;
	case D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST:
		grouping = 3;
		break;
		// Future work: Appropriate grouping for other input topologies
	}

	switch (format)
	{
	case DXGI_FORMAT_R16_UINT:
		fprintf(fd, "format: DXGI_FORMAT_R16_UINT\n");
		dump_ib_values<uint16_t>(fd, map->pData, size, offset, first, count, grouping);
		break;
	case DXGI_FORMAT_R32_UINT:
		fprintf(fd, "format: DXGI_FORMAT_R32_UINT\n");
		dump_ib_values<uint32_t>(fd, map->pData, size, offset, first, count, grouping);
		break;
	default:
		// Illegal format for an index buffer
		fprintf(fd, "format %u is illegal\n", format);
		break;
	}

	fclose(fd);
}

template <typename DescType> void FrameAnalysisContext::DumpDesc(DescType *desc, const wchar_t *filename)
{
	FILE *fd = nullptr;
	char buf[256];
	errno_t err;

	StrResourceDesc(buf, 256, desc);

	err = wfopen_ensuring_access(&fd, filename, L"w");
	if (!fd)
	{
		FALogErr(L"Unable to create %ls: %u\n", filename, err);
		return;
	}
	fwrite(buf, 1, strlen(buf), fd);
	putc('\n', fd);
	fclose(fd);
}

bool FrameAnalysisContext::DeferDump2DResource(ID3D11Texture2D *staging, wchar_t *filename,
                                               D3D11_TEXTURE2D_DESC *orig_desc, DXGI_FORMAT format)
{
	if (!(analyse_options & FrameAnalysisOptions::DEFRD_CTX_DELAY))
		return false;

	if (GetPassThroughOrigContext1()->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE)
		return false;

	if (!deferred_tex2d)
	{
		deferred_tex2d = make_unique<FrameAnalysisDeferredTex2D>();
		FALogInfo(L"Creating deferred staging Texture2D list %p on context %p\n", deferred_tex2d.get(), this);
	}

	FALogInfo(L"Deferring Texture2D dump: %ls\n", filename);
	deferred_tex2d->emplace_back(analyse_options, staging, filename, orig_desc, format);

	return true;
}

bool FrameAnalysisContext::DeferDumpBuffer(ID3D11Buffer *staging, D3D11_BUFFER_DESC *orig_desc, wchar_t *filename,
                                           FrameAnalysisOptions buf_type_mask, int idx, DXGI_FORMAT ib_fmt, UINT stride,
                                           UINT offset, UINT first, UINT count, HackerInputLayout *layout,
                                           D3D11_PRIMITIVE_TOPOLOGY topology, DrawCallInfo *call_info,
                                           ID3D11Buffer *staged_ib_for_vb, UINT ib_off_for_vb)
{
	if (!(analyse_options & FrameAnalysisOptions::DEFRD_CTX_DELAY))
		return false;

	if (GetPassThroughOrigContext1()->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE)
		return false;

	if (!deferred_buffers)
	{
		deferred_buffers = make_unique<FrameAnalysisDeferredBuffers>();
		FALogInfo(L"Creating deferred staging Buffer list %p on context %p\n", deferred_buffers.get(), this);
	}

	FALogInfo(L"Deferring Buffer dump: %ls\n", filename);
	deferred_buffers->emplace_back(analyse_options, staging, orig_desc, filename, buf_type_mask, idx, ib_fmt, stride,
	                               offset, first, count, layout, topology, call_info, staged_ib_for_vb, ib_off_for_vb);
	return true;
}

void FrameAnalysisContext::dump_deferred_resources(ID3D11CommandList *command_list)
{
	const ConfigurationReadLock configuration;
	FrameAnalysisDeferredBuffersPtr deferred_buffers = nullptr;
	FrameAnalysisDeferredTex2DPtr deferred_tex2d = nullptr;

	if (!command_list)
		return;

	if (frame_analysis_deferred_buffer_lists.empty() && frame_analysis_deferred_tex2d_lists.empty())
		return;

	EnterCriticalSectionPretty(&G->mCriticalSection);

	if (auto buf_it = frame_analysis_deferred_buffer_lists.find(command_list);
	    buf_it != frame_analysis_deferred_buffer_lists.end())
	{
		deferred_buffers = std::move(buf_it->second);
		frame_analysis_deferred_buffer_lists.erase(buf_it);
	}
	if (deferred_buffers)
	{
		for (FrameAnalysisDeferredDumpBufferArgs &i : *deferred_buffers)
		{
			// Process key inputs to allow user to abort long running frame analysis sessions:
			DispatchInputEvents(GetHackerDevice());
			if (!G->analyse_frame)
				break;

			this->analyse_options = i.analyse_options;
			DumpBufferImmediateCtx(i.staging.Get(), &i.orig_desc, i.filename, i.buf_type_mask, i.idx, i.ib_fmt,
			                       i.stride, i.offset, i.first, i.count, i.layout.Get(), i.topology, &i.call_info,
			                       i.staged_ib_for_vb.Get(), i.ib_off_for_vb);
		}
	}

	if (auto tex_it = frame_analysis_deferred_tex2d_lists.find(command_list);
	    tex_it != frame_analysis_deferred_tex2d_lists.end())
	{
		deferred_tex2d = std::move(tex_it->second);
		frame_analysis_deferred_tex2d_lists.erase(tex_it);
	}
	if (deferred_tex2d)
	{
		for (FrameAnalysisDeferredDumpTex2DArgs &i : *deferred_tex2d)
		{
			// Process key inputs to allow user to abort long running frame analysis sessions:
			DispatchInputEvents(GetHackerDevice());
			if (!G->analyse_frame)
				break;

			this->analyse_options = i.analyse_options;
			Dump2DResourceImmediateCtx(i.staging.Get(), i.filename, &i.orig_desc, i.format);
		}
	}

	LeaveCriticalSection(&G->mCriticalSection);
}

void FrameAnalysisContext::finish_deferred_resources(ID3D11CommandList *command_list)
{
	if (!command_list || (!deferred_buffers && !deferred_tex2d))
		return;

	EnterCriticalSectionPretty(&G->mCriticalSection);

	if (deferred_buffers)
	{
		FALogInfo(L"Finishing deferred staging Buffer list %p on context %p\n", deferred_buffers.get(), this);
		frame_analysis_deferred_buffer_lists.erase(command_list);
		frame_analysis_deferred_buffer_lists.emplace(command_list, std::move(deferred_buffers));
	}

	if (deferred_tex2d)
	{
		FALogInfo(L"Finishing deferred staging Texture2D list %p on context %p\n", deferred_tex2d.get(), this);
		frame_analysis_deferred_tex2d_lists.erase(command_list);
		frame_analysis_deferred_tex2d_lists.emplace(command_list, std::move(deferred_tex2d));
	}

	LeaveCriticalSection(&G->mCriticalSection);
}

template <typename IndexT>
static UINT scan_max_index(const void *data, UINT byte_width, UINT ib_off_for_vb, const DrawCallInfo *call_info)
{
	const auto *buf = static_cast<const IndexT *>(data);
	const UINT ib_start = ib_off_for_vb / sizeof(IndexT) + call_info->FirstIndex;
	UINT ib_end = byte_width / sizeof(IndexT);
	if (call_info->IndexCount)
		ib_end = min(ib_end, ib_start + call_info->IndexCount);

	UINT max_vertex = 0;
	for (UINT i = ib_start; i < ib_end; i++)
		max_vertex = max(max_vertex, static_cast<UINT>(buf[i]));
	return max_vertex + 1;
}

void FrameAnalysisContext::determine_vb_count(UINT *count, ID3D11Buffer *staged_ib_for_vb, DrawCallInfo *call_info,
                                              UINT ib_off_for_vb, DXGI_FORMAT ib_fmt)
{
	D3D11_MAPPED_SUBRESOURCE ib_map;
	D3D11_BUFFER_DESC ib_desc;
	HRESULT hr;

	// If an indexed draw call is in use, scan the staged index buffer from the
	// draw call to find the largest referenced vertex so text dumps stay small.
	if (!staged_ib_for_vb || !call_info || call_info->IndexCount == 0)
		return;

	hr = GetDumpingContext()->Map(staged_ib_for_vb, 0, D3D11_MAP_READ, 0, &ib_map);
	if (FAILED(hr))
	{
		FALogErr(L"determine_vb_count failed to map index buffer staging resource: 0x%x\n", hr);
		return;
	}

	staged_ib_for_vb->GetDesc(&ib_desc);

	switch (ib_fmt)
	{
	case DXGI_FORMAT_R16_UINT:
		*count = scan_max_index<uint16_t>(ib_map.pData, ib_desc.ByteWidth, ib_off_for_vb, call_info);
		break;
	case DXGI_FORMAT_R32_UINT:
		*count = scan_max_index<uint32_t>(ib_map.pData, ib_desc.ByteWidth, ib_off_for_vb, call_info);
		break;
	}

	GetDumpingContext()->Unmap(staged_ib_for_vb, 0);
}

void FrameAnalysisContext::DumpBufferImmediateCtx(ID3D11Buffer *staging, D3D11_BUFFER_DESC *orig_desc, wstring filename,
                                                  FrameAnalysisOptions buf_type_mask, int idx, DXGI_FORMAT ib_fmt,
                                                  UINT stride, UINT offset, UINT first, UINT count,
                                                  HackerInputLayout *layout, D3D11_PRIMITIVE_TOPOLOGY topology,
                                                  DrawCallInfo *call_info, ID3D11Buffer *staged_ib_for_vb,
                                                  UINT ib_off_for_vb)
{
	wchar_t bin_filename[MAX_PATH];
	wchar_t txt_filename[MAX_PATH];
	D3D11_MAPPED_SUBRESOURCE map;
	HRESULT hr;
	FILE *fd = nullptr;
	wchar_t *bin_ext;
	size_t ext;
	errno_t err;

	hr = GetDumpingContext()->Map(staging, 0, D3D11_MAP_READ, 0, &map);
	if (FAILED(hr))
	{
		FALogErr(L"DumpBuffer failed to map staging resource: 0x%x\n", hr);
		return;
	}

	dedupe_buf_filename(staging, orig_desc, &map, bin_filename, MAX_PATH);

	ext = filename.find_last_of(L'.');
	bin_ext = wcsrchr(bin_filename, L'.');
	if (ext == wstring::npos || !bin_ext)
	{
		FALogErr(L"DumpBuffer: Filename missing extension\n");
		goto out_unmap;
	}

	if (analyse_options & FrameAnalysisOptions::FMT_BUF_BIN)
	{
		filename.replace(ext, wstring::npos, L".buf");
		wcscpy_s(bin_ext, MAX_PATH + bin_filename - bin_ext, L".buf");
		FALogInfo(L"Dumping Buffer %ls -> %ls\n", filename.c_str(), bin_filename);

		if (GetFileAttributes(bin_filename) == INVALID_FILE_ATTRIBUTES)
		{
			err = wfopen_ensuring_access(&fd, bin_filename, L"wb");
			if (!fd)
			{
				FALogErr(L"Unable to create %ls: %u\n", bin_filename, err);
				goto out_unmap;
			}
			fwrite(map.pData, 1, orig_desc->ByteWidth, fd);
			fclose(fd);
		}
		link_deduplicated_files(filename.c_str(), bin_filename);
	}

	if (analyse_options & FrameAnalysisOptions::FMT_BUF_TXT)
	{
		filename.replace(ext, wstring::npos, L".txt");

		if (buf_type_mask & FrameAnalysisOptions::DUMP_CB)
		{
			dedupe_buf_filename_txt(bin_filename, txt_filename, MAX_PATH, 'c', idx, stride, offset);
			FALogInfo(L"Dumping Buffer %ls -> %ls\n", filename.c_str(), txt_filename);
			if (GetFileAttributes(txt_filename) == INVALID_FILE_ATTRIBUTES)
			{
				DumpBufferTxt(txt_filename, &map, orig_desc->ByteWidth, 'c', idx, stride, offset);
			}
		}
		else if (buf_type_mask & FrameAnalysisOptions::DUMP_VB)
		{
			determine_vb_count(&count, staged_ib_for_vb, call_info, ib_off_for_vb, ib_fmt);
			dedupe_buf_filename_vb_txt(bin_filename, txt_filename, MAX_PATH, idx, stride, offset, first, count, layout,
			                           topology, call_info);
			FALogInfo(L"Dumping Buffer %ls -> %ls\n", filename.c_str(), txt_filename);
			if (GetFileAttributes(txt_filename) == INVALID_FILE_ATTRIBUTES)
			{
				DumpVBTxt(txt_filename, &map, orig_desc->ByteWidth, idx, stride, offset, first, count, layout, topology,
				          call_info);
			}
		}
		else if (buf_type_mask & FrameAnalysisOptions::DUMP_IB)
		{
			dedupe_buf_filename_ib_txt(bin_filename, txt_filename, MAX_PATH, ib_fmt, offset, first, count, topology);
			FALogInfo(L"Dumping Buffer %ls -> %ls\n", filename.c_str(), txt_filename);
			if (GetFileAttributes(txt_filename) == INVALID_FILE_ATTRIBUTES)
			{
				DumpIBTxt(txt_filename, &map, orig_desc->ByteWidth, ib_fmt, offset, first, count, topology);
			}
		}
		else
		{
			// We don't know what kind of buffer this is, so just
			// use the generic dump routine:

			dedupe_buf_filename_txt(bin_filename, txt_filename, MAX_PATH, '?', idx, stride, offset);
			FALogInfo(L"Dumping Buffer %ls -> %ls\n", filename.c_str(), txt_filename);
			if (GetFileAttributes(txt_filename) == INVALID_FILE_ATTRIBUTES)
			{
				DumpBufferTxt(txt_filename, &map, orig_desc->ByteWidth, '?', idx, stride, offset);
			}
		}
		link_deduplicated_files(filename.c_str(), txt_filename);
	}
	// Future work: Dump UAV, RT and SRV buffers as text taking their format,
	// offset, size, first entry and num entries into account.

	if (analyse_options & FrameAnalysisOptions::FMT_DESC)
	{
		filename.replace(ext, wstring::npos, L".dsc");
		wcscpy_s(bin_ext, MAX_PATH + bin_filename - bin_ext, L".dsc");
		FALogInfo(L"Dumping Buffer %ls -> %ls\n", filename.c_str(), bin_filename);

		if (GetFileAttributes(bin_filename) == INVALID_FILE_ATTRIBUTES)
			DumpDesc(orig_desc, bin_filename);
		link_deduplicated_files(filename.c_str(), bin_filename);
	}

out_unmap:
	GetDumpingContext()->Unmap(staging, 0);
}

void FrameAnalysisContext::DumpBuffer(ID3D11Buffer *buffer, wchar_t *filename, FrameAnalysisOptions buf_type_mask,
                                      int idx, DXGI_FORMAT ib_fmt, UINT stride, UINT offset, UINT first, UINT count,
                                      HackerInputLayout *layout, D3D11_PRIMITIVE_TOPOLOGY topology,
                                      DrawCallInfo *call_info, ID3D11Buffer **staged_ib_ret,
                                      ID3D11Buffer *staged_ib_for_vb, UINT ib_off_for_vb)
{
	D3D11_BUFFER_DESC desc;
	D3D11_BUFFER_DESC orig_desc;
	ID3D11Buffer *staging = nullptr;
	HRESULT hr;

	// Process key inputs to allow user to abort long running frame
	// analysis sessions (this case is specifically for dump_vb and dump_ib
	// which bypasses DumpResource()):
	DispatchInputEvents(GetHackerDevice());
	if (!G->analyse_frame)
		return;

	buffer->GetDesc(&desc);
	memcpy(&orig_desc, &desc, sizeof(D3D11_BUFFER_DESC));

	desc.Usage = D3D11_USAGE_STAGING;
	desc.BindFlags = 0;
	desc.MiscFlags = 0;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

	LockResourceCreationMode();
	hr = GetHackerDevice()->GetPassThroughOrigDevice1()->CreateBuffer(&desc, nullptr, &staging);
	UnlockResourceCreationMode();
	if (FAILED(hr))
	{
		FALogErr(L"DumpBuffer failed to create staging buffer: 0x%x\n", hr);
		return;
	}

	GetDumpingContext()->CopyResource(staging, buffer);

	if (!DeferDumpBuffer(staging, &orig_desc, filename, buf_type_mask, idx, ib_fmt, stride, offset, first, count,
	                     layout, topology, call_info, staged_ib_for_vb, ib_off_for_vb))
		DumpBufferImmediateCtx(staging, &orig_desc, filename, buf_type_mask, idx, ib_fmt, stride, offset, first, count,
		                       layout, topology, call_info, staged_ib_for_vb, ib_off_for_vb);

	// We can return the staged index buffer for later use when dumping the
	// vertex buffers as text, to determine the maximum vertex count:
	if (staged_ib_ret)
	{
		*staged_ib_ret = staging;
		staging->AddRef();
	}

	staging->Release();
}

void FrameAnalysisContext::DumpResource(ID3D11Resource *resource, wchar_t *filename, FrameAnalysisOptions buf_type_mask,
                                        int idx, DXGI_FORMAT format, UINT stride, UINT offset)
{
	D3D11_RESOURCE_DIMENSION dim;

	// Process key inputs to allow user to abort long running frame analysis sessions:
	DispatchInputEvents(GetHackerDevice());
	if (!G->analyse_frame)
		return;

	resource->GetType(&dim);

	switch (dim)
	{
	case D3D11_RESOURCE_DIMENSION_BUFFER:
		if (analyse_options & FrameAnalysisOptions::FMT_BUF_MASK)
			DumpBuffer((ID3D11Buffer *)resource, filename, buf_type_mask, idx, format, stride, offset, 0, 0, nullptr,
			           D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED, nullptr, nullptr, nullptr, 0);
		else
			FALogInfo(L"Skipped dumping Buffer (No buffer formats enabled): %ls\n", filename);
		break;
	case D3D11_RESOURCE_DIMENSION_TEXTURE1D:
		FALogInfo(L"Skipped dumping Texture1D: %ls\n", filename);
		break;
	case D3D11_RESOURCE_DIMENSION_TEXTURE2D:
		if (analyse_options & FrameAnalysisOptions::FMT_2D_MASK)
		{
			if (analyse_options & FrameAnalysisOptions::MONO)
				Dump2DResource((ID3D11Texture2D *)resource, filename, nullptr, format);
		}
		else
			FALogInfo(L"Skipped dumping Texture2D (No Texture2D formats enabled): %ls\n", filename);
		break;
	case D3D11_RESOURCE_DIMENSION_TEXTURE3D:
		FALogInfo(L"Skipped dumping Texture3D: %ls\n", filename);
		break;
	default:
		FALogInfo(L"Skipped dumping resource of unknown type %i: %ls\n", dim, filename);
		break;
	}
}

static BOOL CreateDeferredFADirectory(LPCWSTR path)
{
	DWORD err;

	// Deferred contexts don't have an opportunity to create their
	// dumps directory earlier, so do so now:

	if (!CreateDirectoryEnsuringAccess(path))
	{
		err = GetLastError();
		if (err != ERROR_ALREADY_EXISTS)
		{
			LogInfoW(L"Error creating deferred frame analysis directory: %i\n", err);
			return FALSE;
		}
	}

	return TRUE;
}

void FrameAnalysisContext::get_deduped_dir(wchar_t *path, size_t size)
{
	if (analyse_options & FrameAnalysisOptions::SHARE_DEDUPED)
	{
		if (!GetModuleFileName(migoto_handle, path, (DWORD)size))
			return;
		if (wchar_t *slash = wcsrchr(path, L'\\'))
			slash[1] = 0;
		wcscat_s(path, size, L"FrameAnalysisDeduped");
	}
	else
	{
		_snwprintf_s(path, size, size, L"%ls\\deduped", G->ANALYSIS_PATH);
	}

	CreateDirectoryEnsuringAccess(path);
}

void FrameAnalysisContext::AppendResourceHashToFilename(wchar_t *&pos, size_t &rem, ID3D11Resource *handle,
                                                        uint32_t override_hash)
{
	uint32_t hash = 0;
	uint32_t orig_hash = 0;

	EnterCriticalSectionPretty(&G->mResourcesLock);
	if (const auto res_it = G->mResources.find(handle); res_it != G->mResources.end())
	{
		// If override_hash is provided (e.g. region hash for VB/IB), use it as
		// the display hash so dumped filenames match the hunting overlay.
		hash = override_hash ? override_hash : res_it->second.hash;
		orig_hash = res_it->second.orig_hash;
	}
	LeaveCriticalSection(&G->mResourcesLock);

	if (!hash)
		return;

	if (const auto info_it = G->mResourceInfo.find(orig_hash);
	    info_it != G->mResourceInfo.end() && info_it->second.hash_contaminated)
	{
		const ResourceHashInfo &info = info_it->second;
		StringCchPrintfExW(pos, rem, &pos, &rem, 0, L"=!");
		if (!info.map_contamination.empty())
			StringCchPrintfExW(pos, rem, &pos, &rem, 0, L"M");
		if (!info.update_contamination.empty())
			StringCchPrintfExW(pos, rem, &pos, &rem, 0, L"U");
		if (!info.copy_contamination.empty())
			StringCchPrintfExW(pos, rem, &pos, &rem, 0, L"C");
		if (!info.region_contamination.empty())
			StringCchPrintfExW(pos, rem, &pos, &rem, 0, L"S");
		StringCchPrintfExW(pos, rem, &pos, &rem, 0, L"!");
	}

	StringCchPrintfExW(pos, rem, &pos, &rem, 0, L"=%08x", hash);
	if (hash != orig_hash)
		StringCchPrintfExW(pos, rem, &pos, &rem, 0, L"(%08x)", orig_hash);
}

HRESULT FrameAnalysisContext::FrameAnalysisFilename(wchar_t *filename, size_t size, bool compute, const wchar_t *reg,
                                                    char shader_type, int idx, ID3D11Resource *handle,
                                                    uint32_t override_hash)
{
	wchar_t *pos;
	size_t rem;
	HRESULT hr;

	StringCchPrintfExW(filename, size, &pos, &rem, 0, L"%ls\\", G->ANALYSIS_PATH);
	if (GetPassThroughOrigContext1()->GetType() == D3D11_DEVICE_CONTEXT_DEFERRED)
	{
		StringCchPrintfExW(pos, rem, &pos, &rem, 0, L"ctx-0x%p\\", this);
		if (!CreateDeferredFADirectory(filename))
			return E_FAIL;
	}

	if (!(analyse_options & FrameAnalysisOptions::FILENAME_REG))
	{
		// We don't allow hold to be changed mid-frame due to potential
		// for filename conflicts, so use def_analyse_options:
		if (G->def_analyse_options & FrameAnalysisOptions::HOLD)
			StringCchPrintfExW(pos, rem, &pos, &rem, 0, L"%i.", G->analyse_frame_no);
		StringCchPrintfExW(pos, rem, &pos, &rem, 0, L"%06i-", draw_call);
	}

	if (shader_type)
		StringCchPrintfExW(pos, rem, &pos, &rem, 0, L"%cs-", shader_type);

	StringCchPrintfExW(pos, rem, &pos, &rem, 0, L"%ls", reg);
	if (idx != -1)
		StringCchPrintfExW(pos, rem, &pos, &rem, 0, L"%i", idx);

	if (analyse_options & FrameAnalysisOptions::FILENAME_REG)
	{
		StringCchPrintfExW(pos, rem, &pos, &rem, 0, L"-");
		// We don't allow hold to be changed mid-frame due to potential
		// for filename conflicts, so use def_analyse_options:
		if (G->def_analyse_options & FrameAnalysisOptions::HOLD)
			StringCchPrintfExW(pos, rem, &pos, &rem, 0, L"%i.", G->analyse_frame_no);
		StringCchPrintfExW(pos, rem, &pos, &rem, 0, L"%06i", draw_call);
	}

	AppendResourceHashToFilename(pos, rem, handle, override_hash);

	if (analyse_options & FrameAnalysisOptions::FILENAME_HANDLE)
		StringCchPrintfExW(pos, rem, &pos, &rem, 0, L"@%p", handle);

	if (compute)
	{
		StringCchPrintfExW(pos, rem, &pos, &rem, 0, L"-cs=%016I64x", mCurrentComputeShader);
	}
	else
	{
		if (mCurrentVertexShader)
			StringCchPrintfExW(pos, rem, &pos, &rem, 0, L"-vs=%016I64x", mCurrentVertexShader);
		if (mCurrentHullShader)
			StringCchPrintfExW(pos, rem, &pos, &rem, 0, L"-hs=%016I64x", mCurrentHullShader);
		if (mCurrentDomainShader)
			StringCchPrintfExW(pos, rem, &pos, &rem, 0, L"-ds=%016I64x", mCurrentDomainShader);
		if (mCurrentGeometryShader)
			StringCchPrintfExW(pos, rem, &pos, &rem, 0, L"-gs=%016I64x", mCurrentGeometryShader);
		if (mCurrentPixelShader)
			StringCchPrintfExW(pos, rem, &pos, &rem, 0, L"-ps=%016I64x", mCurrentPixelShader);
	}

	hr = StringCchPrintfW(pos, rem, L".XXX");
	if (FAILED(hr))
	{
		FALogErr(L"Failed to create filename: 0x%x\n", hr);
		// Could create a shorter filename without hashes if this
		// becomes a problem in practice
	}

	return hr;
}

HRESULT FrameAnalysisContext::FrameAnalysisFilenameResource(wchar_t *filename, size_t size, const wchar_t *type,
                                                            ID3D11Resource *handle, bool force_filename_handle)
{
	wchar_t *pos;
	size_t rem;
	HRESULT hr;

	StringCchPrintfExW(filename, size, &pos, &rem, 0, L"%ls\\", G->ANALYSIS_PATH);
	if (GetPassThroughOrigContext1()->GetType() == D3D11_DEVICE_CONTEXT_DEFERRED)
	{
		StringCchPrintfExW(pos, rem, &pos, &rem, 0, L"ctx-0x%p\\", this);
		if (!CreateDeferredFADirectory(filename))
			return E_FAIL;
	}

	// We don't allow hold to be changed mid-frame due to potential
	// for filename conflicts, so use def_analyse_options:
	if (G->def_analyse_options & FrameAnalysisOptions::HOLD)
		StringCchPrintfExW(pos, rem, &pos, &rem, 0, L"%i.", G->analyse_frame_no);
	StringCchPrintfExW(pos, rem, &pos, &rem, 0, L"%06i.%i-", draw_call, non_draw_call_dump_counter);

	StringCchPrintfExW(pos, rem, &pos, &rem, 0, L"%s", type);

	AppendResourceHashToFilename(pos, rem, handle, 0);

	// Always do this for update/unmap resource dumps since hashes are likely to clash:
	if (force_filename_handle || (analyse_options & FrameAnalysisOptions::FILENAME_HANDLE))
		StringCchPrintfExW(pos, rem, &pos, &rem, 0, L"@%p", handle);

	hr = StringCchPrintfW(pos, rem, L".XXX");
	if (FAILED(hr))
		FALogErr(L"Failed to create filename: 0x%x\n", hr);

	return hr;
}

const wchar_t *FrameAnalysisContext::dedupe_tex2d_filename(ID3D11Texture2D *resource, D3D11_TEXTURE2D_DESC *orig_desc,
                                                           wchar_t *dedupe_filename, size_t size,
                                                           const wchar_t *traditional_filename, DXGI_FORMAT format)
{
	D3D11_MAPPED_SUBRESOURCE map;
	HRESULT hr;
	uint32_t hash;
	wchar_t dedupe_dir[MAX_PATH];

	// Many of the files dumped with frame analysis are identical, and this
	// can take a very long time and waste a lot of disk space to dump them
	// all. We employ a new strategy to minimise this by saving only unique
	// files and hardlinking them into their traditional FA location.
	//
	// This function is responsible for finding a filename that will be
	// unique for the given resource, with its current contents (not the
	// contents it was created with). To do this, we will re-hash the
	// resource now. If there happen to be any hash collisions in a frame
	// analysis dump it will become misleading, as the later resource will
	// point to the earlier resource with the same hash, but I'm not
	// expecting this to be a major problem in practice.
	//
	// We use the original description from the resource prior to being
	// staged to try to get the best chance of matching the 3DMigoto hash
	// for textures that have not been changed on the GPU. There may still
	// be reasons it won't if the description retrieved from DirectX
	// doesn't match the description used to create it (e.g. mip-maps being
	// generated after creation I guess).

	hr = GetDumpingContext()->Map(resource, 0, D3D11_MAP_READ, 0, &map);
	if (FAILED(hr))
	{
		FALogErr(L"Frame Analysis filename deduplication failed to map resource: 0x%x\n", hr);
		goto err;
	};

	// CalcTexture2DDataHash takes a D3D11_SUBRESOURCE_DATA*, which happens
	// to be binary identical to a D3D11_MAPPED_SUBRESOURCE (though it is
	// not an array), so we can safely cast it.
	//
	// Now using CalcTexture2DDataHashAccurate to take the full texture
	// into consideration when generating the hash - necessary as our
	// legacy texture hash is very broken (passable for texture filtering,
	// but not for this) and doesn't hash anywhere near the full image, so
	// changes in the mid to lower half of the image won't affect the hash.
	hash = CalcTexture2DDataHashAccurate(orig_desc, (D3D11_SUBRESOURCE_DATA *)&map);
	hash = CalcTexture2DDescHash(hash, orig_desc);

	GetDumpingContext()->Unmap(resource, 0);

	if (format == DXGI_FORMAT_UNKNOWN)
		format = orig_desc->Format;

	get_deduped_dir(dedupe_dir, MAX_PATH);
	_snwprintf_s(dedupe_filename, size, size, L"%ls\\%08x-%S.XXX", dedupe_dir, hash, TexFormatStr(format));

	return dedupe_filename;
err:
	return traditional_filename;
}

void FrameAnalysisContext::dedupe_buf_filename(ID3D11Buffer *resource [[maybe_unused]], D3D11_BUFFER_DESC *orig_desc,
                                               D3D11_MAPPED_SUBRESOURCE *map, wchar_t *dedupe_filename, size_t size)
{
	wchar_t dedupe_dir[MAX_PATH];
	uint32_t hash;

	// Many of the files dumped with frame analysis are identical, and this
	// can take a very long time and waste a lot of disk space to dump them
	// all. We employ a new strategy to minimise this by saving only unique
	// files and hardlinking them into their traditional FA location.
	//
	// This function is responsible for finding a filename that will be
	// unique for the given resource, with its current contents (not the
	// contents it was created with). To do this, we will re-hash the
	// resource now. If there happen to be any hash collisions in a frame
	// analysis dump it will become misleading, as the later resource will
	// point to the earlier resource with the same hash, but I'm not
	// expecting this to be a major problem in practice.
	//
	// We use the original description from the resource prior to being
	// staged to try to get the best chance of matching the 3DMigoto hash
	// for textures that have not been changed on the GPU. There may still
	// be reasons it won't if the description retrieved from DirectX
	// doesn't match the description used to create it (e.g. unused fields
	// for a given buffer type being zeroed out).

	hash = crc32c_hw(0, map->pData, orig_desc->ByteWidth);
	hash = crc32c_hw(hash, orig_desc, sizeof(D3D11_BUFFER_DESC));

	get_deduped_dir(dedupe_dir, MAX_PATH);
	_snwprintf_s(dedupe_filename, size, size, L"%ls\\%08x.XXX", dedupe_dir, hash);
}

void FrameAnalysisContext::rotate_deduped_file(const wchar_t *dedupe_filename)
{
	wchar_t rotated_filename[MAX_PATH];
	unsigned rotate;
	size_t ext_pos;
	const wchar_t *ext;

	ext = wcsrchr(dedupe_filename, L'.');
	if (ext)
	{
		ext_pos = ext - dedupe_filename;
	}
	else
	{
		ext_pos = wcslen(dedupe_filename);
		ext = L"";
	}

	for (rotate = 1; rotate != UINT_MAX; rotate++)
	{
		swprintf_s(rotated_filename, MAX_PATH, L"%.*s.%d%s", (int)ext_pos, dedupe_filename, rotate, ext);

		if (GetFileAttributes(rotated_filename) == INVALID_FILE_ATTRIBUTES)
		{
			// Move the base file to have the rotated filename,
			// then copy it back to the original filename. That
			// way code creating the link doesn't have to know
			// about this rotation, and we only deal with it when
			// we hit the too many hard links error:
			// xxxxxxx.xxx - n hard links
			// xxxxxxx.1.xxx - max 1023 hard links
			// xxxxxxx.2.xxx - max 1023 hard links
			// etc.
			FALogInfo(L"Max hard links exceeded, rotating deduped file: %ls\n", rotated_filename);
			MoveFile(dedupe_filename, rotated_filename);
			CopyFile(rotated_filename, dedupe_filename, TRUE);
			return;
		}
	}

	FALogErr(L"Unable to rotate deduped file: exhausted filename suffixes\n");
}

void FrameAnalysisContext::rotate_when_nearing_hard_link_limit(const wchar_t *dedupe_filename)
{
	HANDLE f;
	BY_HANDLE_FILE_INFORMATION info;

	// Waiting until we hit the hard link limit before rotating a file can
	// result in certin other applications having difficulty if they
	// perform some operation by using a temporary hard link, such as
	// happens when moving files from one directory to another with cygwin,
	// so this function aims to leave one free link for each file. I'm not
	// sure how to query the actual max hard links available at a given
	// path, so for now this assumes the limit is 1024 (NTFS). We will also
	// keep the error path for rotating when actually hitting the limit to
	// handle any cases where the limit may be lower for some reason.

	f = CreateFile(dedupe_filename, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
	               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (f == INVALID_HANDLE_VALUE)
		return;

	if ((GetFileInformationByHandle(f, &info)) && (info.nNumberOfLinks >= 1023))
		rotate_deduped_file(dedupe_filename);

	CloseHandle(f);
}

static bool create_shortcut(const wchar_t *filename, const wchar_t *dedupe_filename)
{
	IShellLink *psl;
	IPersistFile *ppf;
	wchar_t lnk_path[MAX_PATH];

	EnsureCOM();

	// https://msdn.microsoft.com/en-us/library/aa969393.aspx#Shellink_Creating_Shortcut
	HRESULT hr = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLink, (LPVOID *)&psl);
	if (SUCCEEDED(hr))
	{
		psl->SetPath(dedupe_filename);
		hr = psl->QueryInterface(IID_IPersistFile, (LPVOID *)&ppf);
		if (SUCCEEDED(hr))
		{
			swprintf_s(lnk_path, MAX_PATH, L"%s.lnk", filename);
			hr = ppf->Save(lnk_path, TRUE);
			ppf->Release();
		}
		psl->Release();
	}

	return SUCCEEDED(hr);
}

void FrameAnalysisContext::link_deduplicated_files(const wchar_t *filename, const wchar_t *dedupe_filename)
{
	wchar_t relative_path[MAX_PATH] = {0};

	// Bail if source didn't get created:
	if (GetFileAttributes(dedupe_filename) == INVALID_FILE_ATTRIBUTES)
		return;

	// Bail if destination already exists:
	if (GetFileAttributes(filename) != INVALID_FILE_ATTRIBUTES)
		return;

	if (analyse_options & FrameAnalysisOptions::SYMLINK)
	{
		if (PathRelativePathTo(relative_path, filename, 0, dedupe_filename, 0))
		{
			if (CreateSymbolicLink(filename, relative_path, SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE))
				return;
		}

		// May fail if developer mode is not enabled on Windows 10:
		FALogErr(L"Symlinking %ls -> %ls failed (0x%u), trying hard link\n", filename, relative_path, GetLastError());
	}

	rotate_when_nearing_hard_link_limit(dedupe_filename);
	if (CreateHardLink(filename, dedupe_filename, nullptr))
		return;
	if (GetLastError() == ERROR_TOO_MANY_LINKS)
	{
		rotate_deduped_file(dedupe_filename);
		if (CreateHardLink(filename, dedupe_filename, nullptr))
			return;
	}

	// Hard links may fail e.g. if running the game off a FAT32 partition:
	LogDebug("Hard linking %S -> %S failed (0x%u), trying windows shortcut\n", filename, dedupe_filename,
	         GetLastError());

	if (create_shortcut(filename, dedupe_filename))
		return;

	LogDebug("Creating shortcut %S -> %S failed. Cannot deduplicate file, moving back.\n", filename, dedupe_filename);

	if (MoveFile(dedupe_filename, filename))
		return;

	FALogErr(L"All attempts to link deduplicated file failed, giving up: %ls -> %ls\n", filename, dedupe_filename);
}

void FrameAnalysisContext::_DumpCBs(char shader_type, bool compute,
                                    ID3D11Buffer *buffers[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT])
{
	wchar_t filename[MAX_PATH];

	for (UINT i = 0; i < D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT; i++)
	{
		if (!buffers[i])
			continue;

		if (G->analyse_frame)
		{
			const HRESULT hr =
			    FrameAnalysisFilename(filename, MAX_PATH, compute, L"cb", shader_type, static_cast<int>(i), buffers[i]);
			if (SUCCEEDED(hr))
			{
				DumpResource(buffers[i], filename, FrameAnalysisOptions::DUMP_CB, static_cast<int>(i),
				             DXGI_FORMAT_UNKNOWN, 0, 0);
			}
		}

		buffers[i]->Release();
	}
}

void FrameAnalysisContext::_DumpTextures(char shader_type, bool compute,
                                         ID3D11ShaderResourceView *views[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT])
{
	wchar_t filename[MAX_PATH];

	for (UINT i = 0; i < D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT; i++)
	{
		if (!views[i])
			continue;

		if (G->analyse_frame)
		{
			if (G->IniParamsReg >= 0 && i == static_cast<UINT>(G->IniParamsReg))
			{
				FALogInfo(L"Skipped 3DMigoto resource in slot %Cs-t%i\n", shader_type, i);
			}
			else
			{
				ID3D11Resource *resource = nullptr;
				views[i]->GetResource(&resource);
				if (resource)
				{
					D3D11_SHADER_RESOURCE_VIEW_DESC view_desc;
					views[i]->GetDesc(&view_desc);

					const HRESULT hr = FrameAnalysisFilename(filename, MAX_PATH, compute, L"t", shader_type,
					                                         static_cast<int>(i), resource);
					if (SUCCEEDED(hr))
					{
						DumpResource(resource, filename, FrameAnalysisOptions::DUMP_SRV, static_cast<int>(i),
						             view_desc.Format, 0, 0);
					}

					resource->Release();
				}
			}
		}

		views[i]->Release();
	}
}

void FrameAnalysisContext::DumpCBs(bool compute)
{
	ID3D11Buffer *buffers[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT];

	if (compute)
	{
		if (mCurrentComputeShader)
		{
			GetPassThroughOrigContext1()->CSGetConstantBuffers(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT,
			                                                   buffers);
			_DumpCBs('c', compute, buffers);
		}
	}
	else
	{
		if (mCurrentVertexShader)
		{
			GetPassThroughOrigContext1()->VSGetConstantBuffers(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT,
			                                                   buffers);
			_DumpCBs('v', compute, buffers);
		}
		if (mCurrentHullShader)
		{
			GetPassThroughOrigContext1()->HSGetConstantBuffers(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT,
			                                                   buffers);
			_DumpCBs('h', compute, buffers);
		}
		if (mCurrentDomainShader)
		{
			GetPassThroughOrigContext1()->DSGetConstantBuffers(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT,
			                                                   buffers);
			_DumpCBs('d', compute, buffers);
		}
		if (mCurrentGeometryShader)
		{
			GetPassThroughOrigContext1()->GSGetConstantBuffers(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT,
			                                                   buffers);
			_DumpCBs('g', compute, buffers);
		}
		if (mCurrentPixelShader)
		{
			GetPassThroughOrigContext1()->PSGetConstantBuffers(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT,
			                                                   buffers);
			_DumpCBs('p', compute, buffers);
		}
	}
}

void FrameAnalysisContext::DumpMesh(DrawCallInfo *call_info)
{
	bool dump_ibs = !!(analyse_options & FrameAnalysisOptions::DUMP_IB);
	bool dump_vbs = !!(analyse_options & FrameAnalysisOptions::DUMP_VB);
	ID3D11Buffer *staged_ib = nullptr;
	DXGI_FORMAT ib_fmt = DXGI_FORMAT_UNKNOWN;
	UINT ib_off = 0;

	// If we are dumping vertex buffers as text and an indexed draw call
	// was in use, we also need to dump (or at the very least stage) the
	// index buffer so that we can determine the maximum vertex count to
	// dump to keep the text files small. This is not applicable when only
	// dumping vertex buffers as binary, since we always dump the entire
	// buffer in that case.
	if (dump_vbs && (analyse_options & FrameAnalysisOptions::FMT_BUF_TXT) && call_info && call_info->IndexCount)
		dump_ibs = true;

	if (dump_ibs)
		DumpIB(call_info, &staged_ib, &ib_fmt, &ib_off);

	if (dump_vbs)
		DumpVBs(call_info, staged_ib, ib_fmt, ib_off);

	if (staged_ib)
		staged_ib->Release();
}

static bool vb_slot_in_layout(int slot, const HackerInputLayout *layout)
{
	if (!layout)
		return true;

	const D3D11_INPUT_ELEMENT_DESC *elements = layout->GetElements();
	UINT count = layout->GetElementCount();

	for (UINT i = 0; i < count; ++i)
	{
		if (slot >= 0 && elements[i].InputSlot == static_cast<UINT>(slot))
			return true;
	}

	return false;
}

void FrameAnalysisContext::DumpVBs(DrawCallInfo *call_info, ID3D11Buffer *staged_ib, DXGI_FORMAT ib_fmt, UINT ib_off)
{
	ID3D11Buffer *buffers[D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT];
	UINT strides[D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT];
	UINT offsets[D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT];
	D3D11_PRIMITIVE_TOPOLOGY topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
	wchar_t filename[MAX_PATH];
	HRESULT hr;
	UINT i;
	UINT first = 0;
	UINT count = 0;
	HackerInputLayout *layout = nullptr;

	if (call_info)
	{
		first = call_info->FirstVertex;
		count = call_info->VertexCount;
	}

	// The format of each vertex buffer cannot be obtained from this call.
	// Rather, it is available in the input layout assigned to the
	// pipeline, and there is no API to get the layout description, so
	// HackerInputLayout caches the original descriptors when the layout is created.
	ID3D11InputLayout *raw_layout = nullptr;
	IAGetInputLayout(&raw_layout);
	layout = HackerInputLayout::FromLayout(raw_layout);
	if (raw_layout)
		raw_layout->Release();

	GetPassThroughOrigContext1()->IAGetVertexBuffers(0, D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT, buffers, strides,
	                                                 offsets);
	GetPassThroughOrigContext1()->IAGetPrimitiveTopology(&topology);

	for (i = 0; i < D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT; i++)
	{
		if (!buffers[i])
			continue;

		// Skip this vertex buffer if it is not used in the IA layout:
		if (!vb_slot_in_layout(static_cast<int>(i), layout))
		{
			buffers[i]->Release();
			continue;
		}

		uint32_t region_hash = 0;
		if (G->track_region_hashes && strides[i])
		{
			UINT region_offset = GetVertexBufferRegionOffset(strides[i], call_info, offsets[i]);
			UINT region_size = GetVertexBufferRegionSize(strides[i], call_info);
			region_hash = GetRegionHash(this, buffers[i], region_offset, region_size);
		}

		hr = FrameAnalysisFilename(filename, MAX_PATH, false, L"vb", 0, static_cast<int>(i), buffers[i], region_hash);
		if (SUCCEEDED(hr))
		{
			DumpBuffer(buffers[i], filename, FrameAnalysisOptions::DUMP_VB, static_cast<int>(i), ib_fmt, strides[i],
			           offsets[i], first, count, layout, topology, call_info, nullptr, staged_ib, ib_off);
		}

		buffers[i]->Release();
	}

	if (layout)
		layout->Release();
}

void FrameAnalysisContext::DumpIB(DrawCallInfo *call_info, ID3D11Buffer **staged_ib, DXGI_FORMAT *format, UINT *offset)
{
	ID3D11Buffer *buffer = nullptr;
	wchar_t filename[MAX_PATH];
	HRESULT hr;
	UINT first = 0;
	UINT count = 0;
	D3D11_PRIMITIVE_TOPOLOGY topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;

	if (call_info)
	{
		first = call_info->FirstIndex;
		count = call_info->IndexCount;
	}

	GetPassThroughOrigContext1()->IAGetIndexBuffer(&buffer, format, offset);
	if (!buffer)
		return;
	GetPassThroughOrigContext1()->IAGetPrimitiveTopology(&topology);

	uint32_t region_hash = 0;
	if (G->track_region_hashes)
	{
		UINT region_offset = GetIndexBufferRegionOffset(*format, call_info, *offset);
		UINT region_size = GetIndexBufferRegionSize(*format, call_info);
		region_hash = GetRegionHash(this, buffer, region_offset, region_size);
	}

	hr = FrameAnalysisFilename(filename, MAX_PATH, false, L"ib", 0, -1, buffer, region_hash);
	if (SUCCEEDED(hr))
	{
		DumpBuffer(buffer, filename, FrameAnalysisOptions::DUMP_IB, -1, *format, 0, *offset, first, count, nullptr,
		           topology, call_info, staged_ib, nullptr, 0);
	}

	buffer->Release();
}

void FrameAnalysisContext::DumpTextures(bool compute)
{
	ID3D11ShaderResourceView *views[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT];

	if (compute)
	{
		if (mCurrentComputeShader)
		{
			GetPassThroughOrigContext1()->CSGetShaderResources(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT, views);
			_DumpTextures('c', compute, views);
		}
	}
	else
	{
		if (mCurrentVertexShader)
		{
			GetPassThroughOrigContext1()->VSGetShaderResources(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT, views);
			_DumpTextures('v', compute, views);
		}
		if (mCurrentHullShader)
		{
			GetPassThroughOrigContext1()->HSGetShaderResources(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT, views);
			_DumpTextures('h', compute, views);
		}
		if (mCurrentDomainShader)
		{
			GetPassThroughOrigContext1()->DSGetShaderResources(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT, views);
			_DumpTextures('d', compute, views);
		}
		if (mCurrentGeometryShader)
		{
			GetPassThroughOrigContext1()->GSGetShaderResources(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT, views);
			_DumpTextures('g', compute, views);
		}
		if (mCurrentPixelShader)
		{
			GetPassThroughOrigContext1()->PSGetShaderResources(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT, views);
			_DumpTextures('p', compute, views);
		}
	}
}

void FrameAnalysisContext::DumpRenderTargets()
{
	ID3D11RenderTargetView *rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
	wchar_t filename[MAX_PATH];

	GetPassThroughOrigContext1()->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, nullptr);

	for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
	{
		if (!rtvs[i])
			continue;

		if (G->analyse_frame)
		{
			ID3D11Resource *resource = nullptr;
			rtvs[i]->GetResource(&resource);
			if (resource)
			{
				D3D11_RENDER_TARGET_VIEW_DESC view_desc;
				rtvs[i]->GetDesc(&view_desc);

				const HRESULT hr =
				    FrameAnalysisFilename(filename, MAX_PATH, false, L"o", 0, static_cast<int>(i), resource);
				if (SUCCEEDED(hr))
				{
					DumpResource(resource, filename, FrameAnalysisOptions::DUMP_RT, static_cast<int>(i),
					             view_desc.Format, 0, 0);
				}

				resource->Release();
			}
		}

		rtvs[i]->Release();
	}
}

void FrameAnalysisContext::DumpDepthStencilTargets()
{
	ID3D11DepthStencilView *dsv = nullptr;
	ID3D11Resource *resource = nullptr;
	D3D11_DEPTH_STENCIL_VIEW_DESC view_desc;
	wchar_t filename[MAX_PATH];
	HRESULT hr;

	GetPassThroughOrigContext1()->OMGetRenderTargets(0, nullptr, &dsv);
	if (!dsv)
		return;

	dsv->GetResource(&resource);
	if (!resource)
	{
		dsv->Release();
		return;
	}

	dsv->GetDesc(&view_desc);

	hr = FrameAnalysisFilename(filename, MAX_PATH, false, L"oD", 0, -1, resource);
	if (SUCCEEDED(hr))
	{
		DumpResource(resource, filename, FrameAnalysisOptions::DUMP_DEPTH, -1, view_desc.Format, 0, 0);
	}

	resource->Release();
	dsv->Release();
}

void FrameAnalysisContext::DumpUAVs(bool compute)
{
	UINT i;
	ID3D11UnorderedAccessView *uavs[D3D11_1_UAV_SLOT_COUNT] = {};
	ID3D11Resource *resource;
	D3D11_UNORDERED_ACCESS_VIEW_DESC view_desc;
	wchar_t filename[MAX_PATH];
	HRESULT hr;
	UINT num_uavs = D3D11_PS_CS_UAV_REGISTER_COUNT;
	ID3D11Device *device = nullptr;

	GetPassThroughOrigContext1()->GetDevice(&device);
	if (device)
	{
		if (device->GetFeatureLevel() >= D3D_FEATURE_LEVEL_11_1)
			num_uavs = D3D11_1_UAV_SLOT_COUNT;
		device->Release();
	}

	if (compute)
		GetPassThroughOrigContext1()->CSGetUnorderedAccessViews(0, num_uavs, uavs);
	else
		GetPassThroughOrigContext1()->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, num_uavs, uavs);

	for (i = 0; i < num_uavs; ++i)
	{
		if (!uavs[i])
			continue;

		if (G->analyse_frame)
		{
			uavs[i]->GetResource(&resource);
			if (resource)
			{
				uavs[i]->GetDesc(&view_desc);

				// Future work: process description to get offset & size for buffer
				// type UAVs and pass down to dump routines.

				hr = FrameAnalysisFilename(filename, MAX_PATH, compute, L"u", 0, static_cast<int>(i), resource);
				if (SUCCEEDED(hr))
				{
					DumpResource(resource, filename, FrameAnalysisOptions::DUMP_RT, static_cast<int>(i),
					             view_desc.Format, 0, 0);
				}

				resource->Release();
			}
		}

		uavs[i]->Release();
	}
}

bool FrameAnalysisContext::ShouldClearAnalysisView(ID3D11View *view)
{
	if (!(G->cur_analyse_options & FrameAnalysisOptions::CLEAR_RT))
		return false;

	// Use the address of the resource rather than the view to determine if
	// we have seen it before so we don't clear a render target that is
	// simply used as several different types of views:
	ID3D11Resource *resource = nullptr;
	view->GetResource(&resource);
	if (!resource)
		return false;
	resource->Release(); // Don't need the object, only the address

	return G->frame_analysis_seen_rts.insert(resource).second;
}

void FrameAnalysisContext::FrameAnalysisClearRT(ID3D11RenderTargetView *target)
{
	if (!ShouldClearAnalysisView(target))
		return;

	static constexpr FLOAT colour[4] = {0, 0, 0, 0};
	GetPassThroughOrigContext1()->ClearRenderTargetView(target, colour);
}

void FrameAnalysisContext::FrameAnalysisClearUAV(ID3D11UnorderedAccessView *uav)
{
	if (!ShouldClearAnalysisView(uav))
		return;

	static constexpr UINT values[4] = {0, 0, 0, 0};
	GetPassThroughOrigContext1()->ClearUnorderedAccessViewUint(uav, values);
}

void FrameAnalysisContext::FrameAnalysisTrigger(FrameAnalysisOptions new_options)
{
	if (new_options & FrameAnalysisOptions::PERSIST)
	{
		G->cur_analyse_options = new_options;
	}
	else
	{
		if (oneshot_valid)
			oneshot_analyse_options |= new_options;
		else
			oneshot_analyse_options = new_options;
		oneshot_valid = true;
	}
}

void FrameAnalysisContext::update_per_draw_analyse_options()
{
	analyse_options = G->cur_analyse_options;

	// Log whenever new persistent options take effect, but only once:
	if (G->cur_analyse_options & FrameAnalysisOptions::PERSIST)
	{
		FALogInfo(L"analyse_options (persistent): %08x\n", G->cur_analyse_options);
		G->cur_analyse_options &= (FrameAnalysisOptions)~FrameAnalysisOptions::PERSIST;
	}

	if (!oneshot_valid)
		return;

	FALogInfo(L"analyse_options (one-shot): %08x\n", oneshot_analyse_options);

	analyse_options = oneshot_analyse_options;
	oneshot_analyse_options = FrameAnalysisOptions::INVALID;
	oneshot_valid = false;
}

void FrameAnalysisContext::set_default_dump_formats(bool draw)
{
	// Textures: default to .jps when possible, .bin otherwise:
	if (!(analyse_options & FrameAnalysisOptions::FMT_2D_MASK))
		analyse_options |= FrameAnalysisOptions::FMT_2D_AUTO;

	if (!(analyse_options & FrameAnalysisOptions::FMT_BUF_MASK))
	{
		if (draw)
		{
			// If we are dumping specific buffer binds slots default to
			// txt, otherwise buffers aren't dumped by default:
			if (analyse_options & FrameAnalysisOptions::DUMP_XB_MASK)
				analyse_options |= FrameAnalysisOptions::FMT_BUF_TXT;
		}
		else
		{
			// Command list dump, or dump_on_update/unmap - we always want
			// to dump both textures and buffers. For buffers we default to
			// both binary and text for now:
			analyse_options |= FrameAnalysisOptions::FMT_BUF_TXT;
			analyse_options |= FrameAnalysisOptions::FMT_BUF_BIN;
		}
	}
}

void FrameAnalysisContext::FrameAnalysisAfterDraw(bool compute, DrawCallInfo *call_info)
{
	const ConfigurationReadLock configuration;
	update_per_draw_analyse_options();

	// Update: We now have an option to allow analysis on deferred
	// contexts, because it can still be useful to dump some types of
	// resources in these cases. Render and depth targets will be pretty
	// useless, and their use in texture slots will be similarly useless,
	// but textures that come from the CPU, constant buffers, vertex
	// buffers, etc that aren't changed on the GPU can still be useful.
	//
	// Later we might want to think about ways  we could analyse render
	// targets & UAVs in deferred contexts - a simple approach would be to
	// dump out the back buffer after executing a command list in the
	// immediate context, however this would only show the combined result
	// of all the draw calls from the deferred context, and not the results
	// of the individual draw operations.
	//
	// Another more in-depth approach would be to create the stereo
	// resources now and issue the reverse blits, then dump them all after
	// executing the command list. Note that the NVAPI call is not
	// per-context and therefore may have threading issues, and it's not
	// clear if it would have to be enabled while submitting the copy
	// commands in the deferred context, or while playing the command queue
	// in the immediate context, or both.
	if (!(analyse_options & FrameAnalysisOptions::DEFRD_CTX_MASK) &&
	    (GetPassThroughOrigContext1()->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE))
	{
		draw_call++;
		return;
	}

	analyse_options &= (FrameAnalysisOptions)~FrameAnalysisOptions::STEREO_MASK;
	analyse_options |= FrameAnalysisOptions::MONO;

	set_default_dump_formats(true);

	// Grab the critical section now as we may need it several times during
	// dumping for mResources
	EnterCriticalSectionPretty(&G->mCriticalSection);

	setlocale(LC_CTYPE, "en_US.UTF-8");

	if (analyse_options & FrameAnalysisOptions::DUMP_CB)
		DumpCBs(compute);

	if (!compute)
		DumpMesh(call_info);

	if (analyse_options & FrameAnalysisOptions::DUMP_SRV)
		DumpTextures(compute);

	if (analyse_options & FrameAnalysisOptions::DUMP_RT)
	{
		if (!compute)
			DumpRenderTargets();

		// UAVs can be used by both pixel shaders and compute shaders:
		DumpUAVs(compute);
	}

	if (analyse_options & FrameAnalysisOptions::DUMP_DEPTH && !compute)
		DumpDepthStencilTargets();

	setlocale(LC_CTYPE, G->gDefaultLocale.c_str());

	LeaveCriticalSection(&G->mCriticalSection);

	draw_call++;
}

void FrameAnalysisContext::_FrameAnalysisAfterUpdate(ID3D11Resource *resource, FrameAnalysisOptions type_mask,
                                                     const wchar_t *type)
{
	const ConfigurationReadLock configuration;
	wchar_t filename[MAX_PATH];
	HRESULT hr;

	analyse_options = G->cur_analyse_options;

	if (!(analyse_options & type_mask))
		return;

	if (!(analyse_options & FrameAnalysisOptions::DEFRD_CTX_MASK) &&
	    (GetPassThroughOrigContext1()->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE))
	{
		FALogInfo(L"WARNING: dump_on_%ls used on deferred context, but no deferred_ctx options enabled\n", type);
		non_draw_call_dump_counter++;
		return;
	}

	// Don't bother trying to dump as stereo - Map/Unmap/Update are inherently mono
	analyse_options &= (FrameAnalysisOptions)~FrameAnalysisOptions::STEREO_MASK;
	analyse_options |= FrameAnalysisOptions::MONO;

	set_default_dump_formats(false);

	EnterCriticalSectionPretty(&G->mCriticalSection);

	// We don't have a view at this point to get a fully typed format, so
	// we leave format as DXGI_FORMAT_UNKNOWN, which will use the format
	// from the resource description.

	hr = FrameAnalysisFilenameResource(filename, MAX_PATH, type, resource, true);
	if (SUCCEEDED(hr))
	{
		DumpResource(resource, filename, analyse_options, -1, DXGI_FORMAT_UNKNOWN, 0, 0);
	}

	LeaveCriticalSection(&G->mCriticalSection);

	non_draw_call_dump_counter++;
}

void FrameAnalysisContext::FrameAnalysisAfterUnmap(ID3D11Resource *resource)
{
	_FrameAnalysisAfterUpdate(resource, FrameAnalysisOptions::DUMP_ON_UNMAP, L"unmap");
}

void FrameAnalysisContext::FrameAnalysisAfterUpdate(ID3D11Resource *resource)
{
	_FrameAnalysisAfterUpdate(resource, FrameAnalysisOptions::DUMP_ON_UPDATE, L"update");
}

void FrameAnalysisContext::FrameAnalysisDump(ID3D11Resource *resource, FrameAnalysisOptions options,
                                             const wchar_t *target, DXGI_FORMAT format, UINT stride, UINT offset)
{
	const ConfigurationReadLock configuration;
	wchar_t filename[MAX_PATH];
	HRESULT hr;

	analyse_options = options;

	if (!(analyse_options & FrameAnalysisOptions::DEFRD_CTX_MASK) &&
	    (GetPassThroughOrigContext1()->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE))
	{
		// If the dump command is used, the user probably expects it to
		// just work, so turn on dumping from deferred contexts. This
		// generally should be fine since the dump command is only used
		// for specific resources and so we are likely to be able to
		// fit them all in memory. We can't afford the same to
		// analyse_options though.
		analyse_options |= FrameAnalysisOptions::DEFRD_CTX_DELAY;
	}

	analyse_options &= (FrameAnalysisOptions)~FrameAnalysisOptions::STEREO_MASK;
	analyse_options |= FrameAnalysisOptions::MONO;

	set_default_dump_formats(false);

	EnterCriticalSectionPretty(&G->mCriticalSection);

	setlocale(LC_CTYPE, "en_US.UTF-8");

	hr = FrameAnalysisFilenameResource(filename, MAX_PATH, target, resource, false);
	if (FAILED(hr))
	{
		// If the ini section and resource name makes the filename too
		// long, try again without them:
		hr = FrameAnalysisFilenameResource(filename, MAX_PATH, L"...", resource, false);
	}
	if (SUCCEEDED(hr))
		DumpResource(resource, filename, analyse_options, -1, format, stride, offset);

	setlocale(LC_CTYPE, G->gDefaultLocale.c_str());

	LeaveCriticalSection(&G->mCriticalSection);

	non_draw_call_dump_counter++;
}

// -----------------------------------------------------------------------------------------------

void FrameAnalysisContext::LogStageBuffers(const char *name, UINT start, UINT num, ID3D11Buffer *const *buffers)
{
	FrameAnalysisLog("%s(StartSlot:%u, NumBuffers:%u, ppConstantBuffers:0x%p)\n", name, start, num, buffers);
	FrameAnalysisLogResourceArray(start, num, reinterpret_cast<ID3D11Resource *const *>(buffers));
}

void FrameAnalysisContext::LogStageBuffers1(const char *name, UINT start, UINT num, ID3D11Buffer *const *buffers,
                                            const UINT *first, const UINT *counts, bool log_offsets)
{
	FrameAnalysisLog(
	    "%s(StartSlot:%u, NumBuffers:%u, ppConstantBuffers:0x%p, pFirstConstant:0x%p, pNumConstants:0x%p)\n", name,
	    start, num, buffers, first, counts);
	if (log_offsets)
		FrameAnalysisLogConstantBufferArray(start, num, reinterpret_cast<ID3D11Resource *const *>(buffers), first,
		                                    counts);
	else
		FrameAnalysisLogResourceArray(start, num, reinterpret_cast<ID3D11Resource *const *>(buffers));
}

void FrameAnalysisContext::LogStageViews(const char *name, UINT start, UINT num, ID3D11ShaderResourceView *const *views)
{
	FrameAnalysisLog("%s(StartSlot:%u, NumViews:%u, ppShaderResourceViews:0x%p)\n", name, start, num, views);
	FrameAnalysisLogViewArray(start, num, reinterpret_cast<ID3D11View *const *>(views));
}

void FrameAnalysisContext::LogStageSamplers(const char *name, UINT start, UINT num, ID3D11SamplerState *const *samplers)
{
	FrameAnalysisLog("%s(StartSlot:%u, NumSamplers:%u, ppSamplers:0x%p)\n", name, start, num, samplers);
	FrameAnalysisLogMiscArray(start, num, reinterpret_cast<void *const *>(samplers));
}

void FrameAnalysisContext::LogStageSetShader(const char *name, const char *param, ID3D11DeviceChild *shader,
                                             ID3D11ClassInstance *const *instances, UINT num_instances)
{
	FrameAnalysisLogNoNL("%s(%s:0x%p, ppClassInstances:0x%p, NumClassInstances:%u)", name, param, shader, instances,
	                     num_instances);
	FrameAnalysisLogShaderHash(shader);
}

void FrameAnalysisContext::LogStageGetShader(const char *name, const char *param, ID3D11DeviceChild *const *shader,
                                             ID3D11ClassInstance **instances, UINT *num_instances)
{
	FrameAnalysisLogNoNL("%s(%s:0x%p, ppClassInstances:0x%p, pNumClassInstances:0x%p)", name, param, shader, instances,
	                     num_instances);
	if (shader)
		FrameAnalysisLogShaderHash(*shader);
	else
		FrameAnalysisLog("\n");
}

void FrameAnalysisContext::FinishDrawOrDispatch(bool compute, DrawCallInfo *call_info)
{
	if (G->analyse_frame)
		FrameAnalysisAfterDraw(compute, call_info);
	oneshot_valid = false;
	non_draw_call_dump_counter = 0;
}

HRESULT STDMETHODCALLTYPE FrameAnalysisContext::QueryInterface(
    /* [in] */ REFIID riid,
    /* [iid_is][out] */ _COM_Outptr_ void __RPC_FAR * __RPC_FAR * ppvObject)
{
	if (ppvObject && IsEqualIID(riid, IID_FrameAnalysisContext))
	{
		// This is a special case - only 3DMigoto itself should know
		// this IID, so this is us checking if it has a FrameAnalysisContext.
		// There's no need to call through to DX for this one.
		AddRef();
		*ppvObject = this;
		return S_OK;
	}

	return HackerContext::QueryInterface(riid, ppvObject);
}

// Per-stage shader, constant-buffer, SRV, and sampler overrides share logging helpers
// and skip all formatting work via ShouldLogFrameAnalysis() when inactive.
#define DEFINE_FA_STAGE_METHODS(Stage, ShaderInterface, SetParam, GetParam)                                            \
	STDMETHODIMP_(void)                                                                                                \
	FrameAnalysisContext::Stage##SetConstantBuffers(THIS_ UINT StartSlot, UINT NumBuffers,                             \
	                                                ID3D11Buffer *const *ppConstantBuffers)                            \
	{                                                                                                                  \
		if (ShouldLogFrameAnalysis(frame_analysis_log))                                                                \
			LogStageBuffers(#Stage "SetConstantBuffers", StartSlot, NumBuffers, ppConstantBuffers);                    \
		HackerContext::Stage##SetConstantBuffers(StartSlot, NumBuffers, ppConstantBuffers);                            \
	}                                                                                                                  \
	STDMETHODIMP_(void)                                                                                                \
	FrameAnalysisContext::Stage##GetConstantBuffers(THIS_ UINT StartSlot, UINT NumBuffers,                             \
	                                                ID3D11Buffer **ppConstantBuffers)                                  \
	{                                                                                                                  \
		HackerContext::Stage##GetConstantBuffers(StartSlot, NumBuffers, ppConstantBuffers);                            \
		if (ShouldLogFrameAnalysis(frame_analysis_log))                                                                \
			LogStageBuffers(#Stage "GetConstantBuffers", StartSlot, NumBuffers, ppConstantBuffers);                    \
	}                                                                                                                  \
	void STDMETHODCALLTYPE FrameAnalysisContext::Stage##SetConstantBuffers1(                                           \
	    UINT StartSlot, UINT NumBuffers, ID3D11Buffer *const *ppConstantBuffers, const UINT *pFirstConstant,           \
	    const UINT *pNumConstants)                                                                                     \
	{                                                                                                                  \
		if (ShouldLogFrameAnalysis(frame_analysis_log))                                                                \
			LogStageBuffers1(#Stage "SetConstantBuffers1", StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant,   \
			                 pNumConstants, true);                                                                     \
		HackerContext::Stage##SetConstantBuffers1(StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant,            \
		                                          pNumConstants);                                                      \
	}                                                                                                                  \
	void STDMETHODCALLTYPE FrameAnalysisContext::Stage##GetConstantBuffers1(                                           \
	    UINT StartSlot, UINT NumBuffers, ID3D11Buffer **ppConstantBuffers, UINT *pFirstConstant, UINT *pNumConstants)  \
	{                                                                                                                  \
		HackerContext::Stage##GetConstantBuffers1(StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant,            \
		                                          pNumConstants);                                                      \
		if (ShouldLogFrameAnalysis(frame_analysis_log))                                                                \
			LogStageBuffers1(#Stage "GetConstantBuffers1", StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant,   \
			                 pNumConstants, false);                                                                    \
	}                                                                                                                  \
	STDMETHODIMP_(void)                                                                                                \
	FrameAnalysisContext::Stage##SetShaderResources(THIS_ UINT StartSlot, UINT NumViews,                               \
	                                                ID3D11ShaderResourceView *const *ppShaderResourceViews)            \
	{                                                                                                                  \
		if (ShouldLogFrameAnalysis(frame_analysis_log))                                                                \
			LogStageViews(#Stage "SetShaderResources", StartSlot, NumViews, ppShaderResourceViews);                    \
		HackerContext::Stage##SetShaderResources(StartSlot, NumViews, ppShaderResourceViews);                          \
	}                                                                                                                  \
	STDMETHODIMP_(void)                                                                                                \
	FrameAnalysisContext::Stage##GetShaderResources(THIS_ UINT StartSlot, UINT NumViews,                               \
	                                                ID3D11ShaderResourceView **ppShaderResourceViews)                  \
	{                                                                                                                  \
		HackerContext::Stage##GetShaderResources(StartSlot, NumViews, ppShaderResourceViews);                          \
		if (ShouldLogFrameAnalysis(frame_analysis_log))                                                                \
			LogStageViews(#Stage "GetShaderResources", StartSlot, NumViews, ppShaderResourceViews);                    \
	}                                                                                                                  \
	STDMETHODIMP_(void)                                                                                                \
	FrameAnalysisContext::Stage##SetSamplers(THIS_ UINT StartSlot, UINT NumSamplers,                                   \
	                                         ID3D11SamplerState *const *ppSamplers)                                    \
	{                                                                                                                  \
		if (ShouldLogFrameAnalysis(frame_analysis_log))                                                                \
			LogStageSamplers(#Stage "SetSamplers", StartSlot, NumSamplers, ppSamplers);                                \
		HackerContext::Stage##SetSamplers(StartSlot, NumSamplers, ppSamplers);                                         \
	}                                                                                                                  \
	STDMETHODIMP_(void)                                                                                                \
	FrameAnalysisContext::Stage##GetSamplers(THIS_ UINT StartSlot, UINT NumSamplers, ID3D11SamplerState **ppSamplers)  \
	{                                                                                                                  \
		HackerContext::Stage##GetSamplers(StartSlot, NumSamplers, ppSamplers);                                         \
		if (ShouldLogFrameAnalysis(frame_analysis_log))                                                                \
			LogStageSamplers(#Stage "GetSamplers", StartSlot, NumSamplers, ppSamplers);                                \
	}                                                                                                                  \
	STDMETHODIMP_(void)                                                                                                \
	FrameAnalysisContext::Stage##SetShader(THIS_ ShaderInterface *pShader,                                             \
	                                       ID3D11ClassInstance *const *ppClassInstances, UINT NumClassInstances)       \
	{                                                                                                                  \
		if (ShouldLogFrameAnalysis(frame_analysis_log))                                                                \
			LogStageSetShader(#Stage "SetShader", SetParam, pShader, ppClassInstances, NumClassInstances);             \
		HackerContext::Stage##SetShader(pShader, ppClassInstances, NumClassInstances);                                 \
	}                                                                                                                  \
	STDMETHODIMP_(void)                                                                                                \
	FrameAnalysisContext::Stage##GetShader(THIS_ ShaderInterface **ppShader, ID3D11ClassInstance **ppClassInstances,   \
	                                       UINT *pNumClassInstances)                                                   \
	{                                                                                                                  \
		HackerContext::Stage##GetShader(ppShader, ppClassInstances, pNumClassInstances);                               \
		if (ShouldLogFrameAnalysis(frame_analysis_log))                                                                \
			LogStageGetShader(#Stage "GetShader", GetParam, reinterpret_cast<ID3D11DeviceChild *const *>(ppShader),    \
			                  ppClassInstances, pNumClassInstances);                                                   \
	}

DEFINE_FA_STAGE_METHODS(VS, ID3D11VertexShader, "pVertexShader", "ppVertexShader")
DEFINE_FA_STAGE_METHODS(HS, ID3D11HullShader, "pHullShader", "ppHullShader")
DEFINE_FA_STAGE_METHODS(DS, ID3D11DomainShader, "pDomainShader", "ppDomainShader")
DEFINE_FA_STAGE_METHODS(GS, ID3D11GeometryShader, "pShader", "ppGeometryShader")
DEFINE_FA_STAGE_METHODS(PS, ID3D11PixelShader, "pPixelShader", "ppPixelShader")
DEFINE_FA_STAGE_METHODS(CS, ID3D11ComputeShader, "pComputeShader", "ppComputeShader")

#undef DEFINE_FA_STAGE_METHODS

STDMETHODIMP FrameAnalysisContext::Map(THIS_ ID3D11Resource *pResource, UINT Subresource, D3D11_MAP MapType,
                                       UINT MapFlags, D3D11_MAPPED_SUBRESOURCE *pMappedResource)
{
	if (ShouldLogFrameAnalysis(frame_analysis_log))
	{
		FrameAnalysisLogNoNL("Map(pResource:0x%p, Subresource:%u, MapType:%u, MapFlags:%u, pMappedResource:0x%p)",
		                     pResource, Subresource, MapType, MapFlags, pMappedResource);
		FrameAnalysisLogResourceHash(pResource);
	}

	return HackerContext::Map(pResource, Subresource, MapType, MapFlags, pMappedResource);
}

STDMETHODIMP_(void) FrameAnalysisContext::Unmap(THIS_ ID3D11Resource *pResource, UINT Subresource)
{
	if (ShouldLogFrameAnalysis(frame_analysis_log))
	{
		FrameAnalysisLogNoNL("Unmap(pResource:0x%p, Subresource:%u)", pResource, Subresource);
		FrameAnalysisLogResourceHash(pResource);
	}

	HackerContext::Unmap(pResource, Subresource);

	if (G->analyse_frame)
		FrameAnalysisAfterUnmap(pResource);
}

STDMETHODIMP_(void) FrameAnalysisContext::IASetInputLayout(THIS_ ID3D11InputLayout *pInputLayout)
{
	if (ShouldLogFrameAnalysis(frame_analysis_log))
		FrameAnalysisLog("IASetInputLayout(pInputLayout:0x%p)\n", pInputLayout);

	HackerContext::IASetInputLayout(pInputLayout);
}

STDMETHODIMP_(void)
FrameAnalysisContext::IASetVertexBuffers(THIS_ UINT StartSlot, UINT NumBuffers, ID3D11Buffer *const *ppVertexBuffers,
                                         const UINT *pStrides, const UINT *pOffsets)
{
	if (ShouldLogFrameAnalysis(frame_analysis_log))
	{
		FrameAnalysisLog(
		    "IASetVertexBuffers(StartSlot:%u, NumBuffers:%u, ppVertexBuffers:0x%p, pStrides:0x%p, pOffsets:0x%p)\n",
		    StartSlot, NumBuffers, ppVertexBuffers, pStrides, pOffsets);
		FrameAnalysisLogResourceArray(StartSlot, NumBuffers,
		                              reinterpret_cast<ID3D11Resource *const *>(ppVertexBuffers));
	}

	HackerContext::IASetVertexBuffers(StartSlot, NumBuffers, ppVertexBuffers, pStrides, pOffsets);
}

STDMETHODIMP_(void)
FrameAnalysisContext::IASetIndexBuffer(THIS_ ID3D11Buffer *pIndexBuffer, DXGI_FORMAT Format, UINT Offset)
{
	if (ShouldLogFrameAnalysis(frame_analysis_log))
	{
		FrameAnalysisLogNoNL("IASetIndexBuffer(pIndexBuffer:0x%p, Format:%u, Offset:%u)", pIndexBuffer, Format, Offset);
		FrameAnalysisLogResourceHash(pIndexBuffer);
	}

	HackerContext::IASetIndexBuffer(pIndexBuffer, Format, Offset);
}

STDMETHODIMP_(void) FrameAnalysisContext::IASetPrimitiveTopology(THIS_ D3D11_PRIMITIVE_TOPOLOGY Topology)
{
	if (ShouldLogFrameAnalysis(frame_analysis_log))
		FrameAnalysisLog("IASetPrimitiveTopology(Topology:%u)\n", Topology);

	HackerContext::IASetPrimitiveTopology(Topology);
}

STDMETHODIMP_(void) FrameAnalysisContext::Begin(THIS_ ID3D11Asynchronous *pAsync)
{
	if (ShouldLogFrameAnalysis(frame_analysis_log))
	{
		FrameAnalysisLogNoNL("Begin(pAsync:0x%p)", pAsync);
		FrameAnalysisLogAsyncQuery(pAsync);
	}

	HackerContext::Begin(pAsync);
}

STDMETHODIMP_(void) FrameAnalysisContext::End(THIS_ ID3D11Asynchronous *pAsync)
{
	if (ShouldLogFrameAnalysis(frame_analysis_log))
	{
		FrameAnalysisLogNoNL("End(pAsync:0x%p)", pAsync);
		FrameAnalysisLogAsyncQuery(pAsync);
	}

	HackerContext::End(pAsync);
}

STDMETHODIMP FrameAnalysisContext::GetData(THIS_ ID3D11Asynchronous *pAsync, void *pData, UINT DataSize,
                                           UINT GetDataFlags)
{
	HRESULT ret = HackerContext::GetData(pAsync, pData, DataSize, GetDataFlags);

	if (ShouldLogFrameAnalysis(frame_analysis_log))
	{
		FrameAnalysisLogNoNL("GetData(pAsync:0x%p, pData:0x%p, DataSize:%u, GetDataFlags:%u) = %u", pAsync, pData,
		                     DataSize, GetDataFlags, ret);
		FrameAnalysisLogAsyncQuery(pAsync);
		if (SUCCEEDED(ret))
			FrameAnalysisLogData(pData, DataSize);
	}

	return ret;
}

STDMETHODIMP_(void) FrameAnalysisContext::SetPredication(THIS_ ID3D11Predicate *pPredicate, BOOL PredicateValue)
{
	if (ShouldLogFrameAnalysis(frame_analysis_log))
	{
		FrameAnalysisLogNoNL("SetPredication(pPredicate:0x%p, PredicateValue:%s)", pPredicate,
		                     PredicateValue ? "true" : "false");
		FrameAnalysisLogAsyncQuery(pPredicate);
	}

	HackerContext::SetPredication(pPredicate, PredicateValue);
}

STDMETHODIMP_(void)
FrameAnalysisContext::OMSetRenderTargets(THIS_ UINT NumViews, ID3D11RenderTargetView *const *ppRenderTargetViews,
                                         ID3D11DepthStencilView *pDepthStencilView)
{
	if (ShouldLogFrameAnalysis(frame_analysis_log))
	{
		FrameAnalysisLog("OMSetRenderTargets(NumViews:%u, ppRenderTargetViews:0x%p, pDepthStencilView:0x%p)\n",
		                 NumViews, ppRenderTargetViews, pDepthStencilView);
		FrameAnalysisLogViewArray(0, NumViews, reinterpret_cast<ID3D11View *const *>(ppRenderTargetViews));
		FrameAnalysisLogView(-1, "D", pDepthStencilView);
	}

	HackerContext::OMSetRenderTargets(NumViews, ppRenderTargetViews, pDepthStencilView);

	if (G->analyse_frame && ppRenderTargetViews)
	{
		for (UINT i = 0; i < NumViews; ++i)
		{
			if (ppRenderTargetViews[i])
				FrameAnalysisClearRT(ppRenderTargetViews[i]);
		}
	}
}

STDMETHODIMP_(void)
FrameAnalysisContext::OMSetRenderTargetsAndUnorderedAccessViews(
    THIS_ UINT NumRTVs, ID3D11RenderTargetView *const *ppRenderTargetViews, ID3D11DepthStencilView *pDepthStencilView,
    UINT UAVStartSlot, UINT NumUAVs, ID3D11UnorderedAccessView *const *ppUnorderedAccessViews,
    const UINT *pUAVInitialCounts)
{
	if (ShouldLogFrameAnalysis(frame_analysis_log))
	{
		FrameAnalysisLog(
		    "OMSetRenderTargetsAndUnorderedAccessViews(NumRTVs:%i, ppRenderTargetViews:0x%p, pDepthStencilView:0x%p, "
		    "UAVStartSlot:%i, NumUAVs:%u, ppUnorderedAccessViews:0x%p, pUAVInitialCounts:0x%p)\n",
		    NumRTVs, ppRenderTargetViews, pDepthStencilView, UAVStartSlot, NumUAVs, ppUnorderedAccessViews,
		    pUAVInitialCounts);
		FrameAnalysisLogViewArray(0, NumRTVs, reinterpret_cast<ID3D11View *const *>(ppRenderTargetViews));
		FrameAnalysisLogView(-1, "D", pDepthStencilView);
		FrameAnalysisLogViewArray(UAVStartSlot, NumUAVs, reinterpret_cast<ID3D11View *const *>(ppUnorderedAccessViews));
	}

	HackerContext::OMSetRenderTargetsAndUnorderedAccessViews(NumRTVs, ppRenderTargetViews, pDepthStencilView,
	                                                         UAVStartSlot, NumUAVs, ppUnorderedAccessViews,
	                                                         pUAVInitialCounts);

	if (G->analyse_frame)
	{
		if (NumRTVs != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL && ppRenderTargetViews)
		{
			for (UINT i = 0; i < NumRTVs; ++i)
			{
				if (ppRenderTargetViews[i])
					FrameAnalysisClearRT(ppRenderTargetViews[i]);
			}
		}

		if (ppUnorderedAccessViews && (NumUAVs != D3D11_KEEP_UNORDERED_ACCESS_VIEWS))
		{
			for (UINT i = 0; i < NumUAVs; ++i)
			{
				if (ppUnorderedAccessViews[i])
					FrameAnalysisClearUAV(ppUnorderedAccessViews[i]);
			}
		}
	}
}

STDMETHODIMP_(void)
FrameAnalysisContext::OMSetBlendState(THIS_ ID3D11BlendState *pBlendState, const FLOAT BlendFactor[4], UINT SampleMask)
{
	if (ShouldLogFrameAnalysis(frame_analysis_log))
		FrameAnalysisLog("OMSetBlendState(pBlendState:0x%p, BlendFactor:0x%p, SampleMask:%u)\n", pBlendState,
		                 BlendFactor, SampleMask); // Beware dereferencing optional BlendFactor

	HackerContext::OMSetBlendState(pBlendState, BlendFactor, SampleMask);
}

STDMETHODIMP_(void)
FrameAnalysisContext::OMSetDepthStencilState(THIS_ ID3D11DepthStencilState *pDepthStencilState, UINT StencilRef)
{
	if (ShouldLogFrameAnalysis(frame_analysis_log))
		FrameAnalysisLog("OMSetDepthStencilState(pDepthStencilState:0x%p, StencilRef:%u)\n", pDepthStencilState,
		                 StencilRef);

	HackerContext::OMSetDepthStencilState(pDepthStencilState, StencilRef);
}

STDMETHODIMP_(void)
FrameAnalysisContext::SOSetTargets(THIS_ UINT NumBuffers, ID3D11Buffer *const *ppSOTargets, const UINT *pOffsets)
{
	if (ShouldLogFrameAnalysis(frame_analysis_log))
	{
		FrameAnalysisLog("SOSetTargets(NumBuffers:%u, ppSOTargets:0x%p, pOffsets:0x%p)\n", NumBuffers, ppSOTargets,
		                 pOffsets);
		FrameAnalysisLogResourceArray(0, NumBuffers, reinterpret_cast<ID3D11Resource *const *>(ppSOTargets));
	}

	HackerContext::SOSetTargets(NumBuffers, ppSOTargets, pOffsets);
}

STDMETHODIMP_(void)
FrameAnalysisContext::DrawIndexed(THIS_ UINT IndexCount, UINT StartIndexLocation, INT BaseVertexLocation)
{
	if (ShouldLogFrameAnalysis(frame_analysis_log))
		FrameAnalysisLog("DrawIndexed(IndexCount:%u, StartIndexLocation:%u, BaseVertexLocation:%u)\n", IndexCount,
		                 StartIndexLocation, BaseVertexLocation);

	HackerContext::DrawIndexed(IndexCount, StartIndexLocation, BaseVertexLocation);

	DrawCallInfo call_info(DrawCall::DrawIndexed, 0, IndexCount, 0, BaseVertexLocation, StartIndexLocation, 0, nullptr,
	                       0);
	FinishDrawOrDispatch(false, &call_info);
}

STDMETHODIMP_(void) FrameAnalysisContext::Draw(THIS_ UINT VertexCount, UINT StartVertexLocation)
{
	if (ShouldLogFrameAnalysis(frame_analysis_log))
		FrameAnalysisLog("Draw(VertexCount:%u, StartVertexLocation:%u)\n", VertexCount, StartVertexLocation);

	HackerContext::Draw(VertexCount, StartVertexLocation);

	DrawCallInfo call_info(DrawCall::Draw, VertexCount, 0, 0, StartVertexLocation, 0, 0, nullptr, 0);
	FinishDrawOrDispatch(false, &call_info);
}

STDMETHODIMP_(void)
FrameAnalysisContext::DrawIndexedInstanced(THIS_ UINT IndexCountPerInstance, UINT InstanceCount,
                                           UINT StartIndexLocation, INT BaseVertexLocation, UINT StartInstanceLocation)
{
	if (ShouldLogFrameAnalysis(frame_analysis_log))
		FrameAnalysisLog("DrawIndexedInstanced(IndexCountPerInstance:%u, InstanceCount:%u, StartIndexLocation:%u, "
		                 "BaseVertexLocation:%i, StartInstanceLocation:%u)\n",
		                 IndexCountPerInstance, InstanceCount, StartIndexLocation, BaseVertexLocation,
		                 StartInstanceLocation);

	HackerContext::DrawIndexedInstanced(IndexCountPerInstance, InstanceCount, StartIndexLocation, BaseVertexLocation,
	                                    StartInstanceLocation);

	DrawCallInfo call_info(DrawCall::DrawIndexedInstanced, 0, IndexCountPerInstance, InstanceCount, BaseVertexLocation,
	                       StartIndexLocation, StartInstanceLocation, nullptr, 0);
	FinishDrawOrDispatch(false, &call_info);
}

STDMETHODIMP_(void)
FrameAnalysisContext::DrawInstanced(THIS_ UINT VertexCountPerInstance, UINT InstanceCount, UINT StartVertexLocation,
                                    UINT StartInstanceLocation)
{
	if (ShouldLogFrameAnalysis(frame_analysis_log))
		FrameAnalysisLog("DrawInstanced(VertexCountPerInstance:%u, InstanceCount:%u, StartVertexLocation:%u, "
		                 "StartInstanceLocation:%u)\n",
		                 VertexCountPerInstance, InstanceCount, StartVertexLocation, StartInstanceLocation);

	HackerContext::DrawInstanced(VertexCountPerInstance, InstanceCount, StartVertexLocation, StartInstanceLocation);

	DrawCallInfo call_info(DrawCall::DrawInstanced, VertexCountPerInstance, 0, InstanceCount, StartVertexLocation, 0,
	                       StartInstanceLocation, nullptr, 0);
	FinishDrawOrDispatch(false, &call_info);
}

STDMETHODIMP_(void) FrameAnalysisContext::DrawAuto(THIS)
{
	if (ShouldLogFrameAnalysis(frame_analysis_log))
		FrameAnalysisLog("DrawAuto()\n");

	HackerContext::DrawAuto();

	DrawCallInfo call_info(DrawCall::DrawAuto, 0, 0, 0, 0, 0, 0, nullptr, 0);
	FinishDrawOrDispatch(false, &call_info);
}

STDMETHODIMP_(void)
FrameAnalysisContext::DrawIndexedInstancedIndirect(THIS_ ID3D11Buffer *pBufferForArgs, UINT AlignedByteOffsetForArgs)
{
	if (ShouldLogFrameAnalysis(frame_analysis_log))
	{
		FrameAnalysisLogNoNL("DrawIndexedInstancedIndirect(pBufferForArgs:0x%p, AlignedByteOffsetForArgs:%u)",
		                     pBufferForArgs, AlignedByteOffsetForArgs);
		FrameAnalysisLogResourceHash(pBufferForArgs);
	}

	HackerContext::DrawIndexedInstancedIndirect(pBufferForArgs, AlignedByteOffsetForArgs);

	DrawCallInfo call_info(DrawCall::DrawIndexedInstancedIndirect, 0, 0, 0, 0, 0, 0, &pBufferForArgs,
	                       AlignedByteOffsetForArgs);
	FinishDrawOrDispatch(false, &call_info);
}

STDMETHODIMP_(void)
FrameAnalysisContext::DrawInstancedIndirect(THIS_ ID3D11Buffer *pBufferForArgs, UINT AlignedByteOffsetForArgs)
{
	if (ShouldLogFrameAnalysis(frame_analysis_log))
	{
		FrameAnalysisLogNoNL("DrawInstancedIndirect(pBufferForArgs:0x%p, AlignedByteOffsetForArgs:%u)", pBufferForArgs,
		                     AlignedByteOffsetForArgs);
		FrameAnalysisLogResourceHash(pBufferForArgs);
	}

	HackerContext::DrawInstancedIndirect(pBufferForArgs, AlignedByteOffsetForArgs);

	DrawCallInfo call_info(DrawCall::DrawInstancedIndirect, 0, 0, 0, 0, 0, 0, &pBufferForArgs,
	                       AlignedByteOffsetForArgs);
	FinishDrawOrDispatch(false, &call_info);
}

STDMETHODIMP_(void)
FrameAnalysisContext::Dispatch(THIS_ UINT ThreadGroupCountX, UINT ThreadGroupCountY, UINT ThreadGroupCountZ)
{
	if (ShouldLogFrameAnalysis(frame_analysis_log))
		FrameAnalysisLog("Dispatch(ThreadGroupCountX:%u, ThreadGroupCountY:%u, ThreadGroupCountZ:%u)\n",
		                 ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ);

	HackerContext::Dispatch(ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ);

	FinishDrawOrDispatch(true, nullptr);
}

STDMETHODIMP_(void)
FrameAnalysisContext::DispatchIndirect(THIS_ ID3D11Buffer *pBufferForArgs, UINT AlignedByteOffsetForArgs)
{
	if (ShouldLogFrameAnalysis(frame_analysis_log))
	{
		FrameAnalysisLogNoNL("DispatchIndirect(pBufferForArgs:0x%p, AlignedByteOffsetForArgs:%u)", pBufferForArgs,
		                     AlignedByteOffsetForArgs);
		FrameAnalysisLogResourceHash(pBufferForArgs);
	}

	HackerContext::DispatchIndirect(pBufferForArgs, AlignedByteOffsetForArgs);

	FinishDrawOrDispatch(true, nullptr);
}

STDMETHODIMP_(void) FrameAnalysisContext::RSSetState(THIS_ ID3D11RasterizerState *pRasterizerState)
{
	if (ShouldLogFrameAnalysis(frame_analysis_log))
		FrameAnalysisLog("RSSetState(pRasterizerState:0x%p)\n", pRasterizerState);

	HackerContext::RSSetState(pRasterizerState);
}

STDMETHODIMP_(void)
FrameAnalysisContext::RSSetViewports(THIS_ UINT NumViewports, const D3D11_VIEWPORT *pViewports)
{
	if (ShouldLogFrameAnalysis(frame_analysis_log))
		FrameAnalysisLog("RSSetViewports(NumViewports:%u, pViewports:0x%p)\n", NumViewports, pViewports);

	HackerContext::RSSetViewports(NumViewports, pViewports);
}

STDMETHODIMP_(void)
FrameAnalysisContext::RSSetScissorRects(THIS_ UINT NumRects, const D3D11_RECT *pRects)
{
	if (ShouldLogFrameAnalysis(frame_analysis_log))
		FrameAnalysisLog("RSSetScissorRects(NumRects:%u, pRects:0x%p)\n", NumRects, pRects);

	HackerContext::RSSetScissorRects(NumRects, pRects);
}

STDMETHODIMP_(void)
FrameAnalysisContext::CopySubresourceRegion(THIS_ ID3D11Resource *pDstResource, UINT DstSubresource, UINT DstX,
                                            UINT DstY, UINT DstZ, ID3D11Resource *pSrcResource, UINT SrcSubresource,
                                            const D3D11_BOX *pSrcBox)
{
	if (ShouldLogFrameAnalysis(frame_analysis_log))
	{
		FrameAnalysisLog("CopySubresourceRegion(pDstResource:0x%p, DstSubresource:%u, DstX:%u, DstY:%u, DstZ:%u, "
		                 "pSrcResource:0x%p, SrcSubresource:%u, pSrcBox:0x%p)\n",
		                 pDstResource, DstSubresource, DstX, DstY, DstZ, pSrcResource, SrcSubresource, pSrcBox);
		FrameAnalysisLogResource(-1, "Src", pSrcResource);
		FrameAnalysisLogResource(-1, "Dst", pDstResource);
	}

	HackerContext::CopySubresourceRegion(pDstResource, DstSubresource, DstX, DstY, DstZ, pSrcResource, SrcSubresource,
	                                     pSrcBox);
}

STDMETHODIMP_(void)
FrameAnalysisContext::CopyResource(THIS_ ID3D11Resource *pDstResource, ID3D11Resource *pSrcResource)
{
	if (ShouldLogFrameAnalysis(frame_analysis_log))
	{
		FrameAnalysisLog("CopyResource(pDstResource:0x%p, pSrcResource:0x%p)\n", pDstResource, pSrcResource);
		FrameAnalysisLogResource(-1, "Src", pSrcResource);
		FrameAnalysisLogResource(-1, "Dst", pDstResource);
	}

	HackerContext::CopyResource(pDstResource, pSrcResource);
}

STDMETHODIMP_(void)
FrameAnalysisContext::UpdateSubresource(THIS_ ID3D11Resource *pDstResource, UINT DstSubresource,
                                        const D3D11_BOX *pDstBox, const void *pSrcData, UINT SrcRowPitch,
                                        UINT SrcDepthPitch)
{
	if (ShouldLogFrameAnalysis(frame_analysis_log))
	{
		FrameAnalysisLogNoNL("UpdateSubresource(pDstResource:0x%p, DstSubresource:%u, pDstBox:0x%p, pSrcData:0x%p, "
		                     "SrcRowPitch:%u, SrcDepthPitch:%u)",
		                     pDstResource, DstSubresource, pDstBox, pSrcData, SrcRowPitch, SrcDepthPitch);
		FrameAnalysisLogResourceHash(pDstResource);
	}

	HackerContext::UpdateSubresource(pDstResource, DstSubresource, pDstBox, pSrcData, SrcRowPitch, SrcDepthPitch);

	if (G->analyse_frame)
		FrameAnalysisAfterUpdate(pDstResource);
}

STDMETHODIMP_(void)
FrameAnalysisContext::CopyStructureCount(THIS_ ID3D11Buffer *pDstBuffer, UINT DstAlignedByteOffset,
                                         ID3D11UnorderedAccessView *pSrcView)
{
	if (ShouldLogFrameAnalysis(frame_analysis_log))
	{
		FrameAnalysisLog("CopyStructureCount(pDstBuffer:0x%p, DstAlignedByteOffset:%u, pSrcView:0x%p)\n", pDstBuffer,
		                 DstAlignedByteOffset, pSrcView);
		FrameAnalysisLogView(-1, "Src", pSrcView);
		FrameAnalysisLogResource(-1, "Dst", pDstBuffer);
	}

	HackerContext::CopyStructureCount(pDstBuffer, DstAlignedByteOffset, pSrcView);
}

STDMETHODIMP_(void)
FrameAnalysisContext::ClearRenderTargetView(THIS_ ID3D11RenderTargetView *pRenderTargetView, const FLOAT ColorRGBA[4])
{
	if (ShouldLogFrameAnalysis(frame_analysis_log))
	{
		FrameAnalysisLog("ClearRenderTargetView(pRenderTargetView:0x%p, ColorRGBA:0x%p)\n", pRenderTargetView,
		                 ColorRGBA);
		FrameAnalysisLogView(-1, "", pRenderTargetView);
	}

	HackerContext::ClearRenderTargetView(pRenderTargetView, ColorRGBA);
}

STDMETHODIMP_(void)
FrameAnalysisContext::ClearUnorderedAccessViewUint(THIS_ ID3D11UnorderedAccessView *pUnorderedAccessView,
                                                   const UINT Values[4])
{
	if (ShouldLogFrameAnalysis(frame_analysis_log))
	{
		FrameAnalysisLog("ClearUnorderedAccessViewUint(pUnorderedAccessView:0x%p, Values:0x%p)\n", pUnorderedAccessView,
		                 Values);
		FrameAnalysisLogView(-1, "", pUnorderedAccessView);
	}

	HackerContext::ClearUnorderedAccessViewUint(pUnorderedAccessView, Values);
}

STDMETHODIMP_(void)
FrameAnalysisContext::ClearUnorderedAccessViewFloat(THIS_ ID3D11UnorderedAccessView *pUnorderedAccessView,
                                                    const FLOAT Values[4])
{
	if (ShouldLogFrameAnalysis(frame_analysis_log))
	{
		FrameAnalysisLog("ClearUnorderedAccessViewFloat(pUnorderedAccessView:0x%p, Values:0x%p)\n",
		                 pUnorderedAccessView, Values);
		FrameAnalysisLogView(-1, "", pUnorderedAccessView);
	}

	HackerContext::ClearUnorderedAccessViewFloat(pUnorderedAccessView, Values);
}

STDMETHODIMP_(void)
FrameAnalysisContext::ClearDepthStencilView(THIS_ ID3D11DepthStencilView *pDepthStencilView, UINT ClearFlags,
                                            FLOAT Depth, UINT8 Stencil)
{
	if (ShouldLogFrameAnalysis(frame_analysis_log))
	{
		FrameAnalysisLog("ClearDepthStencilView(pDepthStencilView:0x%p, ClearFlags:%u, Depth:%f, Stencil:%u)\n",
		                 pDepthStencilView, ClearFlags, Depth, Stencil);
		FrameAnalysisLogView(-1, "", pDepthStencilView);
	}

	HackerContext::ClearDepthStencilView(pDepthStencilView, ClearFlags, Depth, Stencil);
}

STDMETHODIMP_(void) FrameAnalysisContext::GenerateMips(THIS_ ID3D11ShaderResourceView *pShaderResourceView)
{
	if (ShouldLogFrameAnalysis(frame_analysis_log))
	{
		FrameAnalysisLog("GenerateMips(pShaderResourceView:0x%p)\n", pShaderResourceView);
		FrameAnalysisLogView(-1, "", pShaderResourceView);
	}

	HackerContext::GenerateMips(pShaderResourceView);
}

STDMETHODIMP_(void) FrameAnalysisContext::SetResourceMinLOD(THIS_ ID3D11Resource *pResource, FLOAT MinLOD)
{
	if (ShouldLogFrameAnalysis(frame_analysis_log))
	{
		FrameAnalysisLogNoNL("SetResourceMinLOD(pResource:0x%p)", pResource);
		FrameAnalysisLogResourceHash(pResource);
	}

	HackerContext::SetResourceMinLOD(pResource, MinLOD);
}

STDMETHODIMP_(FLOAT) FrameAnalysisContext::GetResourceMinLOD(THIS_ ID3D11Resource *pResource)
{
	FLOAT ret = HackerContext::GetResourceMinLOD(pResource);

	if (ShouldLogFrameAnalysis(frame_analysis_log))
	{
		FrameAnalysisLogNoNL("GetResourceMinLOD(pResource:0x%p) = %f", pResource, ret);
		FrameAnalysisLogResourceHash(pResource);
	}
	return ret;
}

STDMETHODIMP_(void)
FrameAnalysisContext::ResolveSubresource(THIS_ ID3D11Resource *pDstResource, UINT DstSubresource,
                                         ID3D11Resource *pSrcResource, UINT SrcSubresource, DXGI_FORMAT Format)
{
	if (ShouldLogFrameAnalysis(frame_analysis_log))
	{
		FrameAnalysisLog("ResolveSubresource(pDstResource:0x%p, DstSubresource:%u, pSrcResource:0x%p, "
		                 "SrcSubresource:%u, Format:%u)\n",
		                 pDstResource, DstSubresource, pSrcResource, SrcSubresource, Format);
		FrameAnalysisLogResource(-1, "Src", pSrcResource);
		FrameAnalysisLogResource(-1, "Dst", pDstResource);
	}

	HackerContext::ResolveSubresource(pDstResource, DstSubresource, pSrcResource, SrcSubresource, Format);
}

STDMETHODIMP_(void)
FrameAnalysisContext::ExecuteCommandList(THIS_ ID3D11CommandList *pCommandList, BOOL RestoreContextState)
{
	if (ShouldLogFrameAnalysis(frame_analysis_log))
		FrameAnalysisLog("ExecuteCommandList(pCommandList:0x%p, RestoreContextState:%s)\n", pCommandList,
		                 RestoreContextState ? "true" : "false");

	HackerContext::ExecuteCommandList(pCommandList, RestoreContextState);

	dump_deferred_resources(pCommandList);
}

STDMETHODIMP_(void)
FrameAnalysisContext::CSSetUnorderedAccessViews(THIS_ UINT StartSlot, UINT NumUAVs,
                                                ID3D11UnorderedAccessView *const *ppUnorderedAccessViews,
                                                const UINT *pUAVInitialCounts)
{
	if (ShouldLogFrameAnalysis(frame_analysis_log))
	{
		FrameAnalysisLog("CSSetUnorderedAccessViews(StartSlot:%u, NumUAVs:%u, ppUnorderedAccessViews:0x%p, "
		                 "pUAVInitialCounts:0x%p)\n",
		                 StartSlot, NumUAVs, ppUnorderedAccessViews, pUAVInitialCounts);
		FrameAnalysisLogViewArray(StartSlot, NumUAVs, reinterpret_cast<ID3D11View *const *>(ppUnorderedAccessViews));
	}

	HackerContext::CSSetUnorderedAccessViews(StartSlot, NumUAVs, ppUnorderedAccessViews, pUAVInitialCounts);

	if (G->analyse_frame && ppUnorderedAccessViews)
	{
		for (UINT i = 0; i < NumUAVs; ++i)
		{
			if (ppUnorderedAccessViews[i])
				FrameAnalysisClearUAV(ppUnorderedAccessViews[i]);
		}
	}
}

STDMETHODIMP_(void) FrameAnalysisContext::IAGetInputLayout(THIS_ ID3D11InputLayout **ppInputLayout)
{
	HackerContext::IAGetInputLayout(ppInputLayout);

	if (ShouldLogFrameAnalysis(frame_analysis_log))
		FrameAnalysisLog("IAGetInputLayout(ppInputLayout:0x%p)\n", ppInputLayout);
}

STDMETHODIMP_(void)
FrameAnalysisContext::IAGetVertexBuffers(THIS_ UINT StartSlot, UINT NumBuffers, ID3D11Buffer **ppVertexBuffers,
                                         UINT *pStrides, UINT *pOffsets)
{
	HackerContext::IAGetVertexBuffers(StartSlot, NumBuffers, ppVertexBuffers, pStrides, pOffsets);

	if (ShouldLogFrameAnalysis(frame_analysis_log))
	{
		FrameAnalysisLog(
		    "IAGetVertexBuffers(StartSlot:%u, NumBuffers:%u, ppVertexBuffers:0x%p, pStrides:0x%p, pOffsets:0x%p)\n",
		    StartSlot, NumBuffers, ppVertexBuffers, pStrides, pOffsets);
		FrameAnalysisLogResourceArray(StartSlot, NumBuffers,
		                              reinterpret_cast<ID3D11Resource *const *>(ppVertexBuffers));
	}
}

STDMETHODIMP_(void)
FrameAnalysisContext::IAGetIndexBuffer(THIS_ ID3D11Buffer **pIndexBuffer, DXGI_FORMAT *Format, UINT *Offset)
{
	HackerContext::IAGetIndexBuffer(pIndexBuffer, Format, Offset);

	if (ShouldLogFrameAnalysis(frame_analysis_log))
		FrameAnalysisLog("IAGetIndexBuffer(pIndexBuffer:0x%p, Format:0x%p, Offset:0x%p)\n", pIndexBuffer, Format,
		                 Offset);
}

STDMETHODIMP_(void) FrameAnalysisContext::IAGetPrimitiveTopology(THIS_ D3D11_PRIMITIVE_TOPOLOGY *pTopology)
{
	HackerContext::IAGetPrimitiveTopology(pTopology);

	if (ShouldLogFrameAnalysis(frame_analysis_log))
		FrameAnalysisLog("IAGetPrimitiveTopology(pTopology:0x%p)\n", pTopology);
}

STDMETHODIMP_(void) FrameAnalysisContext::GetPredication(THIS_ ID3D11Predicate **ppPredicate, BOOL *pPredicateValue)
{
	HackerContext::GetPredication(ppPredicate, pPredicateValue);

	if (ShouldLogFrameAnalysis(frame_analysis_log))
	{
		FrameAnalysisLogNoNL("GetPredication(ppPredicate:0x%p, pPredicateValue:0x%p)", ppPredicate, pPredicateValue);
		FrameAnalysisLogAsyncQuery(ppPredicate ? *ppPredicate : nullptr);
	}
}

STDMETHODIMP_(void)
FrameAnalysisContext::OMGetRenderTargets(THIS_ UINT NumViews, ID3D11RenderTargetView **ppRenderTargetViews,
                                         ID3D11DepthStencilView **ppDepthStencilView)
{
	HackerContext::OMGetRenderTargets(NumViews, ppRenderTargetViews, ppDepthStencilView);

	if (ShouldLogFrameAnalysis(frame_analysis_log))
	{
		FrameAnalysisLog("OMGetRenderTargets(NumViews:%u, ppRenderTargetViews:0x%p, ppDepthStencilView:0x%p)\n",
		                 NumViews, ppRenderTargetViews, ppDepthStencilView);
		FrameAnalysisLogViewArray(0, NumViews, reinterpret_cast<ID3D11View *const *>(ppRenderTargetViews));
		if (ppDepthStencilView)
			FrameAnalysisLogView(-1, "D", *ppDepthStencilView);
	}
}

STDMETHODIMP_(void)
FrameAnalysisContext::OMGetRenderTargetsAndUnorderedAccessViews(THIS_ UINT NumRTVs,
                                                                ID3D11RenderTargetView **ppRenderTargetViews,
                                                                ID3D11DepthStencilView **ppDepthStencilView,
                                                                UINT UAVStartSlot, UINT NumUAVs,
                                                                ID3D11UnorderedAccessView **ppUnorderedAccessViews)
{
	HackerContext::OMGetRenderTargetsAndUnorderedAccessViews(NumRTVs, ppRenderTargetViews, ppDepthStencilView,
	                                                         UAVStartSlot, NumUAVs, ppUnorderedAccessViews);

	if (ShouldLogFrameAnalysis(frame_analysis_log))
	{
		FrameAnalysisLog("OMGetRenderTargetsAndUnorderedAccessViews(NumRTVs:%i, ppRenderTargetViews:0x%p, "
		                 "ppDepthStencilView:0x%p, UAVStartSlot:%i, NumUAVs:%u, ppUnorderedAccessViews:0x%p)\n",
		                 NumRTVs, ppRenderTargetViews, ppDepthStencilView, UAVStartSlot, NumUAVs,
		                 ppUnorderedAccessViews);
		FrameAnalysisLogViewArray(0, NumRTVs, reinterpret_cast<ID3D11View *const *>(ppRenderTargetViews));
		if (ppDepthStencilView)
			FrameAnalysisLogView(-1, "D", *ppDepthStencilView);
		FrameAnalysisLogViewArray(UAVStartSlot, NumUAVs, reinterpret_cast<ID3D11View *const *>(ppUnorderedAccessViews));
	}
}

STDMETHODIMP_(void)
FrameAnalysisContext::OMGetBlendState(THIS_ ID3D11BlendState **ppBlendState, FLOAT BlendFactor[4], UINT *pSampleMask)
{
	HackerContext::OMGetBlendState(ppBlendState, BlendFactor, pSampleMask);

	if (ShouldLogFrameAnalysis(frame_analysis_log))
		FrameAnalysisLog("OMGetBlendState(ppBlendState:0x%p, BlendFactor:0x%p, pSampleMask:0x%p)\n", ppBlendState,
		                 BlendFactor, pSampleMask);
}

STDMETHODIMP_(void)
FrameAnalysisContext::OMGetDepthStencilState(THIS_ ID3D11DepthStencilState **ppDepthStencilState, UINT *pStencilRef)
{
	HackerContext::OMGetDepthStencilState(ppDepthStencilState, pStencilRef);

	if (ShouldLogFrameAnalysis(frame_analysis_log))
		FrameAnalysisLog("OMGetDepthStencilState(ppDepthStencilState:0x%p, pStencilRef:0x%p)\n", ppDepthStencilState,
		                 pStencilRef);
}

STDMETHODIMP_(void) FrameAnalysisContext::SOGetTargets(THIS_ UINT NumBuffers, ID3D11Buffer **ppSOTargets)
{
	HackerContext::SOGetTargets(NumBuffers, ppSOTargets);

	if (ShouldLogFrameAnalysis(frame_analysis_log))
	{
		FrameAnalysisLog("SOGetTargets(NumBuffers:%u, ppSOTargets:0x%p)\n", NumBuffers, ppSOTargets);
		FrameAnalysisLogResourceArray(0, NumBuffers, reinterpret_cast<ID3D11Resource *const *>(ppSOTargets));
	}
}

STDMETHODIMP_(void) FrameAnalysisContext::RSGetState(THIS_ ID3D11RasterizerState **ppRasterizerState)
{
	HackerContext::RSGetState(ppRasterizerState);

	if (ShouldLogFrameAnalysis(frame_analysis_log))
		FrameAnalysisLog("RSGetState(ppRasterizerState:0x%p)\n", ppRasterizerState);
}

STDMETHODIMP_(void) FrameAnalysisContext::RSGetViewports(THIS_ UINT *pNumViewports, D3D11_VIEWPORT *pViewports)
{
	HackerContext::RSGetViewports(pNumViewports, pViewports);

	if (ShouldLogFrameAnalysis(frame_analysis_log))
		FrameAnalysisLog("RSGetViewports(pNumViewports:0x%p, pViewports:0x%p)\n", pNumViewports, pViewports);
}

STDMETHODIMP_(void) FrameAnalysisContext::RSGetScissorRects(THIS_ UINT *pNumRects, D3D11_RECT *pRects)
{
	HackerContext::RSGetScissorRects(pNumRects, pRects);

	if (ShouldLogFrameAnalysis(frame_analysis_log))
		FrameAnalysisLog("RSGetScissorRects(pNumRects:0x%p, pRects:0x%p)\n", pNumRects, pRects);
}

STDMETHODIMP_(void)
FrameAnalysisContext::CSGetUnorderedAccessViews(THIS_ UINT StartSlot, UINT NumUAVs,
                                                ID3D11UnorderedAccessView **ppUnorderedAccessViews)
{
	HackerContext::CSGetUnorderedAccessViews(StartSlot, NumUAVs, ppUnorderedAccessViews);

	if (ShouldLogFrameAnalysis(frame_analysis_log))
	{
		FrameAnalysisLog("CSGetUnorderedAccessViews(StartSlot:%u, NumUAVs:%u, ppUnorderedAccessViews:0x%p)\n",
		                 StartSlot, NumUAVs, ppUnorderedAccessViews);
		FrameAnalysisLogViewArray(StartSlot, NumUAVs, reinterpret_cast<ID3D11View *const *>(ppUnorderedAccessViews));
	}
}

STDMETHODIMP_(void) FrameAnalysisContext::ClearState(THIS)
{
	if (ShouldLogFrameAnalysis(frame_analysis_log))
		FrameAnalysisLog("ClearState()\n");

	HackerContext::ClearState();
}

STDMETHODIMP_(void) FrameAnalysisContext::Flush(THIS)
{
	if (ShouldLogFrameAnalysis(frame_analysis_log))
		FrameAnalysisLog("Flush()\n");

	HackerContext::Flush();
}

STDMETHODIMP_(D3D11_DEVICE_CONTEXT_TYPE) FrameAnalysisContext::GetType(THIS)
{
	D3D11_DEVICE_CONTEXT_TYPE ret = HackerContext::GetType();

	if (ShouldLogFrameAnalysis(frame_analysis_log))
		FrameAnalysisLog("GetType() = %u\n", ret);
	return ret;
}

STDMETHODIMP_(UINT) FrameAnalysisContext::GetContextFlags(THIS)
{
	UINT ret = HackerContext::GetContextFlags();

	if (ShouldLogFrameAnalysis(frame_analysis_log))
		FrameAnalysisLog("GetContextFlags() = %u\n", ret);
	return ret;
}

STDMETHODIMP FrameAnalysisContext::FinishCommandList(THIS_ BOOL RestoreDeferredContextState,
                                                     ID3D11CommandList **ppCommandList)
{
	HRESULT ret = HackerContext::FinishCommandList(RestoreDeferredContextState, ppCommandList);

	if (ShouldLogFrameAnalysis(frame_analysis_log))
		FrameAnalysisLog("FinishCommandList(ppCommandList:0x%p -> 0x%p) = %u\n", ppCommandList,
		                 ppCommandList ? *ppCommandList : nullptr, ret);

	if (ppCommandList)
		finish_deferred_resources(*ppCommandList);

	return ret;
}

void STDMETHODCALLTYPE FrameAnalysisContext::CopySubresourceRegion1(ID3D11Resource *pDstResource, UINT DstSubresource,
                                                                    UINT DstX, UINT DstY, UINT DstZ,
                                                                    ID3D11Resource *pSrcResource, UINT SrcSubresource,
                                                                    const D3D11_BOX *pSrcBox, UINT CopyFlags)
{
	if (ShouldLogFrameAnalysis(frame_analysis_log))
	{
		FrameAnalysisLog("CopySubresourceRegion1(pDstResource:0x%p, DstSubresource:%u, DstX:%u, DstY:%u, DstZ:%u, "
		                 "pSrcResource:0x%p, SrcSubresource:%u, pSrcBox:0x%p, CopyFlags:%u)\n",
		                 pDstResource, DstSubresource, DstX, DstY, DstZ, pSrcResource, SrcSubresource, pSrcBox,
		                 CopyFlags);
		FrameAnalysisLogResource(-1, "Src", pSrcResource);
		FrameAnalysisLogResource(-1, "Dst", pDstResource);
	}

	HackerContext::CopySubresourceRegion1(pDstResource, DstSubresource, DstX, DstY, DstZ, pSrcResource, SrcSubresource,
	                                      pSrcBox, CopyFlags);
}

void STDMETHODCALLTYPE FrameAnalysisContext::UpdateSubresource1(ID3D11Resource *pDstResource, UINT DstSubresource,
                                                                const D3D11_BOX *pDstBox, const void *pSrcData,
                                                                UINT SrcRowPitch, UINT SrcDepthPitch, UINT CopyFlags)
{
	if (ShouldLogFrameAnalysis(frame_analysis_log))
	{
		FrameAnalysisLogNoNL("UpdateSubresource1(pDstResource:0x%p, DstSubresource:%u, pDstBox:0x%p, pSrcData:0x%p, "
		                     "SrcRowPitch:%u, SrcDepthPitch:%u, CopyFlags:%u)",
		                     pDstResource, DstSubresource, pDstBox, pSrcData, SrcRowPitch, SrcDepthPitch, CopyFlags);
		FrameAnalysisLogResourceHash(pDstResource);
	}

	HackerContext::UpdateSubresource1(pDstResource, DstSubresource, pDstBox, pSrcData, SrcRowPitch, SrcDepthPitch,
	                                  CopyFlags);
}

void STDMETHODCALLTYPE FrameAnalysisContext::DiscardResource(ID3D11Resource *pResource)
{
	if (ShouldLogFrameAnalysis(frame_analysis_log))
	{
		FrameAnalysisLogNoNL("DiscardResource(pResource:0x%p)", pResource);
		FrameAnalysisLogResourceHash(pResource);
	}

	HackerContext::DiscardResource(pResource);
}

void STDMETHODCALLTYPE FrameAnalysisContext::DiscardView(ID3D11View *pResourceView)
{
	if (ShouldLogFrameAnalysis(frame_analysis_log))
	{
		FrameAnalysisLog("DiscardView(pResourceView:0x%p)\n", pResourceView);
		FrameAnalysisLogView(-1, "", pResourceView);
	}

	HackerContext::DiscardView(pResourceView);
}

void STDMETHODCALLTYPE FrameAnalysisContext::SwapDeviceContextState(ID3DDeviceContextState *pState,
                                                                    ID3DDeviceContextState **ppPreviousState)
{
	if (ShouldLogFrameAnalysis(frame_analysis_log))
		FrameAnalysisLog("SwapDeviceContextState(pState:0x%p, ppPreviousState:0x%p)\n", pState, ppPreviousState);

	HackerContext::SwapDeviceContextState(pState, ppPreviousState);
}

void STDMETHODCALLTYPE FrameAnalysisContext::ClearView(ID3D11View *pView, const FLOAT Color[4], const D3D11_RECT *pRect,
                                                       UINT NumRects)
{
	if (ShouldLogFrameAnalysis(frame_analysis_log))
	{
		FrameAnalysisLog("ClearView(pView:0x%p, Color:0x%p, pRect:0x%p)\n", pView, Color, pRect);
		FrameAnalysisLogView(-1, "", pView);
	}

	HackerContext::ClearView(pView, Color, pRect, NumRects);
}

void STDMETHODCALLTYPE FrameAnalysisContext::DiscardView1(ID3D11View *pResourceView, const D3D11_RECT *pRects,
                                                          UINT NumRects)
{
	if (ShouldLogFrameAnalysis(frame_analysis_log))
	{
		FrameAnalysisLog("DiscardView1(pResourceView:0x%p, pRects:0x%p)\n", pResourceView, pRects);
		FrameAnalysisLogView(-1, "", pResourceView);
	}

	HackerContext::DiscardView1(pResourceView, pRects, NumRects);
}

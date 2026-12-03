#pragma once

#include <d3dcommon.h>
#include <utility>
#include <vector>

// Pure policy for [Device] allow_create_device feature-level filtering and
// mode-2 E_INVALIDARG step-down. Keeps Direct3D 11 and newer feature levels
// (11.0, 11.1, 12.0, 12.1, ...) intact while protecting against down-level
// (< 11.0) device creation requests:
//   allow_create_device == 0 (default): strip < 11.0 fallback levels; reject all-<11.0 with E_INVALIDARG
//   allow_create_device == 1: allow all feature levels through unchanged
//   allow_create_device == 2: strip < 11.0 fallback levels (adding 11.0 fallback if needed);
//                             upgrade all-<11.0 to 11.0; step down E_INVALIDARG on higher enums

enum class FeatureLevelDecision
{
	PassThroughNullOrEmpty,
	PassThroughAllowedAll,
	PassThroughAllSupported,
	FilteredDownlevel,
	ForcedTo11_0,
	RejectAllDownlevel,
};

struct FeatureLevelSelection
{
	FeatureLevelDecision decision = FeatureLevelDecision::PassThroughNullOrEmpty;
	const D3D_FEATURE_LEVEL *originalLevels = nullptr;
	UINT originalCount = 0;
	std::vector<D3D_FEATURE_LEVEL> ownedLevels;

	bool Rejected() const noexcept
	{
		return decision == FeatureLevelDecision::RejectAllDownlevel;
	}

	const D3D_FEATURE_LEVEL *Levels() const noexcept
	{
		return ownedLevels.empty() ? originalLevels : ownedLevels.data();
	}

	UINT Count() const noexcept
	{
		return ownedLevels.empty() ? originalCount : static_cast<UINT>(ownedLevels.size());
	}
};

inline FeatureLevelSelection EvaluateFeatureLevelPolicy(int allowCreateDevice, const D3D_FEATURE_LEVEL *requestedLevels,
                                                        UINT requestedCount)
{
	FeatureLevelSelection result;
	result.originalLevels = requestedLevels;
	result.originalCount = requestedCount;

	if (!requestedLevels || !requestedCount)
	{
		result.decision = FeatureLevelDecision::PassThroughNullOrEmpty;
		return result;
	}

	if (allowCreateDevice == 1)
	{
		result.decision = FeatureLevelDecision::PassThroughAllowedAll;
		return result;
	}

	std::vector<D3D_FEATURE_LEVEL> filtered;
	filtered.reserve(requestedCount);
	bool has11_0 = false;
	for (UINT i = 0; i < requestedCount; ++i)
	{
		const D3D_FEATURE_LEVEL level = requestedLevels[i];
		if (level >= D3D_FEATURE_LEVEL_11_0)
		{
			filtered.push_back(level);
			if (level == D3D_FEATURE_LEVEL_11_0)
				has11_0 = true;
		}
	}

	if (filtered.size() == static_cast<size_t>(requestedCount))
	{
		result.decision = FeatureLevelDecision::PassThroughAllSupported;
		return result;
	}

	if (!filtered.empty())
	{
		if (allowCreateDevice == 2 && !has11_0)
			filtered.push_back(D3D_FEATURE_LEVEL_11_0);
		result.decision = FeatureLevelDecision::FilteredDownlevel;
		result.ownedLevels = std::move(filtered);
		return result;
	}

	if (allowCreateDevice == 2)
	{
		filtered.push_back(D3D_FEATURE_LEVEL_11_0);
		result.decision = FeatureLevelDecision::ForcedTo11_0;
		result.ownedLevels = std::move(filtered);
		return result;
	}

	result.decision = FeatureLevelDecision::RejectAllDownlevel;
	return result;
}

inline bool BuildNextMode2RetryLevels(const D3D_FEATURE_LEVEL *currentLevels, UINT currentCount,
                                      std::vector<D3D_FEATURE_LEVEL> &nextLevels)
{
	if (!currentLevels || !currentCount)
		return false;

	D3D_FEATURE_LEVEL maxLevel = currentLevels[0];
	for (UINT i = 1; i < currentCount; ++i)
	{
		if (currentLevels[i] > maxLevel)
			maxLevel = currentLevels[i];
	}
	if (maxLevel <= D3D_FEATURE_LEVEL_11_0)
		return false;

	std::vector<D3D_FEATURE_LEVEL> reduced;
	reduced.reserve(currentCount);
	for (UINT i = 0; i < currentCount; ++i)
	{
		if (currentLevels[i] < maxLevel)
			reduced.push_back(currentLevels[i]);
	}
	if (reduced.empty())
		reduced.push_back(D3D_FEATURE_LEVEL_11_0);

	nextLevels = std::move(reduced);
	return true;
}

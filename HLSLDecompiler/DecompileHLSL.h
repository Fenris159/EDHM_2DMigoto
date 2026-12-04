#pragma once

#include <string>
#include <vector>

// The goal with this file is too keep it as much C++ as possible.
// So we avoid adding Windows specific stuff if at all possible.

// Let's use these constants instead of hard coded numbers, so that we can use safe versions
// of sprintf_s, sscanf_s, strcpy_s

const int opcodeSize = 128;
const int stringSize = 256;

struct DecompilerSettings
{
	int StereoParamsReg{-1};
	int IniParamsReg{-1};

	DecompilerSettings() = default;
};

struct ParseParameters
{
	const void *bytecode;
	const char *decompiled;
	size_t decompiledSize;
	bool ZeroOutput;

	DecompilerSettings *G;
};

const std::string DecompileBinaryHLSL(ParseParameters &params, bool &patched, std::string &shaderModel,
                                      bool &errorOccurred);

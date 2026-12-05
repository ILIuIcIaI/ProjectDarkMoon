// The PICA200 vertex shader as HLSL (see shader_hlsl.cpp).
#pragma once

#include <string>

#include "common.h"

namespace pica {

// The current program (g_vs, entry point from the registers) as the body of an HLSL function. False when the
// program cannot be translated.
bool translateVertexShader(std::string& body);
// Identifies the current program for caching its translation.
u64 vertexShaderKey();

}  // namespace pica

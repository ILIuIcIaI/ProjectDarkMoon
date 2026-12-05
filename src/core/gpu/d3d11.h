// Starts the Direct3D 11 renderer on the calling thread (the game's thread). Without a usable device, or with the
// environment variable GM_RENDERER=software, the software rasterizer stays in charge.
#pragma once

#include <cstddef>

#include "common.h"

struct ID3D11Device;

namespace pica {

struct Texture;

bool startHardwareRenderer();
void stopHardwareRenderer();
// The multiple of the 3DS resolution the card draws at (1 to 8); any thread may set it, it applies at the next frame.
// fit: the scale only fits the window, so a weak PC draws less finely (see gpuTier); a scale the player chose stays.
void setRenderScale(int scale, bool fit = false);

// What this PC can take, for what costs the most: software (Direct3D on the processor, that is WARP or the Basic
// Render Driver, or the software rasterizer), low (feature level below 11_0, at most 2 logical processors or at most
// 4.5 GB of memory), integrated (less than 1 GB of video memory of its own) or normal. Fitting the window draws at
// most at 1x, 2x, 4x or 6x. GM_TIER=software|low|integrated|normal overrides it. Decided (and logged) on the game's
// thread when its renderer first draws or its first frame ends; any thread may ask, before that only GM_TIER, the
// processors and the memory count.
enum class Tier { Software, Low, Integrated, Normal };
Tier gpuTier();

// For the texture cache, on the game's thread: how many bytes of decoded textures it keeps at most (256 MB on PCs with
// at most 4.5 GB of memory, else 1 GB; GM_TEXTURE_BUDGET_MB=n for tests); a texture it dropped between frames, whose
// copy on the card goes too; and the end of each frame, with what the cache holds, for the memory line in the log
// (once a minute); the renderer hands the frame to the card there too.
u64 textureBudget();
void textureDropped(const Texture* t);
void frameEnded(u64 cacheBytes, size_t cached, u64 dropped);

// Test options for both Direct3D 11 devices, the renderer's and the shell's: GM_D3D_LEVEL=11_0|10_1|10_0 accepts no
// higher feature level than that one (how many of 11_0, 10_1, 10_0 to leave out from the top), and GM_RENDERER=warp
// asks for Direct3D's software driver (WARP) instead of the graphics card.
int d3dLevelsSkipped();
bool d3dOnWarp();
// Logs the adapter a device got: name, vendor and device id, dedicated and shared memory, feature level.
void logD3dDevice(const char* who, ID3D11Device* dev);

}  // namespace pica

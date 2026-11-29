#pragma once

#include <dxgi.h>
#include <dxgi1_2.h>

void HookSwapChain(IDXGISwapChain* swapChain);

// Temporarily restore DXGI's original swap-chain vtable slots while creating a
// new swap chain so overlays (e.g. Steam's gameoverlayrenderer64.dll) inspect
// real DXGI entry points instead of detouring our HookPresent into a cycle.
void SwapChainSuspendHooks();
void SwapChainResumeHooks(IDXGISwapChain* newSwapChain = nullptr);

// Variable refresh (G-Sync/FreeSync): the game asks for an old-style
// (bit-block transfer) swap chain, which in a window goes through the
// desktop compositor and cannot drive a variable refresh rate. These turn the
// request into a flip-model swap chain, with tearing allowed when supported
// (needed for VRR in a borderless window). Returns true when desc changed.
bool SwapChainPrepareDesc(IUnknown* factory, DXGI_SWAP_CHAIN_DESC& desc);
bool SwapChainPrepareDesc1(IUnknown* factory, DXGI_SWAP_CHAIN_DESC1& desc);
// After creation: whether the changed request was used.
void SwapChainCreated(bool upgraded, UINT flags);
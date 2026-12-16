#pragma once

// LOADING-GAP-3 contract. Committed before any package starts; edited by none.
//
// The swap chain is made in two steps so that only the platform part holds the main thread:
//   1. CreateSwapChainSurface - MAIN THREAD: the window's presentation surface (on macOS glfwCreateWindowSurface
//      gives the content view its CAMetalLayer, which AppKit allows on the main thread only).
//   2. SwapChain::CreateSwapChain - ANY THREAD, after step 1: formats, present mode, images, views. The
//      Application runs it as a JobSystem job while the main thread keeps the boot cover painting
//      (Application.cpp RunWhileMainThreadAnswers).
// CreateSwapChain called without step 1 refuses with an error; it never creates the surface itself.

#include <Common/Core/ResultStr.hpp>

namespace Desert::Engine
{
    class Device;
} // namespace Desert::Engine

namespace Desert::Graphic
{
    class SwapChain;

    /// Main thread: creates @p swapChain's presentation surface on @p device's instance. Idempotent.
    [[nodiscard]] Common::BoolResultStr CreateSwapChainSurface( SwapChain& swapChain, const Engine::Device& device );
} // namespace Desert::Graphic

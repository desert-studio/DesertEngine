#pragma once

// LOADING-SCREEN contract. Committed before any package starts; edited by none.
//
// ONE PICTURE, MANY PAINTERS (Strategy over a pure composer). The static part of a loading screen - background,
// logo, the current tip, the stage line - is composed ON THE CPU into one RGBA8 picture by ComposeLoadingScreen.
// Every painter shows THAT picture, then draws the moving part (bar or spinner) from the SAME layout rects:
//   - the platform cover (Windows GDI SetDIBitsToDevice, macOS CGImage in the cover view), before Vulkan exists;
//   - the Runtime Vulkan loading screen (the picture uploaded once per recompose, drawn full screen by Render2D);
//   - the editor preview (the picture uploaded as an ImGui texture).
// So the hand-off from the platform cover to the Vulkan screen shows the same pixels, not a re-layout.
//
// A RETAINED LAYER AND A TEXT OVERLAY (UE Slate's invalidation: the cached layer is blitted, only the changed
// widget repaints). The backdrop - base fill, art, logo, shade, bar track, spinner dots - depends on the
// settings and the size only, so it is built once per screen and size (ComposeLoadingBackdrop), in parallel row
// bands at JobPriority::High. A tip or stage change only copies it and draws the text (ComposeLoadingOverlay).
//
// Worker-safe: no GPU, no registry, no main-thread state. Art comes in already decoded (DecodeLoadingArt).

#include <Projects/LoadingScreenSettings.hpp>

#include <Common/Core/ResultStr.hpp>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace Desert::UI
{
    struct LoadingRect
    {
        int32_t X = 0, Y = 0, Width = 0, Height = 0; ///< window pixels, origin top-left
    };

    /// The pure layout (no pixels): every painter draws from these rects and nothing else.
    struct LoadingScreenLayout
    {
        LoadingRect Background;     ///< cover fit of the background art (may exceed the window; clipped)
        LoadingRect Logo;           ///< top-left safe area, 22 % of the window height tall, aspect kept
        LoadingRect Tip;            ///< bottom band, left, 60 % wide; two lines at most
        LoadingRect Stage;          ///< bottom band, right; empty when the stage is not shown
        LoadingRect Bar;            ///< full-width 4 px band at 92 % height (Progress Bar); empty otherwise
        LoadingRect Spinner;        ///< 48 px square bottom-right (Progress Spinner); empty otherwise
        uint32_t    TextPixels = 0; ///< the tip font size, 2.4 % of the window height
    };

    /// Decoded RGBA8 art (mip 0 of the cooked texture, BC decoded on the CPU), shared by every recompose.
    struct LoadingArt
    {
        uint32_t             Width = 0, Height = 0;
        std::vector<uint8_t> Rgba;
    };

    struct LoadingScreenArt
    {
        std::shared_ptr<const LoadingArt> Background; ///< null = none set
        std::shared_ptr<const LoadingArt> Logo;       ///< null = none set
        std::vector<uint8_t>              FontTtf;    ///< Resources/Fonts/Roboto-Regular.ttf bytes
    };

    /// What changes while the screen is up; the composer reads Stage and TipIndex, the painters animate from
    /// Fraction.
    struct LoadingScreenState
    {
        std::string Stage;               ///< "Building the renderer 14/25"; ignored unless the stage is shown
        float       Fraction    = 0.0f;  ///< 0..1 for the bar
        uint32_t    TipIndex    = 0;     ///< index into Tips, modulo its size
        bool        Development = false; ///< the build flavour, for LoadingStageVisibility::DevOnly
    };

    /// The composed static picture. Recomposed when the window size, the tip or the stage line changes.
    struct LoadingScreenPicture
    {
        uint32_t             Width = 0, Height = 0;
        std::vector<uint8_t> Rgba;     ///< straight-alpha RGBA8, sRGB-encoded, top-down rows, alpha 255
        LoadingScreenLayout  Layout;
        uint64_t             Revision = 0; ///< increases with every recompose; painters upload on change
    };

    /// The state-free layer of one screen at one size: everything but the tip and the stage text.
    struct LoadingScreenBackdrop
    {
        uint32_t             Width = 0, Height = 0;
        std::vector<uint8_t> Rgba;   ///< as LoadingScreenPicture::Rgba
        LoadingScreenLayout  Layout; ///< of the default state: Stage is the overlay's to place
    };

    [[nodiscard]] LoadingScreenLayout ComputeLoadingScreenLayout( const Project::LoadingScreenSettings& settings,
                                                                  uint32_t width, uint32_t height,
                                                                  const LoadingScreenState& state );

    /// Resolves `assets:<key>.detex` against @p assetsRoot (the project Content in a tree, "Assets" packaged) and
    /// reads mip 0 through Assets::ReadCookedTexture + Core::Formats::BlockDecompressImage, in bands of block rows
    /// at JobPriority::High. Worker-safe. The error names the path and the reason.
    [[nodiscard]] Common::ResultStr<std::shared_ptr<const LoadingArt>>
    DecodeLoadingArt( const Project::LoadingArtRef& ref, const std::filesystem::path& assetsRoot );

    /// The base fill, background, logo, bottom shade, bar track and spinner dots, in row bands at
    /// JobPriority::High (each band owns its rows). Pure, worker-safe.
    [[nodiscard]] LoadingScreenBackdrop ComposeLoadingBackdrop( const Project::LoadingScreenSettings& settings,
                                                                const LoadingScreenArt& art, uint32_t width,
                                                                uint32_t height );

    /// A copy of @p backdrop plus the tip and the stage text (stb_truetype) of @p state. Pure, worker-safe.
    [[nodiscard]] LoadingScreenPicture ComposeLoadingOverlay( const Project::LoadingScreenSettings& settings,
                                                              const LoadingScreenArt&               art,
                                                              const LoadingScreenBackdrop&          backdrop,
                                                              const LoadingScreenState& state, uint64_t revision );

    /// The whole picture in one call: the overlay of a fresh backdrop (a caller with no backdrop to keep).
    [[nodiscard]] LoadingScreenPicture ComposeLoadingScreen( const Project::LoadingScreenSettings& settings,
                                                             const LoadingScreenArt& art, uint32_t width,
                                                             uint32_t height, const LoadingScreenState& state,
                                                             uint64_t revision );

    /// The moving part, identical for every painter: the filled bar rect, or the lit spinner dot rects at @p ms.
    [[nodiscard]] std::vector<LoadingRect> LoadingScreenMotion( const LoadingScreenLayout& layout,
                                                                const Project::LoadingScreenSettings& settings,
                                                                float fraction, double ms );
} // namespace Desert::UI

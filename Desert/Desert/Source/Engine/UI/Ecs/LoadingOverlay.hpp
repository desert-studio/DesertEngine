#pragma once

// THE TWO LOADING PICTURES, ON THE ENGINE'S OWN 2D BATCHER (Render2D) — no pass of their own: each host draws
// them into the draw list it already fills for the game's UI (the editor's EditorUIPass, the runtime's present
// block), so the overlay is composited exactly where a UI canvas is.
//
//   DrawLoadingStrip        — a track and a block sliding along it, driven by a FRAME count rather than a clock
//                             so an unattended capture of frame N is reproducible. The runtime's level loading
//                             screen draws it under its opaque cover.
//   DrawLoadingProgress     — a host's start (Core::StartupView): the phase label, "n/N" of the phases with the
//                             time left, and a bar filled to the view's Fraction. Returns whether the label drew
//                             (the font is an asset: until the registry and the font service are up it cannot).
//   DrawStreamingWaitOverlay — what the player sees while world streaming blocks play (WP12, decision O2: the
//                             cell under their feet is not resident yet): the frame dimmed, "Loading…" in the
//                             project's default UI font, and the strip.

#include <Render2DCore/DrawList2D.hpp>

#include <cstdint>

namespace Desert::Core
{
    struct StartupView;
} // namespace Desert::Core

namespace Desert::UI
{
    void DrawLoadingStrip( Graphic::Render2D::DrawList2D& dl, float width, float height, std::uint32_t frame );

    [[nodiscard]] bool DrawLoadingProgress( Graphic::Render2D::DrawList2D& dl, float width, float height,
                                            const Core::StartupView& view );

    // True when the label was drawn (the project's font is up); the strip is drawn either way.
    bool DrawStreamingWaitOverlay( Graphic::Render2D::DrawList2D& dl, float width, float height,
                                   std::uint32_t frame );
} // namespace Desert::UI

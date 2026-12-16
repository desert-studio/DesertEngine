#pragma once

// THE STREAMING WAIT, ON THE ENGINE'S OWN 2D BATCHER (Render2D) — no pass of their own: each host draws
// them into the draw list it already fills for the game's UI (the editor's EditorUIPass, the runtime's present
// block), so the overlay is composited exactly where a UI canvas is.
//
// The loading SCREEN is not here: it is the project's authored picture (Engine/UI/LoadingScreen/).
//   DrawStreamingWaitOverlay — what the player sees while world streaming blocks play (WP12, decision O2: the
//                             cell under their feet is not resident yet): the frame dimmed, "Loading…" in the
//                             project's default UI font, and a strip sliding along a track, driven by a FRAME
//                             count rather than a clock so an unattended capture of frame N is reproducible.

#include <Render2DCore/DrawList2D.hpp>

#include <cstdint>

namespace Desert::UI
{
    // True when the label was drawn (the project's font is up); the strip is drawn either way.
    bool DrawStreamingWaitOverlay( Graphic::Render2D::DrawList2D& dl, float width, float height,
                                   std::uint32_t frame );
} // namespace Desert::UI

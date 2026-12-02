#pragma once

#include <cstdint>

namespace Desert::Graphic
{
    // THE MEASURE'S ONE SWITCH (NG-MEASURE; UE r.Test.FreezeTemporalSequences, SceneVisibility.cpp:439-450).
    // Owned by the view's SceneRenderer (SetFrameDeterminism), copied into ViewInputs every frame and decided
    // ONCE by SceneViewState::BeginFrame into ViewFrame::NoiseIndex and ViewFrame::JitterIndex. No system keeps
    // a private noise counter: every stochastic term reads ViewFrame::NoiseIndex (ViewNoiseFrame).
    // FrameIndex (history stamps, ring slots, LRU ages) keeps counting; histories stay valid.
    struct FrameDeterminism
    {
        // On: NoiseIndex == FrozenNoiseIndex and the jitter sequence stands at FrozenNoiseIndex every frame.
        bool     FreezeSequences  = false;
        uint32_t FrozenNoiseIndex = 0;

        [[nodiscard]] bool operator==( const FrameDeterminism& ) const = default;
    };
}

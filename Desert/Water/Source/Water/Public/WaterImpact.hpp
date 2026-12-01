#pragma once
// CONTRACT (WATER-SPLASH-RETHINK): one disturbance of a water surface by a body, and the per-world queue that
// carries it from the physics step (package A writes) to the interaction field (package B reads the GPU row).
// A value queue, no callbacks. FLUID-NEXTGEN pushes its own impacts through the same queue.
//
// THE GPU ROW (Water/Public/WaterLayout.hpp WaterFoamImpact, std430; package A writes it, package B reads it):
//   vec4 PositionRadius : xy = PositionXZ (world cm), z = RadiusCm, w = frame body index
//   vec4 SpeedSlide     : x = SpeedCmS, y = SubmergedNow - SubmergedWas, zw = SlideXZ (cm/s, world X and Z)
//   vec4 FlowPad        : xy = FlowXZ (cm/s, the liquid's own velocity at the body), zw = 0
#include <Common/Core/AssetHandle.hpp>

#include <glm/glm.hpp>

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace Desert::Water
{
    struct WaterImpact
    {
        glm::vec2     PositionXZ{ 0.0f };  // world, cm
        float         RadiusCm     = 0.0f; // of the body's waterline section
        float         SpeedCmS     = 0.0f; // vertical speed of the body relative to the surface, + = going in
        glm::vec2     SlideXZ{ 0.0f };     // the body's horizontal velocity relative to the liquid, cm/s (a wake)
        glm::vec2     FlowXZ{ 0.0f };      // the liquid's horizontal velocity at the body, cm/s (carries the field)
        std::uint32_t Body         = 0;    // WaterBodyState::Id of the water hit
        float         SubmergedNow = 0.0f; // 0..1 share of the body under water this step
        float         SubmergedWas = 0.0f; // the same one step earlier: Now - Was > 0 is an entry
        float         SurfaceY     = 0.0f; // the water's surface height at the body, world cm (waves included);
                                           // CPU only: the GPU row above does not carry it
        Common::AssetHandle EntrySplash;   // the water's liquid's entry VFX system (WaterLiquid::EntrySplash), null =
                                           // none; CPU only, read by WaterImpactEffects
    };

    // Lives in the world's registry context (one per world; a PIE server and client never share it).
    // Written after a frame's physics steps, drained once per rendered frame by the zone system.
    class WaterImpactQueue final
    {
    public:
        static constexpr std::size_t kMaxPerFrame = 64; // the GPU row buffer's length

        void Push( const WaterImpact& impact ); // keeps the kMaxPerFrame strongest by |SpeedCmS| + |SlideXZ|
        [[nodiscard]] std::span<const WaterImpact> Pending() const noexcept { return m_Pending; }
        void Clear() noexcept // the drain's last call; storage is kept
        {
            m_Pending.clear();
            ++m_Drains;
        }
        // How many times the queue was drained. A reader that is not the drain (WaterImpactEffects) acts on
        // Pending() only when this number moved since its last look: a world whose queue is never drained
        // (no zone system, a dedicated server) does not replay the same impacts every frame.
        [[nodiscard]] std::uint64_t Drains() const noexcept { return m_Drains; }

    private:
        std::vector<WaterImpact> m_Pending;
        std::uint64_t            m_Drains = 0;
    };
} // namespace Desert::Water

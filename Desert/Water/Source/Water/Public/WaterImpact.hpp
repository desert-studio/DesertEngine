#pragma once
// CONTRACT (WATER-NEXTGEN): one disturbance of a water surface by a body, and the per-world queue that carries it
// from the physics step (package A writes) to the frame packet (package B reads). A value queue, no callbacks.
// FLUID-NEXTGEN pushes its own impacts (a poured stream landing) through the same queue.
#include <glm/glm.hpp>

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace Desert::Water
{
    struct WaterImpact
    {
        glm::vec2     PositionXZ{ 0.0f }; // world, cm
        float         RadiusCm     = 0.0f; // of the body's waterline section
        float         SpeedCmS     = 0.0f; // vertical speed of the body relative to the surface, + = going in
        float         SlideCmS     = 0.0f; // horizontal speed relative to the liquid (a wake, not a splash)
        std::uint32_t Body         = 0;    // WaterBodyState::Id of the water hit
        float         SubmergedNow = 0.0f; // 0..1 share of the body under water this step
        float         SubmergedWas = 0.0f; // the same one step earlier: Now - Was > 0 is an entry
    };

    // Lives in the world's registry context (one per world; a PIE server and client never share it).
    // Written on the physics pre-step, drained once per rendered frame by the zone system.
    class WaterImpactQueue final
    {
    public:
        static constexpr std::size_t kMaxPerFrame = 64; // the GPU row buffer's length

        void Push( const WaterImpact& impact ); // keeps the kMaxPerFrame strongest by |SpeedCmS| + SlideCmS
        [[nodiscard]] std::span<const WaterImpact> Pending() const noexcept { return m_Pending; }
        void Clear() noexcept { m_Pending.clear(); } // the drain's last call; storage is kept

    private:
        std::vector<WaterImpact> m_Pending;
    };
} // namespace Desert::Water

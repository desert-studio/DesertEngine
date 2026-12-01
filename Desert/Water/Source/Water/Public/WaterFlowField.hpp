#pragma once
// CONTRACT (WATER-SUPREME): the simulated flow of the water near one view - a particle solve of the shallow water
// equations over the bed. Plain values only: package A (solver, queries) fills them, packages B (solver shaders)
// and C (surface) read the shader twin (Editor/Resources/Shaders/Water/WaterFlowContract.glslh), package D (ice
// floes) reads WaterFlowSample. No renderer type, no registry, no shared mutable object.
#include <glm/glm.hpp>

#include <array>
#include <cstdint>

namespace Desert::Water
{
    inline constexpr std::uint32_t kFlowLevels = 2; // nested windows around the view, level 0 the finest

    /// The windows and the particle budget of one view's flow; a change of any field rebuilds the solver's buffers.
    struct WaterFlowDesc
    {
        std::uint32_t                  Size = 1024; // texels per side of one level's grid, a power of two
        std::array<float, kFlowLevels> ExtentCm{ 12800.0f, 51200.0f };
        std::uint32_t                  MaxParticles = 262144; // alive at once, all levels

        [[nodiscard]] float TexelCm( const std::uint32_t level ) const noexcept
        {
            return ExtentCm[level] / static_cast<float>( Size );
        }
        [[nodiscard]] bool operator==( const WaterFlowDesc& ) const = default;
    };

    /// What a point of the world meets in the flow.
    struct WaterFlowSample
    {
        float     SurfaceY = 0.0f; // bed + DepthCm, world cm
        float     DepthCm  = 0.0f; // water column over the bed; 0 = dry
        glm::vec2 VelocityCmS{ 0.0f }; // depth-averaged, world XZ
        float     Turbulence = 0.0f;   // 0..1: the whitewater source
        bool      Simulated  = false;  // false: outside every window - the caller keeps the body's baked answer
    };

    /// A rigid body the flow goes around and pushes (hulls, floes, swimmers): an oriented box at the waterline.
    struct WaterFlowObstacle
    {
        glm::vec3 CentreCm{ 0.0f };
        glm::vec3 HalfExtentCm{ 0.0f };
        glm::vec4 Rotation{ 0.0f, 0.0f, 0.0f, 1.0f }; // quaternion x y z w
        glm::vec3 VelocityCmS{ 0.0f };
    };

    /// The pressure term of a column of @p depthCm in the shallow water solve: g * h^2 / 2.
    [[nodiscard]] constexpr float FlowPressure( const float depthCm, const float gravityCmS2 ) noexcept
    {
        return 0.5f * gravityCmS2 * depthCm * depthCm;
    }

    /// Froude number of a column: above 1 the flow shoots (rapids); where it drops back below 1 whitewater is born.
    [[nodiscard]] inline float FlowFroude( const glm::vec2 velocityCmS, const float depthCm,
                                           const float gravityCmS2 ) noexcept
    {
        const float celerity = glm::sqrt( gravityCmS2 * glm::max( depthCm, 1.0e-3f ) );
        return glm::length( velocityCmS ) / celerity;
    }
} // namespace Desert::Water

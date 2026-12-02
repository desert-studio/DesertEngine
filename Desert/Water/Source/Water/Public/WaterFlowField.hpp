#pragma once
// CONTRACT (WATER-SUPREME): the simulated flow of the water near one view - a particle solve of the shallow water
// equations over the bed. Plain values only: package A (solver, queries) fills them, packages B (solver shaders)
// and C (surface) read the shader twin (Editor/Resources/Shaders/Water/WaterFlowContract.glslh), package D (ice
// floes) reads WaterFlowSample. No renderer type, no registry, no shared mutable object.
#include <Engine/Graphic/ShaderProtocols/ShaderLayout.hpp>
#include <Engine/Graphic/ShaderProtocols/ShaderProtocol.hpp>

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
    // --- The solver's GPU interface (amended after WATER-SUPREME-B's CONTRACT-BREAK). One source for C++ and GLSL:
    // Generated/Water/WaterFlowField.glslh. Package A registers kWaterFlowFieldShaderInclude in
    // Tools/ShaderProtocolGen/Source/IncludesWater.cpp, fills the rows and dispatches; package B writes the passes.

#define DESERT_WATER_FLOW_WINDOW_FIELDS( X )                                                                      \
    /* per level: x, y = the window's lower corner (world XZ cm, snapped to the level's texel), z = 1 / texel cm, */ \
    /* w = texel cm. The atlas is a texture2DArray, layer = level; the grid is rebuilt from the particles every */  \
    /* step, so the window moves freely (no toroidal scroll). */                                                  \
    X( glm::vec4, Level0, "FlowLevel0", glm::vec4( 0.0f ) )                                                       \
    X( glm::vec4, Level1, "FlowLevel1", glm::vec4( 0.0f ) )                                                       \
    /* x = time s, y = dt s (CFL of the finest level), z = gravity cm/s^2, w = Size */                            \
    X( glm::vec4, Step, "FlowStep", glm::vec4( 0.0f ) )                                                           \
    /* x = alive particles (HUD only), y = MaxParticles, z = obstacle rows, w = source rows */                    \
    X( glm::uvec4, Counts, "FlowCounts", glm::uvec4( 0u ) )
    /// Std140 (all 16-byte rows, so std430 alike): set 1 WATER_FLOW_WINDOW_BINDING of every water surface draw and
    /// the foam, the read-only storage block WaterFlowWindowBuffer the pass alone binds; binding 0 of every solver
    /// pass, the uniform block WaterFlowWindowUB. WaterFlowWindow is the generated struct's name.
    DESERT_SHADER_STRUCT( WaterFlowWindowData, "WaterFlowWindow", Std140, DESERT_WATER_FLOW_WINDOW_FIELDS );
#undef DESERT_WATER_FLOW_WINDOW_FIELDS
    static_assert( kFlowLevels == 2, "WaterFlowWindowData carries one Level row per level" );

#define DESERT_WATER_FLOW_PARTICLE_FIELDS( X )                                                                    \
    /* x, z = world cm; y = the column top where it was last resolved; w = volume cm^3 (0 = free slot) */         \
    X( glm::vec4, PositionVolume, "PositionVolume", glm::vec4( 0.0f ) )                                           \
    /* x, y = velocity cm/s (world XZ); z = turbulence 0..1 carried; w = age s */                                 \
    X( glm::vec4, VelocityAge, "VelocityAge", glm::vec4( 0.0f ) )
    /// Std430, 32 B, WaterFlowDesc::MaxParticles rows.
    DESERT_SHADER_STRUCT( WaterFlowParticle, "WaterFlowParticle", Std430, DESERT_WATER_FLOW_PARTICLE_FIELDS );
#undef DESERT_WATER_FLOW_PARTICLE_FIELDS

#define DESERT_WATER_FLOW_OBSTACLE_ROW_FIELDS( X )                                                                \
    X( glm::vec4, Centre, "Centre", glm::vec4( 0.0f ) )         /* xyz cm */                                     \
    X( glm::vec4, HalfExtent, "HalfExtent", glm::vec4( 0.0f ) ) /* xyz cm */                                     \
    X( glm::vec4, Rotation, "Rotation", glm::vec4( 0.0f, 0.0f, 0.0f, 1.0f ) )                                    \
    X( glm::vec4, Velocity, "Velocity", glm::vec4( 0.0f ) ) /* xyz cm/s */
    DESERT_SHADER_STRUCT( WaterFlowObstacleRow, "WaterFlowObstacleRow", Std430,
                          DESERT_WATER_FLOW_OBSTACLE_ROW_FIELDS );
#undef DESERT_WATER_FLOW_OBSTACLE_ROW_FIELDS

    [[nodiscard]] inline WaterFlowObstacleRow ToRow( const WaterFlowObstacle& o ) noexcept
    {
        WaterFlowObstacleRow row;
        row.Centre     = glm::vec4( o.CentreCm, 0.0f );
        row.HalfExtent = glm::vec4( o.HalfExtentCm, 0.0f );
        row.Rotation   = o.Rotation;
        row.Velocity   = glm::vec4( o.VelocityCmS, 0.0f );
        return row;
    }

#define DESERT_WATER_FLOW_SOURCE_FIELDS( X )                                                                      \
    /* x, z = inflow centre (world cm), y = its surface Y, w = radius cm */                                       \
    X( glm::vec4, Place, "Place", glm::vec4( 0.0f ) )                                                             \
    /* x, z = velocity cm/s, w = kind (0 inflow, 1 sea edge, 2 seed, 3 outflow: kFlowSource*). y = depth cm: */  \
    /* kinds 0, 1 the column held at the inflow; kind 2 the channel depth on the centre line (the Courant */     \
    /* bound) - the seed fills each column of its block to Place.y - bed, never above. Kind 2: Place.xz = */    \
    /* the block centre, Place.w = half its side (a world-axis square of kFlowSeedBlockTexels^2 columns). */    \
    X( glm::vec4, Flow, "Flow", glm::vec4( 0.0f ) )
    DESERT_SHADER_STRUCT( WaterFlowSource, "WaterFlowSource", Std430, DESERT_WATER_FLOW_SOURCE_FIELDS );
#undef DESERT_WATER_FLOW_SOURCE_FIELDS

    /// WaterFlowSource::Flow.w, compared exactly by WaterFlowInject.shader (never "> 0.5").
    inline constexpr float kFlowSourceRiverInflow = 0.0f; // a discharge: Q * dt of particles every step
    inline constexpr float kFlowSourceSeaEdge     = 1.0f; // a discharge in surf pulses
    /// WATER-RIVER-CHANNEL: an initial condition, not a discharge. One row is one square block of
    /// kFlowSeedBlockTexels x kFlowSeedBlockTexels columns (spacing = 2 * Place.w / kFlowSeedBlockTexels); each column
    /// whose target depth Place.y - bed exceeds the depth the previous step's atlas holds there by kFlowDryCm or more
    /// gets one particle of exactly that deficit (volume = deficit * spacing^2), moving at Flow.xz. A block that is
    /// already full receives nothing, so a row may be dispatched in any number of steps.
    inline constexpr float kFlowSourceRiverSeed = 2.0f;
    /// A river's outflow, the sink twin of its inflow (UE's shallow-water river: a sink at the spline's end): Place.xz
    /// the last spline point inside the outer window, Place.w the half width, Flow.xz the flow along the river there.
    /// WaterFlowAdvect frees every particle past that line within the half width (and two of it downstream), so
    /// what the inflow brings in leaves and a river that ends in no sea keeps its level. Inject releases nothing.
    inline constexpr float kFlowSourceRiverOutflow = 3.0f;

    /// One Inject group is kFlowSourceLanes lanes, each releasing at most kFlowSpawnPerLane particles a step, each
    /// particle trying kFlowSpawnProbes slots (WaterFlowInject.shader, WATER_FLOW_GROUP).
    inline constexpr std::uint32_t kFlowSourceLanes  = 64;
    inline constexpr std::uint32_t kFlowSpawnPerLane = 4;
    inline constexpr std::uint32_t kFlowSpawnProbes  = 8;
    /// A seed block's side in columns: one row's whole release fills it in one step.
    inline constexpr std::uint32_t kFlowSeedBlockTexels = 16;
    static_assert( kFlowSeedBlockTexels * kFlowSeedBlockTexels == kFlowSourceLanes * kFlowSpawnPerLane );

    /// The source rows one step dispatches: every (row, lane, release, probe) owns a distinct particle slot.
    /// WaterFlowSim never publishes more seed rows than this leaves beside the inflows and the sea edge; the
    /// renderer warns (WaterWarning::FlowSourcesOverCap) about rows past it.
    [[nodiscard]] constexpr std::uint32_t FlowSourceCap( const WaterFlowDesc& d ) noexcept
    {
        return d.MaxParticles / ( kFlowSourceLanes * kFlowSpawnPerLane * kFlowSpawnProbes );
    }

    inline constexpr const Graphic::ShaderProtocols::ShaderStructDecl* kWaterFlowFieldStructs[] = {
         &kWaterFlowWindowDataStruct, &kWaterFlowParticleStruct, &kWaterFlowObstacleRowStruct,
         &kWaterFlowSourceStruct };
    inline constexpr Graphic::ShaderProtocols::ShaderIncludeDecl kWaterFlowFieldShaderInclude{
         .Path         = "Generated/Water/WaterFlowField.glslh",
         .SourceHeader = "Desert/Water/Source/Water/Public/WaterFlowField.hpp",
         .Structs      = kWaterFlowFieldStructs,
    };

    /// Fixed-point scale of the accumulation grid (WATER_FLOW_FIXED_SCALE): steps per cm of column depth (particle
    /// volume / texel area), per cm^2/s of depth * velocity (x, z) and per cm of depth * turbulence; two's
    /// complement in the uint. Never volume: cm^4/s leaves int32 on level 1 (50 cm texel, 1 m deep, 3 m/s = 1.9e10).
    inline constexpr float kFlowFixedScale = 256.0f;
    /// The largest |depth * velocity| one texel of the grid holds (cm^2/s): int32 over the scale, 8.39e6.
    inline constexpr float kFlowGridMaxMomentumCm2S = 2147483648.0f / kFlowFixedScale;
    /// Bytes of the accumulation grid (4 uints per texel per level) - part of the flow's memory budget.
    [[nodiscard]] constexpr std::uint64_t FlowGridBytes( const WaterFlowDesc& d ) noexcept
    {
        return std::uint64_t( d.Size ) * d.Size * kFlowLevels * 16u;
    }
} // namespace Desert::Water

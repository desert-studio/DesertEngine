#pragma once
// The flow of one world's water near its view (WATER-SUPREME D1): the CPU half of the particle shallow-water
// solve - the windows around the active camera, the bodies the flow goes around, the rivers' and the seas'
// inflows - frozen once a scene update into a WaterFlowFrame the renderer solves (WaterRenderer, package B), and
// the solve read back into a WaterFlowReadback the queries answer from (WaterBodyQuery).
#include <Engine/Core/ModuleHooks.hpp>
#include <Water/Public/WaterFlowField.hpp>

#include <Common/Core/Entt.hpp>
#include <glm/glm.hpp>

#include <array>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Desert::Water
{
    struct RiverFlowField;
    struct WaterShoreField;

    /// One scene update's flow input, immutable once published: what every solver pass of the frame binds.
    struct WaterFlowFrame
    {
        WaterFlowDesc                     Desc;
        WaterFlowWindowData               Window;    // Counts.x stays 0: the alive count is the GPU's
        std::vector<WaterFlowObstacleRow> Obstacles; // Window.Counts.z rows
        std::vector<WaterFlowSource>      Sources;   // Window.Counts.w rows
        /// WATER-Z0 D1: the life of the world's flow this frame belongs to - unique per WaterFlowSim, renewed by its
        /// Reset and Clear (WaterFlowSim::NextEpoch). The renderer's particles, alive counter and atlas belong to one
        /// epoch: a frame of another drops them (another world, or play began or ended) and its readbacks with them.
        std::uint64_t Epoch = 0u;
        /// The shore field the frame was gathered over (the bed of every column; MeasureFlowSurface reads it).
        std::shared_ptr<const WaterShoreField> Shore;
    };

    /// The solved atlas read back to the CPU, with the window it was solved in (a readback lags the frame).
    struct WaterFlowReadback
    {
        WaterFlowWindowData Window;
        std::uint32_t       Size = 0u; // texels per side of one level
        /// Size * Size * kFlowLevels texels, index (level * Size + row) * Size + column; a row runs along world
        /// X, the rows along world Z. x = depth cm, y, z = velocity cm/s (world X, Z), w = turbulence 0..1.
        std::vector<glm::vec4> Texels;
        /// The epoch of the frame the step solved (WaterFlowFrame::Epoch): a readback of another epoch is never
        /// published to the world's sink.
        std::uint64_t Epoch = 0u;
    };

    /// The flow time a step was recorded for, and the epoch of its frame.
    struct WaterFlowStepped
    {
        std::uint64_t Epoch = 0u;
        float         Time  = 0.0f;
    };

    /// The slot the renderer publishes each landed readback into and the queries read the newest from; and the
    /// flow time of the last step the renderer recorded (the sim retires its seed rows by it: a recorded step
    /// injected every row its frame carried, whatever the readback's GPU latency).
    class WaterFlowReadbackSink final
    {
    public:
        void Publish( std::shared_ptr<const WaterFlowReadback> readback );
        [[nodiscard]] std::shared_ptr<const WaterFlowReadback> Latest() const;
        void MarkStepped( WaterFlowStepped stepped );
        [[nodiscard]] std::optional<WaterFlowStepped> Stepped() const;

    private:
        mutable std::mutex                       m_Mutex;
        std::shared_ptr<const WaterFlowReadback> m_Latest;
        std::optional<WaterFlowStepped>          m_Stepped;
    };

    /// The flow at @p xz (world cm) over a bed at @p bedY: the finest level whose window holds the point, bilinear
    /// between the texel centres; Simulated = false outside every window or for a readback of the wrong size.
    [[nodiscard]] WaterFlowSample SampleFlow( const WaterFlowReadback& readback, glm::vec2 xz,
                                              float bedY ) noexcept;

    class WaterFlowSim;

    /// The world's flow, in its registry's context as std::shared_ptr<WaterFlowWorld> (made by WaterFlowSim): the
    /// newest frame for the water draw and the readback sink the renderer fills and the queries read.
    class WaterFlowWorld final
    {
    public:
        WaterFlowWorld();

        /// Null until the first scene update with a camera and a baked shore field.
        [[nodiscard]] std::shared_ptr<const WaterFlowFrame>         Frame() const;
        [[nodiscard]] const std::shared_ptr<WaterFlowReadbackSink>& Sink() const noexcept
        {
            return m_Sink;
        }

    private:
        friend class WaterFlowSim; // the one writer
        void Publish( std::shared_ptr<const WaterFlowFrame> frame );

        mutable std::mutex                     m_Mutex;
        std::shared_ptr<const WaterFlowFrame>  m_Frame;
        std::shared_ptr<WaterFlowReadbackSink> m_Sink;
    };

    /**
     * @brief The world's flow input (Core::ISceneModuleState, the WaterWaveSceneState shape): ticked once a scene
     * update, it snaps the windows to the active camera, gathers the obstacles and the inflows and publishes the
     * frame into the world's WaterFlowWorld.
     *
     * Obstacles: every ColliderComponent whose box crosses the water's still level - a Box its Center and
     * HalfExtents under the entity's world transform, a Sphere or a Capsule its enclosing box; a Mesh or a
     * ConvexHull is refused once per entity by name. Velocity = the world position's change per second, per
     * entity. Inflows: each baked river where its spline enters the outer window (kind 0); each ocean's shore
     * inside the outer window (kind 1): one row per coarse cell on the water side of its waterline, the still
     * level's column over the shore field's ground driven up the beach at the shallow-water celerity. The sea
     * edge is rebuilt only when the shore field, the outer window or an ocean changes. River seed (kind 2): every
     * flowing river's channel inside the window, filled once - all of it for a new shore field or after a reset,
     * only the blocks new to the window when the outer window moves (a drained channel is never flooded again).
     * A seed wider than the particle budget is refused once a world by LOG_ERROR with both numbers.
     */
    class WaterFlowSim final : public Core::ISceneModuleState
    {
    public:
        explicit WaterFlowSim( entt::registry& registry );

        void Tick( Core::Scene& scene, entt::registry& registry, double seconds ) override;
        void Reset() override;
        void Clear() override;

    private:
        struct Tracked
        {
            glm::vec3 Position{ 0.0f };
        };

        // A still level of the world's water: an ocean's footprint at its level, or a river's baked surface.
        struct StillWater
        {
            glm::vec2             Min{ 0.0f };
            glm::vec2             Max{ 0.0f };
            float                 Level = 0.0f;
            const RiverFlowField* River = nullptr; // a river reads its level per point

            bool operator==( const StillWater& ) const = default;
        };

        /// The highest still level over @p xz, none where no water lies.
        [[nodiscard]] static std::optional<float> StillLevelAt( const std::vector<StillWater>& waters, glm::vec2 xz );

        [[nodiscard]] std::shared_ptr<WaterFlowFrame> NextFrame();
        /// A fresh identity (Common::UUID::Generate), never 0: the epoch of a new flow life, never repeated.
        [[nodiscard]] static std::uint64_t NextEpoch() noexcept;
        void GatherObstacles( entt::registry& registry, WaterFlowFrame& frame, float seconds );
        void GatherSources( entt::registry& registry, WaterFlowFrame& frame );
        void BuildSeaEdge( const WaterFlowFrame& frame );

        std::shared_ptr<WaterFlowWorld>                m_World;
        std::uint64_t                                  m_Epoch = NextEpoch(); // renewed by Reset and Clear
        WaterFlowDesc                                  m_Desc;
        double                                         m_Time = 0.0;    // the flow time: the sum of the steps taken
        double                                         m_Pending = 0.0; // scene time not yet stepped, < one step
        // The drift instrument: the level-0 water volume of the last readback logged (a change log, not per frame).
        std::shared_ptr<const WaterFlowReadback>       m_Measured;
        std::optional<double>                          m_LoggedVolumeM3;
        std::array<std::shared_ptr<WaterFlowFrame>, 3> m_Frames; // reused once no reader holds one
        std::unordered_map<entt::entity, Tracked>      m_Tracked;
        std::unordered_map<entt::entity, Tracked>      m_TrackedNext; // swapped each tick
        std::unordered_set<entt::entity>               m_Refused;
        std::vector<glm::vec3>                         m_SplineScratch;
        std::vector<StillWater>                        m_Waters; // the obstacles' still levels, refilled each tick

        // The sea edge's rows and the key they were built for (the shore field, the outer window, the oceans).
        std::vector<WaterFlowSource>           m_SeaEdge;
        std::shared_ptr<const WaterShoreField> m_SeaShore;
        glm::vec4                              m_SeaWindow{ 0.0f };
        std::vector<StillWater>                m_SeaOceans;
        std::vector<StillWater>                m_SeaOceansNext; // swapped in when the key changes

        // WATER-RIVER-CHANNEL: the river seed - the window's channel filled as an initial condition (kind
        // kFlowSourceRiverSeed rows). A row is published every step until the renderer records a step of this
        // epoch at or after its first publication (that step injected it), then dropped for good.
        struct SeedRow
        {
            WaterFlowSource      Row;
            std::optional<float> FirstPublished; // the flow time of the first frame that carried it
        };
        // A seed block's nearest point of a river's ribbon: its spline point and the flow's direction there.
        struct SeedNearest
        {
            float     DistanceCm = 0.0f;
            glm::vec3 Point{ 0.0f };
            glm::vec2 Along{ 0.0f };
        };
        // A block of the world grid (key: x in the high word, z in the low) and its nearest ribbon point.
        struct SeedBlock
        {
            std::uint64_t Key = 0u;
            SeedNearest   Nearest;
        };
        /// Queues the blocks of the river in m_SplineScratch that lie in the frame's outer window (and, given
        /// @p previous, outside that window): kFlowSeedBlockTexels-texel blocks of the outer level, the ones that
        /// touch the inner window split into blocks of the inner level.
        void AppendRiverSeed( const WaterFlowFrame& frame, const WaterShoreField& shore, float halfWidth,
                              float flowSpeed, const std::optional<glm::vec4>& previous );
        /// Fills m_SeedBlocks (sorted by key, one per block) with the blocks of side @p blockCm (world grid)
        /// inside [@p lo, @p hi) whose centre lies within half the width plus half the block's diagonal of the
        /// ribbon in m_SeedSamples.
        void FindSeedBlocks( float blockCm, glm::vec2 lo, glm::vec2 hi, float halfWidth );
        /// Publishes the seed rows the source cap leaves beside the inflows and the sea edge.
        void PublishSeed( WaterFlowFrame& frame );
        /// The drift instrument: logs the level-0 volume and mean depth of a new readback of this epoch when the
        /// volume moved by more than kFlowDriftLogShare of itself since the last line.
        void MeasureDrift();

        std::vector<SeedRow>                   m_Seed;
        std::shared_ptr<const WaterShoreField> m_SeedShore;                 // the field the queue was built for
        glm::vec4                              m_SeedWindow{ 0.0f };        // and the outer window's row
        bool                                   m_SeedRefusalLogged = false; // the budget refusal, once a world
        std::vector<glm::vec3>                 m_SeedSamples;        // the ribbon's centre line, densely sampled
        std::vector<glm::vec2>                 m_SeedAlong;          // its unit direction per sample
        std::vector<SeedBlock>                 m_SeedBlocks;         // scratch: one per block, sorted by key
    };
} // namespace Desert::Water

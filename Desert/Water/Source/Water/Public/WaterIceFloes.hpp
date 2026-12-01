#pragma once
// ICE FLOES AS BODIES (WATER-SUPREME D5): a floe is a rigid body the water carries, not a cell pinned to the
// world. The freeze rule (WaterIceAt, WaterIce.hpp) still says WHICH cells are ice; this state cuts every ice cell
// near the view into one dynamic box with buoyancy (BuoyancyComponent, pontoons cut from its collider), so the
// current the water query answers (the flow solve inside its window, the river's bake outside it) drags and turns
// it through BuoyancySimulation, and Jolt makes floes collide with each other, the banks' rocks and the hulls.
// Shore-fast ice and a closed sheet (Coverage >= 1) stay the surface's: they do not move.
#include <Engine/Core/ModuleHooks.hpp>

#include <Common/Core/UUID.hpp>
#include <Common/Core/Entt.hpp>
#include <Water/Public/WaterIce.hpp>

#include <glm/glm.hpp>

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <tuple>
#include <vector>

namespace Desert::Water
{
    /// The smallest floe cut into a body: smaller ice is slush the surface draws. With the finest flow window
    /// (WaterFlowDesc::ExtentCm[0], 12 800 cm) it bounds one body's floes to (12 800 / 200)^2 = 4 096 cells.
    inline constexpr float kFloeBodyMinSizeCm = 200.0f;

    /// One floe of the rule, in world cm: where it is born, how it is turned, how big it is.
    struct IceFloeCut
    {
        std::int32_t CellX = 0;
        std::int32_t CellZ = 0;
        glm::vec2    CentreXZ{ 0.0f };
        float        YawRad = 0.0f;
        glm::vec2    HalfExtentXZ{ 0.0f }; // along the floe's own X and Z after the yaw
    };

    /// Where the ice of a body may be: whether @p xz lies on the body's water, and the shore distance there (cm,
    /// the shore field's signed distance; > 0 water).
    struct IceFloeWater
    {
        bool  Covered         = false;
        float ShoreDistanceCm = 0.0f;
    };

    /**
     * @brief The floes of @p ice whose cells' sites lie in [minXZ, maxXZ). A cell is a floe when WaterIceAt at its
     * site says ice and the site is neither shore-fast nor off the water (@p waterAt). The floe is a rectangle
     * inside the circle of half the distance to its nearest neighbouring site, less half a lead
     * (kWaterIceLeadOpen..Closed by Coverage): two floes never overlap at birth, whatever their yaw. Yaw and
     * aspect are the cell's draws with Seed + 3 and Seed + 4. Pure: the rule is testable without a registry.
     * Coverage <= 0, Coverage >= 1 (a closed sheet) or FloeSizeCm < kFloeBodyMinSizeCm: none.
     */
    template <typename WaterAt>
    [[nodiscard]] std::vector<IceFloeCut> CutIceFloes( const WaterIceData& ice, glm::vec2 minXZ, glm::vec2 maxXZ,
                                                       const WaterAt& waterAt );

    /// The non-template body of CutIceFloes: @p waterAt as a plain callable reference.
    [[nodiscard]] std::vector<IceFloeCut> CutIceFloesOver( const WaterIceData& ice, glm::vec2 minXZ,
                                                           glm::vec2 maxXZ,
                                                           IceFloeWater ( *waterAt )( const void*, glm::vec2 ),
                                                           const void* context );

    template <typename WaterAt>
    std::vector<IceFloeCut> CutIceFloes( const WaterIceData& ice, const glm::vec2 minXZ, const glm::vec2 maxXZ,
                                         const WaterAt& waterAt )
    {
        return CutIceFloesOver(
             ice, minXZ, maxXZ, []( const void* context, const glm::vec2 xz )
             { return ( *static_cast<const WaterAt*>( context ) )( xz ); }, &waterAt );
    }

    /**
     * @brief The floes of one world (Core::ISceneModuleState, the WaterFallEffects shape).
     *
     * Each tick, for every water body with ice: its generation key is (entity, the Ice fields, the river's bake
     * key); a new key takes the body's floes away and starts it afresh. Every ice cell whose site enters the
     * finest flow window around the active camera is cut once per generation (CutIceFloes) into a transient root
     * entity - RigidBody (dynamic, mass = the liquid's IceDensityKgM3 x volume), Collider (Box), Buoyancy
     * (Collider pontoons) - with a child drawing a Cube scaled to the box. A floe that left its body's water goes,
     * and its cell stays spent: the water carried it away. A floe farther than one floe size outside the window
     * goes and gives its cell back, so the bodies alive stay bounded by one window. The window is cut again only
     * when its origin cell (floor( windowMin / FloeSizeCm )) or the generation key changes. Reset (Play begins or
     * ends) starts every body afresh.
     */
    class WaterIceFloes final : public Core::ISceneModuleState
    {
    public:
        void Tick( Core::Scene& scene, entt::registry& registry, double seconds ) override;
        void Reset() override;
        void Clear() override;

    private:
        struct Floe
        {
            entt::entity Entity = entt::null;
            Common::UUID Id;
            std::int32_t CellX = 0; // the cell it was cut from: given back to Spent when the window leaves it
            std::int32_t CellZ = 0;
        };
        struct Body
        {
            std::uint64_t                                    Key = 0u;
            std::optional<glm::ivec2>                        CutAt; // window origin cell of the last cut
            std::set<std::tuple<std::int32_t, std::int32_t>> Spent; // cells cut this generation
            std::vector<Floe>                                Floes;
            std::uint64_t                                    SeenTick = 0u;
        };

        void Despawn( Core::Scene& scene, entt::registry& registry, Body& body );

        std::map<entt::entity, Body> m_Bodies;
        std::uint64_t                m_Tick    = 0u;
        bool                         m_Restart = false;
    };
} // namespace Desert::Water

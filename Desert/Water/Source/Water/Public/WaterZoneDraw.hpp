#pragma once

// The water zone value WaterZoneCommand carries, apart from the water pass (WaterRenderer.hpp), so the ECS
// water system and its command do not reach the pass's pipeline and render-graph headers.
#include <Engine/Assets/Common.hpp>
#include <Water/Public/WaterIce.hpp>
#include <Water/Public/WaterImpact.hpp>
#include <Water/Public/WaterLiquid.hpp>
#include <Water/Public/WaterQuadTree.hpp>
#include <Water/Public/WaterWaveTable.hpp>

#include <glm/vec2.hpp>

#include <cstdint>
#include <memory>
#include <vector>

namespace Desert::Water
{
    struct WaterShoreField;
    struct WaterFlowFrame;
    class WaterFlowReadbackSink;
} // namespace Desert::Water

namespace Desert::Graphic::System
{
    // One water zone of this frame, submitted from the ECS (ECS::WaterZoneECSSystem -> WaterZoneCommand ->
    // SceneRenderer::SubmitWaterZone): the zone and the bodies' footprints inside it. Graphic-side, no ECS types.
    // The visible water bodies ONE zone draws: those whose footprint overlaps the zone and that no zone of a lower
    // entity took (a body is drawn by one zone only). Immutable once built: the collector keeps each zone's rows
    // across frames and builds new ones only when a body or the zone changed.
    struct WaterZoneBodies
    {
        std::vector<Water::WaterQuadTreeBody> Footprints;
        std::vector<uint32_t>                 Ids; // Water::WaterBodyState::Id, in Footprints' order
        // Each body's water material (ECS::WaterBodyData::WaterMaterial), in Footprints' order.
        std::vector<Assets::AssetHandle> Materials;
        // Each body's lane in WaterZoneDraw::Waves (-1 = a flat body), in Footprints' order.
        std::vector<int32_t>   WaveLanes;
        std::vector<glm::vec2> WaveOrigins; // the entity's X, Z
        // WATER-RIVERS-FFT R4, in Footprints' order: each body's type and its river bake (null for an ocean; the
        // same pointer as Footprints[i].Ribbon, ECS::WaterRiverBakes').
        std::vector<Water::WaterBodyType>                         Types;
        std::vector<std::shared_ptr<const Water::RiverFlowField>> Flows;
        // WATER-NEXTGEN, in Footprints' order: each body's ice (ECS::WaterBodyData::Ice) and its liquid, resolved
        // by ECS::LiquidOfBody (the one resolution physics uses too; a refused liquid leaves the body out).
        std::vector<Water::WaterIceData> Ice;
        std::vector<Water::WaterLiquid>  Liquids;
        // The ECS::WaterRiverBakes::Revision these rows were built at: another revision, other rows.
        uint64_t RiverRevision = 0u;
    };

    struct WaterZoneDraw
    {
        Water::WaterQuadTreeDesc Zone;
        // Never null for a submitted zone: a frame without a visible body submits no zone.
        std::shared_ptr<const WaterZoneBodies> Bodies;
        // The world's wave lanes (ECS::WaterWaveSources): the same table the CPU queries read. Never null.
        std::shared_ptr<const Water::WaterWaveTable> Waves;
        // The world's floor and shore, the very field the CPU query reads (ECS::WaterShoreFieldSource). Never
        // null: no water is drawn before the first bake.
        std::shared_ptr<const Water::WaterShoreField> Shore;
        // The world's surface impacts since the last frame (Water::WaterImpactQueue, drained once a frame): carried
        // by the first zone of the frame only, empty in every other. WaterImpact::Body is a WaterZoneBodies::Ids value.
        std::vector<Water::WaterImpact> Impacts;
        // The world's flow input of this scene update (Water::WaterFlowSim) and the slot its solved atlas is read
        // back into (Water::WaterFlowWorld): carried by the first zone of the frame only, null in every other and
        // before the world's first update with a camera. The solve is the world's, not a zone's.
        std::shared_ptr<const Water::WaterFlowFrame>  Flow;
        std::shared_ptr<Water::WaterFlowReadbackSink> FlowSink;
    };
} // namespace Desert::Graphic::System

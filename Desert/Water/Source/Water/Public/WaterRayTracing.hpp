#pragma once

#include <Engine/Graphic/Systems/RayTracing/RayTracingSceneRenderer.hpp>

#include <Common/Core/ResultStr.hpp>

#include <glm/glm.hpp>

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

// THE WATER SURFACE IN THE PATH TRACER'S TLAS (NG-PT-REF rev 2, package A owns the body in Private/WaterRayTracing.cpp).
// Pattern: Engine/Graphic/Systems/Scene/Terrain/LandscapeRayTracing.cpp:182-333 - a producer that owns its dynamic
// BLAS builds and hands the RT scene one RayTracingExternalPrimitives view per frame.
// Each water body of WaterRenderer::GetFrameBodies() becomes ONE primitive: the same tiles and the same displacement the
// raster draws this frame (heights from QueryWaterBody), RayTracingPrimitive::Water = true (mask kMaskWater ONLY),
// GpuSceneRow = kPathTracingWaterRowFirst + the body's index in GetFrameBodies() = its PathTracingWaterRecord index.
// Only a path-traced view asks for it (raster tracers trace 0xFF: GITraceRayQuery.glslh:227,
// RayTracedTranslucency.shader:123/130); SceneRenderer.cpp (package D) appends it after the landscape's list.
namespace Desert::Water
{
    class WaterRenderer;

    struct WaterBodyMedium // per body, parallel to WaterRenderer::GetFrameBodies(); 1/m as the .demat stores them
    {
        glm::vec3 AbsorptionPerMetre{ 0.0f };
        glm::vec3 ScatteringPerMetre{ 0.0f };
        float     PhaseG = 0.0f;
        float     Ior    = 1.333f;
    };

    class WaterRayTracing final
    {
    public:
        // Rebuilds or refits the bodies' BLASes for this frame. An error is a value: the view refuses the PT frame.
        Common::BoolResultStr Update( Graphic::RDG::RDGBuilder& graph, const WaterRenderer& water );

        // This frame's primitives, builds and segment records; SegmentRecords' indices are local (from 0) - the
        // appending caller rebases them past the landscape's. Valid until the next Update.
        [[nodiscard]] Graphic::RayTracing::RayTracingExternalPrimitives Primitives() const;

    private:
        std::vector<Graphic::RayTracing::RayTracingPrimitive>            m_Primitives;
        std::vector<Graphic::RayTracing::RayTracingDynamicGeometryBuild> m_Builds;
        std::vector<Graphic::RDG::BufferRef>                             m_Resident;
        std::vector<Graphic::RayTracing::RayTracingSegmentRecord>        m_SegmentRecords;
        std::vector<std::optional<Graphic::RayTracing::RayTracingMaterialRecord>> m_NoOpacity;
        uint64_t m_Serial = 0;
        uint32_t m_Built  = 0;
        uint32_t m_Refit  = 0;
        uint64_t m_VertexBytes = 0;
        uint64_t m_BlasBytes   = 0;
    };
}

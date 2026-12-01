#pragma once

#include <Engine/Graphic/RDG/RDGBuilder.hpp>

#include <glm/glm.hpp>

#include <cstdint>
#include <memory>
#include <vector>

namespace Desert::Graphic
{
    struct CloudEnvironmentBake; // Engine/Graphic/Clouds/CloudEnvironmentBake.hpp:87
}

// THE PATH TRACER'S MEDIA INPUTS (NG-PT-REF rev 2): what each owner gathers per frame and PathTracer.hpp binds at the
// slots of Common/PathTracingMedia.glslh. One owner per group:
//   Water    - package A (PathTracingWaterGather.hpp): WaterRenderer::GetFrameBodyMedia() - the .demat
//              ScatteringCoefficients, AbsorptionCoefficients, PhaseG the raster underwater reads (WaterRenderer.hpp:195-198)
//   Air      - package B (PathTracingVolumeGather.hpp): ExponentialHeightFogData (both layers, emissive),
//              HeterogeneousVolumeData (procedural and baked sparse), the cloud field of VolumetricCloudRenderer
//   Surfaces - package C (PathTracingSurfaceGather.hpp): DecalData, PostProcessSettings::SubsurfaceScattering
// Coefficients are converted from 1/m to 1/cm here, once (kPerMetreToPerCm). An empty list binds one zero row with a
// zero count. The wiring (SceneRendererFrameDeferred.cpp, package D) calls the three gathers and fills FrameInputs.
namespace Desert::Graphic::PathTracing
{
    inline constexpr float    kPerMetreToPerCm           = 0.01f;
    inline constexpr uint32_t kPathTracingWaterRowFirst  = 0xFFF000u; // PathTracingMedia.glslh: a water hit's custom index
    inline constexpr uint32_t kPathTracingMaxWaterBodies = 4095u;

    struct PathTracingWaterRecord
    {
        glm::vec4  SigmaA_PhaseG{ 0.0f };
        glm::vec4  SigmaS_Ior{ 0.0f, 0.0f, 0.0f, 1.333f };
        glm::uvec4 Instance{ 0u }; // x = kPathTracingWaterRowFirst + the record index
    };

    struct PathTracingVolumeRecord
    {
        glm::mat4  WorldToLocal{ 1.0f };
        glm::vec4  Extinction_Coverage{ 0.0f };
        glm::vec4  Albedo_PhaseG{ 0.0f };
        glm::vec4  Emissive_Temperature{ 0.0f };
        glm::vec4  Wind_Time{ 0.0f };
        glm::uvec4 Sparse{ 0u };
        glm::vec4  SparseScale{ 0.0f };
    };
    static_assert( sizeof( PathTracingVolumeRecord ) == 64 + 6 * 16, "std430 mirror of PathTracingMedia.glslh" );

    struct PathTracingDecalRecord
    {
        glm::mat4  WorldToDecal{ 1.0f };
        glm::uvec4 Material{ 0u };
        glm::vec4  Fade{ 0.0f };
    };

    struct PathTracingMediaUniforms // std140 mirror of DESERT_PT_MEDIA_UNIFORM_MEMBERS
    {
        glm::vec4  FogDensityFalloff{ 0.0f };
        glm::vec4  FogSecondDensityFalloff{ 0.0f };
        glm::vec4  FogAlbedoPhaseG{ 0.0f };
        glm::vec4  FogEmissive{ 0.0f };
        glm::uvec4 Clouds{ 0u };
        glm::uvec4 Counts{ 0u };
        glm::vec4  DecalGrid{ 0.0f };
        glm::uvec4 DecalGridSize{ 0u };
    };
    static_assert( sizeof( PathTracingMediaUniforms ) == 8 * 16, "std140 mirror of PathTracingMedia.glslh" );

    struct PathTracingWaterInputs
    {
        std::vector<PathTracingWaterRecord> Bodies; // index i <-> the instance custom index kPathTracingWaterRowFirst + i
    };

    struct PathTracingAirInputs
    {
        std::vector<PathTracingVolumeRecord> Volumes;
        RDG::BufferRef                       SparsePages; // HeterogeneousVolumeRenderer's page table; null = no sparse volume
        RDG::TextureRef                      SparseAtlas; // its resident brick atlas; null = no sparse volume
        // The raster's cloud set, the object VolumetricCloudRenderer::BuildEnvironmentBake() returns; null = no clouds.
        // PathTracer.hpp binds its images at DESERT_PT_CLOUD_SLOT_* and adds Medium's virtual sources to its variant.
        std::shared_ptr<const Graphic::CloudEnvironmentBake> Clouds;
    };

    struct PathTracingSurfaceInputs
    {
        std::vector<PathTracingDecalRecord> Decals;
        std::vector<uint32_t>               DecalGrid; // per cell [count, ids...]
        bool                                Subsurface = true;
    };

    // A member of PathTracer's FrameInputs. Each gather writes only its own uniform members
    // (Water: Counts.z; Air: Fog*, Clouds, Counts.x; Surfaces: Decal*, Counts.y, Counts.w) and xors its own hash in.
    // The air hash covers the cloud Params WHOLE (wind and shape generation included) and the medium's hashes.
    struct PathTracingMediaInputs
    {
        PathTracingMediaUniforms Uniforms;
        PathTracingWaterInputs   Water;
        PathTracingAirInputs     Air;
        PathTracingSurfaceInputs Surfaces;
        uint64_t                 Hash = 0; // folded into FrameInputs::SceneHash: a medium change restarts accumulation
    };

}

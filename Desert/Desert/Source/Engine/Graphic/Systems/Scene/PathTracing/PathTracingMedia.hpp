#pragma once

#include <Engine/Graphic/RDG/RDGBuilder.hpp>

#include <glm/glm.hpp>

#include <cstdint>
#include <vector>

// THE PATH TRACER'S MEDIA INPUTS (NG-PT-REF): what each owner gathers per frame and PathTracer.hpp binds at the slots
// of Common/PathTracingMedia.glslh. One owner per group:
//   Water    - package A (PathTracingWaterGather.hpp): the water bodies' .demat ScatteringCoefficients,
//              AbsorptionCoefficients, PhaseG - the values WaterRenderer.hpp:195-198 reads for the raster underwater
//   Air      - package B (PathTracingVolumeGather.hpp): ExponentialHeightFogData, VolumetricCloudData with its bake,
//              HeterogeneousVolumeData
//   Surfaces - package C (PathTracingSurfaceGather.hpp): DecalData, PostProcessSettings::SubsurfaceScattering
// Coefficients are converted from 1/m to 1/cm here, once (kPerMetreToPerCm). An empty group binds a zero count.
namespace Desert::Graphic::PathTracing
{
    inline constexpr float kPerMetreToPerCm = 0.01f;

    struct PathTracingWaterRecord
    {
        glm::vec4  SigmaA_PhaseG{ 0.0f };
        glm::vec4  SigmaS_Ior{ 0.0f, 0.0f, 0.0f, 1.333f };
        glm::uvec4 Instance{ 0u };
    };

    struct PathTracingVolumeRecord
    {
        glm::mat4 WorldToLocal{ 1.0f };
        glm::vec4 Extinction_Coverage{ 0.0f };
        glm::vec4 Albedo_PhaseG{ 0.0f };
        glm::vec4 Emissive_Temperature{ 0.0f };
        glm::vec4 Wind_Time{ 0.0f };
    };

    struct PathTracingDecalRecord
    {
        glm::mat4  WorldToDecal{ 1.0f };
        glm::uvec4 Material{ 0u };
        glm::vec4  Fade{ 0.0f };
    };

    struct PathTracingMediaUniforms // std140 mirror of DESERT_PT_MEDIA_UNIFORM_MEMBERS
    {
        glm::vec4  FogDensityFalloff{ 0.0f };
        glm::vec4  FogAlbedoPhaseG{ 0.0f };
        glm::vec4  FogStartMaxOpacity{ 0.0f };
        glm::vec4  CloudLayer{ 0.0f };
        glm::vec4  CloudRegion{ 0.0f };
        glm::vec4  CloudAlbedoPhaseG{ 0.0f };
        glm::uvec4 Counts{ 0u };
        glm::vec4  DecalGrid{ 0.0f };
        glm::uvec4 DecalGridSize{ 0u };
    };
    static_assert( sizeof( PathTracingMediaUniforms ) == 9 * 16, "std140 mirror of PathTracingMedia.glslh" );

    struct PathTracingWaterInputs
    {
        std::vector<PathTracingWaterRecord> Bodies;
    };

    struct PathTracingAirInputs
    {
        std::vector<PathTracingVolumeRecord> Volumes;
        RDG::TextureRef                      CloudDensity; // the layer's baked volume; null = no cloud layer
    };

    struct PathTracingSurfaceInputs
    {
        std::vector<PathTracingDecalRecord> Decals;
        std::vector<uint32_t>               DecalGrid; // per cell [count, ids...]
        bool                                Subsurface = true;
    };

    // A member of PathTracer's FrameInputs (PathTracer.hpp:477-510). Each gather writes only its own uniform members
    // (Water: Counts.z; Air: Fog*, Cloud*, Counts.x; Surfaces: Decal*, Counts.y, Counts.w).
    struct PathTracingMediaInputs
    {
        PathTracingMediaUniforms Uniforms;
        PathTracingWaterInputs   Water;
        PathTracingAirInputs     Air;
        PathTracingSurfaceInputs Surfaces;
        uint64_t                 Hash = 0; // folded into FrameInputs::SceneHash: a medium change restarts accumulation
    };

}

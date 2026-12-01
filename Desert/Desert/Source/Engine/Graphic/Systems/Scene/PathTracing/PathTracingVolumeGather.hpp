#pragma once

#include <Engine/ECS/ExponentialHeightFogComponent.hpp>
#include <Engine/Graphic/Clouds/CloudEnvironmentBake.hpp>
#include <Engine/Graphic/Fog/FogPayload.hpp>
#include <Engine/Graphic/Fog/HeterogeneousVolumePayload.hpp>
#include <Engine/Graphic/Systems/Scene/PathTracing/PathTracingMedia.hpp>

#include <Common/Core/ResultStr.hpp>

#include <glm/glm.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <format>
#include <functional>
#include <memory>
#include <span>
#include <string_view>

// THE PATH TRACER'S AIR GATHER (NG-PT-REF package B): the frame's height fog and heterogeneous volumes as the flat
// records of PathTracingMedia.hpp, read by Common/PathTracingVolumes.glslh. Pure: no GPU, no registry, no clock -
// the caller hands over what the scene renderer already holds for the raster (SetHeightFog,
// AddHeterogeneousVolume), so the path tracer and the raster read one copy of every value.
//
// WHAT THE PATH TRACER TAKES OF THE FOG is the medium, as UE's path tracer does (PathTracing.cpp
// PrepareFogParameters): density, falloff, height, the volumetric group's albedo, anisotropy and extinction scale.
// The analytic pass's camera-relative and artistic terms - Start / Cutoff Distance, Max Opacity, the inscattering
// colours and the directional lobe - describe how the closed form is drawn, not what the air is, and UE's path
// tracer reads none of them either.
//
// Both fog layers, the fog's emission, procedural and baked (sparse) volumes and the raster's cloud set are traced.
// WHAT IT REFUSES, by name, because a path tracer that quietly drew a different medium would stop being the
// reference: a baked volume whose bricks are not resident yet, a cloud set whose inputs are still pending, and a
// cloud material with its own parameters or images (graph-owned slots the trace pipeline does not carry).
namespace Desert::Graphic::PathTracing
{
    // ln 2: the raster fog attenuates by exp2(-integral of the density) (Common/HeightFog.glslh), so the medium's
    // extinction coefficient is ln 2 x that density - the factor UE's path tracer approximates as 0.5.
    inline constexpr float kFogExp2ToExtinction = 0.69314718056f;

    // UE authors FogDensity and FogHeightFalloff per 1000 cm; the raster states that relation per kilometre
    // (Graphic::kFogUEUnitsPerKm), and per centimetre it is the same number over the centimetres of a kilometre.
    inline constexpr float kFogUEUnitsPerCm = kFogUEUnitsPerKm / kFogWorldUnitsPerKm;

    // One baked volume's place in HeterogeneousVolumeRenderer's shared page table and brick atlas, as its
    // path-traced residency (every volume of the scene, no screen cull) placed it this frame.
    struct PathTracingSparsePlacement
    {
        uint64_t   Handle          = 0; // HeterogeneousVolumeInstance::SparseVolume
        uint32_t   FirstPage       = 0;
        uint32_t   PageCount       = 0;
        glm::uvec3 Resolution{ 0u };   // voxels; pages per axis = ceil( Resolution / brick size )
        float      PeakTemperature = 0.0f;
    };

    // What the scene renderer holds for this frame (SceneRenderer::SetHeightFog, AddHeterogeneousVolume, the
    // heterogeneous volume renderer's path-traced residency, VolumetricCloudRenderer::BuildEnvironmentBake).
    struct PathTracingAirSources
    {
        const ECS::ExponentialHeightFogData*                 Fog        = nullptr; // null: no fog component
        float                                                FogHeightY = 0.0f;    // the fog entity's Y (cm)
        std::span<const HeterogeneousVolumeInstance>         Volumes;
        std::span<const PathTracingSparsePlacement>          Sparse;      // the placed baked volumes
        RDG::BufferRef                                       SparsePages; // the residency's page table, this graph
        RDG::TextureRef                                      SparseAtlas; // its brick atlas, this graph
        std::shared_ptr<const Graphic::CloudEnvironmentBake> Clouds;      // null: the view has no cloud layer
    };

    namespace Detail
    {
        inline uint64_t HashBytes( uint64_t seed, const void* data, size_t size )
        {
            const uint64_t bytes =
                 std::hash<std::string_view>{}( std::string_view( static_cast<const char*>( data ), size ) );
            return seed ^ ( bytes + 0x9e3779b97f4a7c15ull + ( seed << 6 ) + ( seed >> 2 ) );
        }

        // One volume as the path tracer reads it, from the raster's own packed block (PackHeterogeneousVolume did
        // the 1/m -> 1/cm conversion once; it is not repeated here). The record's wind is the frame's offset: the
        // raster's drift is velocity x clock, so the product is taken here and the shader's clock is 1.
        inline PathTracingVolumeRecord ToVolumeRecord( const HeterogeneousVolumeGpu& gpu )
        {
            PathTracingVolumeRecord record;
            record.WorldToLocal        = gpu.WorldToLocal;
            record.Extinction_Coverage = glm::vec4(
                 gpu.Medium.x, gpu.Medium.z, gpu.Albedo.w > 0.0f ? 1.0f / gpu.Albedo.w : 1.0f, gpu.Medium.w );
            record.Albedo_PhaseG        = glm::vec4( glm::vec3( gpu.Albedo ), gpu.Medium.y );
            record.Emissive_Temperature = gpu.Emissive;
            record.Wind_Time            = glm::vec4( glm::vec3( gpu.Wind ) * gpu.Wind.w, gpu.Blackbody.x );
            return record;
        }
    } // namespace Detail

    /**
     * Fill the air group of @p media: the Fog* uniforms, Clouds, Counts.x, Air (volumes, the sparse page table and
     * atlas, the cloud set), and fold the group into media.Hash: every record (the volumes' Wind_Time included),
     * the cloud Params WHOLE (wind and shape generation), the authored instances and the cloud medium's variant.
     *
     * @return an error naming what the path tracer cannot represent; the frame must not be traced over it.
     */
    [[nodiscard]] inline Common::BoolResultStr GatherPathTracingAir( const PathTracingAirSources& sources,
                                                                     PathTracingMediaInputs&      media )
    {
        PathTracingMediaUniforms& u = media.Uniforms;
        u.FogDensityFalloff         = glm::vec4( 0.0f );
        u.FogSecondDensityFalloff   = glm::vec4( 0.0f );
        u.FogAlbedoPhaseG           = glm::vec4( 0.0f );
        u.FogEmissive               = glm::vec4( 0.0f );
        u.Clouds                    = glm::uvec4( 0u );
        media.Air                   = PathTracingAirInputs{};

        if ( const ECS::ExponentialHeightFogData* fog = sources.Fog; fog != nullptr && fog->Enabled )
        {
            const float scale =
                 kFogUEUnitsPerCm * kFogExp2ToExtinction * std::max( fog->VolumetricFogExtinctionScale, 0.0f );
            const float density = std::max( fog->FogDensity, 0.0f ) * scale;
            const float falloff = std::max( fog->FogHeightFalloff, 0.0f ) * kFogUEUnitsPerCm;
            u.FogDensityFalloff = glm::vec4( density, falloff, sources.FogHeightY, density > 0.0f ? 1.0f : 0.0f );
            // The second layer (UE SecondFogData): its own density and falloff, its height relative to the first
            // (FogPayload.hpp Layer1), summed with it in the shader.
            const float density1      = std::max( fog->SecondFogDensity, 0.0f ) * scale;
            const float falloff1      = std::max( fog->SecondFogHeightFalloff, 0.0f ) * kFogUEUnitsPerCm;
            u.FogSecondDensityFalloff = glm::vec4( density1, falloff1, sources.FogHeightY + fog->SecondFogHeightOffset,
                                                   density1 > 0.0f ? 1.0f : 0.0f );
            u.FogAlbedoPhaseG =
                 glm::vec4( glm::clamp( fog->VolumetricFogAlbedo, glm::vec3( 0.0f ), glm::vec3( 1.0f ) ),
                            glm::clamp( fog->VolumetricFogScatteringDistribution, -0.9f, 0.9f ) );
            // Per unit extinction, as the raster froxels add it (VolumetricFogLightScattering: VfEmissive x extinction).
            u.FogEmissive = glm::vec4( glm::max( fog->VolumetricFogEmissive, glm::vec3( 0.0f ) ), 0.0f );
        }

        media.Air.Volumes.reserve( sources.Volumes.size() );
        bool sparse = false;
        for ( const HeterogeneousVolumeInstance& volume : sources.Volumes )
        {
            PathTracingVolumeRecord record = Detail::ToVolumeRecord( volume.Gpu );
            if ( volume.SparseVolume != 0 )
            {
                const auto placed = std::find_if( sources.Sparse.begin(), sources.Sparse.end(),
                                                  [&]( const PathTracingSparsePlacement& p )
                                                  { return p.Handle == volume.SparseVolume; } );
                if ( placed == sources.Sparse.end() || !sources.SparsePages.IsValid() ||
                     !sources.SparseAtlas.IsValid() )
                    return Common::MakeError<bool>( std::format(
                         "path tracing: the baked heterogeneous volume {:#x} is not resident in the brick atlas yet "
                         "(its .dsvol is loading, missing or over the atlas cap); the frame is not traced without it",
                         volume.SparseVolume ) );
                record.Sparse      = glm::uvec4( 1u, placed->FirstPage, placed->PageCount, 0u );
                record.SparseScale = glm::vec4( glm::vec3( placed->Resolution ), placed->PeakTemperature );
                sparse             = true;
            }
            media.Air.Volumes.push_back( record );
        }
        if ( sparse )
        {
            media.Air.SparsePages = sources.SparsePages;
            media.Air.SparseAtlas = sources.SparseAtlas;
        }

        uint64_t cloudHash = 0;
        if ( const std::shared_ptr<const Graphic::CloudEnvironmentBake>& clouds = sources.Clouds )
        {
            if ( clouds->InputsPending )
                return Common::MakeError<bool>( "path tracing: the cloud layer's inputs (noise volumes, modelling "
                                                "volume, weather) are still being generated; the frame waits for them" );
            if ( !clouds->MediumValues.empty() || !clouds->MediumImages.empty() )
                return Common::MakeError<bool>( std::format(
                     "path tracing: the cloud material's medium reads {} parameter(s) and {} image(s) of its own "
                     "(graph-owned slots), which the trace pipeline does not bind; the frame is not traced over a "
                     "different medium",
                     clouds->MediumValues.size(), clouds->MediumImages.size() ) );
            media.Air.Clouds = clouds;
            u.Clouds         = glm::uvec4( 1u, 0u, 0u, 0u );
            cloudHash        = Detail::HashBytes( 0x434c4f44ull, &clouds->Params, sizeof( clouds->Params ) );
            cloudHash        = Detail::HashBytes( cloudHash, &clouds->Authored, sizeof( clouds->Authored ) );
            const uint64_t medium = clouds->Medium.Hash();
            cloudHash             = Detail::HashBytes( cloudHash, &medium, sizeof( medium ) );
        }
        u.Counts.x = static_cast<uint32_t>( media.Air.Volumes.size() );

        uint64_t hash = 0x41495231ull; // "AIR1": the group's seed, so equal bytes of another group do not cancel
        hash = Detail::HashBytes( hash, &u.FogDensityFalloff, sizeof( u.FogDensityFalloff ) );
        hash = Detail::HashBytes( hash, &u.FogSecondDensityFalloff, sizeof( u.FogSecondDensityFalloff ) );
        hash = Detail::HashBytes( hash, &u.FogAlbedoPhaseG, sizeof( u.FogAlbedoPhaseG ) );
        hash = Detail::HashBytes( hash, &u.FogEmissive, sizeof( u.FogEmissive ) );
        hash = Detail::HashBytes( hash, &cloudHash, sizeof( cloudHash ) );
        hash = Detail::HashBytes( hash, media.Air.Volumes.data(),
                                  media.Air.Volumes.size() * sizeof( PathTracingVolumeRecord ) );
        media.Hash ^= hash;
        return Common::MakeSuccess( true );
    }
} // namespace Desert::Graphic::PathTracing

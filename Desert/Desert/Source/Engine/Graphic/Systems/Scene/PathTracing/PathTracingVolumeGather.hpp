#pragma once

#include <Engine/ECS/ExponentialHeightFogComponent.hpp>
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
// WHAT IT REFUSES, by name, because the contract's records cannot carry it and a path tracer that quietly drew a
// different medium would stop being the reference: a second fog layer, an emissive fog, and a baked (sparse)
// volume.
namespace Desert::Graphic::PathTracing
{
    // ln 2: the raster fog attenuates by exp2(-integral of the density) (Common/HeightFog.glslh), so the medium's
    // extinction coefficient is ln 2 x that density - the factor UE's path tracer approximates as 0.5.
    inline constexpr float kFogExp2ToExtinction = 0.69314718056f;

    // UE authors FogDensity and FogHeightFalloff per 1000 cm; the raster states that relation per kilometre
    // (Graphic::kFogUEUnitsPerKm), and per centimetre it is the same number over the centimetres of a kilometre.
    inline constexpr float kFogUEUnitsPerCm = kFogUEUnitsPerKm / kFogWorldUnitsPerKm;

    // What the scene renderer holds for this frame (SceneRenderer::SetHeightFog, AddHeterogeneousVolume).
    struct PathTracingAirSources
    {
        const ECS::ExponentialHeightFogData*         Fog        = nullptr; // null: the scene has no fog component
        float                                        FogHeightY = 0.0f;    // the fog entity's transform Y (cm)
        std::span<const HeterogeneousVolumeInstance> Volumes;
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
     * Fill the air group of @p media: the Fog* uniforms, Counts.x, Air.Volumes, and fold the group into
     * media.Hash. The cloud members (Cloud*, Air.CloudDensity) are left off: the contract's single density volume
     * cannot carry the raster's cloud field (NG-PT-REF-B report, CONTRACT-BREAK), and the clouds stay in the sky
     * the path tracer already reads until it can.
     *
     * @return an error naming what the path tracer cannot represent; the frame must not be traced over it.
     */
    [[nodiscard]] inline Common::BoolResultStr GatherPathTracingAir( const PathTracingAirSources& sources,
                                                                     PathTracingMediaInputs&      media )
    {
        PathTracingMediaUniforms& u = media.Uniforms;
        u.FogDensityFalloff         = glm::vec4( 0.0f );
        u.FogAlbedoPhaseG           = glm::vec4( 0.0f );
        u.FogStartMaxOpacity        = glm::vec4( 0.0f );
        media.Air.Volumes.clear();

        if ( const ECS::ExponentialHeightFogData* fog = sources.Fog; fog != nullptr && fog->Enabled )
        {
            if ( fog->SecondFogDensity > 0.0f )
                return Common::MakeError<bool>( std::format( "path tracing: the height fog's second layer (Second "
                                                             "Fog Density {}) is not traced - the media "
                                                             "contract carries one layer",
                                                             fog->SecondFogDensity ) );
            if ( glm::any( glm::greaterThan( fog->VolumetricFogEmissive, glm::vec3( 0.0f ) ) ) )
                return Common::MakeError<bool>(
                     "path tracing: an emissive height fog (Volumetric Fog Emissive) is not traced - the media "
                     "contract carries no fog emission" );
            const float density = std::max( fog->FogDensity, 0.0f ) * kFogUEUnitsPerCm * kFogExp2ToExtinction *
                                  std::max( fog->VolumetricFogExtinctionScale, 0.0f );
            const float falloff = std::max( fog->FogHeightFalloff, 0.0f ) * kFogUEUnitsPerCm;
            u.FogDensityFalloff = glm::vec4( density, falloff, sources.FogHeightY, density > 0.0f ? 1.0f : 0.0f );
            u.FogAlbedoPhaseG =
                 glm::vec4( glm::clamp( fog->VolumetricFogAlbedo, glm::vec3( 0.0f ), glm::vec3( 1.0f ) ),
                            glm::clamp( fog->VolumetricFogScatteringDistribution, -0.9f, 0.9f ) );
        }

        media.Air.Volumes.reserve( sources.Volumes.size() );
        for ( const HeterogeneousVolumeInstance& volume : sources.Volumes )
        {
            if ( volume.SparseVolume != 0 )
                return Common::MakeError<bool>( std::format(
                     "path tracing: a baked heterogeneous volume (asset {}) is not traced - the media contract's "
                     "volume record carries the procedural source only",
                     volume.SparseVolume ) );
            media.Air.Volumes.push_back( Detail::ToVolumeRecord( volume.Gpu ) );
        }
        u.Counts.x = static_cast<uint32_t>( media.Air.Volumes.size() );

        uint64_t hash = 0x41495231ull; // "AIR1": the group's seed, so equal bytes of another group do not cancel
        hash = Detail::HashBytes( hash, &u.FogDensityFalloff, sizeof( u.FogDensityFalloff ) );
        hash = Detail::HashBytes( hash, &u.FogAlbedoPhaseG, sizeof( u.FogAlbedoPhaseG ) );
        hash = Detail::HashBytes( hash, media.Air.Volumes.data(),
                                  media.Air.Volumes.size() * sizeof( PathTracingVolumeRecord ) );
        media.Hash ^= hash;
        return Common::MakeSuccess( true );
    }
} // namespace Desert::Graphic::PathTracing

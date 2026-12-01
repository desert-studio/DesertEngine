// Ported from UE 5.5 Engine/Source/Runtime/Renderer/Private/Lumen/LumenRadianceCache.cpp (the update's pass
// sequence: mark, update used probes, allocate, select the max priority bucket, trace from probes, filter),
// adapted as described in WorldRadianceCache.hpp (five passes: the free rides Mark, the placement and the trace tiles
// ride Select).
#include <Engine/Generated/ShaderPushConstants.gen.hpp>
#include <Engine/Graphic/GlobalIllumination/WorldRadianceCache.hpp>

#include <Engine/Core/EngineContext.hpp>
#include <Engine/Graphic/Image.hpp>
#include <Engine/Graphic/Pipeline.hpp>
#include <Engine/Graphic/RDG/RDGPassBindings.hpp>
#include <Engine/Graphic/Renderer.hpp>
#include <Engine/Runtime/ResourceRegistry.hpp>
#include <Engine/ShaderResources/StorageBuffer.hpp>

#include <Common/Core/Logger.hpp>
#include <Common/Core/Math/Rounding.hpp>

#include <algorithm>
#include <cstring>
#include <format>
#include <span>
#include <Engine/Runtime/Services/Shader/ShaderService.hpp>

namespace
{
    // The slot names this pass binds, spelled once (RDGShaderParameters.hpp).
    struct WorldRadianceCacheShaderParameters
    {
        DESERT_SHADER_PARAMETER( StorageBuffer, RadianceCacheParamsUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, RadianceCacheIndirectionUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, RadianceCacheLastUsedUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, RadianceCacheProbesUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, RadianceCacheFreeListUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, RadianceCacheScheduleUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, GIFrameUB );
        DESERT_SHADER_PARAMETER( Texture, GBufferDepthTexture );
        DESERT_SHADER_PARAMETER( Sampler, PointClampSampler );
        DESERT_SHADER_PARAMETER( Texture, GBufferBTexture );
        DESERT_SHADER_PARAMETER( StorageBuffer, PointLightsUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, SpotLightsUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, LightGridParamsUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, LightGridWorldCellsUB );
        DESERT_SHADER_PARAMETER( Texture, EnvironmentSpecularTexture );
        DESERT_SHADER_PARAMETER( Sampler, LinearClampSampler );
        DESERT_SHADER_PARAMETER( Texture, GBufferATexture );
        DESERT_SHADER_PARAMETER( Texture, GBufferEmissiveTexture );
        DESERT_SHADER_PARAMETER( Texture, GBufferShadingWordTexture );
        DESERT_SHADER_PARAMETER( Texture, RadianceCacheIrradianceTexture );
        DESERT_SHADER_PARAMETER( Texture, RadianceCacheDepthTexture );
        DESERT_SHADER_PARAMETER( StorageTexture, RadianceCacheRadianceTexture );
        DESERT_SHADER_PARAMETER( StorageTexture, RadianceCacheIrradianceOutTexture );
        DESERT_SHADER_PARAMETER( StorageTexture, RadianceCacheDepthOutTexture );
        DESERT_SHADER_PARAMETER( StorageBuffer, RadianceCacheMarkPointsUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, RadianceCacheUpdateCountsUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, RadianceCacheDispatchArgsUB );
        // The mark request table, by the contract's name (RadianceCacheMarkRequests.hpp).
        static constexpr Desert::Graphic::RDG::ShaderParameterOf<Desert::Graphic::RDG::ShaderResourceKind::StorageBuffer>
             RadianceCacheMarkRequestsUB{ Desert::Graphic::GlobalIllumination::kMarkRequestsBinding };
        // The scene emissive list the Trace pass samples (RayTracing::EmissiveLightsFrame,
        // Common/EmissiveLightsSampling.glslh) and the cards' Emissive layer a card hit subtracts.
        DESERT_SHADER_PARAMETER( StorageBuffer, EmissiveSegmentsUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, EmissiveLookupUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, EmissiveTrianglesUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, EmissivePowerUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, EmissiveDynamicSegmentsUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, EmissiveDynamicTrianglesUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, EmissiveDynamicPowerUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, EmissiveGridUB );
        DESERT_SHADER_PARAMETER( Texture, SurfaceCacheEmissiveTexture );
    };
} // namespace

namespace Desert::Graphic::GlobalIllumination
{
    namespace
    {
        using Common::Math::DivideRoundUp;

        constexpr std::array<std::string_view, 5> kRadianceCacheShaderNames{
             "RadianceCacheMark", "RadianceCacheAllocate", "RadianceCacheSelect", "RadianceCacheTrace",
             "RadianceCacheFilter" };

        // The update's event counters in the schedule header (RC_STAT_WORDS, Common/RadianceCacheState.glslh).
        constexpr uint32_t kScheduleCounters = 6;
        // The schedule's header (RC_SCHEDULE_LIST): the priority histogram, the traced count, the cut bucket's taken
        // count, the event counters, the trace tile count and Select's finished groups. Zeroed by the graph's upload
        // before Mark, so every pass counts into it from its first thread.
        constexpr uint32_t kScheduleHeaderWords = RadianceCache::kPriorityBuckets + 2u + kScheduleCounters + 2u;
        constexpr std::array<uint32_t, kScheduleHeaderWords> kScheduleHeaderZero{};
        // The probe slots one group of Mark's free part covers (RadianceCacheMark's LocalSize 8x8).
        constexpr uint32_t kMarkGroupThreads = 64;
        // A Trace workgroup's texels: one TRACE TILE of a probe, an 8x8 square of its octahedral texels, one ray
        // per thread (RadianceCacheTrace's LocalSize 8x8; UE TraceFromProbes over 8x8 probe trace tiles), so the
        // budget's probes fill the GPU instead of leaving one group per probe to walk its res^2 rays in series,
        // and a warp's rays are neighbours in direction (FPS-RC-TRACE).
        constexpr uint32_t kTraceTileSide = 8;
        // FPS-RADIANCE-CACHE-BRDF: a trace tile word holds the probe's slot above bit 12 and its tile index in 6 bits
        // (RadianceCacheTraceTileWord, Common/RadianceCacheState.glslh): at most 2^20 probe slots and 8x8 full-
        // resolution squares a probe.
        constexpr uint32_t kMaxTraceTileProbes      = 1u << 20u;
        constexpr uint32_t kMaxTraceProbeResolution = 64;
        // RadianceCache.LastUsed's words per indirection entry (RC_ENTRY_WORDS): the coverage's and the fallback's
        // stamps, then the entry's readers' BRDF bins (two words, RC_ENTRY_BRDF_BINS).
        constexpr uint32_t kLastUsedEntryWords = 4;
        // RadianceCacheFilter.shader sizes its thread layout for at most RC_FILTER_DEPTH_OUTPUTS (64) depth and
        // RC_FILTER_IRRADIANCE_OUTPUTS (36) irradiance texels a probe (FPS-RC-DIRTY s2).
        static_assert( RadianceCache::kDepthProbeResolution * RadianceCache::kDepthProbeResolution <= 64u );
        static_assert( RadianceCache::kIrradianceProbeResolution * RadianceCache::kIrradianceProbeResolution <=
                       36u );
        // FPS-RC-COST: RadianceCache.DispatchArgs, written by RadianceCacheSelect.shader's last group: Trace's three
        // words, then Filter's.
        constexpr uint64_t kTraceArgsOffset  = 0;
        constexpr uint64_t kFilterArgsOffset = 3u * sizeof( uint32_t );
        // The Filter dispatch's probe axis is x: Vulkan's guaranteed maxComputeWorkGroupCount[0]. (Trace runs its
        // tiles in rows of RC_TRACE_TILE_ROW groups, RadianceCacheSelect.shader.)
        constexpr uint32_t kMaxFilterProbeGroups = 65535;
        // RadianceCacheMark's box key: clamp(base, -1, grid - 1) + 1 in 9 bits an axis, the clipmap in 3 bits
        // under bit 31 (the key never reaches RC_MARK_NONE).
        constexpr uint32_t kMarkKeyMaxGrid     = 511;
        constexpr uint32_t kMarkKeyMaxClipmaps = 7;
        static_assert( RadianceCache::kGridResolution <= kMarkKeyMaxGrid );
        static_assert( RadianceCache::kMaxClipmaps <= kMarkKeyMaxClipmaps );
        // The "[RadianceCache] traced X of budget Y, full update Z" line: once per this many updates of a view.
        constexpr uint32_t kCountsLogFrames = 60;
        // The schedule: the header, the trace list (@p traced probes) and their trace tiles (at most @p traceTiles a
        // probe: every square supersampled and every HALF tile beside them; RadianceCacheTraceTileList).
        constexpr uint32_t ScheduleEntries( const uint32_t traced, const uint32_t traceTiles )
        {
            return kScheduleHeaderWords + traced + traced * traceTiles;
        }

        std::shared_ptr<Image2D> CreateAtlas( const std::string_view tag, const uint32_t side,
                                              const Core::Formats::ImageFormat format )
        {
            const Core::Formats::Image2DSpecification spec{
                 .Tag        = std::string( tag ),
                 .Width      = side,
                 .Height     = side,
                 .Format     = format,
                 .Mips       = 1,
                 .Samples    = 1,
                 .Data       = Core::Formats::EmptyPixelData{},
                 .Usage      = Core::Formats::Image2DUsage::Image2D,
                 .Properties = Core::Formats::Storage | Core::Formats::Sample,
                 .InitialContent = Core::Formats::ImageInitialContent::Zero,
            };
            return Image2D::Create( spec );
        }
    } // namespace

    WorldRadianceCache::WorldRadianceCache()  = default;
    WorldRadianceCache::~WorldRadianceCache() = default;

    Common::BoolResultStr WorldRadianceCache::Initialize()
    {
        const auto shaders = Runtime::ResourceRegistry::GetShaderService();
        for ( uint32_t pass = 0; pass < PassCount; ++pass )
        {
            if ( pass == Select || pass == Trace )
                continue; // a tracer permutation, EnsureTraceProgram
            m_Shaders[pass] = shaders->GetByName( std::string( kRadianceCacheShaderNames[pass] ) );
            if ( !m_Shaders[pass] )
                return Common::MakeFormattedError<bool>( "radiance cache: shader {} not found",
                                                         kRadianceCacheShaderNames[pass] );
            auto pipeline = ComputePipeline::Create(
                 { .Shader = m_Shaders[pass], .DebugName = std::string( kRadianceCacheShaderNames[pass] ) } );
            if ( !pipeline )
                return Common::MakeFormattedError<bool>( "radiance cache: {}: {}", kRadianceCacheShaderNames[pass],
                                                         pipeline.GetError() );
            m_Pipelines[pass] = pipeline.GetValue();
        }
        return BOOLSUCCESS;
    }

    std::vector<Core::CookedProgramVariant> WorldRadianceCache::ProgramVariants()
    {
        std::vector<Core::CookedProgramVariant> variants =
             TracerProgramVariants( kRadianceCacheShaderNames[Select] );
        for ( Core::CookedProgramVariant& variant : TracerProgramVariants( kRadianceCacheShaderNames[Trace] ) )
            variants.push_back( std::move( variant ) );
        return variants;
    }

    Common::BoolResultStr WorldRadianceCache::EnsureTraceProgram( const Pipeline& pipeline )
    {
        if ( m_Shaders[Select] && m_Pipelines[Select] && m_Shaders[Trace] && m_Pipelines[Trace] &&
             pipeline == m_TraceProgramFor )
            return BOOLSUCCESS;
        // Both programs of the permutation or neither: the passes never place under one tracer and trace under
        // another.
        constexpr std::array<Pass, 2>                   kTracerPasses{ Select, Trace };
        std::array<std::shared_ptr<Shader>, 2>          shaders;
        std::array<std::shared_ptr<ComputePipeline>, 2> pipelines;
        for ( size_t i = 0; i < kTracerPasses.size(); ++i )
        {
            const std::string name( kRadianceCacheShaderNames[kTracerPasses[i]] );
            auto              acquired =
                 Runtime::ResourceRegistry::GetShaderService()->AcquireVariant( name, TracerVariant( pipeline ) );
            if ( !acquired )
                return Common::MakeFormattedError<bool>( "radiance cache: shader {} ({}, {}) was refused: {}",
                                                         name, TracerDefine( pipeline.Tracer ),
                                                         HitLightingDefine( pipeline.Hits ), acquired.GetError() );
            shaders[i]   = acquired.ExtractValue();
            auto compute = ComputePipeline::Create(
                 { .Shader    = shaders[i],
                   .DebugName = std::format( "{} ({})", name, TracerDefine( pipeline.Tracer ) ) } );
            if ( !compute )
                return Common::MakeFormattedError<bool>( "radiance cache: {}: {}", name, compute.GetError() );
            pipelines[i] = compute.GetValue();
        }
        for ( size_t i = 0; i < kTracerPasses.size(); ++i )
        {
            m_Shaders[kTracerPasses[i]]   = std::move( shaders[i] );
            m_Pipelines[kTracerPasses[i]] = std::move( pipelines[i] );
        }
        m_TraceProgramFor = pipeline;
        return BOOLSUCCESS;
    }

    Common::BoolResultStr WorldRadianceCache::EnsureResources( const RadianceCache::RadianceCacheInputs& shape )
    {
        if ( m_HasShape && shape == m_Shape )
            return BOOLSUCCESS;
        const uint32_t entries   = RadianceCache::IndirectionEntries( shape );
        const uint32_t maxProbes = RadianceCache::MaxProbes( shape );
        m_Indirection =
             ShaderResources::StorageBuffer::Create( "RadianceCache.Indirection", entries * 4u, 1, true );
        // Two stamps per entry, the coverage's and the fallback's, and its readers' BRDF bins (RadianceCacheStampIndex
        // of Common/RadianceCacheState.glslh).
        m_LastUsed = ShaderResources::StorageBuffer::Create( "RadianceCache.LastUsed",
                                                             entries * kLastUsedEntryWords * 4u, 2, true );
        m_Probes   = ShaderResources::StorageBuffer::Create(
             "RadianceCache.Probes",
             maxProbes * static_cast<uint32_t>( sizeof( RadianceCache::RadianceCacheProbePayload ) ), 3, true );
        m_FreeList =
             // The count, the slots, and the two failed-allocation words (RadianceCacheState.glslh).
             ShaderResources::StorageBuffer::Create( "RadianceCache.FreeList", ( 3u + maxProbes ) * 4u, 4, true );
        // The mark request table: 4096 vec4 slots, its contents undefined until the next registration zeroes it.
        m_MarkRequests = ShaderResources::StorageBuffer::Create(
             "RadianceCache.MarkRequests", static_cast<uint32_t>( kMarkRequestBytes ), 5, true );
        m_MarkRequestsZeroed = false;
        if ( !m_Indirection || !m_LastUsed || !m_Probes || !m_FreeList || !m_MarkRequests )
            return Common::MakeError<bool>( "radiance cache: a state buffer could not be created" );

        const uint32_t probes = shape.ProbeAtlasResolutionInProbes;
        m_RadianceAtlas       = CreateAtlas( "RadianceCache.Radiance", probes * shape.FinalProbeResolution(),
                                             RadianceCache::kRadianceAtlasFormat );
        m_IrradianceAtlas =
             CreateAtlas( "RadianceCache.Irradiance", probes * ( shape.IrradianceProbeResolution + 2u ),
                          RadianceCache::kIrradianceAtlasFormat );
        m_DepthAtlas = CreateAtlas( "RadianceCache.Depth", probes * ( RadianceCache::kDepthProbeResolution + 2u ),
                                    RadianceCache::kDepthAtlasFormat );
        if ( !m_RadianceAtlas || !m_IrradianceAtlas || !m_DepthAtlas )
            return Common::MakeError<bool>( "radiance cache: an atlas could not be created" );
        m_Shape    = shape;
        m_HasShape = true;
        m_Reset    = true;
        m_FilteredParams.reset(); // the new buffers hold no update yet
        return BOOLSUCCESS;
    }

    Common::ResultStr<WorldRadianceCache::GraphResources>
    WorldRadianceCache::RegisterResources( RDG::Builder& graph, const ImportImage& import )
    {
        for ( const auto& [buffer, external, name] :
              { std::tuple{ &m_Indirection, &m_IndirectionImport, "RadianceCache.Indirection" },
                std::tuple{ &m_LastUsed, &m_LastUsedImport, "RadianceCache.LastUsed" },
                std::tuple{ &m_Probes, &m_ProbesImport, "RadianceCache.Probes" },
                std::tuple{ &m_FreeList, &m_FreeListImport, "RadianceCache.FreeList" },
                std::tuple{ &m_MarkRequests, &m_MarkRequestsImport, "RadianceCache.MarkRequests" } } )
            if ( const auto imported = Renderer::ImportBuffer( *buffer, *external ); !imported )
                return Common::MakeFormattedError<GraphResources>( "radiance cache: {}: {}", name,
                                                                   imported.GetError() );
        GraphResources registered;
        registered.Frame.Indirection = graph.RegisterExternal( m_IndirectionImport, "RadianceCache.Indirection" );
        registered.LastUsed          = graph.RegisterExternal( m_LastUsedImport, "RadianceCache.LastUsed" );
        registered.Frame.Probes      = graph.RegisterExternal( m_ProbesImport, "RadianceCache.Probes" );
        registered.FreeList          = graph.RegisterExternal( m_FreeListImport, "RadianceCache.FreeList" );
        registered.Frame.Radiance    = import( m_RadianceAtlas, "RadianceCache.Radiance" );
        registered.Frame.Irradiance  = import( m_IrradianceAtlas, "RadianceCache.Irradiance" );
        registered.Frame.Depth       = import( m_DepthAtlas, "RadianceCache.Depth" );
        registered.Frame.MarkRequests =
             graph.RegisterExternal( m_MarkRequestsImport, "RadianceCache.MarkRequests" );
        // A new table is zeroed (every slot empty) by the first graph that registers it, before any writer or Mark.
        if ( !m_MarkRequestsZeroed )
        {
            graph.QueueBufferClear( registered.Frame.MarkRequests, 0u );
            m_MarkRequestsZeroed = true;
        }
        return Common::MakeSuccess( registered );
    }

    bool WorldRadianceCache::HoldsFilteredUpdate( const RadianceCache::RadianceCacheInputs& shape ) const
    {
        return m_HasShape && shape == m_Shape && m_FilteredParams.has_value() && !m_PendingFilter;
    }

    Common::ResultStr<WorldRadianceCache::GraphResources>
    WorldRadianceCache::AddReadFrame( RDG::Builder& graph, const ImportImage& import,
                                      const RadianceCache::RadianceCacheInputs& shape )
    {
        if ( !HoldsFilteredUpdate( shape ) )
            return Common::MakeError<GraphResources>(
                 "radiance cache: no filtered update of this shape to read before this frame's update" );
        auto registered = RegisterResources( graph, import );
        if ( !registered )
            return registered;
        GraphResources frame = registered.GetValue();
        // The last filtered update's clipmaps: the indirection the readers walk is laid out by them.
        const RadianceCache::RadianceCacheParamsPayload paramsPayload = *m_FilteredParams;
        frame.Frame.Params =
             graph.CreateBuffer( RDG::BufferDesc{ sizeof( paramsPayload ) }, "RadianceCache.Params (read)" );
        graph.QueueBufferUpload( frame.Frame.Params, std::as_bytes( std::span( &paramsPayload, 1 ) ) );
        return Common::MakeSuccess( frame );
    }

    Common::ResultStr<RadianceCacheFrame> WorldRadianceCache::AddUpdatePasses(
         RDG::Builder& graph, const ImportImage& import, const RadianceCache::RadianceCacheInputs& shape,
         const RadianceCacheUpdateInputs& inputs, const GraphResources* registered )
    {
        // Resources registered before a rebuild name the buffers the rebuild just replaced.
        if ( registered != nullptr && !( m_HasShape && shape == m_Shape ) )
            return Common::MakeError<RadianceCacheFrame>(
                 "radiance cache: the resources read this frame were registered under another quality's shape" );
        // The last update's Filter never declared: that graph traced probes it did not filter (the caller's
        // contract, AddFilterPass). Said, and dropped, so the next update starts clean.
        if ( m_PendingFilter )
        {
            m_PendingFilter.reset();
            return Common::MakeError<RadianceCacheFrame>(
                 "radiance cache: the last update's filter was never declared (AddFilterPass)" );
        }
        if ( shape.ProbeResolution == 0 || shape.ProbesPerFrame == 0 )
            return Common::MakeError<RadianceCacheFrame>(
                 "radiance cache: the quality gives no probe resolution or budget" );
        if ( shape.ProbeResolution > kMaxTraceProbeResolution ||
             RadianceCache::MaxProbes( shape ) > kMaxTraceTileProbes )
            return Common::MakeFormattedError<RadianceCacheFrame>(
                 "radiance cache: probe resolution {} or {} probe slots exceed the trace tile word ({}, {})",
                 shape.ProbeResolution, RadianceCache::MaxProbes( shape ), kMaxTraceProbeResolution,
                 kMaxTraceTileProbes );
        if ( shape.GridResolution > kMarkKeyMaxGrid || shape.Clipmaps > kMarkKeyMaxClipmaps )
            return Common::MakeFormattedError<RadianceCacheFrame>(
                 "radiance cache: grid {} x {} clipmaps exceeds the Mark key ({} x {})", shape.GridResolution,
                 shape.Clipmaps, kMarkKeyMaxGrid, kMarkKeyMaxClipmaps );
        if ( std::max( RadianceCache::MaxProbes( shape ), shape.ProbesPerFrame ) > kMaxFilterProbeGroups )
            return Common::MakeFormattedError<RadianceCacheFrame>(
                 "radiance cache: {} probe slots / {} probes per frame exceed the Filter dispatch's {} probe "
                 "groups",
                 RadianceCache::MaxProbes( shape ), shape.ProbesPerFrame, kMaxFilterProbeGroups );
        if ( const auto ensured = EnsureResources( shape ); !ensured )
            return Common::MakeError<RadianceCacheFrame>( ensured.GetError() );
        if ( const std::string_view missing = TracerFrameMissing( inputs.Tracer ); !missing.empty() )
            return Common::MakeFormattedError<RadianceCacheFrame>( "radiance cache: {}", missing );
        // A hit reads the cards first (GIHitRadiance) unless the hardware tracer lights every hit in place.
        const bool readsCards = inputs.Tracer.Pipeline.Hits == HitLighting::SurfaceCache;
        if ( const std::string_view missing = SurfaceCacheFrameMissing( inputs.SurfaceCache );
             readsCards && !missing.empty() )
            return Common::MakeFormattedError<RadianceCacheFrame>( "radiance cache: {}", missing );
        // GI-TEMPORAL2 D4: a probe ray's hit reads its lighting without its own emission (GI_HIT_EXCLUDES_EMISSION,
        // RadianceCacheTrace.shader); the listed emitters reach the probe only through the list's candidates.
        if ( !inputs.Emissive.Valid )
            return Common::MakeError<RadianceCacheFrame>(
                 "radiance cache: the probe hits leave emission to light sampling (GI_HIT_EXCLUDES_EMISSION) and the "
                 "frame built no emissive list (RadianceCacheUpdateInputs::Emissive)" );
        if ( readsCards && !inputs.SurfaceCacheEmissive.IsValid() )
            return Common::MakeError<RadianceCacheFrame>(
                 "radiance cache: a card hit subtracts the cards' emission and the frame gave no surface cache "
                 "Emissive layer (RadianceCacheUpdateInputs::SurfaceCacheEmissive)" );
        // FPS-GI-VOXEL-LIGHT-3: a software hit that reads the cards shadows its directional lights from the voxel
        // lighting (GIHitLighting.glslh GI_HIT_VOXEL_LIGHTING); the Trace pass binds it under the same rule.
        if ( const std::string_view missing = VoxelLightingMissing( inputs.Tracer );
             readsCards && inputs.Tracer.Pipeline.Tracer == Tracer::SoftwareDistanceField && !missing.empty() )
            return Common::MakeFormattedError<RadianceCacheFrame>( "radiance cache: {}", missing );
        if ( const auto traced = EnsureTraceProgram( inputs.Tracer.Pipeline ); !traced )
            return Common::MakeError<RadianceCacheFrame>( traced.GetError() );

        // The registration AddReadFrame made in this graph is of THESE resources only while the shape held
        // (EnsureResources above rebuilt nothing): the caller asked HoldsFilteredUpdate( shape ) first.
        GraphResources registeredHere;
        if ( registered == nullptr )
        {
            auto made = RegisterResources( graph, import );
            if ( !made )
                return Common::MakeError<RadianceCacheFrame>( made.GetError() );
            registeredHere = made.GetValue();
            registered     = &registeredHere;
        }
        const RDG::BufferRef  indirection = registered->Frame.Indirection;
        const RDG::BufferRef  lastUsed    = registered->LastUsed;
        const RDG::BufferRef  probes      = registered->Frame.Probes;
        const RDG::BufferRef  freeList    = registered->FreeList;
        const RDG::TextureRef radiance    = registered->Frame.Radiance;
        const RDG::TextureRef irradiance  = registered->Frame.Irradiance;
        const RDG::TextureRef depth       = registered->Frame.Depth;

        // THE FULL UPDATE (UE r.Lumen.RadianceCache.ForceFullUpdate): the lighting history key (lights and sky)
        // changed significantly since the last one, so every probe this frame uses is traced in it with no
        // history - the cache's cells would otherwise hold the old sun for as many frames as the budget takes to
        // reach them, blended at HistoryWeight after that (a straight-edged patch fading over ~10 s,
        // GRASS-SETTLE). The frame after a reset has no probes to trace yet: it only records the lighting. The
        // probes it does not use this frame keep the old sun until a view reads them: push.LightingFrame drops
        // their history on that trace.
        const bool fullUpdate = !m_Reset && m_LitBy && InvalidatesLightingHistory( *m_LitBy, inputs.Lighting );
        if ( m_Reset || fullUpdate || !m_LitBy )
            m_LitBy = inputs.Lighting;
        const uint32_t traced = fullUpdate ? RadianceCache::MaxProbes( shape ) : shape.ProbesPerFrame;

        const auto clipmaps = RadianceCache::MakeClipmaps( inputs.CameraPosition, shape );
        RadianceCache::RadianceCacheParamsPayload paramsPayload =
             RadianceCache::MakeRadianceCacheParams( clipmaps, shape );
        paramsPayload.Atlas.z = traced; // the Select pass's budget
        const RDG::BufferRef params =
             graph.CreateBuffer( RDG::BufferDesc{ sizeof( paramsPayload ) }, "RadianceCache.Params" );
        graph.QueueBufferUpload( params, std::as_bytes( std::span( &paramsPayload, 1 ) ) );
        const RDG::BufferRef frame = inputs.GIFrame;
        // The extra readers' points (std430: a uvec4 header, then one vec4 per point; one zero vec4 when none, a
        // storage block is never empty).
        std::vector<glm::vec4> markPoints( 1u + std::max<size_t>( inputs.MarkPoints.size(), 1u ),
                                           glm::vec4( 0.0f ) );
        const auto             markCount = static_cast<uint32_t>( inputs.MarkPoints.size() );
        std::memcpy( markPoints.data(), &markCount, sizeof( markCount ) );
        for ( size_t i = 0; i < inputs.MarkPoints.size(); ++i )
            markPoints[1u + i] = glm::vec4( inputs.MarkPoints[i], 1.0f );
        const RDG::BufferRef markPointsBuffer = graph.CreateBuffer(
             RDG::BufferDesc{ markPoints.size() * sizeof( glm::vec4 ) }, "RadianceCache.MarkPoints" );
        graph.QueueBufferUpload( markPointsBuffer, std::as_bytes( std::span( markPoints ) ) );
        // Trace: one group per trace tile, 8x8 rays (RadianceCacheSelect.shader). A probe lists at most its full-
        // resolution squares and its HALF tiles (one ray per 2x2 texels) beside them.
        const uint32_t       squaresPerSide    = DivideRoundUp( shape.ProbeResolution, kTraceTileSide );
        const uint32_t       halvesPerSide     =
             DivideRoundUp( DivideRoundUp( shape.ProbeResolution, 2u ), kTraceTileSide );
        const uint32_t       traceTiles        = squaresPerSide * squaresPerSide + halvesPerSide * halvesPerSide;
        const RDG::BufferRef schedule          = graph.CreateBuffer(
             RDG::BufferDesc{ ScheduleEntries( traced, traceTiles ) * 4ull }, "RadianceCache.Schedule" );
        graph.QueueStaticBufferUpload( schedule, std::as_bytes( std::span( kScheduleHeaderZero ) ) );
        // This frame's update in counts (RadianceCacheSelect.shader writes every word), read back for the profile.
        const RDG::BufferRef updateCounts = graph.CreateBuffer(
             RDG::BufferDesc{ RadianceCacheUpdateCounts::kWords * 4ull }, "RadianceCache.UpdateCounts" );
        // FPS-RC-COST: Trace's and Filter's indirect arguments, written by Select's last group from the lists it made
        // (RadianceCacheSelect.shader): a frame listing fewer probes than the budget (the refresh gate, a full
        // update's MaxProbes) launches no group past them, and a probe only the tiles of the levels it traces.
        const RDG::BufferRef dispatchArgs =
             graph.CreateBuffer( RDG::BufferDesc{ 6u * sizeof( uint32_t ) }, "RadianceCache.DispatchArgs" );

        ShaderPush::RadianceCachePush push;
        push.FrameIndex = ++m_FrameIndex; // the cache's clock: stamps, ages, parity
        push.NoiseIndex = inputs.NoiseIndex; // every trace seed (FrameDeterminism.hpp)
        push.Reset      = m_Reset ? 1u : 0u;
        push.MaxProbes  = RadianceCache::MaxProbes( shape );
        push.Width      = inputs.Extent.x;
        push.Height     = inputs.Extent.y;
        // Every probe last traced before the full update - this frame's and the ones it did not use, traced when
        // a view next reads them - is traced again without history (RadianceCacheTrace's "fresh").
        if ( fullUpdate )
            m_LightingFrame = push.FrameIndex;
        push.LightingFrame = m_LightingFrame;
        push.MarkFallback  = inputs.MarkRadianceFallback ? 1u : 0u;
        push.UnusedFrames     = RadianceCache::kProbeUnusedFramesBeforeFree;
        push.HistoryWeight    = RadianceCache::kHistoryWeight;
        push.DirtyHistory     = RadianceCache::kDirtyHistoryWeight;
        push.RefreshMinFrames = RadianceCache::kProbeRefreshMinFrames;
        push.RefreshBudget    = fullUpdate ? traced
                                           : std::max( 1u, shape.ProbesPerFrame / RadianceCache::kRefreshBudgetDivisor );
        // The Trace pass's candidates (DeclarePass zeroes them in the passes that sample no light).
        push.EmissiveCounts        = inputs.Emissive.StaticParams();
        push.EmissiveDynamicCounts = inputs.Emissive.DynamicParams();
        m_Reset            = false;

        const uint32_t   grid      = shape.GridResolution;
        const uint32_t   clipCount = shape.Clipmaps;
        const glm::uvec3 entryGroups( DivideRoundUp( grid * clipCount, 4u ), DivideRoundUp( grid, 4u ),
                                      DivideRoundUp( grid, 4u ) );
        // Mark: the pixels' 8x8 groups of 2x2 blocks (RadianceCacheMark's pixelRows, at least one row), then the rows
        // of its free part, one thread per probe slot.
        const uint32_t markColumns   = std::max( 1u, DivideRoundUp( DivideRoundUp( inputs.Extent.x, 2u ), 8u ) );
        const uint32_t markPixelRows = std::max( 1u, DivideRoundUp( DivideRoundUp( inputs.Extent.y, 2u ), 8u ) );
        const uint32_t markFreeRows  = DivideRoundUp( DivideRoundUp( push.MaxProbes, kMarkGroupThreads ), markColumns );
        // ... then the rows of the request table, one thread per slot (RadianceCacheMarkRequests.hpp).
        const uint32_t markRequestRows =
             DivideRoundUp( DivideRoundUp( kMarkRequestSlots, kMarkGroupThreads ), markColumns );
        push.MarkRequestRows = markRequestRows; // kMarkRequestRowsPush
        UpdateDeclaration update;
        update.Groups = {
             glm::uvec3( markColumns, markPixelRows + markFreeRows + markRequestRows, 1u ), entryGroups,
             // Select: one thread per probe slot (LocalSize 64). Trace and Filter dispatch indirect from Select's
             // arguments; these are their budget's bound.
             glm::uvec3( DivideRoundUp( push.MaxProbes, 64u ), 1u, 1u ), glm::uvec3( traceTiles, traced, 1u ),
             glm::uvec3( traced, 1u, 1u ) };
        update.Frame        = RadianceCacheFrame{ .Params      = params,
                                                  .Indirection = indirection,
                                                  .Probes      = probes,
                                                  .Irradiance  = irradiance,
                                                  .Depth       = depth,
                                                  .Radiance    = radiance,
                                                  .MarkRequests = registered->Frame.MarkRequests };
        update.LastUsed     = lastUsed;
        update.FreeList     = freeList;
        update.Schedule     = schedule;
        update.UpdateCounts = updateCounts;
        update.DispatchArgs = dispatchArgs;
        update.MarkPoints   = markPointsBuffer;
        update.GIFrame      = frame;
        static_assert( sizeof( push ) == kPushBytes, "RadianceCachePush (Common/RadianceCacheState.glslh) changed" );
        std::memcpy( update.Push.data(), &push, sizeof( push ) );
        update.FrameIndex = push.FrameIndex;
        update.FullUpdate = fullUpdate;
        update.ParamsPayload = paramsPayload;
        // Mark .. Trace now; Filter by AddFilterPass, after the async work the view declares beside it.
        for ( uint32_t pass = Mark; pass < Filter; ++pass )
            DeclarePass( graph, static_cast<Pass>( pass ), update, &inputs );
        m_PendingFilter = update;
        return Common::MakeSuccess( update.Frame );
    }

    Common::BoolResultStr WorldRadianceCache::AddFilterPass( RDG::Builder& graph )
    {
        if ( !m_PendingFilter )
            return Common::MakeError<bool>( "radiance cache: no update is waiting for its filter in this graph" );
        const UpdateDeclaration update = *m_PendingFilter;
        m_PendingFilter.reset();
        DeclarePass( graph, Filter, update, nullptr );
        m_FilteredParams = update.ParamsPayload;

        m_UpdateCounts.AddFrame( graph, update.FrameIndex, update.UpdateCounts );
        // GPU-TURN-4: does the budget hold on a camera turn - the newest read-back frame's traced / budget, and
        // how many of the last kCountsLogFrames updates were full updates (each traces every used probe).
        if ( update.FullUpdate )
            ++m_FullUpdatesInWindow;
        if ( update.FrameIndex % kCountsLogFrames == 0u )
        {
            const RadianceCacheUpdateCounts& counts   = m_UpdateCounts.Last();
            const char* const                readBack = counts.Valid ? "" : ", none read back yet";
            uint32_t                         fallbackNew = 0;
            for ( const uint32_t n : counts.FallbackByClipmap )
                fallbackNew += n;
            LOG_INFO(
                 "[RadianceCache] traced {} of budget {}, full update {} (full updates of the last {} updates; "
                 "traced / budget of the newest frame read back{}); due: new {} + fallback {}, lights changed {}, "
                 "aged {} (refresh cap {}), stamped {}",
                 counts.Traced, counts.Budget, m_FullUpdatesInWindow, kCountsLogFrames, readBack, counts.NeverTraced,
                 fallbackNew, counts.LightsChanged, counts.Aged,
                 std::max( 1u, counts.Budget / RadianceCache::kRefreshBudgetDivisor ), counts.Stamped );
            m_FullUpdatesInWindow = 0;
        }

        return BOOLSUCCESS;
    }

    void WorldRadianceCache::DeclarePass( RDG::Builder& graph, const Pass pass, const UpdateDeclaration& update,
                                          const RadianceCacheUpdateInputs* const inputs )
    {
        constexpr std::array<std::string_view, PassCount> kPassNames{
             "RadianceCache: Mark", "RadianceCache: Allocate", "RadianceCache: Select", "RadianceCache: Trace",
             "RadianceCache: Filter" };

        constexpr RDG::Access kRW = RDG::Access::StorageWrite;
        constexpr RDG::Access kR  = RDG::Access::StorageRead;
        constexpr RDG::Access kS  = RDG::Access::SampledCompute;
        // ASYNC COMPUTE (UE Lumen radiance cache on the async pipe): the five nodes read and write graph
        // resources only (the cache's imports, the G-buffer depth / normal, the light uploads, the tracer, the
        // surface cache); the graph forks after their last graphics writer and joins at the first graphics reader
        // of the cache.
        const RDG::PassFlags  kAsyncPass = RDG::PassFlags::Compute | RDG::PassFlags::AsyncCompute;
        const auto            all = RDG::SubresourceRange::All();
        // A hit reads the cards first (GIHitRadiance) unless the hardware tracer lights every hit in place.
        const bool readsCards = inputs != nullptr && inputs->Tracer.Pipeline.Hits == HitLighting::SurfaceCache;
        // FPS-GI-VOXEL-LIGHT-3: a software tracer's hits take their directional shadow from the global field's voxel
        // lighting (RadianceCacheTrace.shader GI_VOXEL_LIGHTING_BINDING; GIHitLighting.glslh declares it only there).
        const bool readsVoxelLighting =
             readsCards && inputs->Tracer.Pipeline.Tracer == Tracer::SoftwareDistanceField;
        const RDG::BufferRef  params       = update.Frame.Params;
        const RDG::BufferRef  indirection  = update.Frame.Indirection;
        const RDG::BufferRef  probes       = update.Frame.Probes;
        const RDG::TextureRef irradiance   = update.Frame.Irradiance;
        const RDG::TextureRef depth        = update.Frame.Depth;
        const RDG::TextureRef radiance     = update.Frame.Radiance;
        const RDG::BufferRef  lastUsed     = update.LastUsed;
        const RDG::BufferRef  freeList     = update.FreeList;
        const RDG::BufferRef  schedule     = update.Schedule;
        const RDG::BufferRef  updateCounts = update.UpdateCounts;
        const RDG::BufferRef  dispatchArgs = update.DispatchArgs;
        const RDG::BufferRef  markPoints   = update.MarkPoints;
        const RDG::BufferRef  frame        = update.GIFrame;
        ShaderPush::RadianceCachePush     push;
        std::memcpy( &push, update.Push.data(), sizeof( push ) );
        if ( pass != Trace )
        {
            push.EmissiveCounts        = glm::uvec4( 0u );
            push.EmissiveDynamicCounts = glm::uvec4( 0u );
        }
        {
            ComputePipeline* const pipeline = m_Pipelines[pass].get();
            const glm::uvec3       count    = update.Groups[pass];
            graph.AddPass(
                 kPassNames[pass], kAsyncPass,
                 [&]( RDG::PassBuilder& builder )
                 {
                     auto block = builder.Bindings( m_Layouts[pass].Get( m_Shaders[pass] ),
                                                    Renderer::GetPipelineRouteFill( *pipeline ) );
                     block.Storage( WorldRadianceCacheShaderParameters::RadianceCacheParamsUB, params, kR )
                          .Storage( WorldRadianceCacheShaderParameters::RadianceCacheIndirectionUB, indirection,
                                    kRW )
                          .Storage( WorldRadianceCacheShaderParameters::RadianceCacheLastUsedUB, lastUsed, kRW )
                          .Storage( WorldRadianceCacheShaderParameters::RadianceCacheProbesUB, probes, kRW )
                          .Storage( WorldRadianceCacheShaderParameters::RadianceCacheFreeListUB, freeList, kRW )
                          .Storage( WorldRadianceCacheShaderParameters::RadianceCacheScheduleUB, schedule, kRW )
                          .PushConstants<ShaderPush::RadianceCachePush>();
                     if ( pass == Select )
                         block.Storage( WorldRadianceCacheShaderParameters::RadianceCacheUpdateCountsUB, updateCounts,
                                        kRW )
                              .Storage( WorldRadianceCacheShaderParameters::RadianceCacheDispatchArgsUB, dispatchArgs,
                                        kRW );
                     if ( pass != Filter )
                         block.Storage( WorldRadianceCacheShaderParameters::GIFrameUB, frame, kR );
                     if ( pass == Trace || pass == Filter )
                         builder.Read( dispatchArgs, RDG::Access::IndirectArgs );
                     if ( pass == Mark )
                         block.Texture( WorldRadianceCacheShaderParameters::GBufferDepthTexture,
                                        inputs->GBufferDepth, kS, all )
                              .Sampler( WorldRadianceCacheShaderParameters::PointClampSampler,
                                        RDG::SamplerDesc::PointClamp() )
                              .Texture( WorldRadianceCacheShaderParameters::GBufferBTexture, inputs->GBufferB, kS,
                                        all )
                              .Sampler( WorldRadianceCacheShaderParameters::PointClampSampler,
                                        RDG::SamplerDesc::PointClamp() )
                              .Storage( WorldRadianceCacheShaderParameters::RadianceCacheMarkPointsUB,
                                        markPoints, kR )
                              // Read, stamped and cleared: the requests the off-screen readers wrote.
                              .Storage( WorldRadianceCacheShaderParameters::RadianceCacheMarkRequestsUB,
                                        update.Frame.MarkRequests, kRW );
                     if ( pass == Allocate || pass == Trace )
                         block.Storage( WorldRadianceCacheShaderParameters::PointLightsUB, inputs->PointLights, kR )
                              .Storage( WorldRadianceCacheShaderParameters::SpotLightsUB, inputs->SpotLights, kR )
                              .Storage( WorldRadianceCacheShaderParameters::LightGridParamsUB,
                                        inputs->WorldGridParams, kR )
                              .Storage( WorldRadianceCacheShaderParameters::LightGridWorldCellsUB,
                                        inputs->WorldGridCells, kR );
                     // A probe ray's hit is lit through Mesh/LightSources.glslh: the lights' function tiles are
                     // sampled bindless from the atlas (UE: LightFunctionAtlas in the pass's parameters).
                     if ( pass == Trace )
                         block.BindlessRead( inputs->LightFunctionAtlas, kS );
                     // Select's placement lights no hit (GI_HIT_LIGHTING_NONE): the tracer's reads without the
                     // point-clamped state, which it does not declare.
                     if ( pass == Select )
                         DeclareTracerReads( block, inputs->Tracer, kS, TracerPointClamp::Skip );
                     if ( pass == Trace )
                     {
                         DeclareTracerReads( block, inputs->Tracer );
                         if ( readsCards )
                         {
                             DeclareSurfaceCacheReads( block, inputs->SurfaceCache );
                             block.Texture( WorldRadianceCacheShaderParameters::SurfaceCacheEmissiveTexture,
                                            inputs->SurfaceCacheEmissive, kS, all );
                         }
                         const RayTracing::EmissiveLightsFrame& emissive = inputs->Emissive;
                         block.Storage( WorldRadianceCacheShaderParameters::EmissiveSegmentsUB,
                                        emissive.Static.Segments, kR )
                              .Storage( WorldRadianceCacheShaderParameters::EmissiveLookupUB, emissive.Lookup, kR )
                              .Storage( WorldRadianceCacheShaderParameters::EmissiveTrianglesUB,
                                        emissive.Static.Triangles, kR )
                              .Storage( WorldRadianceCacheShaderParameters::EmissivePowerUB, emissive.Static.Power,
                                        kR )
                              .Storage( WorldRadianceCacheShaderParameters::EmissiveDynamicSegmentsUB,
                                        emissive.Dynamic.Segments, kR )
                              .Storage( WorldRadianceCacheShaderParameters::EmissiveDynamicTrianglesUB,
                                        emissive.Dynamic.Triangles, kR )
                              .Storage( WorldRadianceCacheShaderParameters::EmissiveDynamicPowerUB,
                                        emissive.Dynamic.Power, kR )
                              .Storage( WorldRadianceCacheShaderParameters::EmissiveGridUB, emissive.Grid, kR );
                         if ( readsVoxelLighting )
                             DeclareVoxelLightingReads( block, inputs->Tracer, kS );
                         block.Texture( WorldRadianceCacheShaderParameters::EnvironmentSpecularTexture,
                                        inputs->EnvSpecular, kS, all )
                              .Sampler( WorldRadianceCacheShaderParameters::LinearClampSampler,
                                        RDG::SamplerDesc::LinearClamp() )
                              .Texture( WorldRadianceCacheShaderParameters::GBufferDepthTexture,
                                        inputs->GBufferDepth, kS, all )
                              .Sampler( WorldRadianceCacheShaderParameters::PointClampSampler,
                                        RDG::SamplerDesc::PointClamp() )
                              .Texture( WorldRadianceCacheShaderParameters::GBufferATexture, inputs->GBufferA, kS,
                                        all )
                              .Texture( WorldRadianceCacheShaderParameters::GBufferEmissiveTexture,
                                        inputs->GBufferEmissive, kS, all )
                              .Texture( WorldRadianceCacheShaderParameters::GBufferShadingWordTexture,
                                        inputs->GBufferShadingWord, kS, all )
                              .Texture( WorldRadianceCacheShaderParameters::RadianceCacheIrradianceTexture,
                                        irradiance, kS, all )
                              .Texture( WorldRadianceCacheShaderParameters::RadianceCacheDepthTexture, depth, kS,
                                        all )
                              .Storage( WorldRadianceCacheShaderParameters::RadianceCacheRadianceTexture, radiance,
                                        kRW );
                     }
                     if ( pass == Filter )
                         block.Storage( WorldRadianceCacheShaderParameters::RadianceCacheRadianceTexture, radiance,
                                        kRW )
                              .Storage( WorldRadianceCacheShaderParameters::RadianceCacheIrradianceOutTexture,
                                        irradiance, kRW )
                              .Storage( WorldRadianceCacheShaderParameters::RadianceCacheDepthOutTexture, depth,
                                        kRW );
                 },
                 [pipeline, push, count, pass, dispatchArgs]( RDG::PassContext& context ) -> Common::BoolResultStr
                 {
                     RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                     bindings.PushConstants( push );
                     if ( pass == Trace )
                         return Renderer::DispatchComputeIndirect( bindings, *pipeline, dispatchArgs,
                                                                   kTraceArgsOffset );
                     if ( pass == Filter )
                         return Renderer::DispatchComputeIndirect( bindings, *pipeline, dispatchArgs,
                                                                   kFilterArgsOffset );
                     return Renderer::DispatchCompute( bindings, *pipeline, count.x, count.y, count.z );
                 } );
        }

    }


    void RadianceCacheUpdateCountsReadback::AddFrame( RDG::Builder& graph, const uint64_t frameIndex,
                                                      const RDG::BufferRef counts )
    {
        const uint32_t slots = std::max( 1u, EngineContext::GetInstance().GetMaxFramesInFlight() );
        if ( m_Slots.size() != slots )
        {
            m_Slots.clear();
            m_Slots.resize( slots );
        }
        RDG::ExternalBuffer& slot = m_Slots[static_cast<std::size_t>( frameIndex % slots )];
        // The words this slot was handed slots-in-flight frames ago: its fence has passed.
        if ( slot.Physical )
        {
            const std::span<const std::byte> bytes = slot.Physical->ReadForHost();
            std::array<uint32_t, RadianceCacheUpdateCounts::kWords> words{};
            if ( bytes.size() >= sizeof( words ) )
            {
                std::memcpy( words.data(), bytes.data(), sizeof( words ) );
                // RC_COUNT_* of Common/RadianceCacheState.glslh, in order.
                m_Last.Stamped       = words[0];
                m_Last.NeverTraced   = words[1];
                m_Last.Traced        = words[2];
                m_Last.Budget        = words[3];
                m_Last.Allocated     = words[4];
                m_Last.Failed        = words[5];
                m_Last.FreedStale    = words[6];
                m_Last.FreedUnused   = words[7];
                m_Last.FreedPressure = words[8];
                m_Last.Pressed       = words[9];
                m_Last.Live          = words[10];
                m_Last.MaxProbes     = words[11];
                for ( uint32_t clipmap = 0; clipmap < RadianceCache::kMaxClipmaps; ++clipmap )
                {
                    m_Last.NeverTracedByClipmap[clipmap] = words[12u + clipmap];
                    m_Last.FallbackByClipmap[clipmap]    = words[12u + RadianceCache::kMaxClipmaps + clipmap];
                }
                m_Last.LightsChanged = words[12u + 2u * RadianceCache::kMaxClipmaps];
                m_Last.Aged          = words[13u + 2u * RadianceCache::kMaxClipmaps];
                m_Last.Valid         = true;
            }
        }
        slot = RDG::ExternalBuffer{};
        graph.Extract( counts, slot, RDG::Access::HostRead );
    }
} // namespace Desert::Graphic::GlobalIllumination

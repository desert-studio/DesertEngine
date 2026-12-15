#include <Engine/Graphic/Systems/RayTracing/RayTracingSceneRenderer.hpp>

#include <Common/Core/Profiler.hpp>

#include <Engine/Generated/ShaderPushConstants.gen.hpp>
#include <Engine/Core/FrameManager.hpp>
#include <Engine/Geometry/StaticMesh.hpp>
#include <Engine/Graphic/GpuDriven/GpuScene.hpp>
#include <Engine/Graphic/Rhi/Rhi.hpp>
#include <Engine/Graphic/FrameGraphRefs.hpp>
#include <Engine/Graphic/Pipeline.hpp>
#include <Engine/Graphic/RDG/RDGPassBindings.hpp>
#include <Engine/Graphic/Renderer.hpp>
#include <Engine/Graphic/ShaderBindingLayoutCache.hpp>
#include <Engine/Graphic/Render/RayTracingMeshInput.hpp>
#include <Engine/Graphic/Systems/RayTracing/RayTracingGather.hpp>
#include <Engine/Graphic/Systems/Scene/Mesh/MeshRenderer.hpp>
#include <Engine/Runtime/ResourceRegistry.hpp>

#include <algorithm>
#include <array>
#include <format>
#include <iterator>
#include <unordered_set>
#include <Engine/Runtime/Services/Shader/ShaderService.hpp>

namespace Desert::Graphic::RayTracing
{
    RayTracingGeometryVariants::BuildFn MakeVariantBuild()
    {
        return []( Mesh& mesh, const RayTracingSubmeshMasks& masks,
                   std::span<const RayTracingSegmentOpacityMicromap> micromaps )
                    -> Common::ResultStr<std::shared_ptr<RayTracingGeometryResource>>
        {
            RayTracingMeshInput input = DescribeStaticMeshBlas( mesh, masks );
            input.Micromaps.assign( micromaps.begin(), micromaps.end() );
            return Renderer::GetInstance().Rhi().BuildStaticRayTracingGeometry( input );
        };
    }

    namespace
    {
        constexpr uint32_t kGpuInstanceRowsGroupSize = 64; // the program's LocalSize
        // GRASS-ROWS-TLAS: RayTracingGpuInstances' Levels word - bits [0, kLevelBits) the producer's traced
        // levels, then the record stride between its levels (at most kMaxStride), bit 31 the ids bit.
        constexpr uint32_t kLevelBits = 16u;
        constexpr uint32_t kMaxStride = 0x7FFFu;

        // RayTracingGpuInstances.shader's buffers: bound through these members, checked against the shader's
        // reflected layout when the program is created. DEFORM-RT-TRAMPLE: the view's deformation field
        // (FrameGraphRefs.hpp DeformationFieldReads) as the grass rows read it, point-sampled (texelFetch).
        struct GpuInstanceRowsShaderParameters
        {
            DESERT_SHADER_PARAMETER( StorageBuffer, Transforms );
            DESERT_SHADER_PARAMETER( StorageBuffer, Args );
            DESERT_SHADER_PARAMETER( StorageBuffer, TlasRows );
            DESERT_SHADER_PARAMETER( StorageBuffer, Ids );
            DESERT_SHADER_PARAMETER( Texture, DeformHeight0 );
            DESERT_SHADER_PARAMETER( Texture, DeformHeight1 );
            DESERT_SHADER_PARAMETER( Texture, DeformDetail0 );
            DESERT_SHADER_PARAMETER( Texture, DeformDetail1 );
            DESERT_SHADER_PARAMETER( StorageBuffer, DeformationParams );
            DESERT_SHADER_PARAMETER( Sampler, DeformationFieldSampler );
            static constexpr std::array kAll{
                 RDG::Erase( Transforms ),        RDG::Erase( Args ),
                 RDG::Erase( TlasRows ),          RDG::Erase( Ids ),
                 RDG::Erase( DeformHeight0 ),     RDG::Erase( DeformHeight1 ),
                 RDG::Erase( DeformDetail0 ),     RDG::Erase( DeformDetail1 ),
                 RDG::Erase( DeformationParams ), RDG::Erase( DeformationFieldSampler ) };
        };

        class GpuInstanceRows final : public RayTracingGpuInstanceRows
        {
        public:
            Common::BoolResultStr Prepare( std::span<const RayTracingGpuInstanceSource> sources,
                                           std::span<const RayTracingPrimitive>         primitives,
                                           const DeformationFieldReads&                 field,
                                           RayTracingInstanceList&                      list ) override
            {
                m_Sources.clear();
                m_Rows  = 0;
                m_Key   = 14695981039346656037ull;
                m_Field = field;
                if ( sources.empty() )
                    return BOOLSUCCESS;
                if ( !m_Program )
                {
                    const auto shader = Runtime::ResourceRegistry::GetShaderService()->GetByName( kProgramName );
                    if ( !shader )
                        return Common::MakeError( std::format( "missing shader '{}'", kProgramName ) );
                    const auto made = ComputePipeline::Create( { .Shader = shader, .DebugName = kProgramName } );
                    if ( !made )
                        return Common::MakeError( made.GetError() );
                    if ( auto checked = m_Layout.Validate( shader, GpuInstanceRowsShaderParameters::kAll ); !checked )
                        return Common::MakeError( checked.GetError() );
                    m_Program = made.GetValue();
                }
                const auto skip = [&list]( RayTracingSkip reason )
                { ++list.Skipped[static_cast<std::size_t>( reason )]; };
                // GRASS-ROWS-TLAS (UE: the instances the GPU kept are the TLAS's, never the raster's capacity): the
                // sources of one producer (one Refs, consecutive) share its Rows from one RowBase - a level's drawn
                // instances packed after those of the producer's traced levels before it, the rows past all of them
                // made inactive by its lowest traced level (the lead). Levels: bits 0-15 the producer's traced
                // levels (its kept sources'), 16-30 the record stride between levels, 31 the ids bit.
                const GpuInstanceRefs* producer     = nullptr;
                uint32_t               producerBase = 0u;
                uint32_t               producers    = 0u;
                const auto             levelOf      = []( const ShaderPush::RayTracingGpuInstances& push )
                { return push.Record / ( ( push.Levels >> kLevelBits ) & kMaxStride ); };
                for ( const RayTracingGpuInstanceSource& source : sources )
                {
                    const RayTracingPrimitive& primitive = primitives[source.Primitive];
                    if ( primitive.Geometry == nullptr )
                    {
                        skip( RayTracingSkip::NoGeometry );
                        continue;
                    }
                    if ( primitive.FirstSegmentRecord > kMaxSegmentRecord )
                    {
                        skip( RayTracingSkip::SegmentRecordOutOfRange );
                        continue;
                    }
                    // A producer with no room this frame generated nothing: no row to trace.
                    if ( source.Refs == nullptr || source.Rows == 0 )
                        continue;
                    if ( source.RecordStride == 0u || source.RecordStride > kMaxStride ||
                         source.Record / source.RecordStride >= kLevelBits )
                        return Common::MakeError(
                             std::format( "a GPU-instanced source's record {} at stride {} names no level of {}",
                                          source.Record, source.RecordStride, kLevelBits ) );
                    if ( source.Refs != producer )
                    {
                        producer     = source.Refs;
                        producerBase = m_Rows;
                        ++producers;
                        m_Rows += source.Rows;
                        list.InstancesByKind[static_cast<std::size_t>( RayTracingPrimitiveKind::GpuInstanced )] +=
                             source.Rows;
                    }
                    else if ( source.Rows != m_Sources.back().Push.Rows )
                        return Common::MakeError( std::format(
                             "a GPU-instanced producer's levels name {} and {} shared rows: one range has one size",
                             m_Sources.back().Push.Rows, source.Rows ) );
                    const uint64_t address =
                         static_cast<const RayTracingGeometryResource*>( primitive.Geometry )->GetDeviceAddress();
                    const auto mask =
                         static_cast<uint32_t>( kMaskOpaque | ( primitive.CastShadows ? kMaskShadowCaster : 0u ) );
                    ShaderPush::RayTracingGpuInstances push;
                    push.RowBase      = producerBase;
                    push.Rows         = source.Rows;
                    push.Record       = source.Record;
                    push.Levels       = source.RecordStride << kLevelBits;
                    push.IndexAndMask = kNoGpuSceneRow | ( mask << 24u );
                    push.SbtAndFlags  = primitive.FirstSegmentRecord & kMaxSegmentRecord;
                    push.AddressLo    = static_cast<uint32_t>( address );
                    push.AddressHi    = static_cast<uint32_t>( address >> 32u );
                    if ( source.Refs->Ids.IsValid() )
                        push.Levels |= 1u << 31u;
                    push.ArgsWord = static_cast<uint32_t>( source.Refs->ArgsOffset / 4u );
                    if ( source.PressedPrimitive != kNoPressedPrimitive )
                        if ( Common::BoolResultStr pressed = PressOf( source, primitive, primitives, field, push );
                             !pressed )
                            return pressed;
                    m_Sources.push_back( { *source.Refs, push, producers } );
                    for ( const uint64_t value : { address, uint64_t{ source.Rows }, uint64_t{ push.Record },
                                                   uint64_t{ push.IndexAndMask }, uint64_t{ push.SbtAndFlags },
                                                   uint64_t{ push.ArgsWord } } )
                        m_Key = ( m_Key ^ value ) * 1099511628211ull;
                    // DEFORM-RT-TRAMPLE: the pressed BLASes the rows may trace. The trample box is not keyed: a row
                    // that swaps BLAS or transform (a new press inside or outside the old box) is an instance update,
                    // which a TLAS refit takes (same instance count), so walking through grass never rebuilds.
                    for ( uint32_t k = 0; k < push.PressSteps; ++k )
                        m_Key = ( m_Key ^ ( uint64_t{ push.PressHi[k] } << 32u | push.PressLo[k] ) ) *
                                1099511628211ull;
                    if ( push.PressSteps > 0u )
                        for ( const uint64_t value :
                              { uint64_t{ push.PressSteps }, uint64_t{ push.PressSbtStride } } )
                            m_Key = ( m_Key ^ value ) * 1099511628211ull;
                }
                // Every source of a producer names the producer's traced levels. Each runs all the producer's
                // rows: the GPU packs every level by its counts, the lead also makes the tail past them inactive.
                for ( std::size_t first = 0; first < m_Sources.size(); )
                {
                    std::size_t end    = first;
                    uint32_t    traced = 0u;
                    for ( ; end < m_Sources.size() && m_Sources[end].Producer == m_Sources[first].Producer; ++end )
                        traced |= 1u << levelOf( m_Sources[end].Push );
                    for ( std::size_t k = first; k < end; ++k )
                        m_Sources[k].Push.Levels |= traced;
                    m_Key = ( m_Key ^ traced ) * 1099511628211ull;
                    first = end;
                }
                return BOOLSUCCESS;
            }

            uint32_t GetRows() const override
            {
                return m_Rows;
            }
            uint64_t GetKey() const override
            {
                return m_Key;
            }

            Common::BoolResultStr AddPass( RDG::Builder& graph, const RDG::BufferRef instances,
                                           const uint32_t firstRow ) override
            {
                std::vector<Source> sources = m_Sources;
                for ( Source& source : sources )
                    source.Push.RowBase += firstRow;
                graph.AddPass(
                     kGpuInstancesPassName, RDG::PassFlags::Compute,
                     [this, &sources, instances]( RDG::PassBuilder& pass )
                     {
                         const auto& layout = m_Layout.Get( m_Program->GetSpecification().Shader );
                         for ( const Source& source : sources )
                         {
                             // GRASS-VIEW-LAW-1: a source without ids binds its Transforms as the Ids stand-in.
                             RDG::BufferRef ids = source.Refs.Instances;
                             if ( source.Refs.Ids.IsValid() )
                                 ids = source.Refs.Ids;
                             pass.Bindings( layout, Renderer::GetPipelineRouteFill( *m_Program ) )
                                  .Storage( GpuInstanceRowsShaderParameters::Transforms, source.Refs.Instances,
                                            RDG::Access::StorageRead )
                                  .Storage( GpuInstanceRowsShaderParameters::Args, source.Refs.Args,
                                            RDG::Access::StorageRead )
                                  .Storage( GpuInstanceRowsShaderParameters::TlasRows, instances,
                                            RDG::Access::StorageWrite )
                                  .Storage( GpuInstanceRowsShaderParameters::Ids, ids, RDG::Access::StorageRead )
                                  .Texture( GpuInstanceRowsShaderParameters::DeformHeight0, m_Field.Height[0],
                                            RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                                  .Texture( GpuInstanceRowsShaderParameters::DeformHeight1, m_Field.Height[1],
                                            RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                                  .Texture( GpuInstanceRowsShaderParameters::DeformDetail0, m_Field.Detail[0],
                                            RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                                  .Texture( GpuInstanceRowsShaderParameters::DeformDetail1, m_Field.Detail[1],
                                            RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                                  .Storage( GpuInstanceRowsShaderParameters::DeformationParams, m_Field.Params,
                                            RDG::Access::StorageRead )
                                  .Sampler( GpuInstanceRowsShaderParameters::DeformationFieldSampler,
                                            RDG::SamplerDesc::PointClamp() )
                                  .PushConstants<ShaderPush::RayTracingGpuInstances>();
                         }
                     },
                     [program = m_Program, sources]( RDG::PassContext& context ) -> Common::BoolResultStr
                     {
                         auto& renderer = Renderer::GetInstance();
                         for ( uint32_t i = 0; i < sources.size(); ++i )
                         {
                             RDG::PassBindings bindings( context, context.GetBindingBlock( i ) );
                             bindings.PushConstants( sources[i].Push );
                             const uint32_t groups = ( sources[i].Push.Rows + kGpuInstanceRowsGroupSize - 1 ) /
                                                     kGpuInstanceRowsGroupSize;
                             if ( auto dispatched = renderer.DispatchCompute( bindings, *program, groups, 1, 1 );
                                  !dispatched )
                                 return dispatched;
                         }
                         return BOOLSUCCESS;
                     } );
                return BOOLSUCCESS;
            }

        private:
            // DEFORM-RT-TRAMPLE: @p push of a grass blade level's source @p source (its standing primitive
            // @p primitive) gets the level's pressed BLASes (RayTracingGpuInstanceSource::PressedPrimitive), their
            // segment runs' stride after @p primitive's (a hit on a pressed row reads the pressed blade's
            // normals), the blade's Size / Bend and @p field's trampled box. The gather lays them out so; anything
            // else is an error, never a row traced with another blade's records.
            static Common::BoolResultStr PressOf( const RayTracingGpuInstanceSource&   source,
                                                  const RayTracingPrimitive&           primitive,
                                                  std::span<const RayTracingPrimitive> primitives,
                                                  const DeformationFieldReads&         field,
                                                  ShaderPush::RayTracingGpuInstances&  push )
            {
                constexpr uint32_t kSteps = kRayTracingBladePressSteps;
                if ( !field.IsValid() )
                    return Common::MakeError( std::format(
                         "a grass blade source (primitive {}) has pressed BLASes but the view's deformation field "
                         "is not this graph's (AddFrameDeformationField did not run before the TLAS)",
                         source.Primitive ) );
                if ( static_cast<std::size_t>( source.PressedPrimitive ) + kSteps > primitives.size() )
                    return Common::MakeError( std::format(
                         "a grass blade source's pressed primitives [{}, +{}) lie past the {} primitives",
                         source.PressedPrimitive, kSteps, primitives.size() ) );
                const uint32_t stride = primitive.SegmentRecordCount;
                for ( uint32_t k = 0; k < kSteps; ++k )
                {
                    const RayTracingPrimitive& pressed = primitives[source.PressedPrimitive + k];
                    const uint64_t             first =
                         uint64_t{ primitive.FirstSegmentRecord } + uint64_t{ k + 1u } * uint64_t{ stride };
                    if ( pressed.Geometry == nullptr || pressed.SegmentRecordCount != stride ||
                         pressed.FirstSegmentRecord != first || first > kMaxSegmentRecord )
                        return Common::MakeError(
                             std::format( "a grass blade source's pressed step {} (primitive {}) is not the "
                                          "level's run {} + {} x "
                                          "{}: geometry {}, run {} of {}",
                                          k + 1u, source.PressedPrimitive + k, primitive.FirstSegmentRecord,
                                          k + 1u, stride, pressed.Geometry != nullptr, pressed.FirstSegmentRecord,
                                          pressed.SegmentRecordCount ) );
                    const uint64_t address =
                         static_cast<const RayTracingGeometryResource*>( pressed.Geometry )->GetDeviceAddress();
                    push.PressLo[k] = static_cast<uint32_t>( address );
                    push.PressHi[k] = static_cast<uint32_t>( address >> 32u );
                }
                push.BladeSize      = source.BladeSize;
                push.BladeBend      = source.BladeBend;
                push.TrampleWindow  = field.TrampleWindow;
                push.PressSteps     = kSteps;
                push.PressSbtStride = stride;
                return BOOLSUCCESS;
            }

            static constexpr const char* kProgramName = "RayTracingGpuInstances";
            struct Source
            {
                GpuInstanceRefs     Refs;
                ShaderPush::RayTracingGpuInstances Push;
                uint32_t Producer = 0; // which producer's range it shares (consecutive sources, one Refs)
            };
            std::shared_ptr<ComputePipeline> m_Program;
            mutable ShaderBindingLayoutCache m_Layout;
            std::vector<Source>              m_Sources;
            DeformationFieldReads            m_Field; // Prepare's, this graph's: AddPass binds it
            uint32_t                         m_Rows = 0;
            uint64_t                         m_Key  = 0;
        };
    } // namespace

    std::unique_ptr<RayTracingGpuInstanceRows> CreateRayTracingGpuInstanceRows()
    {
        return std::make_unique<GpuInstanceRows>();
    }

    std::string FormatRayTracingSceneMemory( const RayTracingSceneStats& stats )
    {
        const auto mib = []( const uint64_t bytes ) { return static_cast<double>( bytes ) / ( 1024.0 * 1024.0 ); };
        std::string text;
        auto        out = std::back_inserter( text );
        std::format_to( out, "ray tracing scene\n" );
        std::format_to( out, "  {:<26} {:9.2f} MiB\n", "TLAS", mib( stats.TlasBytes ) );
        std::format_to( out, "  {:<26} {:9.2f} MiB\n", "TLAS instance rows", mib( stats.TlasInstanceBytes ) );
        std::format_to( out, "  {:<26} {:9.2f} MiB\n", "primitive instance ranges",
                        mib( stats.PrimitiveInstanceBytes ) );
        std::format_to( out, "  {:<26} {:9.2f} MiB\n", "TLAS build scratch", mib( stats.TlasScratchBytes ) );
        std::format_to( out, "  {:<26} {:9.2f} MiB\n", "dynamic BLAS scratch", mib( stats.DynamicScratchBytes ) );
        std::format_to( out, "  {:<26} {:9.2f} MiB\n", "traced BLAS", mib( stats.TracedBlasBytes ) );
        std::format_to( out, "  {:<26} {:9.2f} MiB\n", "variant BLAS (scene)", mib( stats.VariantBlasBytes ) );
        std::format_to( out, "  {:<26} {:9.2f} MiB\n", "procedural BLAS (scene)",
                        mib( stats.ProceduralBlasBytes ) );
        std::format_to( out, "  {:<26} {:9.2f} MiB  {} entries\n", "skin cache BLAS (scene)",
                        mib( stats.SkinCacheBlasBytes ), stats.SkinCacheEntries );
        std::format_to( out, "  {:<26} {:9.2f} MiB\n", "skin cache positions",
                        mib( stats.SkinCachePositionsBytes ) );
        std::format_to( out, "  {:<26} {:9.2f} MiB ({} entries, {} geometries, {} levels lowered)\n",
                        "displaced geometry", mib( stats.DisplacedBufferBytes ), stats.DisplacedEntries,
                        stats.DisplacedGeometries, stats.DisplacedLevelsHeld );
        std::format_to( out, "  {:<26} {:9.2f} MiB\n", "displacement topology",
                        mib( stats.DisplacedTopologyBytes ) );
        std::format_to( out, "  {:<26} {:9.2f} MiB\n", "landscape vertices", mib( stats.LandscapeVertexBytes ) );
        std::format_to( out, "  {:<26} {:9.2f} MiB\n", "landscape BLAS", mib( stats.LandscapeBlasBytes ) );
        return text;
    }

    namespace
    {
        // The gather's inputs: the queues the raster drew and the view's ISM distance cull.
        RayTracingGatherInputs GatherInputsOf( const System::MeshRenderer& meshes, const glm::vec3& viewOrigin,
                                               const float drawDistanceScale )
        {
            return { .Static            = meshes.GetStaticQueue(),
                     .Generic           = meshes.GetGenericQueue(),
                     .Instanced         = meshes.GetInstancedQueue(),
                     .Skinned           = meshes.GetSkinnedQueue(),
                     .GpuInstanced      = meshes.GetGpuInstancedQueue(),
                     .ViewOrigin        = viewOrigin,
                     .DrawDistanceScale = drawDistanceScale };
        }
    } // namespace

    std::optional<std::span<const GpuDriven::PrimitiveChange>>
    RayTracingSceneRenderer::KeptGatherChanges( const GpuDriven::GpuScene& scene, const RayTracingGatherInputs& inputs )
    {
        MakeRayTracingSceneUnsyncedKey( inputs, m_SceneViewCulls, m_SceneUnsyncedScratch );
        const std::optional<std::span<const GpuDriven::PrimitiveChange>> changes =
             m_GatherIsScene && m_SceneStream == scene.GetStreamId() ? scene.ChangesSince( m_SceneCursor )
                                                                     : std::nullopt;
        const auto structural = []( const GpuDriven::PrimitiveChange& change )
        {
            // A meshless primitive (a landscape tile) is no record of the queues the gather reads.
            return change.Kind == GpuDriven::PrimitiveChangeKind::Discarded ||
                   ( change.Meshed && change.Kind != GpuDriven::PrimitiveChangeKind::Moved );
        };
        if ( changes && m_SceneUnsyncedScratch == m_SceneUnsyncedKey &&
             std::none_of( changes->begin(), changes->end(), structural ) )
            return changes;
        return std::nullopt;
    }

    void RayTracingSceneRenderer::FollowGather( const GpuDriven::GpuScene& scene, const RayTracingGatherInputs& inputs )
    {
        // The primitives a Moved change moves: one per row for every kind with a CPU world of its own (a static
        // row merges its records; an ISM instance's world is its field's instances, an Updated change).
        m_ScenePrimitivesOfRow.clear();
        for ( std::size_t p = 0; p < m_Gather.Primitives.size(); ++p )
        {
            const RayTracingPrimitiveKind kind = m_Gather.Primitives[p].Kind;
            if ( kind == RayTracingPrimitiveKind::Static || kind == RayTracingPrimitiveKind::Generic ||
                 kind == RayTracingPrimitiveKind::Skinned )
                m_ScenePrimitivesOfRow.emplace( m_Gather.Primitives[p].GpuSceneRow, static_cast<uint32_t>( p ) );
        }
        // The gather read the queues of this frame's sync: every change up to now is in it.
        m_SceneStream    = scene.GetStreamId();
        m_SceneCursor    = scene.GetChangeSerial();
        m_SceneViewCulls = RayTracingGatherCullsByView( inputs );
        MakeRayTracingSceneUnsyncedKey( inputs, m_SceneViewCulls, m_SceneUnsyncedKey );
        m_GatherIsScene = true;
        ++m_SceneGathers;
        ++m_LayoutSerial;
    }

    Common::BoolResultStr RayTracingSceneRenderer::GatherScene()
    {
        if ( m_Frame.Built )
            return BOOLSUCCESS; // this frame's TLAS gather is the scene's rows already
        if ( m_SceneMeshes == nullptr ||
             m_SceneGatherFrame != Engine::FrameManager::GetInstance().GetAbsoluteFrameCount() )
            return Common::MakeError( "RayTracingScene: a scene gather before this frame's AddPasses" );
        // Kept current by the GpuScene change stream (GatherScene in the header): a frame reads the changes since
        // its cursor - none on a still scene, one Moved per moving primitive - and gathers in full only on a
        // structure change. No key over the records, no compare over them.
        m_SceneMoved.clear();
        const GpuDriven::GpuScene* scene = m_SceneMeshes->GetGpuScene();
        if ( scene == nullptr )
            return Common::MakeError( "RayTracingScene: a scene gather before this frame's GPU-scene sync" );
        const RayTracingGatherInputs inputs = GatherInputsOf( *m_SceneMeshes, m_SceneViewOrigin, m_SceneLensScale );
        // A TLAS gather resolved BLASes and carries the external tail: a frame without a TLAS gathers anew.
        if ( !m_GatherHasBlas )
        {
            DESERT_PROFILE_SCOPE( "RayTracingScene: SceneGatherChanges" );
            if ( const auto changes = KeptGatherChanges( *scene, inputs ) )
            {
                m_SceneCursor = scene->GetChangeSerial();
                if ( !changes->empty() && MoveScenePrimitives( *scene, *changes ) )
                    ++m_SceneGatherMoves;
                return BOOLSUCCESS;
            }
        }
        {
            // In the profile only on the frames that regather (a still scene: none after the first; a moving
            // primitive: none either, "RayTracingScene: SceneGatherMove" instead).
            DESERT_PROFILE_SCOPE( "RayTracingScene: SceneGather" );
            GatherRayTracingPrimitives( inputs, nullptr, m_Gather );
            m_GatherHasBlas = false;
            m_ListValid     = false; // the instance list indexes another primitive list now
            FollowGather( *scene, inputs );
        }
        return BOOLSUCCESS;
    }

    bool RayTracingSceneRenderer::MoveScenePrimitives( const GpuDriven::GpuScene&                     scene,
                                                       const std::span<const GpuDriven::PrimitiveChange> changes )
    {
        // Only Moved changes reach here (GatherScene). Applied in stream order, so a primitive moved twice since
        // the cursor ends at its last world; the row's records share that world (the registry merges rigid
        // records of one entity by world), so every kept primitive of the row takes it.
        DESERT_PROFILE_SCOPE( "RayTracingScene: SceneGatherMove" );
        for ( const GpuDriven::PrimitiveChange& change : changes )
        {
            if ( !scene.IsValid( change.Primitive ) )
                continue;
            const uint32_t row            = scene.Primitive( change.Primitive ).FirstInstance;
            const auto [first, last]      = m_ScenePrimitivesOfRow.equal_range( row );
            for ( auto it = first; it != last; ++it )
            {
                RayTracingPrimitive& primitive = m_Gather.Primitives[it->second];
                if ( primitive.World == change.World )
                    continue;
                primitive.World = change.World;
                m_SceneMoved.push_back( it->second );
            }
        }
        std::sort( m_SceneMoved.begin(), m_SceneMoved.end() );
        m_SceneMoved.erase( std::unique( m_SceneMoved.begin(), m_SceneMoved.end() ), m_SceneMoved.end() );
        return !m_SceneMoved.empty();
    }

    bool RayTracingSceneRenderer::KeepTlasGather( const System::MeshRenderer& meshes, RayTracingSceneCache& cache,
                                                  const RayTracingGatherInputs&                               inputs,
                                                  std::optional<std::span<const GpuDriven::PrimitiveChange>>& changes )
    {
        if ( !m_GatherIsScene || !m_GatherHasBlas )
            return false;
        const GpuDriven::GpuScene* scene = meshes.GetGpuScene();
        if ( scene == nullptr )
            return false;
        changes = KeptGatherChanges( *scene, inputs );
        if ( !changes )
            return false;
        // The skin cache fills the gather's skinned primitives in queue order (they are its last ones): the same
        // records, rows and meshes, and no more skinned primitives than the queue has.
        const std::span<const System::MeshRenderer::SkinnedMeshRenderData> skinned = meshes.GetSkinnedQueue();
        if ( skinned.size() > m_GatherSceneCount )
            return false;
        const std::size_t firstSkinned = m_GatherSceneCount - skinned.size();
        if ( firstSkinned > 0 && m_Gather.Primitives[firstSkinned - 1].Kind == RayTracingPrimitiveKind::Skinned )
            return false;
        for ( std::size_t i = 0; i < skinned.size(); ++i )
        {
            const RayTracingPrimitive& primitive = m_Gather.Primitives[firstSkinned + i];
            if ( primitive.Kind != RayTracingPrimitiveKind::Skinned ||
                 primitive.GpuSceneRow != skinned[i].GpuInstance ||
                 primitive.DeformedMesh != static_cast<const void*>( skinned[i].Mesh ) )
                return false;
        }
        // The BLAS owner releases an entry no Resolve asked for a while: every BLAS of the kept gather is asked
        // again (keeping it alive), and a different answer (a re-uploaded mesh, a released and rebuilt BLAS, a
        // mesh that became resident) regathers.
        for ( const RayTracingVariantUse& use : m_Gather.VariantUses )
        {
            const Common::ResultStr<const RayTracingGeometryResource*> resolved =
                 cache.GetVariants().Resolve( *use.MeshPtr, use.Masks );
            if ( !resolved || static_cast<const void*>( resolved.GetValue() ) != use.Geometry )
                return false;
        }
        return true;
    }

    bool RayTracingSceneRenderer::SameExternal( const RayTracingExternalPrimitives& external ) const
    {
        if ( external.Primitives.size() != m_LastExternalPrimitives.size() ||
             !std::equal( external.SegmentRecords.begin(), external.SegmentRecords.end(),
                          m_LastExternalRecords.begin(), m_LastExternalRecords.end() ) ||
             !std::equal( external.LandscapeOpacity.begin(), external.LandscapeOpacity.end(),
                          m_LastLandscapeOpacity.begin(), m_LastLandscapeOpacity.end() ) )
            return false;
        for ( std::size_t i = 0; i < external.Primitives.size(); ++i )
        {
            const RayTracingPrimitive& now  = external.Primitives[i];
            const RayTracingPrimitive& then = m_LastExternalPrimitives[i];
            if ( now.Geometry != then.Geometry || now.GpuSceneRow != then.GpuSceneRow ||
                 now.CastShadows != then.CastShadows || now.Translucent != then.Translucent ||
                 now.FirstSegmentRecord != then.FirstSegmentRecord ||
                 now.SegmentRecordCount != then.SegmentRecordCount || now.Kind != then.Kind ||
                 now.ProceduralMesh != then.ProceduralMesh || now.SourceMesh != then.SourceMesh )
                return false;
        }
        return true;
    }

    void RayTracingSceneRenderer::FollowAddressVersions()
    {
        m_RowAddressVersions.clear();
        for ( const RayTracingInstance& instance : m_Instances.Instances )
            m_RowAddressVersions.emplace_back( static_cast<const RayTracingGeometryResource*>( instance.Geometry ),
                                               0u );
        // By geometry (std::ranges::less: a total order over pointers), one row each.
        const auto geometryOf = []( const std::pair<const RayTracingGeometryResource*, uint64_t>& row )
        { return row.first; };
        std::ranges::sort( m_RowAddressVersions, {}, geometryOf );
        const auto repeated = std::ranges::unique( m_RowAddressVersions, {}, geometryOf );
        m_RowAddressVersions.erase( repeated.begin(), repeated.end() );
        // The version first, the address when the rows are encoded after it: a storage replaced in between moves
        // the version past the one kept, and the next frame re-encodes.
        for ( auto& [geometry, version] : m_RowAddressVersions )
            version = geometry->GetAddressVersion();
    }

    Common::BoolResultStr RayTracingSceneRenderer::CompactAndFollowAddresses()
    {
        DESERT_PROFILE_SCOPE( "RayTracingScene: BlasCompaction" );
        uint64_t   sourceBytes  = 0;
        uint64_t   compactBytes = 0;
        uint32_t   compacted    = 0;
        // The sources retire after the frames in flight: this frame's share of the in-flight budget.
        const uint64_t frameBudget =
             kCompactionSourceBytesInFlight /
             std::max( 1u, Engine::FrameManager::GetInstance().GetMaxFramesInFlight() );
        const auto compact = [&]( const void* const resource ) -> Common::BoolResultStr
        {
            const auto* const geometry = static_cast<const RayTracingGeometryResource*>( resource );
            if ( geometry == nullptr || !geometry->IsCompactionDue() )
                return BOOLSUCCESS;
            // At least one a frame, so a source past the budget alone is still compacted.
            if ( compacted != 0 && sourceBytes + geometry->GetMemoryBytes() > frameBudget )
                return BOOLSUCCESS;
            const Common::ResultStr<RayTracingCompaction> done = geometry->RT_Compact();
            if ( !done )
                return Common::MakeFormattedError<bool>( "RayTracingScene: BLAS compaction: {}", done.GetError() );
            sourceBytes += done.GetValue().SourceBytes;
            compactBytes += done.GetValue().CompactBytes;
            ++compacted;
            return BOOLSUCCESS;
        };
        for ( const auto& row : m_RowAddressVersions )
            if ( const Common::BoolResultStr result = compact( row.first ); !result )
                return result;
        // The GPU-written rows' BLASes (the landscape grass's levels and their pressed steps): read live each
        // frame.
        for ( const RayTracingGpuInstanceSource& source : m_Gather.GpuInstanced )
        {
            if ( source.Primitive < m_Gather.Primitives.size() )
                if ( const Common::BoolResultStr result =
                          compact( m_Gather.Primitives[source.Primitive].Geometry );
                     !result )
                    return result;
            if ( source.PressedPrimitive == kNoPressedPrimitive ||
                 static_cast<std::size_t>( source.PressedPrimitive ) + kRayTracingBladePressSteps >
                      m_Gather.Primitives.size() )
                continue;
            for ( uint32_t k = 0; k < kRayTracingBladePressSteps; ++k )
                if ( const Common::BoolResultStr result =
                          compact( m_Gather.Primitives[source.PressedPrimitive + k].Geometry );
                     !result )
                    return result;
        }
        if ( compacted != 0 )
        {
            m_CompactedGeometries += compacted;
            m_CompactionSourceBytes += sourceBytes;
            m_CompactionCompactBytes += compactBytes;
            LOG_INFO( "[RT] BLAS compaction: {} geometries, {:.1f} MiB -> {:.1f} MiB", m_CompactedGeometries,
                      static_cast<double>( m_CompactionSourceBytes ) / ( 1024.0 * 1024.0 ),
                      static_cast<double>( m_CompactionCompactBytes ) / ( 1024.0 * 1024.0 ) );
        }

        // The CPU rows of every BLAS whose storage moved since they were encoded (this view's compaction above or
        // another view's): re-encoded like a moved row, so the TLAS reads the new address this frame.
        m_AddressMoved.clear();
        for ( auto& [geometry, version] : m_RowAddressVersions )
            if ( const uint64_t now = geometry->GetAddressVersion(); now != version )
            {
                version = now;
                m_AddressMoved.push_back( geometry );
            }
        // m_AddressMoved is in m_RowAddressVersions' order: sorted by geometry.
        for ( std::size_t instance = 0; !m_AddressMoved.empty() && instance < m_Instances.Instances.size();
              ++instance )
        {
            const RayTracingInstance& row = m_Instances.Instances[instance];
            if ( std::ranges::binary_search( m_AddressMoved,
                                             static_cast<const RayTracingGeometryResource*>( row.Geometry ) ) &&
                 PatchRayTracingSceneRow( m_SceneRows, static_cast<uint32_t>( instance ), row ) )
                ++m_TlasMovedRows;
        }
        return BOOLSUCCESS;
    }

    Common::BoolResultStr RayTracingSceneRenderer::AddPasses(
         RDG::Builder& graph, bool required, const System::MeshRenderer& meshes, RayTracingSceneCache& cache,
         const glm::vec3& viewOrigin, const float drawDistanceScale, const RayTracingExternalPrimitives& external,
         const RDG::BufferRef windCamera )
    {
        // m_Instances, m_SceneRows and m_Metadata are kept across frames: a frame whose primitives only moved
        // patches them (THE TLAS FOLLOWS THE CHANGE STREAM in the header).
        m_Frame = {};
        m_SceneMoved.clear();
        m_Stats         = {};
        m_FrameDeformed = false;
        // What a scene gather of this frame reads (GatherScene), kept whether or not the TLAS is built.
        m_SceneMeshes      = &meshes;
        m_SceneViewOrigin  = viewOrigin;
        m_SceneLensScale   = drawDistanceScale;
        m_SceneGatherFrame = Engine::FrameManager::GetInstance().GetAbsoluteFrameCount();
        // The producer frame the kept rows hold: set again only once this call encoded its external primitives,
        // so a return before that (not required, an error) makes the next call encode every one.
        const uint64_t externalBefore = m_ExternalSerial;
        m_ExternalSerial              = 0;
        if ( !required )
            return BOOLSUCCESS;

        // The scene's shared geometry ends its previous frame on the first view of this one
        // (RayTracingSceneCache).
        cache.BeginViewFrame( Engine::FrameManager::GetInstance().GetAbsoluteFrameCount() );

        m_DynamicBlas.clear();
        m_DynamicBuilds.clear();
        RayTracingGatherInputs inputs = GatherInputsOf( meshes, viewOrigin, drawDistanceScale );
        inputs.FoliageLod             = &m_FoliageLod; // a TLAS gather picks each ISM instance's RT-LOD
        inputs.FoliageLodErrorPerCm   = m_FoliageSettings.LodErrorPerCm;
        const GpuDriven::GpuScene*   scene    = meshes.GetGpuScene();
        bool                         relisted = !m_ListValid; // the instance list is laid out anew this frame
        {
            // Every device object the scene's cache makes below (BLAS variants, skin-cache BLASes and positions,
            // procedural BLASes) is a row of the SCENE, not of this view (RT-LEDGER-2): shared by every view, so
            // in no view's budget. The view's own scope (its TLAS below, its landscape tiles) resumes after.
            const ResourceAttributionScope sceneRows = cache.OpenLedgerScope();

            std::optional<std::span<const GpuDriven::PrimitiveChange>> changes;
            if ( KeepTlasGather( meshes, cache, inputs, changes ) )
            {
                // Only moves since the kept gather: its scene part stays, the moved primitives take their world,
                // the external tail and the per-frame BLASes are this frame's again.
                DESERT_PROFILE_SCOPE( "RayTracingScene: TlasGatherMove" );
                m_Gather.Primitives.resize( m_GatherSceneCount );
                m_Gather.SegmentRecords.resize( m_GatherSceneRecords );
                m_Gather.Errors.clear();
                m_SceneCursor = scene->GetChangeSerial();
                if ( !changes->empty() && MoveScenePrimitives( *scene, *changes ) )
                    ++m_SceneGatherMoves;
                for ( const uint32_t p : m_DynamicPrimitives )
                {
                    RayTracingPrimitive& primitive     = m_Gather.Primitives[p];
                    primitive.Geometry                 = nullptr;
                    primitive.DeformedPositionsAddress = 0;
                    primitive.DeformedPositions        = {};
                }
            }
            else
            {
                // Everything the raster queued, frustum-independent (RayTracingGather.hpp).
                DESERT_PROFILE_SCOPE( "RayTracingScene: TlasGather" );
                GatherRayTracingPrimitives( inputs, &cache.GetVariants(), m_Gather );
                m_FoliageLod.EndGather();
                m_GatherSceneCount   = m_Gather.Primitives.size();
                m_GatherSceneRecords = m_Gather.SegmentRecords.size();
                m_DynamicPrimitives.clear();
                for ( std::size_t p = 0; p < m_Gather.Primitives.size(); ++p )
                    if ( m_Gather.Primitives[p].Kind == RayTracingPrimitiveKind::Skinned ||
                         m_Gather.Primitives[p].ProceduralMesh != nullptr ||
                         m_Gather.Primitives[p].Wind.MeshPtr != nullptr )
                        m_DynamicPrimitives.push_back( static_cast<uint32_t>( p ) );
                m_GatherHasBlas = true;
                relisted        = true;
                if ( scene != nullptr )
                    FollowGather( *scene, inputs );
                else
                {
                    // No stream to follow: the next frame gathers anew.
                    m_GatherIsScene = false;
                    ++m_SceneGathers;
                    ++m_LayoutSerial;
                }
            }
            // Skinned primitives trace their per-frame BLAS, built from the positions the scene's skin step
            // (RayTracingSkinCache::SkinFrame) already wrote this frame - no skinning here; an earlier view's
            // build is reused. The gather appends one skinned primitive per skinned record, last.
            const auto firstSkinned =
                 static_cast<uint32_t>( m_GatherSceneCount - meshes.GetSkinnedQueue().size() );
            if ( const Common::BoolResultStr skinned =
                      cache.GetSkinCache().AddPasses( graph, meshes, m_Gather.Primitives, firstSkinned,
                                                      cache.GetFrame(), m_DynamicBuilds, m_DynamicBlas );
                 !skinned )
                return skinned;
            // Procedural meshes (Mesh::IsProceduralRayTracingGeometry): built in the same pass, once per upload.
            if ( const Common::BoolResultStr procedural = cache.GetProcedural().AddBuilds(
                      graph, m_Gather.Primitives, cache.GetFrame(), m_DynamicBuilds, m_DynamicBlas );
                 !procedural )
                return procedural;
            // Swaying foliage: its own wind BLAS, refit from the raster's wind within the frame's budget, else the
            // rest-pose BLAS of its RT-LOD (RayTracingFoliage.hpp). Then what the view traces of the foliage.
            m_FoliageStats = {};
            if ( const Common::BoolResultStr wind = cache.GetFoliageWind().AddPasses(
                      graph, meshes, m_Gather.Primitives, m_DynamicPrimitives, windCamera, viewOrigin,
                      cache.GetFrame(), m_FoliageSettings, m_DynamicBuilds, m_DynamicBlas, m_FoliageStats );
                 !wind )
                return wind;
            CountRayTracingFoliage( m_Gather.Primitives, cache.GetVariants(), m_FoliageStats );
            if ( m_FoliageStats != m_LoggedFoliage )
            {
                m_LoggedFoliage = m_FoliageStats;
                LOG_INFO( "[RT] foliage BLAS: unique {} for {} instances ({} at an RT-LOD past 0), {:.2f} MiB vs "
                          "resident LOD0 {:.2f} MiB; refit {} + built {} + shared {} / budget {}, rest pose {} of {} "
                          "swaying, wind BLAS {:.2f} MiB",
                          m_FoliageStats.Unique, m_FoliageStats.Instances, m_FoliageStats.Lowered,
                          static_cast<double>( m_FoliageStats.SharedBytes ) / ( 1024.0 * 1024.0 ),
                          static_cast<double>( m_FoliageStats.Lod0ResidentBytes ) / ( 1024.0 * 1024.0 ),
                          m_FoliageStats.Refit, m_FoliageStats.Built, m_FoliageStats.Shared, m_FoliageStats.Budget,
                          m_FoliageStats.RestPose, m_FoliageStats.Swaying,
                          static_cast<double>( m_FoliageStats.WindBytes ) / ( 1024.0 * 1024.0 ) );
            }
        }
        // Primitives other renderers produced (landscape tiles), after the skinned ones (firstSkinned above counts
        // from the end): their BLAS requests join the same pass, and their BLASes built in an earlier frame are
        // read by the TLAS like every other dynamic BLAS.
        const std::size_t firstExternal      = m_Gather.Primitives.size();
        const auto        externalRecordBase = static_cast<uint32_t>( m_Gather.SegmentRecords.size() );
        m_Gather.Primitives.insert( m_Gather.Primitives.end(), external.Primitives.begin(),
                                    external.Primitives.end() );
        m_Gather.SegmentRecords.insert( m_Gather.SegmentRecords.end(), external.SegmentRecords.begin(),
                                        external.SegmentRecords.end() );
        for ( std::size_t i = firstExternal; i < m_Gather.Primitives.size(); ++i )
            m_Gather.Primitives[i].FirstSegmentRecord += externalRecordBase;
        m_DynamicBuilds.insert( m_DynamicBuilds.end(), external.Builds.begin(), external.Builds.end() );
        m_DynamicBlas.insert( m_DynamicBlas.end(), external.Resident.begin(), external.Resident.end() );
        // ONE pass builds every dynamic BLAS of the view (skin cache, procedural, landscape tiles).
        const Common::ResultStr<uint64_t> dynamicScratch =
             AddRayTracingDynamicGeometryPass( graph, m_DynamicBuilds, m_DynamicBlas );
        if ( !dynamicScratch )
            return Common::MakeError( dynamicScratch.GetError() );
        for ( const uint32_t p : m_DynamicPrimitives )
            if ( m_Gather.Primitives[p].DeformedPositions.IsValid() )
                m_FrameDeformed = true;

        // The external primitives a kept list re-encodes: the ones the producer built or refit this frame (its
        // change mark) when the kept rows hold its frame before, else every one. Every other external primitive
        // traces the BLAS storage and layout it traced then; whatever else of it SameExternal compares relists.
        m_ExternalPatched.clear();
        if ( external.Serial != 0 && external.Serial == externalBefore + 1 )
        {
            for ( const uint32_t changed : external.Changed )
            {
                if ( changed >= external.Primitives.size() )
                    return Common::MakeFormattedError<bool>(
                         "RayTracingScene: the external producer marks primitive {} of {} changed", changed,
                         external.Primitives.size() );
                m_ExternalPatched.push_back( static_cast<uint32_t>( firstExternal + changed ) );
            }
        }
        else
            for ( std::size_t p = firstExternal; p < m_Gather.Primitives.size(); ++p )
                m_ExternalPatched.push_back( static_cast<uint32_t>( p ) );
        // The rows a kept list re-encodes this frame: the moved primitives, the dynamic ones (their BLAS is this
        // frame's; no per-view change mark) and the changed external ones.
        const auto forEachPatched = [&]( const auto& visit )
        {
            for ( const uint32_t p : m_SceneMoved )
                visit( p );
            for ( const uint32_t p : m_DynamicPrimitives )
                visit( p );
            for ( const uint32_t p : m_ExternalPatched )
                visit( p );
        };
        if ( !relisted )
        {
            // A row whose primitive enters or leaves the list, or traces another BLAS, is no move: the list is
            // laid out anew (BuildRayTracingInstances) and the TLAS built.
            relisted =
                 m_Instances.InstanceOfPrimitive.size() != m_Gather.Primitives.size() || !SameExternal( external );
            if ( !relisted )
                forEachPatched(
                     [&]( const uint32_t p )
                     {
                         const RayTracingPrimitive& primitive = m_Gather.Primitives[p];
                         const uint32_t             instance  = m_Instances.InstanceOfPrimitive[p];
                         const bool traced = primitive.Kind != RayTracingPrimitiveKind::GpuInstanced &&
                                             !RayTracingInstanceSkipOf( primitive ).has_value();
                         if ( ( instance != kNoRayTracingInstance ) != traced ||
                              ( instance != kNoRayTracingInstance &&
                                m_Instances.Instances[instance].Geometry != primitive.Geometry ) )
                             relisted = true;
                     } );
        }
        if ( relisted )
        {
            DESERT_PROFILE_SCOPE( "RayTracingScene: InstanceList" );
            m_Instances = BuildRayTracingInstances( m_Gather.Primitives );
            for ( std::size_t reason = 0; reason < m_Instances.Skipped.size(); ++reason )
                m_Instances.Skipped[reason] += m_Gather.Skipped[reason];
            m_ListSkipped         = m_Instances.Skipped;
            m_ListInstancesByKind = m_Instances.InstancesByKind;
            FollowAddressVersions();
            m_SceneRows           = EncodeRayTracingSceneRows( m_Instances );
            m_ListValid           = true;
            m_TracedGeometryValid = false;
            m_BuildPending        = true;
            ++m_LayoutSerial;
            m_LastExternalPrimitives.assign( external.Primitives.begin(), external.Primitives.end() );
            m_LastExternalRecords.assign( external.SegmentRecords.begin(), external.SegmentRecords.end() );
            m_LastLandscapeOpacity.assign( external.LandscapeOpacity.begin(), external.LandscapeOpacity.end() );
        }
        else
        {
            DESERT_PROFILE_SCOPE( "RayTracingScene: InstancePatch" );
            m_Instances.Skipped         = m_ListSkipped;
            m_Instances.InstancesByKind = m_ListInstancesByKind;
            forEachPatched(
                 [&]( const uint32_t p )
                 {
                     const uint32_t instance = m_Instances.InstanceOfPrimitive[p];
                     if ( instance == kNoRayTracingInstance )
                         return;
                     m_Instances.Instances[instance] = MakeRayTracingInstance( m_Gather.Primitives[p] );
                     if ( PatchRayTracingSceneRow( m_SceneRows, instance, m_Instances.Instances[instance] ) )
                         ++m_TlasMovedRows;
                 } );
        }
        // Compacted BLASes (a new storage address) before any row reads an address: the CPU rows of a moved one
        // here, the GPU-written ones in their Prepare below.
        if ( const Common::BoolResultStr addresses = CompactAndFollowAddresses(); !addresses )
            return addresses;
        // The GPU-instanced primitives' rows (the landscape grass), after the CPU rows: their BLAS is final now
        // (variants, procedural builds above).
        if ( !m_GpuInstanceRows && !m_Gather.GpuInstanced.empty() )
            m_GpuInstanceRows = CreateRayTracingGpuInstanceRows();
        bool build = relisted || m_BuildPending;
        if ( m_GpuInstanceRows )
        {
            if ( const Common::BoolResultStr prepared = m_GpuInstanceRows->Prepare(
                      m_Gather.GpuInstanced, m_Gather.Primitives, meshes.GetFrameDeformationField(), m_Instances );
                 !prepared )
                return Common::MakeError( std::format( "{}: {}", kGpuInstancesPassName, prepared.GetError() ) );
            // GPU-written rows that trace other BLASes are no move either.
            const uint64_t key = m_GpuInstanceRows->GetKey();
            build              = build || key != m_LastGpuRowsKey;
            m_LastGpuRowsKey   = key;
        }
        // BVH quality: an update refits the last build's tree, never re-sorts it; after the set number of updates
        // in a row the TLAS is built again (0: every frame).
        build = build || m_TlasUpdatesBeforeRebuild == 0 || m_UpdatesSinceBuild >= m_TlasUpdatesBeforeRebuild;

        // The GPU twin of the segment records: record i of SegmentRecords becomes geometry record i, the row an
        // instance's SBT offset (its FirstSegmentRecord) + a hit's geometry index names. A landscape tile's masked
        // segment tests its holes (the producer's LandscapeOpacity). No mesh material declares an opacity source
        // the metadata can read yet (REMAINDER RT-UNIFY): every alpha-tested mesh segment is counted in
        // SegmentsWithoutOpacity, and its candidates are confirmed as hits. Kept with the list: made again when
        // the list was, or when a row of it is this frame's (a skinned stream's address, a procedural or a
        // landscape BLAS).
        // Built with the list (all rows dirty); on a kept list only the runs whose BLAS layout may have moved are
        // filled again - the dynamic primitives (this frame's BLAS) and the external ones the producer built or
        // refit (m_ExternalPatched: O(changed tiles), never the whole landscape) - and only the rows whose bytes
        // changed go up (AddRayTracingMetadataUpload). A moved primitive's rows are its BLAS's, unchanged by a
        // move.
        const RayTracingSegmentMaterialFn materialOf =
             [&external]( const RayTracingSegmentRecord& segment ) -> std::optional<RayTracingMaterialRecord>
        {
            // A generic record's own alpha test (3D text's glyph coverage, RayTracingProgramHit::Opacity).
            if ( segment.ProgramHit != nullptr )
                return segment.ProgramHit->Opacity;
            if ( segment.LandscapeTile == kNoLandscapeTile ||
                 segment.LandscapeTile >= external.LandscapeOpacity.size() )
                return std::nullopt;
            return external.LandscapeOpacity[segment.LandscapeTile];
        };
        if ( relisted || !m_Metadata )
        {
            DESERT_PROFILE_SCOPE( "RayTracingScene: Metadata" );
            const Common::ResultStr<RayTracingMetadataBuild> metadata =
                 BuildRayTracingMetadata( m_Gather.Primitives, m_Gather.SegmentRecords, materialOf );
            if ( !metadata )
            {
                m_Metadata.reset();
                return Common::MakeError( metadata.GetError() );
            }
            m_Metadata                = metadata.GetValue();
            m_GeometryUpload.AllDirty = true;
            m_MaterialUpload.AllDirty = true;
        }
        else if ( !m_DynamicPrimitives.empty() || !m_ExternalPatched.empty() )
        {
            DESERT_PROFILE_SCOPE( "RayTracingScene: MetadataPatch" );
            m_MetadataPatched.assign( m_DynamicPrimitives.begin(), m_DynamicPrimitives.end() );
            m_MetadataPatched.insert( m_MetadataPatched.end(), m_ExternalPatched.begin(),
                                      m_ExternalPatched.end() );
            const std::size_t           materialsBefore = m_Metadata->Metadata.Materials.size();
            const Common::BoolResultStr patched =
                 PatchRayTracingMetadata( *m_Metadata, m_Gather.Primitives, m_Gather.SegmentRecords,
                                          m_MetadataPatched, materialOf, m_GeometryUpload.DirtyRows );
            if ( !patched )
            {
                m_Metadata.reset();
                return Common::MakeError( patched.GetError() );
            }
            if ( m_Metadata->Metadata.Materials.size() != materialsBefore )
                m_MaterialUpload.AllDirty = true;
        }
        // The kept CPU rows (instances, metadata) hold this producer frame now; their dirty rows wait in the
        // upload states until an upload is done, whatever fails below.
        m_ExternalSerial = external.Serial;

        if ( !m_Target )
            m_Target = CreateRayTracingSceneTarget();
        const Common::ResultStr<RayTracingSceneFrame> frame =
             AddRayTracingScenePass( graph, required, m_SceneRows, *m_Target, m_DynamicBlas, !m_DynamicBuilds.empty(),
                                     m_GpuInstanceRows.get(), !build );
        if ( !frame )
            return Common::MakeError( frame.GetError() );
        m_Frame = frame.GetValue();
        if ( m_Frame.Built )
        {
            if ( m_Frame.Updated )
            {
                ++m_TlasUpdates;
                ++m_UpdatesSinceBuild;
            }
            else
            {
                ++m_TlasFullBuilds;
                m_UpdatesSinceBuild = 0;
                m_BuildPending      = false;
            }
            const Common::ResultStr<RayTracingMetadataFrame> metadata = AddRayTracingMetadataUpload(
                 graph, m_Metadata->Metadata, m_GeometryUpload, m_MaterialUpload, *m_Target );
            if ( !metadata )
            {
                m_Frame.Built = false; // no reader may bind metadata this graph does not hold
                return Common::MakeError( metadata.GetError() );
            }
            m_Frame.Metadata = metadata.GetValue();
        }

        m_Stats.Built           = m_Frame.Built;
        m_Stats.InstancesByKind = m_Instances.InstancesByKind;
        m_Stats.SkippedByReason = m_Instances.Skipped;
        // The distinct BLASes the TLAS instances: collected again only when the list was laid out anew or the
        // GPU-written rows trace other BLASes (a kept list's instances trace the BLAS they traced), summed each
        // frame.
        if ( !m_TracedGeometryValid || m_TracedGpuRowsKey != m_LastGpuRowsKey )
        {
            DESERT_PROFILE_SCOPE( "RayTracingScene: TracedBlas" );
            std::unordered_set<const void*> traced;
            m_TracedGeometry.clear();
            for ( const RayTracingInstance& instance : m_Instances.Instances )
                if ( traced.insert( instance.Geometry ).second )
                    m_TracedGeometry.push_back(
                         static_cast<const RayTracingGeometryResource*>( instance.Geometry ) );
            const auto collect = [&]( const uint32_t primitive )
            {
                if ( const void* geometry = m_Gather.Primitives[primitive].Geometry;
                     geometry != nullptr && traced.insert( geometry ).second )
                    m_TracedGeometry.push_back( static_cast<const RayTracingGeometryResource*>( geometry ) );
            };
            // RT-PRESS-LAZY: a grass blade level's pressed BLASes are traced by its rows the field presses - laid
            // out only while a press is live (PrepareVariety), so they count exactly then.
            for ( const RayTracingGpuInstanceSource& source : m_Gather.GpuInstanced )
            {
                collect( source.Primitive );
                if ( source.PressedPrimitive != kNoPressedPrimitive &&
                     static_cast<std::size_t>( source.PressedPrimitive ) + kRayTracingBladePressSteps <=
                          m_Gather.Primitives.size() )
                    for ( uint32_t k = 0; k < kRayTracingBladePressSteps; ++k )
                        collect( source.PressedPrimitive + k );
            }
            m_TracedGeometryValid = true;
            m_TracedGpuRowsKey    = m_LastGpuRowsKey;
        }
        for ( const RayTracingGeometryResource* geometry : m_TracedGeometry )
            m_Stats.TracedBlasBytes += geometry->GetMemoryBytes();
        m_Stats.VariantBlasBytes                    = cache.GetVariants().GetMemoryBytes();
        m_Stats.ProceduralBlasBytes                 = cache.GetProcedural().GetMemoryBytes();
        const RayTracingSkinCache::MemoryBytes skin = cache.GetSkinCache().GetMemoryBytes();
        m_Stats.SkinCacheBlasBytes                  = skin.Blas;
        m_Stats.SkinCachePositionsBytes             = skin.Positions;
        m_Stats.TlasBytes                           = m_Target->GetMemoryBytes();
        m_Stats.TlasInstanceBytes                   = m_Frame.InstanceBytes;
        m_Stats.PrimitiveInstanceBytes              = m_Frame.PrimitiveInstanceBytes;
        m_Stats.TlasScratchBytes                    = m_Frame.ScratchBytes;
        m_Stats.SegmentsWithoutOpacity              = m_Metadata->SegmentsWithoutOpacity;
        m_Stats.DynamicScratchBytes                 = dynamicScratch.GetValue();
        m_Stats.SkinCacheEntries     = static_cast<uint32_t>( cache.GetSkinCache().GetEntryCount() );
        const System::DisplacementStats displaced = cache.GetDisplacement().GetStats();
        m_Stats.DisplacedBufferBytes   = displaced.BufferBytes;
        m_Stats.DisplacedTopologyBytes = displaced.TopologyBytes;
        m_Stats.DisplacedEntries       = displaced.Entries;
        m_Stats.DisplacedGeometries    = displaced.Geometries;
        m_Stats.DisplacedLevelsLowered = displaced.LevelsLowered;
        m_Stats.DisplacedLevelsHeld    = displaced.LevelsHeld;
        m_Stats.LandscapeBuilt       = external.Built;
        m_Stats.LandscapeRefit       = external.Refit;
        m_Stats.LandscapeVertexBytes = external.VertexBytes;
        m_Stats.LandscapeBlasBytes   = external.BlasBytes;
        return BOOLSUCCESS;
    }
} // namespace Desert::Graphic::RayTracing

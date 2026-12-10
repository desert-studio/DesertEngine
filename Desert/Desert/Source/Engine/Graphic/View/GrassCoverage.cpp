#include "GrassCoverage.hpp"

#include <Engine/Core/ShaderCompiler/ShaderVariant.hpp>
#include <Engine/Generated/ShaderPushConstants.gen.hpp>
#include <Engine/Graphic/RDG/RDGBindingDecl.hpp>
#include <Engine/Graphic/RDG/RDGBuilder.hpp>
#include <Engine/Graphic/RDG/RDGPassBindings.hpp>
#include <Engine/Graphic/RDG/RDGShaderParameters.hpp>
#include <Engine/Graphic/Renderer.hpp>
#include <Engine/Graphic/ShaderBindingLayoutCache.hpp>
#include <Engine/Graphic/ViewTargetLayouts.hpp>
#include <Engine/Runtime/ResourceRegistry.hpp>
#include <Engine/Runtime/Services/Shader/ShaderService.hpp>

#include <array>
#include <bit>
#include <format>
#include <mutex>
#include <span>
#include <string>

namespace Desert::Graphic
{
    namespace
    {
        // The slot names each node binds, spelled once (RDGShaderParameters.hpp), checked against the program's
        // reflection where its pipeline is made.
        struct GrassCoverageSeedShaderParameters
        {
            DESERT_SHADER_PARAMETER( Sampler, PointClampSampler );
            DESERT_SHADER_PARAMETER( Texture, ViewDepthTexture );
            static constexpr std::array kAll{ RDG::Erase( PointClampSampler ), RDG::Erase( ViewDepthTexture ) };
        };

        struct GrassCoverageDepthFullShaderParameters
        {
            DESERT_SHADER_PARAMETER( Sampler, PointClampSampler );
            DESERT_SHADER_PARAMETER( Texture, CoveragePayloadTexture );
            DESERT_SHADER_PARAMETER( Texture, CoverageDepthTexture );
            static constexpr std::array kAll{ RDG::Erase( PointClampSampler ),
                                              RDG::Erase( CoveragePayloadTexture ),
                                              RDG::Erase( CoverageDepthTexture ) };
        };

        struct GrassCoverageDepthMajorityShaderParameters
        {
            DESERT_SHADER_PARAMETER( Sampler, PointClampSampler );
            DESERT_SHADER_PARAMETER( Texture, CoverageRecordTexture );
            DESERT_SHADER_PARAMETER( Texture, CoverageDepthTexture );
            static constexpr std::array kAll{ RDG::Erase( PointClampSampler ), RDG::Erase( CoverageRecordTexture ),
                                              RDG::Erase( CoverageDepthTexture ) };
        };

        struct GrassCoverageClassifyShaderParameters
        {
            DESERT_SHADER_PARAMETER( Sampler, PointClampSampler );
            DESERT_SHADER_PARAMETER( Texture, CoveragePayloadTexture );
            DESERT_SHADER_PARAMETER( Texture, CoverageDepthTexture );
            DESERT_SHADER_PARAMETER( StorageTexture, CoverageRecord );
            DESERT_SHADER_PARAMETER( StorageBuffer, Visibility );
            static constexpr std::array kAll{
                 RDG::Erase( PointClampSampler ), RDG::Erase( CoveragePayloadTexture ),
                 RDG::Erase( CoverageDepthTexture ), RDG::Erase( CoverageRecord ), RDG::Erase( Visibility ) };
        };

        struct GrassCoverageMergeShaderParameters
        {
            DESERT_SHADER_PARAMETER( Sampler, PointClampSampler );
            DESERT_SHADER_PARAMETER( Texture, CoverageRecordTexture );
            DESERT_SHADER_PARAMETER( Texture, GrassSurfaceATexture );
            DESERT_SHADER_PARAMETER( Texture, GrassSurfaceBTexture );
            DESERT_SHADER_PARAMETER( Texture, GrassSurfaceShadingWordTexture );
            DESERT_SHADER_PARAMETER( Texture, GrassSurfaceEmissiveTexture );
            DESERT_SHADER_PARAMETER( Texture, GrassSurfaceVelocityTexture );
            DESERT_SHADER_PARAMETER( Texture, GrassSurfaceThinTexture );
            DESERT_SHADER_PARAMETER( StorageTexture, GBufferA );
            DESERT_SHADER_PARAMETER( StorageTexture, GBufferB );
            DESERT_SHADER_PARAMETER( StorageTexture, GBufferShadingWord );
            DESERT_SHADER_PARAMETER( StorageTexture, GBufferEmissive );
            DESERT_SHADER_PARAMETER( StorageTexture, GBufferVelocity );
            DESERT_SHADER_PARAMETER( StorageTexture, GBufferThin );
            static constexpr std::array kAll{ RDG::Erase( PointClampSampler ),
                                              RDG::Erase( CoverageRecordTexture ),
                                              RDG::Erase( GrassSurfaceATexture ),
                                              RDG::Erase( GrassSurfaceBTexture ),
                                              RDG::Erase( GrassSurfaceShadingWordTexture ),
                                              RDG::Erase( GrassSurfaceEmissiveTexture ),
                                              RDG::Erase( GrassSurfaceVelocityTexture ),
                                              RDG::Erase( GrassSurfaceThinTexture ),
                                              RDG::Erase( GBufferA ),
                                              RDG::Erase( GBufferB ),
                                              RDG::Erase( GBufferShadingWord ),
                                              RDG::Erase( GBufferEmissive ),
                                              RDG::Erase( GBufferVelocity ),
                                              RDG::Erase( GBufferThin ) };
        };

        // The programs, one per node; each compiled once per sample count (GRASS_COVERAGE_SAMPLES).
        enum class ProgramKind : uint8_t
        {
            Seed,
            DepthFull,
            DepthMajority,
            Classify,
            Merge,
            Count
        };
        constexpr std::array<const char*, static_cast<size_t>( ProgramKind::Count )> kProgramNames{
             "GrassCoverageSeed", "GrassCoverageDepthFull", "GrassCoverageDepthMajority", "GrassCoverageClassify",
             "GrassCoverageMerge" };
        constexpr size_t kSampleCountVariants = 3; // 2, 4, 8

        constexpr const char* kSeedPassName     = "Grass: Coverage Seed";
        constexpr const char* kFullPassName     = "Grass: Coverage Depth Full";
        constexpr const char* kMajorityPassName = "Grass: Coverage Depth Majority";
        constexpr const char* kClassifyPassName = "Grass: Coverage Classify";
        constexpr const char* kMergePassName    = "Grass: Coverage Merge";

        constexpr uint32_t kCoverageGroupSize = 8; // GrassCoverageClassify / GrassCoverageMerge.shader: LocalSize(8, 8, 1)

        // GrassSurfaceLayout's colour slots, in its order (GBufferLayout: A, B, shading word, emissive, velocity,
        // thin mark): the transient names of the grass's own surface.
        constexpr std::array<const char*, 6> kSurfaceNames{ "Grass.SurfaceA",           "Grass.SurfaceB",
                                                            "Grass.SurfaceShadingWord", "Grass.SurfaceEmissive",
                                                            "Grass.SurfaceVelocity",    "Grass.SurfaceThin" };

        bool IsCoverageSampleCount( const uint32_t samples )
        {
            return samples == 2 || samples == 4 || samples == 8;
        }

        // Every sample count the raster runs at is a permutation the cook ships (ShaderVariant.hpp);
        // the one place its define is spelled, read by the program table and by ProgramVariants.
        Core::ShaderVariant CoverageVariant( const uint32_t samples )
        {
            return { .Defines = { std::format( "GRASS_COVERAGE_SAMPLES={}", samples ) }, .ShippedByCook = true };
        }

        size_t SampleIndex( const uint32_t samples )
        {
            return static_cast<size_t>( std::countr_zero( samples ) ) - 1;
        }

        uint32_t CoverageGroups( const uint32_t size )
        {
            return ( size + kCoverageGroupSize - 1 ) / kCoverageGroupSize;
        }

        // @p texture is a texture of this graph at @p extent, in @p format, with @p samples per pixel.
        Common::BoolResultStr CheckTexture( const RDG::Builder& graph, const std::string_view node,
                                            const std::string_view what, const RDG::TextureRef texture,
                                            const RDG::Extent3D& extent, const Core::Formats::ImageFormat format,
                                            const uint32_t samples )
        {
            if ( !texture.IsValid() )
                return Common::MakeFormattedError( "{}: {} is not a texture of this graph", node, what );
            const auto desc = graph.GetTextureDesc( texture );
            if ( !desc )
                return Common::MakeFormattedError( "{}: {}: {}", node, what, desc.GetError() );
            const RDG::TextureDesc& got = desc.GetValue();
            if ( got.Size.Width != extent.Width || got.Size.Height != extent.Height || got.Format != format ||
                 got.Samples != samples )
                return Common::MakeFormattedError(
                     "{}: {} is {}x{} in format {} at {} samples; the node needs {}x{} in format {} at {} samples",
                     node, what, got.Size.Width, got.Size.Height, static_cast<int>( got.Format ), got.Samples,
                     extent.Width, extent.Height, static_cast<int>( format ), samples );
            return BOOLSUCCESS;
        }

        // The targets' sample count and extent (Payload's), every coverage target checked against them.
        Common::ResultStr<RDG::Extent3D> CheckCoverageTargets( const RDG::Builder&         graph,
                                                               const std::string_view      node,
                                                               const GrassCoverageTargets& targets )
        {
            if ( !targets.IsValid() || !IsCoverageSampleCount( targets.Samples ) )
                return Common::MakeFormattedError<RDG::Extent3D>(
                     "{}: the coverage targets are not made (GrassCoverage::CreateTargets) - {} samples", node,
                     targets.Samples );
            const auto payload = graph.GetTextureDesc( targets.Payload );
            if ( !payload )
                return Common::MakeFormattedError<RDG::Extent3D>( "{}: Grass.CoveragePayload: {}", node,
                                                                  payload.GetError() );
            const RDG::Extent3D extent = payload.GetValue().Size;
            if ( const auto valid = CheckTexture( graph, node, "Grass.CoveragePayload", targets.Payload, extent,
                                                  kGrassCoveragePayload, targets.Samples );
                 !valid )
                return Common::MakeError<RDG::Extent3D>( valid.GetError() );
            if ( const auto valid = CheckTexture( graph, node, "Grass.CoverageDepth", targets.Depth, extent,
                                                  kGrassCoverageDepth, targets.Samples );
                 !valid )
                return Common::MakeError<RDG::Extent3D>( valid.GetError() );
            if ( const auto valid = CheckTexture( graph, node, "Grass.CoverageRecord", targets.Record, extent,
                                                  kGrassCoverageRecord, 1 );
                 !valid )
                return Common::MakeError<RDG::Extent3D>( valid.GetError() );
            return Common::MakeSuccess( extent );
        }

        // The view's depth: the G-buffer's, one sample, at the coverage's extent.
        Common::BoolResultStr CheckViewDepth( const RDG::Builder& graph, const std::string_view node,
                                              const RDG::TextureRef viewDepth, const RDG::Extent3D& extent )
        {
            return CheckTexture( graph, node, "the view depth", viewDepth, extent,
                                 ViewTargetFormats::kGBufferDepth, 1 );
        }
    } // namespace

    // One table entry: the program at one sample count, its binding layout and its pipeline, made on the node's
    // first record and kept for the owner's life (a function-local static would outlive the device).
    struct GrassCoverageProgram
    {
        std::shared_ptr<Shader>           Source;
        ShaderBindingLayoutCache          Layout;
        std::shared_ptr<GraphicsPipeline> Graphics;
        std::shared_ptr<ComputePipeline>  Compute;
    };

    struct GrassCoverageBuilt
    {
        std::shared_ptr<const RDG::ShaderBindingLayout> Layout;
        GraphicsPipeline*                               Graphics = nullptr;
        ComputePipeline*                                Compute  = nullptr;
    };

    struct GrassCoverage::Programs
    {
        std::mutex Mutex;
        std::array<std::array<GrassCoverageProgram, kSampleCountVariants>,
                   static_cast<size_t>( ProgramKind::Count )>
             Table;

        // The program of @p kind at @p samples with its pipeline; on a failure nothing is kept, the next record
        // asks again (the shader service keeps a compile refusal, so the ask is a lookup).
        Common::ResultStr<GrassCoverageBuilt> Get( const ProgramKind kind, const uint32_t samples,
                                                   const std::span<const RDG::ShaderParameter> parameters )
        {
            const std::lock_guard lock( Mutex );
            const char* const     name  = kProgramNames[static_cast<size_t>( kind )];
            GrassCoverageProgram& entry = Table[static_cast<size_t>( kind )][SampleIndex( samples )];
            if ( !entry.Source )
            {
                Runtime::ShaderService* service = Runtime::ResourceRegistry::GetShaderService();
                if ( !service )
                    return Common::MakeFormattedError<GrassCoverageBuilt>( "{}: no shader service", name );
                const Core::ShaderVariant variant = CoverageVariant( samples );
                const auto acquired = service->AcquireVariant( name, variant );
                if ( !acquired )
                    return Common::MakeFormattedError<GrassCoverageBuilt>(
                         "{} at {} samples: {} - expected Editor/Resources/Shaders/Programs/Grass/{}.shader", name,
                         samples, acquired.GetError(), name );
                const std::shared_ptr<Shader>& shader = acquired.GetValue();
                if ( const auto valid = entry.Layout.Validate( shader, parameters ); !valid )
                    return Common::MakeFormattedError<GrassCoverageBuilt>( "{}: {}", name, valid.GetError() );

                const std::string debugName = std::format( "{}x{}", name, samples );
                if ( kind == ProgramKind::Classify || kind == ProgramKind::Merge )
                {
                    const auto built = ComputePipeline::Create( { .Shader = shader, .DebugName = debugName } );
                    if ( !built )
                        return Common::MakeFormattedError<GrassCoverageBuilt>( "{}: {}", debugName,
                                                                               built.GetError() );
                    entry.Compute = built.GetValue();
                }
                else
                {
                    GraphicsPipelineSpecification spec;
                    spec.Shader            = shader;
                    spec.DebugName         = debugName;
                    spec.DepthTestEnabled  = true; // a depth write needs the test on
                    spec.DepthWriteEnabled = true;
                    if ( kind == ProgramKind::Seed )
                    {
                        // Every sample takes the view's depth, whatever was there.
                        spec.TargetLayout   = GrassCoverageRasterLayout( samples );
                        spec.DepthCompareOp = CompareOp::Always;
                    }
                    else
                    {
                        // The view's depth only moves nearer (VisibilityBuffer.cpp's VisibilityDepth node).
                        spec.TargetLayout   = GBufferDepthLayout();
                        spec.DepthCompareOp = DepthCompare::CloserOrEqual;
                    }
                    const auto built = GraphicsPipeline::Create( spec );
                    if ( !built )
                        return Common::MakeFormattedError<GrassCoverageBuilt>( "{}: {}", debugName,
                                                                               built.GetError() );
                    entry.Graphics = built.GetValue();
                }
                entry.Source = shader;
            }
            return Common::MakeSuccess( GrassCoverageBuilt{ .Layout   = entry.Layout.Get( entry.Source ),
                                                            .Graphics = entry.Graphics.get(),
                                                            .Compute  = entry.Compute.get() } );
        }
    };

    Common::ResultStr<uint32_t> ClampGrassCoverageSamples( const uint32_t asked,
                                                           const uint32_t deviceColorDepthSampleMask,
                                                           const bool     standardSampleLocations )
    {
        if ( !standardSampleLocations )
            return Common::MakeFormattedError<uint32_t>( "grass coverage: the device has no standard sample "
                                                         "locations, so the raster's samples are not the "
                                                         "positions Common/GrassCoverage.glslh mixes by" );
        if ( asked < kGrassCoverageMinSamples )
            return Common::MakeFormattedError<uint32_t>(
                 "grass coverage: {} samples asked; the coverage runs at {} "
                 "or more",
                 asked, kGrassCoverageMinSamples );
        // The mask is VkSampleCountFlags: the bit of a count is the count.
        for ( uint32_t count = kGrassCoverageMaxSamples; count >= kGrassCoverageMinSamples; count /= 2 )
            if ( count <= asked && ( deviceColorDepthSampleMask & count ) != 0 )
                return Common::MakeSuccess( count );
        return Common::MakeFormattedError<uint32_t>(
             "grass coverage: no count of 2, 4 or 8 at or under {} is in the device's colour and depth sample "
             "mask {:#x}",
             asked, deviceColorDepthSampleMask );
    }

    RenderTargetLayout GrassCoverageRasterLayout( const uint32_t samples )
    {
        return RenderTargetLayout{ { kGrassCoveragePayload }, kGrassCoverageDepth, samples };
    }

    RenderTargetLayout GrassSurfaceLayout()
    {
        // The G-buffer's slots and formats; its depth format is the grass material depth's too
        // (VirtualGeometry/VisibilityBuffer.cpp: ViewTargetFormats::kGBufferDepth).
        return GBufferLayout();
    }

    GrassCoverage::GrassCoverage() : m_Programs( std::make_unique<Programs>() )
    {
    }

    std::vector<Core::CookedProgramVariant> GrassCoverage::ProgramVariants()
    {
        std::vector<Core::CookedProgramVariant> variants;
        for ( const char* const name : kProgramNames )
            for ( const uint32_t samples : { 2u, 4u, 8u } )
                variants.push_back( { std::string( name ), CoverageVariant( samples ) } );
        return variants;
    }

    GrassCoverage::~GrassCoverage() = default;

    Common::ResultStr<GrassCoverageTargets> GrassCoverage::CreateTargets( RDG::Builder&       graph,
                                                                          const RDG::Extent3D renderExtent,
                                                                          const uint32_t      samples ) const
    {
        if ( !IsCoverageSampleCount( samples ) )
            return Common::MakeFormattedError<GrassCoverageTargets>(
                 "GrassCoverage::CreateTargets: {} samples; the coverage runs at 2, 4 or 8", samples );
        if ( renderExtent.Width == 0 || renderExtent.Height == 0 )
            return Common::MakeFormattedError<GrassCoverageTargets>(
                 "GrassCoverage::CreateTargets: the render extent {}x{} is empty", renderExtent.Width,
                 renderExtent.Height );

        GrassCoverageTargets targets;
        targets.Samples = samples;

        RDG::TextureDesc desc;
        desc.Size       = renderExtent;
        desc.Samples    = samples;
        desc.Format     = kGrassCoveragePayload;
        targets.Payload = graph.CreateTexture( desc, "Grass.CoveragePayload" );
        desc.Format     = kGrassCoverageDepth;
        targets.Depth   = graph.CreateTexture( desc, "Grass.CoverageDepth" );

        desc.Samples   = 1;
        desc.Format    = kGrassCoverageRecord;
        targets.Record = graph.CreateTexture( desc, "Grass.CoverageRecord" );

        const RenderTargetLayout        surface = GrassSurfaceLayout();
        std::array<RDG::TextureRef*, 6> slots{ &targets.SurfaceA,           &targets.SurfaceB,
                                               &targets.SurfaceShadingWord, &targets.SurfaceEmissive,
                                               &targets.SurfaceVelocity,    &targets.SurfaceThin };
        for ( size_t slot = 0; slot < slots.size(); ++slot )
        {
            desc.Format  = *surface.ColorFormats[slot];
            *slots[slot] = graph.CreateTexture( desc, kSurfaceNames[slot] );
        }
        return Common::MakeSuccess( targets );
    }

    Common::BoolResultStr GrassCoverage::AddSeed( RDG::Builder& graph, const GrassCoverageTargets& targets,
                                                  const RDG::TextureRef viewDepth ) const
    {
        const auto extent = CheckCoverageTargets( graph, kSeedPassName, targets );
        if ( !extent )
            return Common::MakeError( extent.GetError() );
        if ( const auto valid = CheckViewDepth( graph, kSeedPassName, viewDepth, extent.GetValue() ); !valid )
            return valid;
        const auto program =
             m_Programs->Get( ProgramKind::Seed, targets.Samples, GrassCoverageSeedShaderParameters::kAll );
        if ( !program )
            return Common::MakeFormattedError( "{}: {}", kSeedPassName, program.GetError() );
        const GrassCoverageBuilt built = program.GetValue();

        graph.AddPass(
             kSeedPassName, RDG::PassFlags::Raster,
             [&]( RDG::PassBuilder& pass )
             {
                 pass.Bindings( built.Layout, RDG::NoOtherRouteFill() )
                      .Sampler( GrassCoverageSeedShaderParameters::PointClampSampler,
                                RDG::SamplerDesc::PointClamp() )
                      .Texture( GrassCoverageSeedShaderParameters::ViewDepthTexture, viewDepth,
                                RDG::Access::SampledGraphics, RDG::SubresourceRange::All() );
                 // The full-screen triangle writes every sample of both: the payload's 0 and the view's depth.
                 pass.ColorTarget( 0, targets.Payload, RDG::LoadOp::DontCare() );
                 pass.DepthTarget( targets.Depth, RDG::LoadOp::DontCare(), true );
             },
             [pipeline = built.Graphics]( RDG::PassContext& context ) -> Common::BoolResultStr
             {
                 RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                 return Renderer::GetInstance().DrawFullscreen( bindings, *pipeline, nullptr );
             } );
        return BOOLSUCCESS;
    }

    Common::BoolResultStr GrassCoverage::AddDepth( RDG::Builder& graph, const GrassCoverageTargets& targets,
                                                   const RDG::TextureRef viewDepth, const GrassCoverageDepth which,
                                                   const char* const pass ) const
    {
        const bool        full = which == GrassCoverageDepth::Full;
        const std::string node = std::format( "{}{}", full ? kFullPassName : kMajorityPassName, pass ? pass : "" );
        if ( !pass )
            return Common::MakeFormattedError( "{}: the pass suffix is null; \"\" or \" Post-Occlusion\"", node );
        const auto extent = CheckCoverageTargets( graph, node, targets );
        if ( !extent )
            return Common::MakeError( extent.GetError() );
        if ( const auto valid = CheckViewDepth( graph, node, viewDepth, extent.GetValue() ); !valid )
            return valid;
        const auto program = full ? m_Programs->Get( ProgramKind::DepthFull, targets.Samples,
                                                     GrassCoverageDepthFullShaderParameters::kAll )
                                  : m_Programs->Get( ProgramKind::DepthMajority, targets.Samples,
                                                     GrassCoverageDepthMajorityShaderParameters::kAll );
        if ( !program )
            return Common::MakeFormattedError( "{}: {}", node, program.GetError() );
        const GrassCoverageBuilt built = program.GetValue();

        graph.AddPass(
             node, RDG::PassFlags::Raster,
             [&]( RDG::PassBuilder& builder )
             {
                 if ( full )
                     builder.Bindings( built.Layout, RDG::NoOtherRouteFill() )
                          .Sampler( GrassCoverageDepthFullShaderParameters::PointClampSampler,
                                    RDG::SamplerDesc::PointClamp() )
                          .Texture( GrassCoverageDepthFullShaderParameters::CoveragePayloadTexture,
                                    targets.Payload, RDG::Access::SampledGraphics, RDG::SubresourceRange::All() )
                          .Texture( GrassCoverageDepthFullShaderParameters::CoverageDepthTexture, targets.Depth,
                                    RDG::Access::SampledGraphics, RDG::SubresourceRange::All() );
                 else
                     builder.Bindings( built.Layout, RDG::NoOtherRouteFill() )
                          .Sampler( GrassCoverageDepthMajorityShaderParameters::PointClampSampler,
                                    RDG::SamplerDesc::PointClamp() )
                          .Texture( GrassCoverageDepthMajorityShaderParameters::CoverageRecordTexture,
                                    targets.Record, RDG::Access::SampledGraphics, RDG::SubresourceRange::All() )
                          .Texture( GrassCoverageDepthMajorityShaderParameters::CoverageDepthTexture,
                                    targets.Depth, RDG::Access::SampledGraphics, RDG::SubresourceRange::All() );
                 builder.DepthTarget( viewDepth, RDG::LoadOp::Load(), true );
             },
             [pipeline = built.Graphics]( RDG::PassContext& context ) -> Common::BoolResultStr
             {
                 RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                 return Renderer::GetInstance().DrawFullscreen( bindings, *pipeline, nullptr );
             } );
        return BOOLSUCCESS;
    }

    Common::BoolResultStr GrassCoverage::AddClassify( RDG::Builder& graph, const GrassCoverageTargets& targets,
                                                      const RDG::BufferRef visibilityWords, const uint32_t width,
                                                      const uint32_t height ) const
    {
        const auto extent = CheckCoverageTargets( graph, kClassifyPassName, targets );
        if ( !extent )
            return Common::MakeError( extent.GetError() );
        if ( !visibilityWords.IsValid() )
            return Common::MakeFormattedError( "{}: the grass visibility words are not a buffer of this graph",
                                               kClassifyPassName );
        if ( width != extent.GetValue().Width || height != extent.GetValue().Height )
            return Common::MakeFormattedError( "{}: the visibility words are {}x{}, the coverage targets {}x{}",
                                               kClassifyPassName, width, height, extent.GetValue().Width,
                                               extent.GetValue().Height );
        const auto program = m_Programs->Get( ProgramKind::Classify, targets.Samples,
                                              GrassCoverageClassifyShaderParameters::kAll );
        if ( !program )
            return Common::MakeFormattedError( "{}: {}", kClassifyPassName, program.GetError() );
        const GrassCoverageBuilt built = program.GetValue();

        graph.AddPass(
             kClassifyPassName, RDG::PassFlags::Compute,
             [&]( RDG::PassBuilder& pass )
             {
                 pass.Bindings( built.Layout, RDG::NoOtherRouteFill() )
                      .Sampler( GrassCoverageClassifyShaderParameters::PointClampSampler,
                                RDG::SamplerDesc::PointClamp() )
                      .Texture( GrassCoverageClassifyShaderParameters::CoveragePayloadTexture, targets.Payload,
                                RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                      .Texture( GrassCoverageClassifyShaderParameters::CoverageDepthTexture, targets.Depth,
                                RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                      .Storage( GrassCoverageClassifyShaderParameters::CoverageRecord, targets.Record,
                                RDG::Access::StorageWrite, 0 )
                      .Storage( GrassCoverageClassifyShaderParameters::Visibility, visibilityWords,
                                RDG::Access::StorageWrite );
             },
             [pipeline = built.Compute, width, height]( RDG::PassContext& context ) -> Common::BoolResultStr
             {
                 RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                 return Renderer::DispatchCompute( bindings, *pipeline, CoverageGroups( width ), CoverageGroups( height ), 1 );
             } );
        return BOOLSUCCESS;
    }

    Common::BoolResultStr GrassCoverage::AddMerge( RDG::Builder& graph, const GrassCoverageTargets& targets,
                                                   const GrassCoverageGBuffer& gbuffer, const float normalTurn ) const
    {
        const auto extent = CheckCoverageTargets( graph, kMergePassName, targets );
        if ( !extent )
            return Common::MakeError( extent.GetError() );
        // The footprint turn is a fraction (Common/GrassFootprint.glslh GrassFootprintNormal); a value outside it
        // is a lens the merge cannot shade, refused by name rather than clamped.
        if ( !( normalTurn >= 0.0f && normalTurn <= 1.0f ) )
            return Common::MakeFormattedError( "{}: the view's grass normal turn {} is not a fraction 0..1 "
                                               "(GrassFieldLens::NormalTurn)",
                                               kMergePassName, normalTurn );
        // The grass's surface and the G-buffer, slot by slot: GrassSurfaceLayout's formats, one sample, the
        // coverage's extent.
        const RenderTargetLayout             surface = GrassSurfaceLayout();
        const std::array<RDG::TextureRef, 6> grass{ targets.SurfaceA,           targets.SurfaceB,
                                                    targets.SurfaceShadingWord, targets.SurfaceEmissive,
                                                    targets.SurfaceVelocity,    targets.SurfaceThin };
        const std::array<RDG::TextureRef, 6> slots{ gbuffer.A,        gbuffer.B,        gbuffer.ShadingWord,
                                                    gbuffer.Emissive, gbuffer.Velocity, gbuffer.Thin };
        constexpr std::array<const char*, 6> kGBufferNames{
             "G-buffer A",        "G-buffer B",        "G-buffer shading word",
             "G-buffer emissive", "G-buffer velocity", "G-buffer thin mark" };
        for ( size_t slot = 0; slot < slots.size(); ++slot )
        {
            const Core::Formats::ImageFormat format = *surface.ColorFormats[slot];
            if ( const auto valid = CheckTexture( graph, kMergePassName, kSurfaceNames[slot], grass[slot],
                                                  extent.GetValue(), format, 1 );
                 !valid )
                return valid;
            if ( const auto valid = CheckTexture( graph, kMergePassName, kGBufferNames[slot], slots[slot],
                                                  extent.GetValue(), format, 1 );
                 !valid )
                return valid;
        }
        const auto program =
             m_Programs->Get( ProgramKind::Merge, targets.Samples, GrassCoverageMergeShaderParameters::kAll );
        if ( !program )
            return Common::MakeFormattedError( "{}: {}", kMergePassName, program.GetError() );
        const GrassCoverageBuilt built = program.GetValue();
        const RDG::Extent3D      size  = extent.GetValue();

        using Parameters = GrassCoverageMergeShaderParameters;
        graph.AddPass(
             kMergePassName, RDG::PassFlags::Compute,
             [&]( RDG::PassBuilder& pass )
             {
                 // StorageWrite is read-modify-write: A, B and emissive are mixed in place.
                 pass.Bindings( built.Layout, RDG::NoOtherRouteFill() )
                      .Sampler( Parameters::PointClampSampler, RDG::SamplerDesc::PointClamp() )
                      .Texture( Parameters::CoverageRecordTexture, targets.Record, RDG::Access::SampledCompute,
                                RDG::SubresourceRange::All() )
                      .Texture( Parameters::GrassSurfaceATexture, targets.SurfaceA, RDG::Access::SampledCompute,
                                RDG::SubresourceRange::All() )
                      .Texture( Parameters::GrassSurfaceBTexture, targets.SurfaceB, RDG::Access::SampledCompute,
                                RDG::SubresourceRange::All() )
                      .Texture( Parameters::GrassSurfaceShadingWordTexture, targets.SurfaceShadingWord,
                                RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                      .Texture( Parameters::GrassSurfaceEmissiveTexture, targets.SurfaceEmissive,
                                RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                      .Texture( Parameters::GrassSurfaceVelocityTexture, targets.SurfaceVelocity,
                                RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                      .Texture( Parameters::GrassSurfaceThinTexture, targets.SurfaceThin,
                                RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                      .Storage( Parameters::GBufferA, gbuffer.A, RDG::Access::StorageWrite, 0 )
                      .Storage( Parameters::GBufferB, gbuffer.B, RDG::Access::StorageWrite, 0 )
                      .Storage( Parameters::GBufferShadingWord, gbuffer.ShadingWord, RDG::Access::StorageWrite, 0 )
                      .Storage( Parameters::GBufferEmissive, gbuffer.Emissive, RDG::Access::StorageWrite, 0 )
                      .Storage( Parameters::GBufferVelocity, gbuffer.Velocity, RDG::Access::StorageWrite, 0 )
                      .Storage( Parameters::GBufferThin, gbuffer.Thin, RDG::Access::StorageWrite, 0 )
                      .PushConstants<ShaderPush::GrassCoverageMerge>();
             },
             [pipeline = built.Compute, size, push = ShaderPush::GrassCoverageMerge{ .NormalTurn = normalTurn }](
                  RDG::PassContext& context ) -> Common::BoolResultStr
             {
                 RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                 bindings.PushConstants( push );
                 return Renderer::DispatchCompute( bindings, *pipeline, CoverageGroups( size.Width ),
                                                   CoverageGroups( size.Height ), 1 );
             } );
        return BOOLSUCCESS;
    }
} // namespace Desert::Graphic

// TAA1-B, GRASS-TAA-ZERO: the engine's temporal upscaler against its contract (View/TemporalUpscaler.hpp,
// View/TemporalSuperResolution.hpp): TAA, TAAU and TSR are ONE chain (TemporalSuperResolution) under a quality
// policy per method - which method each object is, which splits it resolves, the quality it resolves with and the
// extents of the histories it declares — all device-free.
#include <Engine/Graphic/RDG/RDGBackend.hpp>
#include <Engine/Graphic/RDG/RDGBuilder.hpp>
#include <Engine/Graphic/RDG/RDGSystemTextures.hpp>
#include <Engine/Graphic/View/SpatialUpscale.hpp>
#include <Engine/Graphic/View/TemporalSuperResolution.hpp>
#include <Engine/Graphic/View/TemporalUpscaler.hpp>

#include <gtest/gtest.h>

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>

namespace
{
    using namespace Desert::Graphic;
    using namespace Desert::Graphic::RDG;
    using ::Common::Scalability::ScaleMode;

    // The resolved quality HistoryDescs reads its rows from (every row 0: TAA's history kernel quality 0).
    const ::Common::Scalability::ResolvedQuality kResolvedQuality{};
    using Desert::Core::Formats::ImageFormat;

    class FlatMemory final : public IMemoryRequirementsProvider
    {
    public:
        ::Common::ResultStr<MemoryRequirements> GetTextureRequirements( const TextureDesc& desc,
                                                                        uint32_t ) const override
        {
            return ::Common::MakeSuccess(
                 MemoryRequirements{ uint64_t{ desc.Size.Width } * desc.Size.Height * 8u, 256u, ~0u } );
        }
        ::Common::ResultStr<MemoryRequirements> GetBufferRequirements( const BufferDesc& desc,
                                                                       uint32_t ) const override
        {
            return ::Common::MakeSuccess( MemoryRequirements{ desc.Bytes, 256u, ~0u } );
        }
    };

    TextureDesc Tex2D( uint32_t width, uint32_t height, ImageFormat format )
    {
        TextureDesc desc;
        desc.Size   = { width, height, 1 };
        desc.Format = format;
        return desc;
    }

    ResolutionSplit Split( uint32_t render, uint32_t output, ScaleMode mode, int percent )
    {
        ResolutionSplit split;
        split.Render             = { render, render / 2 };
        split.Output             = { output, output / 2 };
        split.Mode               = mode;
        split.RenderScalePercent = percent;
        return split;
    }

    const ResolutionSplit kNative  = Split( 64, 64, ScaleMode::Native, 100 );
    const ResolutionSplit kUpscale = Split( 32, 64, ScaleMode::Upscale, 50 );
    const ResolutionSplit kSuper   = Split( 96, 64, ScaleMode::Supersample, 150 );

    // TAA1-B step 6: the one per-view resolution function and the two target sets it sizes. The path is what
    // Resolve hands a scene below 100 %: temporal AA (Resolve's step 5 makes the method TAA when it upscales).
    ::Common::Scalability::PathAntiAliasing TemporalPath()
    {
        return { .Method      = ::Common::Scalability::AntiAliasingMethod::TAA,
                 .Samples     = 1,
                 .PostProcess = ::Common::Scalability::AntiAliasingMethod::None };
    }

    TEST( TemporalUpscalerResolution, AtFiftyPercentTheRenderSetIsHalfAndTheOutputSetFull )
    {
        const auto taau     = CreateTemporalUpscaler( TemporalMethod::TAAU );
        const auto resolved = ResolveViewResolution( ViewExtent{ 1920, 1080 }, 50, std::nullopt, TemporalPath(),
                                                     [&]( TemporalMethod ) { return taau.get(); } );
        ASSERT_TRUE( resolved ) << resolved.GetError();
        EXPECT_EQ( resolved.GetValue().Method, TemporalMethod::TAAU );
        EXPECT_TRUE( resolved.GetValue().Clamped.empty() );
        EXPECT_EQ( ViewTargetSetExtent( ViewTargetSet::Render, resolved.GetValue().Split ),
                   ( ViewExtent{ 960, 540 } ) );
        EXPECT_EQ( ViewTargetSetExtent( ViewTargetSet::Output, resolved.GetValue().Split ),
                   ( ViewExtent{ 1920, 1080 } ) );
    }

    // The live bug at c57226960: the game setting at 100 % resolves Upscaler None; an editor viewport at 50 %
    // then asked SelectTemporalMethod for "50 % with Upscaler None" and the frame was refused (black viewport).
    // The view applies Resolve's rule (UpscalerForScale) to ITS percent: TAA below 100 % upscales with TAAU.
    TEST( TemporalUpscalerResolution, AViewportOverrideBelowTheSettingUpscalesByResolvesRule )
    {
        const auto taau     = CreateTemporalUpscaler( TemporalMethod::TAAU );
        const auto resolved = ResolveViewResolution( ViewExtent{ 1000, 1000 }, 100, 50, TemporalPath(),
                                                     [&]( TemporalMethod ) { return taau.get(); } );
        ASSERT_TRUE( resolved ) << resolved.GetError();
        EXPECT_EQ( resolved.GetValue().Split.Render, ( ViewExtent{ 500, 500 } ) );
        EXPECT_EQ( resolved.GetValue().Method, TemporalMethod::TAAU );
        // The frame's ViewInputs::Upscaler (SceneViewState::BeginFrame re-checks the split with it).
        EXPECT_EQ( resolved.GetValue().Upscaler, ::Common::Scalability::Upscaler::TAAU );
        EXPECT_TRUE( resolved.GetValue().Clamped.empty() );
    }

    // And the other way: a setting at 50 % (resolved TAAU) under a viewport at 100 % runs plain TAA at native.
    TEST( TemporalUpscalerResolution, AViewportOverrideAtNativeDropsTheSettingsUpscaler )
    {
        const auto taa      = CreateTemporalUpscaler( TemporalMethod::TAA );
        const auto resolved = ResolveViewResolution( ViewExtent{ 1000, 1000 }, 50, 100, TemporalPath(),
                                                     [&]( TemporalMethod ) { return taa.get(); } );
        ASSERT_TRUE( resolved ) << resolved.GetError();
        EXPECT_EQ( resolved.GetValue().Split.Render, ( ViewExtent{ 1000, 1000 } ) );
        EXPECT_EQ( resolved.GetValue().Method, TemporalMethod::TAA );
        EXPECT_EQ( resolved.GetValue().Upscaler, ::Common::Scalability::Upscaler::None );
    }

    // SCAL-SPATIAL1: below 100 % with no temporal method the spatial upscaler brings the view to the output -
    // Resolve's rule. Mutation: the old 100 % clamp keeps the render set full; a temporal method here is red.
    TEST( TemporalUpscalerResolution, AtFiftyPercentFxaaSplitsAndUpscalesSpatially )
    {
        const ::Common::Scalability::PathAntiAliasing fxaa{
             .Method      = ::Common::Scalability::AntiAliasingMethod::FXAA,
             .Samples     = 1,
             .PostProcess = ::Common::Scalability::AntiAliasingMethod::FXAA };
        const auto resolved =
             ResolveViewResolution( ViewExtent{ 1920, 1080 }, 100, 50, fxaa,
                                    []( TemporalMethod ) -> const ITemporalUpscaler* { return nullptr; } );
        ASSERT_TRUE( resolved ) << resolved.GetError();
        EXPECT_EQ( resolved.GetValue().Split.Mode, ScaleMode::Upscale );
        EXPECT_EQ( resolved.GetValue().Split.Render, ( ViewExtent{ 960, 540 } ) );
        EXPECT_EQ( resolved.GetValue().Split.Output, ( ViewExtent{ 1920, 1080 } ) );
        EXPECT_EQ( resolved.GetValue().Method, TemporalMethod::None );
        EXPECT_EQ( resolved.GetValue().Upscaler, ::Common::Scalability::Upscaler::Spatial );
        EXPECT_TRUE( resolved.GetValue().Clamped.empty() ) << resolved.GetValue().Clamped;
    }
} // namespace

// Mutations: CreateTemporalUpscaler(TAAU) returning a TAA object -> red; None returning an object -> red; TAA
// created as anything but the chain -> red.
TEST( TemporalUpscaler, CreateMakesOneObjectPerMethodAndNoneForNone )
{
    EXPECT_EQ( CreateTemporalUpscaler( TemporalMethod::None ), nullptr );
    const std::pair<TemporalMethod, std::string_view> methods[] = {
         { TemporalMethod::TAA, "TAA" }, { TemporalMethod::TAAU, "TAAU" }, { TemporalMethod::TSR, "TSR" } };
    for ( const auto& [method, name] : methods )
    {
        const auto upscaler = CreateTemporalUpscaler( method );
        ASSERT_NE( upscaler, nullptr ) << name;
        EXPECT_NE( dynamic_cast<const TemporalSuperResolution*>( upscaler.get() ), nullptr )
             << name << " resolves through the one temporal history chain";
        EXPECT_EQ( upscaler->Method(), method );
        EXPECT_EQ( upscaler->DebugName(), name );
    }
}

// The contract's Supports: TAA Native and Supersample, TAAU Upscale, TSR Upscale and Native.
TEST( TemporalUpscaler, EachMethodSupportsExactlyItsSplits )
{
    const TemporalSuperResolution taa( TemporalMethod::TAA );
    const TemporalSuperResolution taau( TemporalMethod::TAAU );
    const TemporalSuperResolution tsr( TemporalMethod::TSR );
    EXPECT_TRUE( taa.Supports( kNative ) );
    EXPECT_TRUE( taa.Supports( kSuper ) );
    EXPECT_FALSE( taa.Supports( kUpscale ) );
    EXPECT_TRUE( taau.Supports( kUpscale ) );
    EXPECT_FALSE( taau.Supports( kNative ) );
    EXPECT_FALSE( taau.Supports( kSuper ) );
    EXPECT_TRUE( tsr.Supports( kUpscale ) );
    EXPECT_TRUE( tsr.Supports( kNative ) );
    EXPECT_FALSE( tsr.Supports( kSuper ) );
}

// Mutation: the TAA preset reading an r.TSR.* row other than the reprojection field, a rejection row left on, or the history on the grid -> red.
TEST( TemporalUpscaler, TaaAndTaauResolveWithTheTaaPreset )
{
    ::Common::Scalability::ResolvedQuality quality;
    quality.Values[static_cast<std::size_t>( ::Common::Scalability::Parameter::TemporalAAQuality )] = 2;
    const TsrQuality taa = ReadTaaQuality( quality );
    EXPECT_EQ( taa.HistoryScreenPercentage, kTaaHistoryScreenPercentage );
    EXPECT_GT( kTaaHistoryScreenPercentage, 100 ) << "a render-grid history drifts under fractional reprojection";
    EXPECT_EQ( taa.HistoryUpdateQuality, 2 );
    EXPECT_FALSE( taa.ShadingRejectionFlickering );
    EXPECT_EQ( taa.RejectionAntiAliasing, 0 );
    EXPECT_EQ( taa.ReprojectionField, ReadTsrQuality( quality ).ReprojectionField );
    EXPECT_FALSE( taa.Resurrection );
    EXPECT_FALSE( taa.ThinGeometryDetection );
    for ( const TemporalMethod method : { TemporalMethod::TAA, TemporalMethod::TAAU } )
    {
        const TsrQuality of = TemporalQualityOf( method, quality );
        EXPECT_EQ( of.HistoryScreenPercentage, taa.HistoryScreenPercentage );
        EXPECT_EQ( of.HistoryUpdateQuality, taa.HistoryUpdateQuality );
        EXPECT_EQ( of.RejectionAntiAliasing, taa.RejectionAntiAliasing );
        EXPECT_EQ( of.Resurrection, taa.Resurrection );
    }
    const TsrQuality tsr = ReadTsrQuality( quality );
    const TsrQuality of  = TemporalQualityOf( TemporalMethod::TSR, quality );
    EXPECT_EQ( of.HistoryScreenPercentage, tsr.HistoryScreenPercentage );
    EXPECT_EQ( of.HistoryUpdateQuality, tsr.HistoryUpdateQuality );
    EXPECT_EQ( of.Resurrection, tsr.Resurrection );
}

// The contract's extents. Mutation: Supersample resolving on the output grid (SupersampleResolve would get an
// output-sized image), or a history below the resolve grid -> red.
TEST( TemporalUpscaler, TheChainResolvesOnTheRenderGridOnlyUnderSupersample )
{
    EXPECT_EQ( TsrResolveExtent( kNative ), ( Extent3D{ 64, 32, 1 } ) );
    EXPECT_EQ( TsrResolveExtent( kUpscale ), ( Extent3D{ 64, 32, 1 } ) ) << "TAAU reconstructs the OUTPUT";
    EXPECT_EQ( TsrResolveExtent( kSuper ), ( Extent3D{ 96, 48, 1 } ) ) << "under SSAA the downsample follows";

    const TsrQuality taa = ReadTaaQuality( kResolvedQuality );
    EXPECT_EQ( TsrHistoryExtent( kNative, taa ), ( Extent3D{ 128, 64, 1 } ) );
    EXPECT_EQ( TsrHistoryExtent( kUpscale, taa ), ( Extent3D{ 128, 64, 1 } ) );
    EXPECT_EQ( TsrHistoryExtent( kSuper, taa ), ( Extent3D{ 128, 64, 1 } ) );
    TsrQuality grid              = taa;
    grid.HistoryScreenPercentage = 100;
    EXPECT_EQ( TsrHistoryExtent( kNative, grid ), ( Extent3D{ 64, 32, 1 } ) );
    EXPECT_EQ( TsrHistoryExtent( kSuper, grid ), ( Extent3D{ 96, 48, 1 } ) ) << "never below the render grid";
}

// The chain's histories under the TAA preset (TemporalSuperResolution.hpp SIX HISTORIES): the colour history at
// the history extent, the guide and moire histories at the render extent, the temporal cycle's three at the
// history extent; no resurrection frame and no coverage history (their rows are off). Mutation: TAA keeping a
// history of its own, or the colour history on the render grid -> red.
TEST( TemporalUpscaler, TaaHistoriesAreTheChainsAtTheTaaHistoryExtent )
{
    const TemporalSuperResolution taa( TemporalMethod::TAA );
    const TemporalSuperResolution taau( TemporalMethod::TAAU );
    const TsrQuality              preset = ReadTaaQuality( kResolvedQuality );
    const std::pair<const TemporalSuperResolution*, ResolutionSplit> cases[] = {
         { &taa, kNative }, { &taa, kSuper }, { &taau, kUpscale } };
    for ( const auto& [upscaler, split] : cases )
    {
        const auto descs = upscaler->HistoryDescs( split, kResolvedQuality );
        ASSERT_EQ( descs.size(), 6u ) << upscaler->DebugName();
        const Extent3D history = TsrHistoryExtent( split, preset );
        const Extent3D render{ split.Render.Width, split.Render.Height, 1 };
        EXPECT_EQ( descs[0].Desc.Size, history ) << upscaler->DebugName();
        EXPECT_EQ( descs[0].Desc.Format, ImageFormat::RGBA16F );
        EXPECT_EQ( descs[1].Desc.Size, render );
        EXPECT_EQ( descs[2].Desc.Size, render );
        for ( std::size_t i = 3; i < descs.size(); ++i )
            EXPECT_EQ( descs[i].Desc.Size, history ) << descs[i].Name;
        for ( const HistoryTextureDesc& desc : descs )
            EXPECT_EQ( std::string_view( desc.Name ).rfind( "TSR.", 0 ), 0u ) << desc.Name << ": the chain's name";
    }
}

// SCAL-SPATIAL1: which frames sharpen and upscale spatially. Mutation: SharpenRuns ignoring the percent, or
// sharpening a native FXAA frame (nothing resolved it), or IsSpatialUpscale true under TAAU -> red.
TEST( SpatialUpscale, SharpenFollowsAResolveAndSpatialIsUpscaleWithoutATemporalMethod )
{
    ViewFrame spatial;
    spatial.Split  = kUpscale;
    spatial.Method = TemporalMethod::None;
    ViewFrame taau = spatial;
    taau.Method    = TemporalMethod::TAAU;
    ViewFrame nativeFxaa;
    nativeFxaa.Split    = kNative;
    ViewFrame nativeTaa = nativeFxaa;
    nativeTaa.Method    = TemporalMethod::TAA;
    EXPECT_TRUE( IsSpatialUpscale( spatial ) );
    EXPECT_FALSE( IsSpatialUpscale( taau ) );
    EXPECT_FALSE( IsSpatialUpscale( nativeFxaa ) );
    EXPECT_TRUE( SharpenRuns( spatial, 20 ) );
    EXPECT_TRUE( SharpenRuns( taau, 20 ) );
    EXPECT_TRUE( SharpenRuns( nativeTaa, 1 ) );
    EXPECT_FALSE( SharpenRuns( nativeFxaa, 100 ) );
    EXPECT_FALSE( SharpenRuns( taau, 0 ) );
}

// SCAL-SPATIAL1 graph census: the spatial upscale is one compute node reading the render-extent scene colour and
// writing an output-extent transient; the sharpen is one compute node reading that and writing its own.
// Mutation: either node sized at the render extent, a missing sampled read or storage write, or a node name
// other than the one SceneRenderer's census and the profiler read -> red.
TEST( SpatialUpscale, TheNodesReadTheResolvedColourAndWriteTheOutputExtent )
{
    ExternalTexture black{ Tex2D( 1, 1, ImageFormat::RGBA8F ), Access::SampledGraphics };
    ExternalTexture white{ Tex2D( 1, 1, ImageFormat::RGBA8F ), Access::SampledGraphics };
    ExternalTexture blackCube{ Tex2D( 1, 1, ImageFormat::RGBA8F ), Access::SampledGraphics };
    ExternalTexture postOut{ Tex2D( kUpscale.Output.Width, kUpscale.Output.Height, ImageFormat::RGBA16F ),
                             Access::None };
    Builder         graph{ "spatial-upscale" };
    RegisterSystemTextures( graph, black, white, blackCube );
    const TextureRef scene = graph.CreateTexture(
         Tex2D( kUpscale.Render.Width, kUpscale.Render.Height, ImageFormat::RGBA16F ), "SceneColor" );
    graph.AddPass(
         "Scene", PassFlags::Raster,
         [&]( PassBuilder& pass ) { pass.ColorTarget( 0, scene, LoadOp::ClearColor( 0.0f, 0.0f, 0.0f, 0.0f ) ); },
         []( PassContext& ) -> ::Common::BoolResultStr { return BOOLSUCCESS; } );
    ViewFrame view;
    view.Split  = kUpscale;
    view.Method = TemporalMethod::None;

    const SpatialUpscale spatial;
    const Sharpen        sharpen;
    const auto           upscaled = spatial.AddPasses( graph, view, scene );
    ASSERT_TRUE( upscaled.IsSuccess() ) << upscaled.GetError();
    const auto sharpened = sharpen.AddPasses( graph, view, upscaled.GetValue(), 50 );
    ASSERT_TRUE( sharpened.IsSuccess() ) << sharpened.GetError();
    for ( const TextureRef ref : { upscaled.GetValue(), sharpened.GetValue() } )
    {
        const auto desc = graph.GetTextureDesc( ref );
        ASSERT_TRUE( desc.IsSuccess() );
        EXPECT_EQ( desc.GetValue().Size, ( Extent3D{ kUpscale.Output.Width, kUpscale.Output.Height, 1 } ) );
    }
    graph.Extract( sharpened.GetValue(), postOut, Access::SampledCompute );

    const auto compiled = graph.Compile( FlatMemory{} );
    ASSERT_TRUE( compiled.IsSuccess() ) << compiled.GetError();
    const CompileResult& result = compiled.GetValue();
    EXPECT_TRUE( result.Faults.empty() ) << result.Faults.front().PassName << ": " << result.Faults.front().Reason;
    const auto accessOf = [&]( const char* passName, TextureRef resource )
    {
        uint32_t mask = MemoryAccess_None;
        if ( const CompiledPass* pass = result.FindPass( passName ) )
            for ( const Barrier& barrier : pass->Barriers )
                if ( barrier.Kind == RDG::ResourceKind::Texture && barrier.Resource == resource.Index )
                    mask |= barrier.After.Memory;
        return mask;
    };
    ASSERT_NE( result.FindPass( "SpatialUpscale" ), nullptr );
    ASSERT_NE( result.FindPass( "Sharpen" ), nullptr );
    EXPECT_TRUE( accessOf( "SpatialUpscale", scene ) & MemoryAccess_ShaderSampledRead );
    EXPECT_TRUE( accessOf( "SpatialUpscale", upscaled.GetValue() ) & MemoryAccess_ShaderStorageWrite );
    EXPECT_TRUE( accessOf( "Sharpen", upscaled.GetValue() ) & MemoryAccess_ShaderSampledRead );
    EXPECT_TRUE( accessOf( "Sharpen", sharpened.GetValue() ) & MemoryAccess_ShaderStorageWrite );

    // Not a spatial frame (a temporal method resolves it): the upscale refuses by name.
    ViewFrame taau     = view;
    taau.Method        = TemporalMethod::TAAU;
    const auto refused = spatial.AddPasses( graph, taau, scene );
    ASSERT_FALSE( refused.IsSuccess() );
    EXPECT_NE( refused.GetError().find( "not a spatial upscale" ), std::string::npos ) << refused.GetError();
}

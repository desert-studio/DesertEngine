#include <Engine/Assets/ContentWork.hpp>

#include <Engine/Assets/SyncLoadLedger.hpp>
#include <Engine/Core/Scene.hpp>
#include <Engine/Graphic/PipelineBuilds.hpp>
#include <Engine/Graphic/ReflectionCaptures/ReflectionCaptureRenderer.hpp>
#include <Engine/Graphic/SceneRenderState.hpp>
#include <Engine/Runtime/ResourceRegistry.hpp>
#include <Engine/Runtime/Services/Texture/TextureService.hpp>

#include <algorithm>
#include <format>

namespace Desert::Assets
{
    namespace
    {
        // The scene's reflection captures still owe their first fill
        // (ReflectionCaptureRenderer::FirstFillPending). A scene with no renderer state yet has no captures to
        // wait for.
        size_t ReflectionFillOf( const Core::Scene* scene )
        {
            if ( scene == nullptr || scene->GetRenderState() == nullptr )
                return 0;
            return Graphic::RenderStateOf( *scene ).GetReflectionCaptures().FirstFillPending() ? 1 : 0;
        }
    } // namespace

    ContentWork ContentWorkNow( const Core::Scene* scene )
    {
        const auto& loader    = AsyncAssetLoader::Get();
        const auto& pipelines = Graphic::PipelineBuilds::Get();
        const auto* textures  = Runtime::ResourceRegistry::GetTextureService();

        ContentWork work;
        work.Reads             = loader.Outstanding();
        work.EnginePipelines   = pipelines.Pending( Graphic::PipelineRole::Engine );
        work.MaterialPipelines = pipelines.Pending( Graphic::PipelineRole::Material );
        work.TextureMoves      = textures->PendingMoves();
        work.ReflectionFill    = ReflectionFillOf( scene );
        work.Outstanding =
             work.Reads + work.EnginePipelines + work.MaterialPipelines + work.TextureMoves + work.ReflectionFill;
        work.Started = loader.StartedCount() + pipelines.Started( Graphic::PipelineRole::Engine ) +
                       pipelines.Started( Graphic::PipelineRole::Material ) + textures->RaisesBegun();
        return work;
    }

    std::string ContentWorkCensus( const ContentWork& work )
    {
        return std::format(
             "reads {}, engine pipelines {}, material pipelines {}, texture moves {}, reflection fill {}",
             work.Reads, work.EnginePipelines, work.MaterialPipelines, work.TextureMoves, work.ReflectionFill );
    }

    ContentCounters ContentCountersNow()
    {
        ContentCounters counters;
        counters.AssetReads        = AsyncAssetLoader::Get().StartedCount();
        counters.MipRaises         = Runtime::ResourceRegistry::GetTextureService()->RaisesBegun();
        counters.InFrameSyncLoads  = SyncLoadLedger::InFrameLoads();
        counters.MaterialPipelines = Graphic::PipelineBuilds::Get().Started( Graphic::PipelineRole::Material );
        return counters;
    }

    ContentProgressLine ContentProgressSince( const LoadProgress& now, const uint64_t finishedBefore,
                                              const ContentWork& work )
    {
        ContentProgressLine line;
        line.Total = static_cast<size_t>( now.Started - std::min( finishedBefore, now.Started ) );
        line.Done  = static_cast<size_t>( now.Finished - std::min( finishedBefore, now.Finished ) );
        // Once every read of this load has returned, the line names the first part still outstanding (in
        // ContentWork's order) instead of freezing on the last file read.
        if ( line.Done >= line.Total )
        {
            if ( work.EnginePipelines > 0 )
                line.Item = std::format( "Engine pipelines: {} compiling", work.EnginePipelines );
            else if ( work.MaterialPipelines > 0 )
                line.Item = std::format( "Material pipelines: {} compiling", work.MaterialPipelines );
            else if ( work.TextureMoves > 0 )
                line.Item = std::format( "Texture mips: {} streaming", work.TextureMoves );
            else if ( work.ReflectionFill > 0 )
                line.Item = "Reflection captures: first fill";
        }
        if ( line.Item.empty() && !now.Current.empty() )
            line.Item = std::format( "{} {}", AssetTypeName( now.CurrentType ), now.Current );
        return line;
    }

    ContentProgressLine ContentProgressNow( const uint64_t finishedBefore, const Core::Scene* scene )
    {
        return ContentProgressSince( AsyncAssetLoader::Get().Progress(), finishedBefore, ContentWorkNow( scene ) );
    }
} // namespace Desert::Assets

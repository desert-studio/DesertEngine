#include "DeferredLightingRenderer.hpp"

#include <Common/Core/JobSystem.hpp>

namespace Desert::Graphic::System
{
    // The queued permutations go to the JobSystem as one wave: the job reads no member, only its own copy of the
    // variants (ShaderService::AcquireVariant may be asked from any thread).
    void DeferredLightingRenderer::LaunchVariants()
    {
        if ( m_QueuedVariants.empty() )
            return;
        std::vector<Core::ShaderVariant> variants;
        variants.reserve( m_QueuedVariants.size() );
        for ( const VariantRequest& request : m_QueuedVariants )
            variants.push_back( request.Variant );
        VariantWave wave;
        wave.Requests = std::move( m_QueuedVariants );
        m_QueuedVariants.clear();
        wave.Shaders = ::Common::JobSystem::Get().Async(
             [variants = std::move( variants )]() noexcept -> VariantAnswers
             {
                 const auto     start = std::chrono::steady_clock::now();
                 VariantAnswers answers;
                 answers.Shaders.reserve( variants.size() );
                 for ( const Core::ShaderVariant& variant : variants )
                     answers.Shaders.push_back( Runtime::AcquireShaderVariant( "DeferredLighting", variant ) );
                 answers.WorkerMs =
                      std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() - start ).count();
                 return answers;
             } );
        m_VariantWaves.push_back( std::move( wave ) );
    }

    // A wave that answered is landed on the owning thread: each slot still holding its ticket gets its pipeline
    // submitted (CreateAsync) or its refusal said; one line per wave names what it cost on either side (D7).
    void DeferredLightingRenderer::LandVariants()
    {
        for ( auto wave = m_VariantWaves.begin(); wave != m_VariantWaves.end(); )
        {
            if ( wave->Shaders.wait_for( std::chrono::seconds( 0 ) ) != std::future_status::ready )
            {
                ++wave;
                continue;
            }
            const auto     landStart = std::chrono::steady_clock::now();
            VariantAnswers answers   = wave->Shaders.get();
            std::size_t    landed    = 0;
            for ( std::size_t i = 0; i < wave->Requests.size(); ++i )
            {
                const VariantRequest& request = wave->Requests[i];
                CompositeProgram&     program = *request.Slot;
                if ( program.Queued != request.Ticket )
                    continue;
                program.Queued                    = 0;
                const Common::BoolResultStr built = [&]() -> Common::BoolResultStr
                {
                    if ( !answers.Shaders[i] )
                        return Common::MakeError( answers.Shaders[i].GetError() );
                    program.Shader = answers.Shaders[i].ExtractValue();
                    return BuildPipeline( program, request.Layout, request.Name );
                }();
                if ( !built )
                {
                    LOG_ERROR( "Deferred lighting: {}: {} ({})", request.Name, built.GetError(),
                               request.Consequence );
                }
                else
                    ++landed;
            }
            LOG_INFO(
                 "[DeferredLighting] {} of {} permutation(s) landed: shaders {:.1f} ms on a worker, pipelines "
                 "submitted in {:.1f} ms here",
                 landed, wave->Requests.size(), answers.WorkerMs,
                      std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() - landStart ).count() );
            wave = m_VariantWaves.erase( wave );
        }
    }
} // namespace Desert::Graphic::System

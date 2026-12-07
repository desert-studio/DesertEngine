#include "BootContent.hpp"

#include <Engine/Animation/AnimationLibrary.hpp>
#include <Engine/Assets/ContentRegistry.hpp>
#include <Engine/Assets/ShaderBoot.hpp>
#include <Engine/Assets/StringTableSource.hpp>
#include <Engine/Audio/SoundClassRegistry.hpp>

#include <chrono>

namespace Desert::Assets
{
    // ONE IMPLEMENTATION: the editor and the tools block on the same ShaderBoot the Runtime advances by slices. A
    // deadline in the far future makes each Advance wait for its workers rather than spin (ShaderBoot.cpp).
    Common::BoolResultStr CompileShaders( const std::shared_ptr<AssetManager>& manager,
                                          Core::StartupProgress*               progress )
    {
        ShaderBoot boot( manager, progress );
        for ( ;; )
        {
            const auto advanced = boot.Advance( std::chrono::steady_clock::time_point::max() );
            if ( !advanced )
                return Common::MakeError( advanced.GetError() );
            if ( advanced.GetValue() == Core::StepState::Done )
                return BOOLSUCCESS;
        }
    }

    void IndexAnimationClips( AssetManager& manager, Animation::AnimationLibrary& library )
    {
        // The registry's own clip count is what PopulateLibrary is given: it is how "this project has no clips"
        // is told apart from "the clips never arrived" (see PopulateLibrary).
        const std::size_t clipRows = ContentRegistry::Rows( Common::Content::ContentKind::Animation ).size();
        if ( const auto populated = Animation::PopulateLibrary( manager, library, clipRows ); !populated )
            LOG_ERROR( "[AnimationLibrary] {}", populated.GetError() );
    }

    void RequestStringTables( const std::weak_ptr<AssetManager>& manager )
    {
        if ( const auto begun = BeginStringTables( manager ); !begun )
            LOG_ERROR( "[Localization] {}", begun.GetError() );
    }

    Common::BoolResultStr LoadSoundClasses( Audio::SoundClassRegistry& registry, AssetManager& manager )
    {
        return registry.Load( manager );
    }
} // namespace Desert::Assets

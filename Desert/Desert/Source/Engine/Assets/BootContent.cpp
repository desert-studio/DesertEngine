#include "BootContent.hpp"

#include <Engine/Animation/AnimationLibrary.hpp>
#include <Engine/Assets/ContentRegistry.hpp>
#include <Engine/Assets/Shader/ShaderAsset.hpp>
#include <Engine/Assets/StringTableSource.hpp>
#include <Engine/Audio/SoundClassRegistry.hpp>
#include <Engine/Core/ShaderCompiler/DShader/DShaderParser.hpp>
#include <Engine/Core/ShaderCompiler/ShaderMapBuild.hpp>
#include <Engine/Core/ShaderCompiler/ShaderSpirvCache.hpp>
#include <Engine/Core/StartupProgress.hpp>
#include <Projects/ProjectContext.hpp>
#include <Engine/Runtime/ResourceRegistry.hpp>

#include <Common/Content/ContentScan.hpp>
#include <Common/Core/Constants.hpp>

#include <algorithm>
#include <chrono>
#include <format>
#include <Engine/Runtime/Services/Material/MaterialService.hpp>
#include <Engine/Runtime/Services/Shader/ShaderService.hpp>

namespace Desert::Assets
{
    namespace
    {
        // A phase the host's plan does not hold is a plan defect, said once; the compile goes on uncounted.
        void BeginShaderPhase( Core::StartupProgress* progress, const std::string_view key )
        {
            if ( !progress )
                return;
            if ( const auto begun = progress->BeginPhase( key ); !begun )
                LOG_ERROR( "[BootContent] the startup progress refused phase '{}': {}", key, begun.GetError() );
        }
    } // namespace

    Common::BoolResultStr CompileShaders( const std::shared_ptr<AssetManager>& manager,
                                          Core::StartupProgress*               progress )
    {
        if ( !manager )
            return Common::MakeError(
                 std::string( "[BootContent] no asset manager to create the shaders in; none compiled" ) );
        bool stopped = false;

        // Timed as a phase: Register() builds every stage of every pass, so this is the whole "shader startup
        // cost" in one number.
        const auto start   = std::chrono::steady_clock::now();
        double     assetMs = 0.0;

        // 1. THE ASSETS, on this thread: AssetManager is not for workers. The engine root's rows first, then the
        // project's, each in registry order. Who holds a program name is ShaderService::Register's rule whatever
        // the order (an engine file takes its name from a project file); registering the engine first only means
        // a colliding project file is refused outright here, never registered and then evicted.
        auto rows = ContentRegistry::FilesOfKind( Common::Content::ContentKind::Shader );
        std::stable_partition( rows.begin(), rows.end(),
                               []( const std::filesystem::path& row ) {
                                   return Common::Content::IsUnder( row, Common::Constants::Path::SHADERDIR_PATH );
                               } );
        std::vector<std::shared_ptr<ShaderAsset>> shaders;
        shaders.reserve( rows.size() );
        BeginShaderPhase( progress, "shaders.load" );
        if ( progress )
            progress->Expect( rows.size() );
        for ( const auto& path : rows )
        {
            if ( Core::StopRequested( progress ) )
            {
                LOG_INFO( "[BootContent] shader load stopped on request after {} of {} program(s)", shaders.size(),
                          rows.size() );
                stopped = true;
                break;
            }
            const Core::ScopedWorkItem item( progress, path.stem().string() );

            const auto created = std::chrono::steady_clock::now();
            auto       shader  = manager->CreateAsset<ShaderAsset>( path );
            assetMs +=
                 std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() - created ).count();
            // NULL IS A REACHABLE ANSWER: CreateAsset returns nullptr when the parse fails (it logs why), and one
            // malformed `.shader` must not take the whole start down with it.
            if ( !shader )
            {
                LOG_ERROR( "[BootContent] shader '{}' is a row of the content registry and could not be "
                           "loaded (the parse error is logged above); every material that names it has no shader",
                           path.generic_string() );
                continue;
            }
            shaders.push_back( std::move( shader ) );
        }

        // 2. THE CPU HALF ON THE JOB SYSTEM (SHC1). Preprocess + compile of every program, then of every named
        // pass those programs declare, each answer stored in the shader map cache. Register() below then
        // reads the map instead of compiling, on this thread and in registry order, so the VkShaderModules,
        // the registration order and the SPIR-V are what the one-at-a-time start produced. A medium is left
        // out: it is source compiled into other programs, never a program of its own. A map the workers
        // could not store is simply built again by Register() — slower, not different.
        // Each request is an item of its phase, reported from the worker that builds it. The programs and the
        // passes are two steps with two counts: the passes are known only once the programs' maps are built, so
        // they are a phase of their own (shaders.passes) whose N is given once, never a raise of the programs' N.
        BeginShaderPhase( progress, "shaders.maps" );
        const Core::ShaderPhaseTimes        beforeWorkers = Core::ReadShaderPhaseTimes();
        const auto                          workersStart  = std::chrono::steady_clock::now();
        std::vector<Core::ShaderMapRequest> programs;
        for ( const auto& shader : shaders )
        {
            const std::string& source = shader->GetShaderContent();
            if ( Core::Preprocess::DShaderParser::MayDeclareMedium( source ) ||
                 Core::Preprocess::DShaderParser::MayDeclareParticle( source ) ||
                 Core::Preprocess::DShaderParser::MayDeclareStamp( source ) )
                continue;
            const auto& path = shader->GetMetadata().Filepath;
            programs.push_back( { source, path, {}, {}, path.stem().string() } );
        }
        const auto                          programMaps = Core::BuildShaderMaps( programs, progress );
        for ( size_t i = 0; i < programs.size(); ++i )
            if ( !programMaps[i].Error.empty() )
                LOG_ERROR( "[BootContent] shader '{}' ({}) did not build: {}", programs[i].Name,
                           programs[i].Path.generic_string(), programMaps[i].Error );
        std::vector<Core::ShaderMapRequest> passes;
        for ( size_t i = 0; i < programs.size(); ++i )
            for ( const auto& pass : programMaps[i].Map.Meta.PassNames )
                if ( !Core::Preprocess::IsDefaultProgramPass( programMaps[i].Map.Meta, pass ) )
                    passes.push_back( { programs[i].Source, programs[i].Path, pass, {}, programs[i].Name } );
        BeginShaderPhase( progress, "shaders.passes" );
        Core::BuildShaderMaps( passes, progress );
        const double workersMs =
             std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() - workersStart ).count();
        Core::ShaderPhaseTimes onWorkers = Core::ReadShaderPhaseTimes();
        for ( size_t i = 0; i < onWorkers.Nanoseconds.size(); ++i )
        {
            onWorkers.Nanoseconds[i] -= beforeWorkers.Nanoseconds[i];
            onWorkers.Calls[i] -= beforeWorkers.Calls[i];
        }
        // Summed over the workers, so the phases may add up to more than the wall time: that excess is the
        // parallelism.
        LOG_INFO( "[BootContent] shader maps of {} program(s) + {} pass(es) built on the job system in {:.1f} ms "
                  "wall; summed over the workers: {}",
                  programs.size(), passes.size(), workersMs, Core::FormatShaderPhaseTimes( onWorkers ) );

        // 3. THE DEVICE HALF, in registry order. Each program is an item; the engine pipelines a Register builds
        // are named on the splash by the host's ambient source while they compile.
        BeginShaderPhase( progress, "shaders.register" );
        if ( progress )
            progress->Expect( shaders.size() );
        const Core::ShaderPhaseTimes before        = Core::ReadShaderPhaseTimes();
        const auto                   registerStart = std::chrono::steady_clock::now();
        std::size_t                  count         = 0;
        for ( const auto& shader : shaders )
        {
            if ( Core::StopRequested( progress ) )
            {
                LOG_INFO( "[BootContent] shader registration stopped on request after {} of {} program(s)", count,
                          shaders.size() );
                stopped = true;
                break;
            }
            const Core::ScopedWorkItem item( progress, shader->GetMetadata().Filepath.stem().string() );
            // A refusal (a program name another file already owns) is said here, naming the file, and the
            // program is not counted: the ready line below counts what was registered, nothing else.
            if ( auto registered = Runtime::ResourceRegistry::GetShaderService()->Register( shader ); !registered )
            {
                LOG_ERROR( "[BootContent] shader {} not registered: {}",
                           shader->GetMetadata().Filepath.generic_string(), registered.GetError() );
            }
            else
                ++count;
        }
        const double registerMs =
             std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() - registerStart ).count();

        const auto ms =
             std::chrono::duration_cast<std::chrono::milliseconds>( std::chrono::steady_clock::now() - start )
                  .count();
        LOG_INFO( "[BootContent] {} shader program(s) ready in {} ms", count, ms );
        // The split of the registration. "other" is Register()'s own bookkeeping outside every timed phase; the
        // phases are summed over the programs registered HERE, so asset load + job system + register add up to
        // the total above.
        Core::ShaderPhaseTimes during  = Core::ReadShaderPhaseTimes();
        double                 timedMs = 0.0;
        for ( size_t i = 0; i < during.Nanoseconds.size(); ++i )
        {
            during.Nanoseconds[i] -= before.Nanoseconds[i];
            during.Calls[i] -= before.Calls[i];
            timedMs += during.Milliseconds( static_cast<Core::ShaderPhase>( i ) );
        }
        LOG_INFO( "[BootContent] shader phases: asset load {:.1f} ms, job system {:.1f} ms, register: {}, other "
                  "{:.1f} ms",
                  assetMs, workersMs, Core::FormatShaderPhaseTimes( during ), registerMs - timedMs );
        // Cumulative for the process, which at this point is startup: a cold cache shows as hits 0.
        const Core::ShaderCacheCounts cache = Core::ReadShaderCacheCounts();
        LOG_INFO( "[ShaderCache] shader map {} hit(s) / {} miss(es); SPIR-V {} hit(s), {} compiled, {} store "
                  "failure(s) in {}",
                  cache.MapHits, cache.MapMisses, cache.Hits, cache.Compiled, cache.StoreFailures,
                  Core::ShaderCacheDir().string() );
        // A cache that cannot store makes the next start as cold as this one (a full disk): said on the splash too.
        if ( progress && cache.StoreFailures > 0 )
            progress->Note( std::format( "shader cache: {} could not be stored in {}", cache.StoreFailures,
                                         Core::ShaderCacheDir().string() ) );

        // THE ENGINE'S ONE REQUIRED TEMPLATE. A mesh with no material and every newly authored material take the
        // `Default Surface` template, found by that role (UE: a missing DefaultMaterial is fatal at load). Without
        // it the renderer would carry a null default down to every draw; the start is refused here, by the role.
        if ( stopped )
            return BOOLSUCCESS;
        const auto defaultSurface = FindDefaultSurfaceTemplate(
             *manager, Project::ProjectContext::DefaultSurfaceTemplate(), Project::ProjectContext::FilePath() );
        if ( !defaultSurface )
            return Common::MakeError(
                 std::format( "the engine has no 'Default Surface' template — the shader every "
                              "slot-less mesh and every new material is authored on: {}",
                              defaultSurface.GetError() ) );
        // FOUND IS NOT ENOUGH: a template that did not parse or compile is registered and draws nothing, and every
        // default draw would silently vanish. Refused by name (the reason is the error logged above), not a trap.
        if ( const auto program = Runtime::ResourceRegistry::GetShaderService()->Get( defaultSurface.GetValue() );
             !program || !program->IsCompiled() )
            return Common::MakeError(
                 std::format( "the engine's 'Default Surface' template '{}' did not build (the "
                              "reason is logged above as '[BootContent] shader ...')",
                              program ? program->GetName() : std::string( "<unregistered>" ) ) );
        // And it stays: in the root set for the engine's life, or the first eviction sweep releases it (no scene
        // names it) and every later slotless mesh is dropped (MaterialService::PinDefaultSurfaceTemplate).
        Runtime::ResourceRegistry::GetMaterialService()->PinDefaultSurfaceTemplate( defaultSurface.GetValue() );
        return BOOLSUCCESS;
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

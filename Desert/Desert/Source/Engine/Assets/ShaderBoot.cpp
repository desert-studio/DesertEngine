#include "ShaderBoot.hpp"

#include <Engine/Assets/AssetManager.hpp>
#include <Engine/Assets/ContentRegistry.hpp>
#include <Engine/Assets/Shader/ShaderAsset.hpp>
#include <Engine/Core/ShaderCompiler/ShaderMapBuild.hpp>
#include <Engine/Core/ShaderCompiler/ShaderSpirvCache.hpp>
#include <Engine/Core/StartupProgress.hpp>
#include <Engine/Runtime/ResourceRegistry.hpp>
#include <Engine/Runtime/Services/Material/MaterialService.hpp>
#include <Engine/Runtime/Services/Shader/ShaderService.hpp>
#include <Projects/ProjectContext.hpp>

#include <Common/Content/ContentScan.hpp>
#include <Common/Core/Constants.hpp>
#include <Common/Core/JobSystem.hpp>
#include <Common/Core/Logger.hpp>

#include <algorithm>
#include <format>
#include <future>
#include <optional>
#include <string>
#include <vector>

namespace Desert::Assets
{
    namespace
    {
        using Clock = std::chrono::steady_clock;

        double MsSince( const Clock::time_point from )
        {
            return std::chrono::duration<double, std::milli>( Clock::now() - from ).count();
        }

        // A phase the host's plan does not hold is a plan defect, said once; the compile goes on uncounted.
        void BeginShaderPhase( Core::StartupProgress* progress, const std::string_view key )
        {
            if ( !progress )
                return;
            if ( const auto begun = progress->BeginPhase( key ); !begun )
                LOG_ERROR( "[BootContent] the startup progress refused phase '{}': {}", key, begun.GetError() );
        }

        Core::ShaderPhaseTimes PhaseTimesSince( const Core::ShaderPhaseTimes& before )
        {
            Core::ShaderPhaseTimes now = Core::ReadShaderPhaseTimes();
            for ( size_t i = 0; i < now.Nanoseconds.size(); ++i )
            {
                now.Nanoseconds[i] -= before.Nanoseconds[i];
                now.Calls[i] -= before.Calls[i];
            }
            return now;
        }

        // One wave of map builds on the job system: the requests, the shader each belongs to, and the answers by
        // index (BuildShaderMaps writes outcomes[i] for requests[i]).
        struct MapWave
        {
            std::vector<Core::ShaderMapRequest> Requests;
            std::vector<size_t>                 Owners;
            std::vector<Core::ShaderMapOutcome> Outcomes;
        };
    } // namespace

    struct ShaderBoot::Impl
    {
        enum class Stage
        {
            Load,     // the assets, on the main thread: AssetManager is not for workers
            Maps,     // the programs' maps on the job system
            Passes,   // the named passes' maps on the job system (known only once the programs' maps are)
            Register, // the device half prepared on the job system (ShaderService::Prepare), adopted by deadline
            Done
        };
        using Prepared = Common::ResultStr<Runtime::PreparedShader>;

        std::shared_ptr<AssetManager> Manager;
        Core::StartupProgress*        Progress = nullptr;
        std::vector<std::string>      FirstPrograms; // prepared and adopted before every other program

        Stage                                     Current = Stage::Load;
        bool                                      Begun   = false;
        bool                                      Stopped = false;
        std::optional<Common::BoolResultStr>      Outcome; // Finish's answer, given once and kept
        std::vector<std::filesystem::path>        Rows;
        size_t                                    NextRow = 0;
        std::vector<std::shared_ptr<ShaderAsset>> Shaders;
        std::vector<Runtime::ShaderFileBuild>     Builds; // Builds[i] is the CPU half of Shaders[i]
        std::future<MapWave>                      Wave;
        // THE DEVICE HALF IN FLIGHT: Pending[k] prepares Shaders[Order[k]] on a worker; the main thread adopts
        // them in that order. Order is the registry's (engine root first) with FirstPrograms moved ahead.
        std::vector<size_t>                       Order;
        std::vector<std::future<Prepared>>        Pending;
        size_t                                    NextRegister = 0;
        size_t                                    Registered   = 0;
        size_t                                    Programs     = 0;
        size_t                                    PassCount    = 0;

        Clock::time_point      Start;
        double                 AssetMs = 0.0;
        Clock::time_point      WorkersStart;
        double                 WorkersMs = 0.0;
        Core::ShaderPhaseTimes BeforeWorkers;
        Core::ShaderPhaseTimes BeforePrepare;
        Clock::time_point      PrepareStart;
        double                 PrepareMs      = 0.0; // launch -> last adoption, wall
        double                 AdoptMainMs    = 0.0; // the adoption slices on the main thread, summed
        double                 LongestAdoptMs = 0.0; // the longest of them

        // A worker may still report into Progress (the host's) and read Requests: the host destroys the progress
        // after this boot, so a boot ended early (an error elsewhere, a close) waits for its wave first.
        // A Prepare job reads the service, which the host may clear after an early end: waited too.
        ~Impl()
        {
            if ( Wave.valid() )
                Wave.wait();
            for ( auto& pending : Pending )
                if ( pending.valid() )
                    pending.wait();
        }

        // A WORKER'S ANSWER IS WAITED, NEVER SPUN, BY A BLOCKING CALLER: a deadline in the far future
        // (CompileShaders) waits for the workers; any other deadline returns at once so the host's loop presents
        // its loading screen.
        template <typename T>
        static bool WaveReady( std::future<T>& wave, const Clock::time_point deadline )
        {
            if ( wave.wait_for( std::chrono::seconds( 0 ) ) == std::future_status::ready )
                return true;
            if ( deadline != Clock::time_point::max() )
                return false;
            wave.wait();
            return true;
        }

        static std::future<MapWave> Launch( MapWave wave, Core::StartupProgress* progress,
                                            const bool programsOnly )
        {
            return ::Common::JobSystem::Get().Async(
                 [wave = std::move( wave ), progress, programsOnly]() mutable noexcept -> MapWave
                 {
                     // A medium, a stamp and a particle fragment are source compiled into other programs, never
                     // a program of their own (ShaderService::IsProgramSource, the rule Register applies).
                     if ( programsOnly )
                     {
                         MapWave programs;
                         for ( size_t i = 0; i < wave.Requests.size(); ++i )
                             if ( Runtime::ShaderService::IsProgramSource( wave.Requests[i].Source ) )
                             {
                                 programs.Requests.push_back( std::move( wave.Requests[i] ) );
                                 programs.Owners.push_back( wave.Owners[i] );
                             }
                         wave = std::move( programs );
                     }
                     wave.Outcomes = Core::BuildShaderMaps( wave.Requests, progress );
                     return std::move( wave );
                 } );
        }

        void AdvanceLoad( const Clock::time_point deadline )
        {
            if ( !Begun )
            {
                Begun = true;
                Start = Clock::now();
                // The engine root's rows first, then the project's, each in registry order. Who holds a program
                // name is ShaderService::Register's rule whatever the order (an engine file takes its name from a
                // project file); registering the engine first only means a colliding project file is refused
                // outright, never registered and then evicted.
                Rows = ContentRegistry::FilesOfKind( Common::Content::ContentKind::Shader );
                std::stable_partition(
                     Rows.begin(), Rows.end(), []( const std::filesystem::path& row )
                     { return Common::Content::IsUnder( row, Common::Constants::Path::SHADERDIR_PATH ); } );
                Shaders.reserve( Rows.size() );
                BeginShaderPhase( Progress, "shaders.load" );
                if ( Progress )
                    Progress->Expect( Rows.size() );
            }
            // At least one row per call, so a spent budget still moves the boot.
            do
            {
                if ( NextRow == Rows.size() )
                    break;
                if ( Core::StopRequested( Progress ) )
                {
                    LOG_INFO( "[BootContent] shader load stopped on request after {} of {} program(s)",
                              Shaders.size(), Rows.size() );
                    Stopped = true;
                    Current = Stage::Done;
                    return;
                }
                const auto&                path = Rows[NextRow++];
                const Core::ScopedWorkItem item( Progress, path.stem().string() );
                const auto                 created = Clock::now();
                auto                       shader  = Manager->CreateAsset<ShaderAsset>( path );
                AssetMs += MsSince( created );
                // NULL IS A REACHABLE ANSWER: CreateAsset returns nullptr when the parse fails (it logs why), and
                // one malformed `.shader` must not take the whole start down with it.
                if ( !shader )
                {
                    LOG_ERROR( "[BootContent] shader '{}' is a row of the content registry and could not be "
                               "loaded (the parse error is logged above); every material that names it has no "
                               "shader",
                               path.generic_string() );
                    continue;
                }
                Shaders.push_back( std::move( shader ) );
            } while ( Clock::now() < deadline );
            if ( NextRow < Rows.size() )
                return;

            // THE CPU HALF ON THE JOB SYSTEM (SHC1): preprocess + compile of every program, then of every named
            // pass those programs declare. The maps are KEPT and handed to Register, which builds none and reads
            // none (D7). The sources are copied here, on the thread that owns the assets.
            Builds.resize( Shaders.size() );
            MapWave wave;
            wave.Requests.reserve( Shaders.size() );
            for ( size_t i = 0; i < Shaders.size(); ++i )
            {
                const auto& path = Shaders[i]->GetMetadata().Filepath;
                wave.Requests.push_back( { Shaders[i]->GetShaderContent(), path, {}, {}, path.stem().string() } );
                wave.Owners.push_back( i );
            }
            BeginShaderPhase( Progress, "shaders.maps" );
            BeforeWorkers = Core::ReadShaderPhaseTimes();
            WorkersStart  = Clock::now();
            Wave          = Launch( std::move( wave ), Progress, true );
            Current       = Stage::Maps;
        }

        void AdvanceMaps( const Clock::time_point deadline )
        {
            if ( !WaveReady( Wave, deadline ) )
                return;
            MapWave programs = Wave.get();
            Programs         = programs.Requests.size();
            // The programs and the passes are two steps with two counts: the passes are known only once the
            // programs' maps are built, so they are a phase of their own (shaders.passes) whose N is given once,
            // never a raise of the programs' N.
            MapWave passes;
            for ( size_t i = 0; i < programs.Requests.size(); ++i )
            {
                const auto& request = programs.Requests[i];
                auto&       outcome = programs.Outcomes[i];
                if ( !outcome.Error.empty() )
                {
                    LOG_ERROR( "[BootContent] shader '{}' ({}) did not build: {}", request.Name,
                               request.Path.generic_string(), outcome.Error );
                }
                else
                    for ( auto& pass : Runtime::ShaderService::PassRequestsOf( request, outcome.Map ) )
                    {
                        passes.Requests.push_back( std::move( pass ) );
                        passes.Owners.push_back( programs.Owners[i] );
                    }
                Builds[programs.Owners[i]].Program = std::move( outcome );
            }
            PassCount = passes.Requests.size();
            BeginShaderPhase( Progress, "shaders.passes" );
            Wave    = Launch( std::move( passes ), Progress, false );
            Current = Stage::Passes;
        }

        void AdvancePasses( const Clock::time_point deadline )
        {
            if ( !WaveReady( Wave, deadline ) )
                return;
            MapWave passes = Wave.get();
            for ( size_t i = 0; i < passes.Requests.size(); ++i )
                Builds[passes.Owners[i]].Passes.emplace_back( std::move( passes.Requests[i].PassName ),
                                                              std::move( passes.Outcomes[i] ) );
            WorkersMs = MsSince( WorkersStart );
            // Summed over the workers, so the phases may add up to more than the wall time: that excess is the
            // parallelism.
            LOG_INFO( "[BootContent] shader maps of {} program(s) + {} pass(es) built on the job system in {:.1f} "
                      "ms wall; summed over the workers: {}",
                      Programs, PassCount, WorkersMs,
                      Core::FormatShaderPhaseTimes( PhaseTimesSince( BeforeWorkers ) ) );

            // THE DEVICE HALF (LOADING-SCREEN D6) on the job system: every file's modules, reflection and set
            // layouts (ShaderService::Prepare). The main thread only adopts (AdvanceRegister). Each program is an
            // item, counted when adopted; the engine pipelines are named on the splash by the host's ambient
            // source while they compile.
            BeginShaderPhase( Progress, "shaders.register" );
            if ( Progress )
                Progress->Expect( Shaders.size() );
            LaunchPrepares();
            Current = Stage::Register;
        }

        // One job per file, launched in adoption order so the host's FirstPrograms (the programs it presents
        // with) are prepared first and adopted as soon as they are. The job owns its build (moved in) and holds
        // its asset; it reads no member of this boot.
        void LaunchPrepares()
        {
            Order.resize( Shaders.size() );
            for ( size_t i = 0; i < Order.size(); ++i )
                Order[i] = i;
            std::stable_partition( Order.begin(), Order.end(),
                                   [this]( const size_t i )
                                   {
                                       const std::string stem = Shaders[i]->GetMetadata().Filepath.stem().string();
                                       return std::find( FirstPrograms.begin(), FirstPrograms.end(), stem ) !=
                                              FirstPrograms.end();
                                   } );
            const Runtime::ShaderService* service = Runtime::ResourceRegistry::GetShaderService();
            BeforePrepare                         = Core::ReadShaderPhaseTimes();
            PrepareStart                          = Clock::now();
            Pending.reserve( Order.size() );
            for ( const size_t i : Order )
                Pending.push_back( ::Common::JobSystem::Get().Async(
                     [service, shader = Shaders[i], build = std::move( Builds[i] )]() noexcept -> Prepared
                     { return service->Prepare( shader, build ); } ) );
            Builds.clear(); // moved into the jobs: the maps' SPIR-V becomes the modules' there
        }

        // THE ADOPTION, by deadline: the prepared files in Order, each published by ShaderService::Adopt (claim
        // the name, insert; no device call). A file whose job has not answered ends the slice, so the host
        // presents; a blocking caller (deadline in the far future) waits for it.
        void AdvanceRegister( const Clock::time_point deadline )
        {
            const auto sliceStart = Clock::now();
            auto&      service    = *Runtime::ResourceRegistry::GetShaderService();
            while ( NextRegister < Pending.size() )
            {
                if ( Core::StopRequested( Progress ) )
                {
                    LOG_INFO( "[BootContent] shader registration stopped on request after {} of {} program(s)",
                              Registered, Shaders.size() );
                    Stopped = true;
                    break;
                }
                if ( !WaveReady( Pending[NextRegister], deadline ) )
                    break;
                const auto&                shader   = Shaders[Order[NextRegister]];
                Prepared                   prepared = Pending[NextRegister].get();
                const Core::ScopedWorkItem item( Progress, shader->GetMetadata().Filepath.stem().string() );
                ++NextRegister;
                // A refusal (a program name another file already owns, a pass without its map) is said here,
                // naming the file, and the program is not counted: the ready line counts what was registered.
                const Common::BoolResultStr registered = prepared ? service.Adopt( prepared.ExtractValue() )
                                                                  : Common::MakeError( prepared.GetError() );
                if ( !registered )
                {
                    LOG_ERROR( "[BootContent] shader {} not registered: {}",
                               shader->GetMetadata().Filepath.generic_string(), registered.GetError() );
                }
                else
                    ++Registered;
                if ( Clock::now() >= deadline )
                    break;
            }
            const double sliceMs = MsSince( sliceStart );
            AdoptMainMs += sliceMs;
            LongestAdoptMs = std::max( LongestAdoptMs, sliceMs );
            if ( Stopped || NextRegister == Pending.size() )
            {
                PrepareMs = MsSince( PrepareStart );
                Current   = Stage::Done;
            }
        }

        Common::BoolResultStr Finish()
        {
            const auto ms = static_cast<long long>( MsSince( Start ) );
            LOG_INFO( "[BootContent] {} shader program(s) ready in {} ms", Registered, ms );
            // The split of the registration. The device half's phases are summed over the workers that prepared
            // (so they may exceed its wall time); the main thread's share is the adoption alone.
            LOG_INFO( "[BootContent] shader phases: asset load {:.1f} ms, maps on the job system {:.1f} ms, device "
                      "half on the job system {:.1f} ms wall ({}), adoption on the main thread {:.1f} ms (longest "
                      "slice {:.1f} ms)",
                      AssetMs, WorkersMs, PrepareMs,
                      Core::FormatShaderPhaseTimes( PhaseTimesSince( BeforePrepare ) ), AdoptMainMs,
                      LongestAdoptMs );
            // Cumulative for the process, which at this point is startup: a cold cache shows as hits 0.
            const Core::ShaderCacheCounts cache = Core::ReadShaderCacheCounts();
            LOG_INFO( "[ShaderCache] shader map {} hit(s) / {} miss(es); SPIR-V {} hit(s), {} compiled, {} store "
                      "failure(s) in {}",
                      cache.MapHits, cache.MapMisses, cache.Hits, cache.Compiled, cache.StoreFailures,
                      Core::ShaderCacheDir().string() );
            // A cache that cannot store makes the next start as cold as this one (a full disk): said on the
            // splash.
            if ( Progress && cache.StoreFailures > 0 )
                Progress->Note( std::format( "shader cache: {} could not be stored in {}", cache.StoreFailures,
                                             Core::ShaderCacheDir().string() ) );

            // A stop request ends the boot with success: the host is closing.
            if ( Stopped )
                return BOOLSUCCESS;
            // THE ENGINE'S ONE REQUIRED TEMPLATE. A mesh with no material and every newly authored material take
            // the `Default Surface` template, found by that role (UE: a missing DefaultMaterial is fatal at load).
            // Without it the renderer would carry a null default down to every draw; the start is refused here.
            const auto defaultSurface = FindDefaultSurfaceTemplate(
                 *Manager, Project::ProjectContext::DefaultSurfaceTemplate(), Project::ProjectContext::FilePath() );
            if ( !defaultSurface )
                return Common::MakeError(
                     std::format( "the engine has no 'Default Surface' template — the shader every "
                                  "slot-less mesh and every new material is authored on: {}",
                                  defaultSurface.GetError() ) );
            // FOUND IS NOT ENOUGH: a template that did not parse or compile is registered and draws nothing, and
            // every default draw would silently vanish. Refused by name (the reason is the error logged above).
            if ( const auto program =
                      Runtime::ResourceRegistry::GetShaderService()->Get( defaultSurface.GetValue() );
                 !program || !program->IsCompiled() )
                return Common::MakeError(
                     std::format( "the engine's 'Default Surface' template '{}' did not build (the "
                                  "reason is logged above as '[BootContent] shader ...')",
                                  program ? program->GetName() : std::string( "<unregistered>" ) ) );
            // And it stays: in the root set for the engine's life, or the first eviction sweep releases it (no
            // scene names it) and every later slotless mesh is dropped
            // (MaterialService::PinDefaultSurfaceTemplate).
            Runtime::ResourceRegistry::GetMaterialService()->PinDefaultSurfaceTemplate(
                 defaultSurface.GetValue() );
            return BOOLSUCCESS;
        }
    };

    ShaderBoot::ShaderBoot( std::shared_ptr<AssetManager> assets, Core::StartupProgress* progress,
                            std::vector<std::string> firstPrograms )
         : m_Impl( std::make_unique<Impl>() )
    {
        m_Impl->Manager       = std::move( assets );
        m_Impl->Progress      = progress;
        m_Impl->FirstPrograms = std::move( firstPrograms );
    }

    ShaderBoot::~ShaderBoot() = default;

    Common::ResultStr<Core::StepState> ShaderBoot::Advance( const std::chrono::steady_clock::time_point deadline )
    {
        Impl& boot = *m_Impl;
        if ( !boot.Manager )
            return Common::MakeError<Core::StepState>(
                 std::string( "[BootContent] no asset manager to create the shaders in; none compiled" ) );
        switch ( boot.Current )
        {
            case Impl::Stage::Load:
                boot.AdvanceLoad( deadline );
                break;
            case Impl::Stage::Maps:
                boot.AdvanceMaps( deadline );
                break;
            case Impl::Stage::Passes:
                boot.AdvancePasses( deadline );
                break;
            case Impl::Stage::Register:
                boot.AdvanceRegister( deadline );
                break;
            case Impl::Stage::Done:
                break;
        }
        if ( boot.Current != Impl::Stage::Done )
            return Common::MakeSuccess( Core::StepState::More );

        // Reported once: a later call answers the same outcome without a second report.
        if ( !boot.Outcome )
            boot.Outcome = boot.Finish();
        if ( !*boot.Outcome )
            return Common::MakeError<Core::StepState>( boot.Outcome->GetError() );
        return Common::MakeSuccess( Core::StepState::Done );
    }
} // namespace Desert::Assets

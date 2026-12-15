// Desert Runtime — the standalone PLAYER. Runs a project's scene in Play mode, no editor UI.
//
// PACKAGED (UE-style, zero-config): double-click the exe, or run it with no arguments at all. It mounts
// the archive named after itself next to it — MyGame.exe -> MyGame.dpak (else Content.dpak) — and opens
// the project descriptor Project::kPackagedDescriptorName from the archive root. The scene is the
// project's DefaultScene. A package is a folder of just: the binary + one .dpak.
//
// WHY THIS IS THE ONLY WAY A SHIPPED GAME STARTS (П5, decided 2026-09-08; supersedes the defect note
// that stood here). Until this change NOTHING produced that descriptor: PackageGame() wrote
// `<Name>.deproj` LOOSE beside the archive and generated a launcher script carrying
// `--project <Name>.deproj`, so the discovery below had never once selected a real game and a player
// who ran the binary directly got "No game to run". Two conventions were available — teach the packager
// to emit the descriptor, or delete the discovery and require the flag — and the first was chosen for a
// reason that is about the product rather than about the code: A SHIPPED GAME MUST NOT REQUIRE A
// COMMAND LINE. A launcher script is an environment fixture (on macOS it sets VK_ICD_FILENAMES and
// DYLD_* before the image loads, which nothing inside this process can do); it is not allowed to be the
// only thing that knows what game this is. So the descriptor now travels INSIDE the archive, under one
// name shared as a symbol by the packager and this file, and the generated launchers pass no project at
// all. There is no second path: `--project` cannot be produced by packaging.
//
// DEV: pass --project <path/to/.deproj> [--scene <path/to/.desce>] to run a LOOSE ON-DISK project; this
// is the editor's and the developer's door, never a shipped one, and it overrides the discovery above.
// Launch via scripts/MacOS/RunRuntime.sh.

#include <Engine/Core/PlayerStart.hpp>
#include <Engine/Core/Application.hpp>
#include <Engine/EntryPoint.hpp>
#include <Engine/Core/SaveGame.hpp>
#include <Engine/Core/StartupProgress.hpp>
#include <Projects/ProjectContext.hpp>
#include <Projects/StartupLayout.hpp>
#include <Engine/Settings/GameUserSettings.hpp>

#include <Common/Core/Constants.hpp>

#include <Common/Settings/MachineSettings.hpp>

#include <Common/Utilities/VFS.hpp>
#include <Common/Utilities/FileSystem.hpp>
#include <Common/Core/CrashHandler.hpp>
#include <Common/Core/Logger.hpp>
#include <Common/Core/Version.hpp>

#include <filesystem>
#include <format>
#include <optional>

#include "PackagedContent.hpp"
#include "RuntimeCrashTest.hpp"
#include <Engine/Graphic/PipelineCacheFile.hpp>
#include "MovieRender.hpp"
#include "RuntimeLayer.hpp"
#include "RuntimeShot.hpp"
#include "RuntimeTravelRequest.hpp"
#include <Engine/Audio/SoundClassRegistry.hpp>

#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace Desert::Player
{
    static std::string       s_SceneOverride;
    static Core::PlayRequest s_PlayRequest;
    // Loaded in CreateApplication, before the window exists; applied in OnCreate, once it does.
    static Settings::GameUserSettings s_UserSettings;
    // ProjectDefaults = no player file yet: a first launch, whose quality is the machine's (AdoptMachineQuality).
    static Settings::GameUserSettingsSource s_UserSettingsSource = Settings::GameUserSettingsSource::PlayerFile;
    static std::filesystem::path            s_UserDirectory;
    // The process start as near as the host can read it: initialised with the binary's statics, before main. The
    // start's clock (StartupProgress) and the boot report's times (--boot-report) count from it.
    static const Core::StartupClock::time_point s_ProcessStart = Core::StartupClock::now();
#if DESERT_DEV_INSTRUMENTS
    static std::optional<MovieRenderRequest>
         s_Movie; // --render-movie: offline render of a level (MovieRender.hpp)
    static RuntimeTravelRequest s_Travel; // --travel: the measured travel after the game shot (RuntimeTravelRequest.hpp)
#endif

    class RuntimeApp : public Engine::Application
    {
    public:
        // @p startup owns the progress @p appinfo.Startup points at: the base reports its phases into it while this
        // object is constructed, so it is made before the application and moved in with it.
        RuntimeApp( const Engine::ApplicationInfo& appinfo, RuntimeStartup startup )
             : Engine::Application( appinfo ), m_Startup( std::move( startup ) )
        {
        }

        void OnCreate() override
        {
#if DESERT_DEV_INSTRUMENTS
            // A movie is rendered on fixed time: frame N is at N / fps of world time on every run.
            if ( s_Movie.has_value() )
                SetFixedDeltaTime( s_Movie->FrameStep() );
            // A measured series (--shot-step, RuntimeShot.hpp) on the same fixed time: game frame N of every run
            // is the same moment of the walk, whatever the machine spent on it.
            else if ( RuntimeShot::Get().Step > 0.0f )
                SetFixedDeltaTime( RuntimeShot::Get().Step );
            auto layer = std::make_unique<RuntimeLayer>( s_SceneOverride, s_PlayRequest, s_Movie, s_Travel,
                                                         m_SoundClasses, m_Startup, this );
#else
            auto layer =
                 std::make_unique<RuntimeLayer>( s_SceneOverride, s_PlayRequest, m_SoundClasses, m_Startup, this );
#endif
            // A FIRST LAUNCH (UE RunHardwareBenchmark + ApplyHardwareBenchmarkResults): no player file, so the
            // levels loaded are the project's defaults (Epic). The layer's constructor started the machine's
            // quality (its saved selection, else the GPU benchmark's recommendation, else High); those levels
            // become the player's and are written as their file BEFORE the apply, so a weak machine never starts on
            // Epic and every later start reads that file alone. Not for an offline movie render: its window is not
            // the player's, and nothing of it is theirs to keep.
            bool firstLaunch = s_UserSettingsSource == Settings::GameUserSettingsSource::ProjectDefaults;
#if DESERT_DEV_INSTRUMENTS
            firstLaunch = firstLaunch && !s_Movie.has_value();
#endif
            if ( firstLaunch )
                if ( const auto adopted = Settings::AdoptMachineQuality( s_UserSettings, s_UserDirectory );
                     !adopted )
                    LOG_ERROR( "[Settings] {}", adopted.GetError() );
            // A PLAYER FILE OF AN OLDER VERSION (UE: LoadSettings on a stale UGameUserSettings::Version): brought to
            // this build's format once QualityState is up — the groups it had keep the player's levels, the ones it
            // had no field for take the machine's — and saved, so the next start reads the new version and leaves
            // the file as it is. A movie render upgrades in memory only: nothing of it is the player's to keep.
            bool keepPlayerFile = true;
#if DESERT_DEV_INSTRUMENTS
            keepPlayerFile = !s_Movie.has_value();
#endif
            if ( s_UserSettings.Version != Settings::kGameUserSettingsVersion )
            {
                const auto upgraded = Settings::UpgradeGameUserSettings( s_UserSettings );
                if ( !upgraded )
                {
                    LOG_ERROR( "[Settings] {}", upgraded.GetError() );
                }
                else if ( keepPlayerFile )
                {
                    if ( const auto saved = Settings::SaveGameUserSettings( s_UserSettings, s_UserDirectory );
                         !saved )
                        LOG_ERROR( "[Settings] {}", saved.GetError() );
                }
            }
            // UE's ApplySettings at startup: the window was created from these DisplaySettings, the rest — the
            // quality groups, the pacer, the mix, the language — reaches its consumers here. BETWEEN the layer's
            // construction and its attach: the constructor starts the quality (QualityBoot::Start ->
            // QualityState::Initialize on the device's catalog, machine.json's selection), so the player's group
            // levels can go through that one apply point; the attach then loads the scene already at them.
            if ( const auto applied =
                      Settings::ApplyGameUserSettings( s_UserSettings, *GetWindow(), GetFramePacer() );
                 !applied )
                LOG_ERROR( "[Settings] {}", applied.GetError() );
            PushLayer( std::move( layer ) );
        }

        void OnDestroy() override
        {
        }

    private:
        // THE PROJECT'S SOUND CLASS SET, owned by the process's application and handed to the layer by
        // reference. Constructed with the application, before any content is read, so the SoundClassDef payload
        // type is registered ahead of the first class asset's parse.
        ::Desert::Audio::SoundClassRegistry m_SoundClasses;
        // THE START'S PROGRESS AND ITS HISTORY: the application reports its phases, the layer its boot steps and
        // the loading screen reads it (D17).
        RuntimeStartup m_Startup;
    };
} // namespace Desert::Player

// Startup diagnostics go through the LOGGER, not stderr, and that is not a style choice. A packaged
// game is double-clicked from Finder or Explorer with no terminal attached, so anything written to
// stderr is discarded by the window server before a human could see it. Common::Logger::LogInit()
// has already run (EntryPoint's main calls it before CreateApplication) and it writes the same text
// to engine_log.txt — which is the only artefact a player can actually send to support. The console
// still gets it when there is one.
//
// The multi-line refusals are printed as ONE log call on purpose: spdlog interleaves per-call, and a
// message split into six calls is six lines a background thread can cut in half.
[[noreturn]] static void FailStartup( const std::string& message, int exitCode )
{
    LOG_ERROR( "{}", message );
    std::exit( exitCode );
}

#if !DESERT_DEV_INSTRUMENTS
// THE DEVELOPMENT FLAGS A SHIPPING BUILD DOES NOT HAVE ARE REFUSED, NOT IGNORED. Their code is not compiled
// (RuntimeShot.hpp, MovieRender.hpp), and a flag that was silently dropped is a silent fallback: a script
// that asked for a capture or a movie would start the game in a window and wait for files that never come.
// One list, one refusal, one text — a new development flag is a new row here, not a second copy.
static void RefuseDevelopmentFlags( int argc, char** argv )
{
    static constexpr const char* kDevelopmentFlags[] = { "--shot",        "--shot-frames", "--shot-count",
                                                           "--shot-aa",     "--shot-hold",   "--shot-step",   "--shot-sway",
                                                           "--boot-report", "--boot-shot",   "--render-movie",
                                                           "--travel",      "--travel-shot" };
    for ( int i = 1; i < argc; ++i )
        for ( const char* flag : kDevelopmentFlags )
            if ( std::strcmp( argv[i], flag ) == 0 )
                FailStartup( std::format( "{} is a development tool and is not in a Shipping build; "
                                          "run a Debug or Release Runtime",
                                          flag ),
                             2 );
}
#endif

std::unique_ptr<Desert::Engine::Application> CreateApplication( int argc, char** argv )
{
    using namespace Desert::Engine;
    namespace fs = std::filesystem;

    std::string projectArg;
    // --rhi / --adapter / --device-profile: resolved against machine.json by the application, before the window
    // (Graphic::ResolveRhiSelection), which refuses an unknown name with the list.
    Desert::Graphic::RhiSelectionInputs rhiInputs;
#if DESERT_DEV_INSTRUMENTS
    std::string crashTestArg;
#endif
    // Every argument, the last too: a flag that takes a value and has none is refused, as the Editor's table
    // refuses it (CommandLine.hpp), and not run at its default with no word.
    const auto valueAfter = [argc, argv]( int& i ) -> const char*
    {
        if ( i + 1 >= argc )
            FailStartup( std::format( "{} takes a value and none follows it.", argv[i] ), 2 );
        return argv[++i];
    };
    for ( int i = 1; i < argc; ++i )
    {
        if ( std::strcmp( argv[i], "--project" ) == 0 )
            projectArg = valueAfter( i );
        else if ( std::strcmp( argv[i], "--scene" ) == 0 )
            Desert::Player::s_SceneOverride = valueAfter( i );
        else if ( std::strcmp( argv[i], "--log-level" ) == 0 )
        {
            // The level gate (Common::Logger::SetLevel), moved before the first line it would drop; an unknown
            // name is fatal with the names, as an unknown --device-profile is at start (ResolveRhiSelection).
            const char* const name = valueAfter( i );
            const auto        level = Common::Logger::LevelFromName( name );
            if ( !level )
                FailStartup( std::format( "--log-level '{}' names no level; the names are trace, debug, info, "
                                          "warn (or warning), error, critical, off.",
                                          name ),
                             2 );
            Common::Logger::SetLevel( *level );
        }
        else if ( std::strcmp( argv[i], "--device-profile" ) == 0 )
            rhiInputs.CommandLineDeviceProfile = valueAfter( i ); // the lower device this run plays (DeviceProfile.hpp)
        else if ( std::strcmp( argv[i], "--rhi" ) == 0 )
            rhiInputs.CommandLineRhi = valueAfter( i );
        else if ( std::strcmp( argv[i], "--adapter" ) == 0 )
            rhiInputs.CommandLineAdapter = valueAfter( i );
#if DESERT_DEV_INSTRUMENTS
        else if ( std::strcmp( argv[i], "--crash-test" ) == 0 )
            crashTestArg = valueAfter( i );
#endif
    }

    // `--player-start <tag>`: which tagged PlayerStart the first level spawns the player at. A pure parse
    // with a test of its own (PlayRequestFromArgs); a malformed one is fatal, as `--shot` is below.
    {
        const std::vector<std::string> args( argv + ( argc > 0 ? 1 : 0 ), argv + argc );
        auto                           request = Desert::Core::PlayRequestFromArgs( args );
        if ( !request )
            FailStartup( request.GetError(), 2 );
        Desert::Player::s_PlayRequest = request.ExtractValue();
    }

    // THE ONLY WAY TO PHOTOGRAPH THE PROCESS A PLAYER STARTS. Parsed from a vector rather than from
    // argv in this loop because the parse is then a pure function with a test of its own; a refusal is
    // FATAL rather than a warning, since an unattended capture that silently did not happen leaves a
    // windowed game running with nobody watching it. See RuntimeShot.hpp.
    //
    // NOT IN A SHIPPING BUILD: the code that would read `--shot` is not compiled, and the flag is REFUSED
    // at startup rather than politely ignored (RefuseDevelopmentFlags, with --render-movie below).
#if DESERT_DEV_INSTRUMENTS
    const std::vector<std::string> shotArgs( argv + ( argc > 0 ? 1 : 0 ), argv + argc );
    if ( const auto parsed = Desert::Player::ParseRuntimeShot( shotArgs, Desert::Player::RuntimeShot::Get() );
         !parsed )
    {
        FailStartup( parsed.GetError(), 2 );
    }
    // THE MEASURED TRAVEL follows the game shot it needs, refused the same way (RuntimeTravelRequest.hpp).
    if ( auto travel = Desert::Player::ParseRuntimeTravel( shotArgs, Desert::Player::RuntimeShot::Get() ); !travel )
        FailStartup( travel.GetError(), 2 );
    else
        Desert::Player::s_Travel = travel.ExtractValue();
#endif

    // THE MOVIE RENDER (UE Movie Render Queue): the level it names replaces --scene, and a malformed request is
    // fatal for the same reason --shot's is — an unattended render that silently did not start never ends.
    //
    // NOT IN A SHIPPING BUILD, like --shot (MovieRender.hpp): there both are refused by one function.
#if DESERT_DEV_INSTRUMENTS
    {
        const std::vector<std::string> movieArgs( argv + ( argc > 0 ? 1 : 0 ), argv + argc );
        auto                           movie = Desert::Player::ParseMovieRender( movieArgs );
        if ( !movie )
            FailStartup( movie.GetError(), 2 );
        Desert::Player::s_Movie = movie.ExtractValue();
        if ( Desert::Player::s_Movie.has_value() )
            Desert::Player::s_SceneOverride = Desert::Player::s_Movie->Map;
    }
#else
    RefuseDevelopmentFlags( argc, argv );
#endif

    // THE CRASH HANDLER, BEFORE ANYTHING THAT CAN FAULT (PKG1c; UE installs its handler before the
    // project loads). Mounting the archive and parsing the .deproj are exactly that, and the game's Name —
    // which names its per-user directory — is known only after them. So the handler starts under the
    // ENGINE's per-user root (no project: `$HOME/.desertengine/Crashes`, `%LOCALAPPDATA%/DesertEngine/
    // Crashes`), never the install folder, and MoveReportRoot below moves it once the Name is read.
    {
        Common::Crash::InstallOptions crashOptions;
        crashOptions.hostName = "Runtime";
        if ( const Common::BoolResultStr installed = Common::Crash::Install( crashOptions );
             !installed.IsSuccess() )
        {
            FailStartup( "Crash handler: " + installed.GetError(), 1 );
        }
    }

    // THE DELIBERATE CRASH IS PARSED UP FRONT, so a misspelt stage is refused before anything runs rather
    // than discovered at the stage it never reaches. See RuntimeCrashTest.hpp; absent under Shipping.
#if DESERT_DEV_INSTRUMENTS
    std::optional<Desert::Player::CrashTestRequest> crashTest;
    if ( !crashTestArg.empty() )
    {
        crashTest = Desert::Player::ParseCrashTest( crashTestArg );
        if ( !crashTest.has_value() )
        {
            FailStartup( "--crash-test '" + crashTestArg + "' is not understood; it takes " +
                              Desert::Player::kCrashTestUsage,
                         2 );
        }
    }
#endif

    // THE ONE ANCHOR: THE EXECUTABLE'S OWN DIRECTORY (UE: FPlatformProcess::BaseDir). Never the working
    // directory — Finder starts a double-clicked game in `/`, an IDE in the solution root — so a player that
    // cannot say where it is refuses instead of looking wherever it happens to stand.
    const fs::path exeDir = Common::Utils::FileSystem::BaseDir();
    if ( exeDir.empty() )
        FailStartup( "The game could not determine the folder its own executable is in, so it cannot find "
                     "its content.",
                     1 );
    const std::string exeStem = Common::Utils::FileSystem::ExecutablePath().stem().string();

    // DEV: an explicit --project opens the loose on-disk descriptor (overrides packaged discovery).
    if ( !projectArg.empty() && !Desert::Project::ProjectContext::Open( projectArg ) )
    {
        FailStartup( fmt::format( "Could not open the project '{}' — the .deproj file is missing or could not "
                                  "be parsed.",
                                  projectArg ),
                     1 );
    }

    // THE ENGINE DIRECTORY (Common::Constants::Path::SetEngineDir), set before anything reads a path.
    //   Packaged: the packaged content directory (FileSystem::PackagedContentDir). The engine's resources travel
    //   inside the base archive
    //   (`Resources/Shaders/...`), which is mounted at that directory, so every engine path is a virtual
    //   path under the mount — there is no second tree to find and no `--engine-dir` to pass.
    //   Dev (--project): the checkout this binary was built in, derived from the same executable position
    //   (Desert::Project::ResolveEngineDir, the editor's rule) — the loose shaders live in its Editor/.
    if ( Desert::Project::ProjectContext::HasProject() )
    {
        const Desert::Project::EngineDirLookup engine = Desert::Project::ResolveEngineDir( exeDir, {} );
        if ( !engine.Explanation.empty() )
            FailStartup( std::format( "[Engine] {}", engine.Explanation ), 1 );
        Common::Constants::Path::SetEngineDir( engine.Dir );
    }
    else
    {
        Common::Constants::Path::SetEngineDir( Common::Utils::FileSystem::PackagedContentDir( exeDir ) );
    }

    // Content directory: the project's folder (dev) or the packaged content directory — the executable's
    // own folder, or Contents/Resources inside a .app (FileSystem::PackagedContentDir, the packager's rule).
    const fs::path baseDir = Desert::Project::ProjectContext::HasProject()
                                  ? fs::path( Desert::Project::ProjectContext::Directory() )
                                  : Common::Utils::FileSystem::PackagedContentDir( exeDir );

    // Mount the base archive (skipped in dev if there is none — reads stay plain disk reads), then any
    // Patch*.dpak ON TOP in name order (later overrides earlier), so shipping a fix = dropping one pak.
    //
    // THE TWO FAILURES ARE DIFFERENT EVENTS AND BOTH STOP THE GAME. Neither result was looked at
    // before, so a damaged archive of either kind mounted "successfully" and the player went on
    // playing with nothing to see anywhere.
    //
    //   Base archive — the game has no content at all. There is nothing to argue about.
    //
    //   Patch — the game COULD run, on exactly the content the update was published to replace. That
    //   is the worse of the two, because it looks like success: the player installed the fix, the game
    //   started, and the bug they updated for is still there. Continuing would also be actively wrong
    //   once a patch carries a list of DELETIONS (the content manifest, П3) — the deletions would not
    //   be applied, and the game would keep serving files the manifest says must be gone. So a patch
    //   that will not mount is a refusal, not a warning, and the message hands the player back the
    //   choice the engine must not make silently: fetch the update again, or delete it and knowingly
    //   play the old version.
    //
    // The decision itself lives in PackagedContent.cpp, where a test can drive it with a real damaged
    // archive; this site owns only the policy — print, and exit with a code that says which of the two
    // it was.
    const auto content = Desert::Player::MountPackagedContent( baseDir, exeStem );
    if ( content.ExitCode != Desert::Player::kContentOk )
        FailStartup( content.Message, content.ExitCode );

#if DESERT_DEV_INSTRUMENTS
    // @early: the archive is mounted, the descriptor is not read — the report must land under the
    // engine's per-user root and say game=unread.
    if ( crashTest.has_value() && crashTest->Stage == Desert::Player::CrashTestStage::Early )
        Common::Crash::TriggerTestCrash( crashTest->Kind );
#endif

    // PACKAGED: the descriptor lives at the archive root under the one name the packager writes it as —
    // open it through the now-mounted VFS. The result is checked here rather than inferred from
    // HasProject() below, because the two failures need opposite advice: a descriptor that is ABSENT
    // means the archive is not a game package, while one that is present and unparseable means the
    // package is damaged — and the old message told everybody to go and add the file that was already
    // there.
    if ( !Desert::Project::ProjectContext::HasProject() )
    {
        const fs::path descriptor = baseDir / Desert::Project::kPackagedDescriptorName;
        if ( !Desert::Project::ProjectContext::Open( descriptor.string() ) &&
             Common::Utils::FileSystem::Exists( descriptor ) )
        {
            FailStartup( fmt::format( "This game's descriptor could not be read, so the game cannot "
                                      "start.\n\n  What went wrong: {} is present but could not be "
                                      "parsed.\n\n  What to do: reinstall the game, or use your store's "
                                      "\"verify/repair files\" option.",
                                      descriptor.string() ),
                         Desert::Player::kContentBaseArchiveFailed );
        }
    }

    if ( !Desert::Project::ProjectContext::HasProject() )
    {
        FailStartup( fmt::format( "No game to run.\n"
                                  "  Packaged: put '{}.dpak' (or 'Content.dpak') containing a '{}' "
                                  "next to the executable.\n"
                                  "  Dev:      pass --project <path/to/.deproj> [--scene <path/to/.desce>].",
                                  exeStem, Desert::Project::kPackagedDescriptorName ),
                     1 );
    }

    // THE REPORTS FOLLOW THE GAME from here on: GameUserDirectory(<.deproj Name>)/Crashes (PKG1), beside
    // machine.json and the pipeline cache — not <install>/Saved/Crashes, since a player's install folder
    // is read-only (Program Files, a signed .app). The handler itself was installed before the mount.
    if ( const Common::BoolResultStr moved = Common::Crash::MoveReportRoot(
              Common::Settings::GameUserDirectory( Desert::Project::ProjectContext::Current().Name ) / "Crashes" );
         !moved.IsSuccess() )
    {
        FailStartup( "Crash handler: " + moved.GetError(), 1 );
    }
    Common::Crash::SetGameName( Desert::Project::ProjectContext::Current().Name );
    // The log follows the game too, beside its crash reports (UE shipping: the user's Saved/Logs) — not into
    // the working directory, not into the install folder, which a player cannot write.
    Common::Logger::RelocateLogFile(
         Common::Settings::GameUserDirectory( Desert::Project::ProjectContext::Current().Name ) / "Logs" );
    // Save games follow the game as well (GP5, Core/SaveGame.hpp THE ROOT): UE shipping's per-user SaveGames,
    // never the install folder; the editor's Play keeps <project>/Saved/SaveGames.
    Desert::Core::SetSaveGameRoot(
         Common::Settings::GameUserDirectory( Desert::Project::ProjectContext::Current().Name ) / "SaveGames" );

#if DESERT_DEV_INSTRUMENTS
    if ( crashTest.has_value() && crashTest->Stage == Desert::Player::CrashTestStage::Mounted )
        Common::Crash::TriggerTestCrash( crashTest->Kind );
#endif

    // Through the logger, so a support ticket's engine_log.txt says which BUILD and which content set
    // the player was actually running — the three facts every "it does not work" report is missing.
    LOG_INFO( "Desert Runtime {} — {} (base archive: {}, {} update(s) mounted)", Common::Version::Full(),
              Desert::Project::ProjectContext::Current().Name,
              content.BasePak.empty() ? std::string( "none — loose files" ) : content.BasePak.string(),
              content.Patches.size() );

    // machine.json (WHAT THIS MACHINE CAN AFFORD) is loaded by RuntimeLayer through Graphic::QualityBoot::Start,
    // once the device exists: the quality resolves against the device's CapabilityCatalog.

    // The driver pipeline cache goes beside machine.json, in this player's directory, never the install
    // (PKG1). Before the application: the device reads it while it is being created.
    Desert::Graphic::PipelineCacheFile::DeclareHost( Desert::Graphic::PipelineCacheFile::Host::Game );

    // THE PLAYER'S SETTINGS (UE: UGameUserSettings::LoadSettings) — theirs from their own directory, else the
    // game's defaults from <project>/Config; neither is a refusal, not a guessed window. Before the
    // application: the window is CREATED in the player's mode, size and VSync rather than moved there.
    Desert::Player::s_UserDirectory =
         Common::Settings::GameUserDirectory( Desert::Project::ProjectContext::Current().Name );
    auto userSettings = Desert::Settings::LoadGameUserSettings( Desert::Project::ProjectContext::Directory(),
                                                                Desert::Player::s_UserDirectory );
    if ( !userSettings )
        FailStartup( std::format( "Settings: {}", userSettings.GetError() ), 1 );
    Desert::Player::s_UserSettings       = userSettings.GetValue().Settings;
    Desert::Player::s_UserSettingsSource = userSettings.GetValue().Source;

    ApplicationInfo appInfo;
    appInfo.Title   = Desert::Project::ProjectContext::Current().Name;
    // The player's machine store, loaded before the device (RuntimeLayer starts the quality from the same path).
    appInfo.MachineSettingsFile =
         Common::Settings::GameUserDirectory( Desert::Project::ProjectContext::Current().Name ) / "machine.json";
    appInfo.Display = Desert::Player::s_UserSettings.Display;
    appInfo.Rhi     = rhiInputs;
    // A movie renders into its own offscreen target; the window is only the host of the device, so it is a
    // small window rather than a fullscreen one covering the desktop for the length of the render.
#if DESERT_DEV_INSTRUMENTS
    if ( Desert::Player::s_Movie.has_value() )
    {
        appInfo.Display.Mode                   = Desert::WindowMode::Windowed;
        appInfo.Display.ResolutionX            = 640u;
        appInfo.Display.ResolutionY            = 360u;
        Desert::Player::s_UserSettings.Display = appInfo.Display;
    }
#endif

    // THE START'S PROGRESS (Engine/Core/StartupProgress.hpp), as the editor makes its own: the engine's phases then
    // the layer's boot steps, each weighed by what it took on this player's previous starts.
    Desert::Player::RuntimeStartup startup;
    startup.ProcessStart = Desert::Player::s_ProcessStart;
    startup.HistoryFile  = Desert::Player::s_UserDirectory / "StartupHistory.json";
    // THE ASSET REGISTRY, ON A WORKER, FROM HERE: its inputs exist (the project is open, the archives mounted, the
    // log relocated above), and the application below spends seconds on the window, the instance and the device,
    // which the read runs beside. The layer's attach waits for it before the sound classes and the startup movie.
    startup.Registry = Desert::Player::StartRegistryRead( startup.ProcessStart );
    if ( auto loaded = Desert::Core::LoadStartupHistory( startup.HistoryFile ); loaded )
        startup.History = loaded.ExtractValue();
    else
        LOG_WARN( "[Startup] no phase timings from a previous start ('{}': {}); this start is weighed by the "
                  "defaults",
                  startup.HistoryFile.string(), loaded.GetError() );
    std::vector<Desert::Core::StartupPhaseSpec> plan = ApplicationStartupPhases();
    for ( Desert::Core::StartupPhaseSpec& phase : Desert::Player::RuntimeLayer::StartupPhases() )
        plan.push_back( std::move( phase ) );
    startup.Progress =
         std::make_unique<Desert::Core::StartupProgress>( std::move( plan ), startup.History, startup.ProcessStart );
    appInfo.Startup = startup.Progress.get();
    // The application's boot cover counts its first picture (and the launch's first tip) from the same start.
    appInfo.ProcessStart = startup.ProcessStart;

    return std::make_unique<Desert::Player::RuntimeApp>( appInfo, std::move( startup ) );
}

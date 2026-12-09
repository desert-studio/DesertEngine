#include <Engine/UI/Ecs/UIWindowClipboard.hpp>
#include <Engine/Core/PlayerStart.hpp>
#include "RuntimeLayer.hpp"

#include <Engine/Runtime/ResourceRegistry.hpp>
#include <Engine/Runtime/Services/AssetServiceRegistration.hpp>
#include "RuntimeShot.hpp"
#include "QualityMenu.hpp"
#include <Audio/AudioEngine.hpp>
#include <Engine/Media/MediaAudioOutput.hpp>
#include <Engine/Media/MediaTexture.hpp>
#include <Engine/Media/StartupMoviePlayer.hpp>
#include <Projects/GameSettings.hpp>
#include <Projects/RendererSettings.hpp>

#include <Engine/Assets/ContentRegistry.hpp>

#include <Common/Core/AssetPathIndex.hpp>
#include <Common/Utilities/ContentScanLedger.hpp>
#include <Engine/Graphic/MemoryReadout.hpp>
#include <Engine/Assets/SyncLoadLedger.hpp>

#include <Engine/Core/Scene.hpp>
#include <Engine/Core/SceneSettings.hpp>
#include <Engine/Core/LevelTravel.hpp>
#include <Engine/Core/EngineContext.hpp>
#include <Engine/Core/Window.hpp>
#include <Engine/Core/Serialize/SceneSerializer.hpp>
#include <Engine/Core/Serialize/SceneFormat.hpp>
#include <Engine/Core/Serialize/ExternalEntities.hpp>
#include <Projects/ProjectContext.hpp>
#include <Engine/Graphic/QualityBoot.hpp>
#include <Engine/Graphic/SceneRenderer.hpp>
#include <Engine/Graphic/DisplayOutput.hpp>

#include <Common/Settings/MachineSettings.hpp>
#include <Engine/Graphic/Image.hpp>
#include <Engine/Assets/AssetManager.hpp>
#include <Engine/Assets/BootContent.hpp>
#include <Engine/Audio/SoundClassRegistry.hpp>
#include <Engine/Assets/AsyncAssetLoader.hpp>
#include <Engine/Assets/ContentWork.hpp>
#include <Engine/Runtime/ResourceRegistry.hpp>

#include <Engine/Core/WorldSystems.hpp>
#include <Engine/ECS/System/ScriptSystem.hpp>
#include <UI/UIWorld.hpp>
#include <Engine/UI/Ecs/UICanvasRendererEcs.hpp>

// STB_IMAGE_WRITE_IMPLEMENTATION is already compiled into Desert.lib (stb_image.obj); declare only.
// Only the development tools write a PNG from this host (--shot, --render-movie), so a shipping build
// does not need the declaration either.
#if DESERT_DEV_INSTRUMENTS
#include <stb_image/stb_image_write.h>
#include <Engine/Core/Glfw.hpp>
#include <rflcpp/rfl/enums.hpp>
#endif

#include <Common/Utilities/FileSystem.hpp>
#include <Common/Core/Logger.hpp>

#include <Engine/Graphic/Texture.hpp>
#include <Engine/Graphic/Image.hpp>
#include <Engine/Graphic/SwapChain.hpp>
#include <Engine/Graphic/Renderer.hpp>
#include <Engine/Graphic/Pipeline.hpp>
#include <Engine/Graphic/Framebuffer.hpp>
#include <Engine/Graphic/RDG/RDGBuilder.hpp>
#include <Engine/Graphic/RDG/RDGPassBindings.hpp>
#include <Render2DCore/DrawList2D.hpp>
#include <Engine/Graphic/Render2D/Render2D.hpp>
#include <Engine/Graphic/Render2D/UIRenderTextureCache.hpp>
#include <Engine/Graphic/Materials/MaterialExecutor.hpp>
#include <Engine/Graphic/Materials/Properties/Texture2DProperty.hpp>
#include <Engine/UI/Ecs/UICanvasLayoutEcs.hpp>
#include <Engine/Runtime/ResourceRegistry.hpp>
#include <Engine/Runtime/Services/Shader/ShaderService.hpp>
#include <Engine/Core/Input.hpp>

#include <Common/Core/Events/MouseEvents.hpp>
#include <Common/Core/Events/KeyEvents.hpp>
#include <Common/Core/KeyCodes.hpp>

#include <Engine/UI/Ecs/LoadingOverlay.hpp>
#include <Engine/Assets/ShaderBoot.hpp>
#include <Engine/Core/BootReport.hpp>
#include <Engine/Graphic/PipelineBuilds.hpp>
#include <Engine/Core/MainThreadKeepAlive.hpp>
#include <Engine/Core/BootSequence.hpp>
#include <Engine/Core/BootCover.hpp>
#include <Engine/Core/LoadingPresenter.hpp>
#include <Engine/Core/RenderTask.hpp>
#include <Engine/Core/StartupProgress.hpp>
#include <Engine/Reflection/ReflectionRegistry.hpp>
#include <Engine/Reflection/ReflectionSerializer.hpp>
#include <Common/Json/Document.hpp>
#include <Common/Core/Constants.hpp>
#include <Common/Core/JobSystem.hpp>

#include <algorithm>
#include <chrono>
#include <thread>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <string_view>
#include <Engine/Runtime/Services/Image/ImageService.hpp>
#include <Engine/Runtime/Services/Material/MaterialService.hpp>
#include <Engine/Runtime/Services/Texture/TextureService.hpp>
#include <Engine/Runtime/Services/IVideoService.hpp>

namespace
{
    // The slot names this pass binds, spelled once (RDGShaderParameters.hpp).
    struct RuntimeLayerBlitShaderParameters
    {
        DESERT_SHADER_PARAMETER( Texture, FinalColorTexture );
        DESERT_SHADER_PARAMETER( Sampler, LinearClampSampler );
    };
} // namespace

namespace
{
    // The runtime present reports every failed import/pass under one prefix.
    constexpr std::string_view kRuntimePresentErrorFormat = "[Runtime] present: {}";

    /// Centre @p img over a @p w x @p h surface, scaled to FIT (letterboxed, never cropped, never
    /// stretched): a splash authored at one aspect must not be distorted by the player's window.
    void DrawFittedSprite( Desert::Graphic::Render2D::DrawList2D& dl, Desert::Graphic::Image2D& img, float w,
                           float h, float alpha )
    {
        const auto  iw  = static_cast<float>( img.GetWidth() );
        const auto  ih  = static_cast<float>( img.GetHeight() );
        const float fit = std::min( w / iw, h / ih );
        const float sw  = iw * fit;
        const float sh  = ih * fit;
        const float cx  = w * 0.5f;
        const float cy  = h * 0.5f;
        dl.AddImage( &img, { cx - sw * 0.5f, cy - sh * 0.5f }, { cx + sw * 0.5f, cy + sh * 0.5f }, { 0.0f, 0.0f },
                     { 1.0f, 1.0f }, glm::vec4( 1.0f, 1.0f, 1.0f, alpha ) );
    }

    /// The modifier keys held right now, as the UI reads them — for a key event and for the pointer alike
    /// (a Shift-click in a list), asked of one function so the two cannot disagree about Cmd vs Ctrl.
    Desert::UI::UIKeyMods HeldUIMods()
    {
        using ::Common::KeyCode;
        using Desert::Input::Keyboard;
        using Desert::UI::UIKeyMods;
        UIKeyMods mods = UIKeyMods::None;
        if ( Keyboard::IsKeyPressed( KeyCode::LeftShift ) || Keyboard::IsKeyPressed( KeyCode::RightShift ) )
            mods = mods | UIKeyMods::Shift;
        if ( Keyboard::IsKeyPressed( KeyCode::LeftControl ) || Keyboard::IsKeyPressed( KeyCode::RightControl ) )
            mods = mods | UIKeyMods::Ctrl;
        if ( Keyboard::IsKeyPressed( KeyCode::LeftAlt ) || Keyboard::IsKeyPressed( KeyCode::RightAlt ) )
            mods = mods | UIKeyMods::Alt;
        if ( Keyboard::IsKeyPressed( KeyCode::LeftSuper ) || Keyboard::IsKeyPressed( KeyCode::RightSuper ) )
            mods = mods | UIKeyMods::Super;
        return mods;
    }

    /// THE GAME VIEW'S EXTENT for a @p width x @p height present target (UE FSceneViewFamily secondary screen
    /// percentage of the game viewport, auto mode): the window's LOGICAL resolution -- its pixels divided by the
    /// display's content scale -- unless the project renders the game at native pixels
    /// (RendererSettings::GameViewportHighDPI). The present blit stretches the view's final image over the whole
    /// target, so the upscale costs one bilinear sample; every resolution-proportional target, history and RDG
    /// heap of the view follows this extent. A movie (@p windowTarget false) renders at the size it asked for.
    std::pair<uint32_t, uint32_t> GameViewExtent( const uint32_t width, const uint32_t height,
                                                  const bool windowTarget )
    {
        if ( !windowTarget || Desert::Project::CurrentRendererSettings().GameViewportHighDPI )
            return { width, height };
        const float    scale = Desert::EngineContext::GetInstance().GetWindow()->GetContentScale();
        const uint32_t w     = std::max( 1u, static_cast<uint32_t>( static_cast<float>( width ) / scale + 0.5f ) );
        const uint32_t h     = std::max( 1u, static_cast<uint32_t>( static_cast<float>( height ) / scale + 0.5f ) );
        static std::pair<uint32_t, uint32_t> said{};
        if ( said != std::pair{ w, h } )
        {
            LOG_INFO( "[Runtime] game view {}x{} for a {}x{} window (content scale {:.2f}; "
                      "Config/Engine.json GameViewportHighDPI renders at native pixels)",
                      w, h, width, height, scale );
            said = { w, h };
        }
        return { w, h };
    }

    // THE RUNTIME'S BOOT PHASES, ONE TABLE: the plan rows Main.cpp adds after the application's, and the keys and
    // labels the boot steps report under (the label is what the loading screen shows and the log names). The
    // shader rows are reported by Assets::ShaderBoot itself. Seconds: the estimate of a start with no history.
    struct RuntimeBootPhase
    {
        std::string_view             Key;
        std::string_view             Label;
        double                       Seconds;
        Desert::Core::PhaseCountKind Count;
    };
    using Desert::Core::PhaseCountKind;
    constexpr RuntimeBootPhase kRuntimeBootPhases[] = {
         { "runtime.registry", "Reading the cooked asset registry", 1.9, PhaseCountKind::Timed },
         { "runtime.sound", "Loading sound classes", 0.05, PhaseCountKind::Timed },
         { "shaders.load", "Loading shaders", 0.1, PhaseCountKind::Planned },
         { "shaders.maps", "Building program shader maps", 4.0, PhaseCountKind::Planned },
         { "shaders.passes", "Building pass shader maps", 4.0, PhaseCountKind::Planned },
         { "shaders.register", "Creating shader programs", 6.0, PhaseCountKind::Planned },
         { "runtime.clips", "Indexing animation clips", 0.05, PhaseCountKind::Timed },
         { "runtime.strings", "Requesting string tables", 0.3, PhaseCountKind::Timed },
         { "runtime.systems", "Making the world's systems", 0.2, PhaseCountKind::Timed },
         { "runtime.renderer", "Building the renderer", 3.0, PhaseCountKind::Timed },
         { "runtime.init", "Initialising the systems", 0.5, PhaseCountKind::Timed },
         { "runtime.world", "Reading the cooked world (index, always-loaded cell)", 1.0, PhaseCountKind::Timed },
         { "runtime.scenefile", "Reading the scene file", 1.0, PhaseCountKind::Timed },
         { "runtime.deserialise", "Deserialising the scene", 3.0, PhaseCountKind::Timed },
         { "runtime.closure", "Reading the scene's content", 5.0, PhaseCountKind::Timed },
         { "runtime.renderer.scene", "Building the renderer for the loaded scene", 0.5, PhaseCountKind::Timed },
         { "runtime.scene.init", "Initialising the loaded scene", 2.0, PhaseCountKind::Timed },
         { "runtime.play", "Beginning play", 0.5, PhaseCountKind::Timed },
         { "runtime.stream", "Starting world streaming", 0.5, PhaseCountKind::Timed },
         { "runtime.open", "Opening the world", 0.1, PhaseCountKind::Timed },
         { "runtime.settle", "Settling the world's content", 5.0, PhaseCountKind::Timed },
    };
    // The step that walks the four shader phases itself (no key: BootSequence begins none for it).
    constexpr std::string_view kShaderStepLabel = "Compiling shaders";
    // The main thread's share of a tick while the boot runs: the rest of the tick presents the loading screen.
    constexpr std::chrono::milliseconds kBootSlice{ 8 };

    [[nodiscard]] std::string_view BootLabel( const std::string_view key )
    {
        for ( const RuntimeBootPhase& phase : kRuntimeBootPhases )
            if ( phase.Key == key )
                return phase.Label;
        DESERT_VERIFY( false, "boot phase '{}' is not in kRuntimeBootPhases", key );
        return {};
    }

    [[nodiscard]] Desert::Core::BootStep SlicedStep( const std::string_view key, Desert::Core::SlicedBody body )
    {
        return Desert::Core::BootStep{ std::string( BootLabel( key ) ), std::string( key ), std::move( body ), {} };
    }

    [[nodiscard]] Desert::Core::BootStep WorkerStep( const std::string_view key, Desert::Core::WorkerBody body )
    {
        return Desert::Core::BootStep{ std::string( BootLabel( key ) ), std::string( key ), {}, std::move( body ) };
    }

    // A main-thread body that is one call: done when it returns, its refusal the step's (the boot's, a switch's).
    [[nodiscard]] Desert::Core::SlicedBody OnceBody( std::function<Common::BoolResultStr()> body )
    {
        return [body = std::move( body )](
                    std::chrono::steady_clock::time_point ) -> Common::ResultStr<Desert::Core::StepState>
        {
            if ( const auto done = body(); !done )
                return Common::MakeError<Desert::Core::StepState>( done.GetError() );
            return Common::MakeSuccess( Desert::Core::StepState::Done );
        };
    }

    [[nodiscard]] Desert::Core::BootStep OnceStep( const std::string_view                  key,
                                                   std::function<Common::BoolResultStr()> body )
    {
        return SlicedStep( key, OnceBody( std::move( body ) ) );
    }

    // A LEVEL SWITCH'S STEP: no boot phase (a switch has no plan); its label is the stage its screen shows.
    [[nodiscard]] Desert::Core::BootStep SwitchStep( std::string label, Desert::Core::SlicedBody body )
    {
        return Desert::Core::BootStep{ std::move( label ), std::string(), std::move( body ), {} };
    }

    [[nodiscard]] double MsSince( const Desert::Core::StartupClock::time_point start )
    {
        return std::chrono::duration<double, std::milli>( Desert::Core::StartupClock::now() - start ).count();
    }

    // THE PRESENT'S PROGRAMS (the blit and Render2D's four), the ones the ShaderBoot adopts first: once they resolve
    // the loading screen moves from the application's boot cover to this host's own Render2D.
    constexpr std::string_view kPresentPrograms[] = { "SwapchainBlit", "UI2D", "UIText", "UIGlass", "UIRetainer" };

    /// THE LEVEL'S LOADING SCREEN: its scene settings' override (SceneSettings::LoadingScreen, read through the
    /// reflection like every other scene setting), else @p projectDefault (GameSettings::LoadingScreen).
    [[nodiscard]] Desert::Project::LoadingScreenSettings
    SceneLoadingScreen( const std::optional<Common::Json::Value>&   settingsJson,
                        const Desert::Project::LoadingScreenSettings& projectDefault )
    {
        Desert::Core::SceneSettings settings;
        if ( settingsJson.has_value() )
            if ( const auto* type = Desert::Reflection::ReflectionRegistry::Get().Find( "SceneSettings" ) )
            {
                Common::Json::Issues issues;
                Desert::Reflection::DeserializeReflected(
                     *type, &settings, Common::Json::Root( *settingsJson, Common::Json::Path().Key( "Settings" ) ),
                     issues );
                Common::Json::ReportIssues( issues, "scene settings (loading screen)" );
            }
        return Desert::Project::ResolveLoadingScreen( settings.LoadingScreen, projectDefault );
    }

    /// The first level's screen, ON A WORKER at attach: the same file choice as the boot's (a cooked world's
    /// always-loaded cell, else the .desce), parsed, its settings read. A refusal names the file.
    [[nodiscard]] Common::ResultStr<Desert::Project::LoadingScreenSettings>
    ReadSceneLoadingScreen( const std::string& path, const Desert::Project::LoadingScreenSettings& projectDefault )
    {
        using Result = Desert::Project::LoadingScreenSettings;
        std::string json;
        auto        cooked = Desert::Core::ReadCookedWorld( path );
        if ( !cooked )
            return Common::MakeError<Result>( cooked.GetError() );
        if ( auto world = cooked.ExtractValue(); world.has_value() )
            json = std::move( world->AlwaysLoadedJson );
        else
        {
            auto read = Desert::Core::ExternalEntities::ReadSceneFileText( path );
            if ( !read )
                return Common::MakeError<Result>( read.GetError() );
            json = read.ExtractValue();
        }
        auto loadable = Desert::Core::ParseLoadableScene( path, json );
        if ( !loadable )
            return Common::MakeError<Result>( loadable.GetError() );
        return Common::MakeSuccess( SceneLoadingScreen( loadable.GetValue().Scene.Settings, projectDefault ) );
    }

    /// THE LAUNCH'S FIRST TIP: the process start in whole wall-clock seconds, so every launch opens on another
    /// tip and the application's boot cover, composing the first picture from the same start, agrees.
    [[nodiscard]] uint32_t LaunchTipStart( const Desert::Core::StartupClock::time_point processStart )
    {
        const auto sinceStart = Desert::Core::StartupClock::now() - processStart;
        const auto launched   = std::chrono::system_clock::now() -
                              std::chrono::duration_cast<std::chrono::system_clock::duration>( sinceStart );
        return static_cast<uint32_t>(
             std::chrono::duration_cast<std::chrono::seconds>( launched.time_since_epoch() ).count() );
    }
} // namespace

namespace Desert::Player
{
    std::vector<Core::StartupPhaseSpec> RuntimeLayer::StartupPhases()
    {
        std::vector<Core::StartupPhaseSpec> plan;
        for ( const RuntimeBootPhase& phase : kRuntimeBootPhases )
            plan.push_back( Core::StartupPhaseSpec{ std::string( phase.Key ), std::string( phase.Label ),
                                                    phase.Seconds, phase.Count } );
        return plan;
    }

#if DESERT_DEV_INSTRUMENTS
    RuntimeLayer::RuntimeLayer( std::string scenePathOverride, Core::PlayRequest play,
                                std::optional<MovieRenderRequest> movie, RuntimeTravelRequest travel,
                                ::Desert::Audio::SoundClassRegistry& soundClasses, RuntimeStartup& startup,
                                Engine::Application* application )
         : Common::Layer( "RuntimeLayer" ), m_ScenePathOverride( std::move( scenePathOverride ) ),
           m_PlayRequest( std::move( play ) ), m_Application( application ), m_SoundClasses( soundClasses ),
           m_Startup( startup ), m_Movie( std::move( movie ) )
#else
    RuntimeLayer::RuntimeLayer( std::string scenePathOverride, Core::PlayRequest play,
                                ::Desert::Audio::SoundClassRegistry& soundClasses, RuntimeStartup& startup,
                                Engine::Application* application )
         : Common::Layer( "RuntimeLayer" ), m_ScenePathOverride( std::move( scenePathOverride ) ),
           m_PlayRequest( std::move( play ) ), m_Application( application ), m_SoundClasses( soundClasses ),
           m_Startup( startup )
#endif
    {
#if DESERT_DEV_INSTRUMENTS
        m_Travel = std::move( travel );
#endif
        m_AssetManager = std::make_shared<Assets::AssetManager>();
        // Filled by the "Indexing animation clips" stage of the boot, the same call the editor makes. This
        // layer once built a library, handed it to AnimationECSSystem and never put a clip in it, so every
        // skinned character in a packaged game stood in its bind pose (BootContentCensus holds both hosts).
        m_AnimationLibrary = std::make_unique<Animation::AnimationLibrary>( m_AssetManager.get() );
        Desert::Runtime::ResourceRegistry::BindOnDemandAssets( m_AssetManager );
        // The machine's quality, from this player's own directory (per PRODUCT: two games are two budgets), BEFORE
        // the renderer: SceneRenderer::Init bakes the MSAA sample count into its pipelines.
        // A capture is an UNATTENDED run (QualityBoot::Persistence::ThisProcess): its --shot-aa changes this process
        // only, and the player's machine.json is byte-for-byte what it was before the run.
        auto persistence = Graphic::QualityBoot::Persistence::MachineFile;
#if DESERT_DEV_INSTRUMENTS
        if ( RuntimeShot::Get().Active() )
            persistence = Graphic::QualityBoot::Persistence::ThisProcess;
#endif
        m_QualityStart = Graphic::QualityBoot::Start(
             Common::Settings::GameUserDirectory( Desert::Project::ProjectContext::Current().Name ) /
                  "machine.json",
             persistence );
        // The game's view IS the window, so here — and only here — the window's size is the view's, at the
        // extent the first present asks for (GameViewExtent). Built at the window's full pixels and resized on
        // that present, a Retina game allocated the whole native-resolution target set once and left it owed
        // for deletion at the footprint peak (UE sizes the view from the screen percentage before the first
        // allocation, too).
        const auto window         = EngineContext::GetInstance().GetWindow();
        const auto [viewW, viewH] = GameViewExtent( window->GetWidth(), window->GetHeight(), true );
        m_SceneRenderer           = Graphic::SceneRenderer::Create( Graphic::ViewExtent{ viewW, viewH } );
        m_Scene = std::make_shared<Core::Scene>( "Game", m_SceneRenderer.get(), Core::WorldKind::Game );
    }

    RuntimeLayer::~RuntimeLayer() = default;

    Common::BoolResultStr RuntimeLayer::OnAttach()
    {
        if ( !m_QualityStart )
            return m_QualityStart;
#if DESERT_DEV_INSTRUMENTS
        // After the player's settings were applied (Main.cpp OnCreate), so their group levels cannot drop it.
        if ( const auto applied = ApplyShotAntiAliasing(); !applied )
            return applied;
        // The movie's own target first: it needs no content, and every frame of the boot composes into it.
        if ( m_Movie.has_value() )
            if ( const auto made = InitMovieTarget(); !made )
                return made;
#endif
        // Scene: --scene override, else the project's default scene.
        m_ScenePath   = m_ScenePathOverride.empty() ? Project::ProjectContext::DefaultScenePath() : m_ScenePathOverride;
        m_SceneExists = !m_ScenePath.empty() && Common::Utils::FileSystem::Exists( m_ScenePath ); // VFS-aware
        if ( !m_SceneExists )
            LOG_WARN( "[Runtime] No scene to load ('{}') — starting empty. Set DefaultScene in the "
                      ".deproj or pass --scene <path>.",
                      m_ScenePath );
        // NOTHING LOADS HERE. The attach runs before the application's loop, so a boot inside it is a window
        // nobody pumps (D1); it only lays the steps out, and OnUpdate advances them a slice per tick while the
        // loading screen is presented between the slices.
        BuildBootSequence();

        // THE SCREEN. The application's loading presenter shows it (it exists whenever the swap chain does, and
        // holds the screen from the swap chain's creation); the boot cover it took the screen from is kept for the
        // report. The first picture is the first level's own screen, read on a worker with its scene file.
        m_Presenter = Core::ApplicationLoadingPresenter();
        if ( m_Presenter == nullptr )
            return Common::MakeError( "[Runtime] the application has no loading presenter: nothing can show the "
                                      "loading screen (it is created with the swap chain)" );
        m_Cover           = Core::ApplicationBootCover();
        m_LoadingSince    = m_Startup.ProcessStart;
        m_TipStart        = LaunchTipStart( m_Startup.ProcessStart );
        m_LoadingComposer = MakeLoadingComposer();
        const Project::LoadingScreenSettings projectScreen = Project::CurrentGameSettings().LoadingScreen;
        if ( m_SceneExists )
            m_BootScreenRead = Common::JobSystem::Get().Async(
                 [path = m_ScenePath, projectScreen]() noexcept { return ReadSceneLoadingScreen( path, projectScreen ); } );
        else
            m_LoadingComposer->SetSettings( projectScreen );
        return BOOLSUCCESS;
    }

    void RuntimeLayer::BuildBootSequence()
    {
        using Clock    = std::chrono::steady_clock;
        using StepDone = Common::ResultStr<Core::StepState>;
        m_BootSequence = std::make_unique<Core::BootSequence>( "Runtime", m_Startup.Progress.get() );
        Core::BootSequence& boot = *m_BootSequence;

        // The runtime does NOT cook: it plays what the editor cooked. EVERY PRELOAD IS A NAMED, TIMED STEP, labelled
        // as the editor's stages where the work is the same, so two logs can be put side by side.
        // FIRST, AND THE STEP EVERY OTHER ONE DEPENDS ON: one file read publishes every row's identity into
        // `Common::AssetPathIndex` before a single asset exists. ON A WORKER (D6): the read is the disk's, not the
        // frame's. REFUSED, not stepped over: a cooked game whose registry will not parse has no content it can find.
        boot.Add( WorkerStep( "runtime.registry",
                              []() -> Common::BoolResultStr
                              {
                                  // A packaged game carries the registry its packager cooked; a loose run (a
                                  // development checkout) has no cooked registry and gathers one like the editor.
                                  const auto registry =
                                       Common::Utils::FileSystem::Exists( Common::Utils::AssetRegistry::DefaultPath() )
                                            ? Assets::ContentRegistry::LoadCooked()
                                            : Assets::ContentRegistry::Gather();
                                  if ( !registry )
                                      return Common::MakeError( registry.GetError() );
                                  LOG_INFO( "[ContentRegistry] {} row(s), {} handle(s) bound before anything was "
                                            "loaded",
                                            Assets::ContentRegistry::Get().Count(), registry.GetValue() );
                                  return BOOLSUCCESS;
                              } ) );

        // The class set before anything can play: a sound names its class asset, the mix must hold it.
        boot.Add( OnceStep( "runtime.sound",
                            [this] { return Assets::LoadSoundClasses( m_SoundClasses, *m_AssetManager ); } ) );

        // THE SHADERS, SLICED (D9): Assets::ShaderBoot builds the maps on workers and publishes under the deadline,
        // reporting its own four phases. When it is done the present's shaders exist, and the loading screen moves
        // from the window's platform paint to Render2D.
        boot.Add( Core::BootStep{ std::string( kShaderStepLabel ), std::string(),
                                  [this]( const Clock::time_point deadline ) -> StepDone
                                  {
                                      if ( !m_ShaderBoot )
                                          m_ShaderBoot = std::make_unique<Assets::ShaderBoot>(
                                               m_AssetManager, m_Startup.Progress.get(),
                                               std::vector<std::string>( std::begin( kPresentPrograms ),
                                                                         std::end( kPresentPrograms ) ) );
                                      auto advanced = m_ShaderBoot->Advance( deadline );
                                      // The present's programs are adopted first: the screen leaves the cover
                                      // as soon as they resolve, while the rest of the programs still build.
                                      if ( advanced && !m_ShadersReady && PresentProgramsReady() )
                                          m_ShadersReady = true;
                                      if ( advanced && advanced.GetValue() == Core::StepState::Done )
                                      {
                                          m_ShaderBoot.reset();
                                          m_ShadersReady = true;
                                      }
                                      return advanced;
                                  },
                                  {} } );
        boot.Add( OnceStep( "runtime.clips",
                            [this]() -> Common::BoolResultStr
                            {
                                Assets::IndexAnimationClips( *m_AssetManager, *m_AnimationLibrary );
                                return BOOLSUCCESS;
                            } ) );
        // Order-free. A packaged game reads its `.destrings` out of Content.dpak through the same VFS.
        boot.Add( OnceStep( "runtime.strings",
                            [this]() -> Common::BoolResultStr
                            {
                                Assets::RequestStringTables( m_AssetManager );
                                return BOOLSUCCESS;
                            } ) );
        boot.Add( OnceStep( "runtime.systems",
                            [this]
                            {
                                const Core::WorldServices services{ m_AssetManager.get(), m_AnimationLibrary.get() };
                                return Core::CreateWorldSystems( *m_Scene, services );
                            } ) );

        // THE RENDERER, BUILT A STAGE AT A TIME BEFORE EACH Scene::Init (D10): Init's own build loop then finds
        // every stage built and returns, instead of building them all inside one call.
        boot.Add( SlicedStep( "runtime.renderer", RendererBuildBody() ) );
        boot.Add( OnceStep( "runtime.init", [this] { return m_Scene->Init(); } ) );

        if ( m_SceneExists )
        {
            // THE READ AND THE PARSE ARE SEPARATE STEPS: they fail for different reasons, one the disk (or the
            // pak), the other the JSON. A COOKED WORLD BESIDE THE SCENE IS WHAT A GAME LOADS (WorldStreamer.hpp):
            // its index and its always-loaded cell; the .desce is read only when no cook sits beside it. Both
            // reads ON A WORKER. RETURNED, not stepped over: a cooked game whose boot scene will not load has
            // nothing to run; the read's error already names the file.
            boot.Add( WorkerStep( "runtime.world",
                                  [this]() -> Common::BoolResultStr
                                  {
                                      auto cooked = Core::ReadCookedWorld( m_ScenePath );
                                      if ( !cooked )
                                          return Common::MakeError( cooked.GetError() );
                                      m_World = cooked.ExtractValue();
                                      if ( m_World.has_value() )
                                          m_SceneJson = std::move( m_World->AlwaysLoadedJson );
                                      return BOOLSUCCESS;
                                  } ) );
            boot.Add( WorkerStep( "runtime.scenefile",
                                  [this]() -> Common::BoolResultStr
                                  {
                                      if ( m_World.has_value() )
                                          return BOOLSUCCESS; // the cooked world carried the always-loaded cell
                                      auto read = Core::ExternalEntities::ReadSceneFileText( m_ScenePath );
                                      if ( !read )
                                          return Common::MakeError( read.GetError() );
                                      m_SceneJson = read.ExtractValue();
                                      return BOOLSUCCESS;
                                  } ) );
            boot.Add( OnceStep( "runtime.deserialise",
                                [this]() -> Common::BoolResultStr
                                {
                                    Core::SceneSerializer serializer( m_Scene.get(), m_AssetManager.get() );
                                    if ( const auto loaded = serializer.DeserializeFromJson( m_SceneJson, m_ScenePath );
                                         !loaded )
                                        return Common::MakeError( loaded.GetError() );
                                    m_Scene->SetFilePath( m_ScenePath );
                                    return BOOLSUCCESS;
                                } ) );
            // THE FIRST LEVEL'S DEPENDENCY CLOSURE, POLLED (D19): its reads start on the loader's workers and each
            // slice asks whether the meshes and materials have landed (Runtime::ClosureArriving, which never
            // blocks) and whether ANY started read is still outstanding (Assets::ContentWorkNow: the texture
            // source reads StartClosureReads began are among them, and nothing streams yet). Only when both are
            // zero does AwaitClosure run: its AwaitOne calls then find every read landed and only build.
            boot.Add( SlicedStep( "runtime.closure", ClosureBody() ) );
            boot.Add( SlicedStep( "runtime.renderer.scene", RendererBuildBody() ) );
            boot.Add( OnceStep( "runtime.scene.init",
                                [this]() -> Common::BoolResultStr
                                {
                                    if ( const auto init = m_Scene->Init(); !init )
                                        return init;
                                    LOG_INFO( "[Runtime] Scene loaded: {}", m_ScenePath );
                                    return BOOLSUCCESS;
                                } ) );
        }

        // PLAY, BUT NOT YET PRESENTED. Play binds the view to the scene's own CameraComponent, so a loading frame
        // renders the view the game will show; what the loading state suspends is TIME (OnUpdate's zero step).
        // Through Core::BeginPlay, the editor's Play: the level's DefaultPawn at its PlayerStart, then the view.
        boot.Add( OnceStep( "runtime.play",
                            [this]() -> Common::BoolResultStr
                            {
                                if ( const auto began = Core::BeginPlay( *m_Scene, *m_AssetManager, m_PlayRequest );
                                     !began )
                                    return Common::MakeError( "Play refused for '" + m_ScenePath +
                                                              "': " + began.GetError() );
                                return BOOLSUCCESS;
                            } ) );
        // A game never saves its world, so a partitioned one streams from its first frame. AFTER BeginPlay: the
        // pawn is the player's streaming source.
        if ( m_SceneExists )
            boot.Add( OnceStep( "runtime.stream", StreamBody() ) );

        // AND THE WORLD IS NOW THE GATE'S SUBJECT.
        boot.Add( OnceStep( "runtime.open",
                            [this]() -> Common::BoolResultStr
                            {
                                m_Content.BeginWorld( Assets::ContentWorkNow().Started );
                                m_WorldBegun = true;
                                // HERE THE PRELOAD IS OVER, which turns every later synchronous load into a reported
                                // hitch (Engine/Assets/SyncLoadLedger.hpp).
                                Assets::SyncLoadLedger::NoteBootFinished();
#if DESERT_DEV_INSTRUMENTS
                                LOG_INFO( "[SyncLoad] boot finished — {}", Assets::SyncLoadLedger::Report() );
                                LOG_INFO( "[Memory] boot finished — {}", Graphic::MemoryReadout::Take().Report() );
#endif
                                // How many handles can name their own file, and what minting them cost (§T2.4).
                                LOG_INFO( "[AssetPathIndex] boot finished — {} handle(s) can name their own path",
                                          Common::AssetPathIndex::Size() );
                                LOG_INFO( "[ContentScan] boot finished — {}",
                                          Common::Utils::ContentScanLedger::Report() );
#if DESERT_DEV_INSTRUMENTS
                                if ( m_Movie.has_value() )
                                    return BOOLSUCCESS; // rendering a movie is not launching the game: no movies
#endif
                                BeginStartupMovies();
                                return BOOLSUCCESS;
                            } ) );
        // THE LAST STEP IS THE GATE: the start is over when the world is complete (ContentGate opens), so the
        // bar reaches 1 on the frame the loading screen gives way to the game.
        boot.Add( SlicedStep( "runtime.settle",
                              [this]( const Clock::time_point ) -> StepDone {
                                  return Common::MakeSuccess( m_Content.Loading() ? Core::StepState::More
                                                                                  : Core::StepState::Done );
                              } ) );
    }

    void RuntimeLayer::FinishBoot()
    {
        m_BootSequence->LogSummary();
        // This start's phase times join the history, so the next start's estimate is this machine's (D17).
        if ( !m_Startup.Progress )
            return;
        if ( const auto saved = Core::SaveStartupHistory( m_Startup.HistoryFile, m_Startup.History,
                                                          m_Startup.Progress->Timings() );
             !saved )
            LOG_ERROR( "[Startup] the phase times of this start were not kept ('{}'): {}",
                       m_Startup.HistoryFile.string(), saved.GetError() );
    }

    void RuntimeLayer::ApplyPendingUICompositeResize()
    {
        if ( !m_PendingUICompositeResize )
            return;
        const auto [compositeW, compositeH] = *m_PendingUICompositeResize;
        m_PendingUICompositeResize.reset();
        if ( const auto resized = ResizeUIComposite( compositeW, compositeH ); !resized )
        {
            LOG_ERROR( "[Runtime] the UI composite: {}", resized.GetError() );
            m_PresentReady = false; // nothing is built against a live composite: the present re-inits
        }
    }

    void RuntimeLayer::BeginStartupMovies()
    {
        const Project::GameSettings& game = Project::CurrentGameSettings();
        if ( game.StartupMovies.empty() )
            return;
        Media::StartupMovieSettings settings;
        settings.Skippable         = game.MoviesAreSkippable;
        settings.WaitForCompletion = game.WaitForMoviesToComplete;
        const std::filesystem::path project( Project::ProjectContext::Directory() );
        for ( const std::string& movie : game.StartupMovies )
            settings.Movies.push_back( project / movie );

        if ( Audio::AudioEngine::Get().HasDevice() )
            m_StartupSound = std::make_unique<Media::MediaAudioOutput>();
        else
            LOG_WARN( "[StartupMovies] no audio device on this machine: the movies play their picture only" );
        m_StartupMovies =
             std::make_unique<Media::StartupMoviePlayer>( std::move( settings ), m_StartupSound.get() );
        m_StartupPicture               = std::make_unique<Media::MediaTexture>();
        m_StartupMovies->OnMovieFailed = []( const std::filesystem::path& movie, const std::string& error )
        {
            LOG_ERROR( "[StartupMovies] '{}' is listed in Config/Game.json and does not play: {}", movie.string(),
                       error );
        };
        m_StartupMovies->OnMovieShown = []( const std::filesystem::path& movie, std::size_t index,
                                            std::size_t count ) {
            LOG_INFO( "[StartupMovies] '{}' is on screen ({} of {})", movie.filename().string(), index + 1,
                      count );
        };
        // NOT started here: the sound is the movie's clock, and the first frames of a debug boot take seconds
        // (pipelines), so a movie started now would have played out before it was ever on screen. It starts
        // on the tick after the first presented frame; until then the cover is black.
    }

    void RuntimeLayer::TickStartupMovies( double deltaSeconds )
    {
        if ( !m_StartupMovies )
            return;
        if ( !m_StartupMoviesStarted )
        {
            if ( m_PresentedFrames == 0 )
                return;
            m_StartupMoviesStarted = true;
            // A press made before the movie was on screen is not a skip of it: the boot's frames take input
            // too, and a stray edge there ended a three-second movie after one frame (MEDIA-5).
            m_SkipStartupMovie = false;
            m_StartupMovies->Start();
            deltaSeconds = 0.0;
        }
        if ( m_SkipStartupMovie && m_StartupMovies->Skip() )
            LOG_INFO( "[StartupMovies] skipped by the player's press after {} presented frame(s)",
                      m_PresentedFrames );
        m_SkipStartupMovie = false;
        // Capped like VideoService's catch-up: a stalled frame must not jump the movie when it runs on the
        // tick clock (no audio device); with sound the clock is the samples played and this is moot.
        m_StartupMovies->Tick( std::clamp( deltaSeconds, 0.0, 0.25 ) );
        if ( !m_StartupMovies->Finished() )
        {
            const std::string error = m_StartupPicture->Update( m_StartupMovies->Player() );
            if ( !error.empty() )
                LOG_ERROR( "[StartupMovies] a decoded frame did not reach the GPU and will be retried: {}",
                           error );
            // Drawn this frame ⇒ on screen at OnFramePresented, where the movie's clock may start.
            m_StartupPictureCurrent = error.empty() && m_StartupPicture->GetImage() != nullptr;
            return;
        }
        m_StartupPictureCurrent = false;
        LOG_INFO( "[StartupMovies] over after {} presented frame(s); the world is {}", m_PresentedFrames,
                  m_Content.Loading() ? "still loading" : "complete" );
        m_StartupMovies.reset(); // the player first: it holds the sound's pointer
        m_StartupSound.reset();
    }

    bool RuntimeLayer::StartupMoviesPlaying() const
    {
        return m_StartupMovies != nullptr && !m_StartupMovies->Finished();
    }

    void RuntimeLayer::DrawStartupMovie( Graphic::Render2D::DrawList2D& dl, float w, float h )
    {
        // Opaque black first: the letterbox bars, and the whole screen before the first picture converts.
        dl.AddRectFilled( { 0.0f, 0.0f }, { w, h }, glm::vec4( 0.0f, 0.0f, 0.0f, 1.0f ) );
        if ( auto* picture = m_StartupPicture->GetImage();
             picture != nullptr && picture->GetWidth() > 0 && picture->GetHeight() > 0 )
            DrawFittedSprite( dl, *picture, w, h, 1.0f );
    }

    void RuntimeLayer::DiscardHeldInput()
    {
        m_PrevMouseDown = Input::Mouse::Get().IsMouseButtonPressed( Common::MouseButton::Left );
        m_ScrollAccum   = 0.0f;
        m_TypedText.clear();
        m_UIKeys.clear();
    }

#if DESERT_DEV_INSTRUMENTS
    Common::BoolResultStr RuntimeLayer::InitMovieTarget()
    {
        if ( !m_Movie.has_value() )
            return Common::MakeFormattedError<bool>( "--render-movie: no movie request to make a target for" );
        const MovieRenderRequest&         movie = *m_Movie;
        Graphic::FramebufferSpecification spec;
        spec.Width       = movie.Width;
        spec.Height      = movie.Height;
        spec.Attachments = { Core::Formats::ImageFormat::RGBA8F };
        spec.DebugName   = "MovieRenderTarget";
        spec.NoResizeble = true;
        m_MovieTarget    = Graphic::Framebuffer::Create( spec );
        if ( !m_MovieTarget )
            return Common::MakeFormattedError<bool>( "--render-movie: could not create the {}x{} target",
                                                     movie.Width, movie.Height );
        // Create only constructs; the first Resize makes the image, the VkRenderPass and the VkFramebuffer.
        if ( const auto made = m_MovieTarget->Resize( movie.Width, movie.Height ); !made )
            return Common::MakeFormattedError<bool>( "--render-movie: could not allocate the {}x{} target: {}",
                                                     movie.Width, movie.Height, made.GetError() );
        // No render pass object: the frame composes into this target's colour image as a graph node
        // (OnUIRender, "RuntimePresent"), cleared to opaque black there.

        // The UI view needs nothing here: under --render-movie the application's frame step IS the movie's
        // (Main.cpp SetFixedDeltaTime), and the UI is handed that step like the world (BeginUIFrame below).

        std::error_code ec;
        std::filesystem::create_directories( movie.OutDir, ec );
        if ( ec && !std::filesystem::is_directory( movie.OutDir ) )
            return Common::MakeFormattedError<bool>( "--movie-out '{}' cannot be created: {}", movie.OutDir,
                                                     ec.message() );
        LOG_INFO( "[Movie] rendering '{}' -> {} at {}x{}, {} fps, {} frame(s)", movie.Map, movie.OutDir,
                  movie.Width, movie.Height, movie.Fps, movie.FrameCount() );
        return BOOLSUCCESS;
    }

    // THE FRAME IS READ AFTER ITS PRESENT, from the offscreen target — not the swapchain — and synchronously:
    // an offline render has nobody waiting on its frame rate, and a blocking read is what keeps frame N+1's
    // draws off the image until frame N is on disk.
    void RuntimeLayer::CollectMovieFrame()
    {
        if ( !m_MovieFrameDrawn || !m_Movie.has_value() )
            return;
        m_MovieFrameDrawn               = false;
        const MovieRenderRequest& movie = *m_Movie;

        auto pixels = m_MovieTarget->GetColorAttachmentImage( 0 )->ReadPixelsRGBA8();
        if ( !pixels )
        {
            LOG_ERROR( "[Movie] frame {} could not be read back: {}", m_MovieFrame, pixels.GetError() );
            m_Application->Close( 1 );
            return;
        }
        const std::string file = movie.FramePath( m_MovieFrame ).string();
        const int         w    = static_cast<int>( movie.Width );
        const int         h    = static_cast<int>( movie.Height );
        if ( stbi_write_png( file.c_str(), w, h, 4, pixels.GetValue().data(), w * 4 ) == 0 )
        {
            LOG_ERROR( "[Movie] could not write '{}'", file );
            m_Application->Close( 1 );
            return;
        }
        if ( ++m_MovieFrame == movie.FrameCount() )
        {
            LOG_INFO( "[Movie] wrote {} frame(s) to {}", m_MovieFrame, movie.OutDir );
            m_Application->Close( 0 );
        }
    }
#endif // DESERT_DEV_INSTRUMENTS

    Common::BoolResultStr RuntimeLayer::OnDetach()
    {
        // A CLOSE DURING THE BOOT (the window is pumped while it runs): the sequence waits for its worker step,
        // whose body writes this layer's members, and the shader boot for its jobs, before anything they touch
        // is torn down below.
        m_SceneSwitch.reset(); // the same rule for a level switch's worker
        m_BootSequence.reset();
        m_ShaderBoot.reset();
        if ( m_BootScreenRead.valid() )
            m_BootScreenRead.wait(); // reads only its own copies, and is waited before the process goes on
        m_LoadingComposer.reset();  // waits for its compose jobs
        m_LoadingPainter.Release(); // a GPU image: released while the device is alive
        // A close while the screen covers: the presenter's last present completes before the device goes.
        if ( m_Presenter != nullptr )
            m_Presenter->Release();
#if DESERT_DEV_INSTRUMENTS
        for ( std::future<Common::BoolResultStr>& write : m_ShotWrites )
            write.wait(); // a posted PNG write owns its pixels and its path; it finishes before the process goes
                          // on
        m_ShotWrites.clear();
#endif
        m_StartupMovies.reset();    // before the sound: the player holds its pointer
        m_StartupSound.reset();
        m_StartupPicture.reset(); // a GPU image: released while the device is alive
        // Release the present GPU resources while the device is still alive (before engine teardown).
        m_Render2D.reset();
        m_UIRenderTextures.reset(); // destroying the captures is what returns their renderer slots
        m_BlitExecutor.reset();
        m_BlitPipeline.reset();
        m_EncodeExecutor.reset();
        m_EncodePipeline.reset();
        m_UIComposite.reset();
        m_PendingUICompositeResize.reset();
        m_PresentReady = false;
        return BOOLSUCCESS;
    }

    Core::SlicedBody RuntimeLayer::ClosureBody()
    {
        // THE LEVEL'S DEPENDENCY CLOSURE, POLLED (D19): its reads start on the loader's workers and each slice asks
        // whether the meshes and materials have landed (Runtime::ClosureArriving, which never blocks) and whether
        // ANY started read is still outstanding (Assets::ContentWorkNow: the texture source reads StartClosureReads
        // began are among them). Only when both are zero does AwaitClosure run: its AwaitOne calls then only build.
        return [this]( const std::chrono::steady_clock::time_point ) -> Common::ResultStr<Core::StepState>
        {
            if ( !m_ClosureStarted )
            {
                m_ClosureStarted = true;
                m_SceneClosure   = Runtime::SceneDependencies( *m_Scene );
                Runtime::StartClosureReads( m_SceneClosure );
                const std::string_view texture = Common::Content::KindName( Common::Content::ContentKind::Texture );
                for ( const auto& row : m_SceneClosure )
                    if ( row.Kind != texture )
                        m_ClosurePolled.push_back( row );
                return Common::MakeSuccess( Core::StepState::More );
            }
            if ( Runtime::ClosureArriving( m_ClosurePolled, 0.0f ) != 0 || Assets::ContentWorkNow().Outstanding != 0 )
                return Common::MakeSuccess( Core::StepState::More );
            const Runtime::ClosureResidency residency = Runtime::AwaitClosure( m_SceneClosure );
            LOG_INFO( "[Runtime] the scene's content: {} row(s), {} read(s), {} drawable mesh(es) resident",
                      residency.Rows, residency.Reads, residency.DrawableMeshes );
            m_SceneClosure.clear();
            m_ClosurePolled.clear();
            return Common::MakeSuccess( Core::StepState::Done );
        };
    }

    Core::SlicedBody RuntimeLayer::RendererBuildBody()
    {
        // THE RENDERER, BUILT A STAGE AT A TIME BEFORE Scene::Init (D10): Init's own loop then finds it built.
        return [this]( const std::chrono::steady_clock::time_point deadline ) -> Common::ResultStr<Core::StepState>
        {
            while ( !m_SceneRenderer->AdvanceRendererBuild() )
                if ( std::chrono::steady_clock::now() >= deadline )
                    return Common::MakeSuccess( Core::StepState::More );
            return Common::MakeSuccess( Core::StepState::Done );
        };
    }

    std::function<Common::BoolResultStr()> RuntimeLayer::StreamBody()
    {
        // A game never saves its world, so a partitioned one streams from its first frame. AFTER BeginPlay: the
        // pawn is the player's streaming source.
        return [this]() -> Common::BoolResultStr
        {
            auto streamer = m_World.has_value()
                                 ? Core::WorldStreamer::BeginCooked( *m_Scene, *m_AssetManager, std::move( *m_World ) )
                                 : Core::WorldStreamer::Begin( *m_Scene, *m_AssetManager, m_SceneJson,
                                                               std::filesystem::path( m_ScenePath ) );
            if ( !streamer )
                return Common::MakeError( streamer.GetError() );
            m_WorldStreamer = streamer.ExtractValue();
            m_World.reset();
            m_SceneJson.clear();
            return BOOLSUCCESS;
        };
    }

    Common::BoolResultStr RuntimeLayer::BeginSceneSwitch( const std::string& path )
    {
        if ( m_SceneSwitch )
            return Common::MakeFormattedError<bool>( "a level switch is running; the travel to '{}' is refused", path );
        m_SwitchCovered = false;
        m_SwitchShown   = false;
        m_SwitchOpened  = false;
        m_SceneSwitch   = std::make_unique<Core::BootSequence>( "SceneSwitch", nullptr );
        Core::BootSequence& seq = *m_SceneSwitch;

        // ASKED BEFORE ANYTHING IS TORN DOWN, ON A WORKER while the running level still plays: finding out after
        // Clear() that the target will not load would leave the game in an empty world it cannot leave. The same
        // file choice as the boot's: a cooked world beside the scene, else the .desce.
        seq.Add( Core::BootStep{
             std::string( BootLabel( "runtime.scenefile" ) ), std::string(), {},
             [this, path]() -> Common::BoolResultStr
             {
                 static constexpr std::string_view kRefused = "Scene switch refused, the running scene is untouched: {}";
                 auto                       cooked   = Core::ReadCookedWorld( path );
                 if ( !cooked )
                     return Common::MakeFormattedError<bool>( kRefused, cooked.GetError() );
                 m_World = cooked.ExtractValue();
                 if ( m_World.has_value() )
                     m_SceneJson = std::move( m_World->AlwaysLoadedJson );
                 else
                 {
                     auto read = Core::ExternalEntities::ReadSceneFileText( path );
                     if ( !read )
                         return Common::MakeFormattedError<bool>( kRefused, read.GetError() );
                     m_SceneJson = read.ExtractValue();
                 }
                 auto loadable = Core::ParseLoadableScene( path, m_SceneJson );
                 if ( !loadable )
                     return Common::MakeFormattedError<bool>( kRefused, loadable.GetError() );
                 m_SwitchScene = std::make_unique<Core::LoadableScene>( loadable.ExtractValue() );
                 return BOOLSUCCESS;
             } } );
        // THE TARGET LEVEL'S SCREEN, handed to the presenter, then one world frame out under its hold: from then
        // on the running level is not seen again, and only then is it torn down (OnFramePresented sets
        // m_SwitchShown).
        seq.Add( SwitchStep(
             "Showing the level's loading screen",
             [this, begun = false]( std::chrono::steady_clock::time_point ) mutable -> Common::ResultStr<Core::StepState>
             {
                 if ( !begun )
                 {
                     begun = true;
                     m_LoadingPainter.Release();
                     m_Picture.reset();
                     m_PictureTaken = false;
                     m_FadeStart.reset();
                     m_LoadingComposer = MakeLoadingComposer();
                     m_LoadingComposer->SetSettings(
                          SceneLoadingScreen( m_SwitchScene->Scene.Settings, Project::CurrentGameSettings().LoadingScreen ) );
                     // Covered from its first picture handed to the presenter (TickLoadingScreen), which holds the
                     // screen from then on: the world frames present nothing.
                     m_SwitchCovered = false;
                 }
                 return Common::MakeSuccess( m_SwitchShown ? Core::StepState::Done : Core::StepState::More );
             } ) );
        seq.Add( SwitchStep( "Unloading the running level",
                             OnceBody(
                                  [this]() -> Common::BoolResultStr
                                  {
                                      EngineContext::GetInstance().GetDevice()->WaitIdle(); // teardown frees GPU resources
                                      m_WorldStreamer.reset();   // streams the world about to be cleared
                                      m_Scene->Travel().Cancel(); // a travel the running level queued goes with it
                                      m_Scene->Clear();          // keeps the gameplay systems, drops the entities
                                      // EVERY RENDER-TEXTURE CAPTURE goes with the world Clear emptied: a capture is
                                      // keyed by the element entity, unique only inside its registry, and destroying
                                      // them returns their renderer slots to the level being loaded.
                                      if ( m_UIRenderTextures )
                                          m_UIRenderTextures->Reset();
                                      return BOOLSUCCESS;
                                  } ) ) );
        seq.Add( SwitchStep( std::string( BootLabel( "runtime.deserialise" ) ),
                             OnceBody(
                                  [this, path]() -> Common::BoolResultStr
                                  {
                                      Core::SceneSerializer serializer( m_Scene.get(), m_AssetManager.get() );
                                      const auto loaded = serializer.Deserialize( std::move( *m_SwitchScene ), path );
                                      m_SwitchScene.reset();
                                      if ( !loaded )
                                          return Common::MakeFormattedError<bool>(
                                               "Scene switch failed after teardown: {}", loaded.GetError() );
                                      m_Scene->SetFilePath( path );
                                      m_ScenePath      = path;
                                      m_ClosureStarted = false;
                                      m_SceneClosure.clear();
                                      m_ClosurePolled.clear();
                                      return BOOLSUCCESS;
                                  } ) ) );
        seq.Add( SwitchStep( std::string( BootLabel( "runtime.closure" ) ), ClosureBody() ) );
        seq.Add( SwitchStep( std::string( BootLabel( "runtime.renderer.scene" ) ), RendererBuildBody() ) );
        seq.Add( SwitchStep( std::string( BootLabel( "runtime.scene.init" ) ),
                             OnceBody(
                                  [this]() -> Common::BoolResultStr
                                  {
                                      if ( const auto init = m_Scene->Init(); !init )
                                          return Common::MakeFormattedError<bool>( "Scene switch init failed: {}",
                                                                                   init.GetError() );
                                      return BOOLSUCCESS;
                                  } ) ) );
        // Play first: the spawned pawn is the source the streamer begins around.
        seq.Add( SwitchStep( std::string( BootLabel( "runtime.play" ) ),
                             OnceBody(
                                  [this, path]() -> Common::BoolResultStr
                                  {
                                      if ( const auto began = Core::BeginPlay( *m_Scene, *m_AssetManager, {} ); !began )
                                          return Common::MakeFormattedError<bool>( "Play refused for '{}': {}", path,
                                                                                   began.GetError() );
                                      return BOOLSUCCESS;
                                  } ) ) );
        seq.Add( SwitchStep( std::string( BootLabel( "runtime.stream" ) ), OnceBody( StreamBody() ) ) );
        // THE SAME GATE AS THE BOOT'S: a level switch is a second world handed over at run time, its clouds and
        // layouts read on demand like the first one's, so the screen stays until it is complete.
        seq.Add( SwitchStep( std::string( BootLabel( "runtime.open" ) ),
                             OnceBody(
                                  [this, path]() -> Common::BoolResultStr
                                  {
                                      m_Content.BeginWorld( Assets::ContentWorkNow().Started );
                                      m_CoveredFrames          = 0;
                                      m_SwitchOpened           = true;
#if DESERT_DEV_INSTRUMENTS
                                      m_TravelArrived = m_TravelStart.has_value();
#endif
                                      LOG_INFO( "[Runtime] Switched scene: {}", path );
                                      return BOOLSUCCESS;
                                  } ) ) );
        seq.Add( SwitchStep( std::string( BootLabel( "runtime.settle" ) ),
                             [this]( std::chrono::steady_clock::time_point ) -> Common::ResultStr<Core::StepState> {
                                 return Common::MakeSuccess( m_Content.Loading() ? Core::StepState::More
                                                                                 : Core::StepState::Done );
                             } ) );
        LOG_INFO( "[Runtime] level travel to '{}': {} step(s); the running level plays until its screen is up", path,
                  seq.Count() );
        return BOOLSUCCESS;
    }

    void RuntimeLayer::AdvanceSceneSwitch()
    {
        if ( !m_SceneSwitch )
            return;
        const auto advanced = m_SceneSwitch->Advance( kBootSlice );
        if ( !advanced )
        {
            LOG_ERROR( "[Runtime] Level travel failed: {}", advanced.GetError() );
            EndSceneSwitch();
#if DESERT_DEV_INSTRUMENTS
            if ( m_TravelStart.has_value() )
            {
                LOG_ERROR( "[Travel] the measured travel to '{}' failed", m_Travel.Scene );
                m_Application->Close( 1 );
            }
#endif
            return;
        }
        if ( advanced.GetValue() )
        {
            m_SceneSwitch->LogSummary();
            EndSceneSwitch();
        }
    }

    void RuntimeLayer::EndSceneSwitch()
    {
        m_SceneSwitch.reset(); // first: it waits for its worker, which writes the members below
        m_SwitchScene.reset();
        m_World.reset();
        m_SceneJson.clear();
        m_SwitchCovered = false;
        m_SwitchShown   = false;
        m_SwitchOpened  = false;
    }

    Common::BoolResultStr RuntimeLayer::AdvanceBoot()
    {
        // THE BOOT, A SLICE PER TICK (D1). A refusal is the attach's refusal it used to be: logged once, and the
        // application closes with 1.
        if ( m_BootFailed || !m_BootSequence || m_BootSequence->Finished() )
            return BOOLSUCCESS;
        const auto advanced = m_BootSequence->Advance( kBootSlice );
        if ( !advanced )
        {
            m_BootFailed = true;
            LOG_ERROR( "[Runtime] the boot failed: {}", advanced.GetError() );
            m_Application->Close( 1 );
            return Common::MakeError( advanced.GetError() );
        }
        if ( advanced.GetValue() )
            FinishBoot();
        return BOOLSUCCESS;
    }

    bool RuntimeLayer::PresentProgramsReady()
    {
        auto* shaders = Runtime::ResourceRegistry::GetShaderService();
        if ( shaders == nullptr )
            return false;
        for ( const std::string_view name : kPresentPrograms )
            if ( !shaders->GetByName( std::string( name ) ) )
                return false;
        return true;
    }

    std::shared_ptr<Graphic::Framebuffer> RuntimeLayer::ComposeTarget() const
    {
        // A movie composes into its own offscreen target of the requested size; the game into the back buffer.
#if DESERT_DEV_INSTRUMENTS
        if ( m_Movie.has_value() )
            return m_MovieTarget;
#endif
        return Graphic::Renderer::GetInstance().GetCompositeFramebuffer();
    }

    Common::BoolResultStr RuntimeLayer::EnsurePresent()
    {
        if ( m_PresentReady || !m_ShadersReady )
            return BOOLSUCCESS;
        const auto target = ComposeTarget();
        if ( !target || target->GetFramebufferWidth() == 0 || target->GetFramebufferHeight() == 0 )
            return BOOLSUCCESS; // a minimised window has no target: the present is built when it has one
        return InitPresent( target );
    }

    void RuntimeLayer::OnCoverTick()
    {
        // THE LAYER'S FIRST TICK UNDER THE PRESENTER (LoadingHoldMode::SkipFrames, held by the application since
        // the swap chain): a boot slice, the screen composed and handed over, then the hold turns to world frames.
        // The layer's frames run from the next iteration and present nothing while the screen covers, so whatever
        // they cost, the presenter keeps presenting. A refused boot is logged and closing: its frames end the run.
        Assets::AsyncAssetLoader::Get().Pump();
        if ( AdvanceBoot() )
            TickLoadingScreen();
        m_Presenter->Hold( Core::LoadingHoldMode::WorldFrames );
    }

    std::unique_ptr<UI::LoadingScreenComposer> RuntimeLayer::MakeLoadingComposer() const
    {
        return std::make_unique<UI::LoadingScreenComposer>( Common::JobSystem::Get(),
                                                            Common::Constants::Path::ASSETS_PATH,
                                                            Common::Constants::Path::FONTS_PATH / "Roboto-Regular.ttf" );
    }

    void RuntimeLayer::TickLoadingScreen()
    {
        const auto now = Core::StartupClock::now();
#if DESERT_DEV_INSTRUMENTS
        // The hand-off from the cover happened before this layer's first tick: the application released the cover
        // once the presenter had presented, so this tick is the hand-off's upper bound.
        if ( m_CoverHandoffMs == 0.0 )
            m_CoverHandoffMs = MsSince( m_Startup.ProcessStart );
#endif
        // THE FIRST LEVEL'S SCREEN, once the worker has read it out of the scene file.
        if ( m_BootScreenRead.valid() &&
             m_BootScreenRead.wait_for( std::chrono::seconds( 0 ) ) == std::future_status::ready )
        {
            auto read = m_BootScreenRead.get();
            if ( !read )
                LOG_ERROR( "[Runtime] the loading screen of '{}' was not read, the project's is shown: {}", m_ScenePath,
                           read.GetError() );
            if ( m_LoadingComposer )
                m_LoadingComposer->SetSettings( read ? read.GetValue() : Project::CurrentGameSettings().LoadingScreen );
        }
        bool movieFrame = StartupMoviesPlaying();
#if DESERT_DEV_INSTRUMENTS
        movieFrame = movieFrame || m_Movie.has_value();
#endif

        // THE PICTURE, composed on workers at the frame's size with this tick's stage, tip and progress; handed to
        // the presenter, and to this host's painter (for the fade) once the present exists.
        if ( m_LoadingComposer && !m_BootScreenRead.valid() )
        {
            const Project::LoadingScreenSettings& settings = m_LoadingComposer->Settings();
            const auto                            target   = ComposeTarget();
            uint32_t width  = target ? target->GetFramebufferWidth() : 0;
            uint32_t height = target ? target->GetFramebufferHeight() : 0;
            if ( width == 0 || height == 0 )
            {
                const auto window = EngineContext::GetInstance().GetWindow();
                width             = window->GetWidth();
                height            = window->GetHeight();
            }
            UI::LoadingScreenState state;
            state.Development   = DESERT_DEV_INSTRUMENTS != 0;
            const bool showStage = settings.ShowStage == Project::LoadingStageVisibility::Always ||
                                   ( settings.ShowStage == Project::LoadingStageVisibility::DevOnly && state.Development );
            if ( m_SceneSwitch )
            {
                const size_t count = std::max<size_t>( 1, static_cast<size_t>( m_SceneSwitch->Count() ) );
                const size_t index = std::min( static_cast<size_t>( m_SceneSwitch->CurrentIndex() ), count );
                m_LoadingFraction  = static_cast<float>( index ) / static_cast<float>( count );
                if ( showStage )
                    state.Stage = std::format( "{} {}/{}", m_SceneSwitch->CurrentLabel(), std::min( index + 1, count ),
                                               count );
            }
            else if ( m_BootSequence && !m_BootSequence->Finished() && m_Startup.Progress )
            {
                // The smallest bar step a player can see: one pixel of a bar a third of the width wide.
                const double minVisibleStep =
                     std::clamp( 1.0 / std::max( 1.0, static_cast<double>( width ) * 0.34 ), 0.0005, 0.1 );
                const auto view   = m_Startup.Progress->Sample( now, minVisibleStep );
                m_LoadingFraction = static_cast<float>( view.Fraction );
                if ( showStage )
                    state.Stage = std::format( "{} {}/{}", view.Phase, view.PhaseNumber, view.PhaseCount );
            }
            else
                m_LoadingFraction = 1.0f;
            state.Fraction          = m_LoadingFraction;
            const double tipSeconds = std::max( 0.5, static_cast<double>( settings.TipSeconds ) );
            state.TipIndex          = m_TipStart + static_cast<uint32_t>(
                                                  std::chrono::duration<double>( now - m_LoadingSince ).count() / tipSeconds );
            m_LoadingComposer->Request( width, height, state );
            m_Presenter->SetProgress( m_LoadingFraction, state.Stage );
            if ( auto picture = m_LoadingComposer->Poll() )
            {
                m_Presenter->SetPicture( picture );
                m_Picture = std::move( picture );
                if ( !m_PictureTaken )
                {
                    m_PictureTaken = true;
#if DESERT_DEV_INSTRUMENTS
                    m_PictureHandedAt = now;
#endif
                    // A switch's screen is up from its first picture: the presenter holds it from this tick
                    // (SyncPresenterHold), and the running level gives way to it.
                    if ( m_SceneSwitch && !m_SwitchCovered )
                    {
                        m_SwitchCovered = true;
                        m_LoadingSince  = now;
                    }
                }
            }
        }

        // COVERING: until the world is open and complete, while a switch's screen is up, and for the authored
        // minimum once a picture shows (not under a movie, which owns the frame).
        bool covers = !m_WorldBegun || m_Content.Loading() || ( m_SceneSwitch && m_SwitchCovered );
        if ( !covers && !movieFrame && m_LoadingComposer && m_PictureTaken && !m_FadeStart.has_value() &&
             std::chrono::duration<double>( now - m_LoadingSince ).count() <
                  static_cast<double>( m_LoadingComposer->Settings().MinimumSeconds ) )
            covers = true;
        m_ScreenCovers = covers;
        // THE FADE'S PICTURE: the presenter's last one, uploaded once, the tick the screen stops covering. While it
        // covers, the presenter draws it and this host's painter draws nothing, so nothing is uploaded here.
        if ( !covers && m_Picture && m_PresentReady && !m_LoadingPainter.HasPicture() )
        {
            if ( const auto uploaded = m_LoadingPainter.Upload( *m_Picture ); !uploaded )
                LOG_ERROR( "[Runtime] the loading screen's picture did not reach the GPU (its fade is not drawn): {}",
                           uploaded.GetError() );
            m_Picture.reset();
        }
        if ( covers )
        {
            m_FadeStart.reset();
            m_ScreenAlpha = 1.0f;
            return;
        }
        if ( m_SceneSwitch || !m_LoadingComposer )
        {
            m_ScreenAlpha = 0.0f; // a switch whose screen is not up yet, or no screen at all: the level is the frame
            return;
        }
        // FADING (LoadingScreenSettings::FadeOut) over the first frames of the level; then the screen goes.
        if ( !m_FadeStart.has_value() )
            m_FadeStart = now;
        const double fadeOut = static_cast<double>( m_LoadingComposer->Settings().FadeOut );
        const double faded   = std::chrono::duration<double>( now - *m_FadeStart ).count();
        m_ScreenAlpha        = movieFrame || fadeOut <= 0.0 || !m_LoadingPainter.HasPicture()
                                    ? 0.0f
                                    : static_cast<float>( 1.0 - faded / fadeOut );
        if ( m_ScreenAlpha > 0.0f )
            return;
        m_ScreenAlpha = 0.0f;
        m_LoadingPainter.Release();
        m_LoadingComposer.reset();
        m_Picture.reset();
        m_PictureTaken = false;
    }

#if DESERT_DEV_INSTRUMENTS
    namespace
    {
        // A shot's folder exists before anything writes into it.
        [[nodiscard]] Common::BoolResultStr MakeShotFolder( const std::filesystem::path& file )
        {
            if ( !file.has_parent_path() || file.parent_path().empty() )
                return BOOLSUCCESS;
            std::error_code ec;
            std::filesystem::create_directories( file.parent_path(), ec );
            if ( ec && !std::filesystem::exists( file.parent_path() ) )
                return Common::MakeFormattedError<bool>( "could not create '{}': {}", file.parent_path().string(),
                                                         ec.message() );
            return BOOLSUCCESS;
        }

        // How long a run's end waits for the presenter's capture in flight: one present, its read-back and the PNG
        // write of a 4K frame fit in it many times; past it the capture is lost and the run fails, saying so.
        constexpr std::chrono::milliseconds kLoadingCaptureWait{ 10000 };
    } // namespace

    void RuntimeLayer::AdvanceShotClock()
    {
        if ( m_ShotSettledAt )
            return;
        using Graphic::PipelineRole;
        const auto&    builds  = Graphic::PipelineBuilds::Get();
        const uint64_t started = builds.Started( PipelineRole::Engine ) + builds.Started( PipelineRole::Material );
        const size_t   pending = builds.Pending( PipelineRole::Engine ) + builds.Pending( PipelineRole::Material );
        const bool     settled = pending == 0 && started == m_ShotCompilesStarted && m_GameFrames > 1;
        m_ShotCompilesStarted  = started;
        if ( !settled )
            return;
        // This game frame is shot frame 1.
        m_ShotSettledAt = m_GameFrames - 1;
        LOG_INFO(
             "[Shot] the world settled at game frame {} ({} pipeline compiles done): shot frames count from it",
             m_GameFrames, started );
    }

    void RuntimeLayer::RecordShotIfDue()
    {
        const auto& shot = RuntimeShot::Get();
        // THE GAME'S SHOT (--shot): counted in GAME frames from 1 (m_GameFrames already counts this one), so a
        // slower boot photographs the same moment of play rather than a loading screen.
        // A SERIES (--shot-count) records its next frame on each following game frame.
        const bool gameDue = shot.Active() && !m_ShotPending && m_ShotNext < shot.Count && m_FrameShowsGame &&
                             ShotClockRuns() && ShotFrames() == shot.Frames + m_ShotNext;
        // THE MEASURED TRAVEL'S GAME FRAME (--travel): the travelled level's first.
        const bool travelDue = m_TravelArrived && m_TravelShot == BootShotState::Waiting && m_FrameShowsGame;
        if ( !gameDue && !travelDue )
            return;
        // Decided either way: OnFramePresented collects it, and a capture that was refused fails the collect.
        if ( gameDue )
            m_ShotPending = true;
        else
            m_TravelShot = BootShotState::Recorded;

        const auto swapChain = EngineContext::GetInstance().GetWindow()->GetWindowSwapChain();
        if ( !swapChain )
        {
            LOG_ERROR( "[Shot] there is no swapchain to capture the presented frame from." );
            return;
        }
        if ( const auto recorded = swapChain->RecordFrameCapture(); !recorded )
            LOG_ERROR( "[Shot] {}", recorded.GetError() );
    }

    Common::BoolResultStr RuntimeLayer::ApplyShotAntiAliasing() const
    {
        const std::string& name = RuntimeShot::Get().AntiAliasing;
        if ( name.empty() )
            return BOOLSUCCESS;
        namespace SC = Common::Scalability;
        // The device's own list, as the quality menu offers it: a method this machine does not run is refused with
        // the names it does, never replaced by another.
        std::string offered;
        for ( const SC::AntiAliasingMethod method : SC::QualityState::Catalog().AntiAliasingMethods )
        {
            const std::string methodName = rfl::enum_to_string( method );
            if ( methodName != name )
            {
                offered += offered.empty() ? "" : ", ";
                offered += methodName;
                continue;
            }
            const auto report = SC::QualityState::SetOverride(
                 SC::Parameter::AntiAliasingMethod, static_cast<SC::ParameterValue>( method ) );
            if ( !report.Refused.empty() )
                return Common::MakeFormattedError<bool>( "--shot-aa {}: {}", name, report.Refused );
            LOG_INFO( "[Shot] anti-aliasing method {} for this run (QualityState override, not saved)", name );
            return BOOLSUCCESS;
        }
        return Common::MakeFormattedError<bool>( "--shot-aa '{}' is not a method this device offers; it offers: {}",
                                                 name, offered );
    }

    void RuntimeLayer::SendHeldKey( const bool pressed )
    {
        // The window's installed callback, read the way GLFW allows (set returns the previous one, put back at
        // once): the press then takes the route of a real key, the window's event routing to OnKeyPressed.
        static_assert( GLFW_KEY_A == 'A' && GLFW_KEY_Z == 'Z' && GLFW_KEY_0 == '0' && GLFW_KEY_9 == '9',
                       "RuntimeShot::HoldKey is the key's ASCII code, which GLFW uses as the key code" );
        m_HoldPressed      = pressed;
        auto* const window = static_cast<GLFWwindow*>( EngineContext::GetInstance().GetNativeWindowHandle() );
        if ( window == nullptr )
        {
            LOG_ERROR( "[Shot] --shot-hold: there is no window to press the key in" );
            m_ShotExitCode = 1;
            return;
        }
        const GLFWkeyfun callback = glfwSetKeyCallback( window, nullptr );
        glfwSetKeyCallback( window, callback );
        if ( callback == nullptr )
        {
            LOG_ERROR( "[Shot] --shot-hold: the window has no key callback to press the key through" );
            m_ShotExitCode = 1;
            return;
        }
        const int key = static_cast<int>( RuntimeShot::Get().HoldKey );
        callback( window, key, glfwGetKeyScancode( key ), pressed ? GLFW_PRESS : GLFW_RELEASE, 0 );
        LOG_INFO( "[Shot] --shot-hold: key {} {} at game frame {}", RuntimeShot::Get().HoldKey,
                  pressed ? "pressed" : "released", m_GameFrames + ( pressed ? 1u : 0u ) );
    }

    void RuntimeLayer::SendSway()
    {
        // The window's installed cursor callback, read as SendHeldKey reads the key one: the move takes the route
        // of a real mouse into Mouse::OnCursorPos, whose delta feeds the look action.
        auto* const window = static_cast<GLFWwindow*>( EngineContext::GetInstance().GetNativeWindowHandle() );
        const GLFWcursorposfun callback = window != nullptr ? glfwSetCursorPosCallback( window, nullptr ) : nullptr;
        if ( window != nullptr )
            glfwSetCursorPosCallback( window, callback );
        if ( callback == nullptr )
        {
            LOG_ERROR( "[Shot] --shot-sway: the window has no cursor callback to move the mouse through" );
            m_ShotExitCode = 1;
            return;
        }
        const auto& shot = RuntimeShot::Get();
        const bool  up   = ( m_SwayFrames / shot.SwayPeriod ) % 2 == 0;
        m_SwayY += up ? -shot.SwayPixels : shot.SwayPixels;
        ++m_SwayFrames;
        callback( window, 0.0, m_SwayY );
        if ( m_SwayFrames == 1 )
            LOG_INFO( "[Shot] --shot-sway: {} px a frame, {} frames each way, from game frame {}", shot.SwayPixels,
                      shot.SwayPeriod, m_GameFrames + 1 );
    }

    void RuntimeLayer::RequestLoadingShotIfDue()
    {
        // THE LOADING SCREEN IS THE PRESENTER'S: its shot is the presenter's next present, read back and written
        // on a worker. Asked two present periods after the screen's first picture was handed over, so the present
        // it reads carries that picture and not the one before it; one capture at a time.
        if ( !m_PictureTaken || m_Presenter->CapturePending() ||
             MsSince( m_PictureHandedAt ) < 2.0 * Core::kLoadingPresentPeriodMs )
            return;
        const auto& shot = RuntimeShot::Get();
        // --boot-shot: the boot's authored screen. --travel: the travel's first loading screen.
        const bool bootDue   = !shot.BootShot.empty() && m_BootShot == BootShotState::Waiting;
        const bool travelDue = !bootDue && m_TravelStart.has_value() && m_SceneSwitch &&
                               m_TravelLoadingShot == BootShotState::Waiting;
        if ( !bootDue && !travelDue )
            return;
        BootShotState&                                state = bootDue ? m_BootShot : m_TravelLoadingShot;
        std::shared_ptr<const Common::BoolResultStr>& write = bootDue ? m_BootShotWrite : m_TravelLoadingShotWrite;
        const std::filesystem::path                   file( bootDue ? shot.BootShot : m_Travel.LoadingShot() );
        state = BootShotState::Recorded;
        if ( const auto folder = MakeShotFolder( file ); !folder )
        {
            LOG_ERROR( "[Shot] the loading screen: {}", folder.GetError() );
            state          = BootShotState::Collected;
            m_ShotExitCode = 1;
            return;
        }
        write = m_Presenter->CaptureNextPresent( file );
        if ( !write )
        {
            LOG_ERROR( "[Shot] the loading presenter refused the capture of '{}'", file.string() );
            state          = BootShotState::Collected;
            m_ShotExitCode = 1;
        }
    }

    void RuntimeLayer::CollectLoadingShots()
    {
        if ( m_Presenter->CapturePending() )
            return; // the one capture in flight is not written yet
        const auto collect = [this]( BootShotState& state, std::shared_ptr<const Common::BoolResultStr>& write,
                                     const std::string_view what )
        {
            if ( state != BootShotState::Recorded )
                return;
            state = BootShotState::Collected;
            if ( !write || !*write )
            {
                LOG_ERROR( "[Shot] {}: {}", what,
                           write ? write->GetError() : std::string( "no capture was taken" ) );
                m_ShotExitCode = 1;
            }
            else
                LOG_INFO( "[Shot] {} written by the loading presenter", what );
            write.reset();
        };
        collect( m_BootShot, m_BootShotWrite, "the loading screen" );
        collect( m_TravelLoadingShot, m_TravelLoadingShotWrite, "the travel's loading screen" );
    }

    bool RuntimeLayer::WaitLoadingCapture()
    {
        const auto until = std::chrono::steady_clock::now() + kLoadingCaptureWait;
        while ( m_Presenter->CapturePending() )
        {
            if ( std::chrono::steady_clock::now() >= until )
                return false;
            std::this_thread::sleep_for( std::chrono::milliseconds( 1 ) );
        }
        return true;
    }

    void RuntimeLayer::FinishShotsAndClose()
    {
        // THE RUN ENDS ONCE EVERY SHOT IS ON DISK: the posted PNG writes, then the presenter's capture in flight.
        for ( std::future<Common::BoolResultStr>& write : m_ShotWrites )
            if ( const auto written = write.get(); !written )
            {
                LOG_ERROR( "[Shot] {}", written.GetError() );
                m_ShotExitCode = 1;
            }
        m_ShotWrites.clear();
        if ( !WaitLoadingCapture() )
        {
            LOG_ERROR( "[Shot] the loading presenter's capture was not written within {} ms",
                       kLoadingCaptureWait.count() );
            m_ShotExitCode = 1;
        }
        else
            CollectLoadingShots();
        m_Application->Close( m_ShotExitCode );
    }

    Common::BoolResultStr RuntimeLayer::WriteCapturedFrame( const std::string& file )
    {
        // The read-back (the device idle, the copy out of the staging buffer) is the measuring tool's time on this
        // thread: the gap between presents restarts when it ends, on every return. The PNG's encode and write go
        // to a worker; FinishShotsAndClose waits for them before the run closes.
        struct RestartGap
        {
            Core::StartupClock::time_point& At;
            ~RestartGap() { At = Core::StartupClock::now(); }
        } restartGap{ m_LastPresentAt };
        const auto swapChain = EngineContext::GetInstance().GetWindow()->GetWindowSwapChain();
        if ( !swapChain )
            return Common::MakeError( "the swapchain went away before the captured frame could be collected" );
        if ( const auto folder = MakeShotFolder( std::filesystem::path( file ) ); !folder )
            return Common::MakeError( folder.GetError() );
        // The copy was submitted with this frame; waiting is what makes the staging buffer readable.
        Graphic::Renderer::GetInstance().WaitDeviceIdle();
        uint32_t width  = 0;
        uint32_t height = 0;
        auto     pixels = swapChain->TakeCapturedFrameRGBA8( width, height );
        if ( !pixels )
            return Common::MakeError( pixels.GetError() );
        stbi_flip_vertically_on_write( 0 ); // stb's one global, set on this thread and never by a worker
        m_ShotWrites.push_back( Common::JobSystem::Get().Async(
             [file, width, height, frame = m_PresentedFrames,
              rgba = pixels.ExtractValue()]() noexcept -> Common::BoolResultStr
             {
                 if ( stbi_write_png( file.c_str(), static_cast<int>( width ), static_cast<int>( height ), 4,
                                      rgba.data(), static_cast<int>( width ) * 4 ) == 0 )
                     return Common::MakeFormattedError<bool>( "stb_image_write refused to write '{}'", file );
                 LOG_INFO( "[Shot] wrote presented frame {} -> {} ({}x{})", frame, file, width, height );
                 return BOOLSUCCESS;
             } ) );
        return BOOLSUCCESS;
    }

    void RuntimeLayer::WriteBootReportIfAsked()
    {
        const auto& shot = RuntimeShot::Get();
        if ( shot.BootReport.empty() )
            return;
        Core::BootReport report;
        // FIRST PAINT: the application's boot cover's first picture (it paints before any layer runs), else this
        // host's first tick. FIRST LOADING: the authored picture's first time on screen, whichever showed it.
        const double coverPicture = m_Cover != nullptr ? m_Cover->FirstPictureMs() : 0.0;
        report.FirstPaintMs       = coverPicture > 0.0 ? coverPicture : m_CoverHandoffMs;
        report.FirstLoadingMs     = coverPicture > 0.0 && ( m_FirstLoadingMs == 0.0 || coverPicture < m_FirstLoadingMs )
                                         ? coverPicture
                                         : m_FirstLoadingMs;
        report.LoadingLagMs       = std::max( 0.0, report.FirstLoadingMs - report.FirstPaintMs );
        report.CoverHandoffMs     = m_CoverHandoffMs;
        report.FirstGameFrameMs   = m_FirstGameFrameMs;
        // THE LONGEST GAP, one owner per phase: the cover's paints while it was held, the presenter's presents
        // while it held the screen, then this host's presents from the hand-back on (the frame shot's read-back
        // taken out, RestartGap). The largest, named by its owner ('cover:', 'presenter:' or 'host:' before the
        // step label) - the BOOT's, frozen at the first write (the first game frame): a travel's rewrite reports
        // its own gap apart.
        if ( !m_BootGap )
        {
            m_BootGap.emplace( m_HostGapMs,
                               "host:" + ( m_HostGapAt.empty() ? std::string( "none" ) : m_HostGapAt ) );
            if ( m_BootPresenterGap && m_BootPresenterGap->first > m_BootGap->first )
                m_BootGap.emplace( m_BootPresenterGap->first,
                                   "presenter:" + ( m_BootPresenterGap->second.empty()
                                                         ? std::string( "none" )
                                                         : m_BootPresenterGap->second ) );
            const double coverGap = m_Cover != nullptr ? m_Cover->LongestPaintGapMs() : 0.0;
            if ( m_Cover != nullptr && coverGap >= m_BootGap->first )
                m_BootGap.emplace( coverGap, "cover:" + m_Cover->LongestPaintGapAt() );
        }
        report.LongestGapMs = m_BootGap->first;
        report.LongestGapAt = m_BootGap->second;
        const Graphic::PipelineBuilds::CompileStats pipelines = Graphic::PipelineBuilds::ReadCompileStats();
        report.SlowestPipelineMs = pipelines.SlowestMs;
        report.SlowestPipeline   = pipelines.Slowest;
        report.PipelinesCreated  = pipelines.Created;
        report.PipelinesCacheHit = pipelines.CacheHit;
        report.TravelLoadingMs   = m_TravelLoadingMs;
        report.TravelGapMs       = m_TravelGapMs;
        report.TravelFrameMs     = m_TravelFrameMs;
        if ( const auto written = Core::WriteBootReport( shot.BootReport, report ); !written )
        {
            LOG_ERROR( "[Boot] the boot report: {}", written.GetError() );
            m_ShotExitCode = 1;
            return;
        }
        LOG_INFO( "[Boot] first paint {:.1f} ms, first loading screen {:.1f} ms, hand-off {:.1f} ms, first game frame "
                  "{:.1f} ms, longest gap {:.1f} ms at '{}'; travel: screen {:.1f} ms, gap {:.1f} ms, frame {:.1f} ms "
                  "-> {}",
                  report.FirstPaintMs, report.FirstLoadingMs, report.CoverHandoffMs, report.FirstGameFrameMs,
                  report.LongestGapMs, report.LongestGapAt, report.TravelLoadingMs, report.TravelGapMs,
                  report.TravelFrameMs, shot.BootReport );
    }

    void RuntimeLayer::BeginMeasuredTravel()
    {
        // THE WORLD'S OWN TRAVEL, the call a UI button or a script makes: queued now, begun at the next tick.
        if ( const auto opened = m_Scene->Travel().Open( m_Travel.Scene ); !opened )
        {
            LOG_ERROR( "[Travel] '{}': {}", m_Travel.Scene, opened.GetError() );
            m_ShotExitCode = 1;
            FinishShotsAndClose(); // the game shot's PNG is on disk before the run fails
            return;
        }
        m_TravelStart = Core::StartupClock::now();
        LOG_INFO( "[Travel] to '{}', timed from this frame", m_Travel.Scene );
    }

    // A game present of the measured travel: before the switch's screen is held, and from the hand-back on (the
    // presenter's gaps over the hold are taken at the hand-back, ReleasePresenter).
    void RuntimeLayer::MeasureTravelPresent( const double gapMs )
    {
        if ( !m_TravelStart.has_value() || m_TravelFrameMs > 0.0 )
            return;
        m_TravelGapMs      = std::max( m_TravelGapMs, gapMs );
        const double since = MsSince( *m_TravelStart );
        if ( gapMs > 100.0 )
        {
            using Graphic::PipelineRole;
            const auto& builds = Graphic::PipelineBuilds::Get();
            LOG_INFO( "[Travel] present gap {:.1f} ms at {:.1f} ms, step '{}', pipelines finished {} pending {}", gapMs,
                      since, Core::MainThreadStep(),
                      builds.Finished( PipelineRole::Engine ) + builds.Finished( PipelineRole::Material ),
                      builds.Pending( PipelineRole::Engine ) + builds.Pending( PipelineRole::Material ) );
        }
        if ( m_TravelArrived && m_FrameShowsGame )
            m_TravelFrameMs = since;
    }

#endif // DESERT_DEV_INSTRUMENTS

    void RuntimeLayer::OnFramePresented()
    {
        ++m_PresentedFrames;
        if ( m_StartupMovies && m_StartupPictureCurrent )
            m_StartupMovies->NotifyFramePresented(); // the first shown frame of a movie starts its clock
        // A world frame built under the switch's screen is out: the running level is not seen again (the presenter
        // holds the screen), and its teardown may begin.
        if ( m_SceneSwitch && m_SwitchCovered && m_FrameCovered )
            m_SwitchShown = true;
#if DESERT_DEV_INSTRUMENTS
        if ( m_Movie.has_value() )
        {
            CollectMovieFrame();
            return;
        }
#endif

#if !DESERT_DEV_INSTRUMENTS
        // A shipping player counts its presented frames and does nothing else here: the capture that used
        // to end the process on a chosen frame is not in this binary. Early-returning keeps the counter
        // above as the only statement, rather than leaving a function whose body is all preprocessor.
        return;
#else
        const auto&  shot       = RuntimeShot::Get();
        const double sinceStart = MsSince( m_Startup.ProcessStart );
        CollectLoadingShots();
        // A FRAME UNDER THE PRESENTER PRESENTED NOTHING: the screen's gaps then are the presenter's (taken at the
        // hand-back), and this host's count from the hand-back on.
        if ( !m_FrameCovered )
        {
            const auto   presentAt = Core::StartupClock::now();
            const double gapMs =
                 m_LastPresentAt == Core::StartupClock::time_point{}
                      ? 0.0
                      : std::chrono::duration<double, std::milli>( presentAt - m_LastPresentAt ).count();
            m_LastPresentAt = presentAt;
            if ( m_FirstGameFrameMs == 0.0 && gapMs > m_HostGapMs )
            {
                m_HostGapMs = gapMs;
                m_HostGapAt = m_BootSequence && !m_BootSequence->Finished()
                                   ? std::string( m_BootSequence->CurrentLabel() )
                                   : std::string( "the content gate" );
            }
            MeasureTravelPresent( gapMs );
        }
        if ( m_FrameDrawsGame && m_FirstGameFrameMs == 0.0 )
            m_FirstGameFrameMs = sinceStart;

        // THE TRAVELLED LEVEL'S FIRST GAME FRAME ENDS A MEASURED RUN, after the report is rewritten with its timers.
        if ( m_TravelShot == BootShotState::Recorded )
        {
            m_TravelShot = BootShotState::Collected;
            if ( const auto written = WriteCapturedFrame( m_Travel.Shot ); !written )
            {
                LOG_ERROR( "[Shot] the travelled level: {}", written.GetError() );
                m_ShotExitCode = 1;
            }
            if ( m_TravelLoadingShot == BootShotState::Waiting )
            {
                LOG_ERROR( "[Shot] the travel to '{}' presented no loading screen before its first game frame",
                           m_Travel.Scene );
                m_ShotExitCode = 1;
            }
            WriteBootReportIfAsked();
            FinishShotsAndClose();
            return;
        }
        if ( m_FrameShowsGame && !m_BootReportWritten )
        {
            m_BootReportWritten = true;
            WriteBootReportIfAsked();
        }
        if ( !shot.Active() || !m_ShotPending )
            return;
        m_ShotPending        = false;
        const uint32_t index = m_ShotNext++;
        // A frame that could not be written fails the series at its close (exit 1); the rest are still taken, so
        // the log names every missing one.
        if ( const auto written = WriteCapturedFrame( shot.FramePath( index ) ); !written )
        {
            LOG_ERROR( "[Shot] frame {} of {}: {}", index, shot.Count, written.GetError() );
            m_ShotExitCode = 1;
        }
        else
        {
            LOG_INFO( "[Shot] that was game frame {}; the world was {} at that frame.", shot.Frames + index,
                      m_Content.Loading() ? "still loading" : "complete" );
            // HDR-OUTPUT p4: on an HDR output the PNG is the SDR rendition; the HDR one's peak goes to the log.
            m_SceneRenderer->LogHdrRenditionPeak();
        }
        if ( m_ShotNext < shot.Count )
            return; // the series goes on
        if ( m_HoldPressed )
            SendHeldKey( false ); // released after the series' last frame, as a player lets the key go
        if ( m_ShotExitCode == 0 && m_Travel.Active() )
        {
            BeginMeasuredTravel(); // the run now ends on the travelled level's frame; the shot's PNG writes
                                   // meanwhile
            return;
        }
        FinishShotsAndClose();
#endif // DESERT_DEV_INSTRUMENTS
    }

    void RuntimeLayer::OnContentReady()
    {
        LOG_INFO( "[Runtime] the world is complete after {} settling frame(s) / {} frame(s) under the loading "
                  "presenter, {:.1f} ms; {} read(s) have gone to a worker this session. Until this tick the "
                  "presenter carried the loading screen, not the scene -- which is the difference between "
                  "a lazy loader and a game that shows a sky it has not read yet.",
                  m_Content.FramesWaited(), m_CoveredFrames, m_Content.ElapsedMs(),
                  Assets::AsyncAssetLoader::Get().StartedCount() );

        // A STARTUP MOVIE STILL UP is told the game is ready (it ends now unless the project waits for the movies).
        if ( m_StartupMovies )
            m_StartupMovies->NotifyContentReady();
    }

    void RuntimeLayer::DrawLoadingFade( Graphic::Render2D::DrawList2D& dl, float w, float h )
    {
        // THE FADE-OUT OVER THE FIRST GAME FRAMES: the presenter's last picture, the same pixels, going
        // transparent over the scene. While the screen covers, the presenter shows it and this frame draws
        // nothing.
        if ( !m_LoadingComposer || !m_LoadingPainter.HasPicture() )
            return;
        m_LoadingPainter.Draw( dl, w, h, m_LoadingComposer->Settings(), m_LoadingFraction, MsSince( m_LoadingSince ),
                               m_ScreenAlpha );
    }

    bool RuntimeLayer::SyncPresenterHold()
    {
        // THE LOADING SCREEN IS THE PRESENTER'S WHILE IT COVERS: held for world frames (the world ticks and loads,
        // its frames present nothing), handed back the tick the content gate opens. A startup movie draws in the
        // world frame, so the presenter lets go while one plays and takes the screen again if it still covers.
        const bool covers = m_ScreenCovers && !StartupMoviesPlaying();
        if ( covers && !m_Presenter->IsHeld() )
        {
            // Each hold's gap is its own: read and kept (the largest) at its hand-back, ReleasePresenter.
            m_Presenter->ResetGap();
            m_Presenter->Hold( Core::LoadingHoldMode::WorldFrames );
        }
        else if ( !covers && m_Presenter->IsHeld() )
            ReleasePresenter();
#if DESERT_DEV_INSTRUMENTS
        if ( m_Presenter->IsHeld() && m_PictureTaken )
        {
            // The authored picture is handed to a held presenter: it is on screen within one present period.
            if ( m_FirstLoadingMs == 0.0 )
                m_FirstLoadingMs = MsSince( m_Startup.ProcessStart );
            if ( m_TravelStart.has_value() && m_SceneSwitch && m_TravelLoadingMs == 0.0 )
                m_TravelLoadingMs = MsSince( *m_TravelStart );
        }
#endif
        return m_Presenter->IsHeld();
    }

    void RuntimeLayer::ReleasePresenter()
    {
        // THE HAND-BACK: the views still rendering a held frame finish first, then the presenter stops; the next
        // RuntimePresent imports the back buffer and draws the scene under the fade.
        Engine::RenderTask::Get().JoinViews();
#if DESERT_DEV_INSTRUMENTS
        // A loading shot asked of the presenter is written before it lets go, or the run fails on it at its end.
        if ( ( m_BootShot == BootShotState::Recorded || m_TravelLoadingShot == BootShotState::Recorded ) &&
             !WaitLoadingCapture() )
            LOG_ERROR( "[Shot] the loading presenter's capture was still pending at the hand-back" );
#endif
        m_Presenter->Release();
        const auto now = Core::StartupClock::now();
#if DESERT_DEV_INSTRUMENTS
        CollectLoadingShots();
        // THE PRESENTER'S LONGEST GAP OVER THE HOLD: the travel's, while one is measured, else the boot's.
        const double gapMs = m_Presenter->LongestPresentGapMs();
        if ( m_TravelStart.has_value() && m_TravelFrameMs == 0.0 )
        {
            m_TravelGapMs = std::max( m_TravelGapMs, gapMs );
            LOG_INFO( "[Travel] presenter gap {:.1f} ms at '{}'", gapMs, m_Presenter->LongestPresentGapAt() );
        }
        else if ( !m_BootGap && ( !m_BootPresenterGap || gapMs > m_BootPresenterGap->first ) )
            m_BootPresenterGap.emplace( gapMs, m_Presenter->LongestPresentGapAt() );
        m_LastPresentAt = now; // this host's gaps count from the hand-back
#endif
        if ( m_FadeStart )
            m_FadeStart = now;
    }

    Common::BoolResultStr RuntimeLayer::OnUpdate( const Common::Timestep& ts )
    {
        // A BOOT THAT FAILED HAS SAID SO (returned below once, the application closing with 1); nothing else runs.
        if ( m_BootFailed )
            return BOOLSUCCESS;

        // ONE PUMP PER TICK, the boot's ticks included (the scene closure's reads land through it), and without
        // this line the shipping host would read a cloud volume on a worker and never hear that it landed. The
        // editor's copy is at the head of its own OnUpdate for the same reason (`AsyncAssetPump`).
        Assets::AsyncAssetLoader::Get().Pump();

        // THE LOADING STATE, TICKED HERE AND NOWHERE ELSE, once the boot has handed it the world. The rule it
        // applies is one implementation shared with the editor (Engine/Assets/ContentGate.hpp). Not while a
        // startup movie owns the frame: no scene is rendered then, so nothing is ordered.
        if ( m_WorldBegun )
        {
            const auto work = Assets::ContentWorkNow();
            if ( !StartupMoviesPlaying() && m_Content.Tick( work.Outstanding, work.Started ) )
                OnContentReady();
        }

        // THE BOOT, A SLICE PER TICK (D1): the window is pumped every tick and the loading screen presented after
        // the slice; then a level switch's slice on the same budget; then the screen, which shows the stage reached.
        if ( const auto booted = AdvanceBoot(); !booted )
            return booted;
        AdvanceSceneSwitch();
        TickLoadingScreen();
        // Until the world is open there is no level to tick: only the loading screen's composite follows the window.
        if ( !m_WorldBegun )
        {
            ApplyPendingUICompositeResize();
            return BOOLSUCCESS;
        }

        // A press (any mouse button, edge) skips a startup movie; keys arrive through OnKeyPressed.
        {
            const bool anyDown = Input::Mouse::Get().IsMouseButtonPressed( Common::MouseButton::Left ) ||
                                 Input::Mouse::Get().IsMouseButtonPressed( Common::MouseButton::Right ) ||
                                 Input::Mouse::Get().IsMouseButtonPressed( Common::MouseButton::Middle );
            if ( anyDown && !m_PrevAnyMouseDown && StartupMoviesPlaying() )
                m_SkipStartupMovie = true;
            m_PrevAnyMouseDown = anyDown;
        }
        TickStartupMovies( static_cast<double>( ts.GetMilliseconds() ) * 0.001 );

        // WHILE A STARTUP MOVIE PLAYS THE FRAME IS THE MOVIE AND NOTHING ELSE (UE FDefaultGameMoviePlayer: the
        // game viewport is not drawn). The scene's update renders the world, and on a Debug build that frame
        // costs hundreds of milliseconds -- every one of them a movie frame held while its sound clock runs.
        // The asset loader keeps reading on its workers (pumped above); the world's own render-driven requests
        // and the content gate resume on the first frame after the last movie.
        if ( StartupMoviesPlaying() )
            return BOOLSUCCESS;

        // BETWEEN A SWITCH'S SCREEN AND ITS OPEN THERE IS NO LEVEL TO TICK: the one left is not shown any more and
        // the next one is not built yet; only the screen's composite follows the window.
        if ( m_SceneSwitch && m_SwitchCovered && !m_SwitchOpened )
        {
            ApplyPendingUICompositeResize();
            return BOOLSUCCESS;
        }

        // THE FRAME BOUNDARY OF A LEVEL TRAVEL (UEngine::TickWorldTravel): a travel queued last frame -- by a UI
        // button, a Lua `level.open`, C++ gameplay -- begins the sliced switch here (BeginSceneSwitch), before any
        // recording starts. One at a time: a travel queued while one runs waits for its end.
        if ( !m_SceneSwitch )
            if ( const auto travelled = m_Scene->Travel().TickTravel( [this]( const std::string& path )
                                                                      { return BeginSceneSwitch( path ); } );
                 !travelled )
                LOG_ERROR( "[Runtime] Level travel failed: {}", travelled.GetError() );

        // Window-size changes resize the scene target here — before any recording starts (destroying
        // framebuffers mid-frame is a device loss).
        if ( m_PendingResize )
        {
            m_Scene->Resize( m_PendingResize->first, m_PendingResize->second );
            if ( auto cam = m_Scene->GetMainCamera().lock() )
                cam->UpdateProjectionMatrix( static_cast<float>( m_PendingResize->first ),
                                             static_cast<float>( m_PendingResize->second ) );
            m_PendingResize.reset();
        }
        ApplyPendingUICompositeResize();

        // Same safe-point garbage collection as the editor (scripts can invalidate materials live).
        if ( auto* materialService = ::Desert::Runtime::ResourceRegistry::GetMaterialService() )
            materialService->CollectGarbage();

        // Advance + upload any playing UI videos here, at a safe point between frames (SetData flushes its
        // own transfer) — the UI walk during present then just samples the freshly-updated frame texture.
        if ( auto* videoService = ::Desert::Runtime::ResourceRegistry::GetVideoService() )
            videoService->UpdateAll();

        // WHAT THIS PLAYER'S MACHINE CAN AFFORD, pushed before BeginScene reads it. Until К3 these five
        // values were fields of the LEVEL file, so a player could not turn the picture down at all — the
        // only place the answer existed was a `.desce` shipped inside the game's content archive. They
        // are in the machine store now, loaded at startup from this player's own directory
        // (Runtime/Source/Main.cpp), and this is the line that makes the dial reach the renderer.
        m_SceneRenderer->SetQuality( Common::Scalability::QualityState::Resolved() );
        // The same answer to the scene's systems (Scene::SetQuality -> System::SetQuality): foliage density.
        m_Scene->SetQuality( Common::Scalability::QualityState::Resolved() );

#if DESERT_DEV_INSTRUMENTS
        // HDR-OUTPUT p4 (the editor's EditorLayer does the same from its control channel): on an HDR output the
        // --shot frame is drawn through the SDR output transform, so the PNG is the SDR frame as on an SDR
        // display, and the tonemap keeps the HDR transform of that frame for its peak (OnFramePresented logs it).
        // The frame is known in advance here: game frames count from 1, m_GameFrames is the count so
        // far.
        {
            const auto& shot = RuntimeShot::Get();
            Graphic::SetSdrCaptureRendition( shot.Active() && m_ShotNext < shot.Count && !m_ScreenCovers &&
                                             m_ScreenAlpha <= 0.0f && ShotClockRuns() &&
                                             ShotFrames() + 1 == shot.Frames + m_ShotNext );
            // --shot-hold: the key goes down before the world steps on its game frame, and stays down.
            if ( shot.HoldKey != 0 && !m_HoldPressed && m_ShotNext < shot.Count && ShotClockRuns() &&
                 ShotFrames() + 1 >= shot.HoldFromFrame )
                SendHeldKey( true );
            if ( shot.SwayPixels > 0.0f && m_ShotNext < shot.Count && ShotClockRuns() )
                SendSway();
        }
#endif

        // THE WORLDS INSIDE UI RENDER-TEXTURE ELEMENTS (Ю16), advanced before the game world opens its
        // pass. A capture records a whole scene render and Vulkan has no nested render pass — and the walk
        // that samples the result runs later still, inside the swapchain pass at present time. Same
        // constraint the editor obeys at the same point in its own frame.
        if ( m_UIRenderTextures && m_AssetManager )
        {
            m_UIRenderTextures->Tick( *m_AssetManager, ts );
        }

        // ZERO WHILE THE LOADING SCREEN IS UP, and the render still runs. The render is what ASKS -- a
        // frame that is not drawn requests nothing, so a host that skipped it would wait for content
        // nobody had ordered and the gate would never open. What must not run is TIME: without this the
        // player's first visible frame is already several frames into the game, with the physics stepped
        // and every script's OnUpdate called against a world they could not be seen reacting to.
        // BEFORE the systems run, so no system sees an entity whose cell has just left.
        if ( m_WorldStreamer )
        {
            m_WorldStreamClock += ts.GetSeconds();
            if ( auto streamed = m_WorldStreamer->Tick( m_WorldStreamClock ); !streamed )
            {
                // The world stays as it is now and the game goes on in it; streaming does not.
                LOG_ERROR( "[Runtime] world streaming stopped: {}", streamed.GetError() );
                m_WorldStreamer.reset();
            }
        }

        // Time also stops while streaming waits for the cell under a streaming source (WP12): the loader keeps
        // reading on its workers and Tick above keeps collecting, but no script or physics step runs over a hole.
        // And while a startup movie covers the screen: the level begins when the player can first see it.
        const bool streamingWaits = m_WorldStreamer && m_WorldStreamer->BlocksPlay();
        m_UIFrameDtSeconds        = ts.GetSeconds();
        const bool moviePlaying   = StartupMoviesPlaying();
        if ( const auto frame = m_Scene->OnUpdate(
                  m_ScreenCovers || streamingWaits || moviePlaying ? Common::Timestep( 0.0f ) : ts );
             !frame )
            return Common::MakeError( frame.GetError() );

        return BOOLSUCCESS;
    }

    Common::BoolResultStr RuntimeLayer::InitPresent( const std::shared_ptr<Graphic::Framebuffer>& swapFb )
    {
        auto* shaderService = Runtime::ResourceRegistry::GetShaderService();
        if ( !shaderService )
            return Common::MakeError( "InitPresent: no shader service" );
        auto blitShader = shaderService->GetByName( "SwapchainBlit" );
        if ( !blitShader )
            return Common::MakeError( "InitPresent: missing shader 'SwapchainBlit'" );

        // The display encode (vertexless fullscreen triangle, opaque): the UI composite -> the composed target
        // (the swapchain's composite framebuffer, or the movie target), the one dithered, quantising write.
        Graphic::GraphicsPipelineSpecification encodeSpec;
        encodeSpec.DebugName         = "RuntimeDisplayEncodePipeline";
        encodeSpec.Shader            = blitShader;
        encodeSpec.Framebuffer       = swapFb;
        encodeSpec.DepthTestEnabled  = false;
        encodeSpec.DepthWriteEnabled = false;
        encodeSpec.CullMode          = Graphic::CullMode::None;
        const auto encodePipeline    = Graphic::GraphicsPipeline::Create( encodeSpec );
        if ( !encodePipeline )
            return Common::MakeError( "InitPresent: the display encode: " + encodePipeline.GetError() );
        m_EncodePipeline = encodePipeline.GetValue();
        m_EncodeExecutor = Graphic::MaterialExecutor::Create( "SwapchainBlit", blitShader );
        m_BlitExecutor   = Graphic::MaterialExecutor::Create( "SwapchainBlit", blitShader );

        m_UIRenderTextures = std::make_unique<Graphic::Render2D::UIRenderTextureCache>();
        m_Render2D         = std::make_unique<Graphic::Render2D::Render2D>();
        m_UIComposite.reset();
        // The composite, the scene blit into it and the Render2D pipelines (built against its render pass).
        if ( const auto made = ResizeUIComposite( swapFb->GetFramebufferWidth(), swapFb->GetFramebufferHeight() );
             !made )
            return made;

        m_PresentReady = true;
        return BOOLSUCCESS;
    }

    Common::BoolResultStr RuntimeLayer::ResizeUIComposite( const uint32_t width, const uint32_t height )
    {
        if ( width == 0 || height == 0 )
            return Common::MakeFormattedError<bool>( "ResizeUIComposite: an empty {}x{} target", width, height );
        if ( !m_Render2D || !m_BlitExecutor )
            return Common::MakeError( "ResizeUIComposite: the present is not initialised" );
        if ( !m_UIComposite )
        {
            Graphic::FramebufferSpecification spec;
            spec.Width  = width;
            spec.Height = height;
            // UE Slate's UI composite is a float target for the same reason: the blend of a translucent widget
            // over the scene keeps sub-code precision until the one encode quantises it (with the dither).
            spec.Attachments = { Core::Formats::ImageFormat::RGBA16F };
            spec.DebugName   = "RuntimeUIComposite";
            spec.NoResizeble = true;
            m_UIComposite    = Graphic::Framebuffer::Create( spec );
            if ( !m_UIComposite )
                return Common::MakeFormattedError<bool>( "ResizeUIComposite: could not create the {}x{} composite",
                                                         width, height );
        }
        // Create only constructs; Resize makes the image and the render pass the pipelines below are built
        // against, so they are rebuilt after every Resize (a pipeline outliving its render pass is a device loss).
        if ( const auto made = m_UIComposite->Resize( width, height ); !made )
            return Common::MakeFormattedError<bool>( "ResizeUIComposite: could not allocate {}x{}: {}", width,
                                                     height, made.GetError() );

        Graphic::GraphicsPipelineSpecification spec;
        spec.DebugName          = "RuntimeSceneBlitPipeline";
        spec.Shader             = m_EncodePipeline->GetSpecification().Shader;
        spec.Framebuffer        = m_UIComposite;
        spec.DepthTestEnabled   = false;
        spec.DepthWriteEnabled  = false;
        spec.CullMode           = Graphic::CullMode::None;
        const auto blitPipeline = Graphic::GraphicsPipeline::Create( spec );
        if ( !blitPipeline )
            return Common::MakeError( "ResizeUIComposite: the scene blit: " + blitPipeline.GetError() );
        m_BlitPipeline = blitPipeline.GetValue();

        // The game's UI is drawn for the game's one view: its rows are that view's (RT-LEDGER-4). m_Render2D is
        // reset in OnDetach, before m_SceneRenderer goes, so the view closes with none of them left. Init is
        // idempotent: it rebuilds the pipelines and keeps the buffers.
        return m_Render2D->Init( m_UIComposite, m_SceneRenderer->GetLedgerInstance() );
    }

    // The runtime's frame present: ONE graph node whose colour target is this frame's back buffer (imported
    // through Renderer::ImportBackBuffer). It clears it, blits the scene's final image fullscreen (bound through
    // RDG::PassBindings), then draws the UI canvas + the loading screen's fade-out with the engine's Render2D
    // batcher. No interface toolkit is in this process at all — Desert/Tests/Engine/ImGuiBoundary is the census
    // that keeps it that way.
    Common::BoolResultStr RuntimeLayer::OnUIRender()
    {
        auto& renderer = Graphic::Renderer::GetInstance();

        // THE UI IS BUILT BEFORE THE FRAME'S PASS OPENS, in the game and in a movie alike (UE Retainer Box):
        // a retained layer renders into its own target, which no open pass may enclose, so the walk, the
        // retained layers, and only then the one pass that presents the scene and composes the UI.
        std::string clicked;
        // What the present node draws, decided while the frame's UI is walked below: the scene image it blits
        // (none while the content gate is shut or a startup movie covers the frame) and whether the 2D batch was
        // recorded.
        std::shared_ptr<Graphic::Image2D> presented;
        bool                              drawUI = false;
        // The present resources (blit + 2D pipelines) are made for whichever target this process composes to.
        const auto composeTarget = ComposeTarget();
        m_FrameShowsGame         = false;
        m_FrameDrawsGame         = false;
        m_FrameCovered           = false;
        // THE LOADING SCREEN IS THE PRESENTER'S: while it holds the screen this frame ticks the world (which is
        // what loads it) and presents nothing; the tick the gate opens it is handed back and this frame presents.
        const bool presenterHolds = SyncPresenterHold();
        if ( const auto swapFb = composeTarget )
        {
            if ( const auto r = EnsurePresent(); !r )
                LOG_ERROR( "[Runtime] present init failed: {}", r.GetError() );

            const uint32_t width  = swapFb->GetFramebufferWidth();
            const uint32_t height = swapFb->GetFramebufferHeight();
            if ( width > 0 && height > 0 && ( width != m_LastWidth || height != m_LastHeight ) )
            {
                m_LastWidth     = width;
                m_LastHeight    = height;
                m_PendingResize = GameViewExtent( width, height, composeTarget == renderer.GetCompositeFramebuffer() );
            }
            // The UI composite follows the composed target at the same safe point as the scene (the frame in
            // between is encoded from the old-size composite, stretched like the old-size scene image).
            if ( m_PresentReady && width > 0 && height > 0 &&
                 ( m_UIComposite->GetFramebufferWidth() != width ||
                   m_UIComposite->GetFramebufferHeight() != height ) )
                m_PendingUICompositeResize = std::make_pair( width, height );
            const float w = static_cast<float>( width );
            const float h = static_cast<float>( height );

            // THE ONE LINE THAT KEEPS A HALF-READ WORLD OFF THE SCREEN: under the presenter's hold the scene IS
            // rendered (rendering is what asks the services for the cloud kinds, and a frame that is not drawn
            // orders nothing) but no present is built, so the undercooked image never reaches the swapchain.
            if ( m_PresentReady && !presenterHolds )
            {
#if DESERT_DEV_INSTRUMENTS
                // Frame 0 of a movie is the first frame of a complete world; covered frames are not written.
                m_MovieFrameDrawn = m_Movie.has_value() && !m_ScreenCovers;
#endif
                // A startup movie covers the frame like the loading screen does, and the world keeps being
                // rendered (and so keeps loading) underneath it.
                const bool startupMovie = StartupMoviesPlaying();

                // 1) Present the scene: blit its final (tonemapped) image over the whole target. Not under a
                // startup movie, which owns the frame.
                if ( !startupMovie )
                {
                    presented = m_Scene->GetFinalImage();
                }

                // UI + the loading screen's fade via Render2D, composed on top of it.
                m_Render2D->BeginFrame( { 0.0f, 0.0f, w, h } );
                auto& dl = m_Render2D->GetDrawList();

                if ( startupMovie )
                {
                    DrawStartupMovie( dl, w, h );
                    DiscardHeldInput(); // the press that skips a movie is not the game's either
                }
                else
                {
                    m_FrameDrawsGame = true;
                    // A game frame is one the player sees whole: not one under the screen's fade.
                    if ( m_ScreenAlpha <= 0.0f )
                    {
                        ++m_GameFrames;
                        m_FrameShowsGame = true;
#if DESERT_DEV_INSTRUMENTS
                        AdvanceShotClock();
#endif
                    }
                    glm::mat4        vp( 1.0f );
                    const glm::mat4* vpPtr = nullptr;
                    if ( auto cam = m_Scene->GetMainCamera().lock() )
                    {
                        vp    = cam->GetProjectionMatrix() * cam->GetViewMatrix();
                        vpPtr = &vp;
                    }

                    // Fullscreen: window mouse px == framebuffer px. MouseReleased is the down->up edge.
                    const auto [mx, my] = Input::Mouse::Get().GetMousePosition();
                    const bool  down    = Input::Mouse::Get().IsMouseButtonPressed( Common::MouseButton::Left );
                    UI::WindowClipboard clipboard( *EngineContext::GetInstance().GetWindow() );
                    UI::UIInput         input;
                    input.Clipboard     = &clipboard;
                    input.MousePx       = { mx, my };
                    input.MouseDown     = down;
                    input.MouseReleased = m_PrevMouseDown && !down;
                    // The right button is reported HELD, not as an edge: the frame derives the edge itself from
                    // UIViewContext::PrevRightDown, exactly as it does for the left one, so the press a context
                    // menu opens on is computed in one place.
                    input.MouseRightDown = Input::Mouse::Get().IsMouseButtonPressed( Common::MouseButton::Right );
                    input.MouseMiddleDown =
                         Input::Mouse::Get().IsMouseButtonPressed( Common::MouseButton::Middle );
                    input.ScrollDelta    = m_ScrollAccum;
                    input.TypedText      = m_TypedText;
                    input.Keys           = m_UIKeys;
                    input.Mods           = HeldUIMods();
                    m_PrevMouseDown      = down;
                    m_ScrollAccum        = 0.0f;
                    m_TypedText.clear();
                    m_UIKeys.clear();

                    // Pointer events / drops can fire several times in one frame, so they come back in their
                    // own list; a button action still arrives through `clicked`.
                    std::vector<std::string> uiMessages;
                    // The player has exactly one view, but its UI state still belongs to that view rather
                    // than to the process — a scene change rebinds it, and nothing else can reach it.
                    //
                    // EVERY CANVAS OF THE LEVEL, in authored Sort Order. This used to ask UI::SoleCanvas and
                    // refuse a level with two canvases, because a view could hold the runtime state of one
                    // canvas only; Ю4 keys that state by (canvas x view), so a HUD and a pause menu are simply
                    // two canvases and both are drawn. A level with none draws nothing and says nothing — a
                    // game without UI is legitimate, and it was only ever a refusal because of the limit.
                    m_UIView.Materials      = &m_Render2D->Materials();
                    m_UIView.RenderTextures = m_UIRenderTextures.get();
                    // The view's first frame spends no time: frame N of a --render-movie is then at exactly
                    // N steps of the UI clock, where the movie's sound puts it (MovieRender.hpp).
                    UI::BeginUIFrame( m_UIView, m_Scene->GetRegistry(), UI::Rect{ 0.0f, 0.0f, w, h },
                                      m_UIView.FrameIndex == 0 ? 0.0f : m_UIFrameDtSeconds );
                    for ( const entt::entity canvas : UI::CanvasesInDrawOrder( m_Scene->GetRegistry() ) )
                        if ( const auto drawn = UI::RenderCanvas2D( m_UIView, m_Scene->GetRegistry(), canvas, dl,
                                                                    vpPtr, &input, &clicked, &m_FocusedUI );
                             !drawn )
                            LOG_ERROR( "[Runtime] {}", drawn.GetError() );
                    UI::EndUIFrame( m_UIView, m_Scene->GetRegistry(), dl, &input, &m_FocusedUI, &clicked,
                                    &uiMessages );

                    // Queue them for gameplay: ScriptSystem drains this and calls OnUIMessage on every script.
                    for ( const std::string& msg : uiMessages )
                        m_Scene->GetUIWorld().Messages.Push( msg );

                    // THE SCREEN FADES INTO THE LEVEL (LoadingScreenSettings::FadeOut): over its UI, under the menu.
                    if ( m_ScreenAlpha > 0.0f )
                        DrawLoadingFade( dl, w, h );
                    // The Esc quality menu (or its corner label) over everything the level drew.
                    m_QualityMenu.Draw( dl, w, h, m_Scene ? &m_Scene->GetRegistry() : nullptr );
                }

                // WORLD STREAMING WAITS FOR THE CELL UNDER THE CAMERA (WP12, decision O2): over the game's UI, so
                // the player reads "loading" rather than a frozen HUD. Only while the level itself is shown.
                if ( !startupMovie )
                    if ( const auto* wait = m_Scene->GetRegistry().try_ctx<Core::WorldStreamingWait>();
                         wait != nullptr && wait->Assessment.Blocks() )
                        UI::DrawStreamingWaitOverlay( dl, w, h, wait->FramesWaiting );

                drawUI = true;
            }
        }

        if ( presenterHolds )
        {
            ++m_CoveredFrames;
            m_FrameCovered = true;
            // KEYS AND CLICKS MADE AT A LOADING SCREEN ARE NOT INPUT TO THE GAME. Without this the accumulators
            // keep filling while the screen is up and empty themselves into the first frame the player can see --
            // a character that starts the level already walking, from a key held down during the wait.
            DiscardHeldInput();
#if DESERT_DEV_INSTRUMENTS
            m_MovieFrameDrawn = false;
            RequestLoadingShotIfDue();
#endif
            return BOOLSUCCESS; // no RuntimePresent: the presenter owns the back buffers until the hand-back
        }

        // THE PRESENT IS TWO GRAPH NODES (UE: the viewport's back buffer is registered as an external texture each
        // frame, the final passes write it, and the present follows the graph; Slate composes the UI in its own
        // target before the one write of the back buffer). "RuntimePresent" clears the UI composite, samples the
        // scene's final image as a declared pass parameter and draws the 2D batch over it; "RuntimeDisplayEncode"
        // then writes the target from the composite with the quantisation dither, and the graph leaves the back
        // buffer in the present layout. Every draw's binding block is declared in the setup (the blit's first,
        // then one per 2D batch: Render2D::DeclareBindings over the list gathered above).
        Graphic::RDG::Builder         graph( "RuntimePresent" );
        Graphic::RDG::ExternalTexture backBuffer;
        if ( const auto imported = renderer.ImportBackBuffer( backBuffer ); !imported )
        {
            return Common::MakeError( std::format( kRuntimePresentErrorFormat, imported.GetError() ) );
        }
        const Graphic::RDG::TextureRef backBufferRef = graph.RegisterExternal( backBuffer, "BackBuffer" );
        // The acquired image has no picture of its own: without its writer the frame has none (cleared to black).
        graph.SetFaultPolicy( backBufferRef, Graphic::RDG::ExternalFaultPolicy::FrameFatal );
        Graphic::RDG::TextureRef target     = backBufferRef;
        auto                     targetLoad = Graphic::RDG::LoadOp::ClearColor( 0.0f, 0.0f, 0.0f, 1.0f );
#if DESERT_DEV_INSTRUMENTS
        // --render-movie: the same node composes into the movie's offscreen target (imported per frame), which
        // CollectMovieFrame reads back after the present; the back buffer is only cleared (below).
        Graphic::RDG::ExternalTexture movieImage;
        if ( m_Movie.has_value() )
        {
            if ( const auto imported =
                      renderer.ImportImage( m_MovieTarget->GetColorAttachmentImage( 0 ), movieImage );
                 !imported )
            {
                LOG_ERROR( "[Movie] frame {}: the movie target was not imported: {}", m_MovieFrame,
                           imported.GetError() );
                m_MovieFrameDrawn = false;
                m_Application->Close( 1 );
                return Common::MakeFormattedError<bool>( "--render-movie: frame {}: the movie target: {}",
                                                         m_MovieFrame, imported.GetError() );
            }
            target     = graph.RegisterExternal( movieImage, "MovieTarget" );
            targetLoad = Graphic::RDG::LoadOp::ClearColor( 0.0f, 0.0f, 0.0f, 1.0f );
            // The movie frame is this node's picture: a fault of its writer is a fault of the frame.
            graph.SetFaultPolicy( target, Graphic::RDG::ExternalFaultPolicy::FrameFatal );
        }
#endif
        // SDR-10BIT-DITHER: the encode dithers to one code of the target it writes: the back buffer's depth (0 on
        // a float surface: no dither), or the movie target's 8 bits (RGBA8, read back as the PNG's bytes).
        float encodeStep = Graphic::CurrentDisplayOutput().QuantizationStep();
#if DESERT_DEV_INSTRUMENTS
        if ( m_Movie.has_value() )
            encodeStep = Graphic::QuantizationStepForBits( 8u );
#endif
        // The UI composite every colour change of the frame lands in before the encode. Absent only while the
        // present resources are not made (InitPresent failed): the node then just clears the target.
        Graphic::RDG::ExternalTexture compositeImage;
        Graphic::RDG::TextureRef      compositeRef;
        if ( m_PresentReady && m_UIComposite )
        {
            if ( const auto imported =
                      renderer.ImportImage( m_UIComposite->GetColorAttachmentImage( 0 ), compositeImage );
                 !imported )
            {
                return Common::MakeError(
                     std::format( "[Runtime] present: the UI composite: {}", imported.GetError() ) );
            }
            compositeRef = graph.RegisterExternal( compositeImage, "RuntimeUIComposite" );
        }
        const Graphic::RDG::TextureRef composeRef = compositeRef.IsValid() ? compositeRef : target;
        Graphic::RDG::ExternalTexture  sceneImage;
        Graphic::RDG::TextureRef       sceneRef;
        if ( presented )
        {
            if ( const auto imported = renderer.ImportImage( presented, sceneImage ); !imported )
            {
                return Common::MakeError(
                     std::format( "[Runtime] present: the scene's final image: {}", imported.GetError() ) );
            }
            sceneRef = graph.RegisterExternal( sceneImage, "SceneFinalImage" );
        }
        // Retained UI layers (UE Retainer Box) are passes of this graph that render into their own pooled
        // targets before the present node samples them; an unused target is retired here too.
        if ( drawUI )
        {
            if ( const auto retained = m_Render2D->AddRetainedPasses( graph ); !retained )
            {
                return Common::MakeError( std::format( kRuntimePresentErrorFormat, retained.GetError() ) );
            }
        }
        // NeverParallel: Render2D::Flush grows and writes m_Render2D's vertex / index buffers and its flush
        // bookkeeping while it records (as UIRetainedLayer); with every graphics segment cut into chunks
        // (RDG-PARALLEL-1) it would record on a worker while the retained layers record on the calling thread.
        graph.AddPass(
             "RuntimePresent", Graphic::RDG::PassFlags::Raster | Graphic::RDG::PassFlags::NeverParallel,
             [&]( Graphic::RDG::PassBuilder& pass )
             {
                 pass.ColorTarget( 0, composeRef, targetLoad );
                 // Block 0: the scene blit, with the sampler it sampled the final image with before.
                 if ( sceneRef.IsValid() )
                 {
                     // SDR-10BIT-DITHER: the blit writes the float UI composite, not the back buffer: a plain
                     // copy, no dither (the encode below dithers once). Written in setup, before the prepare.
                     const Graphic::DisplayEncodePush push{ .OutputQuantizationStep = 0.0f };
                     m_BlitExecutor->PushConstant( &push, static_cast<uint32_t>( sizeof( push ) ) );
                     // RENDER-THREADS M1: the blit executor's view sets exist before the graph records.
                     pass.Prepares( *m_BlitExecutor );
                     pass.Bindings( m_BlitLayout.Get( m_BlitPipeline->GetSpecification().Shader ),
                                    m_BlitExecutor->GetRouteFill() )
                          .Texture( RuntimeLayerBlitShaderParameters::FinalColorTexture, sceneRef,
                                    Graphic::RDG::Access::SampledGraphics, Graphic::RDG::SubresourceRange::All() )
                          .Sampler( RuntimeLayerBlitShaderParameters::LinearClampSampler,
                                    Graphic::RDG::SamplerDesc::LinearClamp() );
                 }
                 // The runtime has no backdrop pyramid: a glass panel draws as its flat tinted fill.
                 if ( drawUI )
                 {
                     m_Render2D->DeclareRetainedReads( pass );
                     m_Render2D->DeclareBindings( pass, Graphic::RDG::TextureRef{} );
                 }
             },
             [&]( Graphic::RDG::PassContext& context ) -> Common::BoolResultStr
             {
                 if ( sceneRef.IsValid() )
                 {
                     const Graphic::RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                     if ( const auto drawn =
                               renderer.DrawFullscreen( bindings, *m_BlitPipeline, m_BlitExecutor.get() );
                          !drawn )
                     {
                         return Common::MakeError( std::format( "the scene blit: {}", drawn.GetError() ) );
                     }
                 }
                 if ( drawUI )
                 {
                     return m_Render2D->Flush( context, Graphic::RDG::TextureRef{}, sceneRef.IsValid() ? 1u : 0u );
                 }
                 return BOOLSUCCESS;
             } );
        // THE DISPLAY ENCODE: the one write of the target, from the composite, dithered to one code of the
        // target's depth (SwapchainBlit.shader); nothing draws over it.
        if ( compositeRef.IsValid() )
        {
            graph.AddPass(
                 "RuntimeDisplayEncode", Graphic::RDG::PassFlags::Raster,
                 [&]( Graphic::RDG::PassBuilder& pass )
                 {
                     pass.ColorTarget( 0, target, Graphic::RDG::LoadOp::DontCare() );
                     // Written in setup, before the prepare.
                     const Graphic::DisplayEncodePush push{ .OutputQuantizationStep = encodeStep };
                     m_EncodeExecutor->PushConstant( &push, static_cast<uint32_t>( sizeof( push ) ) );
                     // RENDER-THREADS M1: the encode executor's view sets exist before the graph records.
                     pass.Prepares( *m_EncodeExecutor );
                     pass.Bindings( m_EncodeLayout.Get( m_EncodePipeline->GetSpecification().Shader ),
                                    m_EncodeExecutor->GetRouteFill() )
                          .Texture( RuntimeLayerBlitShaderParameters::FinalColorTexture, compositeRef,
                                    Graphic::RDG::Access::SampledGraphics, Graphic::RDG::SubresourceRange::All() )
                          .Sampler( RuntimeLayerBlitShaderParameters::LinearClampSampler,
                                    Graphic::RDG::SamplerDesc::LinearClamp() );
                 },
                 [&]( Graphic::RDG::PassContext& context ) -> Common::BoolResultStr
                 {
                     const Graphic::RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                     if ( const auto drawn =
                               renderer.DrawFullscreen( bindings, *m_EncodePipeline, m_EncodeExecutor.get() );
                          !drawn )
                     {
                         return Common::MakeError( std::format( "the display encode: {}", drawn.GetError() ) );
                     }
                     return BOOLSUCCESS;
                 } );
        }
#if DESERT_DEV_INSTRUMENTS
        // The swapchain image acquired for this frame still has to be written before it is presented; during a
        // movie it is only cleared, and the picture lives in the offscreen target, left sampleable as the
        // movie's own render pass used to leave it.
        if ( m_Movie.has_value() )
        {
            graph.AddPass(
                 "RuntimeBackBufferClear", Graphic::RDG::PassFlags::Raster,
                 [&]( Graphic::RDG::PassBuilder& pass ) {
                     pass.ColorTarget( 0, backBufferRef,
                                       Graphic::RDG::LoadOp::ClearColor( 0.0f, 0.0f, 0.0f, 1.0f ) );
                 },
                 []( Graphic::RDG::PassContext& ) -> Common::BoolResultStr { return BOOLSUCCESS; } );
            graph.Extract( target, movieImage, Graphic::RDG::Access::SampledGraphics );
        }
#endif
        graph.Extract( backBufferRef, backBuffer, Graphic::RDG::Access::Present );
        if ( const auto executed = renderer.ExecuteGraph( graph ); !executed )
        {
#if DESERT_DEV_INSTRUMENTS
            if ( m_Movie.has_value() )
            {
                // A refused or faulted frame records nothing usable: the movie fails (exit 1) and no frame is
                // read back.
                LOG_ERROR( "[Movie] frame {}: the present graph was refused: {}", m_MovieFrame,
                           executed.GetError() );
                m_MovieFrameDrawn = false;
                m_Application->Close( 1 );
                return Common::MakeFormattedError( "[Runtime] present graph: {}", executed.GetError() );
            }
#endif
            // A FrameFault (logged by the graph backend) is a frame: ExecuteGraph cleared the back buffer to black
            // and the frame presents it. Only a failure of ExecuteGraph itself (logged there) ends the frame here.
            if ( !graph.GetExecuteReport().Frame )
            {
                return Common::MakeError( std::format( "[Runtime] present graph: {}", executed.GetError() ) );
            }
        }

        // THE CAPTURE IS RECORDED WHILE THE FRAME IS STILL BEING BUILT, and it has to be: a swapchain
        // image may only be touched between its acquire and its present, and reading it back afterwards
        // is a Vulkan violation that looks perfect in the resulting PNG -- only the validation layer
        // objects. So the copy goes into THIS frame's command buffer, and the bytes are collected in
        // OnFramePresented once the present that carried it has gone out.
#if DESERT_DEV_INSTRUMENTS
        RecordShotIfDue();
#endif

        // Dispatch the clicked button's action AFTER the pass (scene switch queued for next OnUpdate; quit /
        // URL are process-level). Same encoding the UI walker produces.
        if ( !clicked.empty() )
        {
            constexpr std::string_view kScene = "scene:";
            constexpr std::string_view kUrl   = "url:";
            if ( clicked.rfind( kScene, 0 ) == 0 )
            {
                // The button's action is the world's travel -- the same call a script or C++ makes; a target
                // that does not resolve is refused there, with the path, and the level keeps running.
                if ( const auto queued = m_Scene->Travel().Open( clicked.substr( kScene.size() ) ); !queued )
                    LOG_ERROR( "[Runtime] UI button: {}", queued.GetError() );
            }
            else if ( clicked == "quit" )
            {
                LOG_INFO( "[Runtime] UI quit requested" );
                // NOT std::exit(). This runs inside the frame, with the job system's workers live and the
                // device alive: exit() runs the static destructors under them and the process aborts on
                // destroyed mutexes instead of quitting. Close() ends the loop after this frame and the
                // game shuts down exactly as it does when the window is closed.
                m_Application->Close( 0 );
            }
            else if ( clicked.rfind( kUrl, 0 ) == 0 )
            {
                const std::string url = clicked.substr( kUrl.size() );
#if defined( _WIN32 )
                const std::string cmd = "start \"\" \"" + url + "\"";
#elif defined( __APPLE__ )
                const std::string cmd = "open \"" + url + "\"";
#else
                const std::string cmd = "xdg-open \"" + url + "\"";
#endif
                if ( std::system( cmd.c_str() ) != 0 )
                    LOG_WARN( "[Runtime] OpenURL failed: {}", url );
            }
            else
            {
                // ON THE SAME QUEUE AS THE POINTER EVENTS ABOVE, and that is the whole point. A button's
                // SendMessage action is documented as "gameplay event name (Lua/scripts)" and three
                // comments said it reached Lua, but this branch only LOGGED it: the canvas raised the
                // message, ScriptEngine::BroadcastUIMessage was ready to deliver it, and the host in
                // between dropped it on the floor. An author who typed a name into "Action Target" got a
                // line in the log and no handler, with nothing to distinguish that from a typo.
                m_Scene->GetUIWorld().Messages.Push( clicked );
                LOG_INFO( "[Runtime] UI message: '{}' (delivered to every script defining OnUIMessage)", clicked );
            }
        }

        return BOOLSUCCESS;
    }

    bool RuntimeLayer::OnMouseScrolled( Common::MouseScrolledEvent& scroll )
    {
        m_ScrollAccum += scroll.GetYOffset();
        return false;
    }

    bool RuntimeLayer::OnKeyTyped( Common::KeyTypedEvent& typed )
    {
        const unsigned int cp = typed.GetCodepoint();
        if ( cp < 0x80 )
            m_TypedText += static_cast<char>( cp );
        else if ( cp < 0x800 )
        {
            m_TypedText += static_cast<char>( 0xC0 | ( cp >> 6 ) );
            m_TypedText += static_cast<char>( 0x80 | ( cp & 0x3F ) );
        }
        else if ( cp < 0x10000 )
        {
            m_TypedText += static_cast<char>( 0xE0 | ( cp >> 12 ) );
            m_TypedText += static_cast<char>( 0x80 | ( ( cp >> 6 ) & 0x3F ) );
            m_TypedText += static_cast<char>( 0x80 | ( cp & 0x3F ) );
        }
        else
        {
            m_TypedText += static_cast<char>( 0xF0 | ( cp >> 18 ) );
            m_TypedText += static_cast<char>( 0x80 | ( ( cp >> 12 ) & 0x3F ) );
            m_TypedText += static_cast<char>( 0x80 | ( ( cp >> 6 ) & 0x3F ) );
            m_TypedText += static_cast<char>( 0x80 | ( cp & 0x3F ) );
        }
        return false;
    }

    bool RuntimeLayer::OnKeyPressed( Common::KeyPressedEvent& key )
    {
        // Any key during a startup movie is the skip, and only the skip (UE's movie player takes the input).
        if ( StartupMoviesPlaying() )
        {
            m_SkipStartupMovie = true;
            return true;
        }
        // Esc and, while the quality menu is open, every key belong to the menu: never to the UI or the player.
        if ( m_QualityMenu.OnKeyPressed( key.GetKeyCode(), m_Scene ? &m_Scene->GetRegistry() : nullptr ) )
            return true;
        // Every key goes to the UI as it happened — key, modifiers, repeat — in arrival order; what a key
        // means to a menu is the UI's decision (UIInput::Keys), not this host's.
        m_UIKeys.push_back( { key.GetKeyCode(), HeldUIMods(), key.GetRepeatCount() > 0 } );
        if ( key.GetRepeatCount() == 0 )
            InputPlayerKey( Input::InputKey::Of( key.GetKeyCode() ), true );
        return false;
    }

    bool RuntimeLayer::OnKeyReleased( Common::KeyReleasedEvent& key )
    {
        InputPlayerKey( Input::InputKey::Of( key.GetKeyCode() ), false );
        return false;
    }

    bool RuntimeLayer::OnMouseButtonPressed( Common::MouseButtonPressedEvent& button )
    {
        if ( !StartupMoviesPlaying() )
            InputPlayerKey( Input::InputKey::Of( button.GetMouseButton() ), true );
        return false;
    }

    bool RuntimeLayer::OnMouseButtonReleased( Common::MouseButtonReleasedEvent& button )
    {
        InputPlayerKey( Input::InputKey::Of( button.GetMouseButton() ), false );
        return false;
    }

    void RuntimeLayer::InputPlayerKey( const Input::InputKey& key, const bool pressed )
    {
        // The game's window is the game's viewport (UE UGameViewportClient::InputKey -> the PlayerController):
        // the local player's key state is fed here and nowhere else.
        if ( m_Scene == nullptr )
            return;
        if ( auto* scripts = m_Scene->FindSystem<ECS::ScriptSystem>() )
            scripts->PlayerInput().InputKey( key, pressed );
    }
} // namespace Desert::Player

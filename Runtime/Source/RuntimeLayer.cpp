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
#include <Engine/Core/BootSequence.hpp>
#include <Engine/Core/MainThreadKeepAlive.hpp>
#include <Engine/Core/StartupProgress.hpp>

#include <algorithm>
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

    /// The device image behind an authored sprite handle, or nullptr if the project has none. Both the
    /// loading cover and the authored splash ask this, and they used to ask it in two hand-copied
    /// blocks -- which is how the two of them would have drifted apart the first time either was fixed.
    Desert::Graphic::Image2D* ResolveSpriteImage( const Desert::Assets::AssetHandle& handle )
    {
        auto* textures = Desert::Runtime::ResourceRegistry::GetTextureService();
        if ( textures == nullptr )
            return nullptr;
        auto* tex = textures->Get( handle );
        if ( tex == nullptr )
            return nullptr;
        auto* images = Desert::Runtime::GetImageService();
        if ( images == nullptr )
            return nullptr;
        auto* img = dynamic_cast<Desert::Graphic::Image2D*>( images->Resolve( tex->GetImageHandle() ) );
        if ( img == nullptr || img->GetWidth() == 0 || img->GetHeight() == 0 )
            return nullptr;
        return img;
    }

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

    // A main-thread step that is one call: done when it returns, its refusal the step's.
    [[nodiscard]] Desert::Core::BootStep OnceStep( const std::string_view                  key,
                                                   std::function<Common::BoolResultStr()> body )
    {
        return SlicedStep( key,
                           [body = std::move( body )](
                                std::chrono::steady_clock::time_point ) -> Common::ResultStr<Desert::Core::StepState>
                           {
                               if ( const auto done = body(); !done )
                                   return Common::MakeError<Desert::Core::StepState>( done.GetError() );
                               return Common::MakeSuccess( Desert::Core::StepState::Done );
                           } );
    }

    [[nodiscard]] double MsSince( const Desert::Core::StartupClock::time_point start )
    {
        return std::chrono::duration<double, std::milli>( Desert::Core::StartupClock::now() - start ).count();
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
                                std::optional<MovieRenderRequest> movie,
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
        m_AssetManager = std::make_shared<Assets::AssetManager>();
        // Filled by the "Indexing animation clips" stage of the boot, the same call the editor makes. This
        // layer once built a library, handed it to AnimationECSSystem and never put a clip in it, so every
        // skinned character in a packaged game stood in its bind pose (BootContentCensus holds both hosts).
        m_AnimationLibrary = std::make_unique<Animation::AnimationLibrary>( m_AssetManager.get() );
        Desert::Runtime::ResourceRegistry::BindOnDemandAssets( m_AssetManager );
        // The machine's quality, from this player's own directory (per PRODUCT: two games are two budgets), BEFORE
        // the renderer: SceneRenderer::Init bakes the MSAA sample count into its pipelines.
        m_QualityStart = Graphic::QualityBoot::Start(
             Common::Settings::GameUserDirectory( Desert::Project::ProjectContext::Current().Name ) /
                  "machine.json",
             Graphic::QualityBoot::Persistence::MachineFile );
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
                                               m_AssetManager, m_Startup.Progress.get() );
                                      auto advanced = m_ShaderBoot->Advance( deadline );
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
        const auto buildRenderer = [this]( const Clock::time_point deadline ) -> StepDone
        {
            while ( !m_SceneRenderer->AdvanceRendererBuild() )
                if ( Clock::now() >= deadline )
                    return Common::MakeSuccess( Core::StepState::More );
            return Common::MakeSuccess( Core::StepState::Done );
        };
        boot.Add( SlicedStep( "runtime.renderer", buildRenderer ) );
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
            boot.Add( SlicedStep( "runtime.closure",
                                  [this]( const Clock::time_point ) -> StepDone
                                  {
                                      if ( !m_ClosureStarted )
                                      {
                                          m_ClosureStarted = true;
                                          m_SceneClosure   = Runtime::SceneDependencies( *m_Scene );
                                          Runtime::StartClosureReads( m_SceneClosure );
                                          const std::string_view texture =
                                               Common::Content::KindName( Common::Content::ContentKind::Texture );
                                          for ( const auto& row : m_SceneClosure )
                                              if ( row.Kind != texture )
                                                  m_ClosurePolled.push_back( row );
                                          return Common::MakeSuccess( Core::StepState::More );
                                      }
                                      if ( Runtime::ClosureArriving( m_ClosurePolled, 0.0f ) != 0 ||
                                           Assets::ContentWorkNow().Outstanding != 0 )
                                          return Common::MakeSuccess( Core::StepState::More );
                                      const Runtime::ClosureResidency residency =
                                           Runtime::AwaitClosure( m_SceneClosure );
                                      LOG_INFO( "[Runtime] the scene's content: {} row(s), {} read(s), {} drawable "
                                                "mesh(es) resident",
                                                residency.Rows, residency.Reads, residency.DrawableMeshes );
                                      m_SceneClosure.clear();
                                      m_ClosurePolled.clear();
                                      return Common::MakeSuccess( Core::StepState::Done );
                                  } ) );
            boot.Add( SlicedStep( "runtime.renderer.scene", buildRenderer ) );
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
            boot.Add( OnceStep( "runtime.stream",
                                [this]() -> Common::BoolResultStr
                                {
                                    auto streamer =
                                         m_World.has_value()
                                              ? Core::WorldStreamer::BeginCooked( *m_Scene, *m_AssetManager,
                                                                                  std::move( *m_World ) )
                                              : Core::WorldStreamer::Begin( *m_Scene, *m_AssetManager, m_SceneJson,
                                                                            std::filesystem::path( m_ScenePath ) );
                                    if ( !streamer )
                                        return Common::MakeError( streamer.GetError() );
                                    m_WorldStreamer = streamer.ExtractValue();
                                    m_World.reset();
                                    m_SceneJson.clear();
                                    return BOOLSUCCESS;
                                } ) );

        // AND THE WORLD IS NOW THE GATE'S SUBJECT. The splash is armed on the tick the gate opens (OnContentReady).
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

        if ( Audio::AudioEngine::Get().GetNativeEngine() != nullptr )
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
        if ( m_SplashAfterMovies )
        {
            m_SplashAfterMovies = false;
            TriggerSplash();
        }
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
        m_BootSequence.reset();
        m_ShaderBoot.reset();
        m_StartupMovies.reset(); // before the sound: the player holds its pointer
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

    Common::BoolResultStr RuntimeLayer::LoadSceneInternal( const std::string& path )
    {
        // ASKED BEFORE ANYTHING IS TORN DOWN. Clear() below drops every entity of the scene that is running,
        // so finding out afterwards that the target will not load would leave the game in an empty world it
        // cannot get out of. The loader asks the same question again and its answer is the authoritative
        // one; this is only the difference between a switch that does not happen and a game that ends.
        // The same choice as the boot's: a cooked world beside the scene, else the .desce.
        auto cooked = Core::ReadCookedWorld( path );
        if ( !cooked )
        {
            return Common::MakeFormattedError<bool>( "Scene switch refused, the running scene is untouched: {}",
                                                     cooked.GetError() );
        }
        std::optional<Core::CookedWorldStart> world = cooked.ExtractValue();
        std::string                           json;
        if ( world.has_value() )
            json = std::move( world->AlwaysLoadedJson );
        else
        {
            auto jsonRead = Core::ExternalEntities::ReadSceneFileText( path );
            if ( !jsonRead )
            {
                return Common::MakeFormattedError<bool>(
                     "Scene switch refused, the running scene is untouched: {}", jsonRead.GetError() );
            }
            json = jsonRead.ExtractValue();
        }
        auto loadable = Core::ParseLoadableScene( path, json );
        if ( !loadable )
        {
            return Common::MakeFormattedError<bool>( "Scene switch refused, the running scene is untouched: {}",
                                                     loadable.GetError() );
        }

        EngineContext::GetInstance().GetDevice()->WaitIdle(); // scene teardown frees GPU resources
        m_WorldStreamer.reset();                              // streams the world about to be cleared
        m_Scene->Clear();                                     // keeps the gameplay systems, drops the entities

        // EVERY RENDER-TEXTURE CAPTURE goes with the world Clear emptied: a capture is
        // keyed by the ELEMENT ENTITY, and an entity id is unique only inside its registry. Carrying one
        // across a scene switch would hand the new level's entity 7 the world the old level's entity 7 was
        // showing — the same false identity UICanvasContext::Registry warns about, with a whole scene
        // behind it. Destroying them is also what returns their renderer slots to the level being loaded.
        if ( m_UIRenderTextures )
        {
            m_UIRenderTextures->Reset();
        }

        Core::SceneSerializer serializer( m_Scene.get(), m_AssetManager.get() );
        if ( const auto loaded = serializer.Deserialize( loadable.ExtractValue(), path ); !loaded )
        {
            return Common::MakeFormattedError<bool>( "Scene switch failed after teardown: {}", loaded.GetError() );
        }
        m_Scene->SetFilePath( path );
        // The level's dependency closure is read by the loader's workers while the switch waits (AL1-8b).
        (void)Runtime::AwaitSceneClosure( *m_Scene );
        if ( const auto init = m_Scene->Init(); !init )
        {
            return Common::MakeFormattedError<bool>( "Scene switch init failed: {}", init.GetError() );
        }
        // Play first: the spawned pawn is the source the streamer begins around.
        if ( const auto began = Core::BeginPlay( *m_Scene, *m_AssetManager, {} ); !began )
        {
            return Common::MakeFormattedError<bool>( "Play refused for '{}': {}", path, began.GetError() );
        }
        auto streamer =
             world.has_value()
                  ? Core::WorldStreamer::BeginCooked( *m_Scene, *m_AssetManager, std::move( *world ) )
                  : Core::WorldStreamer::Begin( *m_Scene, *m_AssetManager, json, std::filesystem::path( path ) );
        if ( !streamer )
        {
            return Common::MakeFormattedError<bool>( "Scene switch could not stream the world: {}",
                                                     streamer.GetError() );
        }
        m_WorldStreamer = streamer.ExtractValue();
        // THE SAME GATE AS THE BOOT'S, and this is the half that would have been forgotten. A level switch
        // is a second world handed over at run time — its clouds, its layouts, its themes are read on
        // demand exactly like the first one's — so a loading state that covered only the boot would ship
        // the defect back into the game the moment a door was opened.
        m_Content.BeginWorld( Assets::ContentWorkNow().Started );
        m_LoadingFramesPresented = 0;
        LOG_INFO( "[Runtime] Switched scene: {}", path );
        return Common::MakeSuccess( true );
    }

    void RuntimeLayer::TriggerSplash()
    {
        const auto& s = m_Scene->GetSettings();
        if ( s.SplashDuration > 0.0f )
        {
            m_SplashSprite   = s.SplashSprite;
            m_SplashDuration = s.SplashDuration;
            m_SplashFade     = s.SplashFade;
            m_SplashTimer    = s.SplashDuration;
        }
    }

#if DESERT_DEV_INSTRUMENTS
    void RuntimeLayer::RecordShotIfDue()
    {
        const auto& shot = RuntimeShot::Get();
        // THE LOADING SCREEN'S SHOT (--boot-shot): the first loading frame presented with its phase label.
        const bool bootDue = !shot.BootShot.empty() && m_BootShot == BootShotState::Waiting && m_FrameIsLoading &&
                             m_FrameLabelled;
        // THE GAME'S SHOT (--shot): counted in GAME frames from 1 (m_GameFrames already counts this one), so a
        // slower boot photographs the same moment of play rather than a loading screen.
        const bool gameDue = shot.Active() && !m_ShotRecorded && m_FrameShowsGame && m_GameFrames == shot.Frames;
        if ( !bootDue && !gameDue )
            return;
        // Decided either way: OnFramePresented collects it, and a capture that was refused fails the collect.
        if ( bootDue )
            m_BootShot = BootShotState::Recorded;
        else
            m_ShotRecorded = true;

        const auto swapChain = EngineContext::GetInstance().GetWindow()->GetWindowSwapChain();
        if ( !swapChain )
        {
            LOG_ERROR( "[Shot] there is no swapchain to capture the presented frame from." );
            return;
        }
        if ( const auto recorded = swapChain->RecordFrameCapture(); !recorded )
            LOG_ERROR( "[Shot] {}", recorded.GetError() );
    }

    Common::BoolResultStr RuntimeLayer::WriteCapturedFrame( const std::string& file )
    {
        const auto swapChain = EngineContext::GetInstance().GetWindow()->GetWindowSwapChain();
        if ( !swapChain )
            return Common::MakeError( "the swapchain went away before the captured frame could be collected" );
        const std::filesystem::path path( file );
        if ( path.has_parent_path() && !path.parent_path().empty() )
        {
            std::error_code ec;
            std::filesystem::create_directories( path.parent_path(), ec );
            if ( ec && !std::filesystem::exists( path.parent_path() ) )
                return Common::MakeFormattedError<bool>( "could not create '{}': {}", path.parent_path().string(),
                                                         ec.message() );
        }
        // The copy was submitted with this frame; waiting is what makes the staging buffer readable.
        Graphic::Renderer::GetInstance().WaitDeviceIdle();
        uint32_t   width  = 0;
        uint32_t   height = 0;
        const auto pixels = swapChain->TakeCapturedFrameRGBA8( width, height );
        if ( !pixels )
            return Common::MakeError( pixels.GetError() );
        stbi_flip_vertically_on_write( 0 );
        if ( stbi_write_png( file.c_str(), static_cast<int>( width ), static_cast<int>( height ), 4,
                             pixels.GetValue().data(), static_cast<int>( width ) * 4 ) == 0 )
            return Common::MakeFormattedError<bool>( "stb_image_write refused to write '{}'", file );
        LOG_INFO( "[Shot] wrote presented frame {} -> {} ({}x{})", m_PresentedFrames, file, width, height );
        return BOOLSUCCESS;
    }

    void RuntimeLayer::WriteBootReportIfAsked( const double firstGameFrameMs )
    {
        const auto& shot = RuntimeShot::Get();
        if ( shot.BootReport.empty() )
            return;
        Core::BootReport report;
        // FIRST PAINT is the first platform paint THIS layer asked for (OnUIRender, before the present's shaders).
        // The application paints its boot frame earlier, from its constructor, and nothing hands that time to the
        // host, so this is an upper bound: it can read late, never early.
        report.FirstPaintMs               = m_FirstPaintMs;
        report.FirstLoadingMs             = m_FirstLoadingMs;
        report.FirstGameFrameMs           = firstGameFrameMs;
        const Core::MainThreadGaps gaps   = Core::TakeMainThreadGaps();
        report.LongestGapMs               = gaps.LongestMs;
        report.LongestGapAt               = gaps.LongestAt;
        const Graphic::PipelineBuilds::CompileStats pipelines = Graphic::PipelineBuilds::ReadCompileStats();
        report.SlowestPipelineMs          = pipelines.SlowestMs;
        report.SlowestPipeline            = pipelines.Slowest;
        report.PipelinesCreated           = pipelines.Created;
        report.PipelinesCacheHit          = pipelines.CacheHit;
        if ( const auto written = Core::WriteBootReport( shot.BootReport, report ); !written )
        {
            LOG_ERROR( "[Boot] the boot report: {}", written.GetError() );
            m_ShotExitCode = 1;
            return;
        }
        LOG_INFO( "[Boot] first paint {:.1f} ms, first loading screen {:.1f} ms, first game frame {:.1f} ms, "
                  "longest gap {:.1f} ms at '{}' -> {}",
                  report.FirstPaintMs, report.FirstLoadingMs, report.FirstGameFrameMs, report.LongestGapMs,
                  report.LongestGapAt, shot.BootReport );
    }

#endif // DESERT_DEV_INSTRUMENTS

    void RuntimeLayer::OnFramePresented()
    {
        ++m_PresentedFrames;
        if ( m_StartupMovies && m_StartupPictureCurrent )
            m_StartupMovies->NotifyFramePresented(); // the first shown frame of a movie starts its clock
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
        const auto& shot = RuntimeShot::Get();
        if ( m_BootShot == BootShotState::Recorded )
        {
            m_BootShot = BootShotState::Collected;
            if ( const auto written = WriteCapturedFrame( shot.BootShot ); !written )
            {
                LOG_ERROR( "[Shot] the loading screen: {}", written.GetError() );
                m_ShotExitCode = 1;
            }
        }
        if ( m_FrameIsLoading && m_FirstLoadingMs == 0.0 )
            m_FirstLoadingMs = MsSince( m_Startup.ProcessStart );
        if ( m_FrameShowsGame && !m_BootReportWritten )
        {
            m_BootReportWritten = true;
            WriteBootReportIfAsked( MsSince( m_Startup.ProcessStart ) );
        }
        if ( !shot.Active() || !m_ShotRecorded || m_ShotCollected )
            return;
        m_ShotCollected = true;

        int exitCode = m_ShotExitCode;
        if ( const auto written = WriteCapturedFrame( shot.Output ); !written )
        {
            LOG_ERROR( "[Shot] {}", written.GetError() );
            exitCode = 1;
        }
        else
        {
            LOG_INFO( "[Shot] that was game frame {}; the world was {} at that frame.", shot.Frames,
                      m_Content.Loading() ? "still loading" : "complete" );
            // HDR-OUTPUT p4: on an HDR output the PNG is the SDR rendition; the HDR one's peak goes to the log.
            m_SceneRenderer->LogHdrRenditionPeak();
        }
        m_Application->Close( exitCode );
#endif // DESERT_DEV_INSTRUMENTS
    }

    void RuntimeLayer::OnContentReady()
    {
        LOG_INFO( "[Runtime] the world is complete after {} settling frame(s) / {} presented loading "
                  "frame(s), {:.1f} ms; {} read(s) have gone to a worker this session. Until this tick the "
                  "swapchain carried the loading screen, not the scene -- which is the difference between "
                  "a lazy loader and a game that shows a sky it has not read yet.",
                  m_Content.FramesWaited(), m_LoadingFramesPresented, m_Content.ElapsedMs(),
                  Assets::AsyncAssetLoader::Get().StartedCount() );

        // THE AUTHORED SPLASH STARTS HERE, over a world that exists. Armed at the top of the boot (where
        // it used to be) its duration was spent on top of frames the player was not going to see anyway,
        // so a two-second splash was two seconds of nothing in particular.
        // A STARTUP MOVIE STILL UP is told the game is ready (it ends now unless the project waits for the
        // movies), and the splash waits for the movies' end rather than running out under them.
        if ( m_StartupMovies )
            m_StartupMovies->NotifyContentReady();
        if ( StartupMoviesPlaying() )
            m_SplashAfterMovies = true;
        else
            TriggerSplash();
    }

    bool RuntimeLayer::DrawLoadingScreen( Graphic::Render2D::DrawList2D& dl, float w, float h )
    {
        // FULLY OPAQUE AND FULL-SCREEN, FIRST. The scene's blit is skipped while this is up, so the
        // swapchain image underneath is whatever the previous frame left; an alpha < 1 here would show the
        // last frame of the level being left, which is the frame a level switch exists to replace.
        dl.AddRectFilled( { 0.0f, 0.0f }, { w, h }, glm::vec4( 0.0f, 0.0f, 0.0f, 1.0f ) );

        // The world's own splash image, if it names one. Read from the scene's settings rather than from
        // m_SplashSprite: that field belongs to the authored splash ANIMATION, which does not start until
        // the gate opens.
        const Assets::AssetHandle sprite = m_Scene->GetSettings().SplashSprite;
        if ( auto* img = ResolveSpriteImage( sprite ) )
            DrawFittedSprite( dl, *img, w, h, 1.0f );

        // THE START'S PROGRESS WHILE THE BOOT RUNS (D18): the phase in the project's default font (drawn once the
        // registry and the font service are up), "n/N", the time left from this machine's previous starts, and a
        // bar that is the model's Fraction. A later level load has no plan: it shows the moving strip, driven by
        // the PRESENTED frame count so a capture of frame N is reproducible.
        if ( m_BootSequence && !m_BootSequence->Finished() && m_Startup.Progress )
        {
            // The smallest bar step a player can see: one pixel of the bar (a third of the width, LoadingOverlay).
            const double minVisibleStep =
                 std::clamp( 1.0 / std::max( 1.0, static_cast<double>( w ) * 0.34 ), 0.0005, 0.1 );
            return UI::DrawLoadingProgress( dl, w, h,
                                            m_Startup.Progress->Sample( Core::StartupClock::now(), minVisibleStep ) );
        }
        UI::DrawLoadingStrip( dl, w, h, m_LoadingFramesPresented );
        return false;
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
        // the slice. A refusal is the attach's refusal it used to be: logged, and the application closes with 1.
        if ( m_BootSequence && !m_BootSequence->Finished() )
        {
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
        }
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

        if ( m_SplashTimer > 0.0f )
            m_SplashTimer -= ts.GetMilliseconds() * 0.001f;

        // THE FRAME BOUNDARY OF A LEVEL TRAVEL (UEngine::TickWorldTravel): a travel queued last frame -- by a
        // UI button, a Lua `level.open`, C++ gameplay -- is applied here, before any recording starts
        // (Clear() destroys GPU resources -- same rule as the resize below).
        if ( const auto travelled = m_Scene->Travel().TickTravel( [this]( const std::string& path )
                                                                  { return LoadSceneInternal( path ); } );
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
            Graphic::SetSdrCaptureRendition( shot.Active() && !m_ShotRecorded && !m_Content.Loading() &&
                                             m_GameFrames + 1 == shot.Frames );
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
                  m_Content.Loading() || streamingWaits || moviePlaying ? Common::Timestep( 0.0f ) : ts );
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
    // RDG::PassBindings), then draws the UI canvas + splash with the engine's Render2D batcher. No interface
    // toolkit is in this process at all — Desert/Tests/Engine/ImGuiBoundary is the census that keeps it that way.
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
        // A movie composes into its own offscreen target of the requested size; the game into the back buffer.
        // The present resources (blit + 2D pipelines) are made for whichever of the two this process composes to.
#if DESERT_DEV_INSTRUMENTS
        const auto composeTarget = m_Movie.has_value() ? m_MovieTarget : renderer.GetCompositeFramebuffer();
#else
        const auto composeTarget = renderer.GetCompositeFramebuffer();
#endif
        m_FrameShowsGame = false;
#if DESERT_DEV_INSTRUMENTS
        m_FrameIsLoading = false;
        m_FrameLabelled  = false;
#endif
        // BEFORE THE PRESENT'S SHADERS EXIST the loading screen is the window's own platform paint of the step
        // (D3): the swapchain frame of these ticks is only cleared to black.
        if ( !m_ShadersReady && m_BootSequence )
        {
            EngineContext::GetInstance().GetWindow()->PaintBootFrame( m_BootSequence->CurrentLabel() );
#if DESERT_DEV_INSTRUMENTS
            if ( m_FirstPaintMs == 0.0 )
                m_FirstPaintMs = MsSince( m_Startup.ProcessStart );
#endif
        }
        if ( const auto swapFb = composeTarget )
        {
            if ( !m_PresentReady && m_ShadersReady )
                if ( const auto r = InitPresent( swapFb ); !r )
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

            if ( m_PresentReady )
            {
                // THE ONE LINE THAT KEEPS A HALF-READ WORLD OFF THE SCREEN.
                //
                // The scene IS rendered while the gate is shut -- rendering is what asks the services for
                // the cloud kinds, and a frame that is not drawn orders nothing -- but the result does not
                // reach the swapchain. Skipping the blit rather than drawing an opaque rectangle over it
                // is deliberate: a cover is only as opaque as whoever edits it next leaves it, and this way
                // the undercooked image is not in the swapchain to begin with.
                const bool loading = m_Content.Loading();
#if DESERT_DEV_INSTRUMENTS
                // Frame 0 of a movie is the first frame of a complete world; loading frames are not written.
                m_MovieFrameDrawn = m_Movie.has_value() && !loading;
#endif
                // A startup movie covers the frame like the loading screen does, and the world keeps being
                // rendered (and so keeps loading) underneath it.
                const bool startupMovie = StartupMoviesPlaying();

                // 1) Present the scene: blit its final (tonemapped) image over the whole target. Not while the
                // content gate is shut, and not under a startup movie, which owns the frame.
                if ( !loading && !startupMovie )
                {
                    presented = m_Scene->GetFinalImage();
                }

                // UI + splash via Render2D, composed on top of it.
                m_Render2D->BeginFrame( { 0.0f, 0.0f, w, h } );
                auto& dl = m_Render2D->GetDrawList();

                if ( startupMovie )
                {
                    DrawStartupMovie( dl, w, h );
                    DiscardHeldInput(); // the press that skips a movie is not the game's either
                }
                else if ( loading )
                {
                    ++m_LoadingFramesPresented;
                    const bool labelled = DrawLoadingScreen( dl, w, h );
#if DESERT_DEV_INSTRUMENTS
                    m_FrameIsLoading = true;
                    m_FrameLabelled  = labelled;
#else
                    (void)labelled;
#endif

                    // KEYS AND CLICKS MADE AT A LOADING SCREEN ARE NOT INPUT TO THE GAME. Without this the
                    // accumulators keep filling while the cover is up and empty themselves into the first
                    // frame the player can see -- a character that starts the level already walking, from
                    // a key held down during the wait.
                    DiscardHeldInput();
                }
                else
                {
                    ++m_GameFrames;
                    m_FrameShowsGame = true;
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

                    if ( m_SplashTimer > 0.0f )
                    {
                        const float elapsed = m_SplashDuration - m_SplashTimer;
                        float       a       = 1.0f;
                        if ( m_SplashFade > 0.0f )
                        {
                            if ( elapsed < m_SplashFade )
                                a = elapsed / m_SplashFade; // fade in
                            else if ( m_SplashTimer < m_SplashFade )
                                a = m_SplashTimer / m_SplashFade; // fade out
                        }
                        a = std::clamp( a, 0.0f, 1.0f );

                        dl.AddRectFilled( { 0.0f, 0.0f }, { w, h }, glm::vec4( 0.0f, 0.0f, 0.0f, a ) ); // fade
                        if ( auto* img = ResolveSpriteImage( m_SplashSprite ) )
                            DrawFittedSprite( dl, *img, w, h, a );
                    }
                    // The Esc quality menu (or its corner label) over everything the level drew.
                    m_QualityMenu.Draw( dl, w, h );
                }

                // WORLD STREAMING WAITS FOR THE CELL UNDER THE CAMERA (WP12, decision O2): over the game's UI, so
                // the player reads "loading" rather than a frozen HUD. Only while the level itself is shown.
                if ( !loading && !startupMovie )
                    if ( const auto* wait = m_Scene->GetRegistry().try_ctx<Core::WorldStreamingWait>();
                         wait != nullptr && wait->Assessment.Blocks() )
                        UI::DrawStreamingWaitOverlay( dl, w, h, wait->FramesWaiting );

                drawUI = true;
            }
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
        if ( m_QualityMenu.OnKeyPressed( key.GetKeyCode() ) )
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

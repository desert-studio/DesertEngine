// THE PLAYER'S SETTINGS have three verbs and each one is asserted against what it must reach:
//   Load  — the player's file over the project's, the project's when the player has none, a refusal naming
//           BOTH paths when neither exists, and a broken player file refused rather than quietly replaced;
//   Save  — what is written is what the next Load returns (the round trip), and an invalid value is not written;
//   Apply — every value arrives at its consumer: the window, the frame pacer, the audio mix, the language,
//           the scalability apply point.

#include <gtest/gtest.h>

#include <Audio/AudioMix.hpp>
#include <Common/Content/AssetGuid.hpp>
#include <Common/Settings/Scalability.hpp>
#include <Engine/Core/FramePacer.hpp>
#include <Engine/Core/Window.hpp>
#include <Engine/Localization/LocalizationService.hpp>
#include <Engine/Settings/GameUserSettings.hpp>

#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <string>

#include "../../TestSupport/scratch_dir.hpp"

using namespace Desert;
using namespace Desert::Settings;
namespace fs = std::filesystem;

namespace
{
    // A window that records what it was told; nothing else.
    class RecordingWindow final : public Window
    {
    public:
        WindowMode Mode  = WindowMode::Maximized;
        uint32_t   Width = 800, Height = 600;
        int        ModeCalls  = 0;
        int        VSyncCalls = 0;
        bool       VSync      = false;

        void KeepAlive() override {}
        bool ShowCover( const CoverPicture& ) override
        {
            return false;
        }
        bool PaintCoverMotion( std::span<const CoverRect>, const glm::vec4& ) override
        {
            return false;
        }
        void EndCover() override {}
        glm::uvec2 GetFramebufferSize() const override
        {
            return { 0, 0 };
        }

        Common::ResultStr<bool> Init() override
        {
            return Common::MakeSuccess( true );
        }
        void ProcessEvents() override
        {
        }
        const std::string& GetTitle() const override
        {
            return m_Title;
        }
        void SetTitle( const std::string& title ) override
        {
            m_Title = title;
        }
        void SetWindowSize( uint32_t, uint32_t ) override
        {
        }
        void SetWindowPos( int, int ) override
        {
        }
        void GetWindowPos( int& x, int& y ) const override
        {
            x = y = 0;
        }
        void Maximize() override
        {
        }
        void Restore() override
        {
        }
        void Minimize() override
        {
        }
        bool IsWindowMaximized() const override
        {
            return Mode == WindowMode::Maximized;
        }
        Common::BoolResultStr SetWindowMode( WindowMode mode, uint32_t width, uint32_t height ) override
        {
            ++ModeCalls;
            Mode = mode;
            if ( mode == WindowMode::Windowed || mode == WindowMode::Fullscreen )
            {
                Width  = width;
                Height = height;
            }
            return Common::MakeSuccess( true );
        }
        WindowMode GetWindowMode() const override
        {
            return Mode;
        }
        bool IsDecorated() const override
        {
            return true;
        }
        float GetContentScale() const override
        {
            return 1.0f;
        }
        bool HasDrawableArea() const override
        {
            return true;
        }
        void Show() override
        {
        }
        void SetDisplay( const Common::Scalability::DisplaySettings& display ) override
        {
            ++VSyncCalls;
            VSync = display.VSync;
        }
        std::string GetClipboardText() const override
        {
            return {};
        }
        void SetClipboardText( const std::string& ) override
        {
        }
        uint32_t GetWidth() const override
        {
            return Width;
        }
        uint32_t GetHeight() const override
        {
            return Height;
        }
        const void* GetNativeWindow() const override
        {
            return nullptr;
        }
        Common::BoolResultStr PrepareNextFrame( const Graphic::RendererContext& ) const override
        {
            return Common::MakeSuccess( true );
        }
        Common::BoolResultStr PresentFinalImage() const override
        {
            return Common::MakeSuccess( true );
        }
        std::shared_ptr<Graphic::SwapChain> GetWindowSwapChain() override
        {
            return nullptr;
        }
        void SetEventTree( Common::EventTree& ) override
        {
        }
        Common::EventTree* GetEventTree() const override
        {
            return nullptr;
        }
        Common::ResultStr<bool> SetupSwapChain( const std::shared_ptr<Engine::Device>& ) override
        {
            return Common::MakeSuccess( true );
        }

    private:
        std::string m_Title;
    };

    // Three sound class assets: Audio.Classes is keyed by a class asset's GUID text.
    const Audio::SoundClassId kMusicClass{ 0x83a4bcb307e745bdULL, 0x988ff5990197a205ULL };
    const Audio::SoundClassId kEffectsClass{ 0xdbce161fc5f74240ULL, 0xaaed494e9648833fULL };
    const Audio::SoundClassId kVoiceClass{ 0x1ed34d8e8c3c4530ULL, 0xa859d909a178f1a1ULL };

    GameUserSettings Sample()
    {
        GameUserSettings s;
        s.Display     = { .Mode           = WindowMode::Windowed,
                          .ResolutionX    = 1280,
                          .ResolutionY    = 720,
                          .VSync          = true,
                          .FrameRateLimit = 60 };
        s.Scalability = {
             .ViewDistance = 0, .Shadows = 1, .PostProcess = 2, .Textures = 3, .Effects = 1, .Foliage = 0 };
        s.Audio            = { .Master  = 0.8f,
                               .Classes = { { Common::Content::AssetGuidToText( kMusicClass ), 0.25f },
                                            { Common::Content::AssetGuidToText( kEffectsClass ), 0.5f },
                                            { Common::Content::AssetGuidToText( kVoiceClass ), 0.75f } } };
        s.MouseSensitivity = 1.5f;
        s.Language         = "ru";
        return s;
    }

    class GameUserSettingsTest : public ::testing::Test
    {
    protected:
        void SetUp() override
        {
            m_Root =
                 fs::temp_directory_path() /
                 std::format( "desert-gus-{}", ::testing::UnitTest::GetInstance()->current_test_info()->name() );
            fs::remove_all( m_Root );
            fs::create_directories( m_Root / "Project" );
        }
        void TearDown() override
        {
            fs::remove_all( m_Root );
        }

        fs::path Project() const
        {
            return m_Root / "Project";
        }
        fs::path User() const
        {
            return m_Root / "User";
        }

        fs::path m_Root;
    };
} // namespace

TEST_F( GameUserSettingsTest, SaveThenLoadIsTheSameSettings )
{
    const GameUserSettings saved = Sample();
    ASSERT_TRUE( SaveGameUserSettings( saved, User() ) );
    const auto loaded = LoadGameUserSettings( Project(), User() );
    ASSERT_TRUE( loaded ) << loaded.GetError();
    EXPECT_EQ( loaded.GetValue().Settings, saved );

    // and a second save of what was loaded writes the same bytes: nothing drifts across rounds
    std::ifstream     first( UserGameUserSettingsFile( User() ) );
    const std::string before( ( std::istreambuf_iterator<char>( first ) ), {} );
    ASSERT_TRUE( SaveGameUserSettings( loaded.GetValue().Settings, User() ) );
    std::ifstream second( UserGameUserSettingsFile( User() ) );
    EXPECT_EQ( std::string( ( std::istreambuf_iterator<char>( second ) ), {} ), before );
}

TEST_F( GameUserSettingsTest, TheProjectDefaultsAnswerWhenThePlayerHasNoFile )
{
    GameUserSettings defaults = Sample();
    defaults.Language         = "en";
    ASSERT_TRUE( SaveGameUserSettings( defaults, Project() / "Config" ) );
    fs::rename( Project() / "Config" / "GameUserSettings.json", ProjectGameUserSettingsFile( Project() ) );

    const auto fromProject = LoadGameUserSettings( Project(), User() );
    ASSERT_TRUE( fromProject ) << fromProject.GetError();
    EXPECT_EQ( fromProject.GetValue().Settings.Language, "en" );
    EXPECT_EQ( fromProject.GetValue().Source, GameUserSettingsSource::ProjectDefaults );

    ASSERT_TRUE( SaveGameUserSettings( Sample(), User() ) ); // the player's own file now wins
    const auto fromPlayer = LoadGameUserSettings( Project(), User() );
    ASSERT_TRUE( fromPlayer ) << fromPlayer.GetError();
    EXPECT_EQ( fromPlayer.GetValue().Settings.Language, "ru" );
    EXPECT_EQ( fromPlayer.GetValue().Source, GameUserSettingsSource::PlayerFile );
}

TEST_F( GameUserSettingsTest, NoFileAnywhereIsARefusalNamingBothPaths )
{
    const auto loaded = LoadGameUserSettings( Project(), User() );
    ASSERT_FALSE( loaded );
    EXPECT_NE( loaded.GetError().find( UserGameUserSettingsFile( User() ).string() ), std::string::npos );
    EXPECT_NE( loaded.GetError().find( ProjectGameUserSettingsFile( Project() ).string() ), std::string::npos );
}

TEST_F( GameUserSettingsTest, ABrokenPlayerFileIsRefusedNotReplacedByTheProjects )
{
    ASSERT_TRUE( SaveGameUserSettings( Sample(), Project() / "Config" ) );
    fs::rename( Project() / "Config" / "GameUserSettings.json", ProjectGameUserSettingsFile( Project() ) );
    fs::create_directories( User() );
    std::ofstream( UserGameUserSettingsFile( User() ) ) << R"({"Display":{}})";
    EXPECT_FALSE( LoadGameUserSettings( Project(), User() ) );
}

TEST_F( GameUserSettingsTest, AnOutOfRangeValueIsNotSaved )
{
    GameUserSettings bad    = Sample();
    bad.Scalability.Shadows = 5; // 0..4 = Low..Cinematic
    EXPECT_FALSE( SaveGameUserSettings( bad, User() ) );
    EXPECT_FALSE( fs::exists( UserGameUserSettingsFile( User() ) ) );
    bad          = Sample();
    bad.Language = "xx-unknown";
    EXPECT_FALSE( SaveGameUserSettings( bad, User() ) );
}

TEST( GameUserSettingsProject, TheGamesOwnDefaultsLoadAndValidate )
{
    const fs::path project = Desert::TestSupport::RepositoryRoot() / "Projects" / "Desert";
    const auto     loaded  = LoadGameUserSettings( project, fs::temp_directory_path() / "desert-gus-no-player" );
    ASSERT_TRUE( loaded ) << loaded.GetError();
}

TEST( GameUserSettingsApply, EveryValueReachesItsConsumer )
{
    // The quality groups land in THE apply point (QualityState), which the game's QualityBoot initializes before
    // the apply; here a session-only state on an empty table stands in for it (no machine.json is written).
    namespace Scal = Common::Scalability;
    Scal::QualitySelection machine;
    machine.Levels.fill( Scal::Level::High );
    Scal::QualityState::Initialize( Scal::ScalabilityTable{}, Scal::CapabilityCatalog{}, machine, nullptr );
    Scal::QualityState::KeepInSession( "game_user_settings_test" );

    RecordingWindow        window;
    Engine::FramePacer     pacer;
    const GameUserSettings settings = Sample();
    const auto             applied  = ApplyGameUserSettings( settings, window, pacer );
    ASSERT_TRUE( applied ) << applied.GetError();

    EXPECT_EQ( window.Mode, WindowMode::Windowed );
    EXPECT_EQ( window.Width, 1280u );
    EXPECT_EQ( window.Height, 720u );
    EXPECT_TRUE( window.VSync );
    EXPECT_EQ( pacer.Limit(), 60u );

    const Audio::AudioMix& mix = Audio::AudioMix::Get();
    EXPECT_FLOAT_EQ( mix.MasterVolume(), 0.8f );
    EXPECT_FLOAT_EQ( mix.UserVolume( kMusicClass ), 0.25f );
    EXPECT_FLOAT_EQ( mix.UserVolume( kEffectsClass ), 0.5f );
    EXPECT_FLOAT_EQ( mix.UserVolume( kVoiceClass ), 0.75f );

    EXPECT_EQ( Localization::Localization::Get().RequestedLanguage().Tag, "ru" );
    const Scal::GroupLevels& levels = Scal::QualityState::Selection().Levels;
    const auto               at     = [&levels]( Scal::Group group )
    { return static_cast<int>( levels[static_cast<std::size_t>( group )] ); };
    EXPECT_EQ( at( Scal::Group::ViewDistance ), settings.Scalability.ViewDistance );
    EXPECT_EQ( at( Scal::Group::Shadows ), settings.Scalability.Shadows );
    EXPECT_EQ( at( Scal::Group::PostProcess ), settings.Scalability.PostProcess );
    EXPECT_EQ( at( Scal::Group::Textures ), settings.Scalability.Textures );
    EXPECT_EQ( at( Scal::Group::Effects ), settings.Scalability.Effects );
    EXPECT_EQ( at( Scal::Group::Foliage ), settings.Scalability.Foliage );
    // The player's file holds every group (version 1): one the old six did not have comes from it too.
    EXPECT_EQ( at( Scal::Group::GlobalIllumination ), settings.Scalability.GlobalIllumination );
    EXPECT_EQ( at( Scal::Group::PathTracing ), settings.Scalability.PathTracing );
    EXPECT_FLOAT_EQ( AppliedMouseSensitivity(), 1.5f );

    // Applying the same settings again does not move a window that is already there.
    ASSERT_TRUE( ApplyGameUserSettings( settings, window, pacer ) );
    EXPECT_EQ( window.ModeCalls, 1 );
}

TEST( GameUserSettingsApply, AnInvalidValueTouchesNothing )
{
    RecordingWindow    window;
    Engine::FramePacer pacer;
    GameUserSettings   bad = Sample();
    bad.Audio.Master       = 2.0f;
    EXPECT_FALSE( ApplyGameUserSettings( bad, window, pacer ) );
    EXPECT_EQ( window.ModeCalls, 0 );
    EXPECT_EQ( window.VSyncCalls, 0 );
    EXPECT_EQ( pacer.Limit(), 0u );
}

#pragma once

#include <Common/Core/DevInstruments.hpp>

// THIS FILE IS THE FEATURE, SO THIS FILE IS THE BOUNDARY. `--shot` exists to photograph the process a
// player starts, which is a development need; shipping it means shipping a flag that makes the game
// render a fixed number of frames, write a PNG and exit. The owner's instruction was to cut the capture
// out of the shipping build, and "off unless you pass --shot" is not cutting it — it is a flag, and a
// flag belongs to whoever runs the binary. Under `Shipping` there is no parser, no singleton and no
// `--shot` to pass; Main.cpp and RuntimeLayer.cpp drop their halves with it.
#if DESERT_DEV_INSTRUMENTS

#include <Common/Core/Core.hpp>
#include <Common/Core/ResultStr.hpp>
#include <Common/Core/NumberText.hpp>

#include <cctype>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace Desert::Player
{
    /**
     * @brief `--shot <out.png> [--shot-frames N]`, `--boot-report <file>`, `--boot-shot <png>` for the
     * SHIPPING host.
     *
     * WHY THIS EXISTS AT ALL, GIVEN THE EDITOR ALREADY HAS ONE. The editor's `--shot` reads
     * `Scene::GetFinalImage()` — the offscreen image the scene renders into — and that image is by
     * construction the part of the picture this host does NOT present while it is loading, and no capture
     * of the final image has ever held a pixel of the screen the player saw.
     *
     * So this one reads what was PRESENTED. A LOADING SCREEN is the loading presenter's present (the
     * presenter holds the swapchain while it covers): `--boot-shot` and the travel's loading shot are
     * `Core::LoadingPresenter::CaptureNextPresent`, read back and written by the presenter off the game
     * thread. A GAME FRAME is read from the SWAPCHAIN through `SwapChain::RecordFrameCapture` /
     * `TakeCapturedFrameRGBA8`: the copy is recorded into the same command buffer as the frame's draws
     * and read back in `OnFramePresented`, which is the only instant at which "the picture the player is
     * looking at" exists as bytes; its PNG is encoded and written on a JobSystem worker, and the run ends
     * once every write is on disk. That also removes the editor capture's oldest trap — below the number
     * of frames in flight it writes a blank PNG, because its readback beats the first present — since
     * the copy here travels WITH the frame rather than racing it.
     *
     * Before this, the process a player actually starts could not be photographed by anything in this
     * repository. Its picture was argued about from the editor's.
     */
    struct RuntimeShot
    {
        /// Where the PNG goes. Empty means no capture, which is the normal way a game runs.
        std::string Output;
        /// WHICH GAME FRAME is captured, counting from 1: frames that show the world, not the loading
        /// screen or a startup movie, so a slower boot photographs the same moment of play. The default
        /// matches the editor's so the two hosts' shots of the same scene are comparable.
        uint32_t Frames = 90;
        /// `--boot-report <file>`: the boot's key=value timings (Core::WriteBootReport), written after the
        /// first game frame. Empty means none.
        std::string BootReport;
        /// `--boot-shot <png>`: the loading presenter's present of the boot's authored screen. Empty means none.
        std::string BootShot;

        // ===== THE MEASURED SERIES (GRASS-AA-PAR D3): the owner's play, photographed as a burst =====
        // A flicker is a difference between CONSECUTIVE frames, so one PNG a run cannot show it; and the
        // owner's game is a walk with a key held, at the method the menu picked, which this host had no way
        // to be told. Each field below is one of those, all optional: the defaults are the single shot.

        /// `--shot-count N`: N consecutive game frames from `Frames` on. 1 writes `Output` itself; more write
        /// `<stem>_<i><ext>` beside it, i from 0, the series names a scenario's burst steps read.
        uint32_t Count = 1;
        /// `--shot-aa <Method>`: the anti-aliasing method by its catalog name (AntiAliasingMethod), set at the
        /// attach the way the quality menu sets it (QualityState::SetOverride). Empty = the machine's own.
        std::string AntiAliasing;
        /// `--shot-hold <key>,<frame>`: the key, an upper-case letter or a digit (its GLFW key code is its
        /// ASCII code), pressed through the window's key callback from game frame `HoldFromFrame` on and
        /// released after the series. 0 = no key.
        char     HoldKey       = 0;
        uint32_t HoldFromFrame = 0;
        /// `--shot-step <seconds>`: every frame's world step is exactly this (Application::SetFixedDeltaTime,
        /// the --render-movie mechanism), so frame N of every run is the same moment of play. 0 = wall clock.
        float Step = 0.0f;
        /// `--shot-sway <pixels>,<frames>`: the mouse moves the view up by `pixels` a game frame for `frames`
        /// frames, then down as long, and again (through the window's cursor callback, the route of a real
        /// mouse) - the small look up and down under which a thin-geometry flicker shows on a still scene.
        /// 0 = no sway.
        float    SwayPixels = 0.0f;
        uint32_t SwayPeriod = 0;

        [[nodiscard]] bool Active() const
        {
            return !Output.empty();
        }

        /// The file of the series' frame @p index (0 .. Count - 1).
        [[nodiscard]] std::string FramePath( const uint32_t index ) const
        {
            if ( Count == 1 )
                return Output;
            const std::filesystem::path path( Output );
            return ( path.parent_path() /
                     ( path.stem().string() + "_" + std::to_string( index ) + path.extension().string() ) )
                 .string();
        }

        static RuntimeShot& Get()
        {
            static RuntimeShot s;
            return s;
        }
    };

    /// A game-frame number or a frame count of @p flag: digits only, 1 .. 100000.
    [[nodiscard]] inline Common::ResultStr<uint32_t> ParseShotFrameNumber( const char*        flag,
                                                                           const std::string& value )
    {
        if ( value.empty() || value.find_first_not_of( "0123456789" ) != std::string::npos )
            return Common::MakeFormattedError<uint32_t>( "{} '{}' is not a whole number of frames", flag, value );
        // Digits only, so a refusal is a count past 64 bits: out of range like any count over 100000.
        const std::optional<uint64_t> parsed = Common::WholeIntegerFromText<uint64_t>( value );
        if ( !parsed || *parsed == 0 || *parsed > 100000 )
            return Common::MakeFormattedError<uint32_t>( "{} {} is out of range; frames are counted from 1", flag,
                                                         value );
        return Common::MakeSuccess( static_cast<uint32_t>( *parsed ) );
    }

    /**
     * @brief Pure parse of the capture flags out of @p args (argv[1..], flags and values already split).
     *
     * Unknown tokens are IGNORED here rather than refused: this parser is one of three that walk the same
     * argv (`--project` and `--scene` are read beside it), and a strict one would have to know about
     * every flag the others own. What it does refuse is its own flags used wrongly — a `--shot`,
     * `--boot-report` or `--boot-shot` with no path, a `--shot-frames` or `--shot-count` that is not a positive
     * number, a `--shot-hold` key that is not a letter or digit, a `--shot-step` of no time, a series flag
     * without `--shot` — because those are silent otherwise: the
     * capture simply never happens and the process runs forever with nobody to see it.
     */
    [[nodiscard]] inline Common::BoolResultStr ParseRuntimeShot( const std::vector<std::string>& args,
                                                                 RuntimeShot&                    out )
    {
        for ( size_t i = 0; i < args.size(); ++i )
        {
            if ( args[i] == "--shot" )
            {
                if ( i + 1 >= args.size() || args[i + 1].starts_with( "--" ) )
                    return Common::MakeError<bool>( "--shot needs an output path, e.g. --shot out.png" );
                out.Output = args[++i];
            }
            else if ( args[i] == "--boot-report" )
            {
                if ( i + 1 >= args.size() || args[i + 1].starts_with( "--" ) )
                    return Common::MakeError<bool>( "--boot-report needs an output path, e.g. --boot-report boot.txt" );
                out.BootReport = args[++i];
            }
            else if ( args[i] == "--boot-shot" )
            {
                if ( i + 1 >= args.size() || args[i + 1].starts_with( "--" ) )
                    return Common::MakeError<bool>( "--boot-shot needs an output path, e.g. --boot-shot loading.png" );
                out.BootShot = args[++i];
            }
            else if ( args[i] == "--shot-frames" )
            {
                if ( i + 1 >= args.size() )
                    return Common::MakeError<bool>( "--shot-frames needs a frame count" );
                const auto frame = ParseShotFrameNumber( "--shot-frames", args[++i] );
                if ( !frame )
                    return Common::MakeError<bool>( frame.GetError() );
                out.Frames = frame.GetValue();
            }
            else if ( args[i] == "--shot-count" )
            {
                if ( i + 1 >= args.size() )
                    return Common::MakeError<bool>( "--shot-count needs a frame count" );
                const auto count = ParseShotFrameNumber( "--shot-count", args[++i] );
                if ( !count )
                    return Common::MakeError<bool>( count.GetError() );
                out.Count = count.GetValue();
            }
            else if ( args[i] == "--shot-aa" )
            {
                // The name is checked against the device's catalog at the attach (RuntimeLayer), the only place
                // that knows which methods this machine offers.
                if ( i + 1 >= args.size() || args[i + 1].empty() || args[i + 1].starts_with( "--" ) )
                    return Common::MakeError<bool>(
                         "--shot-aa needs an anti-aliasing method, e.g. --shot-aa TAA" );
                out.AntiAliasing = args[++i];
            }
            else if ( args[i] == "--shot-hold" )
            {
                if ( i + 1 >= args.size() )
                    return Common::MakeError<bool>( "--shot-hold needs <key>,<frame>, e.g. --shot-hold w,60" );
                const std::string& value = args[++i];
                const size_t       comma = value.find( ',' );
                const bool keyOk = comma == 1 && std::isalnum( static_cast<unsigned char>( value[0] ) ) != 0 &&
                                   static_cast<unsigned char>( value[0] ) < 0x80;
                if ( !keyOk )
                    return Common::MakeFormattedError<bool>(
                         "--shot-hold '{}': the key is one letter or digit before a comma, e.g. --shot-hold w,60",
                         value );
                const auto from = ParseShotFrameNumber( "--shot-hold", value.substr( comma + 1 ) );
                if ( !from )
                    return Common::MakeError<bool>( from.GetError() );
                out.HoldKey       = static_cast<char>( std::toupper( static_cast<unsigned char>( value[0] ) ) );
                out.HoldFromFrame = from.GetValue();
            }
            else if ( args[i] == "--shot-sway" )
            {
                if ( i + 1 >= args.size() )
                    return Common::MakeError<bool>( "--shot-sway needs <pixels>,<frames>, e.g. --shot-sway 1,30" );
                const std::string&         value  = args[++i];
                const size_t               comma  = value.find( ',' );
                size_t                     used   = 0;
                const std::optional<float> pixels = comma == std::string::npos
                                                         ? std::nullopt
                                                         : Common::FloatFromText( value.substr( 0, comma ), &used );
                if ( !pixels || used != comma || !std::isfinite( *pixels ) || !( *pixels > 0.0f ) )
                    return Common::MakeFormattedError<bool>(
                         "--shot-sway '{}': pixels above 0 before a comma, e.g. --shot-sway 1,30", value );
                const auto period = ParseShotFrameNumber( "--shot-sway", value.substr( comma + 1 ) );
                if ( !period )
                    return Common::MakeError<bool>( period.GetError() );
                out.SwayPixels = *pixels;
                out.SwayPeriod = period.GetValue();
            }
            else if ( args[i] == "--shot-step" )
            {
                if ( i + 1 >= args.size() )
                    return Common::MakeError<bool>(
                         "--shot-step needs a step in seconds, e.g. --shot-step 0.0333" );
                const std::string&         value = args[++i];
                size_t                     used  = 0;
                const std::optional<float> step  = Common::FloatFromText( value, &used );
                if ( !step || used != value.size() || !std::isfinite( *step ) || !( *step > 0.0f ) )
                    return Common::MakeFormattedError<bool>( "--shot-step '{}' is not a step in seconds above 0",
                                                             value );
                out.Step = *step;
            }
        }
        // The series' own flags shape a capture: without `--shot` there is none, and they would be dropped
        // silently.
        const bool seriesAsked =
             out.Count != 1 || !out.AntiAliasing.empty() || out.HoldKey != 0 || out.Step > 0.0f ||
             out.SwayPixels > 0.0f;
        if ( seriesAsked && !out.Active() )
            return Common::MakeError<bool>( "--shot-count, --shot-aa, --shot-hold, --shot-sway and --shot-step shape a capture "
                                            "and need --shot <out.png>" );
        // A key pressed after the last frame of the series is a hold nobody photographs.
        if ( out.HoldKey != 0 && out.HoldFromFrame > out.Frames + out.Count - 1 )
            return Common::MakeFormattedError<bool>(
                 "--shot-hold from game frame {} is after the series' last frame {} (--shot-frames + --shot-count - 1)",
                 out.HoldFromFrame, out.Frames + out.Count - 1 );
        return BOOLSUCCESS;
    }
} // namespace Desert::Player

#endif // DESERT_DEV_INSTRUMENTS

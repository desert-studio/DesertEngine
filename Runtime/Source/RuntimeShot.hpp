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

#include <cstdint>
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

        [[nodiscard]] bool Active() const
        {
            return !Output.empty();
        }

        static RuntimeShot& Get()
        {
            static RuntimeShot s;
            return s;
        }
    };

    /**
     * @brief Pure parse of the capture flags out of @p args (argv[1..], flags and values already split).
     *
     * Unknown tokens are IGNORED here rather than refused: this parser is one of three that walk the same
     * argv (`--project` and `--scene` are read beside it), and a strict one would have to know about
     * every flag the others own. What it does refuse is its own flags used wrongly — a `--shot`,
     * `--boot-report` or `--boot-shot` with no path, a `--shot-frames` that is not a positive number —
     * because those are silent otherwise: the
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
                const std::string& value = args[++i];
                if ( value.empty() || value.find_first_not_of( "0123456789" ) != std::string::npos )
                    return Common::MakeFormattedError<bool>( "--shot-frames '{}' is not a whole number of frames",
                                                             value );
                // Digits only, so a refusal is a count past 64 bits: out of range like any count over 100000.
                const std::optional<uint64_t> parsed = Common::WholeIntegerFromText<uint64_t>( value );
                if ( !parsed || *parsed == 0 || *parsed > 100000 )
                    return Common::MakeFormattedError<bool>(
                         "--shot-frames {} is out of range; frames are counted from 1", value );
                out.Frames = static_cast<uint32_t>( *parsed );
            }
        }
        return BOOLSUCCESS;
    }
} // namespace Desert::Player

#endif // DESERT_DEV_INSTRUMENTS

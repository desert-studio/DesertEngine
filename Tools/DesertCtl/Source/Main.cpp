// DesertCtl — one request to a running editor, one reply, and the outcome in the exit status.
//
// WHAT THIS REPLACES. The editor used to be driven by command-line flags: `--select`, `--open-panel`,
// `--open-menu`, `--preview-orbit`. Each existed because macOS refuses this machine synthetic input, so a
// click was not available; each could be spent exactly once, at boot; and each new task that needed a
// different window added another flag. Four of them were deleted when the control channel landed, and this
// is what took their place — the same capabilities, reachable at any moment of a session, as many times as
// asked, because they are the COMMAND PALETTE's own entries rather than a list somebody maintains here.
//
// WHY THE EXIT STATUS MATTERS MORE THAN THE OUTPUT. A script that drives the editor has to stop when a
// command was refused. Grepping the reply for "ok" would pass on any payload containing that text, so the
// reply is parsed and the status comes from the response's own field:
//
//   0  the editor did it
//   1  the editor refused, and said why (the reply is on stdout, the reason on stderr)
//   2  this tool could not reach the editor at all — a different thing entirely, and worth its own code
//
// --expect-refusal turns the first two round for a step whose PROOF is the refusal (a scenario line saying "a
// path of the wrong type is refused"): 0 when the editor refused, with the reason on stdout, 1 when it did it.
// An unreachable editor stays 2 — not reaching the editor proves nothing either way.
//
// ONE REQUEST PER RUN, deliberately. The editor answers a command only after a frame that already reflects
// it, so a reply arriving IS the synchronisation: `desertctl run ... && desertctl shot-window ...` needs no
// sleep between the two, and a sleep is what every one of these scripts used to be full of.

#include <ToolMain.hpp>

// The transport, and ONLY the transport: the same header the editor's end of this channel uses, so that
// what the platforms spell differently is written once rather than once per end. Header-only; the reply is
// read through the JSON facade, whose one source this tool compiles in (Tools/DesertCtl/CMakeLists.txt).
#include <Common/Core/LocalSocket.hpp>
#include <Common/Json/Json.hpp>
// The burst's wire fields and bounds: written by this tool, parsed by the editor, named once (header-only).
#include <Common/Core/FrameBurst.hpp>
// runtime-boot finds the Runtime beside this tool.
#include <Common/Utilities/FileSystem.hpp>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <format>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <vector>
#include <Common/Json/ReadWrite.hpp>

#if !defined( _WIN32 )
#include <cerrno>
#include <csignal>
#include <sys/select.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace
{
    constexpr int kOk       = 0;
    constexpr int kRefused  = 1;
    constexpr int kNoEditor = 2;

    void Usage()
    {
        std::fprintf(
             stderr,
             "desertctl --socket <path> [--wait <seconds>] [--subject <who>] <operation>\n"
             "\n"
             "  commands                      list every command the editor offers right now\n"
             "  run <group> <label>           run one of them, addressed as the palette shows it\n"
             "  properties                    list the subject's properties and their values\n"
             "  set <name> <v1[,v2,v3,v4]>    write one of them (the drag a mouse would do)\n"
             "  properties <uuid|world>       one entity's reflected components (by its UUID) or\n"
             "                                the open scene's World Settings, as text\n"
             "  properties tool / set tool <Name> <text>\n"
             "                                the active mode's tool settings (Foliage: BrushSize,\n"
             "                                PaintDensity, Tool, ...), as the panel writes them\n"
             "  set <uuid|world> <Type.Field[.Sub]> <text>\n"
             "                                write one reflected field as Details would (one undo\n"
             "                                step); the text is parsed by the field's own type\n"
             "  state [section ...]           read the editor's state as JSON (default: all)\n"
             "  shot-window <file.png>        capture the WHOLE editor, interface included, in\n"
             "                                FRAMEBUFFER pixels (2 per point on Retina; the reply's\n"
             "                                pixelsPerPoint says): divide by it to get points\n"
             "  shot-viewport <file.png> [--hdr]\n"
             "                                capture the 3D viewport only, no interface; its\n"
             "                                pixels ARE points (pixelsPerPoint 1); --hdr also writes\n"
             "                                <file>.pfm, the linear radiance (pre-exposure divided out)\n"
             "  measure on|off                the measuring mode: frozen per-frame noise, world and\n"
             "                                camera step only inside `frames N`, GPU timing on\n"
             "  drag <x,y> <x,y> [steps]      press, move and release the left mouse over the\n"
             "                                subject's image, in POINTS from its top-left -- for\n"
             "                                the viewport, read straight off a shot-viewport\n"
             "                                frame (no x2); through ImGui's input;\n"
             "                                --shift / --ctrl / --alt after it hold that key for\n"
             "                                the whole drag (Shift-click adds to a selection)\n"
             "  input <kind> <panel|-> <x,y|-> [key | path...]\n"
             "                                kind: move|click|press|release|scroll|key|keydown|keyup|type|drop;\n"
             "                                type: [key] = the TEXT typed (character events, one\n"
             "                                frame; quote it when it has spaces) -- key only presses\n"
             "                                scroll: [key] = signed wheel notches (-3 scrolls the\n"
             "                                hovered panel's content down, as a wheel would);\n"
             "                                x,y in POINTS inside the named panel (else the editor\n"
             "                                window) -- a shot-window pixel / pixelsPerPoint,\n"
             "                                minus the panel's corner\n"
             "  advance <seconds>             during Play: answered once the simulated clock has\n"
             "                                moved on that far (0 < seconds <= 2)\n"
             "  wait-idle <seconds>           poll 'state' once a second until the editor is idle: nothing\n"
             "                                outstanding and no background run (Build HLODs, New Landscape:\n"
             "                                their command answers at once). Prints each new progress\n"
             "                                line, then the last state (its \"finished\": how each\n"
             "                                background run ended); refused when still busy after <seconds>\n"
             "  frames <N>                    answered once N more frames have been presented, in or\n"
             "                                out of Play, nothing sent to the editor (1 <= N <= 3600)\n"
             "  frames <K> --series <path/stem> [--hold <S>] [--warmup <W>]\n"
             "                                a burst of consecutive frames (Common/Core/FrameBurst.hpp):\n"
             "                                the views are cut, W frames warm up at the start pose, then\n"
             "                                K poses of S frames each; the camera drive and the world's\n"
             "                                clock (the preview clock, or one fixed step of Play) step\n"
             "                                once per pose, the pose's last frame is written to\n"
             "                                <path/stem>_<i>.png, i = 0..K-1; answered when the last\n"
             "                                is on disk. A relative path is taken from DESERT_SHOT_DIR\n"
             "  profile-dump                  write the profiler's per-pass table (cpu/gpu ms per scope,\n"
             "                                averaged over the last 0.5 s) to editor.log\n"
             "  frame-log <begin|end|summary> [segment]\n"
             "                                during Play: open / close / summarise a named segment of\n"
             "                                the frame log ([FrameLog] row per frame in editor.log;\n"
             "                                begin needs the segment, end and summary default to the\n"
             "                                open / last one)\n"
             "  lwc-probe <entity UUID>       log how far the float render and physics paths put the\n"
             "                                entity from its world position ([LWC] line, mm)\n"
             "  quit [code]                   end the session with that exit status\n"
             "  runtime-boot <frame> <deproj> [--scene <path>] [--travel <scene>]\n"
             "                                no editor involved: start Runtime (beside this tool) on the\n"
             "                                project (relative = from the tree) with its user directory\n"
             "                                in DESERT_SHOT_DIR/runtime-user (empty = a cold start, the\n"
             "                                same again = warm); it writes <frame>.png (first game frame),\n"
             "                                <frame>_loading.png and <frame>.boot.txt (BootReport.hpp)\n"
             "                                (--travel: then the level travel, <frame>_travel_loading.png\n"
             "                                and <frame>_travel.png, the report with its travel timers)\n"
             "  runtime-burst <series> <deproj> --frames <N> [--at <F>] [--scene <path>] [--aa <Method>]\n"
             "                [--hold <key>,<F>] [--sway <pixels>,<frames>] [--step <seconds>]\n"
             "                                no editor involved: Runtime plays N consecutive game frames from\n"
             "                                frame F (default 90) into DESERT_SHOT_DIR/<series>_<i>.png, at the\n"
             "                                anti-aliasing method's catalog name, with the key held from game\n"
             "                                frame F, the view swayed up <pixels> a frame for <frames> frames\n"
             "                                (Runtime --shot-sway) and a fixed world step; refused unless all\n"
             "                                N are written\n"
             "                                into DESERT_SHOT_DIR; prints the report. Refused when it\n"
             "                                exits non-zero or has not exited after 600 s\n"
             "  nn-check                      run the NN layer's fused MLP on the GPU against its CPU\n"
             "                                reference: machine.json's forced kernel path, or every\n"
             "                                path; a path the device lacks is listed \"refused\" with\n"
             "                                its reason. Exit 0 when every run is within tolerance, or\n"
             "                                when the forced path is one the device lacks (expected\n"
             "                                refusal); a refusal of a path the device claims (compile,\n"
             "                                pipeline, readback) or an auto check that ran nothing is 1\n"
             "  spawn <asset> <x,y,z> [--id <uuid>]\n"
             "                                place a mesh asset at a world point (cm) as a new entity,\n"
             "                                through the viewport's drop body (selected, one undo step);\n"
             "                                --id: the UUID it takes (refused when one exists)\n"
             "  add-component <uuid|selected> <Type>\n"
             "                                add a component as Details' Add Component does (one\n"
             "                                undo step); Type = its Details or reflected name\n"
             "  set world WorldPartition <json> | set world WorldPartition.RuntimePartitions.<Name>.<Field> "
             "<text>\n"
             "                                edit the world's runtime partitions (one undo step)\n"
             "  set world WorldPartition.ChunkRegionSize <cm>\n"
             "                                World Settings > World Partition's region size (0 =\n"
             "                                the base archive; one undo step)\n"
             "  lua \"<chunk>\"                run Luau in the open scene's world (the Lua console's\n"
             "                                sandbox; World.* reaches the scene)\n"
             "  save-as <name>                save the open scene as a NEW level <name> (File ->\n"
             "                                Save's path; refused if that file already exists)\n"
             "  migrate <assetKey> <target.deproj>\n"
             "                                migrate an asset (its key under the assets root) and its\n"
             "                                dependency closure into another project; the target is\n"
             "                                absolute, else read against the engine directory, then\n"
             "                                its parent. Refused on any conflict, nothing written\n"
             "  import-scene <source> <scene.desce> [<pawn.deprefab>]\n"
             "                                import a whole scene file (.blend) into the open project:\n"
             "                                unique meshes once, every placement instanced, suns, sky,\n"
             "                                cameras, a PlayerStart; the scene and the pawn by their key\n"
             "                                under the assets root (Content/... is the same key). An\n"
             "                                unchanged source answers its stored report. The reply is\n"
             "                                waited for at most an hour\n"
             "\n"
             "  --wait <seconds>  wait for the socket to appear before connecting; an editor\n"
             "                    takes a few seconds to boot, and a client that raced it used\n"
             "                    to look exactly like an editor that never started.\n"
             "                    Note that CONNECTING is not READINESS: past that, the editor\n"
             "                    holds a request until it has finished coming up, so a single\n"
             "                    'commands' or 'run' is already the wait -- no polling loop.\n"
             "  --subject <who>   whose properties 'properties' and 'set' are about: 'document'\n"
             "                    (the focused one, the default) or 'viewport' -- the editor's\n"
             "                    own view, whose Camera.Position and Camera.Direction are how\n"
             "                    the camera is placed without a capture flag; 'modeling' --\n"
             "                    the Modeling panel's values; 'selection' -- the one selected\n"
             "                    entity's Translation (cm), Rotation (radians) and Scale, set\n"
             "                    as one undo step, like a Details edit. 'drag' aims at\n"
             "                    'document' (the Animation window's preview) or 'viewport'.\n"
             "\n"
             "Units: every coordinate this tool sends is ImGui POINTS -- one unit for drag and\n"
             "input. shot-viewport frames are already in points; shot-window frames are not.\n"
             "\n"
             "  --expect-refusal  the request must be REFUSED: exit 0 when the editor refuses\n"
             "                    (reason on stdout), 1 when it does it. For a scenario step\n"
             "                    whose proof is the refusal.\n"
             "\n"
             "Exit status: 0 the editor did it, 1 it refused (reason on stderr), 2 unreachable.\n" );
    }

    /// JSON string escaping, for the two places a caller's text goes onto the wire (a command label, a
    /// path). Hand-written because this tool builds the request and reflect-cpp's writer wants a value
    /// tree; the escape set is the one JSON requires and no more.
    std::string Escape( const std::string& text )
    {
        std::string out;
        out.reserve( text.size() + 2 );
        for ( const char c : text )
        {
            switch ( c )
            {
                case '"':
                    out += "\\\"";
                    break;
                case '\\':
                    out += "\\\\";
                    break;
                case '\n':
                    out += "\\n";
                    break;
                case '\r':
                    out += "\\r";
                    break;
                case '\t':
                    out += "\\t";
                    break;
                default:
                    if ( static_cast<unsigned char>( c ) < 0x20 )
                    {
                        char buffer[8];
                        std::snprintf( buffer, sizeof( buffer ), "\\u%04x", c );
                        out += buffer;
                    }
                    else
                    {
                        out += c;
                    }
                    break;
            }
        }
        return out;
    }

    std::string QuotedList( const std::vector<std::string>& items, std::size_t from )
    {
        std::string out;
        for ( std::size_t i = from; i < items.size(); ++i )
            std::format_to( std::back_inserter( out ), R"({}"{}")", out.empty() ? "" : ",", Escape( items[i] ) );
        return out;
    }

    /// `,"subject":"viewport"`. ALWAYS STATED: the editor's protocol requires 'subject' for properties, set
    /// and drag and refuses a request without it. This tool's own --subject default ('document', in the usage
    /// above) is the CLI's choice for its user, spelled out in the request rather than left for the editor
    /// to guess.
    std::string SubjectField( const std::string& subject )
    {
        return R"(,"subject":")" + Escape( subject.empty() ? std::string( "document" ) : subject ) + R"(")";
    }

    /// `,"subject":"world"` or `,"subject":"entity","entity":"<uuid>"` -- the reflected subjects, named
    /// on the command line in place of --subject because the entity's UUID travels with it.
    std::string ReflectedSubjectFields( const std::string& who )
    {
        if ( who == "world" )
            return R"(,"subject":"world")";
        if ( who == "tool" )
            return R"(,"subject":"tool")";
        return R"(,"subject":"entity","entity":")" + Escape( who ) + R"(")";
    }

    /// "0.05,0.35,0.95" -> "[0.05,0.35,0.95]", or false having said what was wrong.
    ///
    /// THE COUNT IS PRESERVED, never padded. One number for a float and three for a colour is what the
    /// editor checks against the property's own declaration, and a client that quietly widened "0.2" to
    /// four components would turn a refusal a person can read into a write they did not ask for.
    bool NumberArray( const std::string& text, std::string& out )
    {
        out               = "[";
        std::size_t start = 0;
        for ( ;; )
        {
            const std::size_t comma = text.find( ',', start );
            const std::string piece =
                 ( comma == std::string::npos ) ? text.substr( start ) : text.substr( start, comma - start );

            // Parsed here rather than passed through, so a typo is caught at the client with the text in
            // hand instead of arriving as a JSON error one round trip later. strtod's end pointer is what
            // turns "0.5abc" from a partial read into the mistake it is.
            char*        end   = nullptr;
            const double value = std::strtod( piece.c_str(), &end );
            if ( piece.empty() || end != piece.c_str() + piece.size() )
            {
                std::fprintf( stderr, "desertctl: '%s' is not a number. Write the value as v1[,v2,v3,v4].\n",
                              piece.c_str() );
                return false;
            }

            char buffer[64];
            std::snprintf( buffer, sizeof( buffer ), "%.9g", value );
            if ( out.size() > 1 )
                out += ',';
            out += buffer;

            if ( comma == std::string::npos )
                break;
            start = comma + 1;
        }
        out += ']';
        return true;
    }

    /// A whole number that fits uint32_t, or nothing: the digits-only check refuses "-1" and "1.5", from_chars'
    /// range error refuses a count that would wrap.
    std::optional<uint32_t> WholeNumber( const std::string& text )
    {
        uint32_t value = 0;
        if ( text.empty() || text.find_first_not_of( "0123456789" ) != std::string::npos )
            return std::nullopt;
        const auto [end, error] = std::from_chars( text.data(), text.data() + text.size(), value );
        if ( error != std::errc() || end != text.data() + text.size() )
            return std::nullopt;
        return value;
    }

    /// `frames <N>` (the plain wait) or `frames <K> --series <path/stem> [--hold <S>] [--warmup <W>]` (a burst) ->
    /// the request, or false having said what was wrong. The burst's field names and bounds are FrameBurst's
    /// (Common/Core/FrameBurst.hpp, the editor parses the same header); its Invalid() is asked HERE before
    /// anything is sent, so a scenario's typo is refused with the editor's own reason without a round trip.
    /// "value" goes as a one-number array, the shape the editor reads every request's "value" in (ReadFloatArray).
    bool FramesRequest( std::vector<std::string> rest, std::string& request )
    {
        using ::Common::FrameBurst;
        std::optional<std::string> series;
        std::optional<std::string> hold;
        std::optional<std::string> warmup;
        for ( auto it = std::next( rest.begin() ); it != rest.end(); )
        {
            std::optional<std::string>* option = *it == "--series"   ? &series
                                                 : *it == "--hold"   ? &hold
                                                 : *it == "--warmup" ? &warmup
                                                                     : nullptr;
            if ( !option )
            {
                ++it;
                continue;
            }
            if ( std::next( it ) == rest.end() || option->has_value() )
            {
                std::fprintf( stderr, "desertctl: frames: %s takes one value, given once.\n", it->c_str() );
                return false;
            }
            *option = *std::next( it );
            it      = rest.erase( it, std::next( it, 2 ) );
        }

        const std::optional<uint32_t> count = rest.size() == 2 ? WholeNumber( rest[1] ) : std::nullopt;
        if ( !count )
        {
            std::fprintf( stderr, "desertctl: frames needs <N>, a whole number (and with --series: <K> --series "
                                  "<path/stem> [--hold <S>] [--warmup <W>]).\n" );
            return false;
        }
        if ( !series )
        {
            if ( hold || warmup )
            {
                std::fprintf( stderr, "desertctl: frames: --hold and --warmup belong to a burst; name its images "
                                      "with --series <path/stem>.\n" );
                return false;
            }
            request = std::format( R"({{"id":1,"op":"frames","value":[{}]}})", *count );
            return true;
        }

        FrameBurst burst;
        burst.Poses = *count;
        for ( const auto& [option, name, field] :
              { std::tuple{ &hold, "--hold", &burst.Hold }, std::tuple{ &warmup, "--warmup", &burst.Warmup } } )
        {
            if ( !option->has_value() )
                continue;
            const std::optional<uint32_t> value = WholeNumber( option->value() );
            if ( !value )
            {
                std::fprintf( stderr, "desertctl: frames: %s needs a whole number, got '%s'.\n", name,
                              option->value().c_str() );
                return false;
            }
            *field = *value;
        }

        // A RELATIVE SERIES IS THE RUN'S: play_scenario sets DESERT_SHOT_DIR to the run's frame folder, so a
        // scenario names a series as it names a `Тогда` frame. Without it a relative path would land beside the
        // editor's working directory, where nobody looks -- refused, not guessed.
        std::filesystem::path path( *series );
        if ( !series->empty() && path.is_relative() )
        {
            const char* shotDir = std::getenv( "DESERT_SHOT_DIR" );
            if ( !shotDir || !*shotDir )
            {
                std::fprintf( stderr,
                              "desertctl: frames: --series '%s' is relative and DESERT_SHOT_DIR is not set; "
                              "give an absolute <path/stem>.\n",
                              series->c_str() );
                return false;
            }
            path = std::filesystem::path( shotDir ) / path;
        }
        burst.Series = series->empty() ? std::string() : path.generic_string();

        if ( const std::string_view invalid = burst.Invalid(); !invalid.empty() )
        {
            std::fprintf( stderr, "desertctl: frames: %.*s.\n", static_cast<int>( invalid.size() ),
                          invalid.data() );
            return false;
        }
        request = std::format( R"({{"id":1,"op":"frames","value":[{}],"{}":"{}","{}":{},"{}":{}}})", burst.Poses,
                               FrameBurst::kSeriesField, Escape( burst.Series ), FrameBurst::kHoldField,
                               burst.Hold, FrameBurst::kWarmupField, burst.Warmup );
        return true;
    }
} // namespace

namespace
{
    namespace Socket = Common::LocalSocket;

    /// Connect, waiting up to @p waitSeconds for the socket to appear. Returns kInvalid having said why.
    Socket::Handle Connect( const std::string& path, double waitSeconds )
    {
        if ( const std::string unavailable = Socket::EnsureLibraryReady(); !unavailable.empty() )
        {
            std::fprintf( stderr, "desertctl: the platform's socket library could not be started: %s.\n",
                          unavailable.c_str() );
            return Socket::kInvalid;
        }

        sockaddr_un address{};
        if ( !Socket::FillAddress( address, path ) )
        {
            std::fprintf( stderr, "desertctl: socket path is too long (%zu of %zu characters).\n", path.size(),
                          Socket::MaxPathLength() );
            return Socket::kInvalid;
        }

        // 50 ms between attempts: fast enough that a ready editor is not kept waiting, slow enough that a
        // thirty-second wait is six hundred syscalls rather than a spin.
        constexpr double kRetrySeconds = 0.05;
        double           waited        = 0.0;
        std::string      lastError     = "no attempt was made";

        for ( ;; )
        {
            const Socket::Handle fd = Socket::Open();
            if ( fd < 0 )
            {
                std::fprintf( stderr, "desertctl: socket() failed: %s\n", Socket::LastErrorText().c_str() );
                return Socket::kInvalid;
            }

            if ( ::connect( Socket::Raw( fd ), Socket::AsSockaddr( address ), sizeof( address ) ) == 0 )
                return fd;

            lastError = Socket::LastErrorText();
            Socket::Close( fd );

            if ( waited >= waitSeconds )
                break;

            std::this_thread::sleep_for( std::chrono::duration<double>( kRetrySeconds ) );
            waited += kRetrySeconds;
        }

        std::fprintf( stderr,
                      "desertctl: no editor is listening on '%s' (%s). Start one with "
                      "--control-socket '%s', or raise --wait if it is still booting.\n",
                      path.c_str(), lastError.c_str(), path.c_str() );
        return Socket::kInvalid;
    }

    bool SendAll( Socket::Handle fd, const std::string& text )
    {
        std::size_t sent = 0;
        while ( sent < text.size() )
        {
            // Winsock counts the bytes of one send in an `int`; a request is one short line, so the cast
            // is safe here, and the loop would take the rest in any case.
            const auto remaining = static_cast<int>( text.size() - sent );
#if defined( MSG_NOSIGNAL )
            const auto wrote = static_cast<std::ptrdiff_t>(
                 ::send( Socket::Raw( fd ), text.data() + sent, remaining, MSG_NOSIGNAL ) );
#else
            const auto wrote =
                 static_cast<std::ptrdiff_t>( ::send( Socket::Raw( fd ), text.data() + sent, remaining, 0 ) );
#endif
            if ( wrote > 0 )
            {
                sent += static_cast<std::size_t>( wrote );
                continue;
            }
            if ( wrote < 0 && Socket::LastErrorIsInterrupted() )
                continue;
            return false;
        }
        return true;
    }

    /// How waiting for a reply line ended.
    enum class ReplyWait
    {
        Line,     ///< a whole line arrived
        Closed,   ///< the editor closed the connection (or the socket failed) before a whole line
        TimedOut, ///< the operation's reply limit passed with no whole line
    };

    /// True once @p fd has something to read (data, or the peer's close, which recv then reports), false when
    /// @p deadline passes first. select, not poll: it is the readiness call AF_UNIX supports on both platforms.
    bool ReadableBefore( Socket::Handle fd, const std::chrono::steady_clock::time_point deadline )
    {
        for ( ;; )
        {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   deadline - std::chrono::steady_clock::now() )
                                   .count();
            if ( left <= 0 )
                return false;
            fd_set readable;
            FD_ZERO( &readable );
            FD_SET( Socket::Raw( fd ), &readable );
            timeval wait{};
            wait.tv_sec  = static_cast<decltype( wait.tv_sec )>( left / 1000 );
            wait.tv_usec = static_cast<decltype( wait.tv_usec )>( ( left % 1000 ) * 1000 );
            // nfds is ignored by Winsock and is the highest descriptor + 1 elsewhere.
            const int ready =
                 ::select( static_cast<int>( Socket::Raw( fd ) ) + 1, &readable, nullptr, nullptr, &wait );
            if ( ready > 0 )
                return true;
            // A select that failed for any reason but a signal leaves the socket to recv, which names the
            // failure as a closed connection rather than waiting on it.
            if ( ready < 0 && !Socket::LastErrorIsInterrupted() )
                return true;
        }
    }

    /// Read until the first newline. BLOCKING, and that is the point: the editor answers a command only
    /// after a frame that already reflects it, so this wait IS the synchronisation the caller wanted. With a
    /// @p deadline (an operation whose work runs inside the request, ReplyLimitSeconds) the wait ends there.
    ReplyWait ReadLine( Socket::Handle fd, std::string& out,
                        const std::optional<std::chrono::steady_clock::time_point> deadline )
    {
        char buffer[4096];
        for ( ;; )
        {
            const auto newline = out.find( '\n' );
            if ( newline != std::string::npos )
            {
                out.erase( newline );
                return ReplyWait::Line;
            }
            if ( deadline && !ReadableBefore( fd, *deadline ) )
                return ReplyWait::TimedOut;

            const auto received = static_cast<std::ptrdiff_t>(
                 ::recv( Socket::Raw( fd ), buffer, static_cast<int>( sizeof( buffer ) ), 0 ) );
            if ( received > 0 )
            {
                out.append( buffer, static_cast<std::size_t>( received ) );
                continue;
            }
            if ( received < 0 && Socket::LastErrorIsInterrupted() )
                continue;

            // Closed with a partial line, or closed with nothing. Either way there is no reply, and
            // saying so beats printing half of one.
            return ReplyWait::Closed;
        }
    }

    /// The longest a reply is waited for, by operation; nullopt = until it comes (every other operation is
    /// answered within frames, its editor side bounded by the frame gate). import-scene does the whole import
    /// inside the request: a cold source runs Blender over every mesh and texture and the editor cooks each
    /// asset; an hour is the bound past which it is a hang, not an import.
    constexpr int kImportSceneReplyLimitSeconds = 3600;

    std::optional<int> ReplyLimitSeconds( const std::string& operation )
    {
        if ( operation == "import-scene" )
            return kImportSceneReplyLimitSeconds;
        return std::nullopt;
    }
} // namespace

namespace
{
    /// One `state quiescence` round trip: the reply's quiescence object, or nothing (said on stderr).
    std::optional<Common::Json::Object> AskQuiescence( const std::string& socketPath, double waitSeconds )
    {
        const Socket::Handle fd = Connect( socketPath, waitSeconds );
        if ( fd < 0 )
            return std::nullopt;
        std::string reply;
        const bool  got =
             SendAll( fd, std::string( R"({"id":1,"op":"state","sections":["quiescence"]})" ) + "\n" ) &&
             ReadLine( fd, reply, std::nullopt ) == ReplyWait::Line;
        Socket::Close( fd );
        if ( !got )
        {
            std::fprintf( stderr, "desertctl: wait-idle: the editor closed the connection without answering.\n" );
            return std::nullopt;
        }
        const auto parsed = Common::Json::Read<Common::Json::Object>( reply );
        if ( !parsed )
        {
            std::fprintf( stderr, "desertctl: wait-idle: the reply is not a JSON object: %s\n", reply.c_str() );
            return std::nullopt;
        }
        const auto quiescence = parsed.GetValue().get( "quiescence" );
        if ( !quiescence || !quiescence.value().to_object() )
        {
            std::fprintf( stderr, "desertctl: wait-idle: the state carries no quiescence: %s\n", reply.c_str() );
            return std::nullopt;
        }
        return quiescence.value().to_object().value();
    }

    std::string StringField( const Common::Json::Object& object, const char* key )
    {
        const auto field = object.get( key );
        if ( !field )
            return {};
        const auto text = field.value().to_string();
        return text ? text.value() : std::string();
    }

    /// `wait-idle <seconds>`: THE CLIENT POLLS (UE's Remote Control client polling an editor job it started). A
    /// background run answers its command at once ("started") so the editor stays responsive; this is the wait a
    /// script puts after it. Idle = the reply's quiescence.idle; each new background line is printed as progress.
    int WaitIdle( const std::string& socketPath, double waitSeconds, const std::vector<std::string>& rest )
    {
        const double budget = rest.size() == 2 ? std::strtod( rest[1].c_str(), nullptr ) : 0.0;
        if ( rest.size() != 2 || !( budget > 0.0 ) )
        {
            std::fprintf( stderr, "desertctl: wait-idle needs the most seconds to wait (> 0).\n" );
            return kNoEditor;
        }
        const auto  start = std::chrono::steady_clock::now();
        std::string lastProgress;
        for ( ;; )
        {
            const auto quiescence = AskQuiescence( socketPath, waitSeconds );
            if ( !quiescence )
                return kNoEditor;
            const double elapsed =
                 std::chrono::duration<double>( std::chrono::steady_clock::now() - start ).count();
            const std::string background = StringField( *quiescence, "background" );
            if ( !background.empty() && background != lastProgress )
                std::printf( "%s\n", std::format( "desertctl: {:.0f} s: {}", elapsed, background ).c_str() );
            std::fflush( stdout );
            lastProgress    = background;
            const auto idle = quiescence->get( "idle" );
            if ( idle && idle.value().to_bool() && idle.value().to_bool().value() )
            {
                std::printf( "%s\n", Common::Json::Write( Common::Json::Value( *quiescence ) ).c_str() );
                std::printf( "%s\n", std::format( "desertctl: idle after {:.0f} s", elapsed ).c_str() );
                return kOk;
            }
            if ( elapsed >= budget )
            {
                std::fprintf( stderr, "%s\n",
                              std::format( "desertctl: wait-idle: still busy after {:.0f} s: {}{}{}", elapsed,
                                           StringField( *quiescence, "outstanding" ),
                                           background.empty() ? "" : "; ", background )
                                   .c_str() );
                return kRefused;
            }
            std::this_thread::sleep_for( std::chrono::seconds( 1 ) );
        }
    }

    // ---- runtime-boot: the shipping host's boot, measured from a scenario (RUNTIME-BOOT-SHOW D20) ----

    /// How long a boot may take before it is refused: the cold boot's own threshold (120 s) with room for a Debug
    /// build and a cold driver cache, never an open-ended wait.
    constexpr int kRuntimeBootLimitSeconds = 600;

#if defined( _WIN32 )
    // The variable GameUserDirectory reads for the user directory on this platform (MachineSettings.cpp): pointed
    // at the run's folder, the Runtime's machine.json, pipeline cache and startup history are the run's own.
    constexpr wchar_t kUserDirVariable[]  = L"APPDATA";
    constexpr char    kExecutableSuffix[] = ".exe";
#else
    constexpr char kUserDirVariable[]  = "HOME"; // macOS: <HOME>/Library/Application Support
    constexpr char kExecutableSuffix[] = "";
#endif

    struct ChildRun
    {
        bool        TimedOut = false;
        int         ExitCode = 0;
        std::string Error; ///< non-empty: the child could not be started
    };

#if defined( _WIN32 )
    /// One argument quoted the way CommandLineToArgvW (and the CRT) splits it back.
    std::wstring QuotedArgument( const std::wstring& arg )
    {
        if ( !arg.empty() && arg.find_first_of( L" \t\n\v\"" ) == std::wstring::npos )
            return arg;
        std::wstring quoted      = L"\"";
        size_t       backslashes = 0;
        for ( const wchar_t c : arg )
        {
            if ( c == L'\\' )
            {
                ++backslashes;
                continue;
            }
            quoted.append( c == L'"' ? backslashes * 2 + 1 : backslashes, L'\\' );
            backslashes = 0;
            quoted.push_back( c );
        }
        quoted.append( backslashes * 2, L'\\' );
        quoted.push_back( L'"' );
        return quoted;
    }

    /// This process's environment with @p name set to @p value, sorted by name as CreateProcessW requires.
    std::wstring EnvironmentWith( const std::wstring& name, const std::wstring& value )
    {
        std::vector<std::wstring> entries;
        if ( wchar_t* block = GetEnvironmentStringsW() )
        {
            for ( const wchar_t* entry = block; *entry; entry += std::wcslen( entry ) + 1 )
            {
                const std::wstring text( entry );
                const bool         same =
                     text.size() > name.size() && text[name.size()] == L'=' &&
                     CompareStringOrdinal( text.c_str(), static_cast<int>( name.size() ), name.c_str(),
                                           static_cast<int>( name.size() ), TRUE ) == CSTR_EQUAL;
                if ( !same )
                    entries.push_back( text );
            }
            FreeEnvironmentStringsW( block );
        }
        entries.push_back( name + L"=" + value );
        std::sort( entries.begin(), entries.end(), []( const std::wstring& a, const std::wstring& b )
                   { return CompareStringOrdinal( a.c_str(), -1, b.c_str(), -1, TRUE ) == CSTR_LESS_THAN; } );
        std::wstring joined;
        for ( const auto& entry : entries )
        {
            joined += entry;
            joined.push_back( L'\0' );
        }
        joined.push_back( L'\0' );
        return joined;
    }
#endif

    /// Runs @p exe with @p args (paths and flags alike, as native strings, so no path is re-encoded) in @p cwd,
    /// with the user-directory variable pointed at @p userDir; waits at most @p limitSeconds, then ends THAT child
    /// by its own handle.
    ChildRun RunChild( const std::filesystem::path& exe, const std::vector<std::filesystem::path>& args,
                       const std::filesystem::path& cwd, const std::filesystem::path& userDir,
                       const int limitSeconds )
    {
        ChildRun run;
#if defined( _WIN32 )
        std::wstring commandLine = QuotedArgument( exe.wstring() );
        for ( const auto& arg : args )
            commandLine += L" " + QuotedArgument( arg.wstring() );
        std::wstring        environment = EnvironmentWith( kUserDirVariable, userDir.wstring() );
        STARTUPINFOW        startup{};
        PROCESS_INFORMATION process{};
        startup.cb = sizeof( startup );
        if ( !CreateProcessW( exe.c_str(), commandLine.data(), nullptr, nullptr, FALSE, CREATE_UNICODE_ENVIRONMENT,
                              environment.data(), cwd.c_str(), &startup, &process ) )
        {
            run.Error = std::format( "could not start {} (Windows error {})", exe.string(), GetLastError() );
            return run;
        }
        CloseHandle( process.hThread );
        if ( WaitForSingleObject( process.hProcess, static_cast<DWORD>( limitSeconds ) * 1000u ) == WAIT_TIMEOUT )
        {
            run.TimedOut = true;
            TerminateProcess( process.hProcess, 1 );
            WaitForSingleObject( process.hProcess, INFINITE );
        }
        DWORD code = 0;
        GetExitCodeProcess( process.hProcess, &code );
        run.ExitCode = static_cast<int>( code );
        CloseHandle( process.hProcess );
#else
        std::vector<std::string> argStore{ exe.string() };
        for ( const auto& arg : args )
            argStore.push_back( arg.string() );
        std::vector<char*> argPointers;
        for ( auto& arg : argStore )
            argPointers.push_back( arg.data() );
        argPointers.push_back( nullptr );
        const std::string        prefix = std::string( kUserDirVariable ) + "=";
        std::vector<std::string> envStore;
        for ( char** entry = environ; entry && *entry; ++entry )
            if ( !std::string_view( *entry ).starts_with( prefix ) )
                envStore.emplace_back( *entry );
        envStore.push_back( prefix + userDir.string() );
        std::vector<char*> envPointers;
        for ( auto& entry : envStore )
            envPointers.push_back( entry.data() );
        envPointers.push_back( nullptr );

        const pid_t pid = fork();
        if ( pid < 0 )
        {
            run.Error = std::format( "could not start {} (fork: {})", exe.string(), std::strerror( errno ) );
            return run;
        }
        if ( pid == 0 )
        {
            if ( chdir( cwd.c_str() ) != 0 )
                _exit( 127 );
            execve( argStore[0].c_str(), argPointers.data(), envPointers.data() );
            _exit( 127 );
        }
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds( limitSeconds );
        int        status   = 0;
        while ( waitpid( pid, &status, WNOHANG ) == 0 )
        {
            if ( std::chrono::steady_clock::now() >= deadline )
            {
                run.TimedOut = true;
                kill( pid, SIGKILL );
                waitpid( pid, &status, 0 );
                break;
            }
            std::this_thread::sleep_for( std::chrono::milliseconds( 100 ) );
        }
        run.ExitCode = WIFEXITED( status ) ? WEXITSTATUS( status ) : 128 + WTERMSIG( status );
#endif
        return run;
    }

    /// `runtime-boot <frame> <deproj> [--scene <path>] [--travel <scene>]`: A CLIENT OPERATION, the editor is not asked. Runtime is
    /// the binary beside this tool (build/Bin/<Config>/), the tree three levels above it; the frames and the
    /// report go to DESERT_SHOT_DIR under the step's frame name, where the scenario's `Тогда <frame>` and `Порог
    /// <frame> boot:<key>` find them.
    int RuntimeBoot( const std::vector<std::string>& rest )
    {
        // The optional flags after <deproj>, in any order, each once and with its value.
        std::string sceneArg;
        std::string travelArg;
        bool        shaped = rest.size() >= 3 && ( rest.size() - 3 ) % 2 == 0;
        for ( size_t i = 3; shaped && i + 1 < rest.size(); i += 2 )
        {
            if ( rest[i + 1].empty() )
                shaped = false;
            else if ( rest[i] == "--scene" && sceneArg.empty() )
                sceneArg = rest[i + 1];
            else if ( rest[i] == "--travel" && travelArg.empty() )
                travelArg = rest[i + 1];
            else
                shaped = false;
        }
        if ( !shaped || rest[1].empty() )
        {
            std::fprintf( stderr,
                          "desertctl: runtime-boot needs <frame> <deproj> [--scene <path>] [--travel <scene>].\n" );
            return kNoEditor;
        }
        const char* shotDir = std::getenv( "DESERT_SHOT_DIR" );
        if ( !shotDir || !*shotDir )
        {
            std::fprintf( stderr,
                          "desertctl: runtime-boot writes its frames into DESERT_SHOT_DIR, which is not set.\n" );
            return kNoEditor;
        }
        const std::filesystem::path out( shotDir );
        const std::filesystem::path toolDir  = Common::Utils::FileSystem::ExecutablePath().parent_path();
        const std::filesystem::path tree     = toolDir.parent_path().parent_path().parent_path();
        const auto                  fromTree = [&tree]( const std::string& text )
        {
            const std::filesystem::path path( text );
            return path.is_relative() ? tree / path : path;
        };
        const std::filesystem::path runtime = toolDir / ( std::string( "Runtime" ) + kExecutableSuffix );
        const std::filesystem::path project = fromTree( rest[2] );
        std::error_code             error;
        if ( !std::filesystem::is_regular_file( runtime, error ) )
        {
            std::fprintf( stderr, "desertctl: runtime-boot: no Runtime beside this tool: %s\n",
                          runtime.string().c_str() );
            return kRefused;
        }
        if ( !std::filesystem::is_regular_file( project, error ) )
        {
            std::fprintf( stderr, "desertctl: runtime-boot: no project %s\n", project.string().c_str() );
            return kRefused;
        }

        const std::string&          frame   = rest[1];
        const std::filesystem::path shot    = out / ( frame + ".png" );
        const std::filesystem::path loading = out / ( frame + "_loading.png" );
        const std::filesystem::path report  = out / ( frame + ".boot.txt" );
        // The travel's frames: RuntimeTravelRequest::LoadingShot names the second `<stem>_loading`.
        const std::filesystem::path travelShot    = out / ( frame + "_travel.png" );
        const std::filesystem::path travelLoading = out / ( frame + "_travel_loading.png" );
        // An earlier run's files must not pass for this one's: the scenario indexes a frame that is on disk.
        for ( const auto& stale : { shot, loading, report, travelShot, travelLoading } )
            std::filesystem::remove( stale, error );
        const std::filesystem::path userDir = out / "runtime-user";
        if ( std::filesystem::create_directories( userDir, error ); error )
        {
            std::fprintf( stderr, "desertctl: runtime-boot: could not create %s: %s\n", userDir.string().c_str(),
                          error.message().c_str() );
            return kRefused;
        }

        std::vector<std::filesystem::path> args{ "--project", project };
        if ( !sceneArg.empty() )
        {
            args.emplace_back( "--scene" );
            args.push_back( fromTree( sceneArg ) );
        }
        // The travel's target as the world's travel takes it (LevelTravel::Open resolves it in the game).
        if ( !travelArg.empty() )
            for ( auto&& arg : std::initializer_list<std::filesystem::path>{ "--travel", travelArg, "--travel-shot",
                                                                             travelShot } )
                args.push_back( arg );
        for ( auto&& arg : std::initializer_list<std::filesystem::path>{
                   "--shot", shot, "--shot-frames", "1", "--boot-shot", loading, "--boot-report", report } )
            args.push_back( arg );

        std::printf( "%s\n", std::format( "desertctl: runtime-boot: {} on {} (user directory {})",
                                          runtime.string(), project.string(), userDir.string() )
                                  .c_str() );
        std::fflush( stdout );
        const auto     start = std::chrono::steady_clock::now();
        const ChildRun run   = RunChild( runtime, args, toolDir, userDir, kRuntimeBootLimitSeconds );
        if ( !run.Error.empty() )
        {
            std::fprintf( stderr, "desertctl: runtime-boot: %s\n", run.Error.c_str() );
            return kRefused;
        }
        if ( run.TimedOut )
        {
            std::fprintf( stderr, "%s\n",
                          std::format( "runtime-boot: Runtime did not reach its first game frame in {} s",
                                       kRuntimeBootLimitSeconds )
                               .c_str() );
            return kRefused;
        }
        if ( run.ExitCode != 0 )
        {
            std::fprintf( stderr, "runtime-boot: Runtime exited with code %d (its log says why)\n", run.ExitCode );
            return kRefused;
        }
        std::ifstream file( report, std::ios::binary );
        if ( !file )
        {
            std::fprintf( stderr, "runtime-boot: Runtime exited 0 and wrote no boot report %s\n",
                          report.string().c_str() );
            return kRefused;
        }
        const std::string text( ( std::istreambuf_iterator<char>( file ) ), std::istreambuf_iterator<char>() );
        std::printf( "%s", text.c_str() );
        std::printf(
             "%s\n",
             std::format( "desertctl: runtime-boot: {} done in {:.1f} s", frame,
                          std::chrono::duration<double>( std::chrono::steady_clock::now() - start ).count() )
                  .c_str() );
        return kOk;
    }

    /// The owner's play as a measured series (GRASS-AA-PAR D3): Runtime with --shot-count / --shot-aa /
    /// --shot-hold / --shot-sway / --shot-step, its frames named the way a scenario's series metrics read them.
    int RuntimeBurst( const std::vector<std::string>& rest )
    {
        // The flags after <deproj>, in any order, each once and with its value; the Runtime refuses a bad value.
        const char* const kFlags[]   = { "--frames", "--at", "--scene", "--aa", "--hold", "--sway", "--step" };
        constexpr size_t  kFlagCount = sizeof( kFlags ) / sizeof( kFlags[0] );
        std::string       values[kFlagCount];
        bool shaped = rest.size() >= 3 && ( rest.size() - 3 ) % 2 == 0 && !rest[1].empty() && !rest[2].empty() &&
                      rest[1].find_first_of( "/\\" ) == std::string::npos;
        for ( size_t i = 3; shaped && i + 1 < rest.size(); i += 2 )
        {
            size_t slot = 0;
            while ( slot < kFlagCount && rest[i] != kFlags[slot] )
                ++slot;
            if ( slot == kFlagCount || rest[i + 1].empty() || !values[slot].empty() )
                shaped = false;
            else
                values[slot] = rest[i + 1];
        }
        // --frames is the series' length, which is what this operation checks at the end: never a default.
        uint32_t count = 0;
        for ( const char c : shaped ? values[0] : std::string() )
            count = ( c >= '0' && c <= '9' && count <= 100000 ) ? count * 10 + static_cast<uint32_t>( c - '0' )
                                                                : 100001;
        if ( !shaped || count == 0 || count > 100000 )
        {
            std::fprintf( stderr,
                          "desertctl: runtime-burst needs <series> <deproj> --frames <1..100000> [--at <F>] "
                          "[--scene <path>] [--aa <Method>] [--hold <key>,<F>] [--sway <pixels>,<frames>] "
                          "[--step <seconds>].\n" );
            return kNoEditor;
        }
        const char* shotDir = std::getenv( "DESERT_SHOT_DIR" );
        if ( !shotDir || !*shotDir )
        {
            std::fprintf( stderr,
                          "desertctl: runtime-burst writes its frames into DESERT_SHOT_DIR, which is not set.\n" );
            return kNoEditor;
        }
        const std::filesystem::path out( shotDir );
        const std::filesystem::path toolDir  = Common::Utils::FileSystem::ExecutablePath().parent_path();
        const std::filesystem::path tree     = toolDir.parent_path().parent_path().parent_path();
        const auto                  fromTree = [&tree]( const std::string& text )
        {
            const std::filesystem::path path( text );
            return path.is_relative() ? tree / path : path;
        };
        const std::filesystem::path runtime = toolDir / ( std::string( "Runtime" ) + kExecutableSuffix );
        const std::filesystem::path project = fromTree( rest[2] );
        std::error_code             error;
        if ( !std::filesystem::is_regular_file( runtime, error ) )
        {
            std::fprintf( stderr, "desertctl: runtime-burst: no Runtime beside this tool: %s\n",
                          runtime.string().c_str() );
            return kRefused;
        }
        if ( !std::filesystem::is_regular_file( project, error ) )
        {
            std::fprintf( stderr, "desertctl: runtime-burst: no project %s\n", project.string().c_str() );
            return kRefused;
        }

        // An earlier run's frames of this series must not pass for this one's: <series>_<digits>.png go first.
        const std::string& series = rest[1];
        std::vector<std::filesystem::path> stale;
        for ( std::filesystem::directory_iterator it( out, error ), end; !error && it != end; it.increment( error ) )
        {
            const std::string name = it->path().filename().string();
            const size_t      head = series.size() + 1;
            if ( name.size() > head + 4 && name.starts_with( series + "_" ) && name.ends_with( ".png" ) &&
                 name.substr( head, name.size() - head - 4 ).find_first_not_of( "0123456789" ) == std::string::npos )
                stale.push_back( it->path() );
        }
        for ( const std::filesystem::path& file : stale )
            std::filesystem::remove( file, error );
        const std::filesystem::path userDir = out / "runtime-burst-user";
        if ( std::filesystem::create_directories( userDir, error ); error )
        {
            std::fprintf( stderr, "desertctl: runtime-burst: could not create %s: %s\n", userDir.string().c_str(),
                          error.message().c_str() );
            return kRefused;
        }

        std::vector<std::filesystem::path> args{ "--project", project };
        if ( !values[2].empty() )
        {
            args.emplace_back( "--scene" );
            args.push_back( fromTree( values[2] ) );
        }
        for ( auto&& arg : std::initializer_list<std::filesystem::path>{ "--shot", out / ( series + ".png" ),
                                                                         "--shot-count", values[0] } )
            args.push_back( arg );
        const char* const kRuntimeFlags[] = {
             "", "--shot-frames", "", "--shot-aa", "--shot-hold", "--shot-sway", "--shot-step" };
        static_assert( sizeof( kRuntimeFlags ) / sizeof( kRuntimeFlags[0] ) == kFlagCount );
        for ( size_t slot = 1; slot < kFlagCount; ++slot )
            if ( *kRuntimeFlags[slot] != '\0' && !values[slot].empty() )
            {
                args.emplace_back( kRuntimeFlags[slot] );
                args.emplace_back( values[slot] );
            }

        std::printf( "%s\n", std::format( "desertctl: runtime-burst: {} x{} on {} (user directory {})", series,
                                          count, project.string(), userDir.string() )
                                  .c_str() );
        std::fflush( stdout );
        const ChildRun run = RunChild( runtime, args, toolDir, userDir, kRuntimeBootLimitSeconds );
        if ( !run.Error.empty() )
        {
            std::fprintf( stderr, "desertctl: runtime-burst: %s\n", run.Error.c_str() );
            return kRefused;
        }
        if ( run.TimedOut )
        {
            std::fprintf( stderr, "%s\n",
                          std::format( "runtime-burst: Runtime did not finish the series in {} s",
                                       kRuntimeBootLimitSeconds )
                               .c_str() );
            return kRefused;
        }
        if ( run.ExitCode != 0 )
        {
            std::fprintf( stderr, "runtime-burst: Runtime exited with code %d (its log says why)\n", run.ExitCode );
            return kRefused;
        }
        // The series is whole or it is refused: a metric over a gap would compare frames that are not neighbours.
        for ( uint32_t index = 0; index < count; ++index )
        {
            const std::filesystem::path frame = out / std::format( "{}_{}.png", series, index );
            if ( !std::filesystem::is_regular_file( frame, error ) )
            {
                std::fprintf( stderr, "runtime-burst: Runtime exited 0 and did not write %s\n",
                              frame.string().c_str() );
                return kRefused;
            }
        }
        std::printf( "%s\n", std::format( "desertctl: runtime-burst: {} x{} written", series, count ).c_str() );
        return kOk;
    }
} // namespace

static int RunTool( int argc, char** argv )
{
    std::string              socketPath;
    std::string              subject;
    double                   waitSeconds   = 0.0;
    bool                     expectRefusal = false;
    std::vector<std::string> rest;

    for ( int i = 1; i < argc; ++i )
    {
        const std::string arg = argv[i];
        if ( arg == "--socket" && i + 1 < argc )
        {
            socketPath = argv[++i];
        }
        else if ( arg == "--wait" && i + 1 < argc )
        {
            waitSeconds = std::strtod( argv[++i], nullptr );
        }
        else if ( arg == "--subject" && i + 1 < argc )
        {
            // PASSED THROUGH UNCHECKED, unlike the operation name below. The editor owns the closed set of
            // subjects and refuses an unknown one by name; a second list here would be the copy that falls
            // behind the day a third subject is added, and it would refuse a subject the editor supports.
            subject = argv[++i];
        }
        else if ( arg == "--expect-refusal" )
        {
            expectRefusal = true;
        }
        else if ( arg == "-h" || arg == "--help" )
        {
            Usage();
            return kOk;
        }
        else
        {
            rest.push_back( arg );
        }
    }

    // A client operation with no editor at all: needs no socket.
    if ( !rest.empty() && rest[0] == "runtime-boot" )
        return RuntimeBoot( rest );
    if ( !rest.empty() && rest[0] == "runtime-burst" )
        return RuntimeBurst( rest );

    if ( socketPath.empty() || rest.empty() )
    {
        Usage();
        return kNoEditor;
    }

    // Build the request. Every operation the editor knows is spelled here once; an operation this tool
    // does not know is REFUSED rather than sent, so a typo is caught at the client instead of coming back
    // as "that is not an operation this editor knows" one round trip later.
    const std::string& operation = rest[0];
    std::string        request;

    if ( operation == "wait-idle" )
        return WaitIdle( socketPath, waitSeconds, rest );

    if ( operation == "commands" )
    {
        request = R"({"id":1,"op":"commands"})";
    }
    else if ( operation == "nn-check" )
    {
        request = R"({"id":1,"op":"nn-check"})";
    }
    else if ( operation == "run" )
    {
        if ( rest.size() < 3 )
        {
            std::fprintf( stderr, "desertctl: run needs a group and a label. Ask 'commands' for the pairs.\n" );
            return kNoEditor;
        }
        request = R"({"id":1,"op":"run","group":")" + Escape( rest[1] ) + R"(","label":")" + Escape( rest[2] ) +
                  R"("})";
    }
    else if ( operation == "save-as" )
    {
        if ( rest.size() < 2 )
        {
            std::fprintf( stderr, "desertctl: save-as needs the scene's new name.\n" );
            return kNoEditor;
        }
        request = R"({"id":1,"op":"save-as","name":")" + Escape( rest[1] ) + R"("})";
    }
    else if ( operation == "migrate" )
    {
        if ( rest.size() != 3 )
        {
            std::fprintf( stderr, "desertctl: migrate needs <assetKey> <target.deproj>.\n" );
            return kNoEditor;
        }
        request = R"({"id":1,"op":"migrate","asset":")" + Escape( rest[1] ) + R"(","target":")" +
                  Escape( rest[2] ) + R"("})";
    }
    else if ( operation == "import-scene" )
    {
        if ( rest.size() != 3 && rest.size() != 4 )
        {
            std::fprintf( stderr, "desertctl: import-scene needs <source> <scene.desce> [<pawn.deprefab>].\n" );
            return kNoEditor;
        }
        request = R"({"id":1,"op":"import-scene","source":")" + Escape( rest[1] ) + R"(","scene":")" +
                  Escape( rest[2] ) + R"(")";
        if ( rest.size() == 4 )
            request += R"(,"pawn":")" + Escape( rest[3] ) + R"(")";
        request += "}";
    }
    else if ( operation == "add-component" )
    {
        if ( rest.size() != 3 )
        {
            std::fprintf( stderr, "desertctl: add-component needs <uuid> <Type>.\n" );
            return kNoEditor;
        }
        request = R"({"id":1,"op":"add-component","entity":")" + Escape( rest[1] ) + R"(","component":")" +
                  Escape( rest[2] ) + R"("})";
    }
    else if ( operation == "spawn" )
    {
        // spawn <asset> <x,y,z> [--id <uuid>] -- UE Remote Control's SpawnActor: the asset lands at the world
        // point (cm) as a new entity, through the viewport's own drop body (one undo step). The id is the
        // caller's, so a scenario can address the entity (set/select/add-component) without asking for it.
        std::string id;
        for ( auto it = rest.begin(); it != rest.end(); )
        {
            if ( *it == "--id" && std::next( it ) != rest.end() )
            {
                id = *std::next( it );
                it = rest.erase( it, std::next( it, 2 ) );
            }
            else
                ++it;
        }
        std::string point;
        if ( rest.size() != 3 || std::count( rest[2].begin(), rest[2].end(), ',' ) != 2 )
        {
            std::fprintf( stderr, "desertctl: spawn needs <asset> <x,y,z> [--id <uuid>] (a world point in cm).\n" );
            return kNoEditor;
        }
        if ( !NumberArray( rest[2], point ) )
            return kNoEditor;
        request = R"({"id":1,"op":"spawn","path":")" + Escape( rest[1] ) + R"(","value":)" + point +
                  ( id.empty() ? std::string() : R"(,"entity":")" + Escape( id ) + R"(")" ) + "}";
    }
    else if ( operation == "properties" && rest.size() == 2 )
    {
        request = R"({"id":1,"op":"properties")" + ReflectedSubjectFields( rest[1] ) + "}";
    }
    else if ( operation == "properties" )
    {
        request = R"({"id":1,"op":"properties")" + SubjectField( subject ) + "}";
    }
    else if ( operation == "set" && rest.size() == 4 )
    {
        // The reflected form: told apart from the numeric one by its arity (a subject before the name),
        // and its value goes as TEXT -- the editor parses it by the field's own type, so an asset id or
        // an enum name is not squeezed through a float array.
        request = R"({"id":1,"op":"set")" + ReflectedSubjectFields( rest[1] ) + R"(,"property":")" +
                  Escape( rest[2] ) + R"(","text":")" + Escape( rest[3] ) + R"("})";
    }
    else if ( operation == "set" )
    {
        if ( rest.size() < 3 )
        {
            std::fprintf( stderr,
                          "desertctl: set needs a property and a value. Ask 'properties' for the names and "
                          "how many numbers each one takes.\n" );
            return kNoEditor;
        }
        std::string value;
        if ( !NumberArray( rest[2], value ) )
            return kNoEditor;
        request = R"({"id":1,"op":"set","property":")" + Escape( rest[1] ) + R"(","value":)" + value +
                  SubjectField( subject ) + "}";
    }
    else if ( operation == "state" )
    {
        request = std::format( R"({{"id":1,"op":"state","sections":[{}]}})", QuotedList( rest, 1 ) );
    }
    else if ( operation == "shot-window" || operation == "shot-viewport" )
    {
        const bool hdr = rest.size() == 3 && rest[2] == "--hdr" && operation == "shot-viewport";
        if ( rest.size() < 2 || ( rest.size() > 2 && !hdr ) )
        {
            std::fprintf( stderr, "desertctl: %s needs a file to write%s.\n", operation.c_str(),
                          operation == "shot-viewport" ? " (and optionally --hdr)" : "" );
            return kNoEditor;
        }
        const char* op = ( operation == "shot-window" ) ? "shot.window" : "shot.viewport";
        request        = std::string( R"({"id":1,"op":")" ) + op + R"(","path":")" + Escape( rest[1] ) + R"(")" +
                  ( hdr ? R"(,"hdr":true})" : "}" );
    }
    else if ( operation == "drag" )
    {
        // drag <fromX,fromY> <toX,toY> [steps] [--shift] [--ctrl] [--alt] — image points of --subject.
        std::string modifiers;
        for ( auto it = rest.begin(); it != rest.end(); )
        {
            if ( *it == "--shift" || *it == "--ctrl" || *it == "--alt" )
            {
                modifiers += ( modifiers.empty() ? "" : "+" ) + it->substr( 2 );
                it = rest.erase( it );
            }
            else
                ++it;
        }
        std::string from;
        std::string to;
        if ( rest.size() < 3 || !NumberArray( rest[1], from ) || !NumberArray( rest[2], to ) )
        {
            std::fprintf( stderr, "desertctl: drag needs <fromX,fromY> <toX,toY> [steps] in image points (a "
                                  "shot-viewport frame's pixels).\n" );
            return kNoEditor;
        }
        const std::string steps = ( rest.size() > 3 ) ? rest[3] : "8";
        request = std::format( R"({{"id":1,"op":"drag","value":[{},{}],"steps":{},"modifiers":"{}"{}}})",
                               from.substr( 1, from.size() - 2 ), to.substr( 1, to.size() - 2 ), steps, modifiers,
                               SubjectField( subject ) );
    }
    else if ( operation == "input" )
    {
        std::string point = "[0,0]";
        if ( rest.size() < 4 || ( rest[3] != "-" && !NumberArray( rest[3], point ) ) )
        {
            std::fprintf( stderr, "desertctl: input <move|click|press|release|scroll|key|keydown|keyup|type|drop> "
                                  "<panel|-> <x,y|-> "
                                  "[key | path...]\n" );
            return kNoEditor;
        }
        const std::string panel = rest[2] == "-" ? std::string() : rest[2];
        const bool isKey = rest[1] == "key" || rest[1] == "keydown" || rest[1] == "keyup" || rest[1] == "type";
        const bool        isScroll = rest[1] == "scroll";
        const std::string key      = ( isKey || isScroll ) && rest.size() > 4 ? rest.back() : std::string();
        const std::string paths    = isKey || isScroll ? std::string() : QuotedList( rest, 4 );
        request =
             std::format( R"({{"id":1,"op":"input","kind":"{}","panel":"{}","value":{},"key":"{}","paths":[{}]}})",
                          Escape( rest[1] ), Escape( panel ), point, Escape( key ), paths );
    }
    else if ( operation == "lua" )
    {
        if ( rest.size() != 2 )
        {
            std::fprintf( stderr, "desertctl: lua needs one argument, the Luau chunk (quoted).\n" );
            return kNoEditor;
        }
        request = R"({"id":1,"op":"lua","code":")" + Escape( rest[1] ) + R"("})";
    }
    else if ( operation == "select" )
    {
        if ( rest.size() != 2 )
        {
            std::fprintf( stderr, "desertctl: select needs <entity UUID>.\n" );
            return kNoEditor;
        }
        request = R"({"id":1,"op":"select","entity":")" + Escape( rest[1] ) + R"("})";
    }
    else if ( operation == "advance" )
    {
        // One number: the editor answers once Play's simulated clock has moved on that far -- the scenario's
        // wait for a fall or a timer, without a sleep on this side.
        std::string seconds;
        if ( rest.size() != 2 || rest[1].find( ',' ) != std::string::npos )
        {
            std::fprintf( stderr, "desertctl: advance needs <seconds>.\n" );
            return kNoEditor;
        }
        if ( !NumberArray( rest[1], seconds ) )
            return kNoEditor;
        request = R"({"id":1,"op":"advance","value":)" + seconds + "}";
    }
    else if ( operation == "frames" )
    {
        // One whole number: the editor answers once that many frames have been presented -- a scenario's
        // wait for accumulation (a path tracer's samples, a denoiser's history) without a sleep or a click.
        // With --series: one burst of consecutive frames, each pose written by the editor (FrameBurst.hpp).
        if ( !FramesRequest( rest, request ) )
            return kNoEditor;
    }
    else if ( operation == "measure" )
    {
        if ( rest.size() != 2 || ( rest[1] != "on" && rest[1] != "off" ) )
        {
            std::fprintf( stderr, "desertctl: measure needs on or off.\n" );
            return kNoEditor;
        }
        request = R"({"id":1,"op":"measure","value":")" + rest[1] + R"("})";
    }
    else if ( operation == "profile-dump" )
    {
        if ( rest.size() != 1 )
        {
            std::fprintf( stderr, "desertctl: profile-dump takes no arguments.\n" );
            return kNoEditor;
        }
        request = R"({"id":1,"op":"profile-dump"})";
    }
    else if ( operation == "frame-log" )
    {
        // A named segment of the Play session's frame log (UE CSV profiler's named capture); the rows go to
        // editor.log, the reply only says the segment opened, closed or was summarised.
        const bool known = rest.size() >= 2 && ( rest[1] == "begin" || rest[1] == "end" || rest[1] == "summary" );
        if ( !known || rest.size() > 3 || ( rest[1] == "begin" && rest.size() != 3 ) )
        {
            std::fprintf( stderr, "desertctl: frame-log needs <begin|end|summary> [segment]; begin needs the "
                                  "segment.\n" );
            return kNoEditor;
        }
        request = R"({"id":1,"op":"frame-log","action":")" + Escape( rest[1] ) + "\"";
        if ( rest.size() == 3 )
            request += R"(,"segment":")" + Escape( rest[2] ) + "\"";
        request += "}";
    }
    else if ( operation == "lwc-probe" )
    {
        if ( rest.size() != 2 )
        {
            std::fprintf( stderr, "desertctl: lwc-probe needs <entity UUID>.\n" );
            return kNoEditor;
        }
        request = R"({"id":1,"op":"lwc-probe","entity":")" + Escape( rest[1] ) + R"("})";
    }
    else if ( operation == "quit" )
    {
        const std::string code = ( rest.size() > 1 ) ? rest[1] : "0";
        request                = R"({"id":1,"op":"quit","code":)" + code + "}";
    }
    else
    {
        std::fprintf( stderr, "desertctl: '%s' is not an operation.\n\n", operation.c_str() );
        Usage();
        return kNoEditor;
    }

    const Socket::Handle fd = Connect( socketPath, waitSeconds );
    if ( fd < 0 )
        return kNoEditor;

    if ( !SendAll( fd, request + "\n" ) )
    {
        std::fprintf( stderr, "desertctl: the editor closed the connection before the request went out.\n" );
        Socket::Close( fd );
        return kNoEditor;
    }

    const std::optional<int>                             replyLimit = ReplyLimitSeconds( operation );
    std::optional<std::chrono::steady_clock::time_point> deadline;
    if ( replyLimit )
        deadline = std::chrono::steady_clock::now() + std::chrono::seconds( *replyLimit );

    std::string     reply;
    const ReplyWait got = ReadLine( fd, reply, deadline );
    Socket::Close( fd );

    if ( got == ReplyWait::TimedOut )
    {
        std::fprintf( stderr, "desertctl: '%s' got no reply within %d s; the editor is still working on it, or hung.\n",
                      operation.c_str(), *replyLimit );
        return kNoEditor;
    }
    if ( got == ReplyWait::Closed )
    {
        std::fprintf( stderr,
                      "desertctl: the editor closed the connection without answering. It may have crashed, "
                      "or been closed while the request was in flight.\n" );
        return kNoEditor;
    }

    std::printf( "%s\n", reply.c_str() );

    // THE STATUS COMES FROM THE PARSED REPLY, not from a substring of it. A payload containing the text
    // "ok":true would fool a grep, and a script that trusted the grep would carry on past a refusal —
    // which is exactly the failure this whole channel is built to make impossible.
    const auto parsed = Common::Json::Read<Common::Json::Object>( reply );
    if ( !parsed )
    {
        std::fprintf( stderr, "desertctl: the editor's reply is not a JSON object: %s\n",
                      parsed.GetError().c_str() );
        return kNoEditor;
    }
    const Common::Json::Object& object = parsed.GetValue();

    const auto ok = object.get( "ok" );
    if ( !ok )
    {
        // A reply with no outcome is a defect in the editor's channel, not a refusal — and it must not be
        // reported as success, which is what a missing field would default to anywhere else.
        std::fprintf( stderr, "desertctl: the reply carries no outcome; that is a defect in the channel.\n" );
        return kNoEditor;
    }

    // An "ok" that is not a bool is the same channel defect as a missing one: reading it as false would call
    // a malformed reply a refusal, and a script would take it for the editor's decision.
    const auto succeeded = ok.value().to_bool();
    if ( !succeeded )
    {
        std::fprintf( stderr, "desertctl: the reply's \"ok\" is not a bool; that is a defect in the channel.\n" );
        return kNoEditor;
    }
    if ( succeeded.value() )
    {
        if ( !expectRefusal )
            return kOk;
        std::fprintf( stderr, "desertctl: expected a refusal, and the editor did it.\n" );
        return kRefused;
    }

    // Refused as expected: the reason goes to stdout and the run succeeds, so the scenario's log keeps it.
    std::FILE* const reasonTo = expectRefusal ? stdout : stderr;
    const char*      heading  = expectRefusal ? "refused as expected" : "refused";
    if ( const auto error = object.get( "error" ) )
    {
        if ( const auto reason = error.value().to_string() )
            std::fprintf( reasonTo, "desertctl: %s: %s\n", heading, reason.value().c_str() );
        else
            std::fprintf( reasonTo, "desertctl: %s, and the reply's \"error\" is not a string: %s\n", heading,
                          Common::Json::Write( error.value() ).c_str() );
    }
    else
        std::fprintf( reasonTo, "desertctl: %s without a reason in the reply.\n", heading );
    return expectRefusal ? kOk : kRefused;
}

// The entry point, one line. Anything this tool throws is named on stderr with the tool's own name
// instead of reaching std::terminate, which would print the exception's TYPE and nothing else — see
// Tools/Shared/ToolMain.hpp.
int main( int argc, char** argv )
{
    return Desert::Tools::RunMain( "DesertCtl", argc, argv, &RunTool );
}

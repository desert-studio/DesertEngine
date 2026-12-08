#pragma once

#include <Common/Core/ResultStr.hpp>
#include <Common/Core/FrameBurst.hpp>
#include <Common/Json/Document.hpp>
#include <Common/Json/Json.hpp>
#include <Editor/Core/TextList.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <format>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include <Common/Json/ReadWrite.hpp>

namespace Desert::Editor::Control
{
    /**
     * @brief THE WIRE. One JSON object per line in, one JSON object per line out.
     *
     * WHY A CHANNEL AT ALL, and why this file is the whole of its vocabulary. This editor already had a
     * control surface: eighteen command-line flags, four of them purely about driving the interface
     * (`--select`, `--open-panel`, `--open-menu`, `--preview-orbit`). Nobody designed it — each flag was
     * added by whichever developer needed a picture that week, because macOS refuses synthetic input to
     * this machine and a click is therefore not available. It grew by one flag per task and could only
     * ever grow that way, since a flag is read once at boot and a session is not a boot.
     *
     * This replaces that growth with a channel, and the four control flags are DELETED rather than kept
     * beside it: two ways to open a panel is the defect shape this codebase spends its days removing, and
     * the losing side is always the one nobody remembers to update.
     *
     * THE PARSE IS TOTAL, exactly as Editor/Core/CommandLine.hpp is for argv, and for the same reason
     * written out there at length: a request this parser does not understand is an ERROR NAMING ITSELF,
     * never a request that quietly did nothing. A client that mistyped an operation and got silence would
     * conclude the editor had done what it asked.
     *
     * NOTHING HERE TOUCHES A SOCKET, ImGui, THE RENDERER OR A GLOBAL. Bytes in, a request out; a response
     * in, bytes out. That is what makes the whole protocol assertable by a suite — and it has to be,
     * because EditorLayer.cpp is compiled by no suite at all (scripts/CI/UnreachedSources.sh) and a rule
     * written there is a rule nothing can show going red.
     */

    /**
     * @brief TWO CATEGORIES OF REQUEST, AND WHY THERE HAD TO BE A SECOND ONE.
     *
     * `commands`/`run` reach the COMMAND PALETTE: a dictionary of ACTIONS, each with a name. That is
     * everything a person does by choosing something.
     *
     * `properties`/`set` reach the FOCUSED DOCUMENT's own values. That is everything a person does by
     * DRAGGING something, and it does not fit in a dictionary of actions: a slider has no name, and giving
     * it one would mean a palette entry per value — "Set Albedo to 0.3", a hundred and seventy of them for
     * one material — which is an argument list pretending to be a vocabulary.
     *
     * THIS IS A SECOND CATEGORY, NOT A SECOND EXECUTION PATH, and the difference is the whole of the rule.
     * A `set` lands in the same setter the widget calls (MaterialEditorPanel::WriteParam), so there is one
     * route into the value and two ways to reach it — a mouse and a socket. What stays forbidden is a
     * second DISPATCH for palette commands: two lists of actions that must agree, one of which falls
     * behind. Nothing here is one; `properties` is derived from the document's own declaration, and for a
     * material that declaration is the shader's schema.
     */

    /// What a request asks for. Deliberately a closed set.
    enum class Op
    {
        Commands,     ///< list every command the palette offers this instant
        Run,          ///< run one of them, addressed by group + label
        Properties,   ///< list the properties the FOCUSED document exposes, with their current values
        Set,          ///< write one of them, addressed by name
        State,        ///< read the editor's state as JSON
        ShotWindow,   ///< capture the WHOLE editor, interface included (swapchain readback)
        ShotViewport, ///< capture the 3D viewport only, no interface (the scene's final image)
        Quit,         ///< end the session with an exit status
        Drag,         ///< press, move and release the mouse over a subject's image, through ImGui's input
        Input,
        SaveAs, ///< save the open scene under a NEW name, through File -> Save's one save path (UE "Save Current
                ///< Level As")
        AddComponent, ///< add a component to an entity through Details' Add Component (one undo step)
        Advance,      ///< answered once Play's simulated time has moved on by the asked seconds (no client sleep)
        Select,       ///< select one entity of the open (or played) scene, as an outliner click does
        NnCheck, ///< run the NN layer's fused MLP on the GPU against its CPU reference (the forced path, or every
                 ///< path)
        Frames,  ///< answered once the asked number of frames has been presented (UE automation's
                 ///< FWaitForFrames latent command; in or out of Play, no input sent, no client sleep)
        ProfileDump, ///< write the profiler's per-pass table (CPU/GPU ms per scope) to editor.log, the same
                     ///< ProfilerWindow::DumpProfilerToLog a headless --shot ends with (UE ProfileGPU)
        Lua, ///< run a Luau chunk in the open (or played) scene's world, as the editor's Lua console does
        Spawn, ///< place an asset (a mesh or a prefab) at a world point as a new entity, through the viewport's
               ///< own drop body (one undo step), under the UUID the caller names (UE Remote Control SpawnActor)
        FrameLog, ///< open, close or summarise a named segment of the Play session's frame log (UE CSV profiler's
                  ///< named capture): one [FrameLog] row per frame, flight = a frame stepped inside an `advance`
        LwcProbe, ///< log how far the float render and physics paths put an entity from its world position, mm
                  ///< ([LWC] line, Editor/Core/LwcProbe.hpp)
        Measure, ///< the measuring mode on/off: frozen per-frame sequences, the world and the camera step only on
                 ///< counted frames (`frames N`), GPU timing on, every viewport shot also writes its linear PFM
        Migrate, ///< migrate an asset of the open project and its dependency closure into another project
                 ///< (UE Asset Actions -> Migrate), through the Content Browser's one path (MigrateDialog.hpp)
        ImportScene, ///< import a whole source scene (a .blend) into the open project as assets and one .desce
                     ///< (UE Datasmith / USD stage import), through Import/SourceScene.hpp ImportSourceScene
    };

    /// Op::FrameLog — what the request does to the segment (FrameLogRecorder Begin / End / Summary).
    enum class FrameLogAction
    {
        Begin,
        End,
        Summary,
    };

    /**
     * @brief DOES THIS OPERATION NEED AN EDITOR THAT HAS FINISHED COMING UP?
     *
     * THE DEFECT THIS ANSWERS, with its numbers. `commands` used to be answered the instant it arrived,
     * from whatever the editor happened to hold at that moment — and the editor holds almost nothing for
     * the first twenty seconds of a session. Measured on this repository's own project: the palette's
     * `Open` group goes 0 -> 106 -> 130 as five separate startup stages fill the asset cache, and the
     * 106-entry answer — every material, not one of the twenty-four cloud assets — is a SUCCESSFUL reply
     * that stands for 3.3 seconds of every single boot. A client cannot tell it from a project that has no
     * cloud documents. §1.4: an empty (or half-empty) successful answer is a silent wrong answer.
     *
     * TWO OPERATIONS ARE DELIBERATELY EXEMPT, and the exemptions are the interesting half.
     *
     * `state` must answer THROUGHOUT the boot, because it is how readiness is OBSERVED: its `quiescence`
     * section names what is still outstanding, in the same words a refusal uses. Making it wait would be
     * blinding the one client that is watching the editor come up, and would turn readiness back into
     * something inferred from silence — which is exactly the property this whole change exists to remove.
     *
     * `quit` must answer because a boot that has WEDGED is the case where ending the session matters most.
     * An operation that could only be run by an editor that was already fine is no use to anybody.
     *
     * STATED IN THE TABLE AND NOT IN A `switch`, so it is impossible to add an operation without deciding.
     * The field has no default: `{ "thing", Op::Thing }` does not compile, and the next person is made to
     * answer the question rather than inherit somebody else's answer.
     */
    enum class RequiresReady
    {
        No,  ///< answered from whatever state the editor is in, including mid-boot
        Yes, ///< held until a presented frame proves the editor settled, or refused saying what is pending
    };

    /// One accepted operation. A table, for the same reason kCommandLineFlags is one: the message that
    /// lists the known operations is built FROM the set the parser accepts, so the two cannot drift.
    struct OpSpec
    {
        const char*   Name;
        Op            Operation;
        RequiresReady Readiness;
    };

    inline constexpr OpSpec kOps[] = {
         { "commands", Op::Commands, RequiresReady::Yes },
         { "run", Op::Run, RequiresReady::Yes },
         { "properties", Op::Properties, RequiresReady::Yes },
         { "set", Op::Set, RequiresReady::Yes },
         { "state", Op::State, RequiresReady::No },
         { "shot.window", Op::ShotWindow, RequiresReady::Yes },
         { "shot.viewport", Op::ShotViewport, RequiresReady::Yes },
         { "quit", Op::Quit, RequiresReady::No },
         { "drag", Op::Drag, RequiresReady::Yes },
         { "input", Op::Input, RequiresReady::Yes },
         { "save-as", Op::SaveAs, RequiresReady::Yes },
         { "add-component", Op::AddComponent, RequiresReady::Yes },
         { "advance", Op::Advance, RequiresReady::Yes },
         { "nn-check", Op::NnCheck, RequiresReady::Yes },
         { "frames", Op::Frames, RequiresReady::Yes },
         { "profile-dump", Op::ProfileDump, RequiresReady::Yes },
         { "select", Op::Select, RequiresReady::Yes },
         { "lua", Op::Lua, RequiresReady::Yes },
         { "spawn", Op::Spawn, RequiresReady::Yes },
         { "frame-log", Op::FrameLog, RequiresReady::Yes },
         { "lwc-probe", Op::LwcProbe, RequiresReady::Yes },
         { "measure", Op::Measure, RequiresReady::Yes },
         { "migrate", Op::Migrate, RequiresReady::Yes },
         { "import-scene", Op::ImportScene, RequiresReady::Yes },
    };

    /// The longest `advance`. Its reply waits behind the settle gate (ControlPipeline.hpp
    /// FrameGate::kSettleBudget, wall clock), which 2 s of simulated time sits far inside at any frame rate; the
    /// cap is the documented protocol limit (DesertCtl usage: 0 < seconds <= 2), and a longer wait is several
    /// `advance` steps.
    inline constexpr float kMaxAdvanceSeconds = 2.0f;

    /// The longest `frames`. Its reply waits behind the settle gate (ControlPipeline.hpp FrameGate::kSettleBudget,
    /// 10 minutes of wall clock: the wait's timeout, which refuses naming the pending frame count), and 3600
    /// frames sit inside it down to 6 frames a second; a longer wait is several `frames` steps.
    inline constexpr int kMaxWaitFrames = 3600;

    /// The most numbers one `set` carries: a curve's key list of 64 keys of a float4 (time + four values each,
    /// VFX-13) - the widest property a document offers. A number property still takes exactly its own count.
    inline constexpr std::size_t kMaxSetNumbers = std::size_t{ 64 } * 5;

    /// The table's answer for one operation. Yes for anything not in the table at all — an operation this
    /// build has never heard of is the last thing that should be run against a half-built editor.
    [[nodiscard]] constexpr bool NeedsReadyEditor( Op op ) noexcept
    {
        for ( const OpSpec& spec : kOps )
        {
            if ( spec.Operation == op )
                return spec.Readiness == RequiresReady::Yes;
        }
        return true;
    }

    /// TWO CAPTURES THAT NEVER SUBSTITUTE FOR EACH OTHER, and that is why they are two operations rather
    /// than one with a flag. `shot.window` reads the presented swapchain image and therefore contains the
    /// panels, the menus and the dialogs; `shot.viewport` reads the scene's own final image and contains
    /// none of them, because ImGui is recorded into the swapchain pass (VulkanImGuiLayer::End).
    ///
    /// Until this channel existed, only the second capture existed at all — so no picture ever taken by
    /// this engine held one pixel of its interface, and `--open-menu`'s promise that "a capture can show
    /// what is in it" was a promise its own capture path could not keep. A window shot that silently
    /// fell back to the viewport would be that same failure with a new name: a picture of the wrong
    /// subject, delivered under the name of the right one.
    [[nodiscard]] constexpr bool IsShot( Op op ) noexcept
    {
        return op == Op::ShotWindow || op == Op::ShotViewport;
    }

    /**
     * @brief WHOSE PROPERTIES `properties` AND `set` ARE ABOUT.
     *
     * A CLOSED SET OF TWO, and the second one is A6-1's. The category was written for the focused document
     * and that stays the default, so every client that predates this sends nothing and gets what it always
     * got. What it could not reach is the EDITOR'S OWN VIEW: placing the camera was wired to `--camera` /
     * `--look`, which are read only inside `shot.Active()`, so a developer who wanted the camera somewhere
     * and had no intention of taking a `--shot` had to launch with a fictitious `--shot --shot-frames
     * 1000000` to unlock it. The mandatory step of a proof was being done by the flag family this channel
     * replaced.
     *
     * A SUBJECT AND NOT AN OPERATION, because it is the same request: same census type, same refusals,
     * same JSON. Two operations would be two vocabularies for "read a value and write it back", and the
     * one nobody remembers falls behind — which is this codebase's most-paid-for defect shape.
     *
     * NOT A FREE STRING either. An unknown subject is refused NAMING the known ones, for the reason a
     * section is (ControlState.hpp): a subject quietly ignored would answer about the focused document
     * while the client believed it had addressed the viewport, and both answers look exactly alike.
     */
    enum class Subject
    {
        Document,  ///< the focused document's own values — the default, and what every older client means
        Viewport,  ///< the editor's view: where the camera is and which way it looks
        Modeling,  ///< the Modeling panel's dragged values (Core::kModelingStateRows)
        Selection, ///< the selected entity's transform (Core/Selection/SelectionTransformProperties.hpp)
        Entity,    ///< one entity's reflected components, addressed by 'entity' (its UUID); values as 'text'
        World,     ///< the open scene's SceneSettings (World Settings); values as 'text'
        Tool,      ///< the active editor mode's tool settings (Foliage: Panels/Foliage/FoliageToolProperties.hpp);
                   ///< 'text'
    };

    struct SubjectSpec
    {
        const char* Name;
        Subject     Which;
    };

    inline constexpr SubjectSpec kSubjects[] = {
         { "document", Subject::Document },   { "viewport", Subject::Viewport }, { "modeling", Subject::Modeling },
         { "selection", Subject::Selection }, { "entity", Subject::Entity },     { "world", Subject::World },
         { "tool", Subject::Tool },
    };

    [[nodiscard]] inline std::string KnownSubjectList()
    {
        return TextTemplates::JoinList( kSubjects, ", ", []( const SubjectSpec& spec ) { return spec.Name; } );
    }

    struct Request
    {
        /// Echoed in the response. A client that pipelines needs to know which answer is whose, and an id
        /// the client chose is the only thing that can tell it — the editor's own frame counter cannot.
        int64_t Id = 0;

        Op Operation = Op::Commands;

        /// Op::Run — the palette entry, addressed exactly as the palette shows it.
        std::string Group;
        std::string Label;

        /// Op::Properties / Op::Set / Op::Drag — whose values. REQUIRED in the request ('subject'); the parser
        /// refuses one that does not state it, so this initial value is never what an answer is about.
        Subject Whose = Subject::Document;

        /// Op::Set — the property of the subject, addressed by the name its declaration gives it
        /// (not by its label: two properties may display the same words).
        std::string Property;

        /// Subject::Entity — the entity's UUID, decimal. Op::Spawn — the UUID the new entity takes (empty: a
        /// fresh one, as a drop by mouse gets). Op::LwcProbe — the entity measured.
        std::string Entity;

        /// Op::FrameLog — begin, end or summary ('action'), and of which segment ('segment'; required for begin,
        /// optional for end and summary: absent = the open one / the last one begun).
        FrameLogAction LogAction = FrameLogAction::Begin;
        std::string    Segment;

        /// Op::Set on Subject::Entity / Subject::World — the value as text, parsed by the field's own type
        /// (Panels/PropertyEditor/ReflectedFieldText.hpp): a float array cannot carry an int64 asset id.
        std::string Text;

        /// Op::Set — the value, with as many components as the property takes. The COUNT is carried rather
        /// than padded to four: a float given three numbers is a client that meant a different property,
        /// and the document refuses it instead of writing something that looks accepted.
        std::vector<float> Value;

        /// Op::AddComponent — the component, by its Details name or its reflected type name.
        std::string Component;

        /// Op::Lua — the Luau chunk to run.
        std::string Code;

        /// Op::SaveAs — the scene's new name; the file is <scene dir>/<name with spaces as _>.desce.
        std::string SceneName;

        /// Op::Migrate — the asset, by its key under the open project's assets root
        /// ("Materials/FieldBarn/M_X.demat"), and the target project's .deproj: absolute, else relative to the
        /// engine directory, then to its parent (MigrateDialog.hpp ResolveMigrationTarget).
        std::string MigrateAsset;
        std::string MigrateTarget;

        /// Op::ImportScene — the source file (absolute, else relative to the open project's folder), the scene
        /// written, by its key under the assets root ("Scenes/X.desce"; the Content Browser's "Content/Scenes/
        /// X.desce" names the same key), and the prefab Play spawns, by its key the same way; an empty pawn writes
        /// the scene without one (SourceSceneBuildOptions::DefaultPawn).
        std::string ImportSource;
        std::string ImportScene;
        std::string ImportPawn;

        /// Op::ShotWindow / Op::ShotViewport — where the PNG goes. Op::Spawn — the asset placed, as the Content
        /// Browser names it (Content/... or a path under the project); Value holds the world point (x, y, z, cm).
        std::string Path;
        /// Op::ShotViewport — also write the scene's linear radiance (absolute, pre-exposure divided out) beside
        /// the PNG as <path without .png>.pfm. Optional field "hdr"; absent = false.
        bool Hdr = false;
        /// Op::Measure — "value": "on" (true) or "off" (false).
        bool MeasureOn = false;

        /// Op::State — which sections to include. Empty means all of them.
        std::vector<std::string> Sections;

        /// Op::Quit — the process exit status.
        int32_t ExitCode = 0;

        /// Op::Frames with a 'series' — the frame burst (Common/Core/FrameBurst.hpp: the fields, their bounds and
        /// what the editor does with them); Value[0] is then its pose count. Absent: the plain wait.
        std::optional<Common::FrameBurst> Burst;

        /// Op::Drag — how many frames the pointer takes from `from` to `to` (Value holds fromX, fromY,
        /// toX, toY in the subject's image pixels). Optional: absent = PointerDrag::kDefaultSteps, said there.
        std::optional<uint32_t> Steps;
        /// Op::Drag — modifier keys held for the whole drag, "shift+ctrl" spelling (ParseInputModifiers).
        /// Optional: absent or empty = none, a plain click.
        std::string DragModifiers;

        std::string              InputKind;
        std::string              Panel;
        std::string              Key;
        std::vector<std::string> Paths;
        /// Op::Input — the mouse button (0 left, 1 right, 2 middle). Optional: absent = left, said by the
        /// consumer (ControlService) rather than by a number written into the parse.
        std::optional<int32_t> Button;
    };

    /// The known operations, comma separated, for the message a rejected one gets. Built from the table
    /// so an operation added above appears here without anyone remembering to add it.
    [[nodiscard]] inline std::string KnownOpList()
    {
        return TextTemplates::JoinList( kOps, ", ", []( const OpSpec& spec ) { return spec.Name; } );
    }

    namespace ProtocolDetail
    {
        /// A string field, or empty when absent. Absent and empty-string are the same thing to every
        /// consumer here, so they are not distinguished — a client that omits `group` and a client that
        /// sends `"group": ""` have both failed to name a command, and get the same refusal.
        [[nodiscard]] inline std::string ReadString( const Common::Json::Node& fields, const char* key )
        {
            const auto field = fields.Find( key );
            if ( !field )
                return {};
            const auto text = field->AsString();
            return text ? text.GetValue() : std::string{};
        }

        /// An asset's key under the open project's assets root from either way a client names it: the key itself
        /// ("Scenes/X.desce") or the Content Browser's path ("Content/Scenes/X.desce"), whose first folder IS that
        /// root. The one spelling of that rule: import-scene's keys and Spawn's relative `path` both read through it.
        [[nodiscard]] inline std::string AssetKeyOf( std::string named )
        {
            for ( const std::string_view root : { std::string_view( "Content/" ), std::string_view( "Content\\" ) } )
                if ( std::string_view( named ).starts_with( root ) )
                    return named.substr( root.size() );
            return named;
        }

        /// An OPTIONAL integer field: nullopt when the request does not state it, a refusal naming the field
        /// when it states something that is not a number. There is no fallback here — the CONSUMER of an
        /// optional field says what its absence means (Request::Steps, Request::Button).
        ///
        /// BOTH SPELLINGS ARE ACCEPTED, and that is not defensive coding: reflect-cpp keeps a whole JSON
        /// number in the variant arm its text implies, so `7` arrives as an int64 and `7.0` as a double.
        /// Asking only for a double made every `"id": 7` read as absent — which meant every reply came back
        /// with id 0 and a client that pipelined could not match one answer to its question. Measured, not
        /// reasoned about: the round-trip test caught it on the first run.
        [[nodiscard]] inline Common::ResultStr<std::optional<int64_t>>
        ReadOptionalInt( const Common::Json::Node& fields, const char* key )
        {
            const auto field = fields.Find( key );
            if ( !field )
                return Common::MakeSuccess( std::optional<int64_t>{} );

            if ( const auto whole = field->AsInteger() )
                return Common::MakeSuccess( std::optional<int64_t>{ whole.GetValue() } );
            if ( const auto real = field->AsNumber() )
                return Common::MakeSuccess( std::optional<int64_t>{ static_cast<int64_t>( real.GetValue() ) } );
            return Common::MakeFormattedError<std::optional<int64_t>>( "'{}' is not a number.", key );
        }

        /// A REQUIRED integer field: refused by name when absent or not a number.
        [[nodiscard]] inline Common::ResultStr<int64_t> ReadRequiredInt( const Common::Json::Node& fields,
                                                                         const char* key, std::string_view op )
        {
            auto read = ReadOptionalInt( fields, key );
            if ( !read )
                return Common::MakeFormattedError<int64_t>( "'{}': {}", op, read.GetError() );
            const auto& stated = read.GetValue();
            if ( !stated.has_value() )
                return Common::MakeFormattedError<int64_t>(
                     "'{}' requires '{}' and the request does not state it.", op, key );
            return Common::MakeSuccess( int64_t{ *stated } );
        }

        /// An array-of-strings field, or empty. Anything in the array that is not a string is DROPPED
        /// rather than stringified: a section name is matched against a known set downstream, so a number
        /// here would be reported as an unknown section, which is a clearer message than a coerced "3".
        [[nodiscard]] inline std::vector<std::string> ReadStringArray( const Common::Json::Node& fields,
                                                                       const char*               key )
        {
            std::vector<std::string> values;
            const auto               field = fields.Find( key );
            if ( !field )
                return values;

            if ( field->GetKind() != Common::Json::Kind::Array )
                return values;

            field->ForEachElement(
                 [&values]( std::size_t, const Common::Json::Node& element )
                 {
                     if ( const auto text = element.AsString() )
                         values.push_back( text.GetValue() );
                 } );
            return values;
        }

        /// What a `value` field turned out to be. THREE outcomes and not two, because "absent" and
        /// "present but not numbers" are different mistakes and a client told the wrong one looks for the
        /// fault in the wrong place.
        enum class NumberArray
        {
            Absent,     ///< no `value` field at all
            NotNumbers, ///< there is one, but it is not an array of numbers
            Read        ///< read, into the out parameter (possibly empty)
        };

        /// An array-of-numbers field. BOTH SPELLINGS OF EVERY ELEMENT, for the reason ReadOptionalInt states at
        /// length: reflect-cpp keeps a number in the variant arm its text implies, so `[1, 0.5]` arrives
        /// as one int64 and one double. Reading only doubles made `[1,1,1]` — the commonest colour a
        /// person types — parse as nothing at all.
        ///
        /// A non-number ANYWHERE in the array fails the whole field rather than being skipped: dropping
        /// one element of `[1,"x",0]` would silently turn a three-component write into a two-component
        /// one, and the document would refuse it with a count the client never sent.
        [[nodiscard]] inline NumberArray ReadFloatArray( const Common::Json::Node& fields, const char* key,
                                                         std::vector<float>& out )
        {
            const auto field = fields.Find( key );
            if ( !field )
                return NumberArray::Absent;

            if ( field->GetKind() != Common::Json::Kind::Array )
                return NumberArray::NotNumbers;

            out.clear();
            bool allNumbers = true;
            field->ForEachElement(
                 [&]( std::size_t, const Common::Json::Node& element )
                 {
                     if ( !allNumbers )
                         return;
                     if ( const auto whole = element.AsInteger() )
                     {
                         out.push_back( static_cast<float>( whole.GetValue() ) );
                         return;
                     }
                     if ( const auto real = element.AsNumber() )
                     {
                         out.push_back( static_cast<float>( real.GetValue() ) );
                         return;
                     }
                     allNumbers = false;
                 } );

            if ( !allNumbers )
            {
                out.clear();
                return NumberArray::NotNumbers;
            }
            return NumberArray::Read;
        }
    } // namespace ProtocolDetail

    /**
     * @brief One line of JSON -> a request, or a NAMED failure.
     *
     * Every failure mode below used to be a silent no-op in the flag family this replaces:
     *   - text that is not a JSON object at all;
     *   - no `op` field;
     *   - an `op` this parser does not know;
     *   - `run` without a group or without a label;
     *   - a shot without a path to write to.
     */
    /// The 'input' kinds that name a key instead of a point: key (a tap), keydown (held), keyup, and type (the
    /// characters typed, carried in 'key' as UTF-8 text).
    [[nodiscard]] inline bool IsKeyInputKind( std::string_view kind )
    {
        return kind == "key" || kind == "keydown" || kind == "keyup" || kind == "type";
    }

    [[nodiscard]] inline Common::ResultStr<Request> ParseRequest( std::string_view line )
    {
        using namespace ProtocolDetail;

        const auto parsed = Common::Json::Parse( line );
        if ( !parsed )
        {
            return Common::MakeFormattedError<Request>( "the request is not JSON: {}", parsed.GetError() );
        }

        const Common::Json::Value& document = parsed.GetValue();
        const Common::Json::Node   fields   = Common::Json::Root( document );
        if ( fields.GetKind() != Common::Json::Kind::Object )
        {
            return Common::MakeError<Request>(
                 "the request is JSON but not an object; every request is a single object with an 'op' "
                 "field." );
        }

        const std::string opName = ReadString( fields, "op" );
        if ( opName.empty() )
        {
            return Common::MakeFormattedError<Request>(
                 "the request names no operation ('op' is missing or empty). Known operations: {}",
                 KnownOpList() );
        }

        const OpSpec* spec = nullptr;
        for ( const OpSpec& candidate : kOps )
        {
            if ( opName == candidate.Name )
            {
                spec = &candidate;
                break;
            }
        }

        if ( spec == nullptr )
        {
            return Common::MakeFormattedError<Request>(
                 "'{}' is not an operation this editor knows. An operation dropped in silence would look "
                 "exactly like an editor that ignored it. Known operations: {}",
                 opName, KnownOpList() );
        }

        // THE ID IS REQUIRED. It is the only thing a pipelining client matches an answer to its question by;
        // a request without one used to be answered as id 0, indistinguishable from another client's id 0.
        const auto id = ReadRequiredInt( fields, "id", opName );
        if ( !id )
            return Common::MakeError<Request>( id.GetError() );

        Request request;
        request.Id        = id.GetValue();
        request.Operation = spec->Operation;

        // THE SUBJECT, FOR THE TWO OPERATIONS THAT HAVE ONE. Parsed before the per-operation switch
        // because an unknown subject must be refused whatever else the request got right — a request that
        // named "viewpoint" and was answered about the focused document would be answered wrongly and
        // successfully, and the two replies are indistinguishable.
        if ( spec->Operation == Op::Properties || spec->Operation == Op::Set || spec->Operation == Op::Drag )
        {
            // REQUIRED: whose values an edit or a read is about is never guessed by the editor — "the focused
            // document" answered for a client that meant the viewport is a wrong answer that looks right.
            const std::string subjectName = ReadString( fields, "subject" );
            if ( subjectName.empty() )
                return Common::MakeFormattedError<Request>(
                     "'{}' requires 'subject' ({}) and the request does not state it.", opName,
                     KnownSubjectList() );
            {
                const SubjectSpec* subject = nullptr;
                for ( const SubjectSpec& candidate : kSubjects )
                {
                    if ( subjectName == candidate.Name )
                    {
                        subject = &candidate;
                        break;
                    }
                }

                if ( subject == nullptr )
                {
                    return Common::MakeFormattedError<Request>(
                         "'{}' is not something this editor has properties for. Known subjects: {}.", subjectName,
                         KnownSubjectList() );
                }
                request.Whose = subject->Which;
            }
            if ( request.Whose == Subject::Entity )
            {
                request.Entity = ReadString( fields, "entity" );
                if ( request.Entity.empty() )
                    return Common::MakeFormattedError<Request>(
                         "'{}' on subject 'entity' needs 'entity' (the entity's UUID).", opName );
            }
        }

        switch ( spec->Operation )
        {
            case Op::Run:
            {
                request.Group = ReadString( fields, "group" );
                request.Label = ReadString( fields, "label" );
                if ( request.Group.empty() || request.Label.empty() )
                {
                    return Common::MakeError<Request>(
                         "'run' addresses a palette entry by BOTH its group and its label, and one of them "
                         "is missing. Ask 'commands' for the pairs this editor offers right now." );
                }
                break;
            }
            case Op::Set:
            {
                request.Property = ReadString( fields, "property" );
                if ( request.Property.empty() )
                {
                    return Common::MakeError<Request>(
                         "'set' addresses a property of the focused document by name, and none was given. "
                         "Ask 'properties' for the ones it offers right now." );
                }

                if ( request.Whose == Subject::Entity || request.Whose == Subject::World ||
                     request.Whose == Subject::Tool )
                {
                    // A reflected field takes TEXT, parsed by its own type; absent is refused, "" is a value.
                    if ( !fields.Find( "text" ) )
                        return Common::MakeFormattedError<Request>(
                             "'set' on an entity or the world needs 'text' for '{}' (the value as the field "
                             "reads it: 7, true, Lux, 1,2,3).",
                             request.Property );
                    request.Text = ReadString( fields, "text" );
                    break;
                }

                switch ( ReadFloatArray( fields, "value", request.Value ) )
                {
                    case NumberArray::Absent:
                        return Common::MakeFormattedError<Request>(
                             "'set' needs a 'value' for '{}'. A write with nothing to write would come back "
                             "successful and change nothing.",
                             request.Property );
                    case NumberArray::NotNumbers:
                        return Common::MakeFormattedError<Request>(
                             "the 'value' for '{}' is not an array of numbers. Write it as one even for a "
                             "single component — [0.2] — so the COUNT is always part of the request; the "
                             "document checks it against the property's own shape.",
                             request.Property );
                    case NumberArray::Read:
                        break;
                }

                if ( request.Value.empty() )
                {
                    return Common::MakeFormattedError<Request>(
                         "the 'value' for '{}' is an empty array. No property takes nothing.", request.Property );
                }

                // The count is not checked against the property here and cannot be: this parser has never
                // heard of a shader schema. The DOCUMENT owns that check, because the document is what owns
                // the declaration — see ISubjectDocument::SetEditableProperty. What is refused here is
                // only what makes no sense for any property at all. The widest write is a curve's key list (a
                // VFX stack input's `.Keys`: per key its time then up to four values, VFX-13), so the bound is
                // kMaxSetNumbers, not four - every document refuses a count its own property does not take.
                if ( request.Value.size() > kMaxSetNumbers )
                {
                    return Common::MakeFormattedError<Request>(
                         "the 'value' for '{}' carries {} numbers. Nothing this channel can write is wider "
                         "than {} (a curve of {} keys of a float4).",
                         request.Property, request.Value.size(), kMaxSetNumbers, kMaxSetNumbers / 5 );
                }
                break;
            }

            case Op::SaveAs:
            {
                request.SceneName = ReadString( fields, "name" );
                if ( request.SceneName.empty() )
                {
                    return Common::MakeError<Request>(
                         "'save-as' needs the scene's new 'name'. A Save As with no name would be File -> Save "
                         "under another word." );
                }
                break;
            }
            case Op::Migrate:
            {
                request.MigrateAsset  = ReadString( fields, "asset" );
                request.MigrateTarget = ReadString( fields, "target" );
                if ( request.MigrateAsset.empty() || request.MigrateTarget.empty() )
                    return Common::MakeError<Request>(
                         "'migrate' needs 'asset' (its key under the open project's assets root) and 'target' (the "
                         "other project's .deproj)." );
                break;
            }
            case Op::ImportScene:
            {
                request.ImportSource = ReadString( fields, "source" );
                request.ImportScene  = AssetKeyOf( ReadString( fields, "scene" ) );
                request.ImportPawn   = AssetKeyOf( ReadString( fields, "pawn" ) );
                if ( request.ImportSource.empty() || request.ImportScene.empty() )
                    return Common::MakeError<Request>(
                         "'import-scene' needs 'source' (the scene file, absolute or relative to the open project) "
                         "and 'scene' (the .desce written, by its key under the assets root); 'pawn' is optional." );
                if ( !std::string_view( request.ImportScene ).ends_with( ".desce" ) )
                    return Common::MakeError<Request>( std::format(
                         "'import-scene' writes a scene: 'scene' must name a .desce, not '{}'.", request.ImportScene ) );
                if ( !request.ImportPawn.empty() && !std::string_view( request.ImportPawn ).ends_with( ".deprefab" ) )
                    return Common::MakeError<Request>( std::format(
                         "'import-scene': 'pawn' must name a .deprefab, not '{}'.", request.ImportPawn ) );
                break;
            }
            case Op::Lua:
            {
                request.Code = ReadString( fields, "code" );
                if ( request.Code.empty() )
                    return Common::MakeError<Request>( "'lua' needs 'code' (the Luau chunk to run)." );
                break;
            }
            case Op::FrameLog:
            {
                const std::string action = ReadString( fields, "action" );
                request.Segment          = ReadString( fields, "segment" );
                if ( action == "begin" )
                    request.LogAction = FrameLogAction::Begin;
                else if ( action == "end" )
                    request.LogAction = FrameLogAction::End;
                else if ( action == "summary" )
                    request.LogAction = FrameLogAction::Summary;
                else
                    return Common::MakeError<Request>(
                         "'frame-log' needs 'action': begin, end or summary, and 'segment' (its name) for begin." );
                if ( request.LogAction == FrameLogAction::Begin && request.Segment.empty() )
                    return Common::MakeError<Request>( "'frame-log' begin needs 'segment', the segment's name." );
                break;
            }
            case Op::LwcProbe:
            {
                request.Entity = ReadString( fields, "entity" );
                if ( request.Entity.empty() )
                    return Common::MakeError<Request>(
                         "'lwc-probe' needs 'entity' (the UUID of the entity measured, decimal)." );
                break;
            }
            case Op::Select:
            {
                request.Entity = ReadString( fields, "entity" );
                if ( request.Entity.empty() )
                    return Common::MakeError<Request>( "'select' needs 'entity' (the entity's UUID, decimal)." );
                break;
            }
            case Op::Spawn:
            {
                request.Path   = ReadString( fields, "path" );
                request.Entity = ReadString( fields, "entity" );
                if ( request.Path.empty() || ReadFloatArray( fields, "value", request.Value ) != NumberArray::Read ||
                     request.Value.size() != 3 )
                    return Common::MakeError<Request>(
                         "'spawn' needs 'path' (the asset) and 'value' as three numbers: the world point it lands "
                         "at, in centimetres. 'entity' (the new entity's UUID, decimal) is optional." );
                break;
            }
            case Op::AddComponent:
            {
                request.Entity    = ReadString( fields, "entity" );
                request.Component = ReadString( fields, "component" );
                if ( request.Entity.empty() || request.Component.empty() )
                    return Common::MakeError<Request>(
                         "'add-component' needs 'entity' (the UUID) and 'component' (its Details or type name)." );
                break;
            }
            case Op::ShotWindow:
            case Op::ShotViewport:
            {
                request.Path = ReadString( fields, "path" );
                if ( request.Path.empty() )
                {
                    return Common::MakeError<Request>(
                         "a shot needs a 'path' to write the PNG to. A capture with nowhere to go would "
                         "report success and leave no evidence." );
                }
                if ( const auto hdr = fields.Find( "hdr" ) )
                {
                    const auto flag = hdr->AsBool();
                    if ( !flag )
                        return Common::MakeError<Request>( "'hdr' is true or false." );
                    if ( flag.GetValue() && spec->Operation == Op::ShotWindow )
                        return Common::MakeError<Request>(
                             "'hdr' is the 3D view's linear radiance; shot.window holds the interface, use "
                             "shot.viewport." );
                    request.Hdr = flag.GetValue();
                }
                break;
            }
            case Op::Measure:
            {
                const std::string value = ReadString( fields, "value" );
                if ( value != "on" && value != "off" )
                    return Common::MakeError<Request>( "'measure' needs 'value' \"on\" or \"off\"." );
                request.MeasureOn = value == "on";
                break;
            }
            case Op::State:
                request.Sections = ReadStringArray( fields, "sections" );
                break;
            case Op::Advance:
            {
                if ( ReadFloatArray( fields, "value", request.Value ) != NumberArray::Read ||
                     request.Value.size() != 1 || !( request.Value[0] > 0.0f ) ||
                     request.Value[0] > kMaxAdvanceSeconds )
                {
                    return Common::MakeFormattedError<Request>(
                         "'advance' needs 'value' as one number: the seconds of Play's simulated time to wait "
                         "for, above 0 and at most {}.",
                         kMaxAdvanceSeconds );
                }
                break;
            }
            case Op::Frames:
            {
                using Burst              = Common::FrameBurst;
                const bool        series = fields.Find( Burst::kSeriesField ).has_value();
                const std::size_t most   = series ? Burst::kMaxPoses : static_cast<std::size_t>( kMaxWaitFrames );
                if ( ReadFloatArray( fields, "value", request.Value ) != NumberArray::Read ||
                     request.Value.size() != 1 || !( request.Value[0] >= 1.0f ) ||
                     request.Value[0] > static_cast<float>( most ) ||
                     request.Value[0] != static_cast<float>( static_cast<int>( request.Value[0] ) ) )
                {
                    if ( series )
                        return Common::MakeFormattedError<Request>(
                             "'frames' with 'series' needs 'value' as one whole number: the poses, from 1 to {}.",
                             most );
                    return Common::MakeFormattedError<Request>(
                         "'frames' needs 'value' as one whole number: the frames to wait for, from 1 to {}.", most );
                }
                if ( !series )
                {
                    if ( fields.Find( Burst::kHoldField ) || fields.Find( Burst::kWarmupField ) )
                        return Common::MakeError<Request>(
                             "'frames': 'hold' and 'warmup' belong to a frame burst, which needs 'series'." );
                    break;
                }
                Burst burst;
                burst.Series = ReadString( fields, std::string( Burst::kSeriesField ).c_str() );
                burst.Poses  = static_cast<uint32_t>( request.Value[0] );
                // An optional count: absent keeps the contract's default; a fraction is refused, never truncated;
                // a value outside uint32 is carried as one past every bound, so Invalid() refuses it rather than a
                // wrap or a clamp accepting it.
                const auto readCount = [&fields]( const std::string_view key, uint32_t& into ) -> std::string
                {
                    const auto field = fields.Find( key );
                    if ( !field )
                        return {};
                    int64_t stated = 0;
                    if ( const auto whole = field->AsInteger() )
                        stated = whole.GetValue();
                    else if ( const auto real = field->AsNumber() )
                    {
                        const double value = real.GetValue();
                        if ( value != std::floor( value ) )
                            return std::format( "'{}' is one whole number.", key );
                        stated = value < 0.0 ? -1
                                 : value > static_cast<double>( UINT32_MAX ) ? int64_t{ UINT32_MAX } + 1
                                                                            : static_cast<int64_t>( value );
                    }
                    else
                        return std::format( "'{}' is one whole number.", key );
                    into = ( stated < 0 || stated > int64_t{ UINT32_MAX } ) ? UINT32_MAX : static_cast<uint32_t>( stated );
                    return {};
                };
                if ( const std::string error = readCount( Burst::kHoldField, burst.Hold ); !error.empty() )
                    return Common::MakeFormattedError<Request>( "'frames': {}", error );
                if ( const std::string error = readCount( Burst::kWarmupField, burst.Warmup ); !error.empty() )
                    return Common::MakeFormattedError<Request>( "'frames': {}", error );
                if ( const std::string_view why = burst.Invalid(); !why.empty() )
                    return Common::MakeFormattedError<Request>( "'frames': {}", why );
                request.Burst = std::move( burst );
                break;
            }
            case Op::Quit:
            {
                const auto code = ReadRequiredInt( fields, "code", opName );
                if ( !code )
                    return Common::MakeError<Request>( code.GetError() );
                request.ExitCode = static_cast<int32_t>( code.GetValue() );
                break;
            }
            case Op::Drag:
            {
                if ( ReadFloatArray( fields, "value", request.Value ) != NumberArray::Read ||
                     request.Value.size() != 4 )
                {
                    return Common::MakeError<Request>(
                         "'drag' needs 'value' as four numbers [fromX, fromY, toX, toY] in the subject's "
                         "image pixels." );
                }
                if ( request.Whose != Subject::Document && request.Whose != Subject::Viewport )
                {
                    return Common::MakeError<Request>(
                         "'drag' aims at an image: subject 'document' (the focused document's view) or "
                         "'viewport' (the level viewport)." );
                }
                request.DragModifiers = ReadString( fields, "modifiers" );
                const auto steps      = ReadOptionalInt( fields, "steps" );
                if ( !steps )
                    return Common::MakeFormattedError<Request>( "'drag': {}", steps.GetError() );
                if ( const auto& stated = steps.GetValue() )
                {
                    if ( *stated < 1 || *stated > 240 )
                        return Common::MakeFormattedError<Request>( "'drag' takes 1..240 steps, not {}.",
                                                                    *stated );
                    request.Steps = static_cast<uint32_t>( *stated );
                }
                break;
            }
            case Op::Input:
            {
                request.InputKind    = ReadString( fields, "kind" );
                request.Panel        = ReadString( fields, "panel" );
                request.Key          = ReadString( fields, "key" );
                request.Paths        = ReadStringArray( fields, "paths" );
                const auto button    = ReadOptionalInt( fields, "button" );
                if ( !button )
                    return Common::MakeFormattedError<Request>( "'input': {}", button.GetError() );
                if ( const auto& stated = button.GetValue() )
                {
                    if ( *stated < 0 || *stated > 2 )
                        return Common::MakeFormattedError<Request>( "'input' presses button 0, 1 or 2, not {}.",
                                                                    *stated );
                    request.Button = static_cast<int32_t>( *stated );
                }
                if ( !IsKeyInputKind( request.InputKind ) )
                {
                    if ( ReadFloatArray( fields, "value", request.Value ) != NumberArray::Read ||
                         request.Value.size() != 2 )
                        return Common::MakeFormattedError<Request>(
                             "'input' of kind '{}' needs 'value' as two numbers [x, y]: points inside 'panel' "
                             "when one is named, else inside the editor window.",
                             request.InputKind );
                }
                else
                {
                    if ( request.Key.empty() )
                        return Common::MakeError<Request>(
                             R"('input' of kind 'key', 'keydown', 'keyup' or 'type' needs 'key', e.g. "T", "Ctrl+S" or the text to type.)" );
                    request.Value = { 0.0f, 0.0f };
                }
                break;
            }
            case Op::Commands:
            case Op::Properties:
            case Op::NnCheck:
            case Op::ProfileDump:
                break;
        }

        return Common::MakeSuccess( std::move( request ) );
    }

    /**
     * @brief What goes back. ALWAYS carries an outcome, and a refusal ALWAYS carries a reason.
     *
     * The two factories are the only way to build one, and that is the point: a default-constructed
     * response would be a silent failure — `ok` false with nothing said — which is precisely the shape
     * this project keeps finding and removing. Here the type cannot express it.
     */
    class Response
    {
    public:
        [[nodiscard]] static Response Success( int64_t id, Common::Json::Object payload = {} )
        {
            Response response;
            response.m_Id      = id;
            response.m_Ok      = true;
            response.m_Payload = std::move( payload );
            return response;
        }

        /// The reply to an operation whose whole answer is its success or its error.
        [[nodiscard]] static Response From( int64_t id, const Common::BoolResultStr& done )
        {
            return done ? Success( id ) : Failure( id, done.GetError() );
        }

        [[nodiscard]] static Response Failure( int64_t id, std::string reason )
        {
            Response response;
            response.m_Id = id;
            response.m_Ok = false;
            // A refusal with nothing said is the defect this class exists to prevent, so an empty reason
            // is not quietly accepted — it becomes a message that names the channel itself as the fault.
            // Loud and wrong beats silent and wrong: someone reads this and fixes the call site.
            response.m_Error = reason.empty()
                                    ? std::string( "a refusal was produced with no reason given; that is a "
                                                   "defect in the control channel, not in the request." )
                                    : std::move( reason );
            return response;
        }

        [[nodiscard]] int64_t Id() const noexcept
        {
            return m_Id;
        }
        [[nodiscard]] bool Ok() const noexcept
        {
            return m_Ok;
        }
        [[nodiscard]] const std::string& Error() const noexcept
        {
            return m_Error;
        }
        [[nodiscard]] const Common::Json::Object& Payload() const noexcept
        {
            return m_Payload;
        }

    private:
        Response() = default;

        int64_t              m_Id = 0;
        bool                 m_Ok = false;
        std::string          m_Error;
        Common::Json::Object m_Payload;
    };

    /// The three keys the outcome owns. A payload may not carry them, whatever it thinks it is doing.
    inline constexpr const char* kReservedResponseKeys[] = { "id", "ok", "error" };

    /**
     * @brief The response as ONE LINE of JSON.
     *
     * ONE LINE, because the framing is one message per line: a payload carrying a newline would split one
     * reply into two, and the second half would be read as the answer to the NEXT request.
     *
     * THE RESERVED KEYS ARE REBUILT, NOT OVERWRITTEN. Copying the payload and then assigning `ok` over it
     * is not enough, and the difference is the whole of a defect this had: a SUCCESS whose payload happens
     * to carry a key called `error` would keep it, and every client convention in existence reads an
     * `error` field as a failure. So the payload is filtered first and the outcome written into a clean
     * object — the three fields every reader depends on come from the response and from nowhere else.
     */
    [[nodiscard]] inline std::string FormatResponse( const Response& response )
    {
        Common::Json::Object object;

        for ( const auto& [key, value] : response.Payload() )
        {
            const bool reserved =
                 std::any_of( std::begin( kReservedResponseKeys ), std::end( kReservedResponseKeys ),
                              [&key]( const char* name ) { return key == name; } );
            if ( !reserved )
                object[key] = value;
        }

        // AN INTEGER, NOT A DOUBLE. reflect-cpp keeps a number in the variant arm its type implies, so a
        // double comes back out as `1.0` — and a client that matched its request id against the reply's
        // would have been comparing 1 with 1.0. The request side accepts both spellings (ReadOptionalInt); the
        // reply side emits the one the request used.
        object["id"] = Common::Json::Value( response.Id() );
        object["ok"] = Common::Json::Value( response.Ok() );
        if ( !response.Ok() )
            object["error"] = Common::Json::Value( response.Error() );

        std::string text = Common::Json::Write( Common::Json::Value( object ) );
        std::erase( text, '\n' );
        std::erase( text, '\r' );
        return text;
    }
} // namespace Desert::Editor::Control

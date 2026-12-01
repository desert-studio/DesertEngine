#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <stdexcept>
#include <optional>
#include <source_location>
#include <string>
#include <string_view>
#include <vector>

namespace Common::Constants
{
    namespace Path
    {
        // Layout (UE-like): engine/editor resources (Shaders, Fonts) live under the shared Resources/
        // tree of the ENGINE DIRECTORY (below); all USER CONTENT lives under the PROJECT's assets
        // root. As in UE there is NO content without a project: until a .deproj is opened every content
        // path is empty and asking for one (Dir, ProjectDir, FullPath of a relative path) is an error that
        // names the reader. Opening a .deproj calls SetProjectRoot() and derives every content path (and the
        // Cooked/ intermediate tree) inside the project folder. Engine resources are never remapped.
        //
        // This file used to hold each content path as its own mutable global, all seventeen rewritten
        // one assignment at a time by SetProjectRoot — seventeen chances to forget one, and nothing but
        // the order of calls keeping them consistent. Now the only stored state is the PROJECT ROOT
        // PAIR, and every directory is DERIVED from it through one census below: the relation
        // "path = root / relative part" holds for all of them at once, by construction, and a new
        // directory cannot exist outside the census because the census row is what brings it into being.
        //
        // What is deliberately NOT here: a configuration file. The owner asked whether these belong in
        // one, and the answer after counting is that there is nothing to put in it — the single real
        // per-project setting, the assets root name, already lives in the .deproj (ProjectFile
        // AssetsRoot), and the folder names below that root are the engine's layout, not a user's
        // choice. Turning them into fourteen .deproj fields nobody asked for would be dead settings.
        // REVISIT CONDITION: the day a project genuinely needs to rename or relocate one of these
        // folders, that folder's census row grows a .deproj override — not before.

        // --- Engine / editor resources (SHARED, never remapped by a project) ---
        //
        // THE ENGINE DIRECTORY (UE: FPaths::EngineDir) — the folder that holds `Resources/`: `Editor/` in a
        // checkout, the directory beside the binaries in a packaged drop. It is found ONCE at process start
        // from the executable's own position or `--engine-dir` (Desert::Project::ResolveEngineDir) and set
        // here with SetEngineDir; it is never read from the working directory and never from a config file
        // (the config would itself have to be found first). Every engine resource path below is DERIVED
        // from it, so once it is set they are all absolute and the process can stand in any directory.
        //
        // UNSET IS AN ERROR, NOT A SPELLING. Until SetEngineDir runs, every derived engine path is EMPTY and
        // EngineDir() / ShaderDir() / EngineContentDir() / ProjectDir() / FullPath() stop the process naming
        // the missing call — the old transitional state, in which the derived paths were the working-
        // directory-relative `Resources/Shaders/`, made an unset engine dir read whatever lay under the
        // current directory (and a Finder launch starts in `/`). Every entry point sets it first: the editor
        // (Sandbox.hpp), the tools (Tools/Shared/ToolEngineDir.hpp) and the runtime (its content root,
        // Runtime/Source/Main.cpp).
        namespace Detail
        {
            struct EngineResourcePaths
            {
                std::filesystem::path Resources;
                std::filesystem::path Shaders;
                std::filesystem::path Fonts;
                std::filesystem::path Icons;
                std::filesystem::path EngineContent;
                // Engine data tables the runtime reads at boot (Scalability.json: the quality groups' levels).
                std::filesystem::path Config;
            };

            // THE one place the engine's resource layout is spelled. Trailing separators are part of the
            // historical values (`Resources/Shaders/`) and consumers compare `generic_string()`s built on them.
            inline EngineResourcePaths DeriveEngineResources( const std::filesystem::path& engineDir )
            {
                if ( engineDir.empty() )
                    return {}; // unset: nothing to derive from (see UNSET IS AN ERROR above)
                const std::filesystem::path resources = engineDir / "Resources";
                return EngineResourcePaths{
                     resources / "",           resources / "Shaders" / "", resources / "Fonts" / "",
                     resources / "Icons" / "", resources / "Engine" / "",  resources / "Config" / "" };
            }

            // The engine directory and what derives from it: ONE copy for the process, in Constants.cpp, because
            // every module DLL reads it and a header-defined variable would give each DLL its own (BINT-STATE).
            struct EngineState
            {
                std::filesystem::path EngineDir;
                EngineResourcePaths   Paths = DeriveEngineResources( {} );
            };
            EngineState& Engine() noexcept;

            // Header-only and below the logger, so the refusal is spelled here: it aborts in every
            // configuration, like DESERT_VERIFY, because every answer after it would be a wrong path.
            // It names the READER — the call site that asked, not the getter and never the working directory.
            [[noreturn]] inline void EngineDirUnset( const char* getter, const std::source_location& reader )
            {
                std::fprintf( stderr,
                              "[Engine] %s was read at %s:%u (%s) before Common::Constants::Path::SetEngineDir. "
                              "The engine directory is set once at process start (editor: Sandbox.hpp, tools: "
                              "Tools/Shared/ToolEngineDir.hpp, runtime: Runtime/Source/Main.cpp); a reader "
                              "that runs earlier is the defect.\n",
                              getter, reader.file_name(), static_cast<unsigned>( reader.line() ),
                              reader.function_name() );
                std::fflush( stderr );
                std::abort();
            }
            inline const std::filesystem::path& Checked( const std::filesystem::path& path, const char* getter,
                                                         const std::source_location& reader )
            {
                if ( Engine().EngineDir.empty() )
                    EngineDirUnset( getter, reader );
                return path;
            }
        } // namespace Detail

        // Named views into the derived storage, exactly like the project census below: the reference is
        // stable across SetEngineDir, so tables holding `&SHADERDIR_PATH` follow it for free.
        inline const std::filesystem::path& RESOURCE_PATH  = Detail::Engine().Paths.Resources;
        inline const std::filesystem::path& SHADERDIR_PATH = Detail::Engine().Paths.Shaders;
        inline const std::filesystem::path& FONTS_PATH     = Detail::Engine().Paths.Fonts;
        // Built-in vector icons (.svg, imported into SDF at first use — see Runtime::IconService).
        inline const std::filesystem::path& ICONS_PATH = Detail::Engine().Paths.Icons;
        // Engine data tables the runtime reads at boot (Scalability.json: the quality groups' levels). Shipped
        // whole: a packaged game without its table could not resolve a single quality setting.
        inline const std::filesystem::path& CONFIG_PATH = Detail::Engine().Paths.Config;

        // The service's function spellings (UE: FPaths::EngineDir / EngineContentDir / ShaderWorkingDir).
        inline const std::filesystem::path&
        EngineDir( const std::source_location reader = std::source_location::current() ) noexcept
        {
            return Detail::Checked( Detail::Engine().EngineDir, "EngineDir()", reader );
        }
        inline const std::filesystem::path&
        ShaderDir( const std::source_location reader = std::source_location::current() ) noexcept
        {
            return Detail::Checked( Detail::Engine().Paths.Shaders, "ShaderDir()", reader );
        }
        inline const std::filesystem::path&
        EngineContentDir( const std::source_location reader = std::source_location::current() ) noexcept
        {
            return Detail::Checked( Detail::Engine().Paths.EngineContent, "EngineContentDir()", reader );
        }
        // True once SetEngineDir has run — for the few callers that must ask rather than read.
        inline bool HasEngineDir() noexcept
        {
            return !Detail::Engine().EngineDir.empty();
        }

        // --- The census of project-derived directories ---

        // Every directory that moves with the project, by name. A path that is not a row here cannot be
        // project content: Dir() takes this enum, the storage is sized by it, and the spec table below
        // is index-matched to it — adding a directory WITHOUT extending all three does not compile,
        // which is the point. (The old shape allowed an eighteenth variable that SetProjectRoot did not
        // know about; this shape cannot express one.)
        enum class ContentDir : std::size_t
        {
            Assets,
            Mesh,
            Material,
            Texture,
            Skybox,
            Scene,
            Prefab,
            Script,
            Collections,
            Localization,
            CloudNoise,
            CloudType,
            CloudVolume,
            CloudLayout,
            UITheme,
            ControlRig,
            ShaderGraph,
            AnimGraph,
            Retarget,
            FoliageType,
            LandscapeLayerInfo,
            Animation,
            LevelSequence,
            VFX,
            Fracture,
            WaterWaves,
            WaterLiquids,
            WorldParameters,
            Weather,
            Input,
            PhysicsAsset,
            LandscapeGrassType,
            // The project's own shader programs (UE's /Project shader mapping). The engine's programs stay
            // under SHADERDIR_PATH; this slot is the second root of ContentKind::Shader, never a second list.
            ProjectShader,
            Cooked,
            COUNT
        };

        inline constexpr std::size_t CONTENT_DIR_COUNT = static_cast<std::size_t>( ContentDir::COUNT );

        // The two roots a project-derived directory can hang off. Assets = <projectDir>/<assetsRoot from
        // the .deproj>; Cooked = <projectDir>/Cooked — generated intermediates, deliberately OUTSIDE the
        // assets tree so a content scan never offers a cooked twin as authorable content.
        enum class DirRoot : unsigned char
        {
            Assets,
            Cooked,
        };

        // The Cooked tree's own name under the project directory. One spelling, used by the derivation
        // and by the relation test; not a setting (see the refusal above).
        inline constexpr std::string_view COOKED_DIR_NAME = "Cooked";

        // The project's settings folder's own name under the project directory (UE: <Project>/Config).
        inline constexpr std::string_view PROJECT_CONFIG_DIR_NAME = "Config";

        struct ContentDirSpec
        {
            std::string_view Rel;  // relative part under the root; "" names the root itself
            DirRoot          Root; // which root the relative part is joined to
        };

        // Index-matched to ContentDir. The relative parts here are the ONE spelling of the project
        // layout — the engine reads through Dir()/the named views, and anything that scaffolds these
        // folders on disk must take its names from these rows rather than carry its own list.
        //
        // Clouds/ commentary, kept from the seventeen-variable era because the layout it explains is
        // unchanged: cloud noise volumes (`.dcnv`) get their own folder rather than Textures/ because a
        // volume is not a texture to this engine (no importer, no cooked twin, no 2D preview), and
        // mixing it into the texture scan would offer it in every texture slot. Types (`.decloudtype`),
        // sculpted volumes (`.dcmv`) and painted layouts (`.dclayout`) are SUBFOLDERS of Clouds/ because
        // the four are one body of content — an artist who opens Clouds/ should see every half of what
        // makes a sky — while each is scanned separately so no kind can be offered in another's slot.
        inline constexpr std::array<ContentDirSpec, CONTENT_DIR_COUNT> CONTENT_DIRS = { {
             /* Assets        */ { "", DirRoot::Assets },
             /* Mesh          */ { "Meshes/", DirRoot::Assets },
             /* Material      */ { "Materials/", DirRoot::Assets },
             /* Texture       */ { "Textures/", DirRoot::Assets },
             /* Skybox        */ { "Textures/HDR/", DirRoot::Assets },
             /* Scene         */ { "Scenes/", DirRoot::Assets },
             /* Prefab        */ { "Prefabs/", DirRoot::Assets },
             /* Script        */ { "Scripts/", DirRoot::Assets },
             /* Collections   */ { "Collections/", DirRoot::Assets },
             /* Localization  */ { "Localization/", DirRoot::Assets },
             /* CloudNoise    */ { "Clouds/", DirRoot::Assets },
             /* CloudType     */ { "Clouds/Types/", DirRoot::Assets },
             /* CloudVolume   */ { "Clouds/Volumes/", DirRoot::Assets },
             /* CloudLayout   */ { "Clouds/Layouts/", DirRoot::Assets },
             // UI themes (`.detheme`) get their own folder under UI/ rather than sitting loose in the
             // assets root: a theme is scanned separately so no other kind can be offered in a canvas's
             // theme slot, and UI/ is where the rest of the UI's own content will land.
             /* UITheme       */ { "UI/Themes/", DirRoot::Assets },
             // Control rigs (`.derig`) get their own folder for the theme's reason: a rig is scanned
             // separately so no other kind can be offered in an entity's rig slot, and nothing else is a
             // rig. Beside Animations/ rather than inside it because a rig is not a clip — it is the thing
             // a clip's control tracks are authored against.
             /* ControlRig    */ { "Rigs/", DirRoot::Assets },
             // Shader graphs (`.dgraph`) already lived in this folder before they were assets; the row
             // exists so the folder has ONE spelling. It was `ASSETS_PATH / "ShaderGraphs"` written inside
             // NodeGraphPanel.cpp, which is the shape this census was built to end — a directory named in
             // a panel is a directory the content scan and the packager do not know about.
             /* ShaderGraph   */ { "ShaderGraphs/", DirRoot::Assets },
             // Anim graphs (`.danimgraph`) get their own folder for the rig's reason: a graph is scanned
             // separately so no other kind can be offered in an entity's graph slot. Beside Rigs/ rather
             // than inside Animations/ because a graph is not a clip — it is what CHOOSES one.
             /* AnimGraph     */ { "AnimGraphs/", DirRoot::Assets },
             // Retargets (`.retarget`) get their own folder for the rig's reason: a retarget is scanned
             // separately so no other kind can be offered in an entity's retarget slot. Beside Rigs/
             // because it is the same kind of thing one level up — a `.derig` is a statement about one rig,
             // a `.retarget` is a statement about a PAIR of them.
             /* Retarget      */ { "Retargets/", DirRoot::Assets },
             // Foliage types (`.defoliage`) get their own folder for the retarget's reason: the paint
             // panel's type slot offers only what is scanned from here.
             /* FoliageType   */ { "Foliage/", DirRoot::Assets },
             // Landscape layer infos (`.delayerinfo`) get their own folder because UE keeps them beside the
             // landscape, and the panel's layer slot offers only what is scanned from here.
             /* LandscapeLayerInfo */ { "Landscape/Layers/", DirRoot::Assets },
             // Clips authored in the editor (the Sequencer's Save) land here. An IMPORTED clip stays beside its
             // source instead (CookPaths::SkinnedAsset); both are gathered from the assets root, so the folder
             // is where new work goes, not the only place a clip may be.
             /* Animation     */ { "Animations/", DirRoot::Assets },
             // The Cooked root is the ONLY row under DirRoot::Cooked: generated intermediates (font/icon caches,
             // the local registry) live there, and no content kind is rooted in it (AF8b moved the authored
             // skinned meshes, rigs and clips into the assets tree; PathCensus pins the relation).
             // Level sequences (`.dseq`, UE ULevelSequence) get their own folder for the anim graph's reason: a
             // sequence component's slot offers only what is scanned from here.
             /* LevelSequence */ { "Sequences/", DirRoot::Assets },
             // VFX systems (`.dfx`, UE UNiagaraSystem) get their own folder for the anim graph's reason: a VFX
             // component's slot offers only what is scanned from here.
             /* VFX           */ { "VFX/", DirRoot::Assets },
             // Baked fractures (`.dfrac`, UE fractured Geometry Collections) beside the meshes they cut.
             /* Fracture      */ { "Fractures/", DirRoot::Assets },
             // Water wave sets (`.dwaves`, UE UWaterWavesAsset) get their own folder for the anim graph's
             // reason: a water body's waves slot offers only what is scanned from here.
             /* WaterWaves    */ { "Water/Waves/", DirRoot::Assets },
             /* WaterLiquids  */ { "Liquids/", DirRoot::Assets },
             // World parameter collections (`.dworldparams`, UE UMaterialParameterCollection): the scene's
             // World Parameters slot offers only what is scanned from here.
             /* WorldParameters */ { "WorldParameters/", DirRoot::Assets },
             // Weather presets (`.dweatherpreset`, WTH-STATE): a weather zone's Preset slot offers what is scanned
             // here.
             /* Weather       */ { "Weather/", DirRoot::Assets },
             // Input actions and mapping contexts (`.deinputaction`, `.deinputcontext`, UE Enhanced Input).
             /* Input         */ { "Input/", DirRoot::Assets },
             // Physics assets (`.dephysasset`, UE UPhysicsAsset): the ragdoll bodies and joints of a skeleton.
             /* PhysicsAsset  */ { "PhysicsAssets/", DirRoot::Assets },
             // Landscape grass types (`.degrasstype`, UE ULandscapeGrassType) sit beside the layer infos that
             // name them, as UE keeps them.
             /* LandscapeGrassType */ { "Landscape/Grass/", DirRoot::Assets },
             // The project's own shader programs (`.shader`), UE AddShaderSourceDirectoryMapping("/Project").
             /* ProjectShader      */ { "Shaders/", DirRoot::Assets },
             /* Cooked        */ { "", DirRoot::Cooked },
        } };

        // --- Compile-time guards over the census (relations, not values — the Д27 pattern) ---

        namespace Detail
        {
            constexpr const ContentDirSpec& Spec( ContentDir d ) noexcept
            {
                return CONTENT_DIRS[static_cast<std::size_t>( d )];
            }

            constexpr bool EveryRelIsRelativeAndSlashTerminated() noexcept
            {
                for ( const auto& spec : CONTENT_DIRS )
                {
                    if ( !spec.Rel.empty() && ( spec.Rel.front() == '/' || spec.Rel.back() != '/' ) )
                        return false;
                }
                return true;
            }

            constexpr bool EachRootIsNamedExactlyOnce() noexcept
            {
                std::size_t assetsRoots = 0, cookedRoots = 0;
                for ( const auto& spec : CONTENT_DIRS )
                {
                    if ( spec.Rel.empty() )
                        ( spec.Root == DirRoot::Assets ? assetsRoots : cookedRoots ) += 1;
                }
                return assetsRoots == 1 && cookedRoots == 1;
            }
        } // namespace Detail

        static_assert( Detail::EveryRelIsRelativeAndSlashTerminated(),
                       "a census row must be a relative part ending in '/' (or \"\" for the root row) — an "
                       "absolute or unterminated part would silently change what root / rel concatenates to" );
        static_assert( Detail::EachRootIsNamedExactlyOnce(),
                       "exactly one census row must name each root itself (Rel == \"\"), or the roots have "
                       "no path of their own to read" );

        // The Clouds/ containment is a RELATION the comments used to merely describe: the three cloud
        // kinds live inside the noise volumes' folder so an artist sees one body of content. Moving one
        // out (or renaming Clouds/ in one row and not the others) keeps every line individually
        // plausible and stops compiling here.
        static_assert(
             Detail::Spec( ContentDir::CloudType ).Rel.starts_with( Detail::Spec( ContentDir::CloudNoise ).Rel ) &&
                  Detail::Spec( ContentDir::CloudVolume )
                       .Rel.starts_with( Detail::Spec( ContentDir::CloudNoise ).Rel ) &&
                  Detail::Spec( ContentDir::CloudLayout )
                       .Rel.starts_with( Detail::Spec( ContentDir::CloudNoise ).Rel ),
             "cloud types, sculpted volumes and painted layouts are one body of content and must "
             "stay inside the cloud noise volumes' folder" );

        // AUTHORED CONTENT NEVER LIVES UNDER COOKED (AF8b, UE: content is under Content/, a cook is an output):
        // the Cooked root names itself and nothing else, so no directory a content kind can be rooted at, or
        // an importer can write to, hangs off it. A MeshCooked-style row stops compiling here.
        static_assert(
             []
             {
                 std::size_t underCooked = 0;
                 for ( const auto& spec : CONTENT_DIRS )
                     underCooked += spec.Root == DirRoot::Cooked ? 1u : 0u;
                 return underCooked == 1;
             }(),
             "the Cooked root is for generated intermediates only: no census row other than the root itself may "
             "hang off it" );

        // --- The stored state and the derivation ---

        // The ONLY mutable state: where the project is, and what its assets root is called. Everything
        // else in this namespace is a pure function of these two.
        struct ProjectRootState
        {
            std::filesystem::path ProjectDir; // "" = no project open: no content exists
            std::filesystem::path AssetsRoot; // from the .deproj (ProjectFile AssetsRoot)
        };

        // THE ENGINE'S CONTENT MOUNT (UE: /Engine/Content, mounted in every project). ONLY the assets the engine
        // itself cannot run without — the built-in humanoid's Humanoid.skeleton among them — live in this
        // tree; the sample project's own content (scenes, clouds, samples under Projects/Desert/Content) is
        // project content and never reaches a user's project. The content scan walks this tree BESIDE the
        // project's assets root in every project (Content::ScanRootsOf is the one home of that
        // list). Engine-shared like SHADERDIR_PATH: never remapped by a project, derived from EngineDir(),
        // and under RESOURCE_PATH, so its keys are `engine:Engine/...` in every project.
        inline const std::filesystem::path& ENGINE_CONTENT_PATH = Detail::Engine().Paths.EngineContent;

        namespace Detail
        {
            // Derives every census row from the root pair. THE only writer of the storage below —
            // per-row assignment (the old shape, and the old defect surface) is not expressible.
            inline std::array<std::filesystem::path, CONTENT_DIR_COUNT> Derive( const ProjectRootState& state )
            {
                // No project, no content (UE): every row stays empty and the checked readers refuse.
                if ( state.ProjectDir.empty() )
                    return {};
                const std::filesystem::path& base   = state.ProjectDir;
                const std::filesystem::path  assets = ( base / state.AssetsRoot ).lexically_normal();
                const std::filesystem::path  cooked = ( base / COOKED_DIR_NAME ).lexically_normal();

                std::array<std::filesystem::path, CONTENT_DIR_COUNT> dirs;
                for ( std::size_t i = 0; i < CONTENT_DIR_COUNT; ++i )
                {
                    const ContentDirSpec& spec = CONTENT_DIRS[i];
                    const auto&           root = spec.Root == DirRoot::Assets ? assets : cooked;
                    dirs[i]                    = root / spec.Rel; // Rel "" yields the root with a trailing '/'
                }
                return dirs;
            }

            // The project roots and the census derived from them: ONE copy for the process, in Constants.cpp
            // (every module DLL reads them; BINT-STATE).
            struct ProjectState
            {
                ProjectRootState                                     ProjectRoot{};
                std::array<std::filesystem::path, CONTENT_DIR_COUNT> Dirs = Derive( ProjectRootState{} );

                // <projectDir>/Config: the project's settings tables (UE: FPaths::ProjectConfigDir) — the collision
                // channel/profile register among them. Not a census row: no content kind is scanned from it and it
                // hangs off the project folder, not the assets root. Assigned only by SetProjectRoot.
                std::filesystem::path ProjectConfig{};
            };
            ProjectState& Project() noexcept;

            // The storage slot behind a named view: binding a reference is not a read, so it is unchecked.
            inline const std::filesystem::path& Slot( ContentDir d ) noexcept
            {
                return Project().Dirs[static_cast<std::size_t>( d )];
            }

            // Content asked for while no project is open. Aborts like EngineDirUnset: every answer after
            // it would be an empty or invented path. Names the READER, the call site that asked.
            [[noreturn]] inline void NoProjectOpen( const char* getter, const std::source_location& reader )
            {
                std::fprintf( stderr,
                              "[Engine] %s was read at %s:%u (%s) while no project is open. Content exists only "
                              "inside a project (UE: no .uproject, no /Game): open a .deproj first "
                              "(--project <path>/<Name>.deproj), which calls Common::Constants::Path::"
                              "SetProjectRoot.\n",
                              getter, reader.file_name(), static_cast<unsigned>( reader.line() ),
                              reader.function_name() );
                std::fflush( stderr );
                std::abort();
            }
        } // namespace Detail

        // True once a project is open — for the few callers that must ask rather than read (UE:
        // FApp::HasProjectName).
        inline bool HasProject() noexcept
        {
            return !Detail::Project().ProjectRoot.ProjectDir.empty();
        }

        // Where a project-derived directory currently is. The reference stays valid across remaps (the
        // storage is stable; SetProjectRoot assigns into it), which is what lets long-lived tables hold
        // `const std::filesystem::path*` and follow a project switch for free. Without an open project there
        // is no content directory: the read stops the process naming the reader.
        inline const std::filesystem::path&
        Dir( ContentDir d, const std::source_location reader = std::source_location::current() ) noexcept
        {
            if ( !HasProject() )
                Detail::NoProjectOpen( "Path::Dir()", reader );
            return Detail::Project().Dirs[static_cast<std::size_t>( d )];
        }

        inline const ProjectRootState& CurrentProjectRoot() noexcept
        {
            return Detail::Project().ProjectRoot;
        }

        // THE INVERSE OF Derive(), read through ONE census row: given a path to a file that lies inside
        // Dir(d), the ROOT that row hangs off — i.e. what the derivation must have been handed for Dir(d)
        // to contain this file.
        //
        // WHY IT EXISTS. Four defects in one day were the same sentence: a path resolved from the process's
        // WORKING DIRECTORY rather than from the file being worked on. The migration tool wrote a scene's
        // new material into a second `Resources/Assets/` tree at whatever directory it was launched from,
        // leaving two differing files with one name under one relative path in two roots; before it, scene
        // material paths went to disk absolute, a committed `.tex` carried one machine's home directory,
        // and a thumbnail key named a checkout. The answer is the same every time and it is a RELATION, not
        // a patch at each site: derive the root from the FILE, never from where the process is standing.
        //
        // Derive() answers that forwards, from a root that must already be known; this answers it backwards
        // from a path that IS known. Both read the same census row, so a layout change reaches the two
        // directions in one edit and they cannot come to disagree — the reason this lives here rather than
        // in the one tool that needed it first, which would have spelled `Scenes/` a second time.
        //
        // LEXICAL, and deliberately so: it consults no disk, so a caller can ask about a file it is only
        // about to create, and the answer cannot change with what happens to exist. The LAST occurrence of
        // the row's components wins, so `<root>/Scenes/Levels/x.desce` resolves against the project's own
        // `Scenes/` and not against some `Scenes` further up a developer's home directory.
        //
        // An EMPTY path is a real answer and means "the root is the working directory" — it is what a
        // caller-relative spelling like `Scenes/x.desce` honestly implies, and joining onto it reproduces
        // that same caller-relative form rather than inventing an absolute one.
        //
        // std::nullopt in two cases, both of which are "no answer" rather than a guess: the path does not
        // lie under the row's relative part at all, and the two rows that name a root ITSELF (Rel == ""),
        // where a file somewhere inside a root says nothing about where that root begins.
        inline std::optional<std::filesystem::path> RootForContentPath( ContentDir                   d,
                                                                        const std::filesystem::path& contentPath )
        {
            const ContentDirSpec& spec = CONTENT_DIRS[static_cast<std::size_t>( d )];
            if ( spec.Rel.empty() )
                return std::nullopt;

            // A trailing separator makes the last component an empty string ("Scenes/" -> {"Scenes",""}),
            // and matching on it would match everywhere; "." carries no location at all.
            const auto Components = []( const std::filesystem::path& p )
            {
                std::vector<std::filesystem::path> parts;
                for ( const auto& part : p.lexically_normal() )
                {
                    if ( !part.empty() && part != "." )
                        parts.push_back( part );
                }
                return parts;
            };

            const std::vector<std::filesystem::path> rel = Components( std::filesystem::path( spec.Rel ) );
            const std::vector<std::filesystem::path> dir = Components( contentPath.parent_path() );
            if ( rel.empty() || dir.size() < rel.size() )
                return std::nullopt;

            std::size_t rootLength = dir.size() + 1; // > dir.size() means "no occurrence found"
            for ( std::size_t start = 0; start + rel.size() <= dir.size(); ++start )
            {
                if ( std::equal( rel.begin(), rel.end(), dir.begin() + static_cast<std::ptrdiff_t>( start ) ) )
                    rootLength = start;
            }
            if ( rootLength > dir.size() )
                return std::nullopt;

            std::filesystem::path root;
            for ( std::size_t i = 0; i < rootLength; ++i )
                root /= dir[i];
            return root;
        }

        // Points every content path at <projectDir>/<assetsRoot>/... and the cooked tree at
        // <projectDir>/Cooked/. Must be called BEFORE any subsystem reads the paths (the editor does it
        // while parsing --project, before the engine spins up). assetsRoot comes from the .deproj.
        inline void SetProjectRoot( const std::filesystem::path& projectDir,
                                    const std::filesystem::path& assetsRoot )
        {
            Detail::Project().ProjectRoot = ProjectRootState{ projectDir, assetsRoot };
            Detail::Project().Dirs        = Detail::Derive( Detail::Project().ProjectRoot );
            Detail::Project().ProjectConfig = projectDir.empty()
                                           ? std::filesystem::path{}
                                           : ( projectDir / PROJECT_CONFIG_DIR_NAME ).lexically_normal();
        }

        // Sets the engine directory (see the top of this namespace) and re-derives every path that hangs
        // off it — the engine resources. Project content does not hang off it (no project, no content). Called
        // once, at process start, with the absolute directory Desert::Project::ResolveEngineDir returned.
        inline void SetEngineDir( const std::filesystem::path& engineDir )
        {
            Detail::Engine().EngineDir = engineDir.lexically_normal();
            Detail::Engine().Paths     = Detail::DeriveEngineResources( Detail::Engine().EngineDir );
        }

        // The directory project content derives from: the open project's folder (UE: FPaths::ProjectDir).
        // No project open: the read stops the process naming the reader — there is no fallback folder.
        inline const std::filesystem::path&
        ProjectDir( const std::source_location reader = std::source_location::current() ) noexcept
        {
            if ( !HasProject() )
                Detail::NoProjectOpen( "ProjectDir()", reader );
            return Detail::Project().ProjectRoot.ProjectDir;
        }

        // A relative content path made absolute (UE: FPaths::ConvertRelativePathToFull): read off ProjectDir(),
        // NEVER off the process's working directory — the editor and the runtime may be started from any folder.
        // An absolute path is returned as given. A relative path while no project is open has nothing to be
        // relative to (no project, no content): the process STOPS here naming the path and the reader's
        // file:line, as ProjectDir() and Dir() do, rather than silently reading off the engine or the working
        // directory (UE: ConvertRelativePathToFull has no failure, so a read with nothing under it is a check).
        // It was a throw, which nothing caught: engine code neither throws nor catches.
        inline std::filesystem::path
        FullPath( const std::filesystem::path& path,
                  const std::source_location   reader = std::source_location::current() ) noexcept
        {
            if ( path.is_absolute() )
                return path.lexically_normal();
            const bool rooted = !Detail::Project().ProjectRoot.ProjectDir.empty() || !Detail::Engine().EngineDir.empty();
            // A path anchored at a root directory ("/tmp/x") names no project file. On Windows it has no drive, so
            // it takes the drive of the root it is read against (the project's, else the engine's) - never the
            // working directory's. Elsewhere the root name is empty and such a path is already absolute.
            if ( path.has_root_directory() )
            {
                if ( !rooted )
                    return path.lexically_normal();
                const std::filesystem::path& anchor = !Detail::Project().ProjectRoot.ProjectDir.empty()
                                                           ? Detail::Project().ProjectRoot.ProjectDir
                                                           : Detail::Engine().EngineDir;
                return ( anchor.root_name() / path ).lexically_normal();
            }
            if ( !HasProject() )
            {
                std::fprintf( stderr, "[Engine] Path::FullPath: '%s' is a relative content path.\n",
                              path.generic_string().c_str() );
                Detail::NoProjectOpen( "Path::FullPath()", reader );
            }
            const std::filesystem::path& projectDir = ProjectDir( reader );
            if ( !projectDir.is_absolute() )
            {
                std::fprintf( stderr,
                              "[Engine] Path::FullPath: '%s' is relative and the project directory '%s' is not "
                              "absolute (read at %s:%u); the project root was set from a relative path.\n",
                              path.generic_string().c_str(), projectDir.generic_string().c_str(),
                              reader.file_name(), static_cast<unsigned>( reader.line() ) );
                std::fflush( stderr );
                std::abort();
            }
            return ( projectDir / path ).lexically_normal();
        }

        // Closes the project: every content path is empty again and content reads refuse. Exists for tests,
        // which used to restore the globals one assignment at a time — the one write path this file no
        // longer offers.
        inline void ClearProject()
        {
            SetProjectRoot( {}, {} );
        }

        // --- Named views (the spellings the codebase reads) ---
        //
        // References into the derived storage, const so the census cannot be bypassed: the only way to
        // move one of these is to move the project root they are all derived from. Taking the ADDRESS of
        // a view is supported and survives remaps — AssetHandle's root table, the runtime scan roots and
        // the packager's tree census all do exactly that.
        inline const std::filesystem::path& ASSETS_PATH       = Detail::Slot( ContentDir::Assets );
        inline const std::filesystem::path& MESH_PATH         = Detail::Slot( ContentDir::Mesh );
        inline const std::filesystem::path& MATERIAL_PATH     = Detail::Slot( ContentDir::Material );
        inline const std::filesystem::path& TEXTUREDIR_PATH   = Detail::Slot( ContentDir::Texture );
        inline const std::filesystem::path& SKYBOX_PATH       = Detail::Slot( ContentDir::Skybox );
        inline const std::filesystem::path& SCENE_PATH        = Detail::Slot( ContentDir::Scene );
        inline const std::filesystem::path& PREFAB_PATH       = Detail::Slot( ContentDir::Prefab );
        inline const std::filesystem::path& SCRIPT_PATH       = Detail::Slot( ContentDir::Script );
        inline const std::filesystem::path& COLLECTIONS_PATH  = Detail::Slot( ContentDir::Collections );
        inline const std::filesystem::path& LOCALIZATION_PATH = Detail::Slot( ContentDir::Localization );
        inline const std::filesystem::path& CLOUD_NOISE_PATH  = Detail::Slot( ContentDir::CloudNoise );
        inline const std::filesystem::path& CLOUD_TYPE_PATH   = Detail::Slot( ContentDir::CloudType );
        inline const std::filesystem::path& CLOUD_VOLUME_PATH = Detail::Slot( ContentDir::CloudVolume );
        inline const std::filesystem::path& CLOUD_LAYOUT_PATH = Detail::Slot( ContentDir::CloudLayout );
        inline const std::filesystem::path& UI_THEME_PATH     = Detail::Slot( ContentDir::UITheme );
        inline const std::filesystem::path& CONTROL_RIG_PATH  = Detail::Slot( ContentDir::ControlRig );
        inline const std::filesystem::path& SHADER_GRAPH_PATH = Detail::Slot( ContentDir::ShaderGraph );
        inline const std::filesystem::path& ANIM_GRAPH_PATH   = Detail::Slot( ContentDir::AnimGraph );
        inline const std::filesystem::path& RETARGET_PATH     = Detail::Slot( ContentDir::Retarget );
        inline const std::filesystem::path& FOLIAGE_TYPE_PATH = Detail::Slot( ContentDir::FoliageType );
        inline const std::filesystem::path& LANDSCAPE_LAYER_INFO_PATH =
             Detail::Slot( ContentDir::LandscapeLayerInfo );
        inline const std::filesystem::path& ANIMATION_PATH      = Detail::Slot( ContentDir::Animation );
        inline const std::filesystem::path& LEVEL_SEQUENCE_PATH = Detail::Slot( ContentDir::LevelSequence );
        inline const std::filesystem::path& VFX_PATH            = Detail::Slot( ContentDir::VFX );
        inline const std::filesystem::path& FRACTURE_PATH       = Detail::Slot( ContentDir::Fracture );
        inline const std::filesystem::path& WATER_WAVES_PATH    = Detail::Slot( ContentDir::WaterWaves );
        inline const std::filesystem::path& WATER_LIQUIDS_PATH  = Detail::Slot( ContentDir::WaterLiquids );
        inline const std::filesystem::path& WORLD_PARAMETERS_PATH = Detail::Slot( ContentDir::WorldParameters );
        inline const std::filesystem::path& WEATHER_PATH          = Detail::Slot( ContentDir::Weather );
        inline const std::filesystem::path& INPUT_PATH          = Detail::Slot( ContentDir::Input );
        inline const std::filesystem::path& PHYSICS_ASSET_PATH  = Detail::Slot( ContentDir::PhysicsAsset );
        inline const std::filesystem::path& LANDSCAPE_GRASS_TYPE_PATH =
             Detail::Slot( ContentDir::LandscapeGrassType );
        inline const std::filesystem::path& PROJECT_SHADER_PATH = Detail::Slot( ContentDir::ProjectShader );
        inline const std::filesystem::path& COOKED_PATH         = Detail::Slot( ContentDir::Cooked );
        // Empty while no project is open (a read of an empty path finds nothing, the reader refuses by name).
        inline const std::filesystem::path& PROJECT_CONFIG_PATH = Detail::Project().ProjectConfig;
    } // namespace Path

    namespace Extensions
    {
        // `constexpr string_view` across the board, for the reason the two mesh extensions below state
        // at length: the compiler can then assert the relations. Extensions that had NO reader anywhere
        // (the three SPIRV_BINARY_EXTENSION_* spellings and MESH_SERIALIZBLE_EXTENSION — a name whose
        // own typo went unnoticed for years precisely because nothing read it) were deleted rather than
        // migrated; a constant without a reader is a trap, not documentation.
        constexpr std::string_view SCENE_EXTENSION    = ".desce";
        constexpr std::string_view MATERIAL_EXTENSION = ".demat";
        constexpr std::string_view PREFAB_EXTENSION   = ".deprefab";
        // st = STatic, sk = SKinned. These two were SWAPPED from the day they were written, and nothing
        // caught it because nothing read them: the boot scanner of the time carried its own literal arrays and was
        // right, so the cooker, the loaders and the tests all agreed with each other and disagreed with
        // this file in silence. The bug could only surface the moment someone trusted these names — i.e.
        // it was a trap armed for a future reader, not a defect anyone could observe.
        // The content-kind table now consumes these, so the two spellings are one value again.
        //
        // They are `constexpr string_view` and not `const std::string` so the agreement between the NAME
        // and the LETTERS can be asserted by the compiler below. A runtime test would only fail once
        // someone ran it; this cannot be compiled wrong, which is the right strength for a value whose
        // only failure mode is a human reading two similar spellings too quickly.
        constexpr std::string_view STATIC_MESH  = ".stmesh";
        constexpr std::string_view SKINNED_MESH = ".skmesh";

        // The relation, not the values: whatever these become, `st` must mean STatic and `sk` SKinned.
        // Swapping the two right-hand sides above keeps every individual line looking correct — that is
        // exactly how they were wrong in the first place — and stops compiling here.
        static_assert( STATIC_MESH.starts_with( ".st" ), "STATIC_MESH must be the .st* spelling" );
        static_assert( SKINNED_MESH.starts_with( ".sk" ), "SKINNED_MESH must be the .sk* spelling" );
        static_assert( STATIC_MESH != SKINNED_MESH, "the two mesh extensions must stay distinct" );

        // Every extension names a distinct format and reads as one to std::filesystem::path::extension().
        static_assert( SCENE_EXTENSION.starts_with( '.' ) && MATERIAL_EXTENSION.starts_with( '.' ) &&
                            PREFAB_EXTENSION.starts_with( '.' ) && STATIC_MESH.starts_with( '.' ) &&
                            SKINNED_MESH.starts_with( '.' ),
                       "an extension without its leading dot never matches path::extension()" );
        static_assert( SCENE_EXTENSION != MATERIAL_EXTENSION && SCENE_EXTENSION != PREFAB_EXTENSION &&
                            MATERIAL_EXTENSION != PREFAB_EXTENSION,
                       "two formats sharing one extension would make every by-extension scan ambiguous" );
    } // namespace Extensions
} // namespace Common::Constants

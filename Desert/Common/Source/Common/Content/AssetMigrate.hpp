#pragma once

#include <Common/Content/AssetGuid.hpp>
#include <Common/Core/ResultStr.hpp>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Common::Content
{
    // MIGRATION OF AN ASSET AND ITS DEPENDENCY CLOSURE INTO ANOTHER PROJECT (ASSET-MIGRATE; UE's Asset Actions ->
    // Migrate, IAssetTools::MigratePackages). The asset keeps its GUID: a migrated file is a byte copy at the same
    // assets-relative key, so its header, every GUID edge and every `assets:` path it states stay valid in the
    // target. `engine:` dependencies never travel (both projects mount the same engine root).
    //
    // THE CLOSURE is the header GUID graph (AssetHeader::Dependencies, every IAssetHeaderFormat) plus the
    // path-only edges a body states: a string value spelled `assets:<key>` that names a file under the source
    // assets root (a landscape tile `.dlht` has no header and is named only so), and a scene's companion folders
    // (SceneCompanionDirectoriesOf). A GUID edge is resolved by the source's GUID index (every file's header,
    // read once); a GUID that is no source asset is looked up under the engine root and, found, is an engine edge;
    // found nowhere, it is a `missing` row and the plan refuses.
    //
    // THE ONE FUNCTION every entry point calls (the content browser's «Migrate…», the control op `migrate`, the
    // headless `AssetClosure --migrate-to`): plan first, nothing written; execute only a plan with no refusal.
    // ALL OR NOTHING: a write that fails removes every file written before it, in reverse.
    //
    // Roots are explicit: nothing here reads Constants::Path or a registry singleton, so the editor (source =
    // the open project) and the headless tool (source = the --project argument) take the same path.

    struct MigrationRoots
    {
        std::filesystem::path SourceAssets; // <source project>/<AssetsRoot>
        std::filesystem::path TargetAssets; // <target project>/<AssetsRoot>
        std::filesystem::path EngineRoot;   // the root `engine:` keys are spelled under
    };

    enum class MigrationAction : uint8_t
    {
        // "The bytes the plan writes" below are the source bytes after every Rewrite spelling is applied; every
        // comparison with the target is made against them, so a second migrate after a rewrite is Identical.
        Copy,      // absent in the target: the bytes the plan writes, at TargetKey (== Key)
        Identical, // the target holds exactly the bytes the plan writes at TargetKey: nothing written
        Rewrite,   // the target holds this GUID with the same bytes at another key: not copied; TargetKey is that
                   // key, and every planned TEXT referrer's `assets:<Key>` spelling becomes `assets:<TargetKey>`
                   // (a binary envelope keeps its spelling: its GUID edge resolves first, FindByGuidReference)
        Refuse,    // see MigrationRefusal; one refused row refuses the whole plan
    };

    enum class MigrationRefusal : uint8_t
    {
        None,
        SameGuidOtherContent, // the target holds this GUID with different bytes (merge is out of scope)
        KeyTakenByOtherGuid,  // the target key exists and states another GUID (or none)
        UnresolvedDependency, // a GUID or `assets:` path the source cannot resolve (counted in `missing`)
        HeaderUnreadable,     // a format claims the file and its header is bad
        SameProject,          // source and target assets roots are one folder
    };

    struct PlannedFile
    {
        std::string      Key;       // assets-relative, generic separators: "Materials/FieldBarn/M_X.demat"
        std::string      TargetKey; // equal to Key except for Rewrite
        AssetGuid        Guid;      // null for a header-less file (a .dlht tile, a companion folder file)
        MigrationAction  Action  = MigrationAction::Copy;
        MigrationRefusal Refusal = MigrationRefusal::None;
        std::string      Reason; // the refusal in words, naming both paths; empty otherwise
        uint64_t         Bytes = 0;
    };

    struct MigrationPlan
    {
        MigrationRoots           Roots;
        std::string              RootKey; // the asset the user picked
        std::vector<PlannedFile> Files;   // the closure, RootKey first, then dependency order (leaves last)
        uint32_t                 EngineEdges = 0; // dependencies resolved under the engine root, not copied
        [[nodiscard]] bool       Refused() const;
    };

    struct MigrationReport
    {
        std::string RootKey;
        uint32_t    Closure      = 0; // files in the plan
        uint32_t    Written      = 0; // Copy rows, plus referrers rewritten
        uint32_t    Identical    = 0;
        uint32_t    Rewritten    = 0; // Rewrite rows
        uint32_t    Missing      = 0; // after the write: dependencies of a migrated file the target cannot resolve
        uint32_t    GuidMismatch = 0; // after the write: target header GUID != source header GUID
        uint64_t    Bytes        = 0; // bytes written
        std::vector<std::string> Refusals; // one line per refused row (empty when executed)
    };

    // The closure of `rootKey` (assets-relative) under `roots.SourceAssets`, each row classified against the
    // target. An EMPTY roots.TargetAssets is a closure-only plan (every row Copy, no target read) - what
    // Tools/AssetClosure prints and the packager copies. Reads headers and text bodies only; writes nothing. An error only for a root that is no file, an
    // assets root that is no folder, or SameProject; a per-file refusal is a row of the plan, not an error.
    [[nodiscard]] ResultStr<MigrationPlan> PlanMigration( const MigrationRoots& roots, std::string_view rootKey );

    // Writes a plan that has no refused row through FileSystem's atomic writer, then verifies the target: every
    // migrated file's header GUID equals the source's (GuidMismatch) and every GUID and `assets:` edge it states
    // resolves under TargetAssets or EngineRoot (Missing). Refuses a refused plan, naming its first refusal.
    [[nodiscard]] ResultStr<MigrationReport> ExecuteMigration( const MigrationPlan& plan );

    // The report for a refused plan (Refusals filled, nothing written) - what the dialog and the control op show.
    [[nodiscard]] MigrationReport ReportRefusedPlan( const MigrationPlan& plan );

    // The one log line every entry point prints, read by scripts/Dev/frames_metric.py `migrate:<field>:<n>`:
    // "[AssetMigrate] root=<key> closure=N written=W identical=I rewritten=R missing=M guid-mismatch=G bytes=B"
    // followed, for a refused plan, by " refused=<count> first=<reason>".
    inline constexpr std::string_view kMigrationLogTag = "[AssetMigrate]";
    [[nodiscard]] std::string FormatMigrationReportLine( const MigrationReport& report );

    // `<project>.deproj` -> its assets root: Common::Project::ReadProjectFile's AssetsRoot joined to the .deproj
    // folder (the one descriptor reader; the same join Tools/AssetClosure does today). Refuses a root that is no
    // folder, naming it.
    [[nodiscard]] ResultStr<std::filesystem::path> AssetsRootOfProject( const std::filesystem::path& deproj );
} // namespace Common::Content

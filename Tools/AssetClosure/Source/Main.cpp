// AssetClosure — what an asset needs to travel: to a package, or into another project.
//
//   AssetClosure <project.deproj> [--asset <assets-relative key> | --scene <project-relative .desce>]
//                [--migrate-to <target.deproj> [--dry-run]] [--out <list.txt>] [--engine-dir <dir>]
//
// THE CLOSURE is Common::Content::PlanMigration's: the header GUID graph of every asset format plus the
// path-only `assets:` edges a text body states and a scene's companion folders (AssetMigrate.hpp). It is
// the one closure the editor's «Migrate…», the control op `migrate` and this tool share, so what a
// package ships and what a migration copies cannot disagree. With no --asset the root is --scene, and
// with neither the project's DefaultScene.
//
// WITHOUT --migrate-to it is a closure-only plan (an empty target root: nothing read beyond the source,
// nothing written) and prints, one per line, the ASSETS-RELATIVE key of every file in the closure, the
// root first — to --out when given (what scripts/*/Package.* copy), else to stdout. WITH --migrate-to it
// plans against the target's assets root and executes the plan; --dry-run prints the classified plan
// instead of writing it.
//
// Every run ends with the one `[AssetMigrate]` report line (FormatMigrationReportLine) on stdout, so with
// no --out stdout is the key list followed by that line: a reader of the list stops at the line starting
// with `[AssetMigrate]` (no assets-relative key starts with '['), or passes --out. The exit
// code is 0 only when the plan has no refused row and, after a write, the target resolves every edge
// (missing = 0) and states every GUID it was given (guid-mismatch = 0).
//
// WHY THIS EXISTS. `scripts/*/Package.*` used to copy `Editor/Resources` whole — 133 MB, of which 129 MB
// was the sandbox project's authored content. A list of what to copy is exactly what must not be written
// down: content moves every week, and a list that has drifted fails in the direction where the package
// still builds, still starts, and shows an empty world. So the packagers ask the graph instead.
//
// It is a TOOL and not a mode of the editor because packaging happens in CI, on a machine with no
// display — the editor cannot boot there, and the plan does not need it to.

#include <ToolEngineDir.hpp>
#include <ToolMain.hpp>

#include <Common/Content/AssetMigrate.hpp>
#include <Common/Core/Constants.hpp>
#include <Common/Project/ProjectFormat.hpp>
#include <Common/Utilities/FileSystem.hpp>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>

namespace fs = std::filesystem;

namespace
{
    namespace Content = Common::Content;

    int Usage()
    {
        std::fprintf( stderr, "Usage:\n"
                              "  AssetClosure <project.deproj> [--asset <assets-relative key> | --scene "
                              "<project-relative .desce>]\n"
                              "               [--migrate-to <target.deproj> [--dry-run]] [--out <list.txt>]\n"
                              "               [--engine-dir <dir>]\n"
                              "\n"
                              "Prints the assets-relative key of every file the asset needs (header GUID\n"
                              "graph, `assets:` paths, scene companion folders), the asset first, one per\n"
                              "line. With --migrate-to, copies that closure into the target project's assets\n"
                              "root at the same keys (--dry-run: prints the plan, writes nothing). Ends with\n"
                              "one [AssetMigrate] report line on stdout, after the keys when no --out is\n"
                              "given. Exit 0 only with no refusal, missing = 0 and\n"
                              "guid-mismatch = 0.\n" );
        return 2;
    }

    int Fail( const std::string& what )
    {
        std::fprintf( stderr, "AssetClosure: %s\n", what.c_str() );
        return 1;
    }

    const char* ActionName( Content::MigrationAction action )
    {
        switch ( action )
        {
            case Content::MigrationAction::Copy:
                return "copy";
            case Content::MigrationAction::Identical:
                return "identical";
            case Content::MigrationAction::Rewrite:
                return "rewrite";
            case Content::MigrationAction::Refuse:
                return "refuse";
        }
        return "refuse";
    }

    // The root key: --asset as given, else the scene (--scene or DefaultScene) converted from the
    // descriptor's PROJECT-relative spelling to the plan's ASSETS-relative key. Converting here rather
    // than assuming the two coincide is the whole reason AssetsRoot is a field and not a constant.
    Common::ResultStr<std::string> RootKeyOf( const fs::path& projectPath, const fs::path& assetsRoot,
                                              const std::string& assetArg, const std::string& sceneArg )
    {
        if ( !assetArg.empty() )
            return Common::MakeSuccess( assetArg );

        std::string sceneProjectRel = sceneArg;
        if ( sceneProjectRel.empty() )
        {
            const auto json = Common::Utils::FileSystem::ReadFileContent( projectPath.string() );
            if ( !json )
                return Common::MakeError<std::string>( "cannot read " + projectPath.string() + ": " +
                                                       json.GetError() );
            const auto project = Common::Project::ReadProjectFile( json.GetValue() );
            if ( !project )
                return Common::MakeError<std::string>( projectPath.string() +
                                                       " is not a readable project: " + project.GetError() );
            sceneProjectRel = project.GetValue().DefaultScene;
        }
        if ( sceneProjectRel.empty() )
            return Common::MakeError<std::string>( projectPath.string() +
                                                   " declares no DefaultScene and neither --asset nor --scene "
                                                   "was given; there is nothing to close over" );

        std::error_code   ec;
        const fs::path    scenePath = ( projectPath.parent_path() / sceneProjectRel ).lexically_normal();
        const std::string sceneKey  = fs::relative( scenePath, assetsRoot, ec ).generic_string();
        if ( ec || sceneKey.empty() || sceneKey.rfind( "..", 0 ) == 0 )
            return Common::MakeError<std::string>( "scene \"" + sceneProjectRel + "\" resolves to " +
                                                   scenePath.string() + ", which is outside the assets root " +
                                                   assetsRoot.string() );
        return Common::MakeSuccess( sceneKey );
    }

    // THROUGH THE ATOMIC WRITE. The packagers read this file and copy exactly what it names, so a list
    // truncated at the last line ships a package that starts and shows nothing; a buffered stream tested
    // before its destructor flushed it would let that through.
    Common::BoolResultStr WriteKeys( const Content::MigrationPlan& plan, const std::string& outPath )
    {
        std::string body;
        for ( const auto& file : plan.Files )
            body += file.Key + "\n";

        if ( outPath.empty() )
        {
            std::fputs( body.c_str(), stdout );
            return Common::MakeSuccess( true );
        }
        const auto written = Common::Utils::FileSystem::WriteContentToFileAtomic( outPath, body );
        if ( !written )
            return Common::MakeError<bool>( "writing " + outPath + ": " + written.GetError() );
        return Common::MakeSuccess( true );
    }

    // A refused plan: every refusal named on stderr, the report line on stdout, exit 1 — and nothing
    // written, --out included: a partial list would ship a package without the asset that refused.
    int RefusePlan( const Content::MigrationPlan& plan )
    {
        const Content::MigrationReport report = Content::ReportRefusedPlan( plan );
        for ( const auto& refusal : report.Refusals )
            std::fprintf( stderr, "AssetClosure: refused: %s\n", refusal.c_str() );
        std::printf( "%s\n", Content::FormatMigrationReportLine( report ).c_str() );
        return 1;
    }
} // namespace

static int RunTool( int argc, char** argv )
{
    if ( argc < 2 )
        return Usage();

    const fs::path projectPath = fs::path( argv[1] ).lexically_normal();
    std::string    assetArg;
    std::string    sceneArg;
    std::string    migrateTo;
    std::string    outPath;
    std::string    engineDirOverride;
    bool           dryRun = false;

    for ( int i = 2; i < argc; ++i )
    {
        if ( std::strcmp( argv[i], "--asset" ) == 0 && i + 1 < argc )
            assetArg = argv[++i];
        else if ( std::strcmp( argv[i], "--scene" ) == 0 && i + 1 < argc )
            sceneArg = argv[++i];
        else if ( std::strcmp( argv[i], "--migrate-to" ) == 0 && i + 1 < argc )
            migrateTo = argv[++i];
        else if ( std::strcmp( argv[i], "--out" ) == 0 && i + 1 < argc )
            outPath = argv[++i];
        else if ( std::strcmp( argv[i], "--engine-dir" ) == 0 && i + 1 < argc )
            engineDirOverride = argv[++i];
        else if ( std::strcmp( argv[i], "--dry-run" ) == 0 )
            dryRun = true;
        else
            return Usage();
    }
    if ( !assetArg.empty() && !sceneArg.empty() )
        return Fail( "--asset and --scene both name a root; give one" );
    if ( dryRun && migrateTo.empty() )
        return Fail( "--dry-run needs --migrate-to: without a target nothing is written to begin with" );

    // `engine:` dependencies are counted, never copied, and resolved under the engine root both projects
    // mount — found from this executable the way the editor finds it (ToolEngineDir.hpp).
    if ( const std::string refused = Desert::Tools::SetEngineDirFromExecutable( engineDirOverride );
         !refused.empty() )
        return Fail( refused );

    const auto sourceAssets = Content::AssetsRootOfProject( projectPath );
    if ( !sourceAssets )
        return Fail( sourceAssets.GetError() );

    const auto rootKey = RootKeyOf( projectPath, sourceAssets.GetValue(), assetArg, sceneArg );
    if ( !rootKey )
        return Fail( rootKey.GetError() );

    Content::MigrationRoots roots;
    roots.SourceAssets = sourceAssets.GetValue();
    roots.EngineRoot   = Common::Constants::Path::RESOURCE_PATH;
    if ( !migrateTo.empty() )
    {
        const auto targetAssets = Content::AssetsRootOfProject( fs::path( migrateTo ).lexically_normal() );
        if ( !targetAssets )
            return Fail( targetAssets.GetError() );
        roots.TargetAssets = targetAssets.GetValue();
    }

    const auto planned = Content::PlanMigration( roots, rootKey.GetValue() );
    if ( !planned )
        return Fail( planned.GetError() );
    const Content::MigrationPlan& plan = planned.GetValue();
    if ( plan.Refused() )
        return RefusePlan( plan );

    uint64_t closureBytes = 0;
    for ( const auto& file : plan.Files )
        closureBytes += file.Bytes;

    if ( migrateTo.empty() || dryRun )
    {
        if ( dryRun )
        {
            // The classified plan, one row per file: what a real run would do, and to which key.
            for ( const auto& file : plan.Files )
            {
                const bool moved = file.TargetKey != file.Key;
                std::fprintf( stderr, "AssetClosure: %-9s %s%s%s (%llu B)\n", ActionName( file.Action ),
                              file.Key.c_str(), moved ? " -> " : "", moved ? file.TargetKey.c_str() : "",
                              static_cast<unsigned long long>( file.Bytes ) );
            }
        }
        if ( const auto keys = WriteKeys( plan, outPath ); !keys )
            return Fail( keys.GetError() );

        // Nothing written, so the report counts the closure and its classification and nothing else.
        Content::MigrationReport report;
        report.RootKey = plan.RootKey;
        report.Closure = static_cast<uint32_t>( plan.Files.size() );
        for ( const auto& file : plan.Files )
        {
            report.Identical += file.Action == Content::MigrationAction::Identical ? 1u : 0u;
            report.Rewritten += file.Action == Content::MigrationAction::Rewrite ? 1u : 0u;
        }
        std::printf( "%s\n", Content::FormatMigrationReportLine( report ).c_str() );
        std::fprintf( stderr,
                      "AssetClosure: %zu files, %llu bytes reachable from %s (%u engine edges, not copied)\n",
                      plan.Files.size(), static_cast<unsigned long long>( closureBytes ), plan.RootKey.c_str(),
                      plan.EngineEdges );
        return 0;
    }

    const auto executed = Content::ExecuteMigration( plan );
    if ( !executed )
        return Fail( executed.GetError() );
    const Content::MigrationReport& report = executed.GetValue();

    if ( !outPath.empty() )
    {
        if ( const auto keys = WriteKeys( plan, outPath ); !keys )
            return Fail( keys.GetError() );
    }

    std::printf( "%s\n", Content::FormatMigrationReportLine( report ).c_str() );
    if ( report.Missing != 0 || report.GuidMismatch != 0 || !report.Refusals.empty() )
        return Fail( "the target " + roots.TargetAssets.string() +
                     " does not resolve what was migrated: missing=" + std::to_string( report.Missing ) +
                     " guid-mismatch=" + std::to_string( report.GuidMismatch ) );
    return 0;
}

// The entry point, one line. Anything this tool throws is named on stderr with the tool's own name
// instead of reaching std::terminate, which would print the exception's TYPE and nothing else — see
// Tools/Shared/ToolMain.hpp.
int main( int argc, char** argv )
{
    return Desert::Tools::RunMain( "AssetClosure", argc, argv, &RunTool );
}

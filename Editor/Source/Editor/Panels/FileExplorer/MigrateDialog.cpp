#include "MigrateDialog.hpp"

#include <Editor/Panels/WorldPartition/EditorLoadedRegions.hpp>
#include <Editor/Platform/DesktopPlatform.hpp>
#include <Common/Core/Constants.hpp>
#include <Common/Core/Logger.hpp>
#include <Projects/ProjectContext.hpp>

#include <ImGui/imgui.h>

#include <algorithm>
#include <cstdint>
#include <format>
#include <set>
#include <system_error>

namespace Desert::Editor
{
    namespace
    {
        using Common::Content::MigrationAction;
        using Common::Content::MigrationPlan;
        using Common::Content::MigrationRefusal;

        constexpr double kBytesPerMB = 1024.0 * 1024.0;

        // The two folders a relative target spelling is read against, in order (ResolveMigrationTarget).
        std::array<std::filesystem::path, 2> TargetBases()
        {
            const std::filesystem::path engine = Common::Constants::Path::EngineDir().lexically_normal();
            const std::filesystem::path dir    = engine.has_filename() ? engine : engine.parent_path();
            return { dir, dir.parent_path() };
        }

        // The non-throwing spelling (no exceptions in the editor's paths): an unreadable entry is simply no file.
        bool IsFile( const std::filesystem::path& path )
        {
            std::error_code ec;
            return std::filesystem::is_regular_file( path, ec );
        }

        bool SameFile( const std::filesystem::path& a, const std::filesystem::path& b )
        {
            std::error_code ec;
            const bool      same = std::filesystem::equivalent( a, b, ec );
            return !ec && same;
        }

        // The open project's assets root without the census's trailing separator.
        std::filesystem::path SourceAssetsRoot()
        {
            const std::filesystem::path root = Common::Constants::Path::ASSETS_PATH.lexically_normal();
            return root.has_filename() ? root : root.parent_path();
        }

        std::filesystem::path EngineKeyRoot()
        {
            const std::filesystem::path root = Common::Constants::Path::RESOURCE_PATH.lexically_normal();
            return root.has_filename() ? root : root.parent_path();
        }

        const char* ActionName( const MigrationAction action )
        {
            switch ( action )
            {
                case MigrationAction::Copy:
                    return "Copy";
                case MigrationAction::Identical:
                    return "Identical";
                case MigrationAction::Rewrite:
                    return "Rewrite";
                case MigrationAction::Refuse:
                    return "Refuse";
            }
            return "?";
        }

        struct PlanTotals
        {
            std::size_t Files     = 0;
            uint64_t    Bytes     = 0;
            std::size_t Conflicts = 0;
        };

        PlanTotals TotalsOf( const MigrationPlan& plan )
        {
            PlanTotals totals;
            totals.Files = plan.Files.size();
            for ( const Common::Content::PlannedFile& file : plan.Files )
            {
                totals.Bytes += file.Bytes;
                if ( file.Action == MigrationAction::Refuse )
                    ++totals.Conflicts;
            }
            return totals;
        }
    } // namespace

    Common::ResultStr<std::filesystem::path> ResolveMigrationTarget( const std::string_view spelled )
    {
        if ( spelled.empty() )
            return Common::MakeError<std::filesystem::path>( "Migrate: no target project (.deproj) is named" );
        const std::filesystem::path path( spelled );
        if ( path.is_absolute() )
        {
            if ( IsFile( path ) )
                return Common::MakeSuccess( path.lexically_normal() );
            return Common::MakeFormattedError<std::filesystem::path>( "Migrate: target '{}' is no file",
                                                                      path.generic_string() );
        }
        std::string tried;
        for ( const std::filesystem::path& base : TargetBases() )
        {
            const std::filesystem::path candidate = ( base / path ).lexically_normal();
            if ( IsFile( candidate ) )
                return Common::MakeSuccess( candidate );
            tried += std::format( "{}'{}'", tried.empty() ? "" : ", ", candidate.generic_string() );
        }
        return Common::MakeFormattedError<std::filesystem::path>(
             "Migrate: target '{}' is no file (read against the engine directory and its parent: {})", spelled,
             tried );
    }

    Common::ResultStr<std::string> MigrationKeyOfPath( const std::filesystem::path& path )
    {
        const std::filesystem::path root = SourceAssetsRoot();
        const std::filesystem::path rel  = Common::Constants::Path::FullPath( path ).lexically_relative( root );
        if ( rel.empty() || *rel.begin() == std::filesystem::path( ".." ) || rel == std::filesystem::path( "." ) )
            return Common::MakeFormattedError<std::string>(
                 "Migrate: '{}' is not under the open project's assets root '{}' (engine content is mounted in "
                 "every project and never migrates)",
                 path.generic_string(), root.generic_string() );
        return Common::MakeSuccess( rel.generic_string() );
    }

    Common::ResultStr<MigrationPlan> PlanMigrationTo( const std::string_view       rootKey,
                                                      const std::filesystem::path& targetDeproj )
    {
        Common::Content::MigrationRoots roots;
        roots.SourceAssets = SourceAssetsRoot();
        roots.EngineRoot   = EngineKeyRoot();
        if ( !targetDeproj.empty() )
        {
            auto target = Common::Content::AssetsRootOfProject( targetDeproj );
            if ( !target )
                return Common::MakeError<MigrationPlan>( target.GetError() );
            roots.TargetAssets = target.ExtractValue();
        }
        return Common::Content::PlanMigration( roots, rootKey );
    }

    Common::ResultStr<std::string> MigrateAsset( const std::string_view rootKey, const std::string_view target )
    {
        auto deproj = ResolveMigrationTarget( target );
        if ( !deproj )
            return Common::MakeError<std::string>( deproj.GetError() );
        auto plan = PlanMigrationTo( rootKey, deproj.GetValue() );
        if ( !plan )
            return Common::MakeError<std::string>( plan.GetError() );
        if ( plan.GetValue().Refused() )
        {
            const std::string line = Common::Content::FormatMigrationReportLine(
                 Common::Content::ReportRefusedPlan( plan.GetValue() ) );
            LOG_WARN( "{}", line );
            return Common::MakeError<std::string>( line );
        }
        auto report = Common::Content::ExecuteMigration( plan.GetValue() );
        if ( !report )
        {
            LOG_ERROR( "{} root={} failed: {}", Common::Content::kMigrationLogTag, rootKey, report.GetError() );
            return Common::MakeError<std::string>( report.GetError() );
        }
        const std::string line = Common::Content::FormatMigrationReportLine( report.GetValue() );
        LOG_INFO( "{}", line );

        // A scene this migrate brought (a Copy row) arrives with the user's World Partition loaders of it, or
        // it opens in the target with its always-loaded part alone: every entity file is there, none is read.
        const MigrationPlan& executed = plan.GetValue();
        for ( const Common::Content::PlannedFile& row : executed.Files )
        {
            if ( row.Action != MigrationAction::Copy ||
                 std::filesystem::path( row.Key ).extension() != Common::Constants::Extensions::SCENE_EXTENSION )
                continue;
            const auto carried = EditorLoadedRegions::CarryTo(
                 executed.Roots.SourceAssets / row.Key, executed.Roots.TargetAssets / row.TargetKey,
                 deproj.GetValue().parent_path() );
            if ( !carried )
            {
                // Not under kMigrationLogTag: frames_metric.py counts those lines as the reports, one per migrate.
                LOG_ERROR( "[AssetMigrate.Regions] root={}: the files were written, the editor's loaded regions of "
                           "'{}' were not: {}",
                           rootKey, row.Key, carried.GetError() );
                return Common::MakeError<std::string>( carried.GetError() );
            }
            if ( carried.GetValue() )
                LOG_INFO( "[AssetMigrate.Regions] root={}: the editor's loaded regions of '{}' carried into '{}'",
                          rootKey, row.Key, deproj.GetValue().string() );
        }
        return Common::MakeSuccess( line );
    }

    std::vector<std::string> MigrationTargetCandidates()
    {
        const std::string     open = ::Desert::Project::ProjectContext::FilePath();
        std::set<std::string> spellings;
        for ( const std::filesystem::path& base : TargetBases() )
        {
            // Explicit increments with an error code: the range-for spelling throws on an unreadable entry.
            const std::filesystem::directory_iterator end;
            std::error_code                           ec;
            for ( std::filesystem::directory_iterator it( base.parent_path(), ec ); !ec && it != end; it.increment( ec ) )
            {
                const std::filesystem::directory_entry& folder = *it;
                std::error_code                         inner;
                if ( !folder.is_directory( inner ) )
                    continue;
                for ( std::filesystem::directory_iterator in( folder.path(), inner ); !inner && in != end;
                      in.increment( inner ) )
                {
                    const std::filesystem::directory_entry& file = *in;
                    std::error_code                         kind;
                    if ( !file.is_regular_file( kind ) || file.path().extension() != ".deproj" )
                        continue;
                    if ( !open.empty() && SameFile( file.path(), open ) )
                        continue;
                    // Offered only in the spelling that reads back to this very file (the first base wins).
                    const std::string spelled =
                         ( std::filesystem::path( ".." ) / folder.path().filename() / file.path().filename() )
                              .generic_string();
                    const auto resolved = ResolveMigrationTarget( spelled );
                    if ( resolved && SameFile( resolved.GetValue(), file.path() ) )
                        spellings.insert( spelled );
                }
            }
        }
        return { spellings.begin(), spellings.end() };
    }

    Common::BoolResultStr MigrateDialog::Open( const std::string& assetPath )
    {
        auto key = MigrationKeyOfPath( assetPath );
        if ( !key )
            return Common::MakeError<bool>( key.GetError() );
        m_RootKey    = key.ExtractValue();
        m_Candidates = MigrationTargetCandidates();
        m_ReportLine.clear();
        m_Open        = true;
        m_OpenPending = true;
        Replan();
        return Common::MakeSuccess( true );
    }

    void MigrateDialog::ChooseTarget( const std::string& spelled )
    {
        m_Target                = spelled;
        const std::size_t count = std::min( spelled.size(), m_TargetBuf.size() - 1 );
        std::copy_n( spelled.data(), count, m_TargetBuf.data() );
        m_TargetBuf[count] = '\0';
        m_ReportLine.clear();
        Replan();
    }

    Common::BoolResultStr MigrateDialog::SetTarget( const std::string& spelled )
    {
        ChooseTarget( spelled );
        if ( !m_Error.empty() )
            return Common::MakeError<bool>( m_Error );
        return Common::MakeSuccess( true );
    }

    void MigrateDialog::Replan()
    {
        m_Plan.reset();
        m_Error.clear();
        std::filesystem::path deproj;
        if ( !m_Target.empty() )
        {
            auto resolved = ResolveMigrationTarget( m_Target );
            if ( !resolved )
            {
                m_Error = resolved.GetError();
                return;
            }
            deproj = resolved.ExtractValue();
        }
        auto plan = PlanMigrationTo( m_RootKey, deproj );
        if ( !plan )
        {
            m_Error = plan.GetError();
            return;
        }
        m_Plan = plan.ExtractValue();
    }

    void MigrateDialog::RunMigrate()
    {
        const auto migrated = MigrateAsset( m_RootKey, m_Target );
        if ( migrated )
        {
            m_ReportLine = migrated.GetValue();
            Replan(); // what the target now holds: a second Migrate would write nothing
            return;
        }
        Replan();
        m_Error = migrated.GetError();
    }

    void MigrateDialog::DrawPlanTable() const
    {
        constexpr ImGuiTableFlags kFlags =
             ImGuiTableFlags_RowBg | ImGuiTableFlags_Borders | ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable;
        if ( !ImGui::BeginTable( "##migratePlan", 4, kFlags, ImVec2( 820.0f, 320.0f ) ) )
            return;
        ImGui::TableSetupScrollFreeze( 0, 1 );
        ImGui::TableSetupColumn( "Asset", ImGuiTableColumnFlags_WidthStretch );
        ImGui::TableSetupColumn( "Action", ImGuiTableColumnFlags_WidthFixed, 80.0f );
        ImGui::TableSetupColumn( "MB", ImGuiTableColumnFlags_WidthFixed, 70.0f );
        ImGui::TableSetupColumn( "Reason", ImGuiTableColumnFlags_WidthStretch );
        ImGui::TableHeadersRow();
        for ( const Common::Content::PlannedFile& file : m_Plan->Files )
        {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            if ( file.Action == MigrationAction::Rewrite )
                ImGui::Text( "%s -> %s", file.Key.c_str(), file.TargetKey.c_str() );
            else
                ImGui::TextUnformatted( file.Key.c_str() );
            ImGui::TableNextColumn();
            if ( file.Action == MigrationAction::Refuse )
                ImGui::TextColored( ImVec4( 1.0f, 0.4f, 0.35f, 1.0f ), "%s", ActionName( file.Action ) );
            else
                ImGui::TextUnformatted( ActionName( file.Action ) );
            ImGui::TableNextColumn();
            ImGui::Text( "%.2f", static_cast<double>( file.Bytes ) / kBytesPerMB );
            ImGui::TableNextColumn();
            ImGui::TextUnformatted( file.Reason.c_str() );
        }
        ImGui::EndTable();
    }

    void MigrateDialog::Draw()
    {
        if ( m_OpenPending )
        {
            ImGui::OpenPopup( "Migrate##assetMigrate" );
            m_OpenPending = false;
        }
        if ( !ImGui::BeginPopupModal( "Migrate##assetMigrate", nullptr, ImGuiWindowFlags_AlwaysAutoResize ) )
        {
            m_Open = false;
            return;
        }

        ImGui::Text( "Asset: %s", m_RootKey.c_str() );
        ImGui::TextUnformatted( "Target project (.deproj):" );
        ImGui::SetNextItemWidth( 560.0f );
        // Applied on Enter and on leaving the field; until then the typed text is not the target (Migrate waits).
        const bool entered = ImGui::InputText( "##migrateTarget", m_TargetBuf.data(), m_TargetBuf.size(),
                                               ImGuiInputTextFlags_EnterReturnsTrue );
        if ( entered || ImGui::IsItemDeactivatedAfterEdit() )
            ChooseTarget( std::string( m_TargetBuf.data() ) ); // a refusal is m_Error, drawn below
        ImGui::SameLine();
        if ( ImGui::Button( "Browse..." ) )
        {
            const std::filesystem::path picked = DesktopPlatform::OpenFileDialog( "Project\0*.deproj\0" );
            if ( !picked.empty() )
                ChooseTarget( picked.generic_string() ); // a refusal is m_Error, drawn below
        }
        if ( !m_Candidates.empty() )
        {
            ImGui::SameLine();
            ImGui::SetNextItemWidth( 200.0f );
            if ( ImGui::BeginCombo( "##migrateCandidates", "Projects beside", ImGuiComboFlags_HeightLarge ) )
            {
                for ( const std::string& candidate : m_Candidates )
                    if ( ImGui::Selectable( candidate.c_str(), candidate == m_Target ) )
                        ChooseTarget( candidate ); // a refusal is m_Error, drawn below
                ImGui::EndCombo();
            }
        }

        ImGui::Separator();
        if ( m_Plan )
        {
            const PlanTotals totals = TotalsOf( *m_Plan );
            ImGui::Text( "%zu files, %.1f MB, conflicts %zu  (engine dependencies, not copied: %u)", totals.Files,
                         static_cast<double>( totals.Bytes ) / kBytesPerMB, totals.Conflicts,
                         m_Plan->EngineEdges );
            if ( m_Target.empty() )
                ImGui::TextDisabled( "Closure only: choose the target project to classify it." );
            DrawPlanTable();
        }
        if ( !m_Error.empty() )
            ImGui::TextColored( ImVec4( 1.0f, 0.4f, 0.35f, 1.0f ), "%s", m_Error.c_str() );
        if ( !m_ReportLine.empty() )
            ImGui::TextUnformatted( m_ReportLine.c_str() );

        ImGui::Separator();
        const bool canMigrate = m_Plan.has_value() && !m_Target.empty() && !m_Plan->Refused() &&
                                m_Target == std::string_view( m_TargetBuf.data() );
        ImGui::BeginDisabled( !canMigrate );
        if ( ImGui::Button( "Migrate", ImVec2( 120.0f, 0.0f ) ) )
            RunMigrate();
        ImGui::EndDisabled();
        ImGui::SameLine();
        if ( ImGui::Button( "Close", ImVec2( 120.0f, 0.0f ) ) )
        {
            m_Open = false;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
} // namespace Desert::Editor

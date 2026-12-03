#pragma once

#include <Common/Content/AssetMigrate.hpp>
#include <Common/Core/ResultStr.hpp>

#include <array>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Desert::Editor
{
    // THE EDITOR'S WAY INTO ASSET-MIGRATE (UE: Content Browser > Asset Actions > Migrate...). Every editor entry -
    // the Content Browser's «Migrate…» (context menu and palette), the dialog's Migrate button and the control op
    // `migrate` - ends in MigrateAsset below, which plans and executes through Common::Content::AssetMigrate (the
    // one function the headless AssetClosure calls too). The source is the open project's assets root; nothing
    // here keeps a second copy of a plan's rules.

    // A target `.deproj` as a user or a client spells it: an absolute path as given; otherwise relative to the
    // engine directory, then to its parent (a scenario's `../CityGame/CityGame.deproj` names a project beside
    // the checkout). Refused, naming every place tried, when none is a file.
    [[nodiscard]] Common::ResultStr<std::filesystem::path> ResolveMigrationTarget( std::string_view spelled );

    // The open project's asset at @p path (absolute, as the Content Browser lists it) -> its key under the assets
    // root ("Materials/FieldBarn/M_X.demat"). Refused for a path outside the open project's assets root (an engine
    // asset is mounted in every project and never migrates).
    [[nodiscard]] Common::ResultStr<std::string> MigrationKeyOfPath( const std::filesystem::path& path );

    // The plan of @p rootKey from the open project into @p targetDeproj; an empty target is the closure-only plan
    // (AssetMigrate.hpp: every row Copy, no target read).
    [[nodiscard]] Common::ResultStr<Common::Content::MigrationPlan>
    PlanMigrationTo( std::string_view rootKey, const std::filesystem::path& targetDeproj );

    // Plans @p rootKey into the project @p target spells (ResolveMigrationTarget), executes a plan with no
    // refusal, and logs the one `[AssetMigrate]` line (FormatMigrationReportLine) for an executed and for a
    // refused plan alike. Every scene the plan copied gets the user's World Partition loaders of it in the target
    // (EditorLoadedRegions::CarryTo), so the migrated world opens as the source showed it. The value is that line;
    // a refused plan, a failed write or a failed carry is the error, carrying the line or the reason.
    [[nodiscard]] Common::ResultStr<std::string> MigrateAsset( std::string_view rootKey, std::string_view target );

    // The projects offered as targets: every `.deproj` directly inside a folder beside the engine directory or
    // beside its parent, spelled as ResolveMigrationTarget reads it back ("../CityGame/CityGame.deproj"), the
    // open project excluded, sorted. Listed when the dialog opens, not per frame.
    [[nodiscard]] std::vector<std::string> MigrationTargetCandidates();

    // The modal «Migrate» window: the asset's closure as a table (key, action, MB, reason), the totals «N files,
    // X MB, conflicts K», the target project (typed, browsed, or one of the candidates), and Migrate - disabled
    // while there is no target or the plan refuses. Owned by the Content Browser's item menu, drawn with its
    // popups.
    class MigrateDialog
    {
    public:
        // Opens the window on the asset at @p assetPath (as the Content Browser lists it) and plans it against the
        // target last chosen in this window (none: the closure-only plan). Refused for a path MigrationKeyOfPath
        // refuses; the window does not open then.
        [[nodiscard]] Common::BoolResultStr Open( const std::string& assetPath );

        // The target project, spelled as ResolveMigrationTarget reads it; replans. Refused (and shown in the
        // window) when the spelling names no file or the plan cannot be made.
        [[nodiscard]] Common::BoolResultStr SetTarget( const std::string& spelled );

        [[nodiscard]] bool IsOpen() const noexcept
        {
            return m_Open;
        }
        [[nodiscard]] const std::vector<std::string>& TargetCandidates() const noexcept
        {
            return m_Candidates;
        }

        void Draw();

    private:
        // The window's own target choice: the refusal, if any, is m_Error and is drawn in the window.
        void ChooseTarget( const std::string& spelled );
        void Replan();
        void DrawPlanTable() const;
        void RunMigrate();

        bool                                          m_Open        = false;
        bool                                          m_OpenPending = false;
        std::string                                   m_RootKey;
        std::string                                   m_Target; // as spelled; empty = no target chosen
        std::array<char, 1024>                        m_TargetBuf{};
        std::vector<std::string>                      m_Candidates;
        std::optional<Common::Content::MigrationPlan> m_Plan;
        std::string                                   m_Error;      // why there is no plan, or the last refusal
        std::string                                   m_ReportLine; // the last executed migrate's line
    };
} // namespace Desert::Editor

#include "WorldSettingsPanel.hpp"

#include <Editor/Core/Commands/WorldPartitionEditCommand.hpp>
#include <Editor/Core/ImGuiUtilities.hpp>
#include <Editor/Panels/PropertyEditor/PropertyEditorBuilder.hpp>

#include <Engine/Core/Scene.hpp>
#include <Engine/Core/SceneSettings.hpp>
#include <Projects/GameSettings.hpp>
#include <Engine/Graphic/SceneRenderer.hpp>

#include <ImGui/imgui.h>

#include <memory>
#include <string>
#include <utility>

namespace Desert::Editor
{
    namespace ImGui = ::ImGui;

    namespace
    {
        // One history entry for "the scene's loading screen changed": the override before and after. Weak, as
        // WorldPartitionEditCommand: an entry whose world is closed answers false and is discarded.
        class LoadingScreenOverrideEditCommand final : public ICommand
        {
        public:
            LoadingScreenOverrideEditCommand( std::weak_ptr<::Desert::Core::Scene>     scene,
                                              ::Desert::Project::LoadingScreenOverride before,
                                              ::Desert::Project::LoadingScreenOverride after )
                 : m_Scene( std::move( scene ) ), m_Before( std::move( before ) ), m_After( std::move( after ) )
            {
            }

            [[nodiscard]] std::string GetLabel() const override
            {
                return "Loading Screen";
            }

            bool Undo() override
            {
                return Apply( m_Before );
            }

            bool Redo() override
            {
                return Apply( m_After );
            }

        private:
            bool Apply( const ::Desert::Project::LoadingScreenOverride& value )
            {
                const std::shared_ptr<::Desert::Core::Scene> scene = m_Scene.lock();
                if ( !scene )
                    return false;
                scene->GetSettings().LoadingScreen = value;
                return true;
            }

            std::weak_ptr<::Desert::Core::Scene>     m_Scene;
            ::Desert::Project::LoadingScreenOverride m_Before;
            ::Desert::Project::LoadingScreenOverride m_After;
        };
    } // namespace

    // UE's World Settings: what the LEVEL is, and nothing else (SET1). The grade moved to PostProcessVolume
    // entities (Details), the shadow policy to the DirectionalLight (Details), and the machine-quality
    // controls to the Scalability window.
    WorldSettingsPanel::WorldSettingsPanel( std::shared_ptr<::Desert::Core::Scene>          scene,
                                            std::shared_ptr<::Desert::Assets::AssetManager> assetManager )
         : IPanel( "World Settings" ), m_Scene( std::move( scene ) ), m_AssetManager( std::move( assetManager ) ),
           m_UIHelper( std::make_unique<UI::UIHelper>() )
    {
        m_UIHelper->Init();
    }

    void WorldSettingsPanel::OnUIRender()
    {
        if ( !m_Scene )
        {
            ImGui::TextDisabled( "No active scene" );
            return;
        }

        // One reflected pass, the way UE's World Settings is a DetailsView on AWorldSettings: categories,
        // ranges, enum combos, asset pickers, per-field reset and undo all come from the PROPERTY metadata.
        PropertyEditorBuilder::Draw( &m_Scene->GetSettings(), "SceneSettings", m_AssetManager.get(),
                                     m_UIHelper.get() );

        // UE's World Settings ▸ Loading Screen: off = the project default (shown, read only); on = this scene's
        // own screen. One undo entry per edit (LoadingScreenEdit::Before at its end).
        if ( Utils::ImGuiUtilities::SectionHeader( "Loading Screen", true ) )
        {
            ::Desert::Project::LoadingScreenOverride& loading = m_Scene->GetSettings().LoadingScreen;
            const ::Desert::Project::LoadingScreenOverride before  = loading;
            bool                                           enabled = loading.Override;
            if ( ImGui::Checkbox( "Override Project Default", &enabled ) )
            {
                loading.Override = enabled;
                CommandHistory::Get().PushCommand(
                     std::make_unique<LoadingScreenOverrideEditCommand>( m_Scene, before, loading ) );
            }
            if ( loading.Override )
            {
                const LoadingScreenEdit edit = m_LoadingScreen.Draw( loading.Screen, m_AssetManager.get() );
                if ( edit.Finished && edit.Before.has_value() )
                {
                    ::Desert::Project::LoadingScreenOverride was = loading;
                    was.Screen                                   = *edit.Before;
                    CommandHistory::Get().PushCommand(
                         std::make_unique<LoadingScreenOverrideEditCommand>( m_Scene, std::move( was ), loading ) );
                }
                m_LoadingScreen.DrawPreview( loading.Screen );
            }
            else
            {
                ImGui::TextDisabled( "The project's default (Project Settings > Loading Screen):" );
                m_LoadingScreen.DrawPreview( ::Desert::Project::CurrentGameSettings().LoadingScreen );
            }
        }

        // UE's World Settings > World Partition: the partition is a property of the world, drawn only on a
        // partitioned one. One undo entry per drag (before at activation, after at release).
        if ( m_Scene->GetWorldPartition().has_value() &&
             Utils::ImGuiUtilities::SectionHeader( "World Partition", true ) )
        {
            ::Desert::Core::WorldPartitionSerialized partition = *m_Scene->GetWorldPartition();
            float                                    size      = partition.ChunkRegionSize.value_or( 0.0f );
            const bool changed = ImGui::DragFloat( "Chunk Region Size (cm)", &size, 100.0f, 0.0f, 1.0e9f, "%.0f",
                                                   ImGuiSliderFlags_AlwaysClamp );
            if ( ImGui::IsItemActivated() )
                m_ChunkRegionBefore = partition;
            if ( ImGui::IsItemHovered() )
                ImGui::SetTooltip( "Side of the square region whose cells a packaged build ships in one on-demand "
                                   "content chunk, mounted while a cell of it is loaded. 0 = the world ships in "
                                   "the base archive." );
            if ( changed )
            {
                partition.ChunkRegionSize = size > 0.0f ? std::optional<float>( size ) : std::nullopt;
                m_Scene->SetWorldPartition( partition );
            }
            if ( ImGui::IsItemDeactivatedAfterEdit() && m_ChunkRegionBefore.has_value() )
            {
                CommandHistory::Get().PushCommand( std::make_unique<WorldPartitionEditCommand>(
                     "Chunk Region Size", m_Scene, std::move( m_ChunkRegionBefore ),
                     *m_Scene->GetWorldPartition() ) );
                m_ChunkRegionBefore.reset();
            }
        }

        if ( Utils::ImGuiUtilities::SectionHeader( "Shadow Maps", false ) )
        {
            // WHAT IS LEFT HERE IS AN INSPECTOR, NOT A SETTING, and that is the whole distinction К2 drew
            // through this panel. The "Shadow Debug" combo that used to sit above these thumbnails wrote
            // SceneSettings::ShadowDebug — a viewport visualization stored in the level file — and it
            // duplicated the viewport's own View Mode dropdown, which offered Cascades but not Shadow
            // Factor. Both modes live in that dropdown now (View Mode -> Shadow Cascades / Shadow Factor)
            // and the flag lives in EditorPreferences. The images below read GPU state and write nothing,
            // so they stay.

            // CSM cascades' static-caster caches (D32F light-space depth, near→far cascades).
            if ( auto* sr = m_Scene->GetSceneRenderer() )
            {
                const uint32_t count = sr->GetShadowCascadeCount();
                ImGui::TextDisabled( "CSM static-caster caches (near -> far):" );
                constexpr float kThumb = 96.0f;
                for ( uint32_t c = 0; c < count; ++c )
                {
                    if ( auto img = sr->GetShadowCascadeCacheImage( c ) )
                        m_UIHelper->Image( img, ImVec2( kThumb, kThumb ) );
                    if ( ( c % 3 ) != 2 && c + 1 < count )
                        ImGui::SameLine();
                }
            }
        }
    }
} // namespace Desert::Editor

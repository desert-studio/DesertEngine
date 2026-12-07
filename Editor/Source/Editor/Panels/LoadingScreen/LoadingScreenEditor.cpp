#include "LoadingScreenEditor.hpp"

#include <Editor/Core/DragPayloads.hpp>
#include <Editor/Core/IconsMaterialDesignIcons.hpp>
#include <Editor/Core/ImGuiUtilities.hpp>
#include <Editor/Import/TextureDnD.hpp>

#include <Common/Content/AssetGuid.hpp>
#include <Common/Core/AssetHandle.hpp>
#include <Common/Core/Constants.hpp>
#include <Common/Core/JobSystem.hpp>
#include <Engine/Assets/ContentRegistry.hpp>
#include <Engine/Core/Formats/ImageFormat.hpp>
#include <Engine/Graphic/Image.hpp>
#include <Engine/Graphic/ResourceLedger.hpp>

#include <ImGui/imgui.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <string_view>
#include <utility>

namespace Desert::Editor
{
    namespace ImGui = ::ImGui;

    namespace
    {
        // The preview's picture size: 16:9, the composer's own layout at a size an inspector shows whole.
        constexpr uint32_t kPreviewWidth  = 960;
        constexpr uint32_t kPreviewHeight = 540;
        // The stage line the preview shows - the form the Runtime's boot report prints.
        constexpr const char* kSampleStage = "Building the renderer 14/25";
        // The bar's fill in the preview loops over this many seconds.
        constexpr double kFillSeconds = 4.0;

        constexpr std::string_view kAssetsRoot = "assets:";

        // A loading screen's art is a project texture: its key must resolve against the project's Content, the
        // root the boot cover decodes from before any registry exists (LoadingScreenSettings.hpp).
        bool IsProjectKey( const std::string& key )
        {
            return key.starts_with( kAssetsRoot );
        }

        // The reference a picked texture row is written as: the header GUID the editor resolves by and the key the
        // cover decodes. Refused (with the reason) for an engine texture or a file that states no GUID.
        Common::ResultStr<::Desert::Project::LoadingArtRef> RefOf( const Assets::ContentRegistry::PickerRow& row )
        {
            if ( !IsProjectKey( row.Key ) )
                return Common::MakeError<::Desert::Project::LoadingArtRef>( std::format(
                     "{} is not a project texture: a loading screen's art lives under the project's Content",
                     row.Key ) );
            if ( !row.Guid.has_value() )
                return Common::MakeError<::Desert::Project::LoadingArtRef>(
                     std::format( "{} states no GUID: re-import it to give it one", row.Key ) );
            return Common::MakeSuccess(
                 ::Desert::Project::LoadingArtRef{ Common::Content::AssetGuidToText( *row.Guid ), row.Key } );
        }

        // Linear sRGB (the settings' Accent) to the display encoding ImGui colours are given in.
        ImU32 DisplayColour( const glm::vec4& linear )
        {
            const auto encode = []( float c )
            {
                c = std::clamp( c, 0.0f, 1.0f );
                return c <= 0.0031308f ? 12.92f * c : 1.055f * std::pow( c, 1.0f / 2.4f ) - 0.055f;
            };
            return ImGui::ColorConvertFloat4ToU32(
                 ImVec4( encode( linear.r ), encode( linear.g ), encode( linear.b ), linear.a ) );
        }

        template <typename E, std::size_t N>
        bool EnumCombo( const char* id, E& value, const std::array<const char*, N>& names )
        {
            bool        changed = false;
            const auto  index   = static_cast<std::size_t>( value );
            const char* preview = index < N ? names[index] : "?";
            if ( ImGui::BeginCombo( id, preview ) )
            {
                for ( std::size_t i = 0; i < N; ++i )
                {
                    if ( ImGui::Selectable( names[i], i == index ) && i != index )
                    {
                        value   = static_cast<E>( i );
                        changed = true;
                    }
                }
                ImGui::EndCombo();
            }
            return changed;
        }
    } // namespace

    LoadingScreenEditor::LoadingScreenEditor()
    {
        m_UIHelper.Init();
    }

    void LoadingScreenEditor::DrawArtSlot( const char* label, const char* tooltip,
                                           ::Desert::Project::LoadingArtRef& ref, Assets::AssetManager* assets,
                                           LoadingScreenEdit& edit )
    {
        using Utils::ImGuiUtilities;
        ImGui::PushID( label );
        ImGuiUtilities::BeginPropertyRow( label, tooltip );

        const float clear = ImGui::GetFrameHeight();
        ImGui::SetNextItemWidth( -( clear + ImGui::GetStyle().ItemSpacing.x ) );
        const std::string preview = ref.IsSet() ? ref.Path : std::string( "(none)" );
        if ( ImGui::BeginCombo( "##Art", preview.c_str() ) )
        {
            for ( const Assets::ContentRegistry::PickerRow& row :
                  Assets::ContentRegistry::Rows( Common::Content::ContentKind::Texture ) )
            {
                if ( !IsProjectKey( row.Key ) )
                    continue;
                if ( ImGui::Selectable( row.Key.c_str(), row.Key == ref.Path ) )
                {
                    if ( auto picked = RefOf( row ); !picked )
                        m_PickProblem = picked.GetError();
                    else if ( picked.GetValue() != ref )
                    {
                        ref = picked.GetValue();
                        m_PickProblem.clear();
                        edit.Changed = true;
                    }
                }
            }
            ImGui::EndCombo();
        }
        // UE: an asset slot takes the asset dragged onto it from the Content Browser.
        if ( ImGui::BeginDragDropTarget() )
        {
            if ( const ImGuiPayload* payload = ImGui::AcceptDragDropPayload( DragPayloads::TextureAsset ) )
            {
                const std::string path( static_cast<const char*>( payload->Data ),
                                        payload->DataSize > 0 ? static_cast<std::size_t>( payload->DataSize - 1 )
                                                              : 0 );
                // A source image is imported on demand when an AssetManager is at hand; without one only an
                // imported .detex resolves, and anything else is refused by name.
                std::optional<Assets::ContentRegistry::PickerRow> row;
                if ( assets != nullptr )
                {
                    const auto handle = static_cast<uint64_t>( TextureDnD::ResolveOrImport( *assets, path ) );
                    if ( handle != 0 )
                        row = Assets::ContentRegistry::RowOf( Common::Content::ContentKind::Texture, handle );
                }
                else
                    row = Assets::ContentRegistry::RowOfPath( Common::Content::ContentKind::Texture, path );

                if ( !row.has_value() )
                    m_PickProblem = std::format( "{} is not an imported texture of this project", path );
                else if ( auto picked = RefOf( *row ); !picked )
                    m_PickProblem = picked.GetError();
                else if ( picked.GetValue() != ref )
                {
                    ref = picked.GetValue();
                    m_PickProblem.clear();
                    edit.Changed = true;
                }
            }
            ImGui::EndDragDropTarget();
        }
        ImGui::SameLine();
        ImGui::BeginDisabled( !ref.IsSet() && ref.Guid.empty() );
        if ( ImGui::Button( ICON_MDI_CLOSE, ImVec2( clear, clear ) ) )
        {
            ref          = {};
            edit.Changed = true;
        }
        ImGuiUtilities::Tooltip( "Clear: no image." );
        ImGui::EndDisabled();

        ImGuiUtilities::EndPropertyRow();
        ImGui::PopID();
    }

    LoadingScreenEdit LoadingScreenEditor::Draw( ::Desert::Project::LoadingScreenSettings& settings,
                                                 Assets::AssetManager*                     assets )
    {
        using Utils::ImGuiUtilities;
        LoadingScreenEdit edit;
        if ( !m_Editing )
            m_Before = settings;

        ImGui::PushID( this );
        ImGuiUtilities::ResetPropertyRows();
        DrawArtSlot( "Background", "Covers the window (cover fit, centred crop). None = black.",
                     settings.Background, assets, edit );
        DrawArtSlot( "Logo", "Top-left, 22 % of the window height, aspect kept, alpha blended.", settings.Logo,
                     assets, edit );

        ImGuiUtilities::BeginPropertyRow( "Accent", "The bar, the spinner and the tip rule (linear sRGB)." );
        ImGui::SetNextItemWidth( -1.0f );
        edit.Changed |= ImGui::ColorEdit4( "##Accent", &settings.Accent.r, ImGuiColorEditFlags_Float );
        ImGuiUtilities::EndPropertyRow();

        ImGuiUtilities::BeginPropertyRow( "Progress",
                                          "Bar: filled by the load's fraction. Spinner: no fraction." );
        ImGui::SetNextItemWidth( -1.0f );
        edit.Changed |=
             EnumCombo( "##Progress", settings.Progress, std::array<const char*, 3>{ "Bar", "Spinner", "None" } );
        ImGuiUtilities::EndPropertyRow();

        ImGuiUtilities::BeginPropertyRow( "Show Stage",
                                          "The technical stage line (\"Building the renderer 14/25\")." );
        ImGui::SetNextItemWidth( -1.0f );
        edit.Changed |= EnumCombo( "##ShowStage", settings.ShowStage,
                                   std::array<const char*, 3>{ "Always", "Development builds only", "Never" } );
        ImGuiUtilities::EndPropertyRow();

        ImGuiUtilities::BeginPropertyRow( "Tip Seconds", "How long one tip stays before the next." );
        ImGui::SetNextItemWidth( -1.0f );
        edit.Changed |= ImGui::SliderFloat( "##TipSeconds", &settings.TipSeconds, 2.0f, 30.0f, "%.1f s",
                                            ImGuiSliderFlags_AlwaysClamp );
        ImGuiUtilities::EndPropertyRow();

        ImGuiUtilities::BeginPropertyRow( "Fade Out", "Seconds the screen fades into the first game frame." );
        ImGui::SetNextItemWidth( -1.0f );
        edit.Changed |= ImGui::SliderFloat( "##FadeOut", &settings.FadeOut, 0.0f, 3.0f, "%.2f s",
                                            ImGuiSliderFlags_AlwaysClamp );
        ImGuiUtilities::EndPropertyRow();

        ImGuiUtilities::BeginPropertyRow( "Minimum Seconds", "The screen stays up at least this long." );
        ImGui::SetNextItemWidth( -1.0f );
        edit.Changed |= ImGui::SliderFloat( "##MinimumSeconds", &settings.MinimumSeconds, 0.0f, 10.0f, "%.1f s",
                                            ImGuiSliderFlags_AlwaysClamp );
        ImGuiUtilities::EndPropertyRow();

        // The tips: one row each, with UE's array-row edits (up, down, remove), applied after the loop so the
        // vector is never changed while it is drawn.
        ImGui::Spacing();
        ImGui::TextUnformatted( "Tips" );
        ImGuiUtilities::Tooltip( "One is shown at a time, in this order, starting at a per-launch index." );
        enum class TipEdit
        {
            None,
            Up,
            Down,
            Remove
        };
        TipEdit     tipEdit = TipEdit::None;
        std::size_t target  = 0;
        const float button  = ImGui::GetFrameHeight();
        const float buttons = 3.0f * ( button + ImGui::GetStyle().ItemSpacing.x );
        for ( std::size_t i = 0; i < settings.Tips.size(); ++i )
        {
            ImGui::PushID( static_cast<int>( i ) );
            char buffer[512] = {};
            std::strncpy( buffer, settings.Tips[i].c_str(), sizeof( buffer ) - 1 );
            ImGui::SetNextItemWidth( -buttons );
            if ( ImGui::InputText( "##Tip", buffer, sizeof( buffer ) ) )
            {
                settings.Tips[i] = buffer;
                edit.Changed     = true;
            }
            ImGui::SameLine();
            ImGui::BeginDisabled( i == 0 );
            if ( ImGui::Button( ICON_MDI_ARROW_UP, ImVec2( button, button ) ) )
                tipEdit = TipEdit::Up, target = i;
            ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::BeginDisabled( i + 1 == settings.Tips.size() );
            if ( ImGui::Button( ICON_MDI_ARROW_DOWN, ImVec2( button, button ) ) )
                tipEdit = TipEdit::Down, target = i;
            ImGui::EndDisabled();
            ImGui::SameLine();
            if ( ImGui::Button( ICON_MDI_CLOSE, ImVec2( button, button ) ) )
                tipEdit = TipEdit::Remove, target = i;
            ImGuiUtilities::Tooltip( "Remove this tip." );
            ImGui::PopID();
        }
        if ( ImGui::Button( ICON_MDI_PLUS " Add Tip" ) )
        {
            settings.Tips.emplace_back( "New tip" );
            edit.Changed = true;
        }
        switch ( tipEdit )
        {
            case TipEdit::Up:
                std::swap( settings.Tips[target], settings.Tips[target - 1] );
                edit.Changed = true;
                break;
            case TipEdit::Down:
                std::swap( settings.Tips[target], settings.Tips[target + 1] );
                edit.Changed = true;
                break;
            case TipEdit::Remove:
                settings.Tips.erase( settings.Tips.begin() + static_cast<std::ptrdiff_t>( target ) );
                edit.Changed = true;
                break;
            case TipEdit::None:
                break;
        }

        if ( !m_PickProblem.empty() )
            ImGui::TextColored( ImVec4( 1.0f, 0.45f, 0.35f, 1.0f ), "%s %s", ICON_MDI_ALERT,
                                m_PickProblem.c_str() );
        ImGui::PopID();

        // ONE COMMIT POINT FOR EVERY CONTROL: an edit ends on the first frame no item is active after a write -
        // a field left, a drag or the colour picker released, a pick or a button pressed (no item stays active).
        if ( edit.Changed )
            m_Editing = true;
        if ( m_Editing && !ImGui::IsAnyItemActive() )
        {
            m_Editing = false;
            if ( settings != m_Before )
            {
                edit.Finished = true;
                edit.Before   = m_Before;
            }
        }
        return edit;
    }

    void LoadingScreenEditor::RequestCompose( const ::Desert::Project::LoadingScreenSettings& settings,
                                              const uint32_t                                  tipIndex )
    {
        ::Desert::UI::LoadingScreenState state;
        state.Stage       = kSampleStage;
        state.TipIndex    = tipIndex;
        state.Development = m_Development;

        m_ComposedFor         = settings;
        m_ComposedTip         = tipIndex;
        m_ComposedDevelopment = m_Development;

        // The job owns copies of everything it reads and touches no GPU, registry or editor state: the art is
        // decoded from the .detex by its key, and only a reference that changed is decoded again.
        m_Job = Common::JobSystem::Get().Async(
             [settings, state, revision = ++m_Revision, assetsRoot = Common::Constants::Path::ASSETS_PATH,
              background = m_Background, logo = m_Logo, backgroundRef = m_BackgroundRef, logoRef = m_LogoRef,
              font = m_Font]() noexcept
             {
                 Composed out;
                 out.Font = font;
                 if ( !out.Font )
                 {
                     const std::filesystem::path file = Common::Constants::Path::FONTS_PATH / "Roboto-Regular.ttf";
                     std::ifstream               in( file, std::ios::binary );
                     if ( in )
                         out.Font = std::make_shared<const std::vector<uint8_t>>(
                              std::istreambuf_iterator<char>( in ), std::istreambuf_iterator<char>() );
                     else
                         out.Problem =
                              std::format( "{} cannot be read: the preview draws no text", file.string() );
                 }

                 const auto decode = [&]( const ::Desert::Project::LoadingArtRef&                ref,
                                          const ::Desert::Project::LoadingArtRef&                had,
                                          const std::shared_ptr<const ::Desert::UI::LoadingArt>& art )
                      -> std::shared_ptr<const ::Desert::UI::LoadingArt>
                 {
                     if ( !ref.IsSet() )
                         return nullptr;
                     if ( ref == had && art )
                         return art;
                     auto decoded = ::Desert::UI::DecodeLoadingArt( ref, assetsRoot );
                     if ( !decoded )
                     {
                         out.Problem = decoded.GetError();
                         return nullptr;
                     }
                     return decoded.GetValue();
                 };
                 out.Background    = decode( settings.Background, backgroundRef, background );
                 out.Logo          = decode( settings.Logo, logoRef, logo );
                 out.BackgroundRef = settings.Background;
                 out.LogoRef       = settings.Logo;

                 ::Desert::UI::LoadingScreenArt art;
                 art.Background = out.Background;
                 art.Logo       = out.Logo;
                 if ( out.Font )
                     art.FontTtf = *out.Font;
                 out.Picture = ::Desert::UI::ComposeLoadingScreen( settings, art, kPreviewWidth, kPreviewHeight,
                                                                   state, revision );
                 return out;
             } );
    }

    void LoadingScreenEditor::PollCompose()
    {
        if ( !m_Job.has_value() || m_Job->wait_for( std::chrono::seconds( 0 ) ) != std::future_status::ready )
            return;
        Composed composed = m_Job->get();
        m_Job.reset();

        m_Background     = std::move( composed.Background );
        m_Logo           = std::move( composed.Logo );
        m_BackgroundRef  = std::move( composed.BackgroundRef );
        m_LogoRef        = std::move( composed.LogoRef );
        m_Font           = std::move( composed.Font );
        m_ComposeProblem = std::move( composed.Problem );
        m_Layout         = composed.Picture.Layout;

        const ::Desert::Core::Formats::Image2DSpecification spec = {
             .Tag        = "LoadingScreenPreview",
             .Width      = composed.Picture.Width,
             .Height     = composed.Picture.Height,
             .Format     = ::Desert::Core::Formats::ImageFormat::RGBA8F,
             .Mips       = 1u,
             .Data       = std::move( composed.Picture.Rgba ),
             .Usage      = ::Desert::Core::Formats::Image2DUsage::Image2D,
             .Properties = ::Desert::Core::Formats::Sample,
        };
        // An editor tool's image: never released by asset eviction (ThumbnailCache's reasoning).
        const Graphic::ResourceAttributionScope owned( Graphic::ResourceOwner::EditorTool );
        m_Image = Graphic::Image2D::Create( spec );
    }

    void LoadingScreenEditor::DrawPreview( const ::Desert::Project::LoadingScreenSettings& settings )
    {
        ImGui::PushID( this );
        ImGui::Checkbox( "Development stage", &m_Development );
        Utils::ImGuiUtilities::Tooltip( "Preview as a Development build: the stage line shows unless Show Stage "
                                        "is Never." );
        ImGui::PopID();

        // The tip turns as the Runtime turns it; a new tip, a changed setting or the toggle recomposes.
        const double   seconds = ImGui::GetTime();
        const uint32_t tip     = settings.Tips.empty()
                                      ? 0u
                                      : static_cast<uint32_t>( seconds / std::max( settings.TipSeconds, 0.1f ) ) %
                                         static_cast<uint32_t>( settings.Tips.size() );
        PollCompose();
        const bool stale = !m_ComposedFor.has_value() || *m_ComposedFor != settings || m_ComposedTip != tip ||
                           m_ComposedDevelopment != m_Development;
        if ( stale && !m_Job.has_value() )
            RequestCompose( settings, tip );

        const float  width = ImGui::GetContentRegionAvail().x;
        const ImVec2 size( width,
                           width * static_cast<float>( kPreviewHeight ) / static_cast<float>( kPreviewWidth ) );
        if ( !m_Image )
        {
            ImGui::Dummy( size );
            ImGui::GetWindowDrawList()->AddRectFilled( ImGui::GetItemRectMin(), ImGui::GetItemRectMax(),
                                                       IM_COL32( 0, 0, 0, 255 ) );
        }
        else
        {
            m_UIHelper.Image( m_Image, size );
            // The moving part, from the composed layout - what every painter draws over the same picture.
            const ImVec2 origin = ImGui::GetItemRectMin();
            const float  scale  = size.x / static_cast<float>( kPreviewWidth );
            const float  fill   = static_cast<float>( std::fmod( seconds, kFillSeconds ) / kFillSeconds );
            const ImU32  accent = DisplayColour( settings.Accent );
            for ( const ::Desert::UI::LoadingRect& rect :
                  ::Desert::UI::LoadingScreenMotion( m_Layout, settings, fill, seconds * 1000.0 ) )
            {
                const ImVec2 min( origin.x + static_cast<float>( rect.X ) * scale,
                                  origin.y + static_cast<float>( rect.Y ) * scale );
                const ImVec2 max( min.x + std::max( 1.0f, static_cast<float>( rect.Width ) * scale ),
                                  min.y + std::max( 1.0f, static_cast<float>( rect.Height ) * scale ) );
                ImGui::GetWindowDrawList()->AddRectFilled( min, max, accent );
            }
        }
        if ( !m_ComposeProblem.empty() )
            ImGui::TextColored( ImVec4( 1.0f, 0.45f, 0.35f, 1.0f ), "%s %s", ICON_MDI_ALERT,
                                m_ComposeProblem.c_str() );
    }
} // namespace Desert::Editor

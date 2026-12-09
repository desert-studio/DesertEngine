#include "QualityMenu.hpp"

#include <Engine/ECS/System/WindField.hpp>
#include <Engine/Runtime/ResourceRegistry.hpp>
#include <Engine/Runtime/Services/Font/FontService.hpp>
#include <Render2DCore/Text/Utf8.hpp>

#include <Common/Settings/CapabilityCatalog.hpp>

#include <algorithm>
#include <array>
#include <format>
#include <iterator>

namespace Desert::Player
{
    namespace
    {
        namespace SC = Common::Scalability;

        constexpr std::array<SC::ParameterValue, 3> kTsrHistoryPercents{ 100, 150, 200 };
        constexpr std::array<SC::ParameterValue, 4> kRenderScalePercents{ 50, 67, 75, 100 };
        constexpr std::array<std::string_view, 5>   kLevelNames{ "Low", "Medium", "High", "Epic", "Cinematic" };

        constexpr float kTextPx   = 22.0f;
        constexpr float kLinePx   = 30.0f;
        constexpr float kMarginPx = 24.0f;

        // One line of the project's default UI font from (@p left, @p top), through the font service and glyph
        // atlas a UI Text element draws with (as UI::DrawStreamingWaitOverlay's label). Returns its width in px.
        float DrawLine( Graphic::Render2D::DrawList2D& dl, const std::string& text, float left, float top,
                        const glm::vec4& colour, bool measureOnly = false )
        {
            auto* fonts = Runtime::ResourceRegistry::GetFontService();
            if ( fonts == nullptr )
                return 0.0f;
            const std::uint64_t handle = fonts->DefaultFontHandle();
            fonts->RequestGlyphs( handle, Text::Utf8Decode( text ) );
            Runtime::Font* font = fonts->Get( handle, Text::kDefaultBakePixelHeight );
            if ( font == nullptr || !font->Atlas || !font->Baked.Valid() || font->Baked.PixelHeight <= 0.0f )
                return 0.0f;
            const Text::BakedFont& baked = font->Baked;
            const float            scale = kTextPx / baked.PixelHeight;
            const float            base  = top + kTextPx;
            const void*            atlas = font->Atlas.get();
            float                  pen   = left;
            for ( std::size_t i = 0; i < text.size(); )
            {
                const auto it = baked.Glyphs.find( Text::Utf8Next( text, i ) );
                if ( it == baked.Glyphs.end() )
                    continue;
                const Text::Glyph& g = it->second;
                if ( !measureOnly && g.Width > 0.0f && g.Height > 0.0f )
                {
                    const float x0 = pen + g.OffsetX * scale;
                    const float y0 = base + g.OffsetY * scale;
                    dl.AddText( atlas, { x0, y0 }, { x0 + g.Width * scale, y0 + g.Height * scale }, { g.U0, g.V0 },
                                { g.U1, g.V1 }, colour );
                }
                pen += g.Advance * scale;
            }
            return pen - left;
        }

        std::string_view MethodName( SC::ParameterValue method )
        {
            const auto i = static_cast<std::size_t>( method );
            return i < SC::kAntiAliasingMethodNames.size() ? SC::kAntiAliasingMethodNames[i] : "?";
        }

        template <std::size_t N>
        SC::ParameterValue StepIn( const std::array<SC::ParameterValue, N>& values, SC::ParameterValue current,
                                   int direction )
        {
            // The nearest listed value at or above the current one, then one step; clamped at the ends.
            auto it  = std::lower_bound( values.begin(), values.end(), current );
            int  idx = static_cast<int>( std::distance( values.begin(), it ) );
            if ( it == values.end() || *it != current )
                idx = direction > 0 ? idx - 1 : idx;
            idx = std::clamp( idx + direction, 0, static_cast<int>( N ) - 1 );
            return values[static_cast<std::size_t>( idx )];
        }
    } // namespace

    bool QualityMenu::OnKeyPressed( Common::KeyCode key, entt::registry* scene )
    {
        if ( key == Common::KeyCode::Escape )
        {
            m_Open = !m_Open;
            return true;
        }
        if ( !m_Open )
            return false;
        const int rows = static_cast<int>( Row::Count );
        switch ( key )
        {
            case Common::KeyCode::Up:
                m_Row = ( m_Row + rows - 1 ) % rows;
                break;
            case Common::KeyCode::Down:
                m_Row = ( m_Row + 1 ) % rows;
                break;
            case Common::KeyCode::Left:
                Step( -1, scene );
                break;
            case Common::KeyCode::Right:
            case Common::KeyCode::Enter:
                Step( +1, scene );
                break;
            default:
                break;
        }
        return true;
    }

    void QualityMenu::Step( int direction, entt::registry* scene )
    {
        const SC::ResolvedQuality& now = SC::QualityState::Resolved();
        switch ( static_cast<Row>( m_Row ) )
        {
            case Row::AntiAliasing:
            {
                const auto& offered = SC::QualityState::Catalog().AntiAliasingMethods;
                if ( offered.empty() )
                    return;
                const auto current = now.As<SC::AntiAliasingMethod>( SC::Parameter::AntiAliasingMethod );
                auto       it      = std::find( offered.begin(), offered.end(), current );
                int       idx = it == offered.end() ? 0 : static_cast<int>( std::distance( offered.begin(), it ) );
                const int n   = static_cast<int>( offered.size() );
                idx           = ( idx + direction + n ) % n;
                Report( SC::QualityState::SetOverride( SC::Parameter::AntiAliasingMethod,
                                                       static_cast<SC::ParameterValue>( offered[idx] ) ) );
                break;
            }
            case Row::TsrHistory:
                Report( SC::QualityState::SetOverride(
                     SC::Parameter::TsrHistoryScreenPercentage,
                     StepIn( kTsrHistoryPercents,
                             now.As<SC::ParameterValue>( SC::Parameter::TsrHistoryScreenPercentage ),
                             direction ) ) );
                break;
            case Row::RenderScale:
                Report( SC::QualityState::SetOverride(
                     SC::Parameter::RenderScalePercent,
                     StepIn( kRenderScalePercents, now.As<SC::ParameterValue>( SC::Parameter::RenderScalePercent ),
                             direction ) ) );
                break;
            case Row::Wind:
                if ( scene != nullptr )
                    scene->set<ECS::WindSwitch>( ECS::WindSwitch{ !ECS::WindStill( *scene ) } );
                break;
            case Row::Overall:
            {
                // Every group to one level, the overrides of the rows above kept (SetAllGroups would drop them).
                SC::QualitySelection selection = SC::QualityState::Selection();
                const int            last      = static_cast<int>( SC::Level::Epic );
                const int level = std::clamp( static_cast<int>( selection.Levels[0] ) + direction, 0, last );
                selection.Levels.fill( static_cast<SC::Level>( level ) );
                Report( SC::QualityState::Apply( selection ) );
                break;
            }
            case Row::Recommended:
                SC::QualityState::ClearOverride( SC::Parameter::AntiAliasingMethod );
                SC::QualityState::ClearOverride( SC::Parameter::TsrHistoryScreenPercentage );
                Report( SC::QualityState::ClearOverride( SC::Parameter::RenderScalePercent ) );
                break;
            case Row::Count:
                break;
        }
    }

    void QualityMenu::Report( const SC::QualityState::ApplyReport& report )
    {
        if ( !report.Refused.empty() )
            m_Status = std::format( "Refused: {}", report.Refused );
        else if ( !report.NewFallbacks.empty() )
            m_Status = SC::FormatFallback( report.NewFallbacks.front() );
        else
            m_Status.clear();
    }

    std::string QualityMenu::RowText( Row row, const entt::registry* scene ) const
    {
        const SC::ResolvedQuality& now = SC::QualityState::Resolved();
        switch ( row )
        {
            case Row::AntiAliasing:
                return std::format( "Anti-aliasing      < {} >", MethodName( now.As<SC::ParameterValue>(
                                                                      SC::Parameter::AntiAliasingMethod ) ) );
            case Row::TsrHistory:
                return std::format( "TSR history        < {} % >",
                                    now.As<SC::ParameterValue>( SC::Parameter::TsrHistoryScreenPercentage ) );
            case Row::RenderScale:
                return std::format( "Render scale       < {} % >",
                                    now.As<SC::ParameterValue>( SC::Parameter::RenderScalePercent ) );
            case Row::Wind:
                if ( scene == nullptr )
                    return "Wind               < no level >";
                return std::format( "Wind               < {} >", ECS::WindStill( *scene ) ? "Off" : "On" );
            case Row::Overall:
            {
                const auto level = static_cast<std::size_t>( SC::QualityState::Selection().Levels[0] );
                return std::format( "Overall quality    < {} >",
                                    level < kLevelNames.size() ? kLevelNames[level] : std::string_view( "?" ) );
            }
            case Row::Recommended:
                return "Reset AA, history and scale to the level's values";
            case Row::Count:
                break;
        }
        return {};
    }

    void QualityMenu::Draw( Graphic::Render2D::DrawList2D& dl, float width, float height,
                            const entt::registry* scene ) const
    {
        const SC::ResolvedQuality& now = SC::QualityState::Resolved();
        const glm::vec4            white( 1.0f, 1.0f, 1.0f, 0.95f );
        if ( !m_Open )
        {
            const std::string label =
                 std::format( "{}  history {} %  scale {} %{}   [Esc]",
                              MethodName( now.As<SC::ParameterValue>( SC::Parameter::AntiAliasingMethod ) ),
                              now.As<SC::ParameterValue>( SC::Parameter::TsrHistoryScreenPercentage ),
                              now.As<SC::ParameterValue>( SC::Parameter::RenderScalePercent ),
                              scene != nullptr && ECS::WindStill( *scene ) ? "  wind off" : "" );
            const float w = DrawLine( dl, label, 0.0f, 0.0f, white, true );
            const float x = width - w - kMarginPx;
            dl.AddRectFilled( { x - 8.0f, kMarginPx - 4.0f }, { width - kMarginPx + 8.0f, kMarginPx + kLinePx },
                              glm::vec4( 0.0f, 0.0f, 0.0f, 0.55f ) );
            DrawLine( dl, label, x, kMarginPx, white );
            return;
        }

        const int   rows   = static_cast<int>( Row::Count );
        const float panelW = std::min( width - 2.0f * kMarginPx, 720.0f );
        const float panelH = kLinePx * static_cast<float>( rows + 4 );
        dl.AddRectFilled( { kMarginPx, kMarginPx }, { kMarginPx + panelW, kMarginPx + panelH },
                          glm::vec4( 0.0f, 0.0f, 0.0f, 0.72f ) );
        float       y    = kMarginPx + 10.0f;
        const float left = kMarginPx + 20.0f;
        DrawLine( dl, "GRAPHICS TEST   Up/Down row   Left/Right change   Esc close", left, y,
                  glm::vec4( 1.0f, 0.85f, 0.4f, 1.0f ) );
        y += kLinePx * 1.5f;
        for ( int r = 0; r < rows; ++r, y += kLinePx )
        {
            if ( r == m_Row )
                dl.AddRectFilled( { left - 10.0f, y - 3.0f }, { kMarginPx + panelW - 10.0f, y + kLinePx - 3.0f },
                                  glm::vec4( 1.0f, 1.0f, 1.0f, 0.16f ) );
            DrawLine( dl, RowText( static_cast<Row>( r ), scene ), left, y, white );
        }
        if ( !m_Status.empty() )
            DrawLine( dl, m_Status, left, y + kLinePx * 0.3f, glm::vec4( 1.0f, 0.5f, 0.4f, 1.0f ) );
        (void)height;
    }
} // namespace Desert::Player

#include <Engine/Core/SceneUpgrade/Steps/V81LoadingScreen.hpp>

#include <Engine/Core/SceneUpgrade/Steps/StepEdits.hpp>

#include <algorithm>
#include <array>
#include <format>
#include <string>

namespace Desert::Core
{
    namespace
    {
        using UpgradeEdits::NumberOf;

        constexpr const char* kSprite   = "SplashSprite";
        constexpr const char* kDuration = "SplashDuration";
        constexpr const char* kFade     = "SplashFade";
        constexpr std::array  kRetiredSplashKeys{ kSprite, kDuration, kFade };

        // The text member @p key of @p ref, or "" when it is absent or not text.
        std::string TextOf( const rfl::Generic::Object& ref, const char* key )
        {
            const auto value = ref.get( key );
            if ( !value.has_value() )
                return {};
            return value.value().to_string().value_or( std::string() );
        }

        bool IsRetired( const std::string& key )
        {
            return std::ranges::find_if( kRetiredSplashKeys, [&key]( const char* retired )
                                         { return key == retired; } ) != kRetiredSplashKeys.end();
        }
    } // namespace

    LoadingScreenReport MigrateLoadingScreenV80ToV81( std::optional<rfl::Generic>& settings,
                                                      const std::string_view       name )
    {
        LoadingScreenReport report;
        if ( !settings.has_value() )
            return report;
        const auto stated = settings.value().to_object();
        if ( !stated.has_value() )
            return report;
        const rfl::Generic::Object& block = stated.value();

        // The sprite as the reflected writer states a texture slot: {Guid, Path}. Set = a non-empty Path or Guid.
        std::optional<rfl::Generic::Object> sprite;
        if ( const auto value = block.get( kSprite ); value.has_value() )
        {
            if ( const auto ref = value.value().to_object(); ref.has_value() )
            {
                if ( !TextOf( ref.value(), "Path" ).empty() || !TextOf( ref.value(), "Guid" ).empty() )
                    sprite = ref.value();
            }
            else if ( const auto text = value.value().to_string(); !text.has_value() || !text.value().empty() )
            {
                report.Refused.push_back( std::format( "{}: Settings.SplashSprite is stated but not as {{Guid, "
                                                       "Path}}; restate it as the texture's reference first",
                                                       name ) );
                return report;
            }
        }
        if ( sprite.has_value() && block.get( "LoadingScreen" ).has_value() )
        {
            report.Refused.push_back( std::format( "{}: Settings states both a SplashSprite and a LoadingScreen; "
                                                   "the sprite would overwrite the stated screen - drop one",
                                                   name ) );
            return report;
        }

        rfl::Generic::Object out;
        for ( const auto& [key, value] : block )
        {
            if ( !IsRetired( key ) )
            {
                out[key] = value;
                continue;
            }
            ++report.Dropped;
            if ( key != kSprite || !sprite.has_value() )
                continue;

            // The override stands where the sprite stood; the migrator's canonical pass states the rest.
            rfl::Generic::Object background;
            background["Guid"] = rfl::Generic( TextOf( sprite.value(), "Guid" ) );
            background["Path"] = rfl::Generic( TextOf( sprite.value(), "Path" ) );
            rfl::Generic::Object screen;
            screen["Background"] = rfl::Generic( std::move( background ) );
            if ( const auto duration = block.get( kDuration ); duration.has_value() )
                if ( const auto seconds = NumberOf( duration.value() ); seconds.has_value() )
                    screen["MinimumSeconds"] = rfl::Generic( seconds.value() );
            if ( const auto fade = block.get( kFade ); fade.has_value() )
                if ( const auto seconds = NumberOf( fade.value() ); seconds.has_value() )
                    screen["FadeOut"] = rfl::Generic( seconds.value() );
            rfl::Generic::Object loading;
            loading["Override"]  = rfl::Generic( true );
            loading["Screen"]    = rfl::Generic( std::move( screen ) );
            out["LoadingScreen"] = rfl::Generic( std::move( loading ) );
            report.Overridden    = true;
        }
        if ( report.Dropped > 0 )
            settings = rfl::Generic( std::move( out ) );
        return report;
    }

    StepOutcome RunLoadingScreen( UpgradeContext& )
    {
        StepOutcome outcome;
        outcome.Summary = "records unchanged (the settings block's SplashSprite / SplashDuration / SplashFade "
                          "become LoadingScreen in SceneMigrator)";
        return outcome;
    }
} // namespace Desert::Core

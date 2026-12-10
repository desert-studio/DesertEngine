#include <Engine/Core/SceneLoadingScreenRead.hpp>

#include <Engine/Reflection/ReflectionRegistry.hpp>
#include <Engine/Reflection/ReflectionSerializer.hpp>

namespace Desert::Core
{
    Project::LoadingScreenOverride ReadLoadingScreenOverride( const Common::Json::Node& settings,
                                                              std::vector<std::string>& errors )
    {
        Project::LoadingScreenOverride sceneOverride;
        const auto                     screen = settings.Find( "LoadingScreen" );
        if ( !screen )
            return sceneOverride;
        const Reflection::TypeInfo* const type =
             Reflection::ReflectionRegistry::Get().Find( "LoadingScreenOverride" );
        if ( type == nullptr )
        {
            errors.push_back( "LoadingScreenOverride is not a reflected type of this build: the scene's loading "
                              "screen cannot be read" );
            return sceneOverride;
        }
        // The wrong-type rule (ReflectionSerializer.hpp): a bad value keeps its default and is named.
        Common::Json::Issues issues;
        Reflection::DeserializeReflected( *type, &sceneOverride, *screen, issues );
        for ( const Common::Json::Issue& issue : issues )
            errors.push_back( Common::Json::Describe( issue ) );
        return sceneOverride;
    }
} // namespace Desert::Core

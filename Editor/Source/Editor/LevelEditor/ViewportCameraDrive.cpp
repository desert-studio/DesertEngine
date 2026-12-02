#include "Editor/LevelEditor/ViewportCameraDrive.hpp"

#include "Editor/Core/ViewportCameraProperties.hpp"
#include "Editor/LevelEditor/ShotDirector.hpp"

#include <Engine/Core/Camera.hpp>

#include <glm/glm.hpp>

#include <algorithm>
#include <cmath>

namespace Desert::Editor
{
    void ViewportCameraDrive::Step( ::Desert::Core::EditorCamera& camera ) const
    {
        if ( !Moves() )
            return;
        const float     angle   = glm::radians( SpinDegreesPerFrame );
        const float     c       = std::cos( angle );
        const float     s       = std::sin( angle );
        const glm::vec3 forward = camera.GetDirection();
        glm::vec3       turned( c * forward.x + s * forward.z, forward.y, -s * forward.x + c * forward.z );
        const glm::vec2 turnedHeading( turned.x, turned.z );
        if ( TiltDegreesPerFrame != 0.0f && glm::length( turnedHeading ) > 1e-4f )
        {
            // Pitch is measured from the ground plane, so the heading is kept and only the elevation moves.
            const float     limit = glm::radians( kViewportCameraMaxPitch );
            const float     pitch = std::asin( glm::clamp( glm::normalize( turned ).y, -1.0f, 1.0f ) );
            const float     next  = glm::clamp( pitch + glm::radians( TiltDegreesPerFrame ), -limit, limit );
            const glm::vec2 flat  = glm::normalize( turnedHeading ) * std::cos( next );
            turned                = glm::vec3( flat.x, std::sin( next ), flat.y );
        }
        glm::vec3       position = camera.GetPosition();
        const glm::vec2 heading( forward.x, forward.z );
        if ( glm::length( heading ) > 1e-4f )
        {
            const glm::vec2 step = glm::normalize( heading ) * GlideCmPerFrame;
            position += glm::vec3( step.x, 0.0f, step.y );
        }
        PlaceEditorCamera( camera, position, turned );
    }
} // namespace Desert::Editor

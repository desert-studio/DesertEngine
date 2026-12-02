#pragma once

// LWC PROBE (WP-STRESS-FLY): how far from its world position the CURRENT float path puts an entity, in mm.
// Measures, never corrects. Implemented by Editor/Source/Editor/LevelEditor/LwcProbe.cpp; called by the control op
// `lwc-probe <entity>`. The later WP-LWC card (double end to end, camera-relative rendering) is not designed here.
//
// Render round trip, as the GPU does it (Vertex_Static.glslh:106 worldPos = world * vec4(a_Position, 1),
// :150 Clip = cameraUB.ViewProjection * worldPos), every step in float: world matrix (float, from the transform)
// x each of the 8 corners of the mesh's local bounds -> clip with ViewFrame::ViewProjection (unjittered,
// ViewFrame.hpp:217). Recovered in double: InvViewProjection(double of the same matrix) x clip / w.
// Reference: the same corner through the entity's transform in double. Error = max |recovered - reference| over
// the corners, mm.
// Physics: |double(PhysicsWorld::GetPosition(body)) - double(entity world translation)| after the body rested
// >= kRestSteps fixed steps (IsActive == false), mm; plus the drift of the body over those steps, mm.

#include <array>
#include <cstdint>
#include <string>

#include <glm/mat4x4.hpp>
#include <glm/vec3.hpp>
#include <glm/ext/matrix_double4x4.hpp>
#include <glm/ext/vector_double3.hpp>

#include <Common/Core/ResultStr.hpp>

namespace Desert::Core
{
    class Scene;
}
namespace Desert::Graphic
{
    class SceneRenderer;
}

namespace Desert::Editor::LwcProbe
{
    inline constexpr uint32_t kRestSteps = 60;

    struct RenderInput
    {
        glm::mat4                World{ 1.0f };          // what the renderer uploads (float)
        glm::dmat4               WorldExact{ 1.0 };      // the same transform composed in double
        std::array<glm::vec3, 8> LocalCorners{};         // mesh local bounds corners, cm
        glm::mat4                ViewProjection{ 1.0f }; // ViewFrame::ViewProjection, unjittered
    };

    // Pure: the max corner error, mm. A degenerate clip (w <= 0, the probe behind the camera) is an error value.
    [[nodiscard]] Common::ResultStr<double> RenderRoundTripMm( const RenderInput& input );

    struct Report
    {
        uint64_t  Entity = 0;
        glm::dvec3 World{ 0.0 };          // entity world translation, cm
        double    DistanceFromOriginM = 0.0;
        double    RenderMm  = 0.0;
        double    PhysicsMm = 0.0;
        double    PhysicsDriftMm = 0.0;   // body movement over the rest window
        bool      BodyAsleep = false;
    };

    // Reads the live Play scene, the renderer's last ViewFrame and the scene's PhysicsWorld. Errors as values:
    // no such entity, no mesh bounds, no runtime body, no view frame.
    [[nodiscard]] Common::ResultStr<Report> Measure( Core::Scene& scene, const Graphic::SceneRenderer& renderer,
                                                     uint64_t entityId );

    // "[LWC] entity <id> at <x>,<y>,<z> cm (<d> m from origin) render <mm> mm physics <mm> mm drift <mm> mm asleep 0|1"
    [[nodiscard]] std::string Line( const Report& report );
} // namespace Desert::Editor::LwcProbe

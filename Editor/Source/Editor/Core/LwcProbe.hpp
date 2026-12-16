#pragma once

// LWC PROBE (WP-STRESS-FLY): how far from its world position the CURRENT float path puts an entity, in mm.
// Measures, never corrects. Implemented by Editor/Source/Editor/LevelEditor/LwcProbe.cpp; called by the control op
// `lwc-probe <entity>`. The later WP-LWC card (double end to end, camera-relative rendering) is not designed here.
//
// Render round trip, as the GPU does it (Vertex_Static.glslh:106 worldPos = world * vec4(a_Position, 1),
// :150 Clip = cameraUB.ViewProjection * worldPos), every step in float: world matrix (float, from the transform)
// x each of the 8 corners of the mesh's local bounds -> clip with the caller's unjittered ViewProjection.
// Recovered in double: InvViewProjection(double of the same matrix) x clip / w. Reference: the same corner through
// the entity's transform in double. Error = max |recovered - reference| over the corners, mm.
// The ViewProjection comes from the CALLER, never from SceneRenderer::GetViewFrame(): the view frame is null
// outside the renderer's OnUpdate (SceneRenderer.hpp:823-829, SceneRenderer.cpp:2080) and the control op runs
// outside it. The caller (PlaySession::ProbeLwc) passes the active camera's unjittered ViewProjection, read the
// way FrameLogRecorder reads the active camera.
// Physics, read-only (the world is never stepped by the probe): PhysicsMm = |double(PhysicsWorld::GetPosition(body))
// - double(entity world translation)|, mm; PhysicsDriftMm = |GetPosition(body) - GetInterpolatedPosition(body)|, mm;
// BodyAsleep = !IsActive(body).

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

namespace Desert::Editor::LwcProbe
{
    struct RenderInput
    {
        glm::mat4                World{ 1.0f };          // what the renderer uploads (float)
        glm::dmat4               WorldExact{ 1.0 };      // the same transform composed in double
        std::array<glm::vec3, 8> LocalCorners{};         // mesh local bounds corners, cm
        glm::mat4                ViewProjection{ 1.0f }; // the caller's camera ViewProjection, unjittered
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
        double    PhysicsDriftMm = 0.0;   // |GetPosition - GetInterpolatedPosition| of the body
        bool      BodyAsleep = false;
    };

    // Reads the live Play scene and its PhysicsWorld without stepping it; viewProjection is the active camera's
    // unjittered ViewProjection, supplied by the caller. Errors as values: no such entity, no mesh bounds,
    // no runtime body, a degenerate clip (the probe behind the camera).
    [[nodiscard]] Common::ResultStr<Report> Measure( ::Desert::Core::Scene& scene, const glm::mat4& viewProjection,
                                                     uint64_t entityId );

    // "[LWC] entity <id> at <x>,<y>,<z> cm (<d> m from origin) render <mm> mm physics <mm> mm drift <mm> mm asleep 0|1"
    [[nodiscard]] std::string Line( const Report& report );
} // namespace Desert::Editor::LwcProbe

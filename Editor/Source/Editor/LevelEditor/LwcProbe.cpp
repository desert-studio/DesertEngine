#include "Editor/Core/LwcProbe.hpp"

#include "Editor/LevelEditor/ScenePrimitiveBounds.hpp"

#include <Common/Core/UUID.hpp>

#include <Engine/Assets/Mesh/MeshAsset.hpp>
#include <Engine/Core/Scene.hpp>
#include <Engine/ECS/Entity.hpp>
#include <Engine/ECS/RelationshipComponent.hpp>
#include <Engine/ECS/StaticMeshComponent.hpp>
#include <Engine/ECS/System/PhysicsECSSystem.hpp>
#include <Engine/ECS/TransformComponent.hpp>
#include <Engine/Geometry/DynamicMesh.hpp>
#include <Engine/Geometry/MeshBounds.hpp>
#include <Engine/Graphic/SceneRenderer.hpp>
#include <Engine/Graphic/View/ViewFrame.hpp>
#include <Engine/Physics/RigidBodyComponent.hpp>
#include <Engine/Runtime/ResourceRegistry.hpp>
#include <Engine/Runtime/Services/Mesh/MeshService.hpp>
#include <PhysicsCore/PhysicsWorld.hpp>

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>

#include <algorithm>
#include <format>
#include <vector>

namespace Desert::Editor::LwcProbe
{
    namespace
    {
        constexpr double kMmPerCm = 10.0;
        constexpr double kCmPerM  = 100.0;

        // The 8 corners of a local box, bit 0 = x, bit 1 = y, bit 2 = z at Max (Geometry::TransformBounds' order).
        std::array<glm::vec3, 8> BoxCorners( const Common::Math::AABB& box )
        {
            std::array<glm::vec3, 8> corners{};
            for ( int corner = 0; corner < 8; ++corner )
                corners[corner] = glm::vec3( ( corner & 1 ) != 0 ? box.Max.x : box.Min.x,
                                             ( corner & 2 ) != 0 ? box.Max.y : box.Min.y,
                                             ( corner & 4 ) != 0 ? box.Max.z : box.Min.z );
            return corners;
        }

        // The submeshes the renderer draws for a static mesh, in MeshECSSystem's precedence (an edited runtime
        // mesh, then a primitive, then the asset behind the handle) — the same order MeasureScenePrimitives
        // reads. Null when none is readable (the asset is not resident yet).
        const std::vector<Submesh>* StaticSubmeshes( const ECS::StaticMeshComponent& mesh )
        {
            if ( mesh.GetRuntimeMesh() )
                return &mesh.GetRuntimeMesh()->GetSubmeshes();
            if ( mesh.GetPrimitive().has_value() )
                return SharedPrimitiveSubmeshes( *mesh.GetPrimitive() );
            if ( mesh.GetMeshHandle() != 0u )
            {
                const auto* asset = Runtime::ResourceRegistry::GetMeshService()->GetAsset( mesh.GetMeshHandle() );
                return asset != nullptr ? &asset->GetSubmeshes() : nullptr;
            }
            return nullptr;
        }

        // A LocalTransform composed in double, the same TRS order as LocalTransform::GetTransform
        // (translate * rotate(quat of the Euler angles) * scale), so only the precision differs.
        glm::dmat4 LocalExact( const ECS::LocalTransform& local )
        {
            const glm::dquat rotation( glm::dvec3( local.Rotation ) );
            return glm::translate( glm::dmat4( 1.0 ), glm::dvec3( local.Translation ) ) *
                   glm::mat4_cast( rotation ) * glm::scale( glm::dmat4( 1.0 ), glm::dvec3( local.Scale ) );
        }

        // The entity's world transform in double: every transformed ancestor's local, root first — the chain
        // ECS::UpdateWorldTransforms composes in float (an ancestor without a TransformComponent adds nothing).
        glm::dmat4 WorldExact( const entt::registry& registry, entt::entity entity )
        {
            std::vector<const ECS::LocalTransform*> chain;
            for ( entt::entity at = entity; at != entt::null && registry.valid( at ); )
            {
                if ( const auto* transform = registry.try_get<ECS::TransformComponent>( at ) )
                    chain.push_back( &transform->GetLocal() );
                const auto* relation = registry.try_get<ECS::RelationshipComponent>( at );
                at                   = relation != nullptr ? relation->Parent : entt::null;
            }
            glm::dmat4 world( 1.0 );
            for ( auto local = chain.rbegin(); local != chain.rend(); ++local )
                world = world * LocalExact( **local );
            return world;
        }

        double LengthMm( const glm::dvec3& deltaCm )
        {
            return glm::length( deltaCm ) * kMmPerCm;
        }
    } // namespace

    Common::ResultStr<double> RenderRoundTripMm( const RenderInput& input )
    {
        const glm::dmat4 invViewProjection = glm::inverse( glm::dmat4( input.ViewProjection ) );
        double           maxErrorMm        = 0.0;
        for ( const glm::vec3& corner : input.LocalCorners )
        {
            // The GPU's path, every step in float (Vertex_Static.glslh:106 worldPos, :150 Clip).
            const glm::vec4 world = input.World * glm::vec4( corner, 1.0f );
            const glm::vec4 clip  = input.ViewProjection * world;
            if ( !( clip.w > 0.0f ) )
                return Common::MakeError<double>( std::format( "LWC probe: corner ({}, {}, {}) cm has clip w = {} "
                                                               "- the probe is behind the camera or on its "
                                                               "plane, no screen position to recover",
                                                               corner.x, corner.y, corner.z, clip.w ) );

            // Recovered in double from the float clip; the reference is the same corner through the double world.
            const glm::dvec4 recovered = invViewProjection * glm::dvec4( clip );
            const glm::dvec3 position  = glm::dvec3( recovered ) / recovered.w;
            const glm::dvec3 reference = glm::dvec3( input.WorldExact * glm::dvec4( glm::dvec3( corner ), 1.0 ) );
            maxErrorMm                 = std::max( maxErrorMm, LengthMm( position - reference ) );
        }
        return Common::MakeSuccess( maxErrorMm );
    }

    Common::ResultStr<Report> Measure( Core::Scene& scene, const Graphic::SceneRenderer& renderer,
                                       const uint64_t entityId )
    {
        // Every input is checked before the rest window steps the world, so a refused probe changes nothing.
        const auto found = scene.FindEntityByID( Common::UUID( entityId ) );
        if ( !found.has_value() )
            return Common::MakeError<Report>(
                 std::format( "LWC probe: no entity {} in the Play scene", entityId ) );
        const entt::entity handle   = found->get().GetHandle();
        auto&              registry = scene.GetRegistry();

        const auto* transform = registry.try_get<ECS::TransformComponent>( handle );
        if ( transform == nullptr )
            return Common::MakeError<Report>(
                 std::format( "LWC probe: entity {} has no transform to measure", entityId ) );
        const auto* mesh = registry.try_get<ECS::StaticMeshComponent>( handle );
        if ( mesh == nullptr )
            return Common::MakeError<Report>(
                 std::format( "LWC probe: entity {} has no static mesh, so no bounds to put through the "
                              "render path",
                              entityId ) );
        const std::vector<Submesh>* submeshes = StaticSubmeshes( *mesh );
        if ( submeshes == nullptr )
            return Common::MakeError<Report>( std::format(
                 "LWC probe: entity {}'s mesh is not resident, its bounds cannot be read", entityId ) );
        const Common::Math::AABB local = Geometry::LocalBounds( *submeshes );
        if ( Geometry::IsEmpty( local ) )
            return Common::MakeError<Report>(
                 std::format( "LWC probe: entity {}'s mesh has no submesh bounds", entityId ) );

        const Graphic::ViewFrame* view = renderer.GetViewFrame();
        if ( view == nullptr )
            return Common::MakeError<Report>(
                 "LWC probe: the renderer has no view frame (SceneRenderer::GetViewFrame answers only while it "
                 "draws a frame)" );

        const auto* rigidBody = registry.try_get<ECS::RigidBodyComponent>( handle );
        if ( rigidBody == nullptr || rigidBody->RuntimeBody == Physics::kInvalidBody )
            return Common::MakeError<Report>( std::format(
                 "LWC probe: entity {} has no runtime physics body (a RigidBody created on Play)", entityId ) );
        const auto*            physicsSystem = scene.FindSystem<ECS::PhysicsECSSystem>();
        Physics::PhysicsWorld* world = physicsSystem != nullptr ? physicsSystem->GetPhysicsWorld() : nullptr;
        if ( world == nullptr )
            return Common::MakeError<Report>( "LWC probe: the scene has no physics world (Play is not running)" );

        // Render: the float matrices the renderer uploads against the same transform in double.
        RenderInput input;
        input.World                              = transform->GetWorldTransform();
        input.WorldExact                         = WorldExact( registry, handle );
        input.LocalCorners                       = BoxCorners( local );
        input.ViewProjection                     = view->ViewProjection;
        const Common::ResultStr<double> renderMm = RenderRoundTripMm( input );
        if ( !renderMm.IsSuccess() )
            return Common::MakeError<Report>( renderMm.GetError() );

        // Physics: the rest window. The whole world takes kRestSteps fixed steps (one Step call per step, as the
        // physics system banks a 60 Hz frame), so the body rests among the same neighbours it rests on in Play;
        // its drift is how far those steps moved it, its error how far it then sits from the entity's transform.
        const uint64_t  stepsStart = world->GetStepCount();
        const glm::vec3 restStart  = world->GetPosition( rigidBody->RuntimeBody );
        for ( uint32_t call = 0; call < 2u * kRestSteps && world->GetStepCount() - stepsStart < kRestSteps;
              ++call )
            world->Step( Physics::kFixedStepSeconds );
        const uint64_t stepsTaken = world->GetStepCount() - stepsStart;
        if ( stepsTaken < kRestSteps )
            return Common::MakeError<Report>( std::format(
                 "LWC probe: the physics world took {} of the {} rest steps", stepsTaken, kRestSteps ) );
        const glm::vec3 restEnd = world->GetPosition( rigidBody->RuntimeBody );

        Report report;
        report.Entity              = entityId;
        report.World               = glm::dvec3( input.WorldExact[3] );
        report.DistanceFromOriginM = glm::length( report.World ) / kCmPerM;
        report.RenderMm            = renderMm.GetValue();
        report.PhysicsMm           = LengthMm( glm::dvec3( restEnd ) - report.World );
        report.PhysicsDriftMm      = LengthMm( glm::dvec3( restEnd ) - glm::dvec3( restStart ) );
        report.BodyAsleep          = !world->IsActive( rigidBody->RuntimeBody );
        return Common::MakeSuccess( report );
    }

    std::string Line( const Report& report )
    {
        return std::format( "[LWC] entity {} at {:.1f},{:.1f},{:.1f} cm ({:.1f} m from origin) render {:.4f} mm "
                            "physics {:.4f} mm drift {:.4f} mm asleep {}",
                            report.Entity, report.World.x, report.World.y, report.World.z,
                            report.DistanceFromOriginM, report.RenderMm, report.PhysicsMm, report.PhysicsDriftMm,
                            report.BodyAsleep ? 1 : 0 );
    }
} // namespace Desert::Editor::LwcProbe

#include <Engine/ECS/System/FoliageCollision.hpp>
#include <Engine/ECS/System/ColliderMesh.hpp>
#include <Engine/ECS/InstancedStaticMeshComponent.hpp>
#include <Engine/ECS/TagComponent.hpp>
#include <Engine/Assets/Mesh/StaticMeshAsset.hpp>
#include <Engine/Assets/Serialization/FoliageType.hpp>
#include <Engine/Core/ModuleHooks.hpp>
#include <Engine/Physics/ColliderComponent.hpp>
#include <Engine/Physics/RigidBodyComponent.hpp>
#include <Engine/Runtime/ResourceRegistry.hpp>
#include <Engine/Runtime/Services/Mesh/MeshService.hpp>
#include <Engine/World/Foliage/FoliageComponent.hpp>
#include <Common/Core/Logger.hpp>

#include <algorithm>
#include <cstdint>
#include <format>
#include <string>
#include <vector>

namespace Desert::ECS
{
    namespace
    {
        [[nodiscard]] const char* BodyTypeName( Physics::BodyType type )
        {
            switch ( type )
            {
                case Physics::BodyType::Static:
                    return "Static";
                case Physics::BodyType::Dynamic:
                    return "Dynamic";
                case Physics::BodyType::Kinematic:
                    return "Kinematic";
            }
            return "unknown";
        }
    } // namespace

    FoliageCollision::~FoliageCollision()
    {
        Detach();
        for ( const auto& [entity, body] : m_Bodies )
            m_World->RemoveBody( body.Body );
    }

    void FoliageCollision::Attach( entt::registry& registry )
    {
        if ( m_Registry == &registry )
            return;
        Detach();
        registry.on_destroy<FoliageComponent>().connect<&FoliageCollision::OnOwnerDestroyed>( this );
        registry.on_destroy<RigidBodyComponent>().connect<&FoliageCollision::OnOwnerDestroyed>( this );
        m_Registry = &registry;
    }

    void FoliageCollision::Detach()
    {
        if ( m_Registry == nullptr )
            return;
        m_Registry->on_destroy<FoliageComponent>().disconnect( this );
        m_Registry->on_destroy<RigidBodyComponent>().disconnect( this );
        m_Registry = nullptr;
    }

    void FoliageCollision::OnOwnerDestroyed( entt::registry&, entt::entity entity )
    {
        Release( entity );
    }

    void FoliageCollision::Release( entt::entity entity )
    {
        const auto found = m_Bodies.find( entity );
        if ( found == m_Bodies.end() )
            return;
        m_World->RemoveBody( found->second.Body );
        m_Bodies.erase( found );
    }

    Physics::BodyHandle FoliageCollision::BodyOf( entt::entity entity ) const
    {
        const auto found = m_Bodies.find( entity );
        return found == m_Bodies.end() ? Physics::kInvalidBody : found->second.Body;
    }

    bool FoliageCollision::IsBuilt( entt::entity entity, const InstancedStaticMeshComponent& ism,
                                    const BodySource& source ) const
    {
        const auto found = m_Bodies.find( entity );
        if ( found == m_Bodies.end() )
            return false;
        const InstancedBody& body = found->second;
        return body.Revision == ism.GetInstanceRevision() && body.Mesh == ism.GetMeshHandle() &&
               body.Shape == source.Shape && body.Type == source.Type && body.Profile == source.Profile &&
               body.Friction == source.Friction && body.Restitution == source.Restitution &&
               body.WithCollider == source.WithCollider;
    }

    void FoliageCollision::Build( entt::entity entity, const InstancedStaticMeshComponent& ism,
                                  const BodySource& source, std::string_view what )
    {
        auto*                    meshes = Runtime::ResourceRegistry::GetMeshService();
        const Assets::MeshAsset* asset  = meshes ? meshes->GetAsset( ism.GetMeshHandle() ) : nullptr;
        if ( asset == nullptr )
            return; // the mesh is still loading: the old body (if any) stands until the new one is built

        InstancedBody body;
        body.Revision     = ism.GetInstanceRevision();
        body.Mesh         = ism.GetMeshHandle();
        body.Shape        = source.Shape;
        body.Type         = source.Type;
        body.Profile      = source.Profile;
        body.Friction     = source.Friction;
        body.Restitution  = source.Restitution;
        body.WithCollider = source.WithCollider;

        const auto refuse = [&]( const std::string& why )
        {
            LOG_ERROR( "[Physics] {} ({} instances) does not collide: {}", what,
                       ism.GetInstanceTransforms().size(), why );
            body.Refused = true;
        };

        const auto* staticAsset = dynamic_cast<const Assets::StaticMeshAsset*>( asset );
        auto        profile     = m_World->GetCollisionProfiles().Resolve( body.Profile );
        if ( source.WithCollider )
            refuse( "it also has a Collider, which makes it one ordinary body (PhysicsECSSystem), not one per "
                    "instance; remove the Collider to collide per instance" );
        else if ( source.Type != Physics::BodyType::Static )
            refuse( std::format( "its RigidBody is {}; instances are one static body, so the type must be Static",
                                 BodyTypeName( source.Type ) ) );
        else if ( staticAsset == nullptr )
            refuse( "its mesh is skinned; instances collide with a static mesh" );
        else if ( !profile )
            refuse( profile.GetError() );
        else
        {
            const ColliderMesh collider =
                 BuildColliderMesh( staticAsset->GetVertices(), staticAsset->GetIndices(), glm::vec3( 1.0f ) );
            Physics::InstancedStaticBodyDesc desc;
            desc.Shape       = source.Shape;
            desc.MeshPoints  = collider.Points;
            desc.MeshIndices = collider.Indices;
            desc.Instances   = ism.GetInstanceTransforms();
            desc.Friction    = source.Friction;
            desc.Restitution = source.Restitution;
            desc.Profile     = profile.GetValue();
            auto created     = m_World->CreateInstancedStaticBody( desc );
            if ( created )
                body.Body = created.GetValue();
            else
                refuse( created.GetError() );
        }

        Release( entity );
        m_Bodies.emplace( entity, body );
    }

    void FoliageCollision::Sync( entt::registry& registry )
    {
        const Core::FoliageTypeLookup types = Core::ModuleHooks().FoliageTypes;

        std::vector<entt::entity>& live = m_Live;
        live.clear();

        // Foliage fields: the type owns how its instances collide.
        auto fields = registry.view<FoliageComponent, InstancedStaticMeshComponent>();
        for ( const entt::entity entity : fields )
        {
            const auto& foliage = fields.get<FoliageComponent>( entity );
            const auto& ism     = fields.get<InstancedStaticMeshComponent>( entity );

            const Assets::Serialization::FoliageTypeData* type = types ? types( foliage.FoliageType ) : nullptr;
            if ( type == nullptr )
            {
                // Still being read (or failed, said by the service): keep what stands until the type is known.
                if ( m_Bodies.contains( entity ) )
                    live.push_back( entity );
                continue;
            }
            if ( type->IsPrefab() || !type->Collision.Enabled || ism.GetInstanceTransforms().empty() ||
                 ism.GetMeshHandle().IsNull() )
                continue; // no body: swept below

            live.push_back( entity );
            BodySource source;
            source.Shape   = type->Collision.Shape == Assets::Serialization::FoliageCollisionShape::Mesh
                                  ? Physics::ShapeType::Mesh
                                  : Physics::ShapeType::ConvexHull;
            source.Profile = type->Collision.Profile;
            if ( !IsBuilt( entity, ism, source ) )
                Build( entity, ism, source, std::format( "the foliage field of type '{}'", type->Mesh.Path ) );
        }

        // Every other instanced mesh with a RigidBody (scattered rocks): the RigidBody owns how it collides. A
        // foliage field's collision is its type's (above), never a RigidBody's.
        auto bodies = registry.view<InstancedStaticMeshComponent, RigidBodyComponent>();
        for ( const entt::entity entity : bodies )
        {
            if ( registry.has<FoliageComponent>( entity ) )
                continue;
            const auto& ism = bodies.get<InstancedStaticMeshComponent>( entity );
            if ( ism.GetInstanceTransforms().empty() || ism.GetMeshHandle().IsNull() )
                continue; // no body: swept below
            const auto& rb = bodies.get<RigidBodyComponent>( entity );

            live.push_back( entity );
            BodySource source;
            source.Shape        = Physics::ShapeType::Mesh;
            source.Type         = rb.Data.Type;
            source.Profile      = rb.Data.CollisionProfile;
            source.Friction     = rb.Data.Friction;
            source.Restitution  = rb.Data.Restitution;
            source.WithCollider = registry.has<ColliderComponent>( entity );
            if ( IsBuilt( entity, ism, source ) )
                continue;
            const auto* tag = registry.try_get<TagComponent>( entity );
            Build( entity, ism, source,
                   tag != nullptr ? std::format( "the instanced mesh '{}'", tag->Tag )
                                  : std::format( "the instanced mesh of entity {}", static_cast<uint32_t>( entity ) ) );
        }

        std::sort( live.begin(), live.end() );
        // An entity that left both views (its type stopped colliding, its RigidBody or instances went) loses its
        // body.
        for ( auto it = m_Bodies.begin(); it != m_Bodies.end(); )
        {
            if ( std::binary_search( live.begin(), live.end(), it->first ) )
            {
                ++it;
                continue;
            }
            m_World->RemoveBody( it->second.Body );
            it = m_Bodies.erase( it );
        }
    }
} // namespace Desert::ECS

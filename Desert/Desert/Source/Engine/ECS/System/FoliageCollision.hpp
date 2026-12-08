#pragma once

// INSTANCES AS JOLT SEES THEM (FOLIAGE-COLLISION, NAMAQ-PAWN). UE gives every instance of a
// UInstancedStaticMeshComponent an FBodyInstance built from the mesh's BodySetup, under the profile its owner
// states, and those bodies live and unload with the component — in a partitioned world, with the cell's actor.
//
// Ours: ONE static body per instanced entity, a compound of the mesh's one cooked shape placed once per instance
// (PhysicsWorld::CreateInstancedStaticBody). One broadphase entry per entity instead of one per instance; the body
// follows the entity: a cell streamed out destroys it and so the body, one streamed in gets one on the next Sync.
// Two kinds of entity carry such a body, each with ONE owner of how it collides:
//  - a foliage field (a type in one World Partition cell, FoliageCells.hpp): its type's Collision
//    (FoliageType.hpp: Enabled, Profile, Shape) through the FoliageTypeService;
//  - any other InstancedStaticMesh entity with a RigidBody (scattered rocks): the RigidBody — Static only, its
//    CollisionProfile, Friction and Restitution, the render triangles as the shape (UE "complex as simple"; a
//    static body needs no volume).
// An InstancedStaticMesh entity with a RigidBody AND a Collider is an ordinary body, not an instanced one
// (PhysicsECSSystem builds the Collider's one primitive at the entity, or refuses a Mesh / ConvexHull Collider
// without a StaticMesh): Sync refuses its instances by name, once.
//
// WHAT IT READS. The instances from the InstancedStaticMeshComponent (world matrices), the mesh from the
// MeshService. A body is rebuilt when its instances move (GetInstanceRevision), when what it collides by
// (BodySource) changes, or when its mesh does; it is never compared instance by instance.

#include <PhysicsCore/PhysicsWorld.hpp>
#include <PhysicsCore/PhysicsTypes.hpp>
#include <Engine/Assets/Common.hpp>

#include <Common/Core/Entt.hpp>

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace Desert::ECS
{
    class InstancedStaticMeshComponent;

    class FoliageCollision final
    {
    public:
        explicit FoliageCollision( Physics::PhysicsWorld& world ) : m_World( &world )
        {
        }
        ~FoliageCollision();

        FoliageCollision( const FoliageCollision& )            = delete;
        FoliageCollision& operator=( const FoliageCollision& ) = delete;

        /// Removes an entity's body when the entity, its FoliageComponent or its RigidBodyComponent is destroyed.
        /// Idempotent.
        void Attach( entt::registry& registry );
        void Detach();

        /**
         * @brief One pass: every foliage field whose type collides and every instanced mesh with a static
         * RigidBody has a body of its current instances, and no other entity has one. A field whose type or mesh
         * is still being read waits for it; one refused (an unknown profile, a mesh Jolt cannot cook, a RigidBody
         * that is not Static) says why once per state and has no body.
         */
        void Sync( entt::registry& registry );

        /// The body standing for @p entity's instances, or kInvalidBody.
        [[nodiscard]] Physics::BodyHandle BodyOf( entt::entity entity ) const;

    private:
        /// What an entity's instances collide by, whoever owns it (the foliage type, the RigidBody), read in place
        /// during Sync: Profile views the owner's string. With the instances and the mesh, the key a body is
        /// rebuilt on.
        struct BodySource
        {
            Physics::ShapeType Shape = Physics::ShapeType::Mesh;
            Physics::BodyType  Type  = Physics::BodyType::Static;
            std::string_view   Profile;
            float              Friction     = 0.5f;
            float              Restitution  = 0.1f;
            bool               WithCollider = false; ///< a Collider beside the RigidBody: refused, never instanced
        };

        /// A built (or refused) body and the BodySource it was built from, owned.
        struct InstancedBody
        {
            Physics::BodyHandle Body     = Physics::kInvalidBody;
            uint64_t            Revision = 0;
            Assets::AssetHandle Mesh;
            Physics::ShapeType  Shape = Physics::ShapeType::Mesh;
            Physics::BodyType   Type  = Physics::BodyType::Static;
            std::string         Profile;
            float               Friction     = 0.5f;
            float               Restitution  = 0.1f;
            bool                WithCollider = false;
            bool                Refused      = false; ///< said once; Body stays invalid
        };

        /// True when @p entity's body (or refusal) stands for exactly these instances, mesh and source.
        [[nodiscard]] bool IsBuilt( entt::entity entity, const InstancedStaticMeshComponent& ism,
                                    const BodySource& source ) const;
        /// Builds (or refuses) @p entity's body for its current state, replacing the one standing; @p what names
        /// the entity in a refusal. While the mesh is still loading the old body (if any) stands.
        void Build( entt::entity entity, const InstancedStaticMeshComponent& ism, const BodySource& source,
                    std::string_view what );
        void OnOwnerDestroyed( entt::registry& registry, entt::entity entity );
        void Release( entt::entity entity );

        Physics::PhysicsWorld*                          m_World    = nullptr;
        entt::registry*                                 m_Registry = nullptr;
        std::unordered_map<entt::entity, InstancedBody> m_Bodies;
        // Reused per Sync (CPU-TAILS G6): sorted once, searched by the sweep - no per-frame node allocations.
        std::vector<entt::entity> m_Live;
    };
} // namespace Desert::ECS

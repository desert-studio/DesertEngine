#include <Water/Public/WaterIceFloes.hpp>

#include <Engine/Core/Camera.hpp>
#include <Engine/Core/Scene.hpp>
#include <Engine/ECS/Entity.hpp>
#include <Engine/ECS/StaticMeshComponent.hpp>
#include <Engine/ECS/TransformComponent.hpp>
#include <Engine/ECS/TransientComponent.hpp>
#include <Engine/ECS/UUIDComponent.hpp>
#include <Engine/Physics/ColliderComponent.hpp>
#include <Engine/Physics/RigidBodyComponent.hpp>
#include <Water/Public/BuoyancyComponent.hpp>
#include <Water/Public/WaterBodyComponent.hpp>
#include <Water/Public/WaterFlowField.hpp>
#include <Water/Public/WaterLiquidResolve.hpp>
#include <Water/Public/WaterRiver.hpp>
#include <Water/Public/WaterRiverBakes.hpp>
#include <Water/Public/WaterShoreField.hpp>
#include <Water/Public/WaterShoreFieldSource.hpp>

#include <glm/gtc/constants.hpp>

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <memory>
#include <optional>

namespace Desert::Water
{
    namespace
    {
        // The side of the Cube primitive at scale 1 (a 1 m crate is HalfExtents 50 at scale 1).
        constexpr float kCubeSideCm = 100.0f;

        bool IsAlive( const entt::registry& registry, const entt::entity entity, const Common::UUID& id )
        {
            if ( !registry.valid( entity ) )
                return false;
            const auto* uuid = registry.try_get<ECS::UUIDComponent>( entity );
            return uuid != nullptr && uuid->UUID == id;
        }

        uint64_t Mix( uint64_t hash, const uint64_t value )
        {
            hash ^= value + 0x9e3779b97f4a7c15ull + ( hash << 6 ) + ( hash >> 2 );
            return hash;
        }

        uint64_t IceKey( const WaterIceData& ice, const uint64_t bakeKey )
        {
            uint64_t key = Mix( 0xcbf29ce484222325ull, bakeKey );
            key          = Mix( key, std::bit_cast<uint32_t>( ice.Coverage ) );
            key          = Mix( key, std::bit_cast<uint32_t>( ice.ThicknessCm ) );
            key          = Mix( key, std::bit_cast<uint32_t>( ice.FloeSizeCm ) );
            key          = Mix( key, std::bit_cast<uint32_t>( ice.ShoreBiasCm ) );
            return Mix( key, ice.Seed );
        }

        // One body's water as the floes see it: where it covers, its surface there.
        struct BodyWater
        {
            const RiverFlowField*  Flow = nullptr; // a river's bake; null for an ocean
            glm::vec2              Min{ 0.0f };    // an ocean's footprint
            glm::vec2              Max{ 0.0f };
            float                  LevelCm = 0.0f; // an ocean's still level
            const WaterShoreField* Shore   = nullptr;

            [[nodiscard]] bool Covers( const glm::vec2 xz ) const
            {
                if ( Flow != nullptr )
                    return RiverInsideBank( *Flow, xz );
                return xz.x >= Min.x && xz.y >= Min.y && xz.x < Max.x && xz.y < Max.y;
            }
            [[nodiscard]] std::optional<float> SurfaceY( const glm::vec2 xz ) const
            {
                if ( Flow != nullptr )
                    return SampleRiverSurfaceY( *Flow, xz );
                return Covers( xz ) ? std::optional<float>( LevelCm ) : std::nullopt;
            }
            [[nodiscard]] IceFloeWater At( const glm::vec2 xz ) const
            {
                IceFloeWater water;
                water.Covered = Covers( xz );
                water.ShoreDistanceCm =
                     Shore != nullptr ? SampleWaterShoreField( *Shore, xz ).ShoreDistanceCm : kShoreFarCm;
                return water;
            }
        };
    } // namespace

    std::vector<IceFloeCut> CutIceFloesOver( const WaterIceData& ice, const glm::vec2 minXZ, const glm::vec2 maxXZ,
                                             IceFloeWater ( *waterAt )( const void*, glm::vec2 ),
                                             const void* context )
    {
        std::vector<IceFloeCut> floes;
        if ( ice.Coverage <= 0.0f || ice.Coverage >= 1.0f || ice.FloeSizeCm < kFloeBodyMinSizeCm )
            return floes;
        const float size     = ice.FloeSizeCm;
        const float halfLead = kWaterIceLeadOpen + ( kWaterIceLeadClosed - kWaterIceLeadOpen ) * ice.Coverage;

        const auto x0 = static_cast<std::int32_t>( std::floor( minXZ.x / size ) );
        const auto z0 = static_cast<std::int32_t>( std::floor( minXZ.y / size ) );
        const auto x1 = static_cast<std::int32_t>( std::ceil( maxXZ.x / size ) );
        const auto z1 = static_cast<std::int32_t>( std::ceil( maxXZ.y / size ) );
        for ( std::int32_t z = z0; z < z1; ++z )
        {
            for ( std::int32_t x = x0; x < x1; ++x )
            {
                const glm::vec2 site    = WaterIceCellSite( x, z, ice.Seed );
                const glm::vec2 worldXZ = site * size;
                if ( worldXZ.x < minXZ.x || worldXZ.y < minXZ.y || worldXZ.x >= maxXZ.x || worldXZ.y >= maxXZ.y )
                    continue;
                const IceFloeWater water = waterAt( context, worldXZ );
                if ( !water.Covered || WaterIceHeldBySurface( ice, water.ShoreDistanceCm ) )
                    continue; // off the water, or shore-fast ice the surface keeps
                if ( WaterIceAt( ice, worldXZ, water.ShoreDistanceCm ).Mask <= 0.0f )
                    continue;

                // The nearest neighbouring site, in cells: the floe fits in half that distance less half a lead.
                float nearest = std::numeric_limits<float>::max();
                for ( std::int32_t dz = -1; dz <= 1; ++dz )
                    for ( std::int32_t dx = -1; dx <= 1; ++dx )
                        if ( dx != 0 || dz != 0 )
                            nearest = std::min(
                                 nearest, glm::distance( site, WaterIceCellSite( x + dx, z + dz, ice.Seed ) ) );
                const float radius = std::max( 0.5f * nearest - halfLead, 0.0f ) * size;
                if ( radius <= 0.0f )
                    continue;
                // A rectangle of aspect t in [0.6, 1] whose half diagonal is the radius.
                const float aspect = 0.6f + 0.4f * WaterIceCellUnit( x, z, ice.Seed + 4u );
                const float halfX  = radius / std::sqrt( 1.0f + aspect * aspect );

                floes.push_back(
                     IceFloeCut{ .CellX        = x,
                                 .CellZ        = z,
                                 .CentreXZ     = worldXZ,
                                 .YawRad       = glm::two_pi<float>() * WaterIceCellUnit( x, z, ice.Seed + 3u ),
                                 .HalfExtentXZ = glm::vec2( halfX, aspect * halfX ) } );
            }
        }
        return floes;
    }

    void WaterIceFloes::Despawn( Core::Scene& scene, entt::registry& registry, Body& body )
    {
        for ( const Floe& floe : body.Floes )
            if ( IsAlive( registry, floe.Entity, floe.Id ) )
                scene.DestroyEntityAtFence( ECS::Entity( floe.Entity, registry ) );
        body.Floes.clear();
        body.Spent.clear();
        body.CutAt.reset();
    }

    void WaterIceFloes::Tick( Core::Scene& scene, entt::registry& registry, double )
    {
        ++m_Tick;
        if ( m_Restart )
        {
            for ( auto& [entity, body] : m_Bodies )
                Despawn( scene, registry, body );
            m_Bodies.clear();
            m_Restart = false;
        }

        const auto camera = scene.GetActiveCamera();
        if ( camera == nullptr )
            return;
        const glm::vec3 view = camera->GetPosition();
        // The finest flow window: where the flow solve resolves a floe as an obstacle and carries it.
        const float     half = 0.5f * WaterFlowDesc{}.ExtentCm[0];
        const glm::vec2 windowMin( view.x - half, view.z - half );
        const glm::vec2 windowMax( view.x + half, view.z + half );

        const auto* const bakesLink = registry.try_ctx<std::shared_ptr<ECS::WaterRiverBakes>>();
        const auto* const shoreLink = registry.try_ctx<std::shared_ptr<ECS::WaterShoreFieldSource>>();
        std::shared_ptr<const WaterShoreField> shore;
        bool                                   shoreAsked = false;

        // Collected before any entity is made: making one writes the pools the bodies are read from.
        struct Wanted
        {
            entt::entity            Body = entt::null;
            BodyWater               Water;
            std::vector<IceFloeCut> Cuts;
            float                   ThicknessCm = 0.0f;
            float                   IceDensity  = 0.0f;
        };
        std::vector<Wanted> wanted;
        for ( const entt::entity entity : registry.view<ECS::WaterBodyComponent, ECS::TransformComponent>() )
        {
            const ECS::WaterBodyData& data = registry.get<ECS::WaterBodyComponent>( entity ).Data;
            if ( data.Ice.Coverage <= 0.0f )
                continue;
            const std::optional<WaterLiquid> liquid = ECS::LiquidOfBody( registry, data.Liquid );
            if ( !liquid )
                continue; // a refused liquid is said by its cache; its ice has no density to float by

            BodyWater water;
            uint64_t  bakeKey = 0u;
            if ( data.Type == WaterBodyType::River )
            {
                const ECS::WaterRiverBakes::River* const river =
                     bakesLink != nullptr ? ( *bakesLink )->Find( entity ) : nullptr;
                if ( river == nullptr || river->Flow->Size.x == 0u )
                    continue; // no bake, no banks: the river has no water yet
                water.Flow = river->Flow.get();
                bakeKey    = river->Key;
            }
            else
            {
                const glm::vec3 at =
                     glm::vec3( registry.get<ECS::TransformComponent>( entity ).GetWorldTransform()[3] );
                water.Min     = glm::vec2( at.x, at.z ) - 0.5f * data.OceanExtents;
                water.Max     = glm::vec2( at.x, at.z ) + 0.5f * data.OceanExtents;
                water.LevelCm = at.y;
                bakeKey       = Mix( std::bit_cast<uint32_t>( at.x ),
                                     Mix( std::bit_cast<uint32_t>( at.y ), std::bit_cast<uint32_t>( at.z ) ) );
            }

            Body& body         = m_Bodies[entity];
            body.SeenTick      = m_Tick;
            const uint64_t key = IceKey( data.Ice, bakeKey );
            if ( body.Key != key )
            {
                Despawn( scene, registry, body );
                body.Key = key;
            }

            // The floes that left the water go and their cells stay spent; the floes one floe size beyond the
            // window go and give their cells back (the window may cut them again when it returns).
            const float     size    = std::max( data.Ice.FloeSizeCm, 1.0f );
            const glm::vec2 keepMin = windowMin - glm::vec2( size );
            const glm::vec2 keepMax = windowMax + glm::vec2( size );
            std::erase_if( body.Floes,
                           [&]( const Floe& floe )
                           {
                               if ( !IsAlive( registry, floe.Entity, floe.Id ) )
                                   return true;
                               const glm::vec3 p = glm::vec3(
                                    registry.get<ECS::TransformComponent>( floe.Entity ).GetWorldTransform()[3] );
                               const glm::vec2 xz( p.x, p.z );
                               const bool      inWindow =
                                    xz.x >= keepMin.x && xz.y >= keepMin.y && xz.x < keepMax.x && xz.y < keepMax.y;
                               if ( inWindow && water.Covers( xz ) )
                                   return false;
                               if ( !inWindow )
                                   body.Spent.erase( std::tuple( floe.CellX, floe.CellZ ) );
                               scene.DestroyEntityAtFence( ECS::Entity( floe.Entity, registry ) );
                               return true;
                           } );

            // Derived from the window's origin cell and the generation key: cut again only when one changes.
            const glm::ivec2 windowCell( static_cast<std::int32_t>( std::floor( windowMin.x / size ) ),
                                         static_cast<std::int32_t>( std::floor( windowMin.y / size ) ) );
            if ( body.CutAt == windowCell )
                continue;
            body.CutAt = windowCell;

            if ( !shoreAsked )
            {
                // The field the surface is drawn over (the physics' query reads the same), baked now if the world
                // has none yet: the shore-fast ice must not be cut into floes for want of a distance.
                shore      = shoreLink != nullptr ? ( *shoreLink )->UpdateNow( registry ) : nullptr;
                shoreAsked = true;
            }
            water.Shore = shore.get();

            std::vector<IceFloeCut> cuts = CutIceFloes(
                 data.Ice, windowMin, windowMax, [&water]( const glm::vec2 xz ) { return water.At( xz ); } );
            std::erase_if( cuts, [&body]( const IceFloeCut& cut )
                           { return body.Spent.contains( std::tuple( cut.CellX, cut.CellZ ) ); } );
            if ( !cuts.empty() )
                wanted.push_back( Wanted{ .Body        = entity,
                                          .Water       = water,
                                          .Cuts        = std::move( cuts ),
                                          .ThicknessCm = data.Ice.ThicknessCm,
                                          .IceDensity  = liquid->IceDensityKgM3 } );
        }

        for ( const Wanted& want : wanted )
        {
            Body& body = m_Bodies[want.Body];
            for ( const IceFloeCut& cut : want.Cuts )
            {
                body.Spent.insert( std::tuple( cut.CellX, cut.CellZ ) );
                const std::optional<float> surfaceY = want.Water.SurfaceY( cut.CentreXZ );
                if ( !surfaceY )
                    continue;
                const glm::vec3 halfExtent( cut.HalfExtentXZ.x, 0.5f * want.ThicknessCm, cut.HalfExtentXZ.y );

                Floe floe;
                floe.CellX  = cut.CellX;
                floe.CellZ  = cut.CellZ;
                floe.Id     = Common::UUID::Generate();
                floe.Entity = scene.CreateEntityWithUUID( floe.Id, "WaterIceFloe" ).GetHandle();
                registry.emplace<ECS::TransientComponent>( floe.Entity );

                // Born with its centre on the surface: the buoyancy settles it to its draft in its first steps.
                ECS::LocalTransform local;
                local.Translation = glm::vec3( cut.CentreXZ.x, *surfaceY, cut.CentreXZ.y );
                local.Rotation    = glm::vec3( 0.0f, cut.YawRad, 0.0f );
                ECS::SetLocalTransform( registry, floe.Entity, local );

                ECS::ColliderData collider;
                collider.Shape       = Physics::ShapeType::Box;
                collider.HalfExtents = halfExtent;
                registry.emplace<ECS::ColliderComponent>( floe.Entity,
                                                          ECS::ColliderComponent{ .Data = collider } );
                ECS::BuoyancyComponent buoyancy;
                buoyancy.Data.PontoonSource = ECS::BuoyancyPontoonSource::Collider;
                registry.emplace<ECS::BuoyancyComponent>( floe.Entity, buoyancy );
                ECS::RigidBodyData rigid;
                rigid.Type = Physics::BodyType::Dynamic;
                // kg / m^3 * cm^3 * 1e-6 = kg.
                rigid.Mass = want.IceDensity * 8.0f * halfExtent.x * halfExtent.y * halfExtent.z * 1.0e-6f;
                registry.emplace<ECS::RigidBodyComponent>( floe.Entity, ECS::RigidBodyComponent{ .Data = rigid } );

                // The drawn plate: a child, so the scale that sizes the Cube never reaches the collider.
                const Common::UUID meshId = Common::UUID::Generate();
                ECS::Entity        mesh   = scene.CreateEntityWithUUID( meshId, "WaterIceFloeMesh" );
                registry.emplace<ECS::TransientComponent>( mesh.GetHandle() );
                ECS::LocalTransform meshLocal;
                meshLocal.Scale = 2.0f * halfExtent / kCubeSideCm;
                ECS::SetLocalTransform( registry, mesh.GetHandle(), meshLocal );
                ECS::SetStaticMesh( registry, mesh.GetHandle(),
                                    ECS::StaticMeshDesc{ .Primitive = Geometry::PrimitiveType::Cube } );
                scene.Attach( ECS::Entity( floe.Entity, registry ), mesh );

                body.Floes.push_back( floe );
            }
        }

        for ( auto it = m_Bodies.begin(); it != m_Bodies.end(); )
        {
            if ( it->second.SeenTick == m_Tick )
            {
                ++it;
                continue;
            }
            Despawn( scene, registry, it->second );
            it = m_Bodies.erase( it );
        }
    }

    // Play begins or ends: every body's floes are cut afresh from the rule on the next tick.
    void WaterIceFloes::Reset()
    {
        m_Restart = true;
    }

    // The scene's entities are gone already (Scene::Clear); the next tick cuts the floes again.
    void WaterIceFloes::Clear()
    {
        m_Bodies.clear();
        m_Restart = false;
    }
} // namespace Desert::Water

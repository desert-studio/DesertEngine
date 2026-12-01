#include <Water/Public/WaterFlowSim.hpp>

#include <Common/Core/Logger.hpp>
#include <Engine/Core/Camera.hpp>
#include <Engine/Core/Scene.hpp>
#include <Engine/ECS/EntityVisibility.hpp>
#include <Engine/ECS/TagComponent.hpp>
#include <Engine/ECS/TransformComponent.hpp>
#include <Engine/Physics/ColliderComponent.hpp>
#include <Water/Public/FFTOceanSpectrum.hpp>
#include <Water/Public/WaterBodyComponent.hpp>
#include <Water/Public/WaterRiver.hpp>
#include <Water/Public/WaterRiverBakes.hpp>
#include <Water/Public/WaterShoreField.hpp>
#include <Water/Public/WaterShoreFieldSource.hpp>

#include <glm/gtc/quaternion.hpp>

#include <algorithm>
#include <cmath>
#include <optional>
#include <string>
#include <utility>

namespace Desert::Water
{
    namespace
    {
        // The Courant number of the finest level: a step moves the fastest signal (the flow plus the gravity
        // wave's celerity) at most this share of one texel.
        constexpr float kFlowCourant = 0.25f;
        // The spline is walked in this many samples per segment to find where a river enters the outer window.
        constexpr uint32_t kSplineSamplesPerSegment = 16u;

        // One level's row of WaterFlowWindowData: the lower corner snapped to the level's texel.
        glm::vec4 LevelRow( const WaterFlowDesc& desc, const uint32_t level, const glm::vec2 centreXZ )
        {
            const float     texel  = desc.TexelCm( level );
            const glm::vec2 corner = glm::floor( ( centreXZ - 0.5f * desc.ExtentCm[level] ) / texel ) * texel;
            return glm::vec4( corner.x, corner.y, 1.0f / texel, texel );
        }

        bool InsideLevel( const glm::vec4& row, const float size, const glm::vec2 xz, const float marginCm )
        {
            const glm::vec2 lo( row.x - marginCm, row.y - marginCm );
            const glm::vec2 hi = glm::vec2( row.x, row.y ) + row.w * size + marginCm;
            return xz.x >= lo.x && xz.y >= lo.y && xz.x < hi.x && xz.y < hi.y;
        }

        // A still level of the world's water: an ocean's footprint at its level, or a river's baked surface.
        struct StillWater
        {
            glm::vec2             Min{ 0.0f };
            glm::vec2             Max{ 0.0f };
            float                 Level = 0.0f;
            const RiverFlowField* River = nullptr; // a river reads its level per point
        };

        std::optional<float> StillLevelAt( const std::vector<StillWater>& waters, const glm::vec2 xz )
        {
            std::optional<float> level;
            for ( const StillWater& water : waters )
            {
                if ( xz.x < water.Min.x || xz.y < water.Min.y || xz.x > water.Max.x || xz.y > water.Max.y )
                    continue;
                const std::optional<float> y = water.River != nullptr ? SampleRiverSurfaceY( *water.River, xz )
                                                                      : std::optional( water.Level );
                if ( y && ( !level || *y > *level ) )
                    level = y;
            }
            return level;
        }

        std::string EntityName( const entt::registry& registry, const entt::entity entity )
        {
            if ( const auto* const tag = registry.try_get<ECS::TagComponent>( entity ) )
                return tag->Tag;
            return std::to_string( static_cast<uint32_t>( entity ) );
        }
    } // namespace

    void WaterFlowReadbackSink::Publish( std::shared_ptr<const WaterFlowReadback> readback )
    {
        const std::scoped_lock lock( m_Mutex );
        m_Latest = std::move( readback );
    }

    std::shared_ptr<const WaterFlowReadback> WaterFlowReadbackSink::Latest() const
    {
        const std::scoped_lock lock( m_Mutex );
        return m_Latest;
    }

    WaterFlowSample SampleFlow( const WaterFlowReadback& readback, const glm::vec2 xz, const float bedY ) noexcept
    {
        WaterFlowSample sample;
        sample.SurfaceY     = bedY;
        const uint32_t size = readback.Size;
        if ( size == 0u || readback.Texels.size() != std::size_t( size ) * size * kFlowLevels )
            return sample;

        const std::array<glm::vec4, kFlowLevels> levels{ readback.Window.Level0, readback.Window.Level1 };
        for ( uint32_t level = 0u; level < kFlowLevels; ++level )
        {
            const glm::vec4& row = levels[level];
            if ( row.w <= 0.0f || !InsideLevel( row, static_cast<float>( size ), xz, 0.0f ) )
                continue;
            // Bilinear between the texel centres, clamped at the window's edge.
            const glm::vec2 uv   = ( xz - glm::vec2( row.x, row.y ) ) * row.z - 0.5f;
            const glm::vec2 base = glm::floor( uv );
            const glm::vec2 f    = uv - base;
            const auto      at   = [&]( const int32_t x, const int32_t z ) -> const glm::vec4&
            {
                const auto cx = static_cast<std::size_t>( std::clamp<int32_t>( x, 0, int32_t( size ) - 1 ) );
                const auto cz = static_cast<std::size_t>( std::clamp<int32_t>( z, 0, int32_t( size ) - 1 ) );
                return readback.Texels[( std::size_t( level ) * size + cz ) * size + cx];
            };
            const int32_t   x0    = static_cast<int32_t>( base.x );
            const int32_t   z0    = static_cast<int32_t>( base.y );
            const glm::vec4 texel = glm::mix( glm::mix( at( x0, z0 ), at( x0 + 1, z0 ), f.x ),
                                              glm::mix( at( x0, z0 + 1 ), at( x0 + 1, z0 + 1 ), f.x ), f.y );
            sample.DepthCm        = std::max( texel.x, 0.0f );
            sample.SurfaceY       = bedY + sample.DepthCm;
            sample.VelocityCmS    = glm::vec2( texel.y, texel.z );
            sample.Turbulence     = std::clamp( texel.w, 0.0f, 1.0f );
            sample.Simulated      = true;
            return sample;
        }
        return sample;
    }

    WaterFlowWorld::WaterFlowWorld() : m_Sink( std::make_shared<WaterFlowReadbackSink>() )
    {
    }

    std::shared_ptr<const WaterFlowFrame> WaterFlowWorld::Frame() const
    {
        const std::scoped_lock lock( m_Mutex );
        return m_Frame;
    }

    void WaterFlowWorld::Publish( std::shared_ptr<const WaterFlowFrame> frame )
    {
        const std::scoped_lock lock( m_Mutex );
        m_Frame = std::move( frame );
    }

    WaterFlowSim::WaterFlowSim( entt::registry& registry ) : m_World( std::make_shared<WaterFlowWorld>() )
    {
        registry.set<std::shared_ptr<WaterFlowWorld>>( m_World );
    }

    std::shared_ptr<WaterFlowFrame> WaterFlowSim::NextFrame()
    {
        // A frame no draw holds any more is refilled in place (its rows keep their capacity); else a new one.
        for ( std::shared_ptr<WaterFlowFrame>& frame : m_Frames )
        {
            if ( frame == nullptr )
                frame = std::make_shared<WaterFlowFrame>();
            if ( frame.use_count() == 1 )
                return frame;
        }
        return std::make_shared<WaterFlowFrame>();
    }

    void WaterFlowSim::Tick( Core::Scene& scene, entt::registry& registry, const double seconds )
    {
        const auto camera = scene.GetActiveCamera();
        if ( camera == nullptr )
        {
            m_World->Publish( nullptr ); // no view, no window to solve
            return;
        }
        m_Time += seconds;

        const std::shared_ptr<WaterFlowFrame> frame = NextFrame();
        frame->Desc                                 = m_Desc;
        const glm::vec3 eye                         = camera->GetPosition();
        frame->Window.Level0                        = LevelRow( m_Desc, 0u, glm::vec2( eye.x, eye.z ) );
        frame->Window.Level1                        = LevelRow( m_Desc, 1u, glm::vec2( eye.x, eye.z ) );

        GatherObstacles( registry, *frame, static_cast<float>( seconds ) );
        GatherSources( registry, *frame );

        // The step: the frame's time, clamped to the finest level's Courant limit over the fastest signal known
        // here (the inflows' current and celerity, the obstacles' speed).
        float fastest = 1.0f;
        for ( const WaterFlowSource& source : frame->Sources )
        {
            const float celerity = std::sqrt( kWaveGravityCm * std::max( source.Flow.y, 0.0f ) );
            fastest = std::max( fastest, glm::length( glm::vec2( source.Flow.x, source.Flow.z ) ) + celerity );
        }
        for ( const WaterFlowObstacleRow& obstacle : frame->Obstacles )
            fastest = std::max( fastest, glm::length( glm::vec3( obstacle.Velocity ) ) );
        const float dt = std::min( static_cast<float>( seconds ), kFlowCourant * m_Desc.TexelCm( 0u ) / fastest );

        frame->Window.Step = glm::vec4( static_cast<float>( m_Time ), dt, kWaveGravityCm, float( m_Desc.Size ) );
        frame->Window.Counts =
             glm::uvec4( 0u, m_Desc.MaxParticles, static_cast<uint32_t>( frame->Obstacles.size() ),
                         static_cast<uint32_t>( frame->Sources.size() ) );
        m_World->Publish( frame );
    }

    void WaterFlowSim::GatherObstacles( entt::registry& registry, WaterFlowFrame& frame, const float seconds )
    {
        frame.Obstacles.clear();
        m_TrackedNext.clear();

        // The still water the obstacles must cross: an obstacle under it or above it does not meet the flow.
        std::vector<StillWater> waters;
        const auto* const       bakesLink = registry.try_ctx<std::shared_ptr<ECS::WaterRiverBakes>>();
        for ( const entt::entity entity : registry.view<ECS::WaterBodyComponent, ECS::TransformComponent>() )
        {
            if ( ECS::IsHidden( registry, entity ) )
                continue;
            const ECS::WaterBodyData& data     = registry.get<ECS::WaterBodyComponent>( entity ).Data;
            const glm::vec3&          location = registry.get<ECS::TransformComponent>( entity ).GetTranslation();
            if ( data.Type == WaterBodyType::Ocean )
            {
                const glm::vec2 centre( location.x, location.z );
                waters.push_back( StillWater{ .Min   = centre - 0.5f * data.OceanExtents,
                                              .Max   = centre + 0.5f * data.OceanExtents,
                                              .Level = location.y } );
                continue;
            }
            const ECS::WaterRiverBakes::River* const river =
                 bakesLink != nullptr ? ( *bakesLink )->Find( entity ) : nullptr;
            if ( river == nullptr || river->Flow->Size.x == 0u )
                continue;
            waters.push_back( StillWater{ .Min   = river->Flow->Min,
                                          .Max   = river->Flow->Min + river->Flow->Extent,
                                          .Level = river->Flow->SurfaceY,
                                          .River = river->Flow.get() } );
        }
        if ( waters.empty() )
        {
            m_Tracked.clear();
            return;
        }

        const float size = static_cast<float>( m_Desc.Size );
        for ( const entt::entity entity : registry.view<ECS::ColliderComponent, ECS::TransformComponent>() )
        {
            if ( ECS::IsHidden( registry, entity ) )
                continue;
            const ECS::ColliderData& collider = registry.get<ECS::ColliderComponent>( entity ).Data;
            glm::vec3                half{ 0.0f };
            bool                     unsupported = false; // a Mesh or a ConvexHull: refused only where it meets the water
            switch ( collider.Shape )
            {
                case Physics::ShapeType::Box:
                    half = collider.HalfExtents;
                    break;
                case Physics::ShapeType::Sphere:
                    half = glm::vec3( collider.Radius );
                    break;
                case Physics::ShapeType::Capsule:
                {
                    half           = glm::vec3( collider.Radius );
                    const int axis = static_cast<int>( collider.Axis );
                    half[std::clamp( axis, 0, 2 )] += collider.HalfHeight;
                    break;
                }
                default:
                    unsupported = true;
                    break;
            }

            // The box under the entity's world transform: the scale stretches the extents, the rotation turns
            // them.
            const glm::mat4& world   = registry.get<ECS::TransformComponent>( entity ).GetWorldTransform();
            const glm::vec3  axes[3] = { glm::vec3( world[0] ), glm::vec3( world[1] ), glm::vec3( world[2] ) };
            const glm::vec3  scale( glm::length( axes[0] ), glm::length( axes[1] ), glm::length( axes[2] ) );
            if ( scale.x <= 0.0f || scale.y <= 0.0f || scale.z <= 0.0f )
                continue; // a collapsed transform has no box
            const glm::mat3 rotation( axes[0] / scale.x, axes[1] / scale.y, axes[2] / scale.z );
            const glm::vec3 centre     = glm::vec3( world * glm::vec4( collider.Center, 1.0f ) );
            const glm::vec3 halfExtent = half * scale;
            const glm::vec3 reach      = glm::abs( rotation ) * halfExtent; // the world AABB's half size
            if ( unsupported )
            {
                // Refused by name once, and only when its centre stands inside the outer window over the water.
                const glm::vec2 at( centre.x, centre.z );
                if ( InsideLevel( frame.Window.Level1, static_cast<float>( m_Desc.Size ), at, 0.0f ) &&
                     StillLevelAt( waters, at ) && m_Refused.insert( entity ).second )
                    LOG_ERROR( "[Water] '{}' is not an obstacle to the flow: its collider is a Mesh or a "
                               "ConvexHull, only a Box, Sphere or Capsule is",
                               EntityName( registry, entity ) );
                continue;
            }

            // Tracked whether or not it meets the water this frame: its velocity is right on the frame it enters.
            const auto      last     = m_Tracked.find( entity );
            const glm::vec3 velocity = last != m_Tracked.end() && seconds > 0.0f
                                            ? ( centre - last->second.Position ) / seconds
                                            : glm::vec3( 0.0f );
            m_TrackedNext.emplace( entity, Tracked{ .Position = centre } );

            const glm::vec2 xz( centre.x, centre.z );
            if ( !InsideLevel( frame.Window.Level1, size, xz, std::max( reach.x, reach.z ) ) )
                continue;
            const std::optional<float> level = StillLevelAt( waters, xz );
            if ( !level || centre.y - reach.y > *level || centre.y + reach.y < *level )
                continue; // not at the waterline: under the bed's water or above it

            const glm::quat q = glm::quat_cast( rotation );
            frame.Obstacles.push_back( ToRow( WaterFlowObstacle{ .CentreCm     = centre,
                                                                 .HalfExtentCm = halfExtent,
                                                                 .Rotation     = glm::vec4( q.x, q.y, q.z, q.w ),
                                                                 .VelocityCmS  = velocity } ) );
        }
        std::swap( m_Tracked, m_TrackedNext );
    }

    void WaterFlowSim::GatherSources( entt::registry& registry, WaterFlowFrame& frame )
    {
        frame.Sources.clear();
        const float size = static_cast<float>( m_Desc.Size );

        // The bed under an inflow: the shore field the solver's passes read.
        const auto* const shoreLink = registry.try_ctx<std::shared_ptr<ECS::WaterShoreFieldSource>>();
        const std::shared_ptr<const WaterShoreField> shore =
             shoreLink != nullptr ? ( *shoreLink )->Update( registry ) : nullptr;
        if ( shore == nullptr )
            return; // no bed baked yet: the solver has none either, the first bake's frame brings the inflows
        const auto* const bakesLink = registry.try_ctx<std::shared_ptr<ECS::WaterRiverBakes>>();

        for ( const entt::entity entity : registry.view<ECS::WaterBodyComponent, ECS::TransformComponent>() )
        {
            if ( ECS::IsHidden( registry, entity ) )
                continue;
            const ECS::WaterBodyData& data     = registry.get<ECS::WaterBodyComponent>( entity ).Data;
            const glm::vec3&          location = registry.get<ECS::TransformComponent>( entity ).GetTranslation();

            if ( data.Type == WaterBodyType::Ocean )
            {
                // The sea edge: the circle around the footprint, its column held at the still level (Flow.y 0).
                const glm::vec2 centre( location.x, location.z );
                const float     radius = 0.5f * glm::length( data.OceanExtents );
                if ( !InsideLevel( frame.Window.Level1, size, centre, radius ) )
                    continue;
                WaterFlowSource row;
                row.Place = glm::vec4( location.x, location.y, location.z, radius );
                row.Flow  = glm::vec4( 0.0f, 0.0f, 0.0f, 1.0f );
                frame.Sources.push_back( row );
                continue;
            }

            // A river: a baked one only (a hidden, refused or gravity-less river draws no water to solve).
            if ( bakesLink == nullptr || ( *bakesLink )->Find( entity ) == nullptr ||
                 data.RiverSpline.size() < 6u )
                continue;
            m_SplineScratch.clear();
            for ( std::size_t i = 0; i + 2 < data.RiverSpline.size(); i += 3 )
                m_SplineScratch.push_back( location + glm::vec3( data.RiverSpline[i], data.RiverSpline[i + 1],
                                                                 data.RiverSpline[i + 2] ) );

            // Its inflow: the first spline point inside the outer window - the source when the window holds it,
            // else where the river crosses into the window.
            const float halfWidth = 0.5f * data.RiverWidth;
            const auto  samples = static_cast<uint32_t>( m_SplineScratch.size() - 1u ) * kSplineSamplesPerSegment;
            for ( uint32_t s = 0u; s <= samples; ++s )
            {
                const float     t = static_cast<float>( s ) / static_cast<float>( kSplineSamplesPerSegment );
                const glm::vec3 p = RiverSplinePoint( m_SplineScratch, t );
                if ( !InsideLevel( frame.Window.Level1, size, glm::vec2( p.x, p.z ), 0.0f ) )
                    continue;
                const glm::vec3 tangent = RiverSplineTangent( m_SplineScratch, t );
                const glm::vec2 along   = glm::length( glm::vec2( tangent.x, tangent.z ) ) > 0.0f
                                               ? glm::normalize( glm::vec2( tangent.x, tangent.z ) )
                                               : glm::vec2( 0.0f );
                const float bed = SampleWaterShoreField( *shore, glm::vec2( p.x, p.z ) ).GroundCm;
                const float     depth   = std::max( p.y - bed, 0.0f );
                WaterFlowSource row;
                row.Place = glm::vec4( p.x, p.y, p.z, halfWidth );
                row.Flow  = glm::vec4( along.x * data.RiverFlowSpeed, depth, along.y * data.RiverFlowSpeed, 0.0f );
                frame.Sources.push_back( row );
                break;
            }
        }
    }

    void WaterFlowSim::Reset()
    {
        // Play began or ended: the bodies jump to their saved places, no velocity is carried over the jump.
        m_Tracked.clear();
        m_Time = 0.0;
    }

    void WaterFlowSim::Clear()
    {
        m_Tracked.clear();
        m_Refused.clear();
        m_Time = 0.0;
        m_World->Publish( nullptr );
        m_World->Sink()->Publish( nullptr );
    }
} // namespace Desert::Water

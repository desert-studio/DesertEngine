#include <Water/Public/WaterFlowSim.hpp>

#include <Common/Core/Logger.hpp>
#include <Common/Core/UUID.hpp>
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
#include <numbers>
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
        // The sea edge is found on a coarse grid of the outer window: this many of its texels per cell side.
        constexpr uint32_t kSeaEdgeCellTexels = 8u;
        // The river seed samples the ribbon's centre line at most this far apart (a quarter of the inner level's
        // seed block side at the default windows: the nearest point a block reads is that close).
        constexpr float kSeedSampleCm = 50.0f;
        // The drift instrument logs a line when the level-0 water volume moved by more than this share of itself
        // since its last line (a dimensionless ratio): a converged flow writes none.
        constexpr double kFlowDriftLogShare = 0.01;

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

    void WaterFlowReadbackSink::MarkStepped( const WaterFlowStepped stepped )
    {
        const std::scoped_lock lock( m_Mutex );
        m_Stepped = stepped;
    }

    std::optional<WaterFlowStepped> WaterFlowReadbackSink::Stepped() const
    {
        const std::scoped_lock lock( m_Mutex );
        return m_Stepped;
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

    std::uint64_t WaterFlowSim::NextEpoch() noexcept
    {
        // A fresh identity from the engine's one generator of them (never 0, the frame of no life): two worlds
        // (PIE server and client) and two lives of one world never share an epoch, so the renderer tells them
        // apart by the number alone. No counter of this file's own: that would be a second process-wide state.
        return static_cast<std::uint64_t>( Common::UUID::Generate() );
    }

    void WaterFlowSim::Tick( Core::Scene& scene, entt::registry& registry, const double seconds )
    {
        const auto camera = scene.GetActiveCamera();
        if ( camera == nullptr )
        {
            m_World->Publish( nullptr ); // no view, no window to solve
            return;
        }
        // The scene's time owes steps; the flow takes them of one fixed length, never of the frame's (a wall-clock
        // delta in Edit), so the same frames give the same water.
        m_Pending += seconds;
        MeasureDrift();

        const std::shared_ptr<WaterFlowFrame> frame = NextFrame();
        frame->Desc                                 = m_Desc;
        frame->Epoch                                = m_Epoch;
        const glm::vec3 eye                         = camera->GetPosition();
        frame->Window.Level0                        = LevelRow( m_Desc, 0u, glm::vec2( eye.x, eye.z ) );
        frame->Window.Level1                        = LevelRow( m_Desc, 1u, glm::vec2( eye.x, eye.z ) );

        GatherObstacles( registry, *frame, static_cast<float>( seconds ) );
        GatherSources( registry, *frame );

        // The step: the finest level's Courant limit over the fastest signal known here (the inflows' current and
        // celerity, the obstacles' speed), whatever the frame's time. One step at most per frame, taken once the
        // scene's time owes it; the debt past one step is dropped (a slow frame never makes a burst). No step: the
        // flow time stays and the renderer holds the water (one step per flow time).
        float fastest = 1.0f;
        for ( const WaterFlowSource& source : frame->Sources )
        {
            const float celerity = std::sqrt( kWaveGravityCm * std::max( source.Flow.y, 0.0f ) );
            fastest = std::max( fastest, glm::length( glm::vec2( source.Flow.x, source.Flow.z ) ) + celerity );
        }
        for ( const WaterFlowObstacleRow& obstacle : frame->Obstacles )
            fastest = std::max( fastest, glm::length( glm::vec3( obstacle.Velocity ) ) );
        const float dt = kFlowCourant * m_Desc.TexelCm( 0u ) / fastest;
        if ( m_Pending >= static_cast<double>( dt ) )
        {
            m_Time += static_cast<double>( dt );
            m_Pending = std::min( m_Pending - static_cast<double>( dt ), static_cast<double>( dt ) );
        }

        frame->Window.Step = glm::vec4( static_cast<float>( m_Time ), dt, kWaveGravityCm, float( m_Desc.Size ) );
        // The rows the renderer dispatches: the cap's first (WaterFlowInject and WaterFlowAdvect read no further).
        const std::size_t rows = std::min( frame->Sources.size(), std::size_t( FlowSourceCap( m_Desc ) ) );
        frame->Window.Counts   = glm::uvec4( 0u, m_Desc.MaxParticles, static_cast<uint32_t>( frame->Obstacles.size() ),
                                             static_cast<uint32_t>( rows ) );
        m_World->Publish( frame );
    }

    std::optional<float> WaterFlowSim::StillLevelAt( const std::vector<StillWater>& waters, const glm::vec2 xz )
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

    void WaterFlowSim::GatherObstacles( entt::registry& registry, WaterFlowFrame& frame, const float seconds )
    {
        frame.Obstacles.clear();
        m_TrackedNext.clear();

        // The still water the obstacles must cross: an obstacle under it or above it does not meet the flow.
        m_Waters.clear();
        const auto* const bakesLink = registry.try_ctx<std::shared_ptr<ECS::WaterRiverBakes>>();
        for ( const entt::entity entity : registry.view<ECS::WaterBodyComponent, ECS::TransformComponent>() )
        {
            if ( ECS::IsHidden( registry, entity ) )
                continue;
            const ECS::WaterBodyData& data     = registry.get<ECS::WaterBodyComponent>( entity ).Data;
            const glm::vec3&          location = registry.get<ECS::TransformComponent>( entity ).GetTranslation();
            if ( data.Type == WaterBodyType::Ocean )
            {
                const glm::vec2 centre( location.x, location.z );
                m_Waters.push_back( StillWater{ .Min   = centre - 0.5f * data.OceanExtents,
                                                .Max   = centre + 0.5f * data.OceanExtents,
                                                .Level = location.y } );
                continue;
            }
            const ECS::WaterRiverBakes::River* const river =
                 bakesLink != nullptr ? ( *bakesLink )->Find( entity ) : nullptr;
            if ( river == nullptr || river->Flow->Size.x == 0u )
                continue;
            m_Waters.push_back( StillWater{ .Min   = river->Flow->Min,
                                            .Max   = river->Flow->Min + river->Flow->Extent,
                                            .Level = river->Flow->SurfaceY,
                                            .River = river->Flow.get() } );
        }
        if ( m_Waters.empty() )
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
            const glm::vec3 reach      = glm::mat3( glm::abs( rotation[0] ), glm::abs( rotation[1] ), glm::abs( rotation[2] ) ) * halfExtent; // the world AABB's half size
            if ( unsupported )
            {
                // Refused by name once, and only when its centre stands inside the outer window over the water.
                const glm::vec2 at( centre.x, centre.z );
                if ( InsideLevel( frame.Window.Level1, static_cast<float>( m_Desc.Size ), at, 0.0f ) &&
                     StillLevelAt( m_Waters, at ) && m_Refused.insert( entity ).second )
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
            const std::optional<float> level = StillLevelAt( m_Waters, xz );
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
        frame.Shore = shore; // a reused frame drops the field of its previous fill here, a missing one included
        if ( shore == nullptr )
            return; // no bed baked yet: the solver has none either, the first bake's frame brings the inflows
        const auto* const bakesLink = registry.try_ctx<std::shared_ptr<ECS::WaterRiverBakes>>();

        // The river seed: every block for a new shore field (or an empty key after a reset), only the blocks new
        // to the window when the outer window moved.
        const bool seedAll = shore != m_SeedShore;
        const bool seedNew = !seedAll && frame.Window.Level1 != m_SeedWindow;
        if ( seedAll )
            m_Seed.clear();
        const std::optional<glm::vec4> seedPrevious =
             seedNew ? std::optional<glm::vec4>( m_SeedWindow ) : std::nullopt;

        m_SeaOceansNext.clear();
        for ( const entt::entity entity : registry.view<ECS::WaterBodyComponent, ECS::TransformComponent>() )
        {
            if ( ECS::IsHidden( registry, entity ) )
                continue;
            const ECS::WaterBodyData& data     = registry.get<ECS::WaterBodyComponent>( entity ).Data;
            const glm::vec3&          location = registry.get<ECS::TransformComponent>( entity ).GetTranslation();

            if ( data.Type == WaterBodyType::Ocean )
            {
                // The sea edge is found along the shore below, once for every ocean.
                const glm::vec2 centre( location.x, location.z );
                m_SeaOceansNext.push_back( StillWater{ .Min   = centre - 0.5f * data.OceanExtents,
                                                       .Max   = centre + 0.5f * data.OceanExtents,
                                                       .Level = location.y } );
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
                row.Flow  = glm::vec4( along.x * data.RiverFlowSpeed, depth, along.y * data.RiverFlowSpeed,
                                       kFlowSourceRiverInflow );
                frame.Sources.push_back( row );
                break;
            }
            // Its outflow: the last spline point inside the outer window - the mouth when the window holds it, else
            // where the river leaves the window. What the inflow brings in leaves here (UE's shallow-water river:
            // a source at the spline's start, a sink at its end), so a river that ends in no sea keeps its level.
            for ( uint32_t s = samples + 1u; s-- > 0u; )
            {
                const float     t = static_cast<float>( s ) / static_cast<float>( kSplineSamplesPerSegment );
                const glm::vec3 p = RiverSplinePoint( m_SplineScratch, t );
                if ( !InsideLevel( frame.Window.Level1, size, glm::vec2( p.x, p.z ), 0.0f ) )
                    continue;
                const glm::vec3 tangent = RiverSplineTangent( m_SplineScratch, t );
                const float     length  = glm::length( glm::vec2( tangent.x, tangent.z ) );
                if ( data.RiverFlowSpeed <= 0.0f || length <= 0.0f )
                    break; // a still river has no inflow to carry away
                const glm::vec2 along = glm::vec2( tangent.x, tangent.z ) / length;
                const float     depth =
                     std::max( p.y - SampleWaterShoreField( *shore, glm::vec2( p.x, p.z ) ).GroundCm, 0.0f );
                WaterFlowSource row;
                row.Place = glm::vec4( p.x, p.y, p.z, halfWidth );
                row.Flow  = glm::vec4( along.x * data.RiverFlowSpeed, depth, along.y * data.RiverFlowSpeed,
                                       kFlowSourceRiverOutflow );
                frame.Sources.push_back( row );
                break;
            }

            // Its seed: a still river (no flow speed) has no inflow to carry and is not seeded either.
            if ( ( seedAll || seedNew ) && data.RiverFlowSpeed > 0.0f )
                AppendRiverSeed( frame, *shore, halfWidth, data.RiverFlowSpeed, seedPrevious );
        }
        m_SeedShore  = shore;
        m_SeedWindow = frame.Window.Level1;

        // The sea edge: rebuilt only when what it is found from changed.
        if ( shore != m_SeaShore || frame.Window.Level1 != m_SeaWindow || m_SeaOceansNext != m_SeaOceans )
        {
            std::swap( m_SeaOceans, m_SeaOceansNext );
            m_SeaShore  = shore;
            m_SeaWindow = frame.Window.Level1;
            BuildSeaEdge( frame );
        }
        // The rows in order: the inflows, the seed the cap leaves room for, the sea edge.
        PublishSeed( frame );
        frame.Sources.insert( frame.Sources.end(), m_SeaEdge.begin(), m_SeaEdge.end() );
    }

    void WaterFlowSim::FindSeedBlocks( const float blockCm, const glm::vec2 lo, const glm::vec2 hi,
                                       const float halfWidth )
    {
        m_SeedBlocks.clear();
        const float reach = halfWidth + 0.5f * blockCm * std::numbers::sqrt2_v<float>;
        for ( std::size_t i = 0; i + 1 < m_SeedSamples.size(); ++i )
        {
            const glm::vec3& a3 = m_SeedSamples[i];
            const glm::vec3& b3 = m_SeedSamples[i + 1];
            const glm::vec2  a( a3.x, a3.z );
            const glm::vec2  b( b3.x, b3.z );
            const glm::vec2  boxLo = glm::max( glm::min( a, b ) - reach, lo );
            const glm::vec2  boxHi = glm::min( glm::max( a, b ) + reach, hi );
            if ( boxLo.x >= boxHi.x || boxLo.y >= boxHi.y )
                continue;
            const glm::ivec2 first( glm::floor( boxLo / blockCm ) );
            const glm::ivec2 last( glm::floor( boxHi / blockCm ) );
            const glm::vec2  ab   = b - a;
            const float      abSq = glm::dot( ab, ab );
            for ( int32_t iz = first.y; iz <= last.y; ++iz )
            {
                for ( int32_t ix = first.x; ix <= last.x; ++ix )
                {
                    const glm::vec2 centre = ( glm::vec2( float( ix ), float( iz ) ) + 0.5f ) * blockCm;
                    if ( centre.x < lo.x || centre.y < lo.y || centre.x >= hi.x || centre.y >= hi.y )
                        continue;
                    const float u =
                         abSq > 0.0f ? std::clamp( glm::dot( centre - a, ab ) / abSq, 0.0f, 1.0f ) : 0.0f;
                    const float distance = glm::length( centre - ( a + u * ab ) );
                    if ( distance > reach )
                        continue;
                    const std::uint64_t key =
                         ( std::uint64_t( std::uint32_t( ix ) ) << 32u ) | std::uint32_t( iz );
                    const glm::vec2 along = glm::mix( m_SeedAlong[i], m_SeedAlong[i + 1], u );
                    m_SeedBlocks.push_back( SeedBlock{
                         .Key     = key,
                         .Nearest = SeedNearest{ .DistanceCm = distance,
                                                 .Point      = glm::mix( a3, b3, u ),
                                                 .Along = glm::length( along ) > 0.0f ? glm::normalize( along )
                                                                                      : glm::vec2( 0.0f ) } } );
                }
            }
        }
        // One per block, the nearest segment's point: sorted by key, then by distance, the first of a key kept.
        std::sort( m_SeedBlocks.begin(), m_SeedBlocks.end(), []( const SeedBlock& a, const SeedBlock& b )
                   { return a.Key != b.Key ? a.Key < b.Key : a.Nearest.DistanceCm < b.Nearest.DistanceCm; } );
        const auto duplicates =
             std::unique( m_SeedBlocks.begin(), m_SeedBlocks.end(),
                          []( const SeedBlock& a, const SeedBlock& b ) { return a.Key == b.Key; } );
        m_SeedBlocks.erase( duplicates, m_SeedBlocks.end() );
    }

    void WaterFlowSim::AppendRiverSeed( const WaterFlowFrame& frame, const WaterShoreField& shore,
                                        const float halfWidth, const float flowSpeed,
                                        const std::optional<glm::vec4>& previous )
    {
        // The ribbon's centre line, sampled at most kSeedSampleCm apart (the nearest point a block's row reads).
        m_SeedSamples.clear();
        m_SeedAlong.clear();
        const auto sample = [&]( const float t )
        {
            const glm::vec3 tangent = RiverSplineTangent( m_SplineScratch, t );
            const glm::vec2 along( tangent.x, tangent.z );
            m_SeedSamples.push_back( RiverSplinePoint( m_SplineScratch, t ) );
            m_SeedAlong.push_back( glm::length( along ) > 0.0f ? glm::normalize( along ) : glm::vec2( 0.0f ) );
        };
        for ( std::size_t i = 0; i + 1 < m_SplineScratch.size(); ++i )
        {
            const float chord = glm::length( glm::vec2( m_SplineScratch[i + 1].x - m_SplineScratch[i].x,
                                                        m_SplineScratch[i + 1].z - m_SplineScratch[i].z ) );
            const auto  steps = std::max( static_cast<uint32_t>( std::ceil( chord / kSeedSampleCm ) ), 1u );
            for ( uint32_t s = 0u; s < steps; ++s )
                sample( static_cast<float>( i ) + static_cast<float>( s ) / static_cast<float>( steps ) );
        }
        sample( static_cast<float>( m_SplineScratch.size() - 1u ) );

        const float      size   = static_cast<float>( m_Desc.Size );
        const glm::vec4& outer  = frame.Window.Level1;
        const glm::vec4& inner  = frame.Window.Level0;
        const float      coarse = static_cast<float>( kFlowSeedBlockTexels ) * outer.w;
        const float      fine   = static_cast<float>( kFlowSeedBlockTexels ) * inner.w;
        const glm::vec2  outerLo( outer.x, outer.y );
        const glm::vec2  outerHi = outerLo + outer.w * size;
        const glm::vec2  innerLo( inner.x, inner.y );
        const glm::vec2  innerHi = innerLo + inner.w * size;

        // A coarse block (world grid) the seed owns: its centre in the outer window and, when the window moved,
        // outside the previous one.
        const auto newToWindow = [&]( const glm::vec2 centre )
        { return !previous || !InsideLevel( *previous, size, centre, 0.0f ); };
        const auto touchesInner = [&]( const glm::vec2 centre )
        {
            const float h = 0.5f * coarse;
            return centre.x + h > innerLo.x && centre.x - h < innerHi.x && centre.y + h > innerLo.y &&
                   centre.y - h < innerHi.y;
        };
        const auto emit = [&]( const glm::vec2 centre, const SeedNearest& nearest, const float blockCm )
        {
            // The column the block fills: the river's surface at its nearest spline point over the channel's bed
            // on the centre line there (the Courant bound of the step).
            const float depth =
                 nearest.Point.y -
                 SampleWaterShoreField( shore, glm::vec2( nearest.Point.x, nearest.Point.z ) ).GroundCm;
            if ( depth <= 0.0f )
                return; // the centre line is not under the surface here: no channel to fill
            WaterFlowSource row;
            row.Place = glm::vec4( centre.x, nearest.Point.y, centre.y, 0.5f * blockCm );
            row.Flow  = glm::vec4( nearest.Along.x * flowSpeed, depth, nearest.Along.y * flowSpeed,
                                   kFlowSourceRiverSeed );
            m_Seed.push_back( SeedRow{ .Row = row } );
        };

        // The coarse blocks off the inner window.
        const auto blockCentre = []( const std::uint64_t key, const float blockCm )
        {
            return ( glm::vec2( float( int32_t( key >> 32u ) ), float( int32_t( key & 0xffffffffu ) ) ) + 0.5f ) *
                   blockCm;
        };
        FindSeedBlocks( coarse, outerLo, outerHi, halfWidth );
        for ( const SeedBlock& block : m_SeedBlocks )
        {
            const glm::vec2 centre = blockCentre( block.Key, coarse );
            if ( newToWindow( centre ) && !touchesInner( centre ) )
                emit( centre, block.Nearest, coarse );
        }

        // The coarse blocks that touch the inner window, split into the inner level's blocks. Their parents'
        // centres lie inside [splitLo, splitHi): when the previous window held all of it, none of them is new.
        const glm::vec2 splitLo = glm::max( glm::floor( innerLo / coarse ) * coarse, outerLo );
        const glm::vec2 splitHi = glm::min( glm::ceil( innerHi / coarse ) * coarse, outerHi );
        const bool      splitHeld = previous && splitLo.x >= previous->x && splitLo.y >= previous->y &&
                               splitHi.x <= previous->x + previous->w * size &&
                               splitHi.y <= previous->y + previous->w * size;
        if ( !splitHeld )
        {
            FindSeedBlocks( fine, splitLo, splitHi, halfWidth );
            for ( const SeedBlock& block : m_SeedBlocks )
            {
                const glm::vec2 centre = blockCentre( block.Key, fine );
                const glm::vec2 parent = ( glm::floor( centre / coarse ) + 0.5f ) * coarse;
                if ( InsideLevel( outer, size, parent, 0.0f ) && touchesInner( parent ) && newToWindow( parent ) )
                    emit( centre, block.Nearest, fine );
            }
        }

        // The particle budget: one row releases at most kFlowSeedBlockTexels^2 particles.
        const std::size_t perRow     = std::size_t( kFlowSeedBlockTexels ) * kFlowSeedBlockTexels;
        const std::size_t budgetRows = m_Desc.MaxParticles / perRow;
        if ( m_Seed.size() > budgetRows )
        {
            if ( !m_SeedRefusalLogged )
                LOG_ERROR( "[Water] the river seed needs {} flow particles, the budget is {} (WaterFlowDesc::"
                           "MaxParticles): {} seed rows are not queued, that channel starts dry",
                           m_Seed.size() * perRow, m_Desc.MaxParticles, m_Seed.size() - budgetRows );
            m_SeedRefusalLogged = true;
            m_Seed.resize( budgetRows );
        }
    }

    void WaterFlowSim::PublishSeed( WaterFlowFrame& frame )
    {
        // Rows a recorded step injected are done. A row first published at flow time T rides the frame whose step
        // ends at T + dt (this tick publishes before it advances the clock), so a recorded step later than T
        // carried it; an equal one is the step before. The renderer records a step when it builds it, not when
        // its readback lands: a row is dispatched once whatever the GPU's latency, so the same frames seed the
        // same water. Only a step of this life counts (another world's, or one before a reset, is of another).
        if ( const std::optional<WaterFlowStepped> stepped = m_World->Sink()->Stepped();
             stepped && stepped->Epoch == m_Epoch )
        {
            const float stepTime = stepped->Time;
            std::erase_if( m_Seed, [stepTime]( const SeedRow& seed )
                           { return seed.FirstPublished && *seed.FirstPublished < stepTime; } );
        }
        if ( m_Seed.empty() )
            return;

        const std::size_t cap  = FlowSourceCap( m_Desc );
        const std::size_t used = frame.Sources.size() + m_SeaEdge.size();
        const std::size_t room = cap > used ? cap - used : 0u;
        if ( room == 0u && !m_SeedRefusalLogged )
        {
            LOG_ERROR( "[Water] the river seed gets no source row: the inflows and the sea edge take {} of the {} "
                       "rows a flow step dispatches; {} seed rows wait",
                       used, cap, m_Seed.size() );
            m_SeedRefusalLogged = true;
        }
        const std::size_t count = std::min( room, m_Seed.size() );
        for ( std::size_t i = 0; i < count; ++i )
        {
            SeedRow& seed = m_Seed[i];
            if ( !seed.FirstPublished )
                seed.FirstPublished = static_cast<float>( m_Time );
            frame.Sources.push_back( seed.Row );
        }
    }

    void WaterFlowSim::BuildSeaEdge( const WaterFlowFrame& frame )
    {
        // One row per coarse cell of the outer window that lies on the water side of an ocean's waterline, within
        // one cell of it: its column (the still level over the shore field's ground) held there and driven up the
        // beach (the shore field's direction) at the shallow-water celerity sqrt( g * depth ), the speed a surge
        // runs onto the shore. The row's half-length is the cell's width across that direction, so the rows of
        // neighbouring cells cover the shore without a gap.
        m_SeaEdge.clear();
        if ( m_SeaOceans.empty() || m_SeaShore == nullptr )
            return;
        const glm::vec4& window = frame.Window.Level1;
        const float      cell   = window.w * static_cast<float>( kSeaEdgeCellTexels );
        const uint32_t   cells  = std::max( m_Desc.Size / kSeaEdgeCellTexels, 1u );
        for ( uint32_t row = 0u; row < cells; ++row )
        {
            for ( uint32_t column = 0u; column < cells; ++column )
            {
                const glm::vec2 xz = glm::vec2( window.x, window.y ) +
                                     ( glm::vec2( static_cast<float>( column ), static_cast<float>( row ) ) + 0.5f ) *
                                          cell;
                const WaterShoreSample sample = SampleWaterShoreField( *m_SeaShore, xz );
                if ( sample.ShoreDistanceCm <= 0.0f || sample.ShoreDistanceCm > cell )
                    continue; // land, or open water farther than one cell from the waterline
                const glm::vec2 up       = sample.ShoreDirection;
                const float     upLength = glm::length( up );
                if ( upLength <= 0.0f )
                    continue; // no shore direction known here
                const std::optional<float> level = StillLevelAt( m_SeaOceans, xz );
                if ( !level )
                    continue; // the shore of a river or a lake, not of an ocean
                const float depth = *level - sample.GroundCm;
                if ( depth <= 0.0f )
                    continue;
                const glm::vec2 onshore  = up / upLength;
                const float     celerity = std::sqrt( kWaveGravityCm * depth );
                const float     half     = 0.5f * cell * ( std::abs( onshore.x ) + std::abs( onshore.y ) );
                WaterFlowSource source;
                source.Place = glm::vec4( xz.x, *level, xz.y, half );
                source.Flow  = glm::vec4( onshore.x * celerity, depth, onshore.y * celerity, kFlowSourceSeaEdge );
                m_SeaEdge.push_back( source );
            }
        }
    }

    void WaterFlowSim::MeasureDrift()
    {
        // The level-0 water of the newest readback of this life: its volume (depth over the texel's area) and the
        // mean depth of its wet texels. A flow whose inflows and outflows balance holds the volume.
        const std::shared_ptr<const WaterFlowReadback> solved = m_World->Sink()->Latest();
        if ( solved == nullptr || solved == m_Measured || solved->Epoch != m_Epoch )
            return;
        m_Measured           = solved;
        const uint32_t  size = solved->Size;
        const glm::vec4 row  = solved->Window.Level0;
        if ( size == 0u || row.w <= 0.0f || solved->Texels.size() < std::size_t( size ) * size )
            return;
        double        depthSum = 0.0;
        std::uint32_t wet      = 0u;
        for ( std::size_t i = 0; i < std::size_t( size ) * size; ++i )
        {
            const float depth = solved->Texels[i].x;
            if ( depth < kFlowWetCm )
                continue;
            depthSum += static_cast<double>( depth );
            ++wet;
        }
        const double volumeM3 = depthSum * static_cast<double>( row.w ) * static_cast<double>( row.w ) * 1.0e-6;
        if ( m_LoggedVolumeM3 &&
             std::abs( volumeM3 - *m_LoggedVolumeM3 ) <= kFlowDriftLogShare * std::max( *m_LoggedVolumeM3, 1.0 ) )
            return;
        m_LoggedVolumeM3 = volumeM3;
        LOG_INFO( "[Water] flow level 0 at flow time {:.3f} s: {:.2f} m3 over {} wet texels, mean depth {:.2f} cm",
                  solved->Window.Step.x, volumeM3, wet, wet > 0u ? depthSum / static_cast<double>( wet ) : 0.0 );
    }

    void WaterFlowSim::Reset()
    {
        // Play began or ended: the bodies jump to their saved places, no velocity is carried over the jump.
        // The channel is filled again from the reset world: the seed queue and its key go with it. A new epoch
        // begins a new flow life: the renderer drops the particles of the old one, the seed ignores its readbacks.
        m_Epoch = NextEpoch();
        m_Tracked.clear();
        m_Seed.clear();
        m_SeedShore.reset();
        m_SeedWindow = glm::vec4( 0.0f );
        m_Time       = 0.0;
        m_Pending    = 0.0;
        m_Measured.reset();
        m_LoggedVolumeM3.reset();
    }

    void WaterFlowSim::Clear()
    {
        m_Epoch = NextEpoch();
        m_Tracked.clear();
        m_Refused.clear();
        m_Seed.clear();
        m_SeedShore.reset();
        m_SeedWindow        = glm::vec4( 0.0f );
        m_SeedRefusalLogged = false;
        m_SeaEdge.clear();
        m_SeaShore.reset();
        m_SeaOceans.clear();
        m_Time    = 0.0;
        m_Pending = 0.0;
        m_Measured.reset();
        m_LoggedVolumeM3.reset();
        m_World->Publish( nullptr );
        m_World->Sink()->Publish( nullptr );
    }
} // namespace Desert::Water

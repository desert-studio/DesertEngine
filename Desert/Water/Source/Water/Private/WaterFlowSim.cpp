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
        // The spline is walked in this many samples per segment to find where a river leaves the outer window.
        constexpr uint32_t kSplineSamplesPerSegment = 16u;
        // The sea edge is found on a coarse grid of the outer window: this many of its texels per cell side.
        constexpr uint32_t kSeaEdgeCellTexels = 8u;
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
        MeasureDrift();

        const std::shared_ptr<WaterFlowFrame> frame = NextFrame();
        frame->Desc                                 = m_Desc;
        frame->Epoch                                = m_Epoch;
        const glm::vec3 eye                         = camera->GetPosition();
        frame->Window.Level0                        = LevelRow( m_Desc, 0u, glm::vec2( eye.x, eye.z ) );
        frame->Window.Level1                        = LevelRow( m_Desc, 1u, glm::vec2( eye.x, eye.z ) );

        GatherObstacles( registry, *frame, static_cast<float>( seconds ) );
        GatherSources( registry, *frame );

        // The step: the finest level's Courant limit over the fastest signal known here (the sources' current and
        // celerity - a river's at its outflow, the surf's at the sea edge - the obstacles' speed), whatever the frame's time. Exactly one step per scene update whose
        // time runs, none while it is paused (the flow time stays, the renderer holds the water): the number of
        // steps is the number of frames, never a function of the frame's delta (a wall-clock one in Edit), so the
        // same frames give the same water.
        float fastest = 1.0f;
        for ( const WaterFlowSource& source : frame->Sources )
        {
            const float celerity = std::sqrt( kWaveGravityCm * std::max( source.Flow.y, 0.0f ) );
            fastest = std::max( fastest, glm::length( glm::vec2( source.Flow.x, source.Flow.z ) ) + celerity );
        }
        for ( const WaterFlowObstacleRow& obstacle : frame->Obstacles )
            fastest = std::max( fastest, glm::length( glm::vec3( obstacle.Velocity ) ) );
        const float dt = kFlowCourant * m_Desc.TexelCm( 0u ) / fastest;
        if ( seconds > 0.0 )
            m_Time += static_cast<double>( dt );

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

        // The bed under a source: the shore field the solver's passes read.
        const auto* const shoreLink = registry.try_ctx<std::shared_ptr<ECS::WaterShoreFieldSource>>();
        const std::shared_ptr<const WaterShoreField> shore =
             shoreLink != nullptr ? ( *shoreLink )->Update( registry ) : nullptr;
        frame.Shore = shore; // a reused frame drops the field of its previous fill here, a missing one included
        if ( shore == nullptr )
            return; // no bed baked yet: the solver has none either, the first bake's frame brings the sources
        const auto* const bakesLink = registry.try_ctx<std::shared_ptr<ECS::WaterRiverBakes>>();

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

            // A river's water is its rest state (its bake, which WaterFlowResolve adds to every column of the
            // window): its discharge Q = width * depth * speed of the spline enters at the head and leaves at the
            // mouth every step at the same rate, so it has no inflow row and no seed - a calm river is its bake from
            // the first step and wherever the window moves, and the particles carry only what disturbs it.
            const float halfWidth = 0.5f * data.RiverWidth;
            const auto  samples = static_cast<uint32_t>( m_SplineScratch.size() - 1u ) * kSplineSamplesPerSegment;
            // Its outflow: the last spline point inside the outer window - the mouth when the window holds it, else
            // where the river leaves the window (UE's shallow-water river: a sink at the spline's end). A disturbance
            // carried down to it leaves the flow there, where the rest state's discharge leaves.
            for ( uint32_t s = samples + 1u; s-- > 0u; )
            {
                const float     t = static_cast<float>( s ) / static_cast<float>( kSplineSamplesPerSegment );
                const glm::vec3 p = RiverSplinePoint( m_SplineScratch, t );
                if ( !InsideLevel( frame.Window.Level1, size, glm::vec2( p.x, p.z ), 0.0f ) )
                    continue;
                const glm::vec3 tangent = RiverSplineTangent( m_SplineScratch, t );
                const float     length  = glm::length( glm::vec2( tangent.x, tangent.z ) );
                if ( data.RiverFlowSpeed <= 0.0f || length <= 0.0f )
                    break; // a still river carries nothing downstream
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
        }

        // The sea edge: rebuilt only when what it is found from changed.
        if ( shore != m_SeaShore || frame.Window.Level1 != m_SeaWindow || m_SeaOceansNext != m_SeaOceans )
        {
            std::swap( m_SeaOceans, m_SeaOceansNext );
            m_SeaShore  = shore;
            m_SeaWindow = frame.Window.Level1;
            BuildSeaEdge( frame );
        }
        // The rows in order: the rivers' outflows, the sea edge.
        frame.Sources.insert( frame.Sources.end(), m_SeaEdge.begin(), m_SeaEdge.end() );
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
        // mean depth of its wet texels. A calm river is its rest state there: the volume holds from the first line.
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
        // A new epoch begins a new flow life: the renderer drops the particles of the old one (the disturbance; the
        // rivers' rest state is the bake's, never dropped), the drift instrument ignores its readbacks.
        m_Epoch = NextEpoch();
        m_Tracked.clear();
        m_Time = 0.0;
        m_Measured.reset();
        m_LoggedVolumeM3.reset();
    }

    void WaterFlowSim::Clear()
    {
        m_Epoch = NextEpoch();
        m_Tracked.clear();
        m_Refused.clear();
        m_SeaEdge.clear();
        m_SeaShore.reset();
        m_SeaOceans.clear();
        m_Time = 0.0;
        m_Measured.reset();
        m_LoggedVolumeM3.reset();
        m_World->Publish( nullptr );
        m_World->Sink()->Publish( nullptr );
    }
} // namespace Desert::Water

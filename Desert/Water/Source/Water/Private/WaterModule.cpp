#include <Water/Public/BuoyancyComponent.hpp>
#include <Water/Public/BuoyancySimulation.hpp>
#include <Water/Public/WaterBodyComponent.hpp>
#include <Water/Public/WaterBodyGather.hpp>
#include <Water/Public/WaterBodyQuery.hpp>
#include <Water/Public/WaterFallEffects.hpp>
#include <Water/Public/WaterFlowSim.hpp>
#include <Water/Public/WaterIceFloes.hpp>
#include <Water/Public/WaterImpact.hpp>
#include <Water/Public/WaterImpactEffects.hpp>
#include <Water/Public/WaterLiquidAsset.hpp>
#include <Water/Public/WaterRenderer.hpp>
#include <Water/Public/WaterRiver.hpp>
#include <Water/Public/WaterRiverBakes.hpp>
#include <Water/Public/WaterShoreFieldSource.hpp>
#include <Water/Public/WaterWaveSources.hpp>
#include <Water/Public/WaterWavesAsset.hpp>
#include <Water/Public/WaterWavesService.hpp>
#include <Water/Public/WaterZoneCommand.hpp>
#include <Water/Public/WaterZoneComponent.hpp>
#include <Water/Public/WaterZoneECSSystem.hpp>

#include <Engine/Assets/AssetManager.hpp>
#include <Engine/Assets/AssetRootSet.hpp>
#include <Engine/Core/ModuleHooks.hpp>
#include <Engine/Core/Scene.hpp>
#include <Engine/Core/WorldSystems.hpp>
#include <Engine/ECS/System/PhysicsSceneFeature.hpp>
#include <Engine/Graphic/SceneRenderer.hpp>
#include <Engine/Graphic/Systems/Scene/SingleLayerWaterPass.hpp>
#include <Common/Core/Logger.hpp>
#include <Engine/Physics/ColliderComponent.hpp>
#include <Engine/Physics/RigidBodyComponent.hpp>

#include <PhysicsCore/PhysicsWorld.hpp>

#include <glm/geometric.hpp>
#include <glm/gtc/quaternion.hpp>

#include <filesystem>
#include <format>
#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

// THE WATER MODULE (UE: the Water plugin's StartupModule). Everything water adds to the engine is registered here,
// through the engine's generic hooks: the wave service, the `.dwaves` asset type, the bodies' and zones' pools,
// the zone collector, the single layer water pass and the water subsystem of a Play's physics scene. Engine names
// only Water::StartupModule (Engine/Core/Modules.cpp).

namespace Desert::Graphic::Render
{
    void WaterZoneCommand::Execute( SceneRenderer& renderer )
    {
        // By reference: read until EndScene, which this command outlives. The pass is this module's own.
        if ( auto* water = dynamic_cast<System::WaterRenderer*>( renderer.GetSingleLayerWaterPass() ) )
            water->Submit( Zone );
    }
} // namespace Desert::Graphic::Render

namespace Desert::Water
{
    namespace
    {
        // The water of a Play's physics scene (UE UWaterSubsystem): the bodies the step's bodies are in, over the
        // landscape's ground, and the wave clock, the scene's game time; and the buoyant bodies floating in it
        // (UE UBuoyancyComponent's FBuoyancyComponentSim, run in the solver's pre-step).
        class WaterPhysicsFeature final : public ECS::IPhysicsSceneFeature
        {
        public:
            explicit WaterPhysicsFeature( Physics::PhysicsWorld& world ) : m_World( world )
            {
            }

            void BeginFrame() override
            {
            }

            void Sync( entt::registry& registry ) override
            {
                // This frame's bodies over this frame's ground. The body list is retained (WaterBodyGather:
                // re-walked only when a body is added, patched or removed) and its values read every frame, so a
                // moved or edited body is the water at once; nothing is allocated in a steady frame.
                // Bodies float on the surface the GPU drew: the world's one wave record, the renderer's.
                const auto* const sources = registry.try_ctx<std::shared_ptr<ECS::WaterWaveSources>>();
                if ( sources == nullptr )
                    return; // a world never prepared has no water
                m_Water.SetWorld( m_Gather.Gather( registry, **sources ), ShoreField( registry ) );
                // The rivers answer from the world's newest solved flow inside its windows (WaterFlowSim).
                const auto* const flow = registry.try_ctx<std::shared_ptr<WaterFlowWorld>>();
                m_FlowSeen             = flow != nullptr ? ( *flow )->Sink()->Latest() : nullptr;
                m_Water.SetFlow( m_FlowSeen );
                const std::shared_ptr<const WaterFlowFrame> frame = flow != nullptr ? ( *flow )->Frame() : nullptr;
                m_FlowFrameSources = frame != nullptr ? static_cast<int64_t>( frame->Sources.size() ) : -1;
                m_FlowFirstSource  = frame != nullptr && !frame->Sources.empty() ? frame->Sources.front()
                                                                                  : WaterFlowSource{};
                SyncBuoyant( registry );
            }

            void BeginSteps( double gameTimeSeconds ) override
            {
                // THE ONE WATER CLOCK (UE UWaterSubsystem::GetWaterTimeSeconds = the world's time): the scene's
                // game time at the steps' start, the clock the renderer draws the waves and the FFT passes at
                // (which also stamps the FFT readback the queries extrapolate from).
                m_Water.SetTime( gameTimeSeconds );
            }

            void PreStep( float dt ) override
            {
                // The water's clock advances by the FIXED step, once per substep; the pontoons then read the
                // surface of THIS step and push for this step only (a pre-step force acts on its step alone).
                m_Water.Advance( dt );
                const std::span<const glm::vec4> pontoons( m_Pontoons );
                const std::span<PontoonHold>     holds( m_Holds );
                for ( Buoyant& buoyant : m_Buoyant )
                    buoyant.SubmergedShare =
                         ApplyBuoyancy( m_World, buoyant.Body,
                                        pontoons.subspan( buoyant.FirstPontoon, buoyant.PontoonCount ),
                                        holds.subspan( buoyant.FirstPontoon, buoyant.PontoonCount ), m_Water );
                m_ProbeSeconds += dt;
                if ( m_ProbeSeconds >= kProbePeriodSeconds && !m_Buoyant.empty() )
                {
                    m_ProbeSeconds = 0.0f;
                    LogFlowProbe( 0u );
                }
            }

            // WATER-SUPREME-FIX2 measurement, one line a second: does the solved flow reach the first buoyant
            // body? Its velocity, the flow's state (a readback landed, its step time - it advances only while the
            // solver steps -, the frame's inflow rows and the rows the solve held), and per pontoon the current
            // the buoyancy pushed with (its hold) beside the solved texel under the pontoon (depth cm, velocity
            // cm/s).
            void LogFlowProbe( const std::size_t index ) const
            {
                const Buoyant&  buoyant  = m_Buoyant[index];
                const glm::vec3 position = m_World.GetPosition( buoyant.Body );
                const glm::quat rotation = m_World.GetRotation( buoyant.Body );
                const glm::vec3 velocity = m_World.GetLinearVelocity( buoyant.Body );
                std::string     line =
                     std::format( "[Water] flow probe: body {} at ({:.0f}, {:.0f}, {:.0f}) v ({:.1f}, {:.1f}, "
                                  "{:.1f}) cm/s; flow "
                                  "on {} t {:.3f} sources {} solved {} L0 ({:.0f}, {:.0f}) {:.1f} cm; pontoons",
                                  static_cast<uint32_t>( buoyant.Entity ), position.x, position.y, position.z,
                                  velocity.x, velocity.y, velocity.z, m_FlowSeen != nullptr ? 1 : 0,
                                  m_FlowSeen != nullptr ? m_FlowSeen->Window.Step.x : 0.0f, m_FlowFrameSources,
                                  m_FlowSeen != nullptr ? m_FlowSeen->Window.Counts.w : 0u,
                                  m_FlowSeen != nullptr ? m_FlowSeen->Window.Level0.x : 0.0f,
                                  m_FlowSeen != nullptr ? m_FlowSeen->Window.Level0.y : 0.0f,
                                  m_FlowSeen != nullptr ? m_FlowSeen->Window.Level0.w : 0.0f );
                // WATER-SUPREME-FIX3: is the solve wet anywhere? The first inflow row (where, how deep) and the
                // readback's wet texels per level (FlowColumnIsWater), the deepest and where it lies.
                line += std::format( " src ({:.0f}, {:.0f}, {:.0f}) depth {:.0f} v ({:.0f}, {:.0f});",
                                     m_FlowFirstSource.Place.x, m_FlowFirstSource.Place.y, m_FlowFirstSource.Place.z,
                                     m_FlowFirstSource.Flow.y, m_FlowFirstSource.Flow.x, m_FlowFirstSource.Flow.z );
                if ( m_FlowSeen != nullptr && m_FlowSeen->Size > 0u &&
                     m_FlowSeen->Texels.size() == std::size_t( m_FlowSeen->Size ) * m_FlowSeen->Size * kFlowLevels )
                {
                    const std::size_t                        size = m_FlowSeen->Size;
                    const std::array<glm::vec4, kFlowLevels> rows{ m_FlowSeen->Window.Level0,
                                                                   m_FlowSeen->Window.Level1 };
                    for ( std::size_t level = 0; level < kFlowLevels; ++level )
                    {
                        std::size_t wet = 0, deepest = 0;
                        float       maxDepth = 0.0f;
                        for ( std::size_t t = 0; t < size * size; ++t )
                        {
                            const float depth = m_FlowSeen->Texels[level * size * size + t].x;
                            wet += FlowColumnIsWater( depth ) ? 1u : 0u;
                            if ( depth > maxDepth )
                            {
                                maxDepth = depth;
                                deepest  = t;
                            }
                        }
                        line += std::format( " L{} wet {} max {:.1f} at ({:.0f}, {:.0f});", level, wet, maxDepth,
                                             rows[level].x + ( float( deepest % size ) + 0.5f ) * rows[level].w,
                                             rows[level].y + ( float( deepest / size ) + 0.5f ) * rows[level].w );
                    }
                }
                else
                    line += " readback none;";
                for ( std::size_t i = 0; i < buoyant.PontoonCount; ++i )
                {
                    const glm::vec4&   pontoon = m_Pontoons[buoyant.FirstPontoon + i];
                    const PontoonHold& hold    = m_Holds[buoyant.FirstPontoon + i];
                    const glm::vec3    centre  = position + rotation * glm::vec3( pontoon );
                    const float        bottomY = centre.y - pontoon.w;
                    line += hold.Valid ? std::format( " [{} hold v ({:.0f}, {:.0f}) imm {:.0f}", i,
                                                      hold.Velocity.x, hold.Velocity.z, hold.SurfaceY - bottomY )
                                       : std::format( " [{} no hold", i );
                    const WaterFlowSample s =
                         m_FlowSeen != nullptr ? SampleFlow( *m_FlowSeen, glm::vec2( centre.x, centre.z ), 0.0f )
                                               : WaterFlowSample{};
                    line += s.Simulated ? std::format( " | d {:.0f} v ({:.0f}, {:.0f})]", s.DepthCm,
                                                       s.VelocityCmS.x, s.VelocityCmS.y )
                                        : std::string( " | unsolved]" );
                }
                LOG_INFO( "{}", line );
            }

            void AfterStep( entt::registry& registry ) override
            {
                for ( const Buoyant& buoyant : m_Buoyant )
                    if ( auto* component = registry.try_get<ECS::BuoyancyComponent>( buoyant.Entity ) )
                        component->SubmergedShare = buoyant.SubmergedShare;
                // The frame's disturbances of the surface, for the zone system to draw (WaterImpact.hpp): one per
                // buoyant body that is in the water or just left it - an entry or exit (its share changed) or a
                // slide through the liquid (a wake). Over the frame's steps: the share before them and after.
                auto* const impacts = registry.try_ctx<WaterImpactQueue>();
                if ( impacts == nullptr )
                    return; // a world never prepared draws no water
                for ( const Buoyant& buoyant : m_Buoyant )
                    if ( const std::optional<WaterImpact> impact = ImpactOf( buoyant ) )
                        impacts->Push( *impact );
            }

            void PublishEvents( entt::registry& /*registry*/ ) override
            {
            }

        private:
            // One buoyant body of this frame: its live physics body and its pontoons, a range of m_Pontoons.
            struct Buoyant
            {
                entt::entity        Entity         = entt::null;
                Physics::BodyHandle Body           = Physics::kInvalidBody;
                std::size_t         FirstPontoon   = 0;
                std::size_t         PontoonCount   = 0;
                float               SubmergedShare = 0.0f; // after this frame's steps
                float               SubmergedWas   = 0.0f; // after the last frame's steps
                float               RadiusCm       = 0.0f; // of the pontoons' footprint in the body's XZ
            };

            // The disturbance @p buoyant made this frame, or none: out of every water and staying out, or floating
            // at rest with the liquid. Read from the physics body after the steps and from the holds of its own
            // pontoons: the water the body is in is answered where the pontoons ask it, at their lowest points, and
            // nowhere else (a body whose centre sits on the surface is in the water as soon as its bottom is). The
            // deepest pontoon's hold names the water body, its current and its surface. A pontoon without a valid
            // hold (no water under it this step, or a surface whose first answer is not ready yet) gives nothing.
            [[nodiscard]] std::optional<WaterImpact> ImpactOf( const Buoyant& buoyant ) const
            {
                if ( buoyant.SubmergedShare <= 0.0f && buoyant.SubmergedWas <= 0.0f )
                    return std::nullopt;
                const glm::vec3    position = m_World.GetPosition( buoyant.Body );
                const glm::quat    rotation = m_World.GetRotation( buoyant.Body );
                const PontoonHold* deepest  = nullptr;
                float              depth    = 0.0f;
                for ( std::size_t i = buoyant.FirstPontoon; i < buoyant.FirstPontoon + buoyant.PontoonCount; ++i )
                {
                    const PontoonHold& hold = m_Holds[i];
                    if ( !hold.Valid )
                        continue;
                    const glm::vec4& pontoon = m_Pontoons[i];
                    const float      bottom  = ( position + rotation * glm::vec3( pontoon ) ).y - pontoon.w;
                    const float      under   = hold.SurfaceY - bottom;
                    if ( deepest == nullptr || under > depth )
                    {
                        deepest = &hold;
                        depth   = under;
                    }
                }
                if ( deepest == nullptr )
                    return std::nullopt;
                const glm::vec3 velocity = m_World.GetLinearVelocity( buoyant.Body );
                // The liquid's own horizontal velocity at the body (a river's current, a body's drift): it carries
                // the field. The body's velocity relative to it is the slide: a body held against a current and a
                // body towed through still water make the same wake.
                const glm::vec2   flow = glm::vec2( deepest->Velocity.x, deepest->Velocity.z );
                const WaterImpact impact{ .PositionXZ   = glm::vec2( position.x, position.z ),
                                          .RadiusCm     = buoyant.RadiusCm,
                                          .SpeedCmS     = -velocity.y,
                                          .SlideXZ      = glm::vec2( velocity.x, velocity.z ) - flow,
                                          .FlowXZ       = flow,
                                          .Body         = deepest->Body,
                                          .SubmergedNow = buoyant.SubmergedShare,
                                          .SubmergedWas = buoyant.SubmergedWas,
                                          .SurfaceY     = deepest->SurfaceY,
                                          .EntrySplash  = deepest->Liquid.EntrySplash };
                // A floating body jitters by float noise every step: below these it is at rest, not a disturbance.
                constexpr float kStillShare = 1.0e-3f; // of the body's volume
                constexpr float kStillSlide = 1.0f;    // cm/s
                if ( std::abs( impact.SubmergedNow - impact.SubmergedWas ) < kStillShare &&
                     glm::length( impact.SlideXZ ) < kStillSlide )
                    return std::nullopt;
                return impact;
            }

            // The radius of the pontoons' footprint seen from above, in the body's frame: the waterline section of
            // an upright body.
            [[nodiscard]] static float FootprintRadius( const std::span<const glm::vec4> pontoons ) noexcept
            {
                float radius = 0.0f;
                for ( const glm::vec4& pontoon : pontoons )
                    radius = std::max( radius, glm::length( glm::vec2( pontoon.x, pontoon.z ) ) + pontoon.w );
                return radius;
            }

            // The field the water is drawn over, baked here when the world has none yet.
            static std::shared_ptr<const WaterShoreField> ShoreField( entt::registry& registry )
            {
                const auto* const source = registry.try_ctx<std::shared_ptr<ECS::WaterShoreFieldSource>>();
                return source != nullptr ? ( *source )->UpdateNow( registry ) : nullptr;
            }

            // This frame's buoyant bodies, read from their components here (on the frame, before the steps) so
            // the pre-step reads no registry. A dynamic or kinematic body: a kinematic one ignores the forces (Jolt
            // adds a force to a dynamic body only) but its submerged share and the rings and wakes it leaves are
            // measured as a dynamic one's. A static body never moves through the water. The storage is reused, so a
            // steady frame allocates nothing.
            void SyncBuoyant( entt::registry& registry )
            {
                std::swap( m_Buoyant, m_LastBuoyant );
                std::swap( m_Holds, m_LastHolds );
                m_Buoyant.clear();
                m_Pontoons.clear();
                m_Holds.clear();
                auto buoyants = registry.view<ECS::BuoyancyComponent, ECS::RigidBodyComponent>();
                for ( const entt::entity entity : buoyants )
                {
                    const ECS::BuoyancyComponent&  buoyancy  = buoyants.get<ECS::BuoyancyComponent>( entity );
                    const ECS::RigidBodyComponent& rigidBody = buoyants.get<ECS::RigidBodyComponent>( entity );
                    if ( rigidBody.RuntimeBody == Physics::kInvalidBody ||
                         rigidBody.Data.Type == Physics::BodyType::Static || m_Refused.contains( entity ) )
                        continue;
                    const std::size_t first = m_Pontoons.size();
                    if ( buoyancy.Data.PontoonSource == ECS::BuoyancyPontoonSource::Manual )
                    {
                        const auto manual = ECS::ManualPontoonsOf( buoyancy.Data );
                        m_Pontoons.insert( m_Pontoons.end(), manual.begin(), manual.end() );
                    }
                    else
                    {
                        const auto* collider = registry.try_get<ECS::ColliderComponent>( entity );
                        std::string error    = collider != nullptr ? std::string{} : std::string( "it has no Collider" );
                        if ( collider == nullptr ||
                             !CutColliderPontoons( collider->Data, buoyancy.Data.ColliderCellsPerAxis, m_Pontoons,
                                                   error ) )
                        {
                            m_Refused.insert( entity );
                            LOG_ERROR( "[Water] entity {} does not float: its Pontoon Source is Collider and {}",
                                       static_cast<uint32_t>( entity ), error );
                            continue;
                        }
                    }
                    if ( m_Pontoons.size() == first )
                        continue; // a Manual list with no pontoon: nothing to float on
                    m_Holds.resize( m_Pontoons.size() );
                    const std::size_t count = m_Pontoons.size() - first;
                    // A frame with no step leaves the share where the last frame's steps put it.
                    const float was = KeepHolds( entity, first, count );
                    const std::span<const glm::vec4> own = std::span<const glm::vec4>( m_Pontoons ).subspan( first, count );
                    m_Buoyant.push_back( Buoyant{ .Entity         = entity,
                                                  .Body           = rigidBody.RuntimeBody,
                                                  .FirstPontoon   = first,
                                                  .PontoonCount   = count,
                                                  .SubmergedShare = was,
                                                  .SubmergedWas   = was,
                                                  .RadiusCm       = FootprintRadius( own ) } );
                }
            }

            // The pontoons' last ready answers move with them from frame to frame (the bodies' order is the view's,
            // so the last frame's row is at this one's index unless a body came or went). Returns the body's
            // submerged share after the last frame's steps, 0 for a body new to the water.
            float KeepHolds( const entt::entity entity, const std::size_t first, const std::size_t count )
            {
                const auto row  = m_LastBuoyant.begin() + static_cast<std::ptrdiff_t>(
                                                             std::min( m_Buoyant.size(), m_LastBuoyant.size() ) );
                const auto same = [entity]( const Buoyant& b ) { return b.Entity == entity; };
                const auto last = row != m_LastBuoyant.end() && same( *row )
                                       ? row
                                       : std::find_if( m_LastBuoyant.begin(), m_LastBuoyant.end(), same );
                if ( last == m_LastBuoyant.end() || last->PontoonCount != count )
                    return 0.0f;
                std::copy_n( m_LastHolds.begin() + static_cast<std::ptrdiff_t>( last->FirstPontoon ), count,
                             m_Holds.begin() + static_cast<std::ptrdiff_t>( first ) );
                return last->SubmergedShare;
            }

            Physics::PhysicsWorld& m_World;
            WaterSubsystem         m_Water;
            ECS::WaterBodyGather   m_Gather;
            std::vector<Buoyant>   m_Buoyant;
            std::vector<glm::vec4> m_Pontoons;
            std::vector<PontoonHold> m_Holds; // one per pontoon
            std::vector<Buoyant>     m_LastBuoyant; // the last frame's, for KeepHolds
            std::vector<PontoonHold> m_LastHolds;
            // The flow probe (LogFlowProbe): the readback the queries answer from, the newest frame's inflow rows
            // (-1: no flow world), the simulated seconds since the last line.
            static constexpr float                   kProbePeriodSeconds = 1.0f;
            std::shared_ptr<const WaterFlowReadback> m_FlowSeen;
            int64_t                                  m_FlowFrameSources = -1;
            WaterFlowSource                          m_FlowFirstSource; // the newest frame's first inflow row
            float                                    m_ProbeSeconds     = 0.0f;
            // Buoyant bodies whose collider cannot be cut into pontoons, refused once per entity per Play.
            std::unordered_set<entt::entity> m_Refused;
        };

        // The world's wave record: made with the scene, in its registry's context, for every reader. It ends with
        // the world's entities (Scene::Clear): the next scene's ocean is another one.
        class WaterWaveSceneState final : public Core::ISceneModuleState
        {
        public:
            explicit WaterWaveSceneState( entt::registry& registry )
                 : m_Sources( std::make_shared<ECS::WaterWaveSources>() )
            {
                registry.set<std::shared_ptr<ECS::WaterWaveSources>>( m_Sources );
            }

            // Refreshed by the module's Prepares hook, before the frame's systems.
            void Tick( Core::Scene& /*scene*/, entt::registry& /*registry*/, double /*seconds*/ ) override
            {
            }

            void Reset() override
            {
            }

            void Clear() override
            {
                m_Sources->Reset();
            }

        private:
            std::shared_ptr<ECS::WaterWaveSources> m_Sources;
        };

        // The world's river bakes (ECS::WaterRiverBakes): made with the scene, in its registry's context, for every
        // reader; refreshed by the module's Prepares hook. They end with the world's entities (Scene::Clear).
        class WaterRiverBakesSceneState final : public Core::ISceneModuleState
        {
        public:
            explicit WaterRiverBakesSceneState( entt::registry& registry )
                 : m_Bakes( std::make_shared<ECS::WaterRiverBakes>() )
            {
                registry.set<std::shared_ptr<ECS::WaterRiverBakes>>( m_Bakes );
            }

            // Refreshed by the module's Prepares hook, before the frame's systems.
            void Tick( Core::Scene& /*scene*/, entt::registry& /*registry*/, double /*seconds*/ ) override
            {
            }

            void Reset() override
            {
            }

            void Clear() override
            {
                m_Bakes->Reset();
            }

        private:
            std::shared_ptr<ECS::WaterRiverBakes> m_Bakes;
        };
    } // namespace

    void StartupModule()
    {
        ECS::RegisterPhysicsSceneFeature(
             []( Physics::PhysicsWorld& world ) -> std::unique_ptr<ECS::IPhysicsSceneFeature>
             { return std::make_unique<WaterPhysicsFeature>( world ); } );
        Graphic::System::RegisterSingleLayerWaterPass(
             []( Graphic::SceneRenderer* renderer, const std::shared_ptr<Graphic::Framebuffer>& target )
                  -> std::shared_ptr<Graphic::System::ISingleLayerWaterPass>
             { return std::make_shared<Graphic::System::WaterRenderer>( renderer, target ); } );

        Core::ModuleHookLists& hooks = Core::ModuleHooks();
        // THE ASSETS A WATER BODY NAMES ARE ROOTS of the loaded scene (UE: UWaterBodyComponent's WaterMaterial is
        // a hard reference of the level). Without this walker the eviction swept after a scene open released the
        // body's `.demat` textures while WaterRenderer still drew them, and the material cell kept a freed image.
        hooks.AssetRoots.push_back(
             []( entt::registry& registry, Assets::AssetRootSet& roots )
             {
                 for ( const auto entity : registry.view<ECS::WaterBodyComponent>() )
                 {
                     const ECS::WaterBodyData& body = registry.get<ECS::WaterBodyComponent>( entity ).Data;
                     roots.Mark( body.WaterMaterial, "a water body draws with it" );
                     roots.Mark( body.WaterWaves, "a water body moves by it" );
                     roots.Mark( body.Liquid, "a water body is made of it" );
                     roots.Mark( body.FallSpray, "a water body's falls play it" );
                     roots.Mark( body.FallMist, "a water body's falls play it" );
                     roots.Mark( body.FallSound, "a water body's falls play it" );
                 }
             } );
        hooks.Services.push_back( { []( const std::weak_ptr<Assets::AssetManager>& assets )
                                    { Runtime::GetWaterWavesService()->BindAssetManager( assets ); },
                                    []() { Runtime::GetWaterWavesService()->Clear(); } } );
        // A water body's wave set (WaterBodyData::WaterWaves), announced, not read: WaterWavesService reads the
        // `.dwaves` when Play gathers the bodies, and the asset's constructor adopts the handle its header GUID
        // names - so a reference stored BY GUID is the row under that handle, wherever the file has since moved.
        hooks.AssetTypes.push_back(
             { "WaterWavesAsset",
               []( Assets::AssetManager& m, const std::filesystem::path& full ) -> std::uint64_t
               {
                   auto a = m.FindByPath<Assets::WaterWavesAsset>( full );
                   if ( !a )
                       a = m.CreateAsset<Assets::WaterWavesAsset>( full, /*loadAfterCreate=*/false );
                   return a ? static_cast<std::uint64_t>( a->GetMetadata().Handle ) : 0;
               },
               []( const Assets::AssetManager& m, std::uint64_t handle ) -> bool {
                   return static_cast<bool>(
                        m.FindByHandle<Assets::WaterWavesAsset>( Assets::AssetHandle( handle ) ) );
               } } );
        // A water body's liquid (WaterBodyData::Liquid), announced, not read: the world's ECS::WaterLiquids reads
        // the `.deliquid` in the Prepares step below; the constructor adopts the handle its header GUID names.
        hooks.AssetTypes.push_back(
             { "WaterLiquidAsset",
               []( Assets::AssetManager& m, const std::filesystem::path& full ) -> std::uint64_t
               {
                   auto a = m.FindByPath<Assets::WaterLiquidAsset>( full );
                   if ( !a )
                       a = m.CreateAsset<Assets::WaterLiquidAsset>( full, /*loadAfterCreate=*/false );
                   return a ? static_cast<std::uint64_t>( a->GetMetadata().Handle ) : 0;
               },
               []( const Assets::AssetManager& m, std::uint64_t handle ) -> bool {
                   return static_cast<bool>(
                        m.FindByHandle<Assets::WaterLiquidAsset>( Assets::AssetHandle( handle ) ) );
               } } );
        // WATER-UNDERWATER: a saved .dwaves is watched here -> ContentRegistry::Update marks it written ->
        // WaterWavesService re-reads it (WrittenSince) and rebuilds the set's waves without a restart; the poll
        // itself has nothing to reload.
        hooks.HotReloads.push_back(
             { []( Assets::AssetManager& assetManager, std::vector<std::shared_ptr<Assets::AssetBase>>& watched )
               {
                   for ( const auto& [handle, asset] : assetManager.FindAllByType<Assets::WaterWavesAsset>() )
                       if ( asset )
                           watched.push_back( asset );
                   // A saved .deliquid: read again by the poll below.
                   for ( const auto& [handle, asset] : assetManager.FindAllByType<Assets::WaterLiquidAsset>() )
                       if ( asset )
                           watched.push_back( asset );
               },
               []( Assets::AssetManager& assetManager,
                   const std::function<bool( const std::filesystem::path& )>& changed )
               {
                   // A saved .deliquid is read again here; the worlds' WaterLiquids take it by its revision.
                   for ( const auto& [handle, asset] : assetManager.FindAllByType<Assets::WaterLiquidAsset>() )
                       if ( asset && changed( asset->GetMetadata().Filepath ) )
                           if ( auto loaded = asset->LoadFromFile(); !loaded )
                               LOG_ERROR( "[Water] Liquid '{}' was saved but does not read: {}",
                                          asset->GetMetadata().Filepath.string(), loaded.GetError() );
               } } );
        // The bodies are gathered by the physics feature and the zone collector inside parallel groups.
        hooks.Prepares.push_back(
             []( entt::registry& r )
             {
                 r.prepare<ECS::WaterBodyComponent>();
                 r.prepare<ECS::BuoyancyComponent>();
                 r.prepare<ECS::WaterZoneComponent>();
                 // Its one creation, before the parallel readers (WaterShoreFieldSource).
                 if ( r.try_ctx<std::shared_ptr<ECS::WaterShoreFieldSource>>() == nullptr )
                     r.set<std::shared_ptr<ECS::WaterShoreFieldSource>>(
                          std::make_shared<ECS::WaterShoreFieldSource>() );
                 // The frame's impacts, written by the physics step and drained by the zone system (by value).
                 if ( r.try_ctx<WaterImpactQueue>() == nullptr )
                     r.set<WaterImpactQueue>();
                 // The bodies' liquids: a host whose world has no WaterLiquids row (no asset manager) gets one
                 // that refuses every non-empty Liquid slot by name, so such a body is left out, not fresh water.
                 if ( r.try_ctx<std::shared_ptr<ECS::WaterLiquids>>() == nullptr )
                     r.set<std::shared_ptr<ECS::WaterLiquids>>(
                          std::make_shared<ECS::WaterLiquids>( std::weak_ptr<Assets::AssetManager>{} ) );
                 // Before the wave record: the gathers read the liquids resolved here, serially.
                 r.ctx<std::shared_ptr<ECS::WaterLiquids>>()->Refresh( r );
                 // Once a frame, serially and before any system: the record every reader of the frame sees - a
                 // paste, an undo and a scene without a zone are validated here like a load.
                 const auto& sources = r.ctx<std::shared_ptr<ECS::WaterWaveSources>>();
                 sources->Refresh( r );
                 // Then the rivers' bakes (their receivers are the oceans the wave record did not refuse).
                 r.ctx<std::shared_ptr<ECS::WaterRiverBakes>>()->Refresh( r, *sources );
             } );
        hooks.SceneLoadChecks.push_back(
             []( const Core::Scene& scene, std::string_view /*sceneName*/ )
             {
                 const entt::registry& r = scene.GetRegistry();
                 if ( const auto* const sources = r.try_ctx<std::shared_ptr<ECS::WaterWaveSources>>() )
                     ( *sources )->SceneLoaded( r );
             } );
        hooks.SceneStates.push_back( []( entt::registry& registry ) -> std::unique_ptr<Core::ISceneModuleState>
                                     { return std::make_unique<WaterWaveSceneState>( registry ); } );
        hooks.SceneStates.push_back( []( entt::registry& registry ) -> std::unique_ptr<Core::ISceneModuleState>
                                     { return std::make_unique<WaterRiverBakesSceneState>( registry ); } );
        // The world's flow near its view (WATER-SUPREME D1): the windows, obstacles and inflows the renderer
        // solves, and the readback slot the queries answer from (WaterFlowWorld, registry context).
        hooks.SceneStates.push_back( []( entt::registry& registry ) -> std::unique_ptr<Core::ISceneModuleState>
                                     { return std::make_unique<WaterFlowSim>( registry ); } );
        // The floes cut from each frozen body's ice: rigid bodies the water carries (WaterIceFloes).
        hooks.SceneStates.push_back( []( entt::registry& /*registry*/ ) -> std::unique_ptr<Core::ISceneModuleState>
                                     { return std::make_unique<WaterIceFloes>(); } );
        // The spray, mist and sound of every river's falls.
        hooks.SceneStates.push_back( []( entt::registry& /*registry*/ ) -> std::unique_ptr<Core::ISceneModuleState>
                                     { return std::make_unique<WaterFallEffects>(); } );
        // The crown a body throws on entering a liquid: its liquid's EntrySplash VFX system (WaterImpactEffects).
        hooks.SceneStates.push_back( []( entt::registry& /*registry*/ ) -> std::unique_ptr<Core::ISceneModuleState>
                                     { return std::make_unique<WaterImpactEffects>(); } );
        // The water zones and the bodies inside them (WATER-W6): one command per zone.
        // The world's liquids (ECS::WaterLiquids), before the zones that draw them; a dedicated server floats
        // bodies too. The asset manager is optional: without one every non-empty Liquid slot is refused by name.
        hooks.WorldSystems.push_back(
             { "WaterLiquids", Core::WorldStage::ModuleDraw, 15,
               static_cast<Core::WorldKindMask>( Core::kDrawnWorlds | Core::MaskOf( Core::WorldKind::DedicatedServer ) ),
               false, false,
               []( Core::Scene& scene, const Core::WorldServices& services )
               {
                   std::weak_ptr<Assets::AssetManager> assets;
                   if ( services.Assets != nullptr )
                       assets = services.Assets->weak_from_this();
                   scene.GetRegistry().set<std::shared_ptr<ECS::WaterLiquids>>(
                        std::make_shared<ECS::WaterLiquids>( std::move( assets ) ) );
               } } );
        // The world's reader of the liquids' entry VFX systems (WaterEntrySplashes), for WaterImpactEffects' crowns.
        hooks.WorldSystems.push_back( { "WaterEntrySplashes", Core::WorldStage::ModuleDraw, 16, Core::kDrawnWorlds, false,
                                        false,
                                        []( Core::Scene& scene, const Core::WorldServices& services )
                                        {
                                            std::weak_ptr<Assets::AssetManager> assets;
                                            if ( services.Assets != nullptr )
                                                assets = services.Assets->weak_from_this();
                                            scene.GetRegistry().set<std::shared_ptr<WaterEntrySplashes>>(
                                                 std::make_shared<WaterEntrySplashes>( std::move( assets ) ) );
                                        } } );
        hooks.WorldSystems.push_back( { "WaterZone", Core::WorldStage::ModuleDraw, 20, Core::kDrawnWorlds, false, false,
                                        []( Core::Scene& scene, const Core::WorldServices& /*services*/ )
                                        { scene.AddSystem<ECS::WaterZoneECSSystem>(); } } );
    }
} // namespace Desert::Water

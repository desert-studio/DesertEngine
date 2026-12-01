#pragma once

#include <Engine/ECS/System/System.hpp>
#include <Engine/ECS/EntityVisibility.hpp>
#include <Water/Public/WaterFlowSim.hpp>
#include <Water/Public/WaterImpact.hpp>
#include <Water/Public/WaterLiquidResolve.hpp>
#include <Water/Public/WaterRiverBakes.hpp>
#include <Water/Public/WaterWaveSources.hpp>
#include <Water/Public/WaterShoreFieldSource.hpp>
#include <Water/Public/WaterZoneCommand.hpp>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <vector>
#include <Engine/ECS/TransformComponent.hpp>
#include <Water/Public/WaterBodyComponent.hpp>
#include <Water/Public/WaterZoneComponent.hpp>

namespace Desert::ECS
{
    /**
     * @brief Collects the scene's water zones for the frame (WATER-W6).
     *
     * A pure render-data collector: every visible WaterZoneComponent (placed at its entity's X, Z) becomes one
     * WaterZoneCommand carrying the footprints of the water bodies (WaterBodyComponent: the entity's Y is the
     * still level, OceanExtents the footprint around it) — the water the zone's quadtree draws. The GPU half is
     * Graphic::System::WaterRenderer.
     *
     * Each zone also carries the world's SHORE FIELD (Water::WaterShoreField), the one WaterShoreFieldSource
     * bakes for the registry; until the first bake is done no water is drawn.
     *
     * A zone draws only the bodies whose footprint overlaps it, and a body overlapped by several zones is drawn
     * by the zone of the lowest entity (WATER-NEXTGEN D14): two zones over one sea draw it once.
     *
     * The world's surface impacts (Water::WaterImpactQueue, registry context) are drained here once a frame into
     * the first emitted zone, and so is the world's flow frame and its readback slot (Water::WaterFlowWorld): one
     * solve per world, whatever the zones.
     *
     * Safe to run in parallel with the other collectors: it reads component state, the shore field's source
     * serialises its own two readers, ECS::LiquidOfBody reads a cache refreshed serially in the Prepares step, and
     * the impact queue is written only on the physics pre-step (never by a same-frame collector), so draining it
     * here races with nobody.
     */
    class WaterZoneECSSystem final : public System
    {
    public:
        bool CanRunParallel() const override
        {
            return true;
        }

        void Update( entt::registry& registry, Graphic::Render::RenderCommandBuffer& renderCommandBuffer,
                     const Common::Timestep& /*ts*/ ) override
        {
            // The impacts since the last drain: taken first, whatever this frame draws (no zone, no wave record,
            // no bakes included), so an old splash is never replayed.
            std::vector<Water::WaterImpact> impacts;
            if ( auto* const queue = registry.try_ctx<Water::WaterImpactQueue>() )
            {
                impacts.assign( queue->Pending().begin(), queue->Pending().end() );
                queue->Clear();
            }
            const auto zones = registry.view<WaterZoneComponent, TransformComponent>();
            if ( zones.begin() == zones.end() )
                return;

            // The world's wave record, refreshed by the module's Prepares hook before any system of the frame.
            const auto* const sources = registry.try_ctx<std::shared_ptr<WaterWaveSources>>();
            if ( sources == nullptr )
                return;
            const WaterWaveSources& waves = **sources;
            // The world's river bakes (WaterRiverBakes, refreshed right after the wave record): a river is drawn
            // from its bake, never baked here.
            const auto* const bakesLink = registry.try_ctx<std::shared_ptr<WaterRiverBakes>>();
            if ( bakesLink == nullptr )
                return;
            const WaterRiverBakes& bakes = **bakesLink;
            // A hidden body, a second ocean (WaterWaveSources), a river with no bake (WaterRiverBakes refused
            // the world) and a body whose liquid asset was refused (ECS::LiquidOfBody logged it) are no water.
            const auto view     = registry.view<WaterBodyComponent, TransformComponent>();
            const auto liquidOf = [&registry, &view]( const entt::entity entity )
            {
                return LiquidOfBody( registry, view.get<WaterBodyComponent>( entity ).Data.Liquid );
            };
            const auto absent = [&waves, &registry, &bakes, &view, &liquidOf]( const entt::entity entity )
            {
                return ECS::IsHidden( registry, entity ) || waves.IsRefused( entity ) ||
                       ( view.get<WaterBodyComponent>( entity ).Data.Type == Water::WaterBodyType::River &&
                         bakes.Find( entity ) == nullptr ) ||
                       !liquidOf( entity ).has_value();
            };

            // A hidden body is no water, as a hidden mesh is no geometry. The visible bodies are compared with the
            // rows the zones drew last frame; only a change builds new rows (immutable and shared by every zone's
            // draw, so the renderer may still hold the old ones). A steady frame allocates nothing here. A river's
            // rows follow its bake: any changed bake (WaterRiverBakes::Revision) builds new rows.
            const auto footprint = [&view]( const entt::entity entity )
            {
                const glm::vec3& location = view.get<TransformComponent>( entity ).GetTranslation();
                const glm::vec2  half     = 0.5f * view.get<WaterBodyComponent>( entity ).Data.OceanExtents;
                const glm::vec2  centre( location.x, location.z );
                return Water::WaterQuadTreeBody{
                     .FootprintMin = centre - half, .FootprintMax = centre + half, .SurfaceY = location.y };
            };
            // The wave lane a body is drawn with: its own, or, for a river that ends in an ocean (Water::RiverMouth),
            // that ocean's (faded in over Mouth.Radius by the tiles, WaterMouthWeight).
            const auto waveLaneOf = [&waves, &bakes, &view]( const entt::entity entity ) -> int32_t
            {
                if ( view.get<WaterBodyComponent>( entity ).Data.Type == Water::WaterBodyType::River )
                {
                    const WaterRiverBakes::River* const river = bakes.Find( entity );
                    if ( river != nullptr && river->Flow->Mouth )
                        return waves.LaneOf( static_cast<entt::entity>( river->Flow->Mouth->Into ) );
                }
                return waves.LaneOf( entity );
            };
            bool   same    = m_Bodies != nullptr && m_Bodies->RiverRevision == bakes.Revision();
            size_t visible = 0;
            for ( const entt::entity entity : view )
            {
                if ( !same )
                    break;
                if ( absent( entity ) )
                    continue;
                const size_t                            i    = visible++;
                const Graphic::System::WaterZoneBodies& rows = *m_Bodies;
                if ( i >= rows.Footprints.size() )
                {
                    same = false;
                    break;
                }
                const WaterBodyData& data     = view.get<WaterBodyComponent>( entity ).Data;
                const glm::vec3&     location = view.get<TransformComponent>( entity ).GetTranslation();
                same = static_cast<uint32_t>( entity ) == rows.Ids[i] && data.Type == rows.Types[i] &&
                       data.WaterMaterial == rows.Materials[i] &&
                       waveLaneOf( entity ) == rows.WaveLanes[i] &&
                       glm::vec2( location.x, location.z ) == rows.WaveOrigins[i] &&
                       SameIce( data.Ice, rows.Ice[i] ) && SameLiquid( *liquidOf( entity ), rows.Liquids[i] );
                if ( same && data.Type != Water::WaterBodyType::River ) // a river's footprint follows from its bake
                {
                    const Water::WaterQuadTreeBody body = footprint( entity );
                    same                                = body.FootprintMin == rows.Footprints[i].FootprintMin &&
                           body.FootprintMax == rows.Footprints[i].FootprintMax &&
                           body.SurfaceY == rows.Footprints[i].SurfaceY;
                }
            }
            if ( !same || visible != m_Bodies->Footprints.size() )
            {
                auto rows           = std::make_shared<Graphic::System::WaterZoneBodies>();
                rows->RiverRevision = bakes.Revision();
                for ( const entt::entity entity : view )
                {
                    if ( absent( entity ) )
                        continue;
                    const WaterBodyData& data     = view.get<WaterBodyComponent>( entity ).Data;
                    const glm::vec3&     location = view.get<TransformComponent>( entity ).GetTranslation();
                    Water::WaterQuadTreeBody body     = footprint( entity );
                    std::shared_ptr<const Water::RiverFlowField> flow;
                    if ( data.Type == Water::WaterBodyType::River )
                    {
                        flow = bakes.Find( entity )->Flow; // present: absent() skipped a river without one
                        // A river is drawn over its ribbon at its mean level, over every ocean it crosses.
                        body = Water::WaterQuadTreeBody{
                             .FootprintMin = flow->Min,
                             .FootprintMax = flow->Size.x != 0u ? flow->Min + flow->Extent : flow->Min - 1.0f,
                             .SurfaceY     = flow->SurfaceY,
                             .Priority     = Water::WaterBodyPriority( data.Type ),
                             .Ribbon       = flow };
                    }
                    rows->Footprints.push_back( std::move( body ) );
                    rows->Ids.push_back( static_cast<uint32_t>( entity ) );
                    rows->Types.push_back( data.Type );
                    rows->Flows.push_back( std::move( flow ) );
                    rows->Materials.push_back( data.WaterMaterial );
                    rows->WaveLanes.push_back( waveLaneOf( entity ) );
                    rows->WaveOrigins.emplace_back( location.x, location.z );
                    rows->Ice.push_back( data.Ice );
                    rows->Liquids.push_back( *liquidOf( entity ) ); // present: absent() skipped a refused one
                }
                m_Bodies = std::move( rows );
            }
            if ( m_Bodies->Footprints.empty() )
                return;

            const auto* const source = registry.try_ctx<std::shared_ptr<WaterShoreFieldSource>>();
            const auto        shore  = source != nullptr ? ( *source )->Update( registry ) : nullptr;
            if ( shore == nullptr )
                return; // the first bake is running: a later frame draws the water

            // The world's flow (Water::WaterFlowSim, ticked after the systems: the last update's frame): null
            // before its first update with a camera, and then the water draws its baked answer.
            std::shared_ptr<const Water::WaterFlowFrame>  flow;
            std::shared_ptr<Water::WaterFlowReadbackSink> flowSink;
            if ( const auto* const world = registry.try_ctx<std::shared_ptr<Water::WaterFlowWorld>>() )
            {
                flow     = ( *world )->Frame();
                flowSink = ( *world )->Sink();
            }

            // The visible zones in entity order: a body goes to the lowest zone that overlaps it.
            m_ZoneScratch.clear();
            for ( const entt::entity entity : zones )
            {
                if ( ECS::IsHidden( registry, entity ) )
                    continue;
                const glm::vec3& location = zones.get<TransformComponent>( entity ).GetTranslation();
                const glm::vec2  centre( location.x, location.z );
                const glm::vec2  half = 0.5f * zones.get<WaterZoneComponent>( entity ).Data.ZoneExtent;
                m_ZoneScratch.push_back( ZoneRows{ .Zone = entity, .Min = centre - half, .Max = centre + half } );
            }
            std::sort( m_ZoneScratch.begin(), m_ZoneScratch.end(),
                       []( const ZoneRows& a, const ZoneRows& b ) { return a.Zone < b.Zone; } );
            const bool zonesSame = m_ZoneSource == m_Bodies && m_ZoneScratch.size() == m_Zones.size() &&
                                   std::equal( m_ZoneScratch.begin(), m_ZoneScratch.end(), m_Zones.begin(),
                                               []( const ZoneRows& a, const ZoneRows& b )
                                               { return a.Zone == b.Zone && a.Min == b.Min && a.Max == b.Max; } );
            if ( !zonesSame )
                BuildZoneRows();

            for ( const ZoneRows& zone : m_Zones )
            {
                if ( zone.Rows == nullptr )
                    continue; // no visible body overlaps it, or a lower zone took them all
                const glm::vec3&     location = zones.get<TransformComponent>( zone.Zone ).GetTranslation();
                const WaterZoneData& data     = zones.get<WaterZoneComponent>( zone.Zone ).Data;

                Graphic::System::WaterZoneDraw draw;
                draw.Zone.ZoneCenter         = glm::vec2( location.x, location.z );
                draw.Zone.ZoneExtent         = data.ZoneExtent;
                draw.Zone.TileSize           = data.TileSize;
                draw.Zone.TessellationFactor = data.TessellationFactor;
                draw.Zone.LODScale           = data.LODScale;
                draw.Bodies                  = zone.Rows;
                draw.Waves                   = waves.Table();
                draw.Shore                   = shore;
                draw.Impacts                 = std::exchange( impacts, {} ); // the first emitted zone only
                draw.Flow                    = std::exchange( flow, nullptr );
                draw.FlowSink                = std::exchange( flowSink, nullptr );
                renderCommandBuffer.Emplace<Graphic::Render::WaterZoneCommand>( std::move( draw ) );
            }
        }

    private:
        // One visible zone of the frame: its rectangle and the rows of the bodies it draws (null = none).
        struct ZoneRows
        {
            entt::entity                                            Zone = entt::null;
            glm::vec2                                               Min{ 0.0f };
            glm::vec2                                               Max{ 0.0f };
            std::shared_ptr<const Graphic::System::WaterZoneBodies> Rows;
        };

        [[nodiscard]] static bool SameIce( const Water::WaterIceData& a, const Water::WaterIceData& b ) noexcept
        {
            return a.Coverage == b.Coverage && a.ThicknessCm == b.ThicknessCm && a.FloeSizeCm == b.FloeSizeCm &&
                   a.ShoreBiasCm == b.ShoreBiasCm && a.Seed == b.Seed;
        }

        [[nodiscard]] static bool SameLiquid( const Water::WaterLiquid& a, const Water::WaterLiquid& b ) noexcept
        {
            return a.DensityKgM3 == b.DensityKgM3 && a.ViscosityMPaS == b.ViscosityMPaS &&
                   a.DragPerSecond == b.DragPerSecond && a.FreezeCelsius == b.FreezeCelsius &&
                   a.IceDensityKgM3 == b.IceDensityKgM3;
        }

        static void AppendRow( Graphic::System::WaterZoneBodies& to, const Graphic::System::WaterZoneBodies& from,
                               const size_t i )
        {
            to.Footprints.push_back( from.Footprints[i] );
            to.Ids.push_back( from.Ids[i] );
            to.Materials.push_back( from.Materials[i] );
            to.WaveLanes.push_back( from.WaveLanes[i] );
            to.WaveOrigins.push_back( from.WaveOrigins[i] );
            to.Types.push_back( from.Types[i] );
            to.Flows.push_back( from.Flows[i] );
            to.Ice.push_back( from.Ice[i] );
            to.Liquids.push_back( from.Liquids[i] );
        }

        // Splits m_Bodies over the zones of m_ZoneScratch (sorted by entity) into m_Zones: each body to the first
        // zone whose rectangle overlaps its footprint. Runs only when the bodies or a zone changed.
        void BuildZoneRows()
        {
            const Graphic::System::WaterZoneBodies& all = *m_Bodies;
            std::vector<bool>                       taken( all.Footprints.size(), false );
            m_Zones = m_ZoneScratch;
            for ( ZoneRows& zone : m_Zones )
            {
                std::shared_ptr<Graphic::System::WaterZoneBodies> rows;
                for ( size_t i = 0; i < all.Footprints.size(); ++i )
                {
                    const Water::WaterQuadTreeBody& body = all.Footprints[i];
                    if ( taken[i] || body.FootprintMin.x > zone.Max.x || body.FootprintMax.x < zone.Min.x ||
                         body.FootprintMin.y > zone.Max.y || body.FootprintMax.y < zone.Min.y )
                        continue;
                    if ( rows == nullptr )
                    {
                        rows                = std::make_shared<Graphic::System::WaterZoneBodies>();
                        rows->RiverRevision = all.RiverRevision;
                    }
                    AppendRow( *rows, all, i );
                    taken[i] = true;
                }
                zone.Rows = std::move( rows );
            }
            m_ZoneSource = m_Bodies;
        }

        // The visible bodies of the frame (rebuilt only on a change); every zone draws a share of them.
        std::shared_ptr<const Graphic::System::WaterZoneBodies> m_Bodies;
        // Each visible zone's share of m_Bodies, built from m_ZoneSource (rebuilt when it or a zone changed).
        std::vector<ZoneRows>                                   m_Zones;
        std::shared_ptr<const Graphic::System::WaterZoneBodies> m_ZoneSource;
        std::vector<ZoneRows>                                   m_ZoneScratch; // this frame's zones, reused
    };
} // namespace Desert::ECS

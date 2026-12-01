#include <Water/Public/WaterImpactEffects.hpp>

#include <Water/Public/WaterBodyComponent.hpp>
#include <Water/Public/WaterBodyGather.hpp>
#include <Water/Public/WaterEntrySplash.hpp>
#include <Water/Public/WaterImpact.hpp>
#include <Water/Public/WaterLiquidAsset.hpp>

#include <Engine/Assets/AssetManager.hpp>
#include <Engine/Assets/RegistryDiscovery.hpp>
#include <Engine/Core/Scene.hpp>
#include <Engine/ECS/Entity.hpp>
#include <Engine/ECS/TransformComponent.hpp>
#include <Engine/ECS/TransientComponent.hpp>
#include <Engine/ECS/UUIDComponent.hpp>
#include <VFX/Public/VFXComponent.hpp>

#include <Common/Content/TextAssetHeader.hpp>
#include <Common/Core/Logger.hpp>

#include <glm/glm.hpp>

#include <algorithm>
#include <utility>

namespace Desert::Water
{
    WaterEntrySplashes::WaterEntrySplashes( std::weak_ptr<Assets::AssetManager> assets ) noexcept
         : m_Assets( std::move( assets ) )
    {
    }

    WaterEntrySplashes::Entry& WaterEntrySplashes::Resolve( const Assets::AssetHandle& system )
    {
        auto [found, isNew] = m_Systems.try_emplace( system );
        Entry& entry        = found->second;
        if ( !isNew )
            return entry;
        auto created = Assets::CreateFromRegistryRow<Assets::VFXSystemAsset>( m_Assets, system,
                                                                              Common::Content::ContentKind::VFXSystem );
        if ( !created )
        {
            LOG_ERROR( "[Water] a liquid's EntrySplash is refused, its bodies make no crown: {}", created.GetError() );
            return entry;
        }
        // Held even when it does not read: a fixed file is read again by the module's hot reload.
        entry.Asset = created.GetValue();
        if ( !entry.Asset->IsReadyForUse() )
            if ( auto loaded = entry.Asset->LoadFromFile(); !loaded )
                LOG_ERROR( "[Water] a liquid's EntrySplash '{}' does not read, its bodies make no crown: {}",
                           entry.Asset->GetMetadata().Filepath.string(), loaded.GetError() );
        return entry;
    }

    void WaterEntrySplashes::Refresh( entt::registry& world )
    {
        const std::uint64_t bodies = ECS::WaterBodyRevisionOf( world );
        if ( bodies == m_BodiesRevision )
            return;
        m_BodiesRevision          = bodies;
        const auto* const liquids = world.try_ctx<std::shared_ptr<ECS::WaterLiquids>>();
        if ( liquids == nullptr || !*liquids )
            return;
        const auto view = world.view<const ECS::WaterBodyComponent>();
        for ( const entt::entity entity : view )
        {
            const ECS::WaterBodyComponent& body = view.get<const ECS::WaterBodyComponent>( entity );
            if ( body.Data.Liquid.IsNull() )
                continue;
            const std::optional<WaterLiquid> liquid = ( *liquids )->Find( body.Data.Liquid );
            if ( liquid && !liquid->EntrySplash.IsNull() )
                Resolve( liquid->EntrySplash );
        }
    }

    std::optional<float> WaterEntrySplashes::SecondsOf( const Assets::AssetHandle& system )
    {
        Entry& entry = Resolve( system );
        if ( !entry.Asset || !entry.Asset->IsReadyForUse() )
            return std::nullopt;
        const Assets::Serialization::VFXSystemData& data = entry.Asset->GetData();
        if ( data.Loop )
        {
            if ( !entry.LoopLogged )
                LOG_ERROR( "[Water] a liquid's EntrySplash '{}' loops; a crown plays once and must end, so its "
                           "bodies make no crown (set Loop false in the system)",
                           entry.Asset->GetMetadata().Filepath.string() );
            entry.LoopLogged = true;
            return std::nullopt;
        }
        entry.LoopLogged = false;
        return data.Duration;
    }

    namespace
    {
        bool IsCrownAlive( entt::registry& registry, entt::entity entity, const Common::UUID& id )
        {
            if ( !registry.valid( entity ) )
                return false;
            const auto* uuid = registry.try_get<ECS::UUIDComponent>( entity );
            return uuid != nullptr && uuid->UUID == id;
        }
    } // namespace

    void WaterImpactEffects::Tick( Core::Scene& scene, entt::registry& registry, double seconds )
    {
        m_Clock += seconds;

        // The crowns that played out (or whose entity the scene lost) go.
        std::erase_if( m_Crowns,
                       [&]( const Crown& crown )
                       {
                           const bool alive = IsCrownAlive( registry, crown.Entity, crown.Id );
                           if ( alive && m_Clock < crown.EndsAt )
                               return false;
                           if ( alive )
                               scene.DestroyEntityAtFence( ECS::Entity( crown.Entity, registry ) );
                           return true;
                       } );

        const auto* const queue = registry.try_ctx<WaterImpactQueue>();
        if ( queue == nullptr || queue->Drains() == m_LastDrains )
            return;
        m_LastDrains            = queue->Drains();
        auto* const splashesPtr = registry.try_ctx<std::shared_ptr<WaterEntrySplashes>>();
        if ( splashesPtr == nullptr || !*splashesPtr )
            return;
        WaterEntrySplashes& splashes = **splashesPtr;

        for ( const WaterImpact& impact : queue->Pending() )
        {
            if ( m_Crowns.size() >= kMaxCrowns )
                break;
            if ( impact.EntrySplash.IsNull() )
                continue; // the liquid throws no crown
            const std::optional<WaterEntrySplash> splash =
                 EntrySplashOf( impact.PositionXZ, impact.RadiusCm, impact.SpeedCmS, impact.SubmergedWas,
                                impact.SubmergedNow, impact.SurfaceY );
            if ( !splash )
                continue;
            const std::optional<float> duration = splashes.SecondsOf( impact.EntrySplash );
            if ( !duration )
                continue;

            Crown crown;
            crown.Id     = Common::UUID::Generate();
            crown.Entity = scene.CreateEntityWithUUID( crown.Id, "WaterEntrySplash" ).GetHandle();
            crown.EndsAt = m_Clock + static_cast<double>( *duration );
            registry.emplace<ECS::TransientComponent>( crown.Entity );
            auto& vfx = registry.emplace<ECS::VFXComponent>( crown.Entity );

            ECS::LocalTransform local;
            local.Translation = splash->Position;
            ECS::SetLocalTransform( registry, crown.Entity, local );

            vfx.Data.System = impact.EntrySplash;
            vfx.Data.SetVariable( "Radius", glm::vec4( splash->RadiusCm, 0.0f, 0.0f, 0.0f ) );
            vfx.Data.SetVariable( "Speed", glm::vec4( splash->SpeedCmS, 0.0f, 0.0f, 0.0f ) );
            m_Crowns.push_back( crown );
        }
    }

    // Play begins or ends with the crowns standing: they end by their own clock.
    void WaterImpactEffects::Reset()
    {
    }

    // The scene's entities are gone already (Scene::Clear).
    void WaterImpactEffects::Clear()
    {
        m_Crowns.clear();
    }
} // namespace Desert::Water

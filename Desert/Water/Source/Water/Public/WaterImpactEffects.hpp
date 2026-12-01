#pragma once

#include <Common/Core/UUID.hpp>
#include <Engine/Assets/Common.hpp>
#include <Engine/Core/ModuleHooks.hpp>
#include <VFX/Public/VFXSystemAsset.hpp>

#include <Common/Core/Entt.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <unordered_map>
#include <vector>

namespace Desert::Assets
{
    class AssetManager;
}

namespace Desert::Water
{
    /**
     * @brief The world's reader of the VFX systems a liquid throws on entry (WaterLiquid::EntrySplash): how long
     * one crown plays. One per world, in the registry context as std::shared_ptr<WaterEntrySplashes>.
     *
     * A system is read once per handle and held, so an edit of the `.dfx` is followed (Duration is read from the
     * held asset every time). A system that cannot be read, or that loops (a crown plays once: a looping one would
     * never end), is refused with LOG_ERROR once, naming the file and the reason; its liquid throws no crown.
     *
     * The read happens in Refresh, serially in the module's Prepares step after ECS::WaterLiquids::Refresh, when the
     * world's bodies changed (WaterBodyRevision): the systems of the bodies' liquids are held before any body enters,
     * so the frame of the first crown reads no file. SecondsOf reads a handle Refresh has not seen (a liquid whose
     * EntrySplash a hot reload changed) by the same Resolve.
     */
    class WaterEntrySplashes final
    {
    public:
        explicit WaterEntrySplashes( std::weak_ptr<Assets::AssetManager> assets ) noexcept;

        /// Reads the EntrySplash systems of the world's bodies' liquids not held yet; only when the bodies changed.
        void Refresh( entt::registry& world );

        /// Seconds one crown of @p system plays, or nullopt when the system is refused (logged once).
        [[nodiscard]] std::optional<float> SecondsOf( const Assets::AssetHandle& system );

    private:
        struct Entry
        {
            Assets::Asset<Assets::VFXSystemAsset> Asset; // null: refused
            bool                                  LoopLogged = false;
        };

        /// Creates and reads @p system once; a refusal is logged and held as a null Asset.
        Entry& Resolve( const Assets::AssetHandle& system );

        std::weak_ptr<Assets::AssetManager>                                  m_Assets;
        std::unordered_map<Assets::AssetHandle, Entry, std::hash<Common::UUID>> m_Systems;
        std::uint64_t m_BodiesRevision = 0; // WaterBodyRevision last walked at
    };

    /**
     * @brief The crowns of a scene (UE: a Niagara system spawned at a location by code): for every impact of the
     *        frame that EntrySplashOf calls an entry, one transient entity with a VFXComponent playing the
     * liquid's EntrySplash system at the entry point, User.Radius = the waterline radius, User.Speed = the entry
     *        speed. The entity goes when the scene's clock passes its birth + the system's Duration.
     *
     * Reads the world's WaterImpactQueue without draining it (the zone system drains it); acts only when the queue
     * was drained since its last look (WaterImpactQueue::Drains), so a world that never drains replays nothing.
     * At most kMaxCrowns play at once (the design's cost: 3 systems of <= 512 particles, ~0.21 ms GPU).
     */
    class WaterImpactEffects final : public Core::ISceneModuleState
    {
    public:
        static constexpr std::size_t kMaxCrowns = 3;

        void Tick( Core::Scene& scene, entt::registry& registry, double seconds ) override;
        void Reset() override;
        void Clear() override;

    private:
        struct Crown
        {
            entt::entity Entity = entt::null;
            Common::UUID Id;
            double       EndsAt = 0.0; // on m_Clock
        };

        std::vector<Crown> m_Crowns;
        double             m_Clock      = 0.0;
        std::uint64_t      m_LastDrains = 0;
    };
} // namespace Desert::Water

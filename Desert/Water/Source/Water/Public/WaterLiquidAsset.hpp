#pragma once

// A LIQUID PRESET ON DISK (`.deliquid`): one Water::WaterLiquid (WaterLiquid.hpp, the value) under the text asset
// header. A water body names it by handle (WaterBodyData::Liquid); the world's cache ECS::WaterLiquids resolves
// the handles once, serially, and ECS::LiquidOfBody (WaterLiquidResolve.hpp) answers from it - no reader loads a
// file.

#include <Engine/Assets/AssetBase.hpp>
#include <Engine/Assets/TextAssetHeaderStamp.hpp>
#include <Water/Public/WaterLiquid.hpp>

#include <Common/Content/AssetEnvelope.hpp>
#include <Common/Core/Entt.hpp>
#include <Common/Core/ResultStr.hpp>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace Desert::Assets
{
    class AssetManager;

    namespace Serialization
    {
        /// The extension the Content Browser and the loader agree on.
        inline constexpr const char* kWaterLiquidExtension = ".deliquid";

        /**
         * @brief The FILE layout's generation, stated under `LIQD` in the header (this header owns the format).
         *
         *   1 - the text asset header (Kind "WaterLiquid", the GUID that is the asset's identity and handle) and
         *       one `Liquid` block: DensityKgM3, ViscosityMPaS, DragPerSecond, FreezeCelsius, IceDensityKgM3
         *       (WATER-NEXTGEN). No Dependencies.
         *
         * An unknown value is refused in both directions; there is no migration step in the runtime.
         */
        inline constexpr std::uint32_t kWaterLiquidSchemaTag     = Common::Content::FourCC( "LIQD" );
        inline constexpr std::uint32_t kWaterLiquidSchemaVersion = 1;

        struct WaterLiquidFile
        {
            std::optional<Common::Content::TextAssetHeaderSerialized> Header;
            Water::WaterLiquid                                        Liquid;
        };

        /// Every number finite and physical (a density, a viscosity above zero; a drag not negative); the reason
        /// names the field.
        [[nodiscard]] Common::BoolResultStr ValidateWaterLiquid( const Water::WaterLiquid& liquid );

        /// The file's text -> its value: the header is required and must state this build's version.
        [[nodiscard]] Common::ResultStr<WaterLiquidFile> ParseWaterLiquid( const std::string& text );

        /// Validated, stamped and written atomically (creating the directory).
        [[nodiscard]] Common::BoolResultStr SaveWaterLiquidFile( const std::filesystem::path& path,
                                                                 const WaterLiquidFile&       file );
    } // namespace Serialization

    /**
     * @brief A liquid preset as an asset of the engine's one asset system (the pattern of WaterWavesAsset).
     *
     * ITS HANDLE IS HandleForGuid OF ITS HEADER GUID, adopted in the constructor, so a scene's reference
     * survives renames and is the same on every machine.
     */
    class WaterLiquidAsset final : public AssetBase
    {
    public:
        WaterLiquidAsset( const Common::Filepath& filepath );

        Common::BoolResultStr LoadFromFile() override;
        Common::BoolResultStr Unload() override;

        [[nodiscard]] bool IsReadyForUse() const override
        {
            return m_Ready;
        }

        [[nodiscard]] const Common::Content::AssetGuid& Guid() const
        {
            return m_Guid;
        }

        [[nodiscard]] const Water::WaterLiquid& GetLiquid() const
        {
            return m_Liquid;
        }

        static AssetTypeID GetTypeID()
        {
            return AssetTypeID::WaterLiquid;
        }

        /// Writes a liquid preset to disk. Static because saving is what CREATES one.
        static Common::BoolResultStr Save( const Common::Filepath& filepath, const Water::WaterLiquid& liquid );

    private:
        Common::Content::AssetGuid m_Guid;
        Water::WaterLiquid         m_Liquid;
        bool                       m_Ready = false;
    };
} // namespace Desert::Assets

namespace Desert::ECS
{
    /**
     * @brief The liquids of ONE world's water bodies (registry context, `std::shared_ptr<WaterLiquids>`).
     *
     * Made by the module's "WaterLiquids" world system with the host's asset manager (none in a host without one:
     * then every non-empty slot is refused by name). Refresh runs serially in the module's Prepares step, before
     * any system: a handle seen for the first time is created from its registry row and read synchronously (a few
     * numbers); a refusal is logged once per handle. Every Refresh re-reads the held assets' values, so a saved
     * `.deliquid` is the bodies' liquid on the next frame. Find is const and touches no asset manager: the physics
     * gather and the parallel zone collector call it through ECS::LiquidOfBody.
     */
    class WaterLiquids final
    {
    public:
        explicit WaterLiquids( std::weak_ptr<Assets::AssetManager> assets ) noexcept;

        void Refresh( const entt::registry& world );

        /// The value of a non-empty slot; nullopt = refused (logged) or never refreshed.
        [[nodiscard]] std::optional<Water::WaterLiquid> Find( const Assets::AssetHandle& liquid ) const;

    private:
        struct Entry
        {
            std::shared_ptr<Assets::WaterLiquidAsset> Asset; // null when refused
            std::optional<Water::WaterLiquid>         Value; // the asset's value as of the last Refresh
        };

        void Resolve( const Assets::AssetHandle& liquid );

        std::weak_ptr<Assets::AssetManager>            m_Assets;
        std::unordered_map<Assets::AssetHandle, Entry> m_Liquids;
        std::unordered_set<Assets::AssetHandle>        m_NotReadyLogged; // a held asset whose reload failed
    };
} // namespace Desert::ECS

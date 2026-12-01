#include <Water/Public/WaterLiquidAsset.hpp>
#include <Water/Public/WaterBodyComponent.hpp>
#include <Water/Public/WaterBodyGather.hpp>
#include <Water/Public/WaterLiquidResolve.hpp>

#include <Engine/Assets/AssetManager.hpp>
#include <Engine/Assets/ContentRegistry.hpp>
#include <Engine/Assets/RegistryDiscovery.hpp>
#include <Engine/Assets/TextAssetHeaderCheck.hpp>
#include <Engine/Assets/TextAssetHeaderIdentity.hpp>

#include <Common/Content/AssetEnvelope.hpp>
#include <Common/Content/AssetGuid.hpp>
#include <Common/Content/CanonicalText.hpp>
#include <Common/Core/Logger.hpp>
#include <Common/Core/Serialization/GlmReflection.hpp>
#include <Common/Json/Json.hpp>
#include <Common/Json/ReadWrite.hpp>
#include <Common/Utilities/FileSystem.hpp>
#include <Common/Utilities/VFS.hpp>

#include <array>
#include <cmath>
#include <span>
#include <system_error>
#include <utility>

namespace Desert::Assets::Serialization
{
    namespace
    {
        [[nodiscard]] std::span<const Common::Content::SubsystemVersion> WaterLiquidTextSubsystems()
        {
            static constexpr std::array versions{
                 Common::Content::SubsystemVersion{ kWaterLiquidSchemaTag, kWaterLiquidSchemaVersion } };
            return versions;
        }

        [[nodiscard]] Common::BoolResultStr CheckPositive( const char* name, const float value )
        {
            if ( !std::isfinite( value ) || value <= 0.0f )
                return Common::MakeFormattedError<bool>( "Liquid.{} is {}; it must be finite and above zero", name,
                                                         value );
            return BOOLSUCCESS;
        }
    } // namespace

    Common::BoolResultStr ValidateWaterLiquid( const Water::WaterLiquid& liquid )
    {
        if ( auto ok = CheckPositive( "DensityKgM3", liquid.DensityKgM3 ); !ok )
            return ok;
        if ( auto ok = CheckPositive( "ViscosityMPaS", liquid.ViscosityMPaS ); !ok )
            return ok;
        if ( auto ok = CheckPositive( "IceDensityKgM3", liquid.IceDensityKgM3 ); !ok )
            return ok;
        if ( !std::isfinite( liquid.DragPerSecond ) || liquid.DragPerSecond < 0.0f )
            return Common::MakeFormattedError<bool>(
                 "Liquid.DragPerSecond is {}; it must be finite and not negative", liquid.DragPerSecond );
        if ( !std::isfinite( liquid.FreezeCelsius ) )
            return Common::MakeFormattedError<bool>( "Liquid.FreezeCelsius is not finite" );
        return BOOLSUCCESS;
    }

    Common::ResultStr<WaterLiquidFile> ParseWaterLiquid( const std::string& text )
    {
        if ( text.empty() )
            return Common::MakeFormattedError<WaterLiquidFile>( "the file is empty" );

        if ( auto headed = Assets::RefuseTextWithoutHeader( text, static_cast<int>( kWaterLiquidSchemaVersion ),
                                                            std::nullopt );
             !headed )
            return Common::MakeFormattedError<WaterLiquidFile>( "water liquid {}", headed.GetError() );

        const auto parsed = Common::Json::Read<WaterLiquidFile>( text );
        if ( !parsed )
            return Common::MakeFormattedError<WaterLiquidFile>( "{}", parsed.GetError() );
        WaterLiquidFile file = parsed.GetValue();

        if ( auto header = Assets::CheckStatedHeader(
                  file.Header, Common::Content::ContentKind::WaterLiquid, kWaterLiquidSchemaTag,
                  static_cast<int>( kWaterLiquidSchemaVersion ), WaterLiquidTextSubsystems() );
             !header )
            return Common::MakeFormattedError<WaterLiquidFile>( "water liquid {}", header.GetError() );

        if ( auto valid = ValidateWaterLiquid( file.Liquid ); !valid )
            return Common::MakeFormattedError<WaterLiquidFile>( "{}", valid.GetError() );

        // The one asset a liquid references is its EntrySplash: the header states exactly its GUID, or nothing
        // when the slot is empty. Any other Dependency is an edge to something the file never names.
        const std::size_t stated = file.Header ? file.Header->Dependencies.size() : 0u;
        if ( file.Liquid.EntrySplash.IsNull() )
        {
            if ( stated != 0u )
                return Common::MakeFormattedError<WaterLiquidFile>(
                     "the header states {} Dependencies; a liquid without an EntrySplash references no asset",
                     stated );
        }
        else
        {
            if ( stated != 1u )
                return Common::MakeFormattedError<WaterLiquidFile>(
                     "the header states {} Dependencies; a liquid with an EntrySplash states exactly its GUID",
                     stated );
            const std::string& text = file.Header->Dependencies.front();
            const auto         guid = Common::Content::AssetGuidFromText( text );
            if ( !guid )
                return Common::MakeFormattedError<WaterLiquidFile>( "the header's Dependency '{}': {}", text,
                                                                    guid.GetError() );
            const auto handle = static_cast<std::uint64_t>( Common::Content::HandleForGuid( guid.GetValue() ) );
            if ( handle != static_cast<std::uint64_t>( file.Liquid.EntrySplash ) )
                return Common::MakeFormattedError<WaterLiquidFile>(
                     "Liquid.EntrySplash is {} but the header's Dependency '{}' is the asset {}; they must name the "
                     "same VFX system",
                     static_cast<std::uint64_t>( file.Liquid.EntrySplash ), text, handle );
        }

        return Common::MakeSuccess( std::move( file ) );
    }

    Common::BoolResultStr SaveWaterLiquidFile( const std::filesystem::path& path, const WaterLiquidFile& file )
    {
        if ( auto valid = ValidateWaterLiquid( file.Liquid ); !valid )
            return Common::MakeFormattedError<bool>( "refusing to write water liquid '{}': {}", path.string(),
                                                     valid.GetError() );
        std::error_code ec;
        if ( path.has_parent_path() )
            std::filesystem::create_directories( path.parent_path(), ec );
        if ( ec )
            return Common::MakeFormattedError<bool>( "cannot create '{}' for water liquid: {}",
                                                     path.parent_path().string(), ec.message() );
        WaterLiquidFile out = file;
        out.Header          = Assets::StampTextHeader( file.Header, Common::Content::ContentKind::WaterLiquid,
                                                       WaterLiquidTextSubsystems() );
        out.Header->Dependencies.clear();
        if ( !file.Liquid.EntrySplash.IsNull() )
        {
            const auto guid = ContentRegistry::GuidForHandle( static_cast<std::uint64_t>( file.Liquid.EntrySplash ) );
            if ( !guid )
                return Common::MakeFormattedError<bool>(
                     "refusing to write water liquid '{}': its EntrySplash {} names no asset of the registry",
                     path.string(), static_cast<std::uint64_t>( file.Liquid.EntrySplash ) );
            out.Header->Dependencies.push_back( Common::Content::AssetGuidToText( *guid ) );
        }
        return Common::Content::WriteCanonicalJsonFileAtomic( path, Common::Json::Write( out ) );
    }
} // namespace Desert::Assets::Serialization

namespace Desert::Assets
{
    WaterLiquidAsset::WaterLiquidAsset( const Common::Filepath& filepath )
         : AssetBase( filepath, AssetTypeID::WaterLiquid )
    {
        if ( const TextAssetIdentity identity = ReadTextAssetIdentity( m_Metadata.Filepath );
             !identity.Guid.IsNull() )
        {
            m_Guid = identity.Guid;
            AdoptHandleFromFile( identity.Handle(), identity.StableKey() );
        }
    }

    Common::BoolResultStr WaterLiquidAsset::LoadFromFile()
    {
        ++m_Revision;
        const std::filesystem::path file = ContentRegistry::FileToOpen( m_Metadata.Filepath );
        const std::string           path = file.string();

        std::string text;
        if ( const auto packed =
                  Common::Utils::VFS::Exists( file ) ? Common::Utils::VFS::ReadFile( file ) : std::nullopt;
             packed.has_value() )
            text = packed.value();
        else if ( auto read = Common::Utils::FileSystem::ReadFileContent( file ); read )
            text = read.ExtractValue();

        if ( text.empty() )
        {
            m_Ready = false;
            return Common::MakeFormattedError<bool>( "water liquid '{}' is empty or could not be opened", path );
        }
        auto parsed = Serialization::ParseWaterLiquid( text );
        if ( !parsed )
        {
            m_Ready = false;
            return Common::MakeFormattedError<bool>( "water liquid '{}' is not usable: {}", path,
                                                     parsed.GetError() );
        }
        const Serialization::WaterLiquidFile read = parsed.ExtractValue();
        m_Liquid                                  = read.Liquid;
        if ( read.Header )
            if ( const auto guid = Common::Content::AssetGuidFromText( read.Header->Guid ); guid )
                m_Guid = guid.GetValue();
        m_Ready = true;
        return BOOLSUCCESS;
    }

    Common::BoolResultStr WaterLiquidAsset::Unload()
    {
        m_Liquid = Water::WaterLiquid{};
        m_Ready  = false;
        return BOOLSUCCESS;
    }

    Common::BoolResultStr WaterLiquidAsset::Save( const Common::Filepath&   filepath,
                                                  const Water::WaterLiquid& liquid )
    {
        if ( auto ok = Serialization::SaveWaterLiquidFile( filepath,
                                                           Serialization::WaterLiquidFile{ .Liquid = liquid } );
             !ok )
            return ok;
        LOG_INFO( "[Water] Liquid written: '{}', {} kg/m3, {} mPa*s.", filepath.string(), liquid.DensityKgM3,
                  liquid.ViscosityMPaS );
        return BOOLSUCCESS;
    }
} // namespace Desert::Assets

namespace Desert::ECS
{
    WaterLiquids::WaterLiquids( std::weak_ptr<Assets::AssetManager> assets ) noexcept
         : m_Assets( std::move( assets ) )
    {
    }

    void WaterLiquids::Resolve( const Assets::AssetHandle& liquid )
    {
        Entry& entry   = m_Liquids[liquid];
        auto   created = Assets::CreateFromRegistryRow<Assets::WaterLiquidAsset>(
             m_Assets, liquid, Common::Content::ContentKind::WaterLiquid );
        if ( !created )
        {
            LOG_ERROR( "[Water] a water body's Liquid is refused, the body is left out of the water: {}",
                       created.GetError() );
            return;
        }
        // Held even when it does not read: the hot reload re-reads the fixed file and Refresh takes its value.
        entry.Asset = created.GetValue();
        if ( !entry.Asset->IsReadyForUse() )
            if ( auto loaded = entry.Asset->LoadFromFile(); !loaded )
                LOG_ERROR( "[Water] a water body's Liquid is refused, the body is left out of the water: {}",
                           loaded.GetError() );
        entry.Revision = entry.Asset->GetRevision();
        if ( entry.Asset->IsReadyForUse() )
            entry.Value = entry.Asset->GetLiquid();
    }

    void WaterLiquids::Refresh( entt::registry& world )
    {
        // New handles only when a body was added, patched or removed.
        if ( const std::uint64_t bodies = WaterBodyRevisionOf( world ); bodies != m_BodiesRevision )
        {
            m_BodiesRevision = bodies;
            const auto view  = world.view<const WaterBodyComponent>();
            for ( const entt::entity entity : view )
            {
                const WaterBodyComponent& body = view.get<const WaterBodyComponent>( entity );
                if ( !body.Data.Liquid.IsNull() && !m_Liquids.contains( body.Data.Liquid ) )
                    Resolve( body.Data.Liquid );
            }
        }

        // A held asset's value only when it was read again (the module's hot reload): one compare per liquid.
        for ( auto& [handle, entry] : m_Liquids )
        {
            if ( !entry.Asset || entry.Asset->GetRevision() == entry.Revision )
                continue; // refused once and logged then, or unchanged
            entry.Revision = entry.Asset->GetRevision();
            if ( entry.Asset->IsReadyForUse() )
            {
                entry.Value = entry.Asset->GetLiquid();
                continue;
            }
            entry.Value.reset();
            LOG_ERROR( "[Water] Liquid '{}' does not read (its reload failed); the bodies of it are left out of the "
                       "water until it reads again",
                       entry.Asset->GetMetadata().Filepath.string() );
        }
    }

    std::optional<Water::WaterLiquid> WaterLiquids::Find( const Assets::AssetHandle& liquid ) const
    {
        const auto found = m_Liquids.find( liquid );
        return found == m_Liquids.end() ? std::nullopt : found->second.Value;
    }

    std::optional<Water::WaterLiquid> LiquidOfBody( const entt::registry&      world,
                                                    const Assets::AssetHandle& liquid )
    {
        if ( liquid.IsNull() )
            return Water::WaterLiquid{}; // an empty slot is fresh water (the slot's tooltip says so)
        const auto* const liquids = world.try_ctx<std::shared_ptr<WaterLiquids>>();
        return liquids != nullptr && *liquids ? ( *liquids )->Find( liquid ) : std::nullopt;
    }
} // namespace Desert::ECS

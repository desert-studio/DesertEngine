#include <Engine/Audio/SoundClassRegistry.hpp>

#include <Engine/Assets/ContentRegistry.hpp>
#include <Engine/Assets/DataAssetTypeRegistry.hpp>
#include <Engine/Assets/RegistryDiscovery.hpp>
#include <Engine/Audio/ProjectAudioSettingsFile.hpp>
#include <Engine/Audio/SoundClassDef.hpp>

#include <Common/Content/AssetEnvelope.hpp>
#include <Common/Content/AssetGuid.hpp>

#include <algorithm>
#include <filesystem>
#include <typeindex>
#include <utility>

namespace Desert::Audio
{
    SoundClassRegistry::SoundClassRegistry()
    {
        if ( auto registered = Assets::DataAssetTypeRegistry::Get().Register<SoundClassDef>( "SoundClassDef" );
             !registered )
            LOG_ERROR( "[Audio] the SoundClassDef data asset type was refused: {}", registered.GetError() );
    }

    Common::BoolResultStr SoundClassRegistry::Load( Assets::AssetManager& manager )
    {
        auto defaultClass = ProjectSoundClass( ProjectClassRole::Default );
        if ( !defaultClass.IsSuccess() )
            return Common::MakeError<bool>( defaultClass.GetError() );
        auto mediaClass = ProjectSoundClass( ProjectClassRole::Media );
        if ( !mediaClass.IsSuccess() )
            return Common::MakeError<bool>( mediaClass.GetError() );

        // A row's payload type is known only after its parse: every DataAsset of the project is loaded and
        // asked (a project has a handful; a class asset is a few lines of json).
        struct Row
        {
            std::filesystem::path            Path;
            Assets::Asset<Assets::DataAsset> Asset;
            const SoundClassDef*             Def = nullptr;
        };
        std::vector<Row>      rows;
        const std::type_index classType( typeid( SoundClassDef ) );
        // Every class asset read is remembered at its revision before anything can refuse: Refresh then reruns
        // a refused Load only after the next edit of a class asset, never on every tick.
        m_Loaded.clear();
        for ( const std::filesystem::path& path :
              Assets::ContentRegistry::FilesOfKind( Common::Content::ContentKind::DataAsset ) )
        {
            Assets::Asset<Assets::DataAsset> asset = manager.CreateAsset<Assets::DataAsset>( path );
            if ( asset == nullptr )
            {
                // The parse logged its reason; the file states no class the mix could take.
                LOG_WARN( "[Audio] data asset '{}' did not load; it is not read as a sound class", path.string() );
                continue;
            }
            // A data asset is scene-scoped for the eviction sweep (a weapon's WeaponDef is named by a
            // component); a class asset is named by none, so the sweep after a scene opens releases its
            // payload. The record stays: it is read again here, or its type would read as "no class" and the
            // classes parented to it would refuse.
            if ( auto read = Assets::LoadThroughLoader( manager, asset ); !read )
            {
                // As a failed first read above: the file states no class the mix could take.
                LOG_WARN( "[Audio] data asset {}; it is not read as a sound class", read.GetError() );
                continue;
            }
            if ( asset->PayloadType() == nullptr || asset->PayloadType()->Type != classType )
                continue;
            m_Loaded.push_back( LoadedClass{ asset, asset->Revision() } );
            auto def = asset->Get<SoundClassDef>();
            if ( !def.IsSuccess() )
                return Common::MakeFormattedError<bool>( "sound class '{}': {}", path.string(), def.GetError() );
            rows.push_back( Row{ path, asset, def.GetValue() } );
        }

        std::vector<SoundClassDesc> descs;
        descs.reserve( rows.size() );
        for ( const Row& row : rows )
        {
            SoundClassDesc desc;
            desc.Id     = row.Asset->Guid();
            desc.Volume = row.Def->Volume;
            desc.Pitch  = row.Def->Pitch;
            if ( static_cast<uint64_t>( row.Def->Parent ) != 0 )
            {
                const auto parent = std::find_if(
                     rows.begin(), rows.end(),
                     [&]( const Row& other )
                     {
                         return static_cast<uint64_t>( Common::Content::HandleForGuid( other.Asset->Guid() ) ) ==
                                static_cast<uint64_t>( row.Def->Parent );
                     } );
                if ( parent == rows.end() )
                    return Common::MakeFormattedError<bool>(
                         "sound class '{}': its Parent is not a sound class asset of the project",
                         row.Path.string() );
                desc.Parent = parent->Asset->Guid();
            }
            descs.push_back( desc );
        }

        // The table's two classes are checked against the new set before the mix takes it: a refusal leaves the
        // mix as it was.
        const std::pair<const SoundClassId*, const char*> roles[] = { { &defaultClass.GetValue(), "DefaultClass" },
                                                                      { &mediaClass.GetValue(), "MediaClass" } };
        for ( const auto& role : roles )
        {
            const SoundClassId& id = *role.first;
            if ( std::none_of( descs.begin(), descs.end(),
                               [&id]( const SoundClassDesc& desc ) { return desc.Id == id; } ) )
                return Common::MakeFormattedError<bool>(
                     "{} field {} names sound class {}, which is no sound class asset of the project",
                     kAudioSettingsFileName, role.second, Common::Content::AssetGuidToText( id ) );
        }

        if ( auto set = AudioMix::Get().SetClasses( descs ); !set )
            return Common::MakeError<bool>( set.GetError() );

        const AudioMix& mix = AudioMix::Get();

        for ( const SoundClassId& unmatched : mix.UnmatchedUserVolumes() )
            LOG_WARN( "[Audio] the player's volume for sound class {} is not in the mix",
                      Common::Content::AssetGuidToText( unmatched ) );

        LOG_INFO( "[Audio] sound class set rebuilt: {} classes", descs.size() );
        return Common::MakeSuccess( true );
    }

    Common::BoolResultStr SoundClassRegistry::Refresh( Assets::AssetManager& manager )
    {
        const bool moved = std::any_of( m_Loaded.begin(), m_Loaded.end(), []( const LoadedClass& loaded )
                                        { return loaded.Asset->Revision() != loaded.Revision; } );
        if ( !moved )
            return Common::MakeSuccess( true );
        // The edit is taken as seen whatever Load answers (an unreadable AudioSettings.json refuses before any
        // class asset is read): the next attempt waits for the next edit.
        for ( LoadedClass& loaded : m_Loaded )
            loaded.Revision = loaded.Asset->Revision();
        return Load( manager );
    }
} // namespace Desert::Audio

#include <Engine/Audio/SoundClassRegistry.hpp>

#include <Engine/Assets/ContentRegistry.hpp>
#include <Engine/Assets/DataAssetTypeRegistry.hpp>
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
            if ( asset->PayloadType() == nullptr || asset->PayloadType()->Type != classType )
                continue;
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

        if ( auto set = AudioMix::Get().SetClasses( descs ); !set )
            return Common::MakeError<bool>( set.GetError() );

        const AudioMix&                                   mix     = AudioMix::Get();
        const std::pair<const SoundClassId*, const char*> roles[] = { { &defaultClass.GetValue(), "DefaultClass" },
                                                                      { &mediaClass.GetValue(), "MediaClass" } };
        for ( const auto& [id, field] : roles )
            if ( !mix.Has( *id ) )
                return Common::MakeFormattedError<bool>(
                     "{} field {} names sound class {}, which is no sound class asset of the project",
                     kAudioSettingsFileName, field, Common::Content::AssetGuidToText( *id ) );

        for ( const SoundClassId& unmatched : mix.UnmatchedUserVolumes() )
            LOG_WARN( "[Audio] the player's volume for sound class {} is not in the mix",
                      Common::Content::AssetGuidToText( unmatched ) );

        m_Loaded.clear();
        m_Loaded.reserve( rows.size() );
        for ( const Row& row : rows )
            m_Loaded.push_back( LoadedClass{ row.Asset, row.Asset->Revision() } );
        m_DefaultClass = defaultClass.GetValue();
        m_MediaClass   = mediaClass.GetValue();

        LOG_INFO( "[Audio] sound class set rebuilt: {} classes", descs.size() );
        return Common::MakeSuccess( true );
    }

    Common::BoolResultStr SoundClassRegistry::Refresh( Assets::AssetManager& manager )
    {
        const bool moved = std::any_of( m_Loaded.begin(), m_Loaded.end(), []( const LoadedClass& loaded )
                                        { return loaded.Asset->Revision() != loaded.Revision; } );
        if ( !moved )
            return Common::MakeSuccess( true );
        return Load( manager );
    }
} // namespace Desert::Audio

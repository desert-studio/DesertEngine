#include <Editor/Import/MaterialImportContract.hpp>

#include <Editor/Import/SourceScene.hpp>
#include <Engine/Core/ShaderCompiler/DShader/DShaderParser.hpp>

#include <algorithm>
#include <format>
#include <utility>
#include <vector>

namespace Desert::Editor
{
    namespace
    {
        bool Takes( const SourceMaterial& material, const Common::Content::ShaderManifest& manifest )
        {
            if ( !manifest.DeclaresImport )
                return false;
            if ( !std::ranges::all_of( manifest.ImportRequires,
                                       [&]( const std::string& key ) { return material.Has( key ); } ) )
                return false;
            return material.Entries.empty() ||
                   std::ranges::any_of( manifest.Import, [&]( const Common::Content::ShaderImportRow& row )
                                        { return material.Has( row.SourceKey ); } );
        }

        std::string JoinNames( const std::vector<std::string>& names )
        {
            std::string out;
            for ( const auto& n : names )
                out += ( out.empty() ? "" : ", " ) + n;
            return out.empty() ? std::string( "none" ) : out;
        }
    } // namespace

    Common::ResultStr<std::size_t> ChooseImportTemplate( const SourceMaterial&           material,
                                                         std::span<const ImportTemplate> templates,
                                                         std::string_view                sourcePath )
    {
        std::vector<std::size_t> best;
        std::size_t              bestNeed = 0;
        for ( std::size_t i = 0; i < templates.size(); ++i )
        {
            if ( !Takes( material, templates[i].Manifest ) )
                continue;
            const std::size_t need = templates[i].Manifest.ImportRequires.size();
            if ( best.empty() || need > bestNeed )
            {
                best     = { i };
                bestNeed = need;
            }
            else if ( need == bestNeed )
                best.push_back( i );
        }
        if ( best.empty() )
        {
            std::vector<std::string> keys;
            keys.reserve( material.Entries.size() );
            for ( const auto& entry : material.Entries )
                keys.push_back( entry.first );
            return Common::MakeError<std::size_t>( std::format(
                 "[Import] material '{}' in '{}': no template's Import contract takes it (source keys: {})",
                 material.Name, sourcePath, JoinNames( keys ) ) );
        }
        if ( best.size() == 1 )
            return Common::MakeSuccess( best.front() );

        const auto isDefault = [&]( std::size_t i ) { return templates[i].Manifest.DefaultSurface; };
        if ( std::ranges::count_if( best, isDefault ) == 1 )
            return Common::MakeSuccess( *std::ranges::find_if( best, isDefault ) );
        std::vector<std::string> names;
        names.reserve( best.size() );
        for ( const std::size_t i : best )
            names.push_back( templates[i].ShaderName );
        return Common::MakeError<std::size_t>( std::format(
             "[Import] material '{}' in '{}': templates {} take it equally and none is 'Default Surface'",
             material.Name, sourcePath, JoinNames( names ) ) );
    }

    Common::ResultStr<ImportTemplate> ReadImportTemplate( std::string_view source, std::string locator )
    {
        ImportTemplate out;
        out.Locator         = std::move( locator );
        const auto manifest = Common::Content::ReadShaderManifest( source );
        if ( !manifest )
            return Common::MakeError<ImportTemplate>(
                 std::format( "'{}': {}", out.Locator, manifest.GetError() ) );
        out.Manifest = manifest.GetValue();
        // A shader without an Import block is not a template; the caller skips it unread (legacy-format and
        // engine-internal shaders need not satisfy the DSL parser here).
        if ( !out.Manifest.DeclaresImport )
            return Common::MakeSuccess( std::move( out ) );
        const auto name = Common::Content::ReadShaderDeclaredName( source );
        if ( !name )
            return Common::MakeError<ImportTemplate>( std::format( "'{}': {}", out.Locator, name.GetError() ) );
        out.ShaderName    = name.GetValue();
        const auto header = Common::Content::ReadShaderHeader( source );
        if ( !header )
            return Common::MakeError<ImportTemplate>( std::format( "'{}': {}", out.Locator, header.GetError() ) );
        out.Guid          = header.GetValue().Guid;
        const auto parsed = ::Desert::Core::Preprocess::DShaderParser::Parse( std::string( source ) );
        if ( !parsed )
            return Common::MakeError<ImportTemplate>( std::format( "'{}': {}", out.Locator, parsed.GetError() ) );
        out.Blend = parsed.GetValue().Meta.Blend;
        for ( const auto& param : parsed.GetValue().Meta.Params )
            if ( param.IsTexture )
            {
                out.TextureProperties.insert( param.Name );
                if ( param.SlotIntent != ::Desert::Core::Formats::TextureIntent::Unspecified )
                    out.TextureIntents.emplace( param.Name, param.SlotIntent );
            }
        return Common::MakeSuccess( std::move( out ) );
    }

    Common::ResultStr<ShaderBlendRow> ReadShaderBlend( std::string_view source, std::string_view locator )
    {
        const auto header = Common::Content::ReadShaderHeader( source );
        if ( !header )
            return Common::MakeError<ShaderBlendRow>( std::format( "'{}': {}", locator, header.GetError() ) );
        if ( header.GetValue().Guid.empty() )
            return Common::MakeError<ShaderBlendRow>( std::format( "'{}': no header GUID", locator ) );
        const auto parsed = ::Desert::Core::Preprocess::DShaderParser::Parse( std::string( source ) );
        if ( !parsed )
            return Common::MakeError<ShaderBlendRow>( std::format( "'{}': {}", locator, parsed.GetError() ) );
        return Common::MakeSuccess( ShaderBlendRow{ header.GetValue().Guid, parsed.GetValue().Meta.Blend } );
    }

    bool ImportedTextureSlot::NeedsPacking() const
    {
        if ( Parts.empty() )
            return false;
        if ( !std::ranges::all_of( Parts, [&]( const ImportedTexturePart& p )
                                   { return p.Source == Parts.front().Source; } ) )
            return true;
        if ( TemplateChannels.empty() )
            return false;
        std::string given;
        for ( const auto& part : Parts )
            given += part.Channels.empty() ? std::string( "rgba" ) : part.Channels;
        return !std::ranges::all_of( TemplateChannels,
                                     [&]( char c ) { return given.find( c ) != std::string::npos; } );
    }

    ::Desert::Core::Formats::TextureColorSpace SourceKeyColorSpace( const std::string_view sourceKey )
    {
        static constexpr std::string_view kColourKeys[] = { "gltf.baseColorTexture", "gltf.emissiveTexture",
                                                            "fbx.DiffuseColor", "fbx.EmissiveColor",
                                                            "blender.BaseColor", "blender.Emission",
                                                            "blender.SubsurfaceColor",
                                                            BlenderMaterialKey::kLayerBaseColor };
        return std::ranges::find( kColourKeys, sourceKey ) != std::end( kColourKeys )
                    ? ::Desert::Core::Formats::TextureColorSpace::SRGB
                    : ::Desert::Core::Formats::TextureColorSpace::Linear;
    }

    TemplateFill FillFromTemplate( const SourceMaterial& material, const ImportTemplate& chosen )
    {
        TemplateFill               fill;
        std::set<std::string_view> read( chosen.Manifest.ImportRequires.begin(),
                                         chosen.Manifest.ImportRequires.end() );
        const auto                 slotOf = [&]( const std::string& property ) -> ImportedTextureSlot&
        {
            for ( auto& slot : fill.Textures )
                if ( slot.Slot == property )
                    return slot;
            ImportedTextureSlot slot{ property, {}, {}, {} };
            bool                whole = false;
            for ( const auto& row : chosen.Manifest.Import )
                if ( row.Property == property )
                {
                    whole = whole || row.Channels.empty();
                    for ( const char c : row.Channels )
                        if ( slot.TemplateChannels.find( c ) == std::string::npos )
                            slot.TemplateChannels += c;
                }
            if ( whole )
                slot.TemplateChannels.clear();
            return fill.Textures.emplace_back( std::move( slot ) );
        };
        for ( const auto& row : chosen.Manifest.Import )
        {
            const auto entry = material.Entries.find( row.SourceKey );
            if ( entry == material.Entries.end() )
                continue;
            read.insert( entry->first );
            if ( chosen.TextureProperties.contains( row.Property ) )
            {
                if ( const auto& texture = entry->second.Texture; texture.has_value() )
                {
                    ImportedTextureSlot& slot = slotOf( row.Property );
                    if ( slot.Parts.empty() )
                        slot.Sampler = entry->second.Sampler;
                    slot.Parts.push_back( { *texture, row.Channels } );
                    if ( SourceKeyColorSpace( row.SourceKey ) == ::Desert::Core::Formats::TextureColorSpace::SRGB )
                        slot.ColorSpace = ::Desert::Core::Formats::TextureColorSpace::SRGB;
                }
            }
            else if ( const auto& value = entry->second.Value; value.has_value() )
            {
                if ( std::ranges::none_of( fill.Params,
                                           [&]( const ImportedParam& p ) { return p.Name == row.Property; } ) )
                    fill.Params.push_back( { row.Property, *value } );
            }
        }
        for ( const auto& [key, entry] : material.Entries )
            if ( key.ends_with( ".doubleSided" ) )
            {
                read.insert( key );
                fill.TwoSided = entry.Value.has_value() && ( *entry.Value ).x != 0.0f;
            }
        // A key of the selector-fact space ("source.foliage", "source.alphaMask") carries no data: the chosen
        // template's Requires consumed it or it did not take part in the choice, and its data travels under the
        // format's own keys, which this census still names when no row reads them.
        for ( const auto& [key, entry] : material.Entries )
            if ( !read.contains( key ) && !SourceMaterialKey::IsSelectorFact( key ) )
                fill.UnreadKeys.push_back( key );
        return fill;
    }
    Common::ResultStr<SourceMaterial> WithFbxSpecularMap( SourceMaterial               material,
                                                          const Assets::FbxSpecularMap meaning )
    {
        std::string_view key;
        switch ( meaning )
        {
            case Assets::FbxSpecularMap::FromImage:
                return Common::MakeFormattedError<SourceMaterial>(
                     "[Import] material '{}': the FBX Specular map's meaning FromImage reached the template fill "
                     "unresolved (ResolveFbxSpecularMap reads the image first)",
                     material.Name );
            case Assets::FbxSpecularMap::Specular:
                return Common::MakeSuccess( std::move( material ) );
            case Assets::FbxSpecularMap::OcclusionRoughnessMetallic:
                key = kFbxOcclusionRoughnessMetalKey;
                break;
            case Assets::FbxSpecularMap::RoughnessMetallic:
                key = kFbxRoughnessMetalKey;
                break;
        }
        if ( const auto found = material.Entries.find( kFbxSpecularMapKey ); found != material.Entries.end() )
        {
            auto node           = material.Entries.extract( found );
            node.key()          = std::string( key );
            node.mapped().Value = glm::vec4( 1.0f );
            material.Entries.insert( std::move( node ) );
        }
        return Common::MakeSuccess( std::move( material ) );
    }

    Assets::FbxSpecularMap FbxSpecularMapOfTexels( const std::span<const uint8_t> rgba )
    {
        bool gbCarryData = false;
        for ( std::size_t i = 0; i + 3 < rgba.size(); i += 4 )
        {
            if ( rgba[i] > kFbxSpecularUnusedR )
                return Assets::FbxSpecularMap::Specular;
            gbCarryData = gbCarryData || rgba[i + 1] > kFbxSpecularUnusedR || rgba[i + 2] > kFbxSpecularUnusedR;
        }
        return gbCarryData ? Assets::FbxSpecularMap::RoughnessMetallic : Assets::FbxSpecularMap::Specular;
    }

    std::string_view UnreadKeyHint( const std::string_view key )
    {
        if ( key == kFbxSpecularMapKey )
            return "the FBX Specular map was read as a specular-colour image, as FBX defines it (its R carries "
                   "data, so it is not the G/B roughness/metal packing), and the template has no Specular input; "
                   "if this file packs AO/roughness/metalness in R/G/B there, set Import Settings > FBX Specular "
                   "Map to that Packed meaning and re-import with the .demat deleted";
        return {};
    }

    Assets::MaterialData ImportedMaterialDocument( const ImportTemplate& chosen, const TemplateFill& fill )
    {
        Assets::MaterialData data;
        data.Shader = Assets::AssetGuidRef{ chosen.Guid, chosen.Locator };
        if ( fill.TwoSided )
            data.TwoSided = true;
        for ( const ImportedParam& param : fill.Params )
            data.Params.push_back( { param.Name, param.Value } );
        return data;
    }
} // namespace Desert::Editor

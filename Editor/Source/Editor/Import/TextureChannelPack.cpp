#include <Editor/Import/TextureChannelPack.hpp>

#include <Common/Core/AssetHandle.hpp>
#include <Common/Core/Constants.hpp>
#include <Editor/Import/DdsSource.hpp>
#include <Editor/Import/ExrSource.hpp>
#include <Engine/Assets/TextureSourceAsset.hpp>
#include <Engine/Graphic/PixelPack.hpp>

// STB_IMAGE(_WRITE)_IMPLEMENTATION is compiled into stb_image.cpp; declarations only here.
#include <stb_image/stb_image.h>
#include <stb_image/stb_image_write.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <format>
#include <memory>
#include <span>
#include <utility>
#include <string_view>
#include <vector>

namespace Desert::Editor
{
    namespace
    {
        constexpr std::string_view kChannels = "rgba";

        struct Pixels
        {
            std::unique_ptr<uint8_t, void ( * )( void* )> Data{ nullptr, stbi_image_free };
            std::vector<unsigned char>                    Owned; // a DDS's decoded texels (stb owns no buffer)
            int                                           Width  = 0;
            int                                           Height = 0;
            [[nodiscard]] const uint8_t*                  Texels() const
            {
                return Data ? Data.get() : Owned.data();
            }
        };

        // One source image as RGBA8 texels: a loose image or a texture asset (an embedded texture's), read
        // through Assets::ReadTextureSourceImage. A DDS (a Lumberyard Bistro / ORCA packed map) and an EXR (every
        // Poly Haven normal and roughness map) are decoded by the one DDS and the one EXR reader, as the texture
        // cook does; stb has neither decoder and refused both as an "unknown image type". The EXR's scene-linear
        // floats become the 8-bit codes of `colorSpace`, the space the pack is created in: linear quantisation
        // for a Linear slot (an ORM or mask pack), the sRGB OETF on R, G and B for an sRGB one.
        Common::ResultStr<Pixels> DecodeSourceImage( const std::filesystem::path&                     source,
                                                     const ::Desert::Core::Formats::TextureColorSpace colorSpace )
        {
            const auto bytes = Assets::ReadTextureSourceImage( Common::Constants::Path::FullPath( source ) );
            if ( !bytes.IsSuccess() )
                return Common::MakeError<Pixels>(
                     std::format( "cannot read '{}' ({})", source.generic_string(), bytes.GetError() ) );
            Pixels                        image;
            const std::vector<std::byte>& raw = bytes.GetValue();
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) - the file's bytes viewed as characters
            const std::string_view rawText( reinterpret_cast<const char*>( raw.data() ), raw.size() );
            if ( IsDdsSource( rawText, source.generic_string() ) )
            {
                // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) - bytes viewed as unsigned char
                auto dds = DecodeDdsSource( reinterpret_cast<const unsigned char*>( raw.data() ), raw.size() );
                if ( !dds.IsSuccess() || dds.GetValue().IsFloat )
                    return Common::MakeError<Pixels>(
                         std::format( "cannot read '{}' ({})", source.generic_string(),
                                      dds.IsSuccess() ? "a float DDS is not an 8-bit map" : dds.GetError() ) );
                DdsSourceImage decoded = dds.ExtractValue();
                image.Width            = static_cast<int>( decoded.Width );
                image.Height           = static_cast<int>( decoded.Height );
                image.Owned            = std::move( decoded.Rgba8 );
                return Common::MakeSuccess( std::move( image ) );
            }
            if ( IsExrSource( rawText, source.generic_string() ) )
            {
                auto exr = DecodeExrSource( rawText );
                if ( !exr.IsSuccess() )
                    return Common::MakeError<Pixels>(
                         std::format( "cannot read '{}' ({})", source.generic_string(), exr.GetError() ) );
                ExrSourceImage decoded = exr.ExtractValue();
                if ( colorSpace == ::Desert::Core::Formats::TextureColorSpace::SRGB )
                    for ( std::size_t i = 0; i < decoded.Rgba.size(); ++i )
                        if ( i % 4 != 3 && std::isfinite( decoded.Rgba[i] ) ) // alpha is never sRGB-coded
                            decoded.Rgba[i] = Graphic::LinearToSrgbUnit( decoded.Rgba[i] );
                image.Width  = static_cast<int>( decoded.Width );
                image.Height = static_cast<int>( decoded.Height );
                image.Owned  = QuantiseToUnorm8( decoded.Rgba );
                return Common::MakeSuccess( std::move( image ) );
            }
            int components = 0;
            // stb_image's C API takes `const stbi_uc*` (unsigned char), which may view any object's bytes; the
            // bytes reach it only through this cast.
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
            const auto* encoded = reinterpret_cast<const stbi_uc*>( raw.data() );
            image.Data.reset( stbi_load_from_memory( encoded, static_cast<int>( raw.size() ), &image.Width,
                                                     &image.Height, &components, 4 ) );
            if ( !image.Data )
                return Common::MakeError<Pixels>(
                     std::format( "cannot read '{}' ({})", source.generic_string(), stbi_failure_reason() ) );
            return Common::MakeSuccess( std::move( image ) );
        }
    } // namespace

    std::filesystem::path PackedTexturePath( const ImportedTextureSlot& slot )
    {
        std::string                        name;
        std::vector<std::filesystem::path> seen;
        for ( const auto& part : slot.Parts )
        {
            if ( std::ranges::find( seen, part.Source ) != seen.end() )
                continue;
            seen.push_back( part.Source );
            name += ( name.empty() ? "" : "+" ) + part.Source.stem().string();
        }
        // The slot is the material's parameter name (OrmTexture): no GLSL prefix to strip since SHADER-NAMING.
        return slot.Parts.front().Source.parent_path() /
               std::format( "{}_{}{}", name, slot.Slot, Assets::kTextureAssetExtension );
    }

    Common::ResultStr<PackOutcome> PackTextureChannels( const ImportedTextureSlot&   slot,
                                                        const std::filesystem::path& out )
    {
        if ( slot.Parts.empty() )
            return Common::MakeError<PackOutcome>(
                 std::format( "[Import] slot '{}' has nothing to pack", slot.Slot ) );

        std::vector<Pixels> images;
        for ( const auto& part : slot.Parts )
        {
            auto decoded = DecodeSourceImage( part.Source, slot.ColorSpace );
            if ( !decoded.IsSuccess() )
                return Common::MakeError<PackOutcome>(
                     std::format( "[Import] slot '{}': {}", slot.Slot, decoded.GetError() ) );
            const Pixels& image = images.emplace_back( decoded.ExtractValue() );
            if ( image.Width != images.front().Width || image.Height != images.front().Height )
                return Common::MakeError<PackOutcome>( std::format(
                     "[Import] slot '{}': '{}' is {}x{} and '{}' is {}x{}; packing needs one size", slot.Slot,
                     slot.Parts.front().Source.generic_string(), images.front().Width, images.front().Height,
                     part.Source.generic_string(), image.Width, image.Height ) );
        }

        const int            width  = images.front().Width;
        const int            height = images.front().Height;
        std::vector<uint8_t> packed( static_cast<std::size_t>( width ) * static_cast<std::size_t>( height ) * 4,
                                     255 );
        for ( std::size_t p = 0; p < slot.Parts.size(); ++p )
        {
            const std::string_view channels = slot.Parts[p].Channels.empty() ? kChannels : slot.Parts[p].Channels;
            const uint8_t*         source   = images[p].Texels();
            for ( const char c : channels )
                for ( std::size_t i = kChannels.find( c ); i < packed.size(); i += 4 )
                    packed[i] = source[i];
        }
        std::string encoded;
        const auto  append = []( void* context, void* data, int size )
        {
            static_cast<std::string*>( context )->append( static_cast<const char*>( data ),
                                                          static_cast<std::size_t>( size ) );
        };
        if ( stbi_write_png_to_func( append, &encoded, width, height, 4, packed.data(), width * 4 ) == 0 )
            return Common::MakeError<PackOutcome>(
                 std::format( "[Import] slot '{}': cannot encode '{}'", slot.Slot, out.generic_string() ) );

        // THE PACK IS CREATED WITH WHAT IT IS (TEX-SRGB): the slot's colour space (Linear for an ORM / mask pack,
        // glTF 2.0 3.9) and the matching intent, as UE's material importer creates a packed map with SRGB off and
        // TC_Masks. Without them the asset was Unspecified, which DefaultTextureColorSpace reads as sRGB: every
        // packed ORM sampled through an *_SRGB view. An existing asset keeps its own settings (a user's edit).
        Assets::TextureImportSettings created;
        created.ColorSpace = slot.ColorSpace;
        created.Intent     = slot.ColorSpace == ::Desert::Core::Formats::TextureColorSpace::SRGB
                                  ? ::Desert::Core::Formats::TextureIntent::Colour
                                  : ::Desert::Core::Formats::TextureIntent::PackedMasks;
        auto written       = WriteDerivedTexture( encoded, out, ".png", created );
        if ( !written.IsSuccess() )
            return Common::MakeError<PackOutcome>(
                 std::format( "[Import] slot '{}': {}", slot.Slot, written.GetError() ) );
        return written;
    }

    Common::ResultStr<PackOutcome> WriteDerivedTexture( std::string_view bytes, const std::filesystem::path& asset,
                                                        std::string_view                     imageExtension,
                                                        const Assets::TextureImportSettings& settingsIfCreated )
    {
        // `asset` is a project key (relative) or absolute; it lands off the project (FullPath), the root the
        // texture importer reads that key from - never off the working directory. The provenance key names the
        // image the bytes are (`<asset stem><imageExtension>` beside it): its extension is what the cook reads
        // the format from, and nothing ever opens it as a file.
        const std::filesystem::path onDisk = Common::Constants::Path::FullPath( asset );
        std::filesystem::path       image  = onDisk;
        image.replace_extension( imageExtension );
        const auto view    = std::as_bytes( std::span( bytes ) );
        const auto written = Assets::WriteTextureSource(
             onDisk, Common::Content::ContentKind::Texture, Common::AssetHandle::StableKeyForPath( image ),
             std::vector<std::byte>( view.begin(), view.end() ), settingsIfCreated );
        if ( !written.IsSuccess() )
            return Common::MakeError<PackOutcome>( std::format( "cannot write the texture asset '{}': {}",
                                                                asset.generic_string(), written.GetError() ) );
        return Common::MakeSuccess( written.GetValue() == Assets::TextureSourceWrite::Unchanged
                                         ? PackOutcome::Unchanged
                                         : PackOutcome::Written );
    }
    Common::ResultStr<Assets::FbxSpecularMap> ResolveFbxSpecularMap( const SourceMaterial&        material,
                                                                     const Assets::FbxSpecularMap stated )
    {
        if ( stated != Assets::FbxSpecularMap::FromImage )
            return Common::MakeSuccess( Assets::FbxSpecularMap( stated ) );
        const auto found = material.Entries.find( kFbxSpecularMapKey );
        if ( found == material.Entries.end() || !found->second.Texture )
            return Common::MakeSuccess( Assets::FbxSpecularMap::Specular ); // no map: nothing to route
        const std::filesystem::path& map     = *found->second.Texture;
        auto                         decoded = DecodeSourceImage( map, SourceKeyColorSpace( kFbxSpecularMapKey ) );
        if ( !decoded.IsSuccess() )
            return Common::MakeError<Assets::FbxSpecularMap>( std::format(
                 "[Import] material '{}': the FBX Specular map's meaning is read from its texels, and "
                 "{}; state Import Settings > FBX Specular Map instead",
                 material.Name, decoded.GetError() ) );
        const Pixels&     image = decoded.GetValue();
        const std::size_t texels =
             static_cast<std::size_t>( image.Width ) * static_cast<std::size_t>( image.Height );
        return Common::MakeSuccess(
             FbxSpecularMapOfTexels( std::span<const uint8_t>( image.Texels(), texels * 4 ) ) );
    }
} // namespace Desert::Editor

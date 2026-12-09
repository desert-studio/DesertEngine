#pragma once

// AN `.exr` FILE AS A TEXTURE SOURCE — decoded to the float RGBA image it stands for. stb has no EXR decoder
// (it answers "unknown image type"); OpenEXRCore (`ThirdParty/openexr`) is the one, and this file is the one
// place that drives it: the texture cook (`TextureImporter.cpp`) and the channel pack of a scene import
// (`TextureChannelPack.cpp`) decode an EXR here, as `DdsSource` is the one DDS reader for both. The Assimp alpha
// check (`Assimp/SourceAlphaMode.cpp`) and the asset-browser thumbnails (`Widgets/ThumbnailPrefetch.cpp`) still
// read through stb alone, so an EXR is unread there.
//
// WHAT IS READ. Part 0 of a scanline EXR, every compression OpenEXR has (NONE/RLE/ZIPS/ZIP/PIZ/PXR24/B44/B44A/
// DWAA/DWAB/HTJ2K/ZSTD), any pixel type. A channel feeds RGBA by the name after its last '.' (a layered
// `diffuse.R` is R); a luminance-only file's `Y` feeds R, G and B. A missing alpha is 1, a missing colour
// channel 0. WHAT IS REFUSED: tiled and deep files, and a file with no R, G, B or Y channel — by name, never
// guessed at. The error text is OpenEXR's reason; the caller names the path.

#include <Common/Core/ResultStr.hpp>
#include <Engine/Core/Formats/ImageFormat.hpp>

#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace Desert::Editor
{
    struct ExrSourceImage
    {
        uint32_t           Width  = 0;
        uint32_t           Height = 0;
        std::vector<float> Rgba; ///< Width*Height*4 floats, scene-linear as OpenEXR stores them
    };

    /// OpenEXR magic (0x76 0x2f 0x31 0x01) OR the `.exr` spelling of @p sourceKey. The spelling alone would send
    /// a renamed PNG to OpenEXR; the magic alone would send a TRUNCATED `.exr` to stb, whose "unknown image type"
    /// says nothing about what is actually wrong with the file. Either means "EXR".
    [[nodiscard]] bool IsExrSource( std::string_view bytes, std::string_view sourceKey );

    /// Decode the file's bytes. The error text is OpenEXR's reason; the caller names the path.
    [[nodiscard]] Common::ResultStr<ExrSourceImage> DecodeExrSource( std::string_view bytes );

    /// Linear float RGBA as the 8-bit codes of @p space, each channel through Common::Math::QuantiseUnitToByte
    /// (clamped to [0, 1], NaN 0): Linear quantises the values as they are (a normal map, a roughness or mask
    /// map); SRGB first encodes R, G and B with Graphic::LinearToSrgbUnit and leaves alpha linear (coverage,
    /// not light), as PixelPack's scRGB readback does. The float -> RGBA8 step of a float source (an EXR, a
    /// float DDS) wherever one has to become 8-bit.
    [[nodiscard]] std::vector<unsigned char> QuantiseToUnorm8( std::span<const float>                     rgba,
                                                               ::Desert::Core::Formats::TextureColorSpace space );
} // namespace Desert::Editor

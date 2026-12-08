#pragma once

#include <Common/Content/DerivedDataCache.hpp>

#include "../IAssetImporter.hpp"
#include "../Assimp/AssimpImporter.hpp"
#include "BlendConvertScript.hpp"
#include "BlenderProcess.hpp"

#include <filesystem>
#include <string>

namespace Desert::Editor
{
    // Blender (.blend) support. Assimp's native .blend loader reads raw SDNA and is unreliable on modern
    // Blender files, so — like UE/Unity/Godot — we don't parse .blend directly: we CONVERT it to an
    // intermediate FBX by driving Blender headless (BlenderProcess.hpp), then hand that FBX to the normal
    // AssimpImporter. The cooked outputs end up keyed off the ORIGINAL .blend path (ImportManager serializes the
    // returned ImportResult against the source it was given), so the .blend is a first-class source just like an
    // .fbx. REQUIRES Blender installed where FindBlenderExe looks.
    class BlendImporter : public IAssetImporter
    {
    public:
        Common::ResultStr<ImportResult> Import( const std::filesystem::path& blendPath, ImportManager& manager,
                                                const Assets::SourceImportSettings& settings,
                                                ImportPass                          pass ) override
        {
            const auto fbx = ConvertToFbx( blendPath );
            if ( !fbx )
                return Common::MakeFormattedError<ImportResult>( "'{}' was not converted to FBX: {}",
                                                                 blendPath.string(), fbx.GetError() );

            AssimpImporter assimp;
            return assimp.Import( fbx.GetValue(), manager, settings, pass );
        }

        // The converted FBX's kind (the conversion is the same cached one Import runs).
        Common::ResultStr<ImportContentKind> Probe( const std::filesystem::path& blendPath ) override
        {
            const auto fbx = ConvertToFbx( blendPath );
            if ( !fbx )
                return Common::MakeFormattedError<ImportContentKind>( "'{}' was not converted to FBX: {}",
                                                                      blendPath.string(), fbx.GetError() );
            AssimpImporter assimp;
            return assimp.Probe( fbx.GetValue() );
        }

    private:
        // Where converted FBXs (and their copied textures) live — a DERIVED intermediate, so the DDC's
        // BlendConvert bucket (deletable, never committed; AF8b took it out of the project's Cooked/ tree),
        // per-source subfolder so texture copies from different .blends never collide.
        static std::filesystem::path IntermediateFbx( const std::filesystem::path& blendPath )
        {
            const std::string stem = blendPath.stem().string();
            return Common::DDC::BucketDir( "BlendConvert" ) / stem / ( stem + ".fbx" );
        }

        // Run Blender once to export <blend> -> <fbx>. Cached: if the FBX is already newer than the .blend we
        // reuse it (the expensive Blender launch is skipped).
        static Common::ResultStr<std::filesystem::path> ConvertToFbx( const std::filesystem::path& blendPath )
        {
            namespace fs = std::filesystem;
            std::error_code ec;

            fs::path fbx = IntermediateFbx( blendPath );

            // Up-to-date conversion already on disk?
            if ( fs::exists( fbx, ec ) )
            {
                const auto fbxT   = fs::last_write_time( fbx, ec );
                const auto blendT = fs::last_write_time( blendPath, ec );
                if ( !ec && fbxT >= blendT )
                    return Common::MakeSuccess( std::move( fbx ) );
            }

            fs::create_directories( fbx.parent_path(), ec );
            const fs::path script = WriteConvertScript();
            if ( script.empty() )
                return Common::MakeFormattedError<fs::path>( "the convert script was not written beside {}",
                                                             fbx.string() );

            const auto converted =
                 RunBlenderScript( blendPath, script, { fbx.string() }, fbx.parent_path() / "_blender_convert.log" );
            if ( !converted )
                return Common::MakeError<fs::path>( converted.GetError() );
            if ( !fs::exists( fbx, ec ) )
                return Common::MakeFormattedError<fs::path>( "Blender ended without writing {}", fbx.string() );
            return Common::MakeSuccess( std::move( fbx ) );
        }

        // Write the export script once (idempotent). Exports meshes + armatures + animations, applies
        // modifiers, and COPIES textures next to the FBX so the AssimpImporter's filename fallback finds
        // them. The script and the write live in BlendConvertScript.hpp â€” this class drags Assimp in with
        // it, and that was what kept the write's refusal branch out of reach of every test binary.
        static std::filesystem::path WriteConvertScript()
        {
            return WriteBlendConvertScript( Common::DDC::BucketDir( "BlendConvert" ) / "_convert.py" );
        }
    };
} // namespace Desert::Editor

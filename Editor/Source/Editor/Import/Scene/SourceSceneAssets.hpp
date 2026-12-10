#pragma once

#include <Common/Content/AssetGuid.hpp>
#include <Common/Core/ResultStr.hpp>
#include <Editor/Import/ImportManager.hpp> // Assets::AssetHandle, SurfaceBlendMode
#include <Editor/Import/SourceScene.hpp>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

// THE ASSETS OF ONE SOURCE SCENE (UE Datasmith: the scene's textures, materials and static meshes are written
// as project assets first; the level only names them). Every asset of scene <Name> lives in its own folder:
// Textures/<Name>/ (the source images, copied in so their .detex sit beside them), Materials/<Name>/ (one .demat
// per source material, ImportManager::SerializeMaterialAsset choosing its template), Meshes/<Name>/ (one .stmesh
// per unique mesh, Virtual Geometry asked for and judged by GateVirtualGeometry). A refusal names the asset.
namespace Desert::Editor
{
    // The path the scene's materials are keyed by: CookPaths::MaterialFolder of it is Materials/<Name>/, so the
    // material writer and GateVirtualGeometry find the same .demat. It names no file.
    [[nodiscard]] std::filesystem::path SourceSceneAnchor( const std::string& sceneName );

    struct SourceSceneMeshAsset
    {
        std::filesystem::path Path;
        Assets::AssetHandle   Handle;
        Common::Content::AssetGuid Guid; ///< the .stmesh header GUID, as a foliage type names it
        // The blend of every material the mesh draws, in submesh order; nullopt where it could not be read.
        std::vector<std::optional<::Desert::Core::Formats::SurfaceBlendMode>> Blends;
    };

    struct SourceSceneAssets
    {
        std::vector<SourceSceneMeshAsset> Meshes; ///< index-aligned with SourceScene::Meshes
        uint64_t                          Materials = 0;
        uint64_t                          Textures  = 0;
    };

    // Writes the textures, materials and meshes of @p scene. Refused, naming the asset: a texture that cannot be
    // copied or does not import, a material no template takes or that does not serialize, a mesh that does not
    // convert or write. Every mesh names @p origin as its source file and hash (MeshImportInfo, Imported). An
    // existing .demat is kept unless it is in @p replaceable (SourceSceneBuildOptions::ReplaceableMaterials).
    [[nodiscard]] Common::ResultStr<SourceSceneAssets>
    WriteSourceSceneAssets( const SourceScene& scene, const SourceSceneOrigin& origin, ImportManager& manager,
                            const std::vector<std::filesystem::path>& replaceable );

    // Copies @p sky's panorama under the skybox root (Textures/HDR/<sceneName>/) and imports it as a Skybox
    // texture asset; its handle.
    [[nodiscard]] Common::ResultStr<Assets::AssetHandle>
    WriteSourceSceneSkybox( const SourceSceneSky& sky, const std::string& sceneName, ImportManager& manager );

    // The registry handle of a file just written (or already on disk): noted, then looked up by path.
    [[nodiscard]] Common::ResultStr<Assets::AssetHandle> NotedHandleOf( const std::filesystem::path& file );
} // namespace Desert::Editor

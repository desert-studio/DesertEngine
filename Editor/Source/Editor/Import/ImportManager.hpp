#pragma once

#include <Engine/Assets/MeshSourceAsset.hpp>
#include <Engine/Assets/AssetGuidRef.hpp>
#include <memory>
#include <unordered_map>
#include "CookVerdict.hpp"
#include "IAssetImporter.hpp"
#include "MaterialImportContract.hpp"
#include "ImportResult.hpp"
#include "TextureImporter.hpp"

#include <Engine/Assets/AssetManager.hpp>

namespace Desert::Assets
{
    class TextureAsset;
}

namespace Desert::Core
{
    class WorkSink;
}

namespace Desert::Editor
{
    // What an import with options wrote: its verdict, and every asset file derived from the source that now
    // holds new content - each mesh (a static node mesh, the combined mesh, a `.skmesh`), the `.skeleton` and
    // every `.anim` - so the caller refreshes whoever uses them (Reimport, UE's FReimportManager ->
    // PostReimport, which reimports the mesh, its skeleton and its animations together). A partly failed import
    // still lists what it did write.
    struct ImportOutcome
    {
        CookVerdict                        Verdict = CookVerdict::Failed;
        std::vector<std::filesystem::path> WrittenMeshes;
        std::vector<std::filesystem::path> WrittenSkeletons;
        std::vector<std::filesystem::path> WrittenClips;
    };

    // THE NUMBER A WRITTEN FILE IS KNOWN BY, AS EVERY REFERENCE HOLDS IT: its content-registry row's handle. A
    // file with a header GUID (a `.skmesh`, whose GUID a reimport keeps) is known by the GUID's fold, NOT by its
    // path's hash, and a component names it by the row the picker gave it - so a reimport that refreshed the
    // loaded mesh under `AssetHandle::FromCookedPath` missed every skinned mesh: the service kept the old build
    // and Details read its Approx Size, the skin drew the old vertices with the rescaled binds (THM1l-b22, live
    // on Fox.glb at Uniform Scale 10). A written file with no row is an error: the write registers it
    // (CookedJsonWrite.hpp, ContentRegistry::NoteFile), so no row means the write did not happen.
    Common::ResultStr<Assets::AssetHandle> LoadedHandleOf( const std::filesystem::path& written );

    class ImportManager
    {
    public:
        ImportManager();

        // force = re-import even if the source's assets are current (Rebuild Cooked Assets).
        // @p pass says who asks: ImportPass::Cook is a load's DDC miss (CookMeshSource) - a source whose assets
        // are not current is Failed with a log naming the re-import,
        // and not one file under Content is written; ImportPass::Import is the user's action (a drop, Rebuild
        // Cooked Assets), which writes the assets as the import does.
        CookVerdict Import( const std::filesystem::path& path, ImportPass pass, bool force = false );
        // THE IMPORT WITH OPTIONS (THM1l; UE: the FBX Import Options window's Import, and the asset's Reimport).
        // Always imports (a changed option must reach the meshes even when the file's bytes did not change);
        // @p settings are written into the source's import record, the options' one home, which every later
        // Import reads.
        ImportOutcome ImportWithSettings( const std::filesystem::path&        path,
                                          const Assets::SourceImportSettings& settings );
        // What @p path holds (the Import Options window's title and sections); an error for a file no importer
        // takes or one that does not parse.
        Common::ResultStr<ImportContentKind> ProbeContent( const std::filesystem::path& path );
        // The mesh sources under `root` the bulk cook reaches (`.blend` excluded: a headless Blender run is
        // imported on demand only).
        static std::vector<std::filesystem::path> MeshSources( const std::filesystem::path& root );
        void ImportAllFromDirectory( const std::filesystem::path& root, ImportPass pass, bool force = false );
        Common::UUID ImportTexture( const std::filesystem::path& path );

        // Publishes the import templates every importer chooses among: the loaded ShaderAssets of `manager`
        // whose manifest declares an Import block (the registry, not a directory scan). Call after the shaders
        // load; a material import before it is refused. Returns how many templates were published.
        static std::size_t PublishImportTemplates( const Assets::AssetManager& manager );
        // Publishes @p templates as they are: the registry overload above reads them from the loaded shaders and
        // lands here, and a caller without a renderer (the import suites) reads the shipped shader files with
        // ReadImportTemplate and hands them over. Replaces whatever was published; returns the count.
        static std::size_t PublishImportTemplates( std::vector<ImportTemplate> templates );
        // Publishes every loaded shader's BlendMode by header GUID; the registry overload of
        // PublishImportTemplates calls it with every ready shader the DSL parser reads. Replaces what was
        // published.
        static void PublishShaderBlends( std::vector<ShaderBlendRow> blends );
        // The BlendMode of the published shader whose header GUID is @p shader, import template or not; nullopt
        // when none was published under that GUID (not published yet, or a shader the DSL parser does not read).
        [[nodiscard]] static std::optional<::Desert::Core::Formats::SurfaceBlendMode>
        PublishedShaderBlend( const Common::Content::AssetGuid& shader );

        /// Imports every loose image under `LooseTextureRoots()` that has no `.detex` yet; returns the count.
        /// See the definition for why the mesh scan could not do this and why there is no `force`.
        /// @p sink (optional) is told the count and gets one item per source (the splash's item line); a stop
        /// requested on it ends the import before the next source.
        size_t ImportLooseTextures( ::Desert::Core::WorkSink* sink = nullptr );

        // Import a source texture into its `.detex` asset and create its TextureAsset in @p mgr; null on failure.
        // The cook stops at the asset: registering it with the runtime's TextureService is the caller's
        // (TextureDnD::ImportAndRegister), so the import layer links without the renderer (THM1l-b16: the
        // SkinnedImport suite runs ImportManager on a mock).
        std::shared_ptr<Assets::TextureAsset> ImportTextureAsset( Assets::AssetManager&        mgr,
                                                                  const std::filesystem::path& source );

    private:
        // EVERY ONE OF THESE ANSWERS WHETHER THE COOKED FILE IS ON THE DISK (Д35). They were `void`, and
        // the write underneath them was a `std::ofstream` nobody checked after the insertion — so a full
        // disk or a read-only Cooked/ produced an import that looked exactly like a successful one, and
        // the missing `.stmesh` surfaced later as an asset that would not resolve. The write itself is
        // WriteCookedJson (Editor/Import/CookedJsonWrite.hpp), which closes before it decides.
        [[nodiscard]] ImportOutcome ImportParsed( const std::filesystem::path&        path,
                                                  const Assets::SourceImportSettings& settings, ImportPass pass );
        // @p written receives every mesh, skeleton and clip file actually written, also when a later write fails.
        [[nodiscard]] Common::BoolResultStr CreateAssetsFromImport( const ImportResult&                 result,
                                                                    const std::filesystem::path&        sourcePath,
                                                                    const Assets::SourceImportSettings& settings,
                                                                    ImportPass pass, ImportOutcome& written );

    private:
        [[nodiscard]] Common::BoolResultStr
        SerializeMeshAsset( const Desert::Assets::Serialization::MeshAssetData& data,
                            const std::filesystem::path&                        sourcePath );

    public:
        // Success ALSO means "a .demat was already there and was deliberately kept" — re-import must not
        // clobber the artist's edits, so not writing is the correct outcome, not a failure to write.
        // Under ImportPass::Cook a missing .demat is a refusal naming the re-import: the cook writes nothing into
        // Content (SELF-COOK), so neither the material nor its packed/imported textures are created by it.
        // `ExistingMaterial::Replace` writes over a .demat its importer wrote and nobody edited
        // (SourceSceneImport).
        [[nodiscard]] Common::BoolResultStr SerializeMaterialAsset( const ImportedMaterial&      material,
                                                                    const std::filesystem::path& sourcePath,
                                                                    ImportPass pass, ExistingMaterial existing );

    private:
        // The GUID the written .skeleton states (kept from the file it replaces, minted for a new one).
        [[nodiscard]] Common::ResultStr<Common::Content::AssetGuid>
        SerializeSkeletonAsset( const Desert::Assets::Serialization::SkeletonAssetData& data,
                                const std::filesystem::path&                            sourcePath );

        [[nodiscard]] static Common::BoolResultStr
        SerializeAnimationAsset( const Desert::Animation::AnimationClip& clip,
                                 const std::filesystem::path&            sourcePath );

    private:
        std::unordered_map<std::string, std::unique_ptr<IAssetImporter>> m_Importers;
        std::unique_ptr<TextureImporter>                                 m_TextureImporter;
    };

    // THE COOK OF ONE MESH SOURCE, ONCE AT A TIME PER SOURCE (UE's DDC build is single-flight per key): the
    // loads that miss the DDC for one source (BuildMeshSourceOnMiss) cook through here, each worker on its own
    // ImportManager (Assimp importers are not reentrant). A caller that finds the source cooking waits for it
    // and then asks again, which is a cache hit. ImportPass::Cook: nothing under Content is written.
    CookVerdict CookMeshSource( const std::filesystem::path& source );

    // The on-demand cooks running now (UE FAssetCompilingManager::GetNumRemainingAssets): the status bar's
    // counter and the capture's "is an asset still on its way" (AssetCompiling::RemainingAssets).
    [[nodiscard]] std::size_t MeshSourceCooksRunning();

    // Assets::MeshSourceBuilder (MeshDerivedData.hpp): a load found no envelope for @p source's bytes, so the
    // source is cooked now (CookMeshSource) and the miss logged with its time; an error when the cook did not
    // write it (the reason is the cook's own [Import] line).
    Common::BoolResultStr BuildMeshSourceOnMiss( const std::filesystem::path& source );
} // namespace Desert::Editor
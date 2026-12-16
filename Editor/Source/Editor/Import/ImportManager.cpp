#include "ImportManager.hpp"
#include <Engine/Assets/TextAssetHeaderIdentity.hpp>
#include <Engine/Core/WorkSink.hpp>


#include "Assimp/AssimpImporter.hpp"
#include "Blend/BlendImporter.hpp"
#include "IesProfileImporter.hpp"
#include "SparseVolumeImporter.hpp"
#include "CookPaths.hpp"
#include "CookedJsonWrite.hpp"
#include "MaterialAdoption.hpp"
#include "MaterialImportContract.hpp"
#include "TextureChannelPack.hpp"

#include <Engine/Assets/Serialization/MeshBinary.hpp>
#include <Engine/Assets/Serialization/Skeleton.hpp>
#include <Engine/Assets/Serialization/AnimationClipBuild.hpp>
#include <Engine/Animation/Timeline/Binding.hpp>
#include <Engine/Animation/SkeletonReference.hpp>
#include <Common/Content/MeshBinaryHeader.hpp>
#include <Common/Utilities/FileSystem.hpp>
#include "ImportedMeshAsset.hpp"
#include "MeshDeriver.hpp"
#include "NodeMeshSplit.hpp"
#include "SourceToEngine.hpp"
#include <Engine/Assets/ContentRegistry.hpp>
#include <Engine/Assets/Serialization/ImportRecord.hpp>
#include <Engine/Assets/MeshDerivedData.hpp>

#include <Common/Core/Constants.hpp>
#include <thread>
#include <condition_variable>

#include <Engine/Assets/MaterialFormat.hpp>
#include <Engine/Assets/TextureAsset.hpp>
#include <Engine/Assets/Shader/ShaderAsset.hpp>
#include <Engine/Assets/TextureSourceAsset.hpp>

#include <Common/Core/JobSystem.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <format>
#include <map>
#include <memory>
#include <mutex>
#include <Common/Core/Serialization/GlmReflection.hpp>

namespace Desert::Editor
{

    static std::filesystem::path SkinnedAssetPath( const std::filesystem::path& sourcePath,
                                                   const std::string&           suffix )
    {
        // Path formula is shared (CookPaths::SkinnedAsset, beside the source); this wrapper also ensures the
        // dir exists for writing.
        const auto result = Editor::CookPaths::SkinnedAsset( sourcePath, suffix );
        std::filesystem::create_directories( result.parent_path() );
        return result;
    }

    Common::ResultStr<Assets::AssetHandle> LoadedHandleOf( const std::filesystem::path& written )
    {
        const auto kind = Assets::ContentRegistry::KindForFile( written );
        if ( !kind )
            return Common::MakeFormattedError<Assets::AssetHandle>( "'{}' is no content kind the registry keeps",
                                                                    written.generic_string() );
        const auto row = Assets::ContentRegistry::RowAtPath( *kind, written );
        if ( !row )
            return Common::MakeFormattedError<Assets::AssetHandle>(
                 "'{}' was written and has no content-registry row", written.generic_string() );
        return Common::MakeSuccess( row->Handle );
    }

    ImportManager::ImportManager()
    {
        m_TextureImporter     = std::make_unique<TextureImporter>();
        m_Importers[".fbx"]   = std::make_unique<AssimpImporter>();
        m_Importers[".obj"]   = std::make_unique<AssimpImporter>();
        m_Importers[".gltf"]  = std::make_unique<AssimpImporter>();
        m_Importers[".glb"]   = std::make_unique<AssimpImporter>();
        // .blend is converted to FBX via Blender headless, then run through the Assimp path (see BlendImporter).
        m_Importers[".blend"] = std::make_unique<BlendImporter>();
    }

    namespace
    {
        // A COOK WRITES NOTHING INTO CONTENT (SELF-COOK; UE: the cook reads the packages the import made and puts
        // only derived data into the DDC). Every branch of the import that creates or rewrites a file beside the
        // source - the import record, the skeleton, the clips, the skinned or static mesh, the material and the
        // textures it packs or imports - asks here first: the user's import writes, a load's on-demand cook is
        // refused with the file and the re-import that writes it. A checkout that was merely opened stays clean.
        Common::BoolResultStr ContentWriteAllowed( const ImportPass pass, const std::filesystem::path& source,
                                                   const std::filesystem::path& file, std::string_view what )
        {
            if ( pass == ImportPass::Import )
                return BOOLSUCCESS;
            return Common::MakeFormattedError<bool>(
                 "'{}': its {} '{}' is missing or older than the source, and a cook writes nothing into Content - "
                 "re-import the source (Import Settings > Reimport)",
                 source.generic_string(), what, file.generic_string() );
        }

        // A skinned import is current when its mesh exists and the source's import record states the hash of the
        // source's CURRENT bytes (AF8b, the texture IMPT rule of AF7; UE UAssetImportData). Bytes, not times: the
        // skinned assets are authored content committed beside their source, and a fresh checkout writes both in
        // no particular order - an mtime test re-imported them at the first editor start and left the tree dirty.
        // The record, not the rig: an import onto an existing skeleton writes no .skeleton of its own
        // (ExistingSkeletonFor), and reading the hash from one re-imported such a file at every editor start.
        bool SkinnedImportIsFresh( const std::filesystem::path& source )
        {
            std::error_code ec;
            if ( !std::filesystem::exists(
                      Common::Constants::Path::FullPath( CookPaths::SkinnedAsset( source, ".skmesh" ) ), ec ) )
                return false;
            const auto record = Assets::Serialization::ReadImportRecord( source );
            if ( !record )
                return false;
            const auto& stored = record.GetValue();
            if ( !stored.has_value() )
                return false;
            const auto& recorded = stored->SourceHash;
            if ( !recorded.has_value() )
                return false;
            const auto hash = Assets::HashMeshSourceFile( source );
            if ( !hash || *recorded != hash.GetValue() )
                return false;
            // THE .skmesh IS CURRENT ONLY UNDER THE BUILD THAT MADE IT (WP-FAR-10C): the builder's version and
            // the mesh options (LodChain, ...) the record states now, keyed as UE keys a skeletal mesh's derived
            // data. A builder bump re-derives it like a static mesh, never draws the old chain.
            const auto settings = Assets::Serialization::ReadImportRecordSettings( source );
            if ( !settings )
                return false;
            const uint64_t current = Assets::SkinnedMeshBuildKey( hash.GetValue(), settings.GetValue().Mesh );
            if ( stored->RenderDataKey == current )
                return true;
            LOG_WARN( "[SkinnedLOD] '{}': its .skmesh was derived under build key {}, the current one (mesh builder "
                      "v{}, the record's mesh options) is {:016x} - stale, derived again by its import",
                      source.generic_string(),
                      stored->RenderDataKey ? std::format( "{:016x}", *stored->RenderDataKey )
                                            : std::string( "<none>" ),
                      Assets::kMeshBuilderVersion, current );
            return false;
        }

        // THE IMPORTED RIG IS AN EXISTING SKELETON WHEN ONE REGISTERED .skeleton STATES ITS BONES (SKEL-TREE,
        // Engine/Animation/SkeletonReference.hpp; UE's FBX import "Skeleton" field): the bones' hash pre-selects
        // (FindSkeletonsBySignature: exactly one, never the first of several), and the assignment check proves
        // every bone the mesh (with its parent) and the clips need is on it (CheckSkeletonAssignment). The
        // import's OWN .skeleton (a re-import) is no candidate: rewriting it keeps its GUID. The Import Options'
        // Skeleton (SourceImportSettings::Skeleton), when chosen, IS the rig's skeleton: it passes the assignment
        // check or the import is refused - never a new .skeleton in its place. Several skeletons stating the bones
        // with none chosen is the options' default, a new skeleton, and the log names the candidates to choose
        // from. nullopt = the rig is a new skeleton - the import writes its .skeleton and references that.
        Common::ResultStr<std::optional<Common::Content::AssetGuid>>
        ExistingSkeletonFor( const Assets::Serialization::SkeletonAssetData& rig, const bool skinnedMesh,
                             const std::vector<Animation::AnimationClip>&     clips,
                             const std::optional<Common::Content::AssetGuid>& chosenSkeleton,
                             const std::filesystem::path& ownSkeleton, const std::filesystem::path& source )
        {
            using Result = std::optional<Common::Content::AssetGuid>;
            std::error_code ec;
            if ( !chosenSkeleton &&
                 std::filesystem::exists( Common::Constants::Path::FullPath( ownSkeleton ), ec ) )
                return Common::MakeSuccess( Result{} );

            std::vector<Animation::SkeletonCandidate>             candidates;
            std::vector<Assets::Serialization::SkeletonAssetData> rigs;
            for ( const auto& row : Assets::ContentRegistry::Rows( Common::Content::ContentKind::Skeleton ) )
            {
                if ( !row.Guid )
                    continue;
                const auto text = Common::Utils::FileSystem::ReadFileContent( row.Path );
                auto       read = text ? Assets::Serialization::ReadSkeletonJson( text.GetValue() )
                                       : Common::MakeError<Assets::Serialization::SkeletonAssetData>( text.GetError() );
                if ( !read )
                {
                    LOG_WARN( "[Import] '{}': skeleton '{}' is no candidate for its rig: {}",
                              source.generic_string(), row.Path.generic_string(), read.GetError() );
                    continue;
                }
                candidates.push_back( Animation::SkeletonCandidate{ *row.Guid, read.GetValue().Signature,
                                                                    row.Path.generic_string() } );
                rigs.push_back( read.ExtractValue() );
            }

            size_t pick = candidates.size();
            if ( chosenSkeleton )
            {
                for ( size_t i = 0; i < candidates.size(); ++i )
                    if ( candidates[i].Guid == *chosenSkeleton )
                        pick = i;
                if ( pick == candidates.size() )
                    return Common::MakeFormattedError<Result>(
                         "'{}': the Import Options' Skeleton {} is no readable skeleton of the content registry",
                         source.generic_string(), Common::Content::AssetGuidToText( *chosenSkeleton ) );
            }
            else
            {
                const auto matches = Animation::FindSkeletonsBySignature( rig.Signature, candidates );
                if ( matches.size() > 1 )
                {
                    std::string paths;
                    for ( const size_t i : matches )
                        std::format_to( std::back_inserter( paths ), "{}'{}'", paths.empty() ? "" : ", ",
                                        candidates[i].Path );
                    LOG_WARN( "[Import] '{}': its rig's bones are stated by {} skeletons ({}) and the Import "
                              "Options' Skeleton chooses none - a new .skeleton is written; choose one in Import "
                              "Settings and Reimport to share it",
                              source.generic_string(), matches.size(), paths );
                }
                if ( matches.size() != 1 )
                    return Common::MakeSuccess( Result{} );
                pick = matches.front();
            }

            std::vector<Animation::RequiredBone> required;
            if ( skinnedMesh )
            {
                // The mesh is skinned to the imported rig: every bone of it, with its parent (UE
                // IsCompatibleMesh).
                const Animation::Skeleton imported( std::vector<Animation::BoneInfo>( rig.Bones ) );
                const auto&               bones = imported.GetBones();
                for ( uint32_t i = 0; i < bones.size(); ++i )
                {
                    const uint32_t parent = imported.ResolveParent( i );
                    required.push_back( Animation::RequiredBone{
                         bones[i].Name,
                         parent == Animation::Skeleton::NO_PARENT ? std::string() : bones[parent].Name } );
                }
            }
            for ( const auto& clip : clips )
                for ( const auto& binding : clip.Sequence.Bindings )
                    if ( binding.Kind == Animation::Timeline::BindingKind::Bone && !binding.Locator.empty() )
                        required.push_back( Animation::RequiredBone{ binding.Locator, std::nullopt } );

            const auto&               chosen = candidates[pick];
            const Animation::Skeleton existing( std::move( rigs[pick].Bones ) );
            if ( const auto checked = Animation::CheckSkeletonAssignment( existing, chosen.Path, required,
                                                                          source.generic_string() );
                 !checked )
            {
                // The user's choice is refused by name; a signature match that fails the check is no choice.
                if ( chosenSkeleton )
                    return Common::MakeError<Result>( checked.GetError() );
                LOG_WARN( "[Import] {} - a new .skeleton is written", checked.GetError() );
                return Common::MakeSuccess( Result{} );
            }
            LOG_INFO( "[Import] '{}': its rig is the existing skeleton '{}'", source.generic_string(),
                      chosen.Path );
            return Common::MakeSuccess( Result{ chosen.Guid } );
        }
    } // namespace

    CookVerdict ImportManager::Import( const std::filesystem::path& path, const ImportPass pass, const bool force )
    {
        auto ext = path.extension().string();
        std::transform( ext.begin(), ext.end(), ext.begin(), ::tolower );

        // An IES light profile is no mesh source: it becomes the `.dies` beside it (IesProfileImporter).
        if ( ext == ".ies" )
            return ImportIesProfile( path, pass, force );

        // A simulated volume grid is no mesh source either: it becomes the `.dsvol` beside it (SparseVolumeImporter).
        if ( ext == ".vol" )
            return ImportSparseVolume( path, pass, force );

        if ( !m_Importers.contains( ext ) )
            return CookVerdict::NotCookable;

        // Skip the expensive Assimp re-parse (+ its texture/material re-cook) when the mesh output is
        // current. A source produces either a static mesh envelope in the DDC (fresh by its IMPT content
        // hash - AF4h moved that envelope out from beside the source) or skinned assets beside the
        // source (fresh by the source hash their rig states, AF8b), so accept either. `force` (Rebuild Cooked
        // Assets) bypasses this. A mesh EDITED in the editor (P9b) is up to date whatever its source's bytes say:
        // only an explicit re-import may replace the edit (UE: a changed .fbx is offered for re-import, never
        // re-imported behind the user's back), and that re-import says so (RemoveBesideSourceFile).
        if ( !force &&
             ( ImportedMeshAssetIsCurrent( path ) ||
               Assets::IsEditedImportedMesh( CookPaths::MeshAsset( path ) ) || SkinnedImportIsFresh( path ) ) )
            return CookVerdict::UpToDate;

        // The options the source was imported with last (its record), UE's defaults on a first import.
        const auto settings = Assets::Serialization::ReadImportRecordSettings( path );
        if ( !settings )
        {
            LOG_ERROR( "[Import] '{}' was not imported: {}", path.string(), settings.GetError() );
            return CookVerdict::Failed;
        }
        return ImportParsed( path, settings.GetValue(), pass ).Verdict;
    }

    ImportOutcome ImportManager::ImportWithSettings( const std::filesystem::path&        path,
                                                     const Assets::SourceImportSettings& settings )
    {
        auto ext = path.extension().string();
        std::transform( ext.begin(), ext.end(), ext.begin(), ::tolower );
        if ( !m_Importers.contains( ext ) )
            return { CookVerdict::NotCookable, {}, {}, {} };
        return ImportParsed( path, settings, ImportPass::Import );
    }

    Common::ResultStr<ImportContentKind> ImportManager::ProbeContent( const std::filesystem::path& path )
    {
        auto ext = path.extension().string();
        std::transform( ext.begin(), ext.end(), ext.begin(), ::tolower );
        if ( !m_Importers.contains( ext ) )
            return Common::MakeFormattedError<ImportContentKind>( "'{}': no importer takes '{}' files",
                                                                  path.string(), ext );
        return m_Importers[ext]->Probe( path );
    }

    ImportOutcome ImportManager::ImportParsed( const std::filesystem::path&        path,
                                               const Assets::SourceImportSettings& settings, ImportPass pass )
    {
        auto ext = path.extension().string();
        std::transform( ext.begin(), ext.end(), ext.begin(), ::tolower );
        // A source the importer refuses (unreadable, an unusable unit scale) is logged here, once.
        const auto parsed = m_Importers[ext]->Import( path, *this, settings, pass );
        if ( !parsed )
        {
            LOG_ERROR( "[Import] '{}' was not imported: {}", path.string(), parsed.GetError() );
            return { CookVerdict::Failed, {}, {}, {} };
        }
        const ImportResult& result = parsed.GetValue();
        // The cook's verdict stops HERE, at a log line naming the file and the reason. It has nowhere
        // further to go and that is deliberate rather than overlooked: this function is void because
        // both of its callers are fire-and-forget — the boot scan (ImportAllFromDirectory, on
        // JobSystem workers) and drag-and-drop. Widening it into a result would oblige every one of
        // those to grow an answer nobody is waiting for. What Д31-D asked for is that a cooked file
        // that was never written stops being INDISTINGUISHABLE from one that was; it now is.
        ImportOutcome outcome{ CookVerdict::Cooked, {}, {}, {} };
        if ( const auto cooked = CreateAssetsFromImport( result, path, settings, pass, outcome ); !cooked )
        {
            LOG_ERROR( "[Import] '{}' was parsed but its cooked output is incomplete: {}", path.string(),
                       cooked.GetError() );
            outcome.Verdict = CookVerdict::Failed;
        }
        return outcome;
    }

    std::vector<std::filesystem::path> ImportManager::MeshSources( const std::filesystem::path& root )
    {
        namespace fs = std::filesystem;

        std::vector<fs::path> files;
        std::error_code       ec;
        if ( !fs::exists( root, ec ) ) // tolerate a missing source dir (e.g. clean/from-scratch project)
            return files;

        const ImportManager probe; // the importer table is the one filter; `.blend` is left to on-demand
        for ( const auto& entry : fs::recursive_directory_iterator( root, ec ) )
        {
            if ( !entry.is_regular_file() )
                continue;

            std::string ext = entry.path().extension().string();
            std::transform( ext.begin(), ext.end(), ext.begin(), ::tolower );

            // .blend is converted via a (potentially multi-minute) headless Blender run — far too heavy to do
            // for every file during a bulk scan. It's imported ON DEMAND instead (drag-drop goes through
            // AsyncMeshLoader on a worker thread), so the editor never freezes on it.
            if ( ext == ".blend" )
                continue;

            if ( probe.m_Importers.contains( ext ) || ext == ".ies" )
                files.push_back( entry.path() );
        }
        return files;
    }

    void ImportManager::ImportAllFromDirectory( const std::filesystem::path& root, const ImportPass pass,
                                                const bool force )
    {
        namespace fs = std::filesystem;

        // Gather first, cook in PARALLEL after: each source file is an independent CPU+disk job (that is
        // exactly what AsyncMeshLoader relies on for single files). Each worker thread cooks on its OWN
        // ImportManager (Assimp importers are not reentrant); shared cooked-texture writes are serialized
        // inside TextureImporter.
        const std::vector<fs::path> files = MeshSources( root );
        if ( files.empty() )
            return;

        if ( files.size() == 1 )
        {
            (void)Import( files.front(), pass, force );
            return;
        }

        const auto started = std::chrono::steady_clock::now();
        Common::JobSystem::Get().ParallelFor( files.size(),
                                              [&]( size_t i )
                                              {
                                                  // One cooker per worker thread, reused across files.
                                                  thread_local ImportManager s_ThreadImporter;
                                                  (void)s_ThreadImporter.Import( files[i], pass, force );
                                              } );
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - started )
                             .count();
        LOG_INFO( "[Import] {} source file(s) checked/cooked in {} ms ({} workers)", files.size(), ms,
                  Common::JobSystem::Get().WorkerCount() );
    }

    // EVERY PART IS ATTEMPTED, AND THE FIRST FAILURE IS THE ONE RETURNED. Stopping at the first would
    // make one unwritable material hide a mesh that could have been cooked. Only the first reason
    // travels up — the caller acts on "this cook is incomplete", not on the list — and every reason
    // names its own file, so the one that arrives is enough to find the cause.
    Common::BoolResultStr ImportManager::CreateAssetsFromImport( const ImportResult&                 result,
                                                                 const std::filesystem::path&        sourcePath,
                                                                 const Assets::SourceImportSettings& settings,
                                                                 const ImportPass pass, ImportOutcome& written )
    {
        std::vector<std::filesystem::path>& writtenMeshes = written.WrittenMeshes;
        std::string firstFailure;
        const auto  record = [&firstFailure]( const Common::BoolResultStr& outcome )
        {
            if ( !outcome && firstFailure.empty() )
                firstFailure = outcome.GetError();
        };

        // Materials are resolved BEFORE the mesh is written: a .demat already on disk keeps its GUID, and the
        // submeshes are re-pointed at it, so the cooked mesh names the material the project actually holds.
        ImportResult resolved = result;
        if ( const auto adopted = MaterialAdoption::AdoptExistingMaterials( resolved, sourcePath ); !adopted )
            return Common::MakeFormattedError<bool>( "'{}' material adoption refused: {}", sourcePath.string(),
                                                     adopted.GetError() );

        // THE MATERIALS ARE WRITTEN BEFORE THE MESHES: the import judges a mesh's Virtual Geometry flag by the
        // .demat each submesh draws (VirtualGeometryGate.hpp), so that file must already be the one the project
        // holds - written here, or adopted above.
        // NO PREVIEW MESH FROM THE IMPORT (owner, THM1j): an imported material's thumbnail is the ball, as in UE,
        // masked materials included (the mesh path's alpha discard cuts the ball). PreviewMesh stays the manual
        // "Thumbnail Mesh" setting of the Material Editor; the pack's tufts are shown by the node meshes' own
        // thumbnails.
        // The FBX Specular map means what the user stated it means (SourceImportSettings::SpecularMap), or, by
        // default (FromImage), what its texels say (ResolveFbxSpecularMap); the template's rows then route it like
        // any other key. Every map's meaning read from its image is logged with the material.
        for ( const auto& material : resolved.Materials )
        {
            const auto meaning = ResolveFbxSpecularMap( material.Source, settings.SpecularMap );
            if ( !meaning )
            {
                record( Common::MakeError<bool>( meaning.GetError() ) );
                continue;
            }
            if ( settings.SpecularMap == Assets::FbxSpecularMap::FromImage &&
                 material.Source.Has( kFbxSpecularMapKey ) )
                LOG_INFO( "[Import] '{}' material '{}': FBX Specular map read from its texels as {}{}",
                          sourcePath.filename().string(), material.Source.Name,
                          Assets::FbxSpecularMapName( meaning.GetValue() ),
                          meaning.GetValue() == Assets::FbxSpecularMap::RoughnessMetallic
                               ? " (R is 0 on every texel, G/B carry data: roughness G, metalness B)"
                               : " (R carries data: FBX's specular colour)" );
            ImportedMaterial stated = material;
            auto             routed = WithFbxSpecularMap( std::move( stated.Source ), meaning.GetValue() );
            if ( !routed )
            {
                record( Common::MakeError<bool>( routed.GetError() ) );
                continue;
            }
            stated.Source = routed.ExtractValue();
            record( SerializeMaterialAsset( stated, sourcePath, pass, ExistingMaterial::Keep ) );
        }

        // IMPORT OPTIONS REACH EVERY MESH OF THE FILE (UE FBX Import Options): a static mesh carries them in its
        // source and the deriver applies them; a skinned mesh, its skeleton and its clips are written in render
        // form, so Uniform Scale / Up Axis are baked into all three here (SourceToEngine.hpp) and LOD Generate
        // simplifies the skinned sections as the deriver does the static ones. A file with no static mesh
        // (skinned, or skeleton + clips only) is the case: the static path never sees the skeleton.
        const bool staticMesh = resolved.Mesh && !resolved.Mesh->IsSkinned;
        // THE RECORD FOR EVERY KIND (RecordImport): the static writer records the import itself; a skinned file,
        // or one with a skeleton and clips only, is recorded here (the box the options give it). A
        // parse that produced nothing (a failed .blend conversion) is no import and leaves no record.
        if ( !staticMesh )
        {
            // What the file imports as: a skinned mesh, else the skeleton, else clips only.
            Common::Content::ContentKind kind = Common::Content::ContentKind::Animation;
            if ( resolved.Mesh )
                kind = Common::Content::ContentKind::SkinnedMesh;
            else if ( resolved.Skeleton )
                kind = Common::Content::ContentKind::Skeleton;
            if ( resolved.Mesh || resolved.Skeleton || !resolved.Animations.empty() )
            {
                const auto allowed = ContentWriteAllowed(
                     pass, sourcePath, Common::Content::ImportRecordPathFor( sourcePath ), "import record" );
                record( allowed ? RecordImport( sourcePath, kind, resolved.Mesh ? &resolved.Mesh.value() : nullptr,
                                                settings )
                                : allowed );
            }
            // The file's unit was logged at the parse ("geometry scaled by <cm per unit>"); the record's options
            // are the second factor, baked here, and say so - a reimport at Scale 10 read "scaled by 100" alone.
            LOG_INFO( "[Import] '{}': Uniform Scale {} and Up Axis {} (import options) baked into the mesh, the "
                      "rig and "
                      "{} clip(s)",
                      sourcePath.generic_string(), settings.Mesh.UniformScale,
                      settings.Mesh.UpAxis == Assets::MeshSourceUpAxis::Z   ? "Z"
                      : settings.Mesh.UpAxis == Assets::MeshSourceUpAxis::Y ? "Y"
                                                                            : "from the file",
                      resolved.Animations.size() );
            ApplySourceToEngine( settings.Mesh, resolved.Mesh ? &resolved.Mesh.value() : nullptr,
                                 resolved.Skeleton ? &resolved.Skeleton.value() : nullptr, resolved.Animations );
        }
        // THE RIG AND ITS CLIPS ENTER THE REGISTRY BEFORE THE MESH THAT NAMES THEM (UE creates the USkeleton
        // before the USkeletalMesh). Each write is registered the moment it exists (CookedJsonWrite.hpp), and a
        // skinned mesh is resolved through the Skeleton row its GUID names (MeshService::Arrived): with the
        // mesh written first, a draw or thumbnail between the two writes failed the mesh for the session - live on
        // Fox.glb, "no Skeleton row of the content registry states it".
        // THE SKELETON EVERY SKINNED ASSET OF THE FILE REFERENCES BY GUID (SKEL-TREE): an existing one that states
        // the rig, else the .skeleton this import writes.
        Common::Content::AssetGuid skeleton;
        if ( resolved.Skeleton )
        {
            const auto ownSkeleton = SkinnedAssetPath( sourcePath, ".skeleton" );
            const auto existing =
                 ExistingSkeletonFor( resolved.Skeleton.value(), resolved.Mesh && resolved.Mesh->IsSkinned,
                                      resolved.Animations, settings.Skeleton, ownSkeleton, sourcePath );
            if ( !existing )
                return Common::MakeError<bool>( existing.GetError() );
            if ( const auto& found = existing.GetValue(); found.has_value() )
                skeleton = *found;
            else if ( const auto allowed = ContentWriteAllowed( pass, sourcePath, ownSkeleton, "skeleton" );
                      !allowed )
                record( allowed );
            else
            {
                const auto serialized = SerializeSkeletonAsset( resolved.Skeleton.value(), sourcePath );
                if ( serialized )
                {
                    skeleton = serialized.GetValue();
                    written.WrittenSkeletons.push_back( ownSkeleton );
                    record( Common::MakeSuccess( true ) );
                }
                else
                    record( Common::MakeError<bool>( serialized.GetError() ) );
            }
        }

        for ( auto& anim : resolved.Animations )
        {
            anim.Skeleton   = skeleton;
            const auto clip = SkinnedAssetPath( sourcePath, std::format( "_{}.anim", anim.AnimationName ) );
            if ( const auto allowed = ContentWriteAllowed( pass, sourcePath, clip, "clip" ); !allowed )
            {
                record( allowed );
                continue;
            }
            const auto serialized = SerializeAnimationAsset( anim, sourcePath );
            if ( serialized )
                written.WrittenClips.push_back( clip );
            record( serialized );
        }

        if ( resolved.Mesh && resolved.Mesh->IsSkinned )
        {
            resolved.Mesh->Skeleton = skeleton;
            const auto mesh         = SkinnedAssetPath( sourcePath, ".skmesh" );
            if ( const auto allowed = ContentWriteAllowed( pass, sourcePath, mesh, "skinned mesh" ); !allowed )
                record( allowed );
            else if ( const auto ordered = OptimizeSectionsForGpu( resolved.Mesh.value(), sourcePath.string() );
                      !ordered )
                record( ordered );
            else
            {
                if ( settings.Mesh.LodPolicy == Assets::MeshLodPolicy::Generate )
                    BakeMeshLODs( resolved.Mesh.value(), settings.Mesh.LodChain );
                // The skinned mesh's displacement mode lives in its own file (MeshBinary v6): the import
                // record's setting is copied there; Baked has no meaning for a surface that deforms each frame.
                resolved.Mesh->Displacement = settings.Mesh.Displacement;
                const auto serialized =
                     Assets::IsDisplacementModeAllowedForSkinned( settings.Mesh.Displacement )
                          ? SerializeMeshAsset( resolved.Mesh.value(), sourcePath )
                          : Common::MakeFormattedError<bool>(
                                 "'{}': a skinned mesh cannot be Baked-displaced (its surface deforms each frame, a "
                                 "bake is one pose); choose Runtime or None in its Import Settings",
                                 sourcePath.string() );
                if ( serialized )
                    writtenMeshes.push_back( mesh );
                record( serialized );
            }
        }
        else if ( resolved.Mesh )
        {
            // The static mesh's slots are named from the materials resolved above, whose GUIDs the submeshes now
            // carry.
            std::vector<Assets::MeshMaterialSlot> named;
            named.reserve( resolved.Materials.size() );
            for ( const auto& material : resolved.Materials )
                named.push_back( { material.Name, material.Guid } );
            // THE COOK REBUILDS THE DERIVED MESH, NOT THE CONTENT (UE: a DDC miss rebuilds from the package): the
            // combined import's envelope goes into the DDC under the identity the record states; the record and
            // a split import's node meshes are Content, written only by the import below.
            if ( pass == ImportPass::Cook )
            {
                record( CookStaticMeshImport( resolved.Mesh.value(), resolved.SubmeshNodes, named, sourcePath,
                                              settings ) );
            }
            else
            {
                // COMBINE MESHES OFF (UE's default): every mesh-bearing node becomes its own static mesh and NO
                // combined one is written (NodeMeshSplit.hpp WriteStaticMeshImport); a single-node source, or
                // Combine Meshes on, is the one combined mesh.
                auto written = WriteStaticMeshImport( resolved.Mesh.value(), resolved.SubmeshNodes, named,
                                                      sourcePath, settings );
                if ( !written )
                    record( Common::MakeError<bool>( written.GetError() ) );
                else if ( written.GetValue().empty() )
                {
                    // COMBINED: the one mesh every placed entity names (CookPaths::MeshAsset, the path its
                    // registry row keys), refreshed by the caller like a node mesh (UE FReimportManager ->
                    // PostReimport). Left out, a reimport rebuilt nothing that draws it (GAME-SHADER-DIR).
                    // Its row is re-described from the record the write just stated (box, options) under the
                    // record's GUID, as a node mesh's is below: the asset has no file, the record stands for it.
                    const std::filesystem::path combined = CookPaths::MeshAsset( sourcePath );
                    Assets::ContentRegistry::NoteFile( combined );
                    writtenMeshes.push_back( combined );
                }
                else
                {
                    for ( const auto& [node, path] : written.GetValue() )
                    {
                        Assets::ContentRegistry::NoteFile( path );
                        writtenMeshes.push_back( path );
                    }
                }
            }
        }

        // THE FILE'S LIGHTS (BISTRO-LIGHTS; UE FbxSceneImport places a light actor per FBX light): stated in the
        // record in the engine's space, so placing the source places them (NodeActors.hpp PlaceSourceLights).
        // Every mesh import writes them - none removes the key - once the mesh above recorded the import.
        if ( resolved.Mesh && pass != ImportPass::Cook && firstFailure.empty() )
        {
            const auto allowed = ContentWriteAllowed(
                 pass, sourcePath, Common::Content::ImportRecordPathFor( sourcePath ), "import record" );
            record( allowed ? Assets::Serialization::SetImportRecordLights(
                                   sourcePath, SourceLightsToEngine( resolved.Lights, settings.Mesh ) )
                            : allowed );
            if ( !resolved.Lights.empty() )
                LOG_INFO( "[Import] '{}': {} light(s) recorded for placement", sourcePath.generic_string(),
                          resolved.Lights.size() );
        }

        if ( !firstFailure.empty() )
            return Common::MakeError<bool>( firstFailure );
        // THE IMPORT IS COMPLETE: its record states the bytes it read (SkinnedImportIsFresh reads them back). Only
        // now - a partial import leaves the old hash, so the next start imports the file again.
        if ( !staticMesh && ( resolved.Mesh || resolved.Skeleton || !resolved.Animations.empty() ) )
        {
            const auto hash = Assets::HashMeshSourceFile( sourcePath );
            if ( !hash )
                return Common::MakeError<bool>( hash.GetError() );
            // A skinned mesh states the build it was derived under (SkinnedImportIsFresh reads it back).
            const std::optional<uint64_t> renderDataKey =
                 resolved.Mesh && resolved.Mesh->IsSkinned
                      ? std::optional<uint64_t>( Assets::SkinnedMeshBuildKey( hash.GetValue(), settings.Mesh ) )
                      : std::nullopt;
            if ( auto stated =
                      Assets::Serialization::SetImportRecordSourceHash( sourcePath, hash.GetValue(), renderDataKey );
                 !stated )
                return stated;
        }
        return BOOLSUCCESS;
    }

    Common::BoolResultStr
    ImportManager::SerializeMeshAsset( const Desert::Assets::Serialization::MeshAssetData& dataIn,
                                       const std::filesystem::path&                        sourcePath )
    {
        // SKINNED ONLY: a static mesh is written by WriteImportedMeshAsset beside its source, and its LOD
        // chain is derived on load (BuildMeshPlatformData). Skinned meshes never had LODs folded or baked.
        if ( !dataIn.IsSkinned )
            return Common::MakeFormattedError<bool>(
                 "'{}': SerializeMeshAsset writes only skinned meshes; a static mesh is a MeshSourceAsset",
                 sourcePath.string() );
        Desert::Assets::Serialization::MeshAssetData data       = dataIn;
        const std::filesystem::path                  cookedPath = SkinnedAssetPath( sourcePath, ".skmesh" );
        // A COOKED MESH STATES ITS LOD CHAIN (GPU-COST-10): each section's chain is the LODs it carries - the ones
        // BakeMeshLODs made at the import's LodChain (LodPolicy Generate), none with LodPolicy None - stated,
        // never left for a load to generate (SubmeshData::LodChainCooked; SkinnedMeshAsset::LoadFromFile keeps
        // them).
        for ( Desert::Assets::Serialization::SubmeshData& section : data.Submeshes )
            section.LodChainCooked = true;

        // THE ONE PLACE A COOKED MESH IS WRITTEN, and since B11 it writes the binary container rather
        // than JSON. The sibling cooked kinds beside this one (.skeleton, .anim, .demat, .tex metadata)
        // are unchanged: they are kilobytes of structure, not megabytes of floats, and the argument
        // that moved this one does not reach them.
        // A RE-IMPORT KEEPS THE MESH'S IDENTITY (UE keeps a package's GUID on reimport): scenes name the
        // mesh by this GUID, so minting a new one would orphan every reference to the file being replaced.
        data.Guid = Common::Content::AssetGuid::Generate();
        // First import: no file yet, so absence is an answer here, not an error.
        if ( const auto prefix = Common::Utils::FileSystem::ReadFileContentPrefixIfExists(
                  cookedPath, Common::Content::kMeshBinaryPrefixSize ) )
        {
            const auto& previous = prefix.GetValue();
            if ( previous.has_value() )
                if ( const auto kept = Common::Content::ReadMeshHeaderGuid( previous.value() );
                     kept.has_value() && !kept.value().IsNull() )
                    data.Guid = kept.value();
        }
        return WriteCookedBytes( Desert::Assets::Serialization::EncodeMeshBinary( data ), cookedPath,
                                 Desert::Assets::Serialization::MeshDataBounds( data ) );
    }

    Common::ResultStr<Common::Content::AssetGuid>
    ImportManager::SerializeSkeletonAsset( const Desert::Assets::Serialization::SkeletonAssetData& data,
                                           const std::filesystem::path&                            sourcePath )
    {
        auto cookedPath = SkinnedAssetPath( sourcePath, ".skeleton" );
        // A RE-IMPORT KEEPS THE RIG'S IDENTITY (T7e, SKEL 1): the GUID of the file being replaced, minted only
        // for a new one - retargets and meshes name the rig, and a fresh GUID would orphan them.
        auto stamped   = data;
        stamped.Header = Assets::HeaderKeepingFileGuid( cookedPath, Common::Content::ContentKind::Skeleton,
                                                        Assets::Serialization::SkeletonTextSubsystems() );
        if ( const auto wrote = WriteCookedJson( stamped, cookedPath ); !wrote )
            return Common::MakeError<Common::Content::AssetGuid>( wrote.GetError() );
        return Common::Content::AssetGuidFromText( stamped.Header->Guid );
    }

    Common::BoolResultStr ImportManager::SerializeAnimationAsset( const Animation::AnimationClip& clip,
                                                                  const std::filesystem::path&    sourcePath )
    {
        auto cookedPath = SkinnedAssetPath( sourcePath, std::format( "_{}.anim", clip.AnimationName ) );
        // THE ONE CLIP WRITER'S BODY (BuildAssetDataFromClip, as SaveClipToFile): the import adds only what a
        // save keeps from the file it replaces — the header GUID — and the source it came from.
        auto built = Assets::Serialization::BuildAssetDataFromClip( clip );
        if ( !built )
            return Common::MakeError<bool>( built.GetError() );
        const Assets::Serialization::AnimationAssetData data = built.ExtractValue();
        // A RE-IMPORT KEEPS THE CLIP'S IDENTITY (T7e, ANIM 4), as the rig's above: sequencer tracks and anim
        // graphs name the clip, and a fresh GUID would orphan them.
        auto stamped = data;
        if ( !clip.Skeleton.IsNull() )
            stamped.Skeleton = Assets::ContentRegistry::ReferenceTo( clip.Skeleton );
        stamped.Header = Assets::HeaderKeepingFileGuid( cookedPath, Common::Content::ContentKind::Animation,
                                                        Assets::Serialization::AnimationTextSubsystems() );
        // THE CLIP NAMES ITS SOURCE (THM-FIXJ; UE: UAnimSequence::AssetImportData): Reimport of
        // the clip re-imports this file (ImportOptions::ImportSourceOfAsset), which rewrites every asset made
        // from it. The clip's file name cannot say it - `<stem>_<clip>.anim` has no inverse.
        const auto hash = Assets::HashMeshSourceFile( sourcePath );
        if ( !hash )
            return Common::MakeError<bool>( hash.GetError() );
        stamped.Import =
             Assets::Serialization::ImportSourceInfo{ sourcePath.filename().generic_string(), hash.GetValue() };
        return WriteCookedJson( stamped, cookedPath );
    }

    namespace
    {
        // THE IMPORT TEMPLATES ARE THE ASSET REGISTRY'S SHADERS (MAT1b), not a second scan of the shader
        // directory: whatever the editor loaded as a ShaderAsset, and only that, can take an imported material.
        // Published once the shaders are loaded (EditorLayer, after CompileShaders) and read by every
        // importer — the on-demand cook's per-thread ones included — so the snapshot is swapped under a lock.
        std::mutex                                         s_TemplatesMutex;
        std::shared_ptr<const std::vector<ImportTemplate>> s_Templates;

        std::shared_ptr<const std::vector<ImportTemplate>> ImportTemplates()
        {
            const std::scoped_lock lock( s_TemplatesMutex );
            return s_Templates;
        }

        // Every loaded shader's BlendMode by header GUID (VIRT-GEOM import gate): a material's blend is its
        // shader's, whether or not that shader declares an Import block. Published beside the templates, from the
        // same registry walk, and swapped under the same lock.
        std::shared_ptr<const std::vector<ShaderBlendRow>> s_ShaderBlends;

        std::shared_ptr<const std::vector<ShaderBlendRow>> ShaderBlends()
        {
            const std::scoped_lock lock( s_TemplatesMutex );
            return s_ShaderBlends;
        }
    } // namespace

    std::size_t ImportManager::PublishImportTemplates( const Assets::AssetManager& manager )
    {
        const std::filesystem::path resources =
             std::filesystem::path( Common::Constants::Path::SHADERDIR_PATH ).parent_path().parent_path();
        std::vector<ImportTemplate> templates;
        std::vector<ShaderBlendRow> blends;
        std::size_t                 unreadBlends = 0;
        for ( const auto& [handle, shader] : manager.FindAllByType<Assets::ShaderAsset>() )
        {
            if ( !shader->IsReadyForUse() )
                continue;
            const std::filesystem::path& file = shader->GetMetadata().Filepath;
            const std::string            locator =
                 std::format( "engine:{}", std::filesystem::relative( file, resources ).generic_string() );
            // A shader the DSL parser does not read (an engine-internal pass without a Shader block) has no
            // BlendMode: a material naming it is refused Virtual Geometry as "blend unknown", never guessed
            // Opaque.
            if ( auto blend = ReadShaderBlend( shader->GetShaderContent(), locator ) )
                blends.push_back( blend.ExtractValue() );
            else
                ++unreadBlends;
            auto read = ReadImportTemplate( shader->GetShaderContent(), locator );
            // A shader the readers refuse cannot take a material, and saying so is the refusal.
            if ( !read )
            {
                LOG_ERROR( "[Import] {}", read.GetError() );
            }
            else if ( read.GetValue().Manifest.DeclaresImport )
                templates.push_back( read.ExtractValue() );
        }
        LOG_INFO( "[Import] shader blend modes published: {} read, {} without a DSL BlendMode", blends.size(),
                  unreadBlends );
        PublishShaderBlends( std::move( blends ) );
        return PublishImportTemplates( std::move( templates ) );
    }

    void ImportManager::PublishShaderBlends( std::vector<ShaderBlendRow> blends )
    {
        auto published = std::make_shared<const std::vector<ShaderBlendRow>>( std::move( blends ) );
        const std::scoped_lock lock( s_TemplatesMutex );
        s_ShaderBlends = std::move( published );
    }

    std::optional<::Desert::Core::Formats::SurfaceBlendMode>
    ImportManager::PublishedShaderBlend( const Common::Content::AssetGuid& shader )
    {
        const auto published = ShaderBlends();
        if ( !published || shader.IsNull() )
            return std::nullopt;
        for ( const ShaderBlendRow& candidate : *published )
            if ( const auto guid = Common::Content::AssetGuidFromText( candidate.Guid );
                 guid && guid.GetValue() == shader )
                return candidate.Blend;
        return std::nullopt;
    }

    std::size_t ImportManager::PublishImportTemplates( std::vector<ImportTemplate> templates )
    {
        auto published = std::make_shared<const std::vector<ImportTemplate>>( std::move( templates ) );
        const std::size_t      count = published->size();
        const std::scoped_lock lock( s_TemplatesMutex );
        s_Templates = std::move( published );
        return count;
    }

    Common::BoolResultStr ImportManager::SerializeMaterialAsset( const ImportedMaterial&      material,
                                                                 const std::filesystem::path& sourcePath,
                                                                 const ImportPass             pass,
                                                                 const ExistingMaterial       existing )
    {
        // Imported materials are EDITABLE CONTENT, not cooked intermediates -> write them into the content
        // tree at Content/Materials/<meshRelativeId>/<materialName>.demat (browsable + editable in
        // the asset browser, reusable), like UE.
        // Meaningful name, NO handle in it (stable identity lives in the file: its header GUID).
        // Unified .demat schema, the only one SurfaceMaterialAsset::Load reads (no legacy ".mat" reader is left).
        //
        // The per-mesh subfolder is CookPaths::MaterialFolder and not `MATERIAL_PATH / stem` spelled here.
        // The stem alone put two same-named meshes from different folders in one folder, where the
        // "only write if MISSING" rule below turns a collision into a silent adoption: the second mesh's
        // materials are never written and it inherits the first mesh's instead.
        const std::filesystem::path path = MaterialAdoption::MaterialAssetPath( sourcePath, material.Name );

        // Only write if MISSING: re-importing a mesh must NOT clobber the user's edits to its material (UE
        // behaviour — re-import updates geometry, keeps the material asset). Delete the .demat to regenerate.
        // The kept file's GUID was already adopted into `material` and the submeshes (MaterialAdoption).
        // `Replace` is the importer's own unedited file: written again under that adopted GUID.
        std::error_code ec;
        if ( existing == ExistingMaterial::Keep &&
             std::filesystem::exists( Common::Constants::Path::FullPath( path ), ec ) )
            return BOOLSUCCESS; // deliberately kept, not a failure to write
        // Neither the material nor the textures it packs and imports below are the cook's to create.
        if ( const auto allowed = ContentWriteAllowed( pass, sourcePath, path, "material" ); !allowed )
            return allowed;
        // THE TEMPLATE CHOOSES ITSELF (MAT1b): every shipped shader with an Import block is a candidate, the
        // core picks the one whose Requires the source satisfies most, and that template's rows say which
        // source key fills which Property. No taker is a refusal naming the material and the file.
        const auto published = ImportTemplates();
        if ( !published )
            return Common::MakeError<bool>( std::format(
                 "material '{}' in '{}': no import templates are published (the shaders are not loaded yet; "
                 "ImportManager::PublishImportTemplates runs after they are)",
                 material.Name, sourcePath.generic_string() ) );
        const std::vector<ImportTemplate>& templates = *published;
        const auto choice = ChooseImportTemplate( material.Source, templates, sourcePath.generic_string() );
        if ( !choice )
            return Common::MakeError<bool>( choice.GetError() );
        const ImportTemplate& chosen = templates[choice.GetValue()];
        const TemplateFill    fill   = FillFromTemplate( material.Source, chosen );
        for ( const std::string& key : fill.UnreadKeys )
        {
            const std::string_view hint = UnreadKeyHint( key );
            LOG_WARN( "[Import][Material] '{}' in '{}': template '{}' has no Import row for '{}', so it is NOT "
                      "imported{}{}",
                      material.Name, sourcePath.generic_string(), chosen.ShaderName, key, hint.empty() ? "" : ": ",
                      hint );
        }

        Assets::MaterialData data = ImportedMaterialDocument( chosen, fill );
        // TEX-SRGB: one image may feed two slots (a glTF MASK binds the albedo image as the opacity map too);
        // sRGB wins, since a format's alpha is linear either way and the colour slot needs the decode.
        std::map<std::filesystem::path, ::Desert::Core::Formats::TextureColorSpace> spaces;
        for ( const ImportedTextureSlot& slot : fill.Textures )
        {
            const std::filesystem::path image =
                 slot.NeedsPacking() ? PackedTexturePath( slot ) : slot.Parts.front().Source;
            auto [at, fresh] = spaces.try_emplace( image, slot.ColorSpace );
            if ( !fresh && slot.ColorSpace == ::Desert::Core::Formats::TextureColorSpace::SRGB )
                at->second = ::Desert::Core::Formats::TextureColorSpace::SRGB;
        }
        // The asset each slot ended on, for the colour atlas's dilation mask below.
        std::map<std::string, std::pair<std::filesystem::path, Common::Content::AssetGuid>, std::less<>> slotAssets;
        for ( const ImportedTextureSlot& slot : fill.Textures )
        {
            std::filesystem::path image = slot.Parts.front().Source;
            if ( slot.NeedsPacking() )
            {
                image = PackedTexturePath( slot );
                if ( const auto packed = PackTextureChannels( slot, image ); !packed )
                    return Common::MakeError<bool>( std::format( "material '{}' in '{}': {}", material.Name,
                                                                 sourcePath.generic_string(),
                                                                 packed.GetError() ) );
            }
            // THE SLOT SAYS WHAT THE IMAGE IS FOR AND HOW IT IS ENCODED. A FIRST import writes the template
            // Property's `Intent(...)` into the asset, so the normal slot's image cooks as BC5 (IMP-DDS-BLOCKS; UE
            // FbxMaterialImport sets TC_Normalmap the same way), and the slot's colour space (TEX-SRGB; UE: the
            // material importer sets SRGB on the textures it makes). An existing asset keeps its own settings, so
            // an edit in its Details stays. A slot whose image is ALREADY an asset (a packed ORM, an embedded
            // texture) is not a source: handing the `.detex` to ImportSourceAsset would re-take its own SRCE.
            if ( image.extension() != Assets::kTextureAssetExtension &&
                 !Assets::IsTextureSourceAssetFile( TextureImporter::AssetPathFor( image ) ) )
            {
                const auto intentIt = chosen.TextureIntents.find( slot.Slot );
                const auto intent   = intentIt != chosen.TextureIntents.end()
                                           ? intentIt->second
                                           : ::Desert::Core::Formats::TextureIntent::Unspecified;
                const auto created  = TextureImporter::ImportSourceAsset( image, intent );
                if ( !created )
                    return Common::MakeError<bool>(
                         std::format( "material '{}' in '{}': texture '{}' for slot '{}' "
                                      "was not imported: {}",
                                      material.Name, sourcePath.generic_string(), image.generic_string(),
                                      slot.Slot, created.GetError() ) );
                if ( const auto set = Assets::SetTextureColorSpace( created.GetValue(), spaces.at( image ) );
                     !set )
                    return Common::MakeError<bool>( std::format(
                         "material '{}' in '{}': texture '{}': {}", material.Name, sourcePath.generic_string(),
                         created.GetValue().generic_string(), set.GetError() ) );
            }
            // THE CLIP KEEPS ITS SILHOUETTE IN EVERY MIP (FOLIAGE-ALPHA-MIPS; UE: bPreserveAlphaCoverage on the
            // opacity texture of a masked material). The image a masked material clips (the template's
            // `OpacityTexture` Property) is marked with the material's clip value on the channel it reads, before it
            // is cooked, so a distant crown is as dense as a near one.
            if ( slot.Slot == "OpacityTexture" )
            {
                const auto clip    = std::ranges::find( data.Params, std::string_view( "OpacityMaskClipValue" ),
                                                        &Assets::MaterialShaderParam::Name );
                const auto channel = std::ranges::find( data.Params, std::string_view( "OpacityChannel" ),
                                                        &Assets::MaterialShaderParam::Name );
                if ( clip != data.Params.end() && clip->Value.x > 0.0f )
                {
                    std::array<float, 4> thresholds{};
                    const int at = channel != data.Params.end() ? static_cast<int>( channel->Value.x ) : 3;
                    thresholds[static_cast<size_t>( std::clamp( at, 0, 3 ) )] = std::clamp( clip->Value.x, 0.0f, 1.0f );
                    const std::filesystem::path asset = image.extension() == Assets::kTextureAssetExtension
                                                             ? image
                                                             : TextureImporter::AssetPathFor( image );
                    if ( const auto set = Assets::SetTextureAlphaCoverage( asset, thresholds ); !set )
                        return Common::MakeError<bool>( std::format( "material '{}' in '{}': texture '{}': {}",
                                                                     material.Name, sourcePath.generic_string(),
                                                                     asset.generic_string(), set.GetError() ) );
                }
            }
            if ( static_cast<uint64_t>( ImportTexture( image.string() ) ) == 0 )
                return Common::MakeError<bool>( std::format( "material '{}' in '{}': texture '{}' for slot '{}' "
                                                             "was not imported (the texture importer logged why)",
                                                             material.Name, sourcePath.generic_string(),
                                                             image.generic_string(), slot.Slot ) );
            const std::filesystem::path asset = TextureImporter::AssetPathFor( image );
            const auto                  key   = Assets::ReadTextureAssetKey( asset );
            if ( !key.IsSuccess() || key.GetValue().Guid.IsNull() )
                return Common::MakeError<bool>( std::format( "material '{}': texture '{}' states no identity ({})",
                                                             material.Name, asset.generic_string(),
                                                             key.IsSuccess() ? "null GUID" : key.GetError() ) );
            data.Textures.push_back( { slot.Slot, Common::Content::AssetGuidToText( key.GetValue().Guid ),
                                       Common::AssetHandle::StableKeyForPath( asset ), slot.Sampler } );
            slotAssets[slot.Slot] = { asset, key.GetValue().Guid };
        }
        // THE COLOUR IS PADDED UNDER A SEPARATE OPACITY MAP (GRASS-ASSET p5, TextureDilationMask). A masked
        // material whose opacity is ANOTHER image than its albedo (Poly Haven foliage: `*_diff` + `*_alpha`) gets
        // its albedo marked with that mask at the clip value, so the matte under the cut-away never reaches a mip.
        if ( const auto albedo = slotAssets.find( "AlbedoTexture" ), opacity = slotAssets.find( "OpacityTexture" );
             albedo != slotAssets.end() && opacity != slotAssets.end() &&
             albedo->second.second != opacity->second.second )
        {
            const auto clip    = std::ranges::find( data.Params, std::string_view( "OpacityMaskClipValue" ),
                                                    &Assets::MaterialShaderParam::Name );
            const auto channel = std::ranges::find( data.Params, std::string_view( "OpacityChannel" ),
                                                    &Assets::MaterialShaderParam::Name );
            if ( clip != data.Params.end() && clip->Value.x > 0.0f )
            {
                Assets::TextureDilationMask mask;
                mask.Texture   = opacity->second.second;
                mask.Channel   = static_cast<uint32_t>(
                     std::clamp( channel != data.Params.end() ? static_cast<int>( channel->Value.x ) : 3, 0, 3 ) );
                mask.Threshold = std::clamp( clip->Value.x, 0.0f, 1.0f );
                if ( const auto set = Assets::SetTextureColorDilationMask( albedo->second.first, mask ); !set )
                    return Common::MakeError<bool>( std::format( "material '{}' in '{}': texture '{}': {}",
                                                                 material.Name, sourcePath.generic_string(),
                                                                 albedo->second.first.generic_string(),
                                                                 set.GetError() ) );
            }
        }
        data.Header     = Common::Content::MakeTextHeader( Common::Content::ContentKind::Material, material.Guid,
                                                           Assets::MaterialTextSubsystems() );
        const auto text = Assets::WriteMaterialJson( data );
        if ( !text )
            return Common::MakeFormattedError<bool>( "material '{}' refused: {}", path.string(), text.GetError() );
        return WriteCookedBytes( text.GetValue(), path );
    }

    Common::UUID ImportManager::ImportTexture( const std::filesystem::path& path )
    {
        return m_TextureImporter->Import( path );
    }

    size_t ImportManager::ImportLooseTextures( ::Desert::Core::WorkSink* sink )
    {
        // IMPORT, NOT COOK (AF3c). A loose image dropped under `LooseTextureRoots()` becomes its `.detex`
        // asset here; its platform data is derived on first use (Assets::LoadTexturePlatformData -> the
        // builder this editor registers) or by the packager, and lives in the DDC, never beside the asset.
        // Counted per candidate, not per source: telling a source from an asset's provenance opens the file, and
        // on a cold disk that reading is most of this phase, so it runs inside the item the splash names.
        size_t                                   imported   = 0;
        const std::vector<std::filesystem::path> candidates = LooseTextureCandidates();
        if ( sink )
            sink->Expect( candidates.size() );
        for ( const std::filesystem::path& source : candidates )
        {
            const ::Desert::Core::ScopedWorkItem item( sink, source.filename().string() );
            if ( !IsLooseTextureSource( source ) || source.extension() == Assets::kTextureAssetExtension )
                continue;
            if ( const auto asset = TextureImporter::ImportSourceAsset( source ); asset.IsSuccess() )
                ++imported;
            else
                LOG_ERROR( "[ImportManager] '{}' was not imported into a texture asset: {}", source.string(),
                           asset.GetError() );
        }
        return imported;
    }

    std::shared_ptr<Assets::TextureAsset> ImportManager::ImportTextureAsset( Assets::AssetManager&        mgr,
                                                                             const std::filesystem::path& source )
    {
        // Import + derive the texture (the importer logs a failure and returns the null handle), then create
        // the TextureAsset on its `.detex` -- the asset IS the file the runtime reads (header + DDC key).
        if ( static_cast<uint64_t>( m_TextureImporter->Import( source ) ) == 0 )
        {
            return nullptr;
        }

        const auto cookedMeta = TextureImporter::AssetPathFor( source );

        auto asset = mgr.CreateAsset<Assets::TextureAsset>( cookedMeta.string() );
        if ( !asset )
        {
            LOG_ERROR( "ImportTextureAsset: failed to create TextureAsset from {}", cookedMeta.string() );
            return nullptr;
        }
        return asset;
    }

    namespace
    {
        // The sources being cooked and the thread cooking each (a cook that reached its own source again
        // through a load is refused rather than waiting for itself).
        struct MeshSourceCooks
        {
            std::mutex                                       Mutex;
            std::condition_variable                          Done;
            std::unordered_map<std::string, std::thread::id> Running;
        };

        MeshSourceCooks& RunningMeshSourceCooks()
        {
            static MeshSourceCooks s_Cooks;
            return s_Cooks;
        }
    } // namespace

    CookVerdict CookMeshSource( const std::filesystem::path& source )
    {
        const std::string key   = Common::Constants::Path::FullPath( source ).lexically_normal().generic_string();
        MeshSourceCooks&  cooks = RunningMeshSourceCooks();
        {
            std::unique_lock<std::mutex> lock( cooks.Mutex );
            if ( const auto it = cooks.Running.find( key );
                 it != cooks.Running.end() && it->second == std::this_thread::get_id() )
            {
                LOG_ERROR( "[Import] '{}': its cook reached a load of its own mesh; refused rather than waiting "
                           "for itself",
                           source.generic_string() );
                return CookVerdict::Failed;
            }
            cooks.Done.wait( lock, [&] { return !cooks.Running.contains( key ); } );
            cooks.Running.emplace( key, std::this_thread::get_id() );
        }
        thread_local ImportManager s_ThreadImporter;
        const CookVerdict          verdict = s_ThreadImporter.Import( source, ImportPass::Cook );
        {
            const std::lock_guard<std::mutex> lock( cooks.Mutex );
            cooks.Running.erase( key );
        }
        cooks.Done.notify_all();
        return verdict;
    }

    std::size_t MeshSourceCooksRunning()
    {
        MeshSourceCooks&                  cooks = RunningMeshSourceCooks();
        const std::lock_guard<std::mutex> lock( cooks.Mutex );
        return cooks.Running.size();
    }

    Common::BoolResultStr BuildMeshSourceOnMiss( const std::filesystem::path& source )
    {
        const auto        start   = std::chrono::steady_clock::now();
        const CookVerdict verdict = CookMeshSource( source );
        const auto        ms =
             std::chrono::duration_cast<std::chrono::milliseconds>( std::chrono::steady_clock::now() - start )
                  .count();
        if ( verdict == CookVerdict::Cooked || verdict == CookVerdict::UpToDate )
        {
            LOG_INFO( "[Import] '{}': its derived mesh was missing from the DDC and was cooked on demand from the "
                      "source in {} ms",
                      source.generic_string(), ms );
            return BOOLSUCCESS;
        }
        return Common::MakeFormattedError<bool>(
             "'{}' was cooked on demand and did not write its derived mesh (its [Import] line says why)",
             source.generic_string() );
    }
} // namespace Desert::Editor
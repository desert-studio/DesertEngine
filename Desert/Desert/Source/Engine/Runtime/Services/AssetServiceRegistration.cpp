#include "AssetServiceRegistration.hpp"

#include <Engine/Assets/AssetManager.hpp>
#include <Engine/Assets/AssetRootSet.hpp>
#include <Engine/Assets/AsyncAssetLoader.hpp>
#include <Engine/Assets/ContentRegistry.hpp>
#include <Engine/Assets/MaterialAsset.hpp>
#include <Engine/Assets/Mesh/MeshAsset.hpp>
#include <Engine/Assets/Mesh/StaticMeshAsset.hpp>
#include <Engine/Assets/Skybox/SkyboxAsset.hpp>
#include <Engine/Assets/TextureAsset.hpp>
#include <Engine/Runtime/ResourceRegistry.hpp>
#include <Engine/Runtime/Services/Material/MaterialService.hpp>
#include <Engine/Runtime/Services/Mesh/MeshService.hpp>
#include <Engine/Runtime/Services/Shader/ShaderService.hpp>
#include <Engine/Runtime/Services/Texture/TextureService.hpp>

#include <Common/Content/AssetGuid.hpp>
#include <Engine/Core/ModuleHooks.hpp>
#include <Engine/Core/Scene.hpp>
#include <Engine/Geometry/MeshLOD.hpp>
#include <Engine/Graphic/GeometryPool.hpp>
#include <Engine/Graphic/GeometryPoolSpan.hpp>

#include <algorithm>
#include <array>
#include <format>
#include <string>
#include <vector>
#include <Engine/Runtime/Services/Skybox/SkyboxService.hpp>
#include <Engine/ECS/InstancedStaticMeshComponent.hpp>
#include <Engine/ECS/SkinnedMeshComponent.hpp>
#include <Engine/ECS/StaticMeshComponent.hpp>

namespace Desert::Runtime
{
    namespace
    {
        // ONE ACCESSOR PER SERVICE IN THIS FILE, and the suite counts them. Two functions here need the
        // mesh service (register, and register-then-build), and two spellings of "reach the mesh service"
        // in the one file that is allowed to reach it is the first step back towards two implementations.
        MeshService* Meshes()
        {
            return ResourceRegistry::GetMeshService();
        }

        // The same rule for materials: registration and the scene-open wait both reach it through here.
        MaterialService* Materials()
        {
            return ResourceRegistry::GetMaterialService();
        }

        // And for textures: registration and the closure's batch read.
        TextureService* Textures()
        {
            return ResourceRegistry::GetTextureService();
        }
    } // namespace

    void EnsureMaterialRegistered( const Assets::Asset<Assets::MaterialAsset>& material )
    {
        auto* service = Materials();
        if ( !service || !material || service->HasAsset( material->GetMetadata().Handle ) )
            return;

        // REGISTERED UNREAD (AL1-5b). The service keys a material by its external id, and a file-backed
        // `.demat` adopts that id from its header GUID when the shell is constructed (SurfaceMaterialAsset's
        // constructor), so no payload is needed to key it. The read happens on a worker: at scene open
        // through AwaitSceneMaterials, otherwise on the first Get.
        if ( const auto registered = service->RegisterAsset( material ); !registered )
        {
            LOG_ERROR( "[Materials] Material '{}' could not be registered: {}",
                       material->GetMetadata().Filepath.string(), registered.GetError() );
        }
    }

    Common::ResultStr<std::shared_ptr<Graphic::Shader>>
    MaterialTemplateProgramOf( const Assets::AssetHandle& material )
    {
        using Program = std::shared_ptr<Graphic::Shader>;
        auto* service = Materials();
        if ( service == nullptr )
            return Common::MakeError<Program>( "there is no material service to walk the parent chain" );
        auto* shaders = ResourceRegistry::GetShaderService();
        if ( shaders == nullptr )
            return Common::MakeError<Program>( "there is no shader service to ask the template's program" );
        const auto templ = service->ShaderHandleOf( material );
        if ( templ.Shader.IsNull() || templ.CompileName.empty() )
            return Common::MakeError<Program>(
                 "its parent chain reaches no template (a parent missing, unreadable "
                 "or naming no loaded shader)" );
        return shaders->GetByNameOwnedBy( templ.CompileName, templ.Shader );
    }

    Common::ResultStr<Graphic::MaterialOverrides> MaterialOverridesOf( const Assets::AssetHandle& material )
    {
        auto* service = Materials();
        if ( service == nullptr )
            return Common::MakeError<Graphic::MaterialOverrides>( "there is no material service to resolve it" );
        Graphic::MaterialOverrides slots;
        if ( !service->ResolveOverrides( material, slots ) )
            return Common::MakeError<Graphic::MaterialOverrides>( "it resolves to no registered material" );
        return Common::MakeSuccess( std::move( slots ) );
    }

    void EnsureMeshRegistered( const Assets::Asset<Assets::MeshAsset>& mesh, Assets::AssetManager& registry )
    {
        auto* service = Meshes();
        if ( !service || !mesh || service->HasAsset( mesh->GetMetadata().Handle ) )
            return;

        if ( const auto registered = service->RegisterAsset( mesh, registry.weak_from_this() ); !registered )
        {
            LOG_ERROR( "[Mesh] '{}' could not be registered: {}", mesh->GetMetadata().Filepath.string(),
                       registered.GetError() );
        }
    }

    void RequestMeshRead( const Assets::Asset<Assets::MeshAsset>& mesh, Assets::AssetManager& registry )
    {
        EnsureMeshRegistered( mesh, registry );
        // Get answers pending for a cold mesh and starts its worker read; nothing is parsed on this thread.
        if ( auto* service = Meshes(); service != nullptr && mesh )
            (void)service->Get( mesh->GetMetadata().Handle );
    }

    bool DiscoverMesh( const Assets::AssetHandle& handle )
    {
        const auto* service = Meshes();
        return service != nullptr && service->Discover( handle );
    }

    std::vector<Assets::ContentRegistry::ClosureRow> SceneDependencies( const Core::Scene& owner )
    {
        using Common::Content::ContentKind;
        using Common::Content::KindName;
        const auto&                                      scene = owner.GetRegistry();
        std::vector<Assets::ContentRegistry::ClosureRow> roots;
        const auto note = [&roots]( const Assets::AssetHandle& handle, ContentKind kind )
        {
            if ( handle != 0 )
                roots.push_back( { handle, std::string( KindName( kind ) ) } );
        };
        const auto slots = [&note]( const std::vector<Assets::AssetHandle>& materials )
        {
            for ( const auto& material : materials )
                note( material, ContentKind::Material );
        };
        scene.view<const ECS::StaticMeshComponent>().each(
             [&]( const ECS::StaticMeshComponent& mesh )
             {
                 note( mesh.GetMeshHandle(), ContentKind::StaticMesh );
                 slots( mesh.GetMaterialSlots() );
             } );
        scene.view<const ECS::SkinnedMeshComponent>().each(
             [&]( const ECS::SkinnedMeshComponent& mesh )
             {
                 note( mesh.GetMeshHandle(), ContentKind::SkinnedMesh );
                 slots( mesh.GetMaterialSlots() );
             } );
        scene.view<const ECS::InstancedStaticMeshComponent>().each(
             [&]( const ECS::InstancedStaticMeshComponent& mesh )
             {
                 note( mesh.GetMeshHandle(), ContentKind::StaticMesh );
                 slots( mesh.GetMaterialSlots() );
             } );
        scene.view<const ECS::VolumetricCloudComponent>().each(
             [&note]( const ECS::VolumetricCloudComponent& cloud )
             { note( cloud.Data.Material, ContentKind::Material ); } );
        std::vector<Assets::ContentRegistry::ClosureRow> closure = Assets::ContentRegistry::Closure( roots );

        // THE FEATURE MODULES' ASSETS ARE THE SCENE'S TOO (MEM-BUDGET4 D5): the roots each module marks for its
        // components (ModuleHooks AssetRoots, the walk Core/SceneAssetRoots.cpp makes for eviction) - a
        // landscape's paint layers, whose rows name the grass types they grow, whose rows name the varieties'
        // meshes and materials. Their closure joins the scene's, so those meshes are read on the workers, counted
        // in the geometry reservation and built at open, not read in a frame and given a page of their own. A
        // module root is resolved by its row (ClosureOfGuids states each row's kind); one no row answers for is
        // no file anyone could read and is dropped, as Closure drops such an edge.
        // The walkers take the registry mutable because a view of a missing pool creates it; the scene they
        // walk is the one being opened on this thread, before its first update, so no reader sees that pool
        // appear (ModuleHooks.hpp states the walker's signature; a reader-only signature is the module hooks'
        // to give).
        Assets::AssetRootSet moduleRoots;
        auto&                walked = const_cast<entt::registry&>( scene );
        for ( const Core::AssetRootWalker walk : Core::ModuleHooks().AssetRoots )
            walk( walked, moduleRoots );
        std::vector<std::string> guids;
        for ( const auto& handle : moduleRoots.Handles() )
            if ( const auto guid = Assets::ContentRegistry::GuidForHandle( static_cast<uint64_t>( handle ) ) )
                guids.push_back( Common::Content::AssetGuidToText( *guid ) );
        if ( guids.empty() )
            return closure;
        std::vector<uint64_t> known;
        known.reserve( closure.size() );
        for ( const auto& row : closure )
            known.push_back( static_cast<uint64_t>( row.Handle ) );
        std::sort( known.begin(), known.end() );
        for ( auto& row : Assets::ContentRegistry::ClosureOfGuids( guids ) )
            if ( !std::binary_search( known.begin(), known.end(), static_cast<uint64_t>( row.Handle ) ) )
                closure.push_back( std::move( row ) );
        return closure;
    }

    namespace
    {
        bool IsMeshKind( const std::string& kind )
        {
            using Common::Content::ContentKind;
            using Common::Content::KindName;
            return kind == KindName( ContentKind::StaticMesh ) || kind == KindName( ContentKind::SkinnedMesh );
        }

        // Starts every row's worker read, appending the loader handles to wait on; reads nothing on this thread.
        void StartReads( const std::vector<Assets::ContentRegistry::ClosureRow>& rows,
                         std::vector<Assets::AssetHandle>&                       awaited )
        {
            using Common::Content::ContentKind;
            using Common::Content::KindName;
            auto* meshes    = Meshes();
            auto* materials = Materials();
            auto* textures  = Textures();
            for ( const auto& row : rows )
            {
                if ( IsMeshKind( row.Kind ) && meshes != nullptr )
                    meshes->StartRead( row.Handle, awaited );
                else if ( row.Kind == KindName( ContentKind::Material ) && materials != nullptr )
                    materials->StartRead( row.Handle, awaited );
                else if ( row.Kind == KindName( ContentKind::Texture ) && textures != nullptr )
                    textures->StartRead( row.Handle, awaited );
            }
        }

        // Starts every row's worker read, then waits for each: one batch, no read on this thread.
        std::size_t ReadBatch( const std::vector<Assets::ContentRegistry::ClosureRow>& rows )
        {
            std::vector<Assets::AssetHandle> awaited;
            StartReads( rows, awaited );
            std::sort( awaited.begin(), awaited.end() );
            awaited.erase( std::unique( awaited.begin(), awaited.end() ), awaited.end() );
            for ( const auto& read : awaited )
                Assets::AsyncAssetLoader::Get().AwaitOne( read );
            return awaited.size();
        }

        // THE POOL IS SIZED FOR THE CLOSURE BEFORE ITS FIRST MESH IS BUILT (FIELD-MEM): one reservation of the
        // geometry the read-but-unbuilt meshes will upload (vertices per arena; indices with the static LOD chain
        // - baked levels as cooked, generated ones at their targets - and a virtual-geometry mesh's cluster words,
        // which StaticMesh writes right after its indices in the same span, MEM-BUDGET D13), so the builds that
        // follow add no page. Meshes already built (shared with the scene before) upload nothing and are not
        // counted. Returns the index elements reserved (0: nothing reserved).
        uint64_t ReserveClosureGeometry( const MeshService&                                      meshes,
                                         const std::vector<Assets::ContentRegistry::ClosureRow>& closure )
        {
            std::array<uint64_t, Graphic::kGeometryArenaCount> vertices{};
            uint64_t                                            indices      = 0; // the meshes' index spans
            uint64_t                                            baseIndices  = 0;
            uint64_t                                            chainIndices = 0;
            uint64_t                                            clusterWords = 0;
            std::vector<Assets::AssetHandle>                    seen         = meshes.BuiltHandles();
            std::size_t                                         counted      = 0;
            for ( const auto& row : closure )
            {
                if ( !IsMeshKind( row.Kind ) || std::find( seen.begin(), seen.end(), row.Handle ) != seen.end() )
                    continue;
                seen.push_back( row.Handle );
                const Assets::MeshAsset* asset = meshes.GetAsset( row.Handle );
                if ( asset == nullptr )
                    continue; // its read failed: the build refuses it by name, nothing is uploaded
                // ONE ALLOCATION PER MESH (GeometryPool::RT_Allocate): its vertices, and its indices with its
                // cluster words, each take a span rounded to the pool's granule (GeometryPoolSpan.hpp) - the sum
                // of those spans is what the pool takes, so it is what is reserved.
                const bool                  skinned   = asset->IsSkinned();
                const Graphic::GeometryArena arenaKind = skinned ? Graphic::GeometryArena::Skinned
                                                                 : Graphic::GeometryArena::Static;
                uint64_t                    meshVertices = 0;
                uint64_t                    meshIndices  = 0;
                uint64_t                    meshWords    = 0;
                for ( const Submesh& submesh : asset->GetSubmeshes() )
                {
                    meshVertices += submesh.VertexCount;
                    meshIndices += submesh.IndexCount;
                    baseIndices += submesh.IndexCount;
                    uint64_t chain = 0;
                    if ( !submesh.LodChainCooked )
                        chain = Geometry::AutoLODIndexTarget( submesh.IndexCount, Geometry::UnbakedLODChain() );
                    else
                        for ( const auto& level : submesh.BakedLODs )
                            chain += level.size() * 3;
                    chainIndices += chain;
                    meshIndices += chain;
                    // A skinned level carries its own vertex copies (SkinnedMesh::GetSkinnedLODs): about one per
                    // triangle of the level (a closed surface has half as many vertices as triangles).
                    if ( skinned )
                        meshVertices += chain / 3u;
                }
                // Every submesh's cluster DAG as StaticMesh stages it: its VertexRefs, then its Triangles (a
                // static mesh is a StaticMeshAsset, MeshFactory::CreateStatic).
                if ( !skinned )
                    for ( const Geometry::ClusterDag& dag :
                          static_cast<const Assets::StaticMeshAsset*>( asset )->GetClusterDags() )
                        meshWords += dag.VertexRefs.size() + dag.Triangles.size();
                clusterWords += meshWords;
                vertices[static_cast<std::size_t>( arenaKind )] +=
                     Graphic::GeometryVertexSpan( arenaKind, meshVertices );
                indices += Graphic::GeometryIndexSpan( meshIndices, meshWords );
                ++counted;
            }
            if ( counted == 0 )
                return 0;
            const std::string what = std::format( "{} mesh(es)", counted );
            LOG_INFO( "[GeometryPool] closure of {}: {} index elements = the spans of {} submesh + {} LOD chain + {} "
                      "cluster words",
                      what, indices, baseIndices, chainIndices, clusterWords );
            if ( const auto reserved = Graphic::GeometryPool::Get().RT_Reserve( what, vertices, indices );
                 !reserved.IsSuccess() )
            {
                LOG_ERROR( "[GeometryPool] RT_Reserve for {} refused: {}", what, reserved.GetError() );
                return 0;
            }
            return indices;
        }
    } // namespace

    ClosureResidency AwaitClosure( const std::vector<Assets::ContentRegistry::ClosureRow>& closure )
    {
        using Common::Content::ContentKind;
        using Common::Content::KindName;
        auto*            meshes    = Meshes();
        auto*            materials = Materials();
        ClosureResidency outcome;

        // ALL READS START BEFORE THE FIRST WAIT, so the workers read the closure side by side.
        outcome.Reads = ReadBatch( closure );

        // A MESH WITH NO REGISTRY ROW HAS NO `deps` TO WALK. An imported static mesh lives only in the DDC since
        // AF4h — nothing is ever written at its content path, so no row can describe it — and the materials its
        // envelope names are then known only from the read mesh (the same GUIDs its header states). They and
        // their own closure are the second, and last, batch; for a mesh with a row they are already in the
        // closure and the batch is empty.
        std::vector<Assets::ContentRegistry::ClosureRow> all = closure;
        if ( meshes != nullptr && materials != nullptr )
        {
            std::vector<Assets::ContentRegistry::ClosureRow> roots;
            for ( const auto& row : closure )
                if ( IsMeshKind( row.Kind ) )
                    if ( const auto* asset = meshes->GetAsset( row.Handle ) )
                        for ( const auto& external : asset->GetMaterialHandles() )
                        {
                            const Assets::AssetHandle material = materials->GetAssetHandleByExternal( external );
                            const bool known = std::any_of( all.begin(), all.end(), [&material]( const auto& in )
                                                            { return in.Handle == material; } );
                            if ( material != 0 && !known )
                                roots.push_back( { material, std::string( KindName( ContentKind::Material ) ) } );
                        }
            if ( !roots.empty() )
            {
                const auto more = Assets::ContentRegistry::Closure( roots );
                outcome.Reads += ReadBatch( more );
                all.insert( all.end(), more.begin(), more.end() );
            }
        }
        outcome.Rows = all.size();
        const uint64_t reservedIndices = meshes != nullptr ? ReserveClosureGeometry( *meshes, all ) : 0;

        // A rig arrives with its mesh, so the skinned ones may have become buildable only now.
        if ( meshes != nullptr )
            for ( const auto& row : closure )
                if ( IsMeshKind( row.Kind ) )
                    outcome.DrawableMeshes += meshes->GetNow( row.Handle ) != nullptr ? 1 : 0;
        // The reserve against the use once the closure is built; geometry the reservation missed shows as a
        // "page +load" line before this one.
        if ( reservedIndices != 0 )
        {
            const Graphic::GeometryPoolStats pool     = Graphic::GeometryPool::Get().GetStats();
            constexpr auto                   kStatic  = static_cast<std::size_t>( Graphic::GeometryArena::Static );
            constexpr auto                   kSkinned = static_cast<std::size_t>( Graphic::GeometryArena::Skinned );
            LOG_INFO( "[GeometryPool] closure built: {} index elements reserved, {} of {} used in the pool; "
                      "static vertices {} of {}, skinned vertices {} of {}; {} page(s)",
                      reservedIndices, pool.IndicesUsed, pool.IndexCapacity, pool.VerticesUsed[kStatic],
                      pool.VertexCapacity[kStatic], pool.VerticesUsed[kSkinned], pool.VertexCapacity[kSkinned],
                      pool.Pages );
        }
        return outcome;
    }

    void StartClosureReads( const std::vector<Assets::ContentRegistry::ClosureRow>& closure )
    {
        std::vector<Assets::AssetHandle> awaited; // nobody waits on these: the warmup polls ClosureArriving
        StartReads( closure, awaited );
    }

    std::size_t ClosureArriving( const std::vector<Assets::ContentRegistry::ClosureRow>& closure,
                                 const float                                             screenPixels )
    {
        using Common::Content::ContentKind;
        using Common::Content::KindName;
        auto*       meshes    = Meshes();
        auto*       materials = Materials();
        auto*       textures  = Textures();
        std::size_t arriving  = 0;
        for ( const auto& row : closure )
        {
            if ( IsMeshKind( row.Kind ) && meshes != nullptr )
                // A mesh that failed (or that no row names) never arrives: StateOf tells it from one still coming.
                arriving += meshes->Get( row.Handle ) == nullptr &&
                                      meshes->StateOf( row.Handle ) == MeshService::State::Pending
                                 ? 1
                                 : 0;
            else if ( row.Kind == KindName( ContentKind::Material ) && materials != nullptr )
                arriving += materials->IsPending( row.Handle ) ? 1 : 0;
            else if ( row.Kind == KindName( ContentKind::Texture ) && textures != nullptr )
            {
                (void)textures->Require( row.Handle ); // the first ask starts the read, as a draw's does
                arriving += textures->WarmthFor( row.Handle, screenPixels ) == TextureWarmth::Arriving ? 1 : 0;
            }
        }
        return arriving;
    }

    std::vector<Assets::AssetHandle>
    ClosureTextures( const std::vector<Assets::ContentRegistry::ClosureRow>& closure )
    {
        using Common::Content::ContentKind;
        using Common::Content::KindName;
        std::vector<Assets::AssetHandle> textures;
        for ( const auto& row : closure )
            if ( row.Kind == KindName( ContentKind::Texture ) )
                textures.push_back( row.Handle );
        return textures;
    }

    ClosureResidency AwaitSceneClosure( const Core::Scene& scene )
    {
        return AwaitClosure( SceneDependencies( scene ) );
    }

    ClosureResidency AwaitAssetClosure( const Assets::AssetHandle& handle, Common::Content::ContentKind kind )
    {
        return AwaitClosure( Assets::ContentRegistry::Closure(
             { { handle, std::string( Common::Content::KindName( kind ) ) } } ) );
    }

    void EnsureTextureRegistered( const Assets::AssetManager& registry, uint64_t handle )
    {
        auto* service = Textures();
        if ( !service || handle == 0 )
            return;
        if ( auto texture = registry.FindByHandle<Assets::TextureAsset>( Common::UUID( handle ) ) )
            service->RegisterAsset( texture );
    }

    Assets::Asset<Assets::SkyboxAsset> RequireSkybox( const Assets::AssetHandle& handle )
    {
        auto* service = ResourceRegistry::GetSkyboxService();
        if ( service == nullptr || static_cast<uint64_t>( handle ) == 0 )
            return nullptr;
        // Declares only (AL1-3): the read is on the loader's worker and the scene's ContentGate waits for it.
        return service->Require( handle );
    }

    Assets::AssetHandle SkyboxHandleAtPath( const std::filesystem::path& path )
    {
        const auto row = Assets::ContentRegistry::RowAtPath( Common::Content::ContentKind::Skybox, path );
        return row ? row->Handle : Assets::AssetHandle( 0 );
    }

    MeshReadiness EnsureMeshDrawable( const Assets::Asset<Assets::MeshAsset>& mesh,
                                      Assets::AssetManager&                   registry )
    {
        auto* service = Meshes();
        if ( !service || !mesh )
            return MeshReadiness::NotRegistered;

        EnsureMeshRegistered( mesh, registry );

        const auto handle = mesh->GetMetadata().Handle;
        if ( !service->HasAsset( handle ) )
            return MeshReadiness::NotRegistered;

        // A BUILD, not a probe. Every caller of this function has already decided it needs the geometry
        // now (a thumbnail, an editor command), so it goes through the editor-tool door: read on this
        // thread by AsyncAssetLoader::FlushOne, counted by SyncLoadLedger (plan §2.4(c)).
        const Mesh* built = service->LoadNow( handle );
        return ClassifyMeshReadiness( /*registered=*/true, built != nullptr,
                                      built ? built->GetSubmeshes().size() : 0u );
    }
} // namespace Desert::Runtime

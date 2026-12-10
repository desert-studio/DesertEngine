#include "MaterialService.hpp"
#include <atomic>
#include <Engine/Core/FrameManager.hpp>
#include <Engine/Core/RenderTask.hpp>

#include <Engine/Assets/Mesh/SurfaceMaterialAsset.hpp>
#include <Engine/Assets/RegistryDiscovery.hpp>
#include <Engine/Assets/Shader/ShaderAsset.hpp>
#include <Projects/ProjectContext.hpp>
#include <Engine/Graphic/Materials/DataDrivenMaterial.hpp>
#include <Engine/Graphic/Materials/Properties/Texture2DProperty.hpp>
#include <Engine/Graphic/MaterialPipelineStates.hpp>
#include <Engine/Runtime/ResourceRegistry.hpp>
#include <Engine/Graphic/Renderer.hpp>

#include <Common/Core/Logger.hpp>

#include <algorithm>
#include <shared_mutex>
#include <Engine/Runtime/Services/Image/ImageService.hpp>
#include <Engine/Runtime/Services/Subsurface/SubsurfaceProfileService.hpp>
#include <Engine/Runtime/Services/Texture/TextureService.hpp>
#include <Engine/Runtime/Services/Shader/ShaderService.hpp>

namespace Desert::Runtime
{
    namespace
    {
        // Every `Texture2D` slot the template's manifest declares gets a value on every application: the
        // image the `.demat` names for it, or — for a slot the file does not name, has just stopped naming,
        // whose texture is still being read, or whose handle nobody has — the slot's schema default
        // (`setSlot(name, nullptr)`). THE LOOP IS OVER THE SCHEMA, NOT OVER THE FILE (М9): walking the file
        // visits only the slots it mentions, and this runs again over a LIVE material when the `.demat`
        // changes (AssetHotReload), so a slot the file stopped naming would keep drawing its old texture.
        // One function for every template: a slot a shader adds is bound by name, with no line to add here.
        template <class SetSlot>
        void BindManifestTextures( const Core::Formats::ShaderProgramMeta& meta,
                                   const Assets::SurfaceMaterialAsset& asset, const std::string& shaderName,
                                   SetSlot&& setSlot )
        {
            const auto& data = asset.Data();
            Core::Formats::ForEachMaterialTextureSlot(
                 meta, [&data]( const std::string& name ) { return data.GetTexture( name ); },
                 [&]( const Core::Formats::ShaderParam& param, uint64_t handle )
                 {
                     if ( handle == 0 )
                     {
                         setSlot( param.Name, nullptr ); // an empty slot is an authored decision
                         return;
                     }

                     // ONE ANSWER PER SLOT (CPU-ONE-SYNC step 11). Asked twice (Get, then Require for Pending), an
                     // upload committed between the two on the game thread read as "Pending, then Ready": the slot
                     // kept its default, no waiter was added and the error below was logged for a texture that
                     // exists. The answer also holds the texture alive while its image is resolved.
                     auto*      textures    = ResourceRegistry::GetTextureService();
                     const auto slotTexture = textures->Require( Common::UUID( handle ) );
                     if ( auto* tex = slotTexture.Get() )
                     {
                         if ( auto* image = GetImageService()->Resolve( tex->GetImageHandle() );
                              image != nullptr )
                         {
                             auto* img = dynamic_cast<Graphic::Image2D*>( image );
                             if ( img == nullptr )
                                 LOG_ERROR(
                                      "[Materials] '{0}' binds texture handle {1} in its '{2}' slot, and that "
                                      "texture's image is not a 2D image, so '{3}' samples the slot's "
                                      "schema default instead.",
                                      asset.GetMetadata().Filepath.string(), handle, param.Name, shaderName );
                             setSlot( param.Name, img );
                             return;
                         }
                     }

                     // PENDING IS NOT MISSING (AL1-4): the slot shows its default until the texture lands,
                     // and the texture service rebuilds this material then, bound.
                     setSlot( param.Name, nullptr );
                     if ( slotTexture.IsPending() )
                     {
                         textures->RebuildWhenReady( Common::UUID( handle ), asset.GetMetadata().Handle );
                         return;
                     }

                     // DC §1.4: a `.demat` names its textures by number and by nothing else, so a reference
                     // that stops resolving produces a surface that is merely untextured — nothing in the log
                     // a search can start from. This is the only place that knows the material, the slot and
                     // the number together.
                     LOG_ERROR( "[Materials] '{0}' names texture handle {1} in its '{2}' slot and no texture "
                                "with that handle is registered, so '{3}' samples that slot's schema default "
                                "instead. A texture's handle is HandleForGuid of its .detex header GUID, which "
                                "the slot names, so this means that texture asset is not in the project "
                                "(deleted, or never imported); re-import it or re-assign the slot.",
                                asset.GetMetadata().Filepath.string(), handle, param.Name, shaderName );
                 } );
        }

        // Every Texture2D slot of the schema gets its sampling state on every application, for the same
        // reason BindManifestTextures walks the schema: a .demat that stops stating a clamp must go back to
        // the template's state on hot reload, not keep the clamp.
        void BindManifestSamplers( const Core::Formats::ShaderProgramMeta& meta, const Assets::MaterialData& data,
                                   const Graphic::Material& material )
        {
            for ( const auto& param : meta.Params )
            {
                // An EngineSet sampler is a pass parameter (RDG::PassBindings), not one of the material's own
                // Properties: the material never holds it, so it has no sampler state to take from the asset.
                if ( !param.IsTexture || param.IsCubeTexture || param.IsAssetRef() || param.EngineSet )
                {
                    continue;
                }
                // A schema slot is an authored name (the asset's), so it reaches the executor directly
                // (Material::Get is for engine code naming a parameter).
                if ( auto prop = material.GetMaterialExecutor()->GetTexture2DProperty( param.Name ) )
                    prop->SetSamplerState( data.SlotSampler( param.Name, param.Sampler ) );
            }
        }
    } // namespace

    namespace
    {
    // The row a stated profile occupies in the atlas; 255 (not scattered) when it cannot be read, said once per ask.
    float SubsurfaceProfileRow( const Assets::AssetGuidRef& profile )
    {
        const auto index = ResourceRegistry::GetSubsurfaceProfileService()->IndexFor( profile );
        if ( !index )
            LOG_ERROR( "[MaterialService] {}; the material is drawn unscattered", index.GetError() );
        const float row = index ? static_cast<float>( index.GetValue() )
                                : static_cast<float>( Graphic::SubsurfaceProfileRegistry::kInvalidIndex );
        return row;
    }

    template <class MaterialT> void ApplySubsurfaceProfile( MaterialT& material,
                                                             const std::optional<Assets::AssetGuidRef>& profile )
    {
        if ( !profile.has_value() )
            return;
        const glm::vec4 row( SubsurfaceProfileRow( *profile ) );
        if constexpr ( requires { material.SetParamFromVec4( "", row ); } )
            material.SetParamFromVec4( "SubsurfaceProfileIndex", row );
        else
            material.SetParam( "SubsurfaceProfileIndex", row );
    }
    } // namespace

    void ApplySurfaceAsset( Graphic::DataDrivenMaterial& material, const Assets::SurfaceMaterialAsset& asset )
    {
        // Seed schema defaults, then overlay the asset's persisted parameter values.
        material.ApplyDefaults();

        const auto& data = asset.Data();
        for ( const auto& p : data.Params )
            material.SetParamRaw( p.Name, p.Value );
        // SSS-PROFILE: the material's profile reference becomes the template's SubsurfaceProfileIndex row field (UE
        // GetSubsurfaceProfileId at the base pass). Absent = the template's default, 255 = not scattered.
        ApplySubsurfaceProfile( material, data.SubsurfaceProfile );
        // The template's `Surface { TwoSided }` is the material's DEFAULT (UE: the parent material's TwoSided);
        // the asset states it only to override. The parser publishes it as the default cell's Cull None
        // (DShaderParser: Meta.State = the default cell's state), so every draw path — including the batched
        // static one, whose pipeline is built from the pass shader and not from the template's cells — reaches
        // it through the same CullPermutation.
        const bool templateTwoSided = material.GetSchema().State.Cull == Core::Formats::StateCull::None;
        material.SetTwoSided( data.TwoSided.value_or( templateTwoSided ) );
        // Emissive Lights Scene: off unless the asset states it (MaterialData::EmissiveLightsScene).
        material.SetEmissiveLightsScene( data.EmissiveLightsScene.value_or( false ) );

        // `MaterialData::Textures` holds the sampler slots only since MATL 3 (the cloud material's asset
        // slots have a list of their own), but the SHADER SCHEMA still says what each name is: a `Texture2D`
        // sampler, a `TextureCube` (bound by MaterialSkybox, not here), or a non-texture asset reference a
        // different service consumes. Asking the schema is what lets the miss below be an ERROR, not noise.
        const auto& schema   = material.GetSchema();
        const auto  paramFor = [&schema]( const std::string& name ) -> const Core::Formats::ShaderParam*
        {
            for ( const auto& p : schema.Params )
                if ( p.Name == name )
                    return &p;
            return nullptr;
        };

        BindManifestTextures( schema, asset, material.GetShaderName(),
                              [&material]( const std::string& name, Graphic::Image2D* image )
                              { material.SetTexture( name, image ); } );
        BindManifestSamplers( schema, data, material );

        // The file's side of the same relation: a name the material carries that the shader no longer
        // declares. It cannot be found by the loop above (which only walks names the shader HAS), and it
        // is the one thing that loop can no longer report.
        if ( !schema.Params.empty() )
        {
            for ( const auto& t : data.Textures )
            {
                if ( t.Guid.empty() || paramFor( t.Name ) != nullptr )
                    continue;

                LOG_WARN( "[Materials] '{0}' carries a value for '{1}', which the shader '{2}' does not "
                          "declare. The value is ignored — the slot was renamed or removed from the "
                          "shader since this material was authored.",
                          asset.GetMetadata().Filepath.string(), t.Name, material.GetShaderName() );
            }
        }
    }

    // The material's cells are its template's, by the one rule (Graphic::TemplateCellShader) asked of the
    // registered shaders. CreateSurfaceMaterial builds by it and MaterialService::CellOf answers by it, so "can
    // this draw here" and "what draws here" cannot disagree.
    // @p asset is a BASE material (an instance's cells are its base's); the error names material, template, cell.
    // Whether the material ASSIGNS the height map its template's `Height` line names (Core::Formats::SurfaceHeight):
    // the one condition for the template's `.Parallax` cells (UE: the static permutation of a wired POM node). A
    // material that leaves the slot empty draws the base cells and pays nothing for its template's relief.
    static bool AssignsSurfaceHeight( const Assets::MaterialAsset& asset, const std::string& templateName )
    {
        const auto shader = ResourceRegistry::GetShaderService()->GetByName( templateName );
        if ( shader == nullptr )
            return false;
        const auto& heightLine = shader->GetProgramMeta().Height;
        if ( !heightLine )
            return false;
        const auto* surface = dynamic_cast<const Assets::SurfaceMaterialAsset*>( &asset );
        if ( surface == nullptr )
            return false;
        const std::string& height = heightLine->Texture;
        const auto&        slots  = surface->Data().Textures;
        return std::any_of( slots.begin(), slots.end(),
                            [&]( const auto& t ) { return t.Name == height && !t.Guid.empty(); } );
    }

    static Common::ResultStr<std::string> CellShaderOf( const Assets::MaterialAsset& asset,
                                                        Graphic::MeshVertexPath path, Graphic::MeshPass pass,
                                                        const bool displaced )
    {
        const std::string templateName = asset.GetShaderName();
        // The cells are the template FILE's own: a template whose name another file holds (a project file named
        // like an engine program, refused at registration) draws nothing rather than that file's cells.
        if ( const auto owned =
                  ResourceRegistry::GetShaderService()->GetByNameOwnedBy( templateName, asset.GetShaderHandle() );
             !owned )
            return Common::MakeError<std::string>(
                 std::format( "Material '{}' cannot draw with its template '{}': {}",
                              asset.GetMetadata().Filepath.generic_string(), templateName, owned.GetError() ) );
        auto              cell         = Graphic::TemplateCellShader(
             templateName, path, pass, []( std::string_view name )
             { return ResourceRegistry::GetShaderService()->GetByName( std::string( name ) ) != nullptr; } );
        if ( !cell )
            return Common::MakeError<std::string>( std::format(
                 "Material '{}' uses the template '{}', which has no ({} x {}) cell — a shader without a Surface "
                 "block carries no skinning, instancing or G-buffer stage.",
                 asset.GetMetadata().Filepath.generic_string(), templateName, Graphic::MeshVertexPathName( path ),
                 Graphic::MeshPassName( pass ) ) );
        // Over displaced geometry the base cell: its SurfaceParallaxOcclusion is `return uv;`.
        if ( !displaced && Graphic::MeshCellPath( *cell ) && AssignsSurfaceHeight( asset, templateName ) )
        {
            std::string parallax = Graphic::ParallaxCellOf( *cell );
            if ( ResourceRegistry::GetShaderService()->GetByName( parallax ) == nullptr )
                return Common::MakeError<std::string>( std::format(
                     "Material '{}' assigns the height map of the template '{}', whose parallax cell '{}' is not "
                     "registered (it failed to compile) — the ({} x {}) draw is refused rather than drawn flat.",
                     asset.GetMetadata().Filepath.generic_string(), templateName, parallax,
                     Graphic::MeshVertexPathName( path ), Graphic::MeshPassName( pass ) ) );
            return Common::MakeSuccess( std::move( parallax ) );
        }
        return Common::MakeSuccess( std::move( *cell ) );
    }

    std::shared_ptr<Graphic::DataDrivenMaterial> CreateSurfaceMaterial( const Assets::MaterialAsset* asset,
                                                                        Graphic::MeshVertexPath      path,
                                                                        Graphic::MeshPass            pass,
                                                                        const Core::ShaderVariant&   permutation,
                                                                        const bool                   displaced )
    {
        if ( asset == nullptr )
            return nullptr;

        // ROUTED BY THE TEMPLATE'S HANDLE (its GUID identity), never by its name: the name is display text
        // and renaming a shader must not change which template draws it.
        if ( asset->GetShaderHandle().IsNull() )
        {
            LOG_ERROR( "[Materials] Material '{}' has no resolved surface template (its \"Shader\" GUID is "
                       "missing or names no loaded shader) — it draws nothing; there is no default template.",
                       asset->GetMetadata().Filepath.generic_string() );
            return nullptr;
        }

        // ONE PATH FOR EVERY TEMPLATE. There used to be a branch here: the template declaring `Role
        // StandardSurface` was built as the C++ Lit class and every other one as a DataDrivenMaterial,
        // with two appliers that had to be kept saying the same thing. A material is one template cell's
        // descriptor sets plus a parameter row, whatever the template shades like; the scene's part of the
        // draw is declared by the template's resources (Core::Formats::MaterialLayout::SceneReads), so the
        // C++ class has nothing left to add.
        //
        // THERE IS DELIBERATELY NO DOMAIN CHECK HERE: this function does not know its consumer. A Terrain
        // material is legitimately built by the terrain, the Material Editor and the File Explorer; the
        // refusal lives in MeshRenderer::DrawGenericMeshes, which asks Core::Formats::DrawnByMeshPath().
        const auto cell = CellShaderOf( *asset, path, pass, displaced );
        if ( !cell )
        {
            LOG_WARN( "[Materials] {} The mesh asking for it falls back to the default surface material; assign a "
                      "material whose template has that cell, or give the template a Surface block.",
                      cell.GetError() );
            return nullptr;
        }

        const std::string& shaderName = cell.GetValue();
        if ( !permutation.IsDefault() )
        {
            // A material permutation is a DEFINE set of the cell program; substituted sources are a volume
            // medium's axis and no mesh pass asks for one.
            if ( !permutation.VirtualSources.empty() )
            {
                LOG_ERROR( "[Materials] Material '{}': a permutation of the cell '{}' carries {} substituted "
                           "source(s); a mesh material permutation is a define set only. Refused.",
                           asset->GetMetadata().Filepath.generic_string(), shaderName,
                           permutation.VirtualSources.size() );
                return nullptr;
            }
            ShaderService* shaders  = ResourceRegistry::GetShaderService();
            auto           acquired = shaders->AcquireVariant( shaderName, permutation );
            if ( !acquired )
            {
                if ( shaders->ClaimRefusalReport( shaderName, permutation ) )
                    LOG_ERROR( "[Materials] Material '{}': the permutation ({} define(s)) of the cell '{}' was "
                               "refused; the draw asking for it is refused: {}",
                               asset->GetMetadata().Filepath.generic_string(), permutation.Defines.size(),
                               shaderName, acquired.GetError() );
                return nullptr;
            }
            auto variant = std::make_shared<Graphic::DataDrivenMaterial>( acquired.ExtractValue() );
            if ( const auto* surface = dynamic_cast<const Assets::SurfaceMaterialAsset*>( asset ) )
                ApplySurfaceAsset( *variant, *surface );
            return variant;
        }
        auto material = std::make_shared<Graphic::DataDrivenMaterial>( shaderName );
        // ON LOAD, not at the first draw (AL1-12, UE's PSO precache): every renderer starts this shader's
        // pipeline compile on a worker from its next frame, so it has usually landed before the mesh is seen.
        // The request is for the GENERIC path's pipeline; a mesh-table cell is never drawn there (the mesh
        // system routes it to the batched path by the same MeshCellPath question), so asking for one built a
        // forward pipeline of a G-buffer shader nobody draws with, and validation flagged its unused outputs.
        if ( !Graphic::MeshCellPath( shaderName ) )
            Graphic::MaterialPipelineRequests::Get().Request( shaderName );
        if ( const auto* surface = dynamic_cast<const Assets::SurfaceMaterialAsset*>( asset ) )
            ApplySurfaceAsset( *material, *surface );
        // A mesh-table cell is precached on the path it IS drawn on (GRASS-SETTLE): the G-buffer cells of the
        // static and instanced vertex paths, with the material's cull permutation. Only on the base build: a
        // permutation returned above is a draw-time sibling, and its base was requested when it loaded.
        if ( Graphic::MeshCellPath( shaderName ) )
            for ( const auto cellPath : { Graphic::MeshVertexPath::Static, Graphic::MeshVertexPath::Instanced } )
                if ( const auto gbufferCell =
                          CellShaderOf( *asset, cellPath, Graphic::MeshPass::GBuffer, displaced ) )
                    Graphic::MaterialPipelineRequests::Get().RequestCell( { .Shader   = gbufferCell.GetValue(),
                                                                            .Path     = cellPath,
                                                                            .Pass     = Graphic::MeshPass::GBuffer,
                                                                            .TwoSided = material->IsTwoSided() } );
        return material;
    }

    namespace
    {
        // THE SERVICE'S READER/WRITER LOCK (MAT-CELL-LOAD, CPU-ONE-SYNC R10; UE: an FRWLock around a table that
        // parallel tasks read). The render frame records on the job's workers (OVERLAP-ON-7) and asks for cells
        // there - GetVariant, GetViewVariant, Owns, BuildRevision - while MeshECSSystem builds runtime instances
        // on its own worker and the game thread registers, loads and invalidates. It was one recursive mutex, so
        // every worker's lookup of the steady frame queued behind every other. Now a HIT takes the SHARED lock
        // (the readers of the header's private section insert nothing), and only a MISS takes it EXCLUSIVE,
        // re-checks, then discovers, requests or builds. NO LOCK IS HELD ACROSS A LOAD: a walk that must read a
        // shell now (EnsureLoaded -> FlushOne, whose completion locks the service itself) holds the shell by a
        // strong reference and reads it unlocked. One service per process, so the lock lives here.
        std::shared_mutex& ServiceLock() noexcept
        {
            static std::shared_mutex lock;
            return lock;
        }

        // What THIS thread holds. One public call reaches another on its own thread (GetVariant -> Get, a load
        // completion inside a writer), and std::shared_mutex is not recursive: a nested guard on a thread that
        // already holds the lock takes nothing. A SHARED holder never asks for the exclusive lock, because an
        // upgrade cannot be made in place: the shared sections call only the readers that insert nothing.
        enum class Held : uint8_t
        {
            None,
            Shared,
            Exclusive
        };
        thread_local Held t_Held = Held::None;

        // A graveyard collection is waiting behind the render work in flight (CollectGarbage): one at a time.
        std::atomic<bool>& CollectQueued()
        {
            static std::atomic<bool> queued{ false };
            return queued;
        }

        class ReadGuard
        {
        public:
            ReadGuard() noexcept
            {
                if ( t_Held != Held::None )
                    return;
                ServiceLock().lock_shared();
                t_Held = Held::Shared;
                m_Owns = true;
            }
            ~ReadGuard() noexcept
            {
                if ( !m_Owns )
                    return;
                t_Held = Held::None;
                ServiceLock().unlock_shared();
            }
            ReadGuard( const ReadGuard& )            = delete;
            ReadGuard& operator=( const ReadGuard& ) = delete;

        private:
            bool m_Owns = false;
        };

        // What a writer waits for before it locks (UE: FMaterialUpdateContext flushes the render thread only for
        // a destroy; a registration is ENQUEUE_RENDER_COMMAND, no flush).
        //  - LockOnly: the exclusive lock alone. Every render reader holds the shared lock, so the lock serializes
        //    them; a material the writer retires goes to the graveyard (destroyed frames-in-flight later, behind
        //    the views), so no job in flight loses one it is recording. Register, Invalidate, Release, the pin and
        //    the asset manager's binding.
        //  - JoinRender: joins the whole render queue first - for a writer that DESTROYS materials at once (Clear:
        //    at shutdown there is no next frame to collect a graveyard; ReleaseViewVariants: its owner's ledger
        //    check follows). Joined BEFORE the lock: a join under it would wait for a job that waits for the lock.
        //    And every lookup miss that may BUILD a material (Get, GetVariant): the build creates GPU objects, and
        //    a uniform buffer's creation forgets its key in the view registry, whose fence joins the render task -
        //    under LockOnly that join waits a render worker that waits this lock (RUNTIME-BOOT warm boot hang).
        enum class Fence : uint8_t
        {
            LockOnly,
            JoinRender
        };

        // A thread that already holds the lock exclusively takes nothing; off the game thread the join returns at
        // once.
        class WriteGuard
        {
        public:
            explicit WriteGuard( const Fence fence ) noexcept
            {
                if ( t_Held == Held::Exclusive )
                    return;
                if ( t_Held == Held::Shared )
                {
                    // A reader reached a writer: the upgrade would wait on this thread's own shared hold. Named,
                    // never waited on; the shared sections are written so this does not happen.
                    LOG_ERROR( "[MaterialService] a shared-lock section asked for the exclusive lock; the write "
                               "runs under the shared lock. A reader called a writer - fix the caller." );
                    return;
                }
                if ( fence == Fence::JoinRender )
                    ::Desert::Engine::RenderTask::Get().JoinOnGameThread();
                ServiceLock().lock();
                t_Held = Held::Exclusive;
                m_Owns = true;
            }
            ~WriteGuard() noexcept
            {
                if ( !m_Owns )
                    return;
                t_Held = Held::None;
                ServiceLock().unlock();
            }
            WriteGuard( const WriteGuard& )            = delete;
            WriteGuard& operator=( const WriteGuard& ) = delete;

        private:
            bool m_Owns = false;
        };

        // Every material the service builds is a DataDrivenMaterial (CreateSurfaceMaterial); a sibling that is not
        // one was not built here, and is refused by its cell rather than drawn as the wrong class.
        Graphic::DataDrivenMaterial* AsSurface( Graphic::Material* sibling, const Graphic::MeshVertexPath path,
                                                const Graphic::MeshPass pass )
        {
            auto* surface = dynamic_cast<Graphic::DataDrivenMaterial*>( sibling );
            if ( sibling != nullptr && surface == nullptr )
                LOG_ERROR( "[MaterialService] the ({} x {}) sibling of a service material is not a "
                           "DataDrivenMaterial; refusing it",
                           Graphic::MeshVertexPathName( path ), Graphic::MeshPassName( pass ) );
            return surface;
        }
    } // namespace

    Common::BoolResultStr MaterialService::Register( const std::shared_ptr<Assets::MaterialAsset>& materialAsset )
    {
        const WriteGuard serviceLock( Fence::LockOnly );
        if ( !materialAsset->GetMetadata().IsValid() )
        {
            return Common::MakeError( "Material asset is invalid" );
        }

        auto handle = materialAsset->GetMetadata().Handle;
        if ( const auto refusal = RefuseOnCollision( handle, materialAsset ); !refusal )
            return refusal;

        // Eager build of the (Static x Forward) cell only. The other cells are built on the first draw
        // that asks for them: a scene with no skinned geometry must not pay for a skinned descriptor set
        // per material, a forward scene must not pay for a G-buffer one, and a cell built eagerly for an
        // asset nobody draws that way is a resource with no reader.
        auto material = CreateSurfaceMaterial( materialAsset.get(), Graphic::MeshVertexPath::Static,
                                               Graphic::MeshPass::Forward );

        // The same file re-registering (RefuseOnCollision lets that through deliberately) replaces the
        // cell, so the material this overwrites stops existing. Its address would otherwise stay in the
        // reverse index and be handed to a render pass as a live sibling.
        auto& cell =
             m_Materials[handle][VariantSlot( Graphic::MeshVertexPath::Static, Graphic::MeshPass::Forward )];
        // Parked, not destroyed: the register takes no render fence, so a frame in flight may still be recording
        // with the cell it replaces (Invalidate's rule).
        // The parked pointer keeps its asset in m_Retired: the frame still drawing it asks for its siblings, and
        // the answer is the sibling of the build that replaces it (OriginOf).
        if ( cell )
        {
            m_Retired[cell.get()] = RetiredBuild{ handle, m_DisplacedBuilt.contains( cell.get() ), cell };
            m_BuiltToAsset.erase( cell.get() );
            m_DisplacedBuilt.erase( cell.get() );
            m_Graveyard.Park( std::move( cell ), Engine::FrameManager::GetInstance().GetAbsoluteFrameCount() );
        }
        if ( material )
        {
            m_BuiltToAsset[material.get()] = handle;
            // The ledger row this material opened in its constructor now knows whose it is — see
            // Engine/Graphic/ResourceLedger.hpp. A render system's own materials stay attributed to the
            // renderer; these are the ones a `.demat` can rebuild, i.e. the ones eviction may consider.
            material->ClaimOwnership( Graphic::ResourceOwner::AssetService, handle );
        }
        cell                     = material;
        m_MaterialAssets[handle] = materialAsset; // keep the shell too

        m_ExternalToInternal[materialAsset->GetMaterialUUID()] = handle;
        m_RegistrationSerial.fetch_add( 1, std::memory_order_release );

        return BOOLSUCCESS;
    }

    Common::BoolResultStr
    MaterialService::RegisterAsset( const std::shared_ptr<Assets::MaterialAsset>& materialAsset )
    {
        if ( !materialAsset->GetMetadata().IsValid() )
        {
            return Common::MakeError( "Material asset is invalid" );
        }
        // It inserts into the maps the render workers read, so it locks exclusively (it never locked). It joins no
        // render job: it builds and destroys no material, and a shell it replaces is read only under this lock or
        // through a strong reference (ShellOf), so a lookup miss's rule holds - a streamed-in scene's first use of
        // a material no longer waits for the frame being recorded.
        const WriteGuard serviceLock( Fence::LockOnly );
        const auto       handle = materialAsset->GetMetadata().Handle;
        if ( const auto refusal = RefuseOnCollision( handle, materialAsset ); !refusal )
            return refusal;

        m_MaterialAssets[handle] = materialAsset; // runtime Material built lazily on first Get
        // The mesh->material link resolves by EXTERNAL id, so the map must exist before any build.
        m_ExternalToInternal[materialAsset->GetMaterialUUID()] = handle;
        m_RegistrationSerial.fetch_add( 1, std::memory_order_release );
        return BOOLSUCCESS;
    }

    Common::ResultStr<std::string> MaterialService::DefaultSurfaceTemplate() const
    {
        // The manager is copied under the lock and asked with it released: no other service's lock is taken
        // under this one, so an asset manager that registers a material under its own lock cannot cross it.
        const auto assets = LockAssetManager();
        if ( !assets )
            return Common::MakeError<std::string>(
                 std::string( "no asset manager is bound, so no template declares 'Default Surface' yet" ) );
        const auto handle = Assets::FindDefaultSurfaceTemplate(
             *assets, Project::ProjectContext::DefaultSurfaceTemplate(), Project::ProjectContext::FilePath() );
        if ( !handle )
            return Common::MakeError<std::string>( handle.GetError() );
        const auto shader = assets->FindByHandle<Assets::ShaderAsset>( handle.GetValue() );
        if ( shader == nullptr )
            return Common::MakeError<std::string>( std::string( "the 'Default Surface' template is not loaded" ) );
        std::string templateName = shader->GetMetadata().Filepath.stem().string();
        if ( const auto owned =
                  ResourceRegistry::GetShaderService()->GetByNameOwnedBy( templateName, handle.GetValue() );
             !owned )
            return Common::MakeError<std::string>(
                 std::format( "the 'Default Surface' template cannot draw: {}", owned.GetError() ) );
        return Common::MakeSuccess( std::move( templateName ) );
    }

    Common::ResultStr<std::string> MaterialService::DefaultSurfaceShader( Graphic::MeshVertexPath path,
                                                                          Graphic::MeshPass       pass ) const
    {
        auto templateName = DefaultSurfaceTemplate();
        if ( !templateName )
            return templateName;
        auto shader = Graphic::MeshShaderFor( templateName.GetValue(), path, pass );
        if ( !shader )
            return Common::MakeError<std::string>( std::format(
                 "the default surface template '{}' has no ({} x {}) cell — no mesh shader exists for that pair",
                 templateName.GetValue(), Graphic::MeshVertexPathName( path ), Graphic::MeshPassName( pass ) ) );
        return Common::MakeSuccess( std::move( *shader ) );
    }

    Common::ResultStr<std::string> MaterialService::StandInSurfaceShader( Graphic::MeshVertexPath path,
                                                                          Graphic::MeshPass       pass ) const
    {
        // As DefaultSurfaceTemplate: the manager is asked with this service's lock released.
        const auto assets = LockAssetManager();
        if ( !assets )
            return Common::MakeError<std::string>(
                 std::string( "no asset manager is bound, so no template declares 'Role StandInSurface' yet" ) );
        const auto handle = Assets::FindTemplateByRole( *assets, Common::Content::kStandInSurfaceRole );
        if ( !handle )
            return Common::MakeError<std::string>( handle.GetError() );
        const auto shader = assets->FindByHandle<Assets::ShaderAsset>( handle.GetValue() );
        if ( shader == nullptr )
            return Common::MakeError<std::string>( std::string( "the 'StandInSurface' template is not loaded" ) );
        const std::string templateName = shader->GetMetadata().Filepath.stem().string();
        if ( const auto owned =
                  ResourceRegistry::GetShaderService()->GetByNameOwnedBy( templateName, handle.GetValue() );
             !owned )
            return Common::MakeError<std::string>(
                 std::format( "the 'StandInSurface' template cannot draw: {}", owned.GetError() ) );
        auto              cell         = Graphic::MeshShaderFor( templateName, path, pass );
        if ( !cell )
            return Common::MakeError<std::string>(
                 std::format( "the stand-in surface template '{}' has no ({} x {}) cell", templateName,
                              Graphic::MeshVertexPathName( path ), Graphic::MeshPassName( pass ) ) );
        return Common::MakeSuccess( std::move( *cell ) );
    }

    void MaterialService::PinDefaultSurfaceTemplate( const Common::AssetHandle& handle )
    {
        const WriteGuard serviceLock( Fence::LockOnly );
        m_DefaultSurfacePin = std::make_unique<Assets::AssetRootPin>(
             handle,
             "the engine's Default Surface template: every slotless mesh and every new material draws with it" );
    }

    void MaterialService::BindAssetManager( const std::weak_ptr<Assets::AssetManager>& assets )
    {
        const WriteGuard serviceLock( Fence::LockOnly );
        m_Assets = assets;
        m_RegistrationSerial.fetch_add( 1, std::memory_order_release ); // discovery can answer now
    }

    void MaterialService::StartRead( const Assets::AssetHandle&        handle,
                                     std::vector<Assets::AssetHandle>& awaited ) const
    {
        const WriteGuard serviceLock( Fence::LockOnly );
        if ( handle.IsNull() )
            return;
        // A copy of the pointer, not the iterator: the request below may discover and rehash.
        const auto it = FindOrDiscover( handle );
        if ( it == m_MaterialAssets.end() )
            return;
        const std::shared_ptr<Assets::MaterialAsset> shell = it->second;
        if ( !RequestIfUnread( shell ) )
            awaited.emplace_back( shell->GetMetadata().Handle );
    }

    std::unordered_map<Assets::AssetHandle, std::shared_ptr<Assets::MaterialAsset>>::iterator
    MaterialService::FindOrDiscover( const Assets::AssetHandle& handle ) const
    {
        if ( const auto it = m_MaterialAssets.find( handle ); it != m_MaterialAssets.end() )
            return it;
        if ( handle.IsNull() || m_Assets.expired() )
            return m_MaterialAssets.end();
        if ( m_ReportedMissing.contains( handle ) )
        {
            // A MISSING MATERIAL IS MISSING UNTIL ITS ROW IS WRITTEN, NOT FOR THE SESSION (UE: a soft reference
            // resolves once the asset registry's OnAssetAdded names it). A mesh read before the import wrote its
            // .demat — a re-import, a material saved later — otherwise drew the default surface until restart.
            // One serial compare while nothing was written.
            if ( Assets::ContentRegistry::WriteSerial() != m_MissingSerial )
            {
                const auto written = Assets::ContentRegistry::WrittenSince( Common::Content::ContentKind::Material,
                                                                            m_MissingSerial );
                m_MissingSerial    = written.Serial;
                for ( const auto& row : written.Rows )
                    m_ReportedMissing.erase( row.Handle );
            }
            if ( m_ReportedMissing.contains( handle ) )
                return m_MaterialAssets.end();
        }

        auto created = Assets::CreateFromRegistryRow<Assets::SurfaceMaterialAsset>(
             m_Assets, handle, Common::Content::ContentKind::Material );
        if ( !created )
        {
            m_ReportedMissing.insert( handle );
            LOG_ERROR( "[MaterialService] {}", created.GetError() );
            return m_MaterialAssets.end();
        }
        // The external id IS the handle for every file-backed material (SurfaceMaterialAsset adopts both
        // from the header GUID in its constructor), so the mesh->material link needs no load to resolve.
        const auto& asset                              = created.GetValue();
        m_ExternalToInternal[asset->GetMaterialUUID()] = handle;
        m_RegistrationSerial.fetch_add( 1, std::memory_order_release );
        return m_MaterialAssets.emplace( handle, asset ).first;
    }

    bool MaterialService::RequestIfUnread( const std::shared_ptr<Assets::MaterialAsset>& asset ) const
    {
        const WriteGuard serviceLock( Fence::LockOnly );
        // Ready means read AND completed: the completion below publishes it (SurfaceMaterialAsset::
        // ResolveDependencies, under this lock), never the worker's read, so EnsureLoaded asks the same question.
        if ( asset->IsReadyForUse() )
            return true;
        const auto handle = asset->GetMetadata().Handle;
        if ( m_Requests.contains( handle ) )
            return false;
        // BROKEN (its last read was refused, AssetBase::IsBroken): not read again per frame. The slot draws the
        // engine's Default Surface (MeshECSSystem::DefaultInstance); the completion below named the file once.
        // A hot reload (Load) is what asks the file again.
        if ( asset->IsBroken() )
            return false;
        // BOTH DELEGATES (T2.3). The completion bumps the invalidation version, so every cached instance
        // set that drew nothing for this material asks again on its next tick.
        m_Requests[handle] = Assets::AsyncAssetLoader::Get().Request(
             asset,
             [this, handle]( const Assets::Asset<Assets::AssetBase>& loaded, const Assets::LoadOutcome outcome,
                             const std::string& error )
             {
                 const WriteGuard serviceLock( Fence::LockOnly );
                 m_Requests.erase( handle );
                 if ( outcome != Assets::LoadOutcome::Loaded )
                 {
                     LOG_ERROR( "[MaterialService] '{}' is BROKEN: {} — every mesh slot naming it draws the "
                                "engine's Default Surface material (a particle renderer row its path's engine "
                                "default cell) until the file is fixed and reloaded.",
                                loaded->GetMetadata().Filepath.string(), error );
                     ++m_InvalidationVersion; // the slots waiting on it build their default instance now
                     return;
                 }
                 // The shader is resolved by name through the manager, which a worker may not touch.
                 // That resolve is also what makes it ready (SurfaceMaterialAsset::ResolveDependencies).
                 if ( const auto manager = m_Assets.lock() )
                     loaded->ResolveDependencies( *manager );
                 else
                     LOG_ERROR( "[MaterialService] '{}' was read after its asset manager closed; it stays unready",
                                loaded->GetMetadata().Filepath.string() );
                 ++m_InvalidationVersion;
             },
             [this, handle]
             {
                 const WriteGuard serviceLock( Fence::LockOnly );
                 m_Requests.erase( handle );
             } );
        return false;
    }

    Common::BoolResultStr
    MaterialService::EnsureLoaded( const std::shared_ptr<Assets::MaterialAsset>& asset ) const
    {
        if ( !asset )
            return Common::MakeError<bool>( "MaterialService: a null material shell cannot be loaded" );
        if ( asset->IsReadyForUse() )
            return BOOLSUCCESS;

        // ONE LOADING PATH (AL1-4, plan §2.4(c)). The walks that need the data NOW (CreateRuntimeInstance,
        // ResolveOverrides, ShaderHandleOf, the editor) go through the same request Get() starts, finished on
        // this thread by FlushOne: no second read of a file a worker is already reading, the shader resolved
        // by the one completion, and SyncLoadLedger counting it as the synchronous load it is.
        // A broken record answers its recorded failure; its completion already logged it by path.
        if ( const auto& failure = asset->LoadFailure() )
            return Common::MakeFormattedError<bool>( "material '{}' is broken: {}",
                                                     asset->GetMetadata().Filepath.string(), *failure );

        // NO LOCK ACROSS A LOAD (R10): FlushOne reads the file on this thread and runs the read's completion,
        // which locks the service. A caller holding the lock would wait on itself (shared) or stall every render
        // worker behind a file read (exclusive), so that read is refused as a value instead.
        if ( t_Held != Held::None )
            return Common::MakeFormattedError<bool>(
                 "material '{}' is not read: the material service lock is held by the caller",
                 asset->GetMetadata().Filepath.string() );

        const auto handle = asset->GetMetadata().Handle;
        if ( !RequestIfUnread( asset ) )
            Assets::AsyncAssetLoader::Get().FlushOne( handle );

        if ( const auto& failure = asset->LoadFailure() )
            return Common::MakeFormattedError<bool>( "material '{}' is broken: {}",
                                                     asset->GetMetadata().Filepath.string(), *failure );

        if ( !asset->IsReadyForUse() )
        {
            // Loudly, and then the caller decides. A material that cannot be read is a surface that will
            // draw with the shader's own defaults, and the ONLY place that knows which file it was is here.
            LOG_ERROR( "[MaterialService] '{}' could not be read. Anything drawn with it falls back to the "
                       "shader's default parameters.",
                       asset->GetMetadata().Filepath.string() );
            return Common::MakeFormattedError<bool>( "material '{}' could not be read",
                                                     asset->GetMetadata().Filepath.string() );
        }

        return BOOLSUCCESS;
    }

    Common::BoolResultStr
    MaterialService::RefuseOnCollision( const Assets::AssetHandle&                    handle,
                                        const std::shared_ptr<Assets::MaterialAsset>& incoming ) const
    {
        const auto it = m_MaterialAssets.find( handle );
        if ( it == m_MaterialAssets.end() || !it->second )
            return BOOLSUCCESS;

        const auto& held = it->second->GetMetadata().Filepath;
        const auto& want = incoming->GetMetadata().Filepath;
        if ( !IsMaterialIdentityCollision( held, want ) )
            return BOOLSUCCESS; // the same file re-registering: rebuild, as before

        // BOTH files, and the id, because the message has to be actionable without a debugger: the fix is
        // to give one of the two `.demat` files a new header GUID and re-point the scenes that name it.
        // The FIRST registration keeps the identity — refusing is what makes the outcome deterministic
        // rather than a property of the order the asset scan happened to run in.
        LOG_ERROR( "[MaterialService] Two materials claim handle {}: '{}' already holds it, so '{}' was "
                   "REFUSED and will not resolve. A `.demat`'s handle is its header GUID folded "
                   "(HandleForGuid), so a shared one makes a mesh slot, an Edit button and a double-click "
                   "open whichever of the two registered first. Give one of them a new header GUID and "
                   "re-point every scene that names it.",
                   static_cast<uint64_t>( handle ), held.generic_string(), want.generic_string() );

        return Common::MakeFormattedError<bool>( "material handle {} is already held by '{}'; '{}' was refused",
                                                 static_cast<uint64_t>( handle ), held.generic_string(),
                                                 want.generic_string() );
    }

    bool MaterialService::IsKnownMissing( const Assets::AssetHandle& handle ) const
    {
        if ( handle.IsNull() || m_Assets.expired() )
            return true;
        return m_ReportedMissing.contains( handle ) && Assets::ContentRegistry::WriteSerial() == m_MissingSerial;
    }

    Assets::AssetHandle MaterialService::FindHandleByExternal( const Common::UUID& uuid ) const
    {
        if ( const auto it = m_ExternalToInternal.find( uuid ); it != m_ExternalToInternal.end() )
            return it->second;
        // The identity fallback of GetAssetHandleByExternal, without its discovery.
        const Assets::AssetHandle asHandle{ uuid };
        if ( m_Materials.contains( asHandle ) || m_MaterialAssets.contains( asHandle ) )
            return asHandle;
        return Common::UUID::Null();
    }

    MaterialService::CellLookup MaterialService::FindCell( const Assets::AssetHandle&    handle,
                                                           const Graphic::MeshVertexPath path,
                                                           const Graphic::MeshPass       pass,
                                                           const bool                    displaced ) const
    {
        // Get's walk, step for step, answering only what it can answer without inserting.
        Assets::AssetHandle current = handle;
        for ( int depth = 0; depth < 8; ++depth )
        {
            const auto ait = m_MaterialAssets.find( current );
            if ( ait == m_MaterialAssets.end() )
            {
                if ( !IsKnownMissing( current ) )
                    return CellLookup{}; // a discovery may find its row
                break;
            }
            const auto& shell = ait->second;
            if ( !shell->IsReadyForUse() )
            {
                // RequestIfUnread starts nothing for a read in flight or a broken shell: Pending/broken is null.
                const bool settled = m_Requests.contains( shell->GetMetadata().Handle ) || shell->IsBroken();
                return CellLookup{ nullptr, settled };
            }
            const auto* surf = dynamic_cast<const Assets::SurfaceMaterialAsset*>( shell.get() );
            const auto  parentId =
                 ( surf != nullptr ) ? surf->Data().InstanceParentId() : std::optional<Common::UUID>{};
            if ( !parentId.has_value() )
                break;
            const auto parent = FindHandleByExternal( *parentId );
            if ( parent.IsNull() )
                return CellLookup{ nullptr, IsKnownMissing( Assets::AssetHandle{ *parentId } ) };
            if ( parent == current )
                return CellLookup{ nullptr, true };
            current = parent;
        }
        if ( const auto it = m_Materials.find( current ); it != m_Materials.end() )
            if ( const auto& cell = it->second[VariantSlot( path, pass, displaced )] )
                return CellLookup{ cell.get(), true };
        return CellLookup{}; // a cell to build, or one its template refuses: the exclusive path decides
    }

    std::shared_ptr<Assets::MaterialAsset> MaterialService::ShellOf( const Assets::AssetHandle& handle ) const
    {
        {
            const ReadGuard read;
            if ( const auto it = m_MaterialAssets.find( handle ); it != m_MaterialAssets.end() )
                return it->second;
            if ( IsKnownMissing( handle ) )
                return nullptr;
        }
        const WriteGuard write( Fence::JoinRender );
        const auto       it = FindOrDiscover( handle );
        if ( it == m_MaterialAssets.end() )
            return nullptr;
        return it->second;
    }

    Graphic::Material* MaterialService::Get( const Assets::AssetHandle& handle, Graphic::MeshVertexPath path,
                                             Graphic::MeshPass pass, const bool displaced ) const
    {
        // THE STEADY FRAME ONLY READS (R10): the shared lock answers every built cell, every read in flight and
        // every known-missing handle. Only a miss re-walks below under the exclusive lock, which may discover a
        // shell, start its read or build the cell - and re-checks first, since another thread may have.
        {
            const ReadGuard read;
            if ( const auto found = FindCell( handle, path, pass, displaced ); found.Material || found.Settled )
                return found.Material;
        }
        const WriteGuard serviceLock( Fence::JoinRender );
        // Material-instance assets resolve through the parent chain to the BASE material: an
        // instance never builds a runtime Material of its own (its overrides live on the
        // per-entity MaterialInstance, see CreateRuntimeInstance). Depth-capped cycle guard.
        Assets::AssetHandle current = handle;
        for ( int depth = 0; depth < 8; ++depth )
        {
            if ( auto ait = FindOrDiscover( current ); ait != m_MaterialAssets.end() )
            {
                // The chain is read out of the asset's DATA, so the asset has to have some. A released
                // shell answers IsInstance() with false and the walk stops at the instance instead of
                // resolving to its parent -- the surface then draws with the instance's own (empty)
                // material rather than the base it overrides. NOT READ HERE (AL1-4): Get runs in a frame,
                // so an unread shell starts its read and answers Pending (nullptr) until it lands.
                if ( !RequestIfUnread( ait->second ) )
                    return nullptr; // VariantMiss::Pending (read in m_Requests), or Refused by the read's BROKEN
                                    // line
                auto*      surf = dynamic_cast<Assets::SurfaceMaterialAsset*>( ait->second.get() );
                const auto parentId =
                     ( surf != nullptr ) ? surf->Data().InstanceParentId() : std::optional<Common::UUID>{};
                if ( parentId.has_value() )
                {
                    const auto parent = GetAssetHandleByExternal( *parentId );
                    if ( parent.IsNull() || parent == current )
                        return nullptr; // VariantMiss::Refused: the parent chain is broken (MissOf names it)
                    current = parent;
                    continue;
                }
            }
            break;
        }

        const size_t slot = VariantSlot( path, pass, displaced );
        if ( auto it = m_Materials.find( current ); it != m_Materials.end() && it->second[slot] )
            return it->second[slot].get();

        // Lazy build: a shell is registered but this CELL's runtime material (with its bound textures)
        // isn't built yet. Every cell builds from the same asset, so the surface is the same by
        // construction rather than by anyone remembering to copy it across.
        if ( auto ait = FindOrDiscover( current ); ait != m_MaterialAssets.end() )
        {
            // THE LINE THE ROUND TRIP WAS MISSING. Building from a released shell produces a material with
            // the shader's default parameters and no textures -- a white surface where a green one was,
            // with nothing in the log. See MaterialService::EnsureLoaded.
            if ( !RequestIfUnread( ait->second ) )
                return nullptr; // VariantMiss::Pending (read in m_Requests), or Refused by the read's BROKEN line

            auto material = CreateSurfaceMaterial( ait->second.get(), path, pass, {}, displaced );
            if ( !material )
                return nullptr; // VariantMiss::Refused: CreateSurfaceMaterial named the material and the cell
            auto* raw           = material.get();
            m_BuiltToAsset[raw] = current;
            if ( displaced )
                m_DisplacedBuilt.insert( raw );
            raw->ClaimOwnership( Graphic::ResourceOwner::AssetService, current );
            m_Materials[current][slot] = std::move( material );
            return raw;
        }
        return nullptr; // VariantMiss::Refused: FindOrDiscover named the handle the registry has no row for
    }

    Graphic::DataDrivenMaterial* MaterialService::GetVariant( const Graphic::Material* built,
                                                              Graphic::MeshVertexPath  path,
                                                              Graphic::MeshPass        pass ) const
    {
        if ( !built )
            return nullptr; // VariantMiss::NotOwned: no material at all

        // Both axes come from the caller, because both are the caller's: a render pass owns the pass, and
        // the renderer owns whether this draw is instanced. What is NOT the caller's is the asset, and
        // that is the one thing this function supplies — the sibling is the same `.demat`, so it carries
        // the same parameters and the same textures by construction.
        //
        // The render workers ask this per draw: a built sibling is answered under the shared lock (R10).
        //
        // A pointer Invalidate / Register retired answers from its asset's CURRENT build (OriginOf): the frame
        // still drawing it gets the cell of the same `.demat` with the textures that just landed.
        {
            const ReadGuard read;
            const auto      origin = OriginOf( built );
            if ( !origin.Known )
                return nullptr; // VariantMiss::NotOwned: a renderer's own dedicated material has no `.demat`
            if ( origin.Retired && !m_MaterialAssets.contains( origin.Asset ) )
                return nullptr; // VariantMiss::Retired: its asset was released, there is no next build
            if ( const auto found = FindCell( origin.Asset, path, pass, origin.Displaced );
                 found.Material || found.Settled )
                return AsSurface( found.Material, path, pass ); // a settled null: MissOf tells which
        }
        const WriteGuard write( Fence::JoinRender );
        const auto       origin = OriginOf( built );
        if ( !origin.Known )
            return nullptr; // VariantMiss::NotOwned: the parked object was collected between the two locks
        if ( origin.Retired && !m_MaterialAssets.contains( origin.Asset ) )
            return nullptr; // VariantMiss::Retired: released between the two locks; never rediscovered from here
        return AsSurface( Get( origin.Asset, path, pass, origin.Displaced ), path, pass );
    }

    MaterialService::BuiltOrigin MaterialService::OriginOf( const Graphic::Material* built ) const
    {
        if ( built == nullptr )
            return BuiltOrigin{};
        if ( const auto it = m_BuiltToAsset.find( built ); it != m_BuiltToAsset.end() )
            return BuiltOrigin{ it->second, m_DisplacedBuilt.contains( built ), false, true };
        // A row whose material is already gone is not an answer: its address may belong to anything now.
        if ( const auto it = m_Retired.find( built ); it != m_Retired.end() && !it->second.Alive.expired() )
            return BuiltOrigin{ it->second.Asset, it->second.Displaced, true, true };
        return BuiltOrigin{};
    }

    const char* MaterialService::VariantMissName( const VariantMiss miss ) noexcept
    {
        switch ( miss )
        {
            case VariantMiss::None:
                return "None";
            case VariantMiss::Pending:
                return "Pending";
            case VariantMiss::Retired:
                return "Retired";
            case VariantMiss::NotOwned:
                return "NotOwned";
            case VariantMiss::Refused:
                return "Refused";
        }
        return "Unknown";
    }

    MaterialService::VariantMiss MaterialService::MissOf( const BuiltOrigin& origin, Graphic::MeshVertexPath path,
                                                          Graphic::MeshPass pass ) const
    {
        if ( !origin.Known )
            return VariantMiss::NotOwned;
        // Get's walk, step for step, under the caller's exclusive lock: the first link that stops it is the
        // reason.
        Assets::AssetHandle current = origin.Asset;
        for ( int depth = 0; depth < 8; ++depth )
        {
            if ( m_Requests.contains( current ) )
                return VariantMiss::Pending;
            const auto ait = m_MaterialAssets.find( current );
            if ( ait == m_MaterialAssets.end() )
            {
                if ( origin.Retired && current == origin.Asset )
                    return VariantMiss::Retired;
                if ( IsKnownMissing( current ) )
                    return VariantMiss::Refused; // FindOrDiscover named the handle the registry has no row for
                LOG_ERROR( "[Materials] '{}' ({} x {}): the material asset is not registered and no registry row "
                           "was read for it, so the cell has no material.",
                           static_cast<uint64_t>( current ), Graphic::MeshVertexPathName( path ),
                           Graphic::MeshPassName( pass ) );
                return VariantMiss::Refused;
            }
            const auto& shell = ait->second;
            const auto  name  = shell->GetMetadata().Filepath.generic_string();
            if ( shell->IsBroken() )
                return VariantMiss::Refused; // the read's completion named it BROKEN
            if ( !shell->IsReadyForUse() )
            {
                LOG_ERROR( "[Materials] '{}' ({} x {}): the material is unread and no read of it is in flight, so "
                           "the cell has no material.",
                           name, Graphic::MeshVertexPathName( path ), Graphic::MeshPassName( pass ) );
                return VariantMiss::Refused;
            }
            const auto* surf = dynamic_cast<const Assets::SurfaceMaterialAsset*>( shell.get() );
            const auto  parentId =
                 ( surf != nullptr ) ? surf->Data().InstanceParentId() : std::optional<Common::UUID>{};
            if ( !parentId.has_value() )
                break;
            const auto parent = FindHandleByExternal( *parentId );
            if ( parent.IsNull() )
            {
                if ( IsKnownMissing( Assets::AssetHandle{ *parentId } ) )
                    return VariantMiss::Refused; // FindOrDiscover named the parent the registry has no row for
                LOG_ERROR( "[Materials] '{}' ({} x {}): its instance parent {} is not registered, so the cell has "
                           "no material.",
                           name, Graphic::MeshVertexPathName( path ), Graphic::MeshPassName( pass ),
                           static_cast<uint64_t>( Assets::AssetHandle{ *parentId } ) );
                return VariantMiss::Refused;
            }
            if ( parent == current )
            {
                LOG_ERROR( "[Materials] '{}' ({} x {}): the material names itself as its instance parent, so the "
                           "cell has no material.",
                           name, Graphic::MeshVertexPathName( path ), Graphic::MeshPassName( pass ) );
                return VariantMiss::Refused;
            }
            current = parent;
        }
        // Every link resolved: the cell itself was refused, and CreateSurfaceMaterial (or AsSurface) named it.
        return VariantMiss::Refused;
    }

    Graphic::DataDrivenMaterial* MaterialService::GetViewVariant( const Graphic::Material* built,
                                                                  Graphic::MeshVertexPath  path,
                                                                  Graphic::MeshPass pass, uint32_t view,
                                                                  const void* owner ) const
    {
        return SiblingOf( built, path, pass, view, Core::ShaderVariant{}, owner );
    }

    Graphic::DataDrivenMaterial* MaterialService::GetViewVariant( const Graphic::Material* built,
                                                                  Graphic::MeshVertexPath  path,
                                                                  Graphic::MeshPass pass, uint32_t view,
                                                                  const Core::ShaderVariant& permutation,
                                                                  const void*                owner ) const
    {
        return SiblingOf( built, path, pass, view, permutation, owner );
    }

    MaterialService::ViewVariantAnswer MaterialService::ResolveViewVariant( const Graphic::Material* built,
                                                                            Graphic::MeshVertexPath  path,
                                                                            Graphic::MeshPass        pass,
                                                                            uint32_t                 view ) const
    {
        // The steady frame reads (R10): a built copy is answered under the shared lock.
        {
            const ReadGuard read;
            if ( auto* copy = FindSibling( built, path, pass, view, Core::ShaderVariant{}, nullptr ) )
                return ViewVariantAnswer{ copy, VariantMiss::None };
        }
        // A miss decides under ONE exclusive hold: the read SiblingOf starts completes on a worker under this same
        // lock, so "pending" cannot turn into "loaded" between the lookup and the answer.
        const WriteGuard serviceLock( Fence::LockOnly );
        if ( auto* copy = SiblingOf( built, path, pass, view, Core::ShaderVariant{}, nullptr ) )
            return ViewVariantAnswer{ copy, VariantMiss::None };
        return ViewVariantAnswer{ nullptr, MissOf( OriginOf( built ), path, pass ) };
    }

    void MaterialService::ReleaseViewVariants( const void* owner )
    {
        // The full fence, and destroyed at once: the owner (a view's MeshRenderer, on its destruction) checks its
        // ledger right after, and the copies hold that view's buffers - a graveyard keeps them past it.
        const WriteGuard serviceLock( Fence::JoinRender );
        if ( owner == nullptr )
            return;
        for ( auto& [handle, views] : m_ViewMaterials )
            std::erase_if( views, [owner]( const ViewVariant& v ) { return v.Owner == owner; } );
    }

    Graphic::DataDrivenMaterial* MaterialService::GetVariant( const Graphic::Material* built,
                                                              Graphic::MeshVertexPath path, Graphic::MeshPass pass,
                                                              const Core::ShaderVariant& permutation ) const
    {
        if ( permutation.IsDefault() )
            return GetVariant( built, path, pass );
        return SiblingOf( built, path, pass, kEveryView, permutation );
    }

    Graphic::DataDrivenMaterial* MaterialService::SiblingOf( const Graphic::Material* built,
                                                             Graphic::MeshVertexPath path, Graphic::MeshPass pass,
                                                             uint32_t                   view,
                                                             const Core::ShaderVariant& permutation,
                                                             const void*                asker ) const
    {
        // A copy built before is answered under the shared lock (R10); building one is the exclusive path.
        {
            const ReadGuard read;
            if ( auto* copy = FindSibling( built, path, pass, view, permutation, asker ) )
                return copy;
        }
        const WriteGuard serviceLock( Fence::JoinRender );
        // The sibling first: it resolves the asset (instance chain, unread shell, cell refusal) once, and a
        // view variant exists only where the plain one does.
        const auto* sibling = GetVariant( built, path, pass );
        if ( sibling == nullptr )
            return nullptr; // GetVariant's miss: NotOwned, Retired, Pending or Refused - MissOf tells which
        // The sibling is the asset's live build (Get answered it from m_Materials under this lock), so its origin
        // is in m_BuiltToAsset by the index's own rule; a sibling without one is that rule broken, named here.
        const auto owner = OriginOf( sibling );
        if ( !owner.Known || owner.Retired )
        {
            LOG_ERROR( "[Materials] the ({} x {}) sibling '{}' is not in the built-material index; refused.",
                       Graphic::MeshVertexPathName( path ), Graphic::MeshPassName( pass ),
                       sibling->GetShaderName() );
            return nullptr; // VariantMiss::Refused, named above
        }

        // A displaced built material's siblings are displaced too: one source (the section draws displaced
        // geometry) decides the base cell in EVERY view - a masked cascade caster or a card capture of a displaced
        // section that marched the `.Parallax` cell would put the relief on twice.
        const bool   displaced = OriginOf( built ).Displaced;
        const size_t slot      = VariantSlot( path, pass, displaced );
        auto&        views     = m_ViewMaterials[owner.Asset];
        for ( const auto& v : views )
            if ( v.Slot == slot && v.View == view && v.Owner == asker && v.Defines == permutation.Defines )
                return v.Material.get();

        const auto ait = m_MaterialAssets.find( owner.Asset );
        if ( ait == m_MaterialAssets.end() )
        {
            LOG_ERROR( "[Materials] '{}' ({} x {}): the asset of a live build is no longer registered; refused.",
                       static_cast<uint64_t>( owner.Asset ), Graphic::MeshVertexPathName( path ),
                       Graphic::MeshPassName( pass ) );
            return nullptr; // VariantMiss::Refused, named above
        }
        auto material = CreateSurfaceMaterial( ait->second.get(), path, pass, permutation, displaced );
        if ( !material )
            return nullptr; // VariantMiss::Refused: CreateSurfaceMaterial named the material and the cell
        auto* raw = material.get();
        raw->ClaimOwnership( Graphic::ResourceOwner::AssetService, owner.Asset );
        views.push_back( ViewVariant{ slot, view, permutation.Defines, asker, std::move( material ) } );
        return raw;
    }

    Graphic::DataDrivenMaterial* MaterialService::FindSibling( const Graphic::Material* built,
                                                               Graphic::MeshVertexPath  path,
                                                               Graphic::MeshPass pass, uint32_t view,
                                                               const Core::ShaderVariant& permutation,
                                                               const void*                asker ) const
    {
        // SiblingOf's lookup, step for step, with nothing inserted (m_ViewMaterials is found, never indexed).
        // Every null here is "not built yet, or a miss": never an answer - the caller re-asks SiblingOf under the
        // exclusive lock, which builds the copy or ends in a VariantMiss (MissOf).
        const auto origin = OriginOf( built );
        if ( !origin.Known || ( origin.Retired && !m_MaterialAssets.contains( origin.Asset ) ) )
            return nullptr; // NotOwned / Retired: SiblingOf decides it again under the exclusive lock
        const auto found = FindCell( origin.Asset, path, pass, origin.Displaced );
        if ( found.Material == nullptr )
            return nullptr; // the cell is unbuilt or a miss: SiblingOf builds it or MissOf names it
        const auto owner = OriginOf( found.Material );
        if ( !owner.Known )
            return nullptr; // SiblingOf names the broken index under the exclusive lock
        const auto views = m_ViewMaterials.find( owner.Asset );
        if ( views == m_ViewMaterials.end() )
            return nullptr; // no copy built yet: SiblingOf builds it
        const size_t slot = VariantSlot( path, pass, origin.Displaced );
        for ( const auto& v : views->second )
            if ( v.Slot == slot && v.View == view && v.Owner == asker && v.Defines == permutation.Defines )
                return v.Material.get();
        return nullptr; // no copy built yet: SiblingOf builds it
    }

    bool MaterialService::Owns( const Graphic::Material* material ) const
    {
        const ReadGuard serviceLock;
        return material && m_BuiltToAsset.count( material ) != 0;
    }

    bool MaterialService::AwaitsTextures( const Graphic::Material* built ) const
    {
        if ( built == nullptr )
            return false;
        // FPS-CPU2-GRASS2: the steady frame (nothing waits) answers before this service's lock - the same false
        // AwaitedBy gives under the same flag.
        const auto* const textures = ResourceRegistry::GetTextureService();
        if ( !textures->AnyAwaited() )
            return false;
        // Only the built -> asset row is this lock's. The waiters are the texture table's, behind its own lock
        // (CPU-ONE-SYNC R15), and asked with this one released: no worker holds two locks for a per-draw ask.
        Assets::AssetHandle asset;
        {
            const ReadGuard serviceLock;
            const auto      it = m_BuiltToAsset.find( built );
            if ( it == m_BuiltToAsset.end() )
                return false;
            asset = it->second;
        }
        return textures->AwaitedBy( asset );
    }

    uint32_t MaterialService::BuildRevision( const Graphic::Material* built ) const
    {
        const ReadGuard serviceLock;
        const auto it = built != nullptr ? m_BuiltToAsset.find( built ) : m_BuiltToAsset.end();
        if ( it == m_BuiltToAsset.end() )
            return 0;
        const auto revision = m_BuildRevisions.find( it->second );
        return revision != m_BuildRevisions.end() ? revision->second : 0;
    }

    std::vector<Graphic::Material*> MaterialService::GetBuiltVariants( const Assets::AssetHandle& handle ) const
    {
        const ReadGuard                 serviceLock;
        std::vector<Graphic::Material*> out;
        const auto                      it = m_Materials.find( handle );
        if ( it == m_Materials.end() )
            return out;
        for ( const auto& variant : it->second )
            if ( variant )
                out.push_back( variant.get() );
        // The per-view copies are the same `.demat`: an edit that misses them leaves a cascade casting the old
        // mask while the surface shows the new one.
        if ( const auto views = m_ViewMaterials.find( handle ); views != m_ViewMaterials.end() )
            for ( const auto& v : views->second )
                out.push_back( v.Material.get() );
        return out;
    }

    Graphic::MaterialInstancePtr MaterialService::CreateRuntimeInstance( const Assets::AssetHandle& handle,
                                                                         Graphic::MeshVertexPath    path,
                                                                         const bool displaced ) const
    {
        // Collect the instance chain child -> base (depth-capped cycle guard), then create one
        // runtime instance of the base material and apply overrides base-first so the NEAREST
        // (childmost) override wins.
        //
        // NO LOCK IS HELD HERE (R10). The walk needs each link's data now, and EnsureLoaded may read the file on
        // this thread (FlushOne) and run the read's completion, which locks the service itself; a render worker
        // must not wait behind a file read either. Each link is looked up under the lock (ShellOf) and held by a
        // strong reference, so a Release on another thread cannot free a link the walk is reading.
        std::vector<std::shared_ptr<const Assets::SurfaceMaterialAsset>> chain;
        Assets::AssetHandle                                              current = handle;
        for ( int depth = 0; depth < 8; ++depth )
        {
            const auto shell = ShellOf( current );
            if ( !shell )
                break;
            // A released shell has no Data to walk: see MaterialService::EnsureLoaded.
            (void)EnsureLoaded( shell );
            auto surf = std::dynamic_pointer_cast<const Assets::SurfaceMaterialAsset>( shell );
            if ( surf == nullptr )
                break;
            const auto parentId = surf->Data().InstanceParentId();
            if ( !parentId.has_value() )
                break;
            chain.push_back( std::move( surf ) );
            const auto parent = GetAssetHandleByExternal( *parentId );
            if ( parent.IsNull() || parent == current )
                break;
            current = parent;
        }

        if ( Get( current, path, Graphic::MeshPass::Forward, displaced ) == nullptr )
            return nullptr;
        // The base by a strong reference for the same reason as the links: the instance is made from it unlocked.
        std::shared_ptr<Graphic::Material> base;
        {
            const ReadGuard read;
            if ( const auto it = m_Materials.find( current ); it != m_Materials.end() )
                base = it->second[VariantSlot( path, Graphic::MeshPass::Forward, displaced )];
        }
        if ( !base )
            return nullptr; // invalidated between Get and the read: the next tick asks again

        // The instance is this caller's alone until it returns, so it is written unlocked. That is also why this
        // no longer joins the render job: the join existed only because these setters ran under the lock.
        auto instance = base->CreateInstance();
        for ( auto it = chain.rbegin(); it != chain.rend(); ++it )
        {
            for ( const auto& p : ( *it )->Data().Params )
                instance->SetParamFromVec4( p.Name, p.Value );
            // UE bOverrideSubsurfaceProfile: the childmost instance that states a profile wins. The row is
            // resolved under the exclusive lock: SubsurfaceProfileService has no lock of its own, its one caller
            // is this service, and the build's IndexFor (ApplySurfaceAsset) runs on a render worker under it.
            if ( const auto& profile = ( *it )->Data().SubsurfaceProfile; profile.has_value() )
            {
                float row = 0.0f;
                {
                    const WriteGuard subsurface( Fence::LockOnly );
                    row = SubsurfaceProfileRow( *profile );
                }
                instance->SetParamFromVec4( "SubsurfaceProfileIndex", glm::vec4( row ) );
            }
            // The childmost instance that states TwoSided wins, as its parameters do.
            if ( ( *it )->Data().TwoSided.has_value() )
                instance->SetTwoSidedOverride( ( *it )->Data().TwoSided );
            // Emissive Lights Scene by the same rule.
            if ( ( *it )->Data().EmissiveLightsScene.has_value() )
                instance->SetEmissiveLightsSceneOverride( ( *it )->Data().EmissiveLightsScene );
        }
        return instance;
    }

    bool MaterialService::ResolveOverrides( const Assets::AssetHandle&  handle,
                                            Graphic::MaterialOverrides& out ) const
    {
        // Same walk as CreateRuntimeInstance, unlocked for the same reason (each link read by EnsureLoaded):
        // collect the instance chain child -> base (depth-capped cycle guard), then append base-first so the
        // childmost override lands last and wins.
        std::vector<std::shared_ptr<const Assets::SurfaceMaterialAsset>> chain;
        Assets::AssetHandle                                              current = handle;
        for ( int depth = 0; depth < 8; ++depth )
        {
            const auto shell = ShellOf( current );
            if ( !shell )
                break;
            // A released shell has no Data to walk: see MaterialService::EnsureLoaded.
            (void)EnsureLoaded( shell );
            auto surf = std::dynamic_pointer_cast<const Assets::SurfaceMaterialAsset>( shell );
            if ( surf == nullptr )
                break;
            const auto parentId = surf->Data().InstanceParentId();
            if ( !parentId.has_value() )
                break;
            chain.push_back( std::move( surf ) );
            const auto parent = GetAssetHandleByExternal( *parentId );
            if ( parent.IsNull() || parent == current )
                break;
            current = parent;
        }

        const auto baseShell = ShellOf( current );
        if ( !baseShell )
            return false;
        // The base is read for its parameters AND its textures, and a released shell has neither. This is
        // the terrain's path to its material, so without it a terrain drawn after a scene round trip loses
        // its authored surface silently.
        (void)EnsureLoaded( baseShell );
        const auto base = std::dynamic_pointer_cast<const Assets::SurfaceMaterialAsset>( baseShell );
        if ( !base )
            return false;

        // Unlike CreateRuntimeInstance this carries TEXTURES as well as params. It can: the consumer binds
        // them onto its own material by sampler name, so there is no per-instance descriptor set to need.
        const auto append = [&out]( const Assets::MaterialData& data )
        {
            for ( const auto& p : data.Params )
                out.Params.emplace_back( p.Name, p.Value );
            // Textures, cloud assets and shader refs alike, each as its folded handle: the consumers bind by
            // slot name (a sampler, ApplyCloudAssetRef) and never see a GUID or a path.
            data.ForEachSlotHandle( [&out]( const std::string& name, uint64_t handle )
                                    { out.Textures.emplace_back( name, handle ); } );
        };

        append( base->Data() );
        for ( auto it = chain.rbegin(); it != chain.rend(); ++it )
            append( ( *it )->Data() );
        return true;
    }

    std::string MaterialService::AssetNameOf( const Assets::AssetHandle& handle ) const
    {
        const auto shell = ShellOf( handle );
        if ( !shell )
            return {};
        return shell->GetMetadata().Filepath.stem().string();
    }

    bool MaterialService::IsBroken( const Assets::AssetHandle& handle ) const
    {
        const auto shell = ShellOf( handle );
        return shell && shell->IsBroken();
    }

    std::shared_ptr<const Assets::SurfaceMaterialAsset>
    MaterialService::BaseOf( const Assets::AssetHandle& handle ) const
    {
        // An instance names no program of its own, so every question about its template is the base's. Walked
        // unlocked, each link held by a strong reference (CreateRuntimeInstance says why).
        Assets::AssetHandle current = handle;
        for ( int depth = 0; depth < 8; ++depth )
        {
            const auto shell = ShellOf( current );
            if ( !shell )
                return nullptr;
            (void)EnsureLoaded( shell );
            auto surf = std::dynamic_pointer_cast<const Assets::SurfaceMaterialAsset>( shell );
            if ( !surf )
                return nullptr;
            const auto parentId = surf->Data().InstanceParentId();
            if ( !parentId.has_value() )
                return surf;
            const auto parent = GetAssetHandleByExternal( *parentId );
            if ( parent.IsNull() || parent == current )
                return surf;
            current = parent;
        }
        return nullptr;
    }

    MaterialService::MaterialTemplate MaterialService::ShaderHandleOf( const Assets::AssetHandle& handle ) const
    {
        const auto base = BaseOf( handle );
        if ( base == nullptr )
            return MaterialTemplate{};
        return MaterialTemplate{ base->GetShaderHandle(), base->GetShaderName() };
    }

    Common::ResultStr<std::string> MaterialService::CellShaderNameOf( const Assets::AssetHandle& handle,
                                                                      Graphic::MeshVertexPath    path,
                                                                      Graphic::MeshPass          pass ) const
    {
        const auto base = BaseOf( handle );
        if ( base == nullptr )
            return Common::MakeError<std::string>( std::format(
                 "material {} (or a parent in its instance chain) is not registered or not readable, so it has no "
                 "cell to draw with",
                 static_cast<uint64_t>( handle ) ) );
        return CellShaderOf( *base, path, pass, false );
    }

    Common::BoolResultStr MaterialService::CellOf( const Assets::AssetHandle& handle, Graphic::MeshVertexPath path,
                                                   Graphic::MeshPass pass ) const
    {
        if ( const auto cell = CellShaderNameOf( handle, path, pass ); !cell )
            return Common::MakeFormattedError( "{}", cell.GetError() );
        return BOOLSUCCESS;
    }

    void MaterialService::Clear()
    {
        const WriteGuard serviceLock( Fence::JoinRender );
        // Was an empty body. The graveyard goes with the rest: at shutdown there is no next frame to
        // collect it, and its materials own descriptor pools that must not outlive the device.
        // The revisions outlive the clear and move: a material built after it is a new build of its asset.
        for ( const auto& [handle, variants] : m_Materials )
            ++m_BuildRevisions[handle];
        m_Materials.clear();
        m_ViewMaterials.clear();
        ++m_InvalidationVersion; // every consumer holding a raw Material* or a view copy (GpuInstancedDrawRecord) lets go
        m_BuiltToAsset.clear();
        m_DisplacedBuilt.clear();
        m_Retired.clear(); // its objects die with the graveyard below
        m_MaterialAssets.clear();
        m_Requests.clear();
        m_ReportedMissing.clear();
        m_ExternalToInternal.clear();
        m_Graveyard.Clear();
        m_DefaultSurfacePin.reset();
    }

    void MaterialService::Invalidate( const Assets::AssetHandle& handle )
    {
        const WriteGuard serviceLock( Fence::LockOnly );
        auto it = m_Materials.find( handle );
        if ( it == m_Materials.end() )
            return;
        // Keep the materials alive until CollectGarbage(): the frame being recorded (and frames
        // in flight) may still reference their descriptor pools — destroying them now invalidates
        // the command buffer (-> device lost).
        //
        // EVERY cell, not the static forward one: an asset whose shader changed is a different material on
        // all of them, and a surviving skinned or G-buffer variant would keep drawing the old shader with
        // no way left to notice — the graveyard is the only thing that retires it.
        //
        // The reverse index is dropped HERE and not in CollectGarbage: a graveyarded material is still
        // alive (frames in flight reference its pools) but it is no longer THE material for this asset,
        // and GetVariant answering from it would hand a render pass a sibling of a material that is
        // about to be destroyed.
        //
        // The pointer is not forgotten, though: m_Retired keeps its asset for exactly as long as the parked object
        // lives, so the frames still drawing it are answered with the sibling of the asset's NEXT build (a texture
        // handed off retires every cell here, and its casters must not drop out for that frame).
        for ( auto& variant : it->second )
            if ( variant )
            {
                m_Retired[variant.get()] =
                     RetiredBuild{ handle, m_DisplacedBuilt.contains( variant.get() ), variant };
                m_BuiltToAsset.erase( variant.get() );
                m_DisplacedBuilt.erase( variant.get() );
                m_Graveyard.Park( std::move( variant ),
                                  Engine::FrameManager::GetInstance().GetAbsoluteFrameCount() );
            }
        m_Materials.erase( it );
        if ( auto views = m_ViewMaterials.find( handle ); views != m_ViewMaterials.end() )
        {
            for ( auto& v : views->second )
                m_Graveyard.Park( std::move( v.Material ),
                                  Engine::FrameManager::GetInstance().GetAbsoluteFrameCount() );
            m_ViewMaterials.erase( views );
        }
        ++m_BuildRevisions[handle];
        ++m_InvalidationVersion; // cached instance sets rebuild on their next system tick
    }

    void MaterialService::Release( const Assets::AssetHandle& handle )
    {
        const WriteGuard serviceLock( Fence::LockOnly );
        // The built materials first, through the graveyard — Invalidate already writes that correctly
        // (reverse index dropped now, destruction deferred to a safe point) and it bumps the stamp, which
        // is what makes every cached runtime instance of the dying material rebuild instead of holding a
        // pointer into it.
        Invalidate( handle );

        const auto it = m_MaterialAssets.find( handle );
        if ( it == m_MaterialAssets.end() )
            return;

        // The external id comes off the ASSET rather than being assumed equal to the handle. For a file
        // material the two are the same value by construction (SurfaceMaterialAsset::Load adopts the
        // in-file MaterialId as both), but an imported material's ids genuinely diverge, and an entry left
        // behind would keep resolving a material that no longer exists for as long as the editor runs.
        if ( it->second )
            m_ExternalToInternal.erase( it->second->GetMaterialUUID() );
        m_MaterialAssets.erase( it );
    }

    void MaterialService::CollectGarbage()
    {
        // ONE SYNC PER FRAME (CPU-ONE-SYNC; UE: deferred deletion behind the rendering thread). The frame loop
        // calls this every frame, and a writer's guard here joined the render task every frame: frame N-1's
        // interface, submit and present had to finish before the world tick could start, and the render thread
        // idled through the tick ("Render task: wait for game thread" 0.76 ms). Now the graveyard is only LOOKED
        // AT here - the reader lock, no join - and when it holds anything the destruction runs as a command
        // behind the views in flight (RenderTask::AfterViews): at the next view bracket's fence (BeginScene's
        // JoinViews, step 4b SyncPreviousFrame), or at once when nothing is in flight (serial mode, tests, bakes).
        {
            const ReadGuard serviceLock;
            if ( m_Graveyard.Size() == 0 )
                return;
        }
        if ( CollectQueued().exchange( true ) )
            return;
        // BEHIND THE VIEWS ONLY (RenderTask::AfterViews, CPU-GT-OVERLAP): a full-fence command here made the next
        // view bracket's JoinViews a full Join on every frame the graveyard held anything. It no longer races the
        // frame jobs still in flight at JoinViews (frame N-1's interface draw, census, submit/present; frame N's
        // begin and surface-cache frame): none of them reads a Material or this service's tables - the view jobs
        // (their render passes and workers) are the only readers, and they are drained when this runs. What
        // Collect destroys was parked at least frames-in-flight frames ago, so no recorded command buffer of a
        // frame still in flight names its pools either. Hence the writer's guard does not join: the views are
        // drained, and a join here would wait for exactly the frame jobs this fence lets run.
        ::Desert::Engine::RenderTask::Get().AfterViews(
             [this]()
             {
                 CollectQueued().store( false );
                 const WriteGuard serviceLock( Fence::LockOnly );
                 ::Desert::Engine::RenderTask::CheckRenderStateWrite( "MaterialService: graveyard collect" );
                 // Only the materials whose last possible frame has retired are destroyed (the GPU side: the
                 // slot fence of frame N - frames in flight was waited at BeginFrame); the rest wait for a later
                 // collection.
                 const auto& frames = Engine::FrameManager::GetInstance();
                 m_Graveyard.Collect( frames.GetAbsoluteFrameCount(), frames.GetMaxFramesInFlight() );
                 // An index row never outlives its material: the address the allocator hands out next is not
                 // found in m_Retired.
                 std::erase_if( m_Retired, []( const auto& row ) { return row.second.Alive.expired(); } );
             } );
    }

    Graphic::Material* MaterialService::GetByExternalHandle( const Common::UUID& handle ) const
    {
        Assets::AssetHandle internal;
        {
            const ReadGuard serviceLock;
            const auto      it = m_ExternalToInternal.find( handle );
            if ( it == m_ExternalToInternal.end() )
                return nullptr;
            internal = it->second;
        }
        // Get locks for itself: a miss builds, which a shared hold here could not do.
        return Get( internal );
    }

    Assets::AssetHandle MaterialService::GetAssetHandleByExternal( const Common::UUID& uuid ) const
    {
        {
            const ReadGuard read;
            if ( const auto found = FindHandleByExternal( uuid ); !found.IsNull() )
                return found;
            if ( IsKnownMissing( Assets::AssetHandle{ uuid } ) )
                return Common::UUID::Null();
        }
        const WriteGuard serviceLock( Fence::LockOnly );
        if ( const auto it = m_ExternalToInternal.find( uuid ); it != m_ExternalToInternal.end() )
            return it->second;

        // Identity fallback: file materials ADOPT their header GUID's handle as the asset handle,
        // so for them external id == internal handle. This makes resolution independent of the
        // order the external->internal map fills in (the map stays authoritative for imported
        // materials whose ids genuinely diverge).
        const Assets::AssetHandle asHandle{ uuid };
        if ( m_Materials.contains( asHandle ) || FindOrDiscover( asHandle ) != m_MaterialAssets.end() )
            return asHandle;

        return Common::UUID::Null();
    }

    std::shared_ptr<Assets::AssetManager> MaterialService::LockAssetManager() const
    {
        const ReadGuard serviceLock;
        return m_Assets.lock();
    }

    bool MaterialService::HasBuiltMaterial( const Assets::AssetHandle& handle ) const
    {
        const ReadGuard serviceLock;
        return m_Materials.find( handle ) != m_Materials.end();
    }

    bool MaterialService::HasAsset( const Assets::AssetHandle& handle ) const
    {
        const ReadGuard serviceLock;
        return m_MaterialAssets.find( handle ) != m_MaterialAssets.end();
    }

    bool MaterialService::IsPending( const Assets::AssetHandle& handle ) const
    {
        const ReadGuard serviceLock;
        return m_Requests.contains( handle );
    }

    bool MaterialService::IsPending( const Graphic::Material* built ) const
    {
        const ReadGuard serviceLock;
        const auto      origin = OriginOf( built );
        return origin.Known && m_Requests.contains( origin.Asset );
    }

    std::size_t MaterialService::GraveyardCount() const noexcept
    {
        const ReadGuard serviceLock;
        return m_Graveyard.Size();
    }

} // namespace Desert::Runtime

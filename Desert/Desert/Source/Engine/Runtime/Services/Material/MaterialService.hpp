#pragma once

#include <Engine/Graphic/Materials/Material.hpp>
#include <Engine/Graphic/Materials/MaterialOverrides.hpp>
#include <Engine/Graphic/Materials/Mesh/MeshVertexPath.hpp>
#include <Engine/Core/ShaderCompiler/ShaderVariant.hpp>
#include <Engine/Assets/MaterialAsset.hpp>
#include <Engine/Assets/AssetBase.hpp>
#include <Engine/Assets/AssetRootPin.hpp>
#include <Engine/Assets/AsyncAssetLoader.hpp>
#include <Engine/Assets/FrameRetireQueue.hpp>
#include <Engine/Runtime/Services/Material/MaterialIdentity.hpp>

#include <array>
#include <atomic>
#include <memory>
#include <span>
#include <vector>
#include <unordered_set>

namespace Desert::Assets
{
    class AssetManager; // AssetManager.hpp: the .cpp that resolves through the registry includes it
} // namespace Desert::Assets

namespace Desert::Assets
{
    class SurfaceMaterialAsset;
}

namespace Desert::Graphic
{
    class DataDrivenMaterial;
}

namespace Desert::Assets
{
    class SurfaceMaterialAsset;
}

namespace Desert::Runtime
{
    // THE ONE WAY A `.demat` BECOMES A RUNTIME MATERIAL, for one (vertex path x pass) cell of its template
    // (Graphic::MeshShaderFor). Every template, the shipped lit surface included, is built the same way:
    // a DataDrivenMaterial of that cell, its row and textures applied from the asset. Null when the asset
    // has no template or the template has no such cell — logged with the material's name.
    // @p permutation is the cell program's define set (a renderer-chosen axis, e.g. the ray-traced sun shadow):
    // the material is built over ShaderService::AcquireVariant of the cell, so its descriptor sets are allocated
    // from THAT program's reflection. Empty = the cell as registered.
    std::shared_ptr<Graphic::DataDrivenMaterial>
    // @p displaced: the material draws over DISPLACED geometry (a displacement twin or a baked displaced mesh,
    // CONTRACT-DISPLACE §1a): it takes the template's base cell even when it assigns its height map, because the
    // relief is already in the triangles - the `.Parallax` march over it would draw the relief twice.
    CreateSurfaceMaterial( const Assets::MaterialAsset* asset, Graphic::MeshVertexPath path,
                           Graphic::MeshPass pass, const Core::ShaderVariant& permutation = {},
                           bool displaced = false );

    // (Re)apply a surface asset's parameters and textures onto a live runtime material built from it —
    // CreateSurfaceMaterial's own body, and what the editor and hot reload call on an edit.
    void ApplySurfaceAsset( Graphic::DataDrivenMaterial& material, const Assets::SurfaceMaterialAsset& asset );

    // Owns the runtime materials behind the `.demat` assets.
    //
    // A runtime material is identified by the TRIPLE (asset, vertex path, pass), not by the asset alone.
    // That is the difference between "an artist authors a surface" and "the renderer decides how the
    // geometry is fetched and what the fragment stage writes": one `.demat` legitimately becomes a static
    // material AND a skinned material AND an instanced one AND a G-buffer one, all with the same
    // parameters, because they are built from the same asset. Resolving an asset into ONE material — as
    // this service used to — makes the material's class the vertex path, and a mesh on any other path then
    // has nothing it can be drawn with. See Engine/Graphic/Materials/Mesh/MeshVertexPath.hpp for the four
    // defects that followed from it.
    //
    // THE PASS IS PART OF THE KEY BECAUSE THE DESCRIPTOR LAYOUT IS. A Graphic::Material is one shader's
    // descriptor sets plus a parameter payload, and the shader is `MeshShaderFor(path, pass)` — so a pass
    // with no material of its own has to bind a NEIGHBOURING cell's sets against its own pipeline layout,
    // which Vulkan only tolerates while the two shaders reflect to identical layouts. The deferred
    // G-buffer pass did that, and StaticMeshGBuffer.shader had to declare (and epsilon-touch) fourteen
    // bindings it never read so that the borrow stayed legal. The pass axis is what retires that.
    class MaterialService
    {
    public:
        // Eager: build the runtime Material now.
        //
        // REFUSES, naming both files, when the handle is already held by a DIFFERENT `.demat` (DC 1.4):
        // the first registration keeps the identity and the second is rejected rather than silently
        // taking it over. Before this, whichever material registered second won the service map and the
        // other could never resolve — with nothing logged to say a material had been displaced.
        Common::BoolResultStr Register( const std::shared_ptr<Assets::MaterialAsset>& materialAsset );

        /// The manager on-demand discovery creates `.demat` shells in (AL1-4): a handle nobody registered is
        /// found by its content-registry row on first use. Bound by ResourceRegistry::BindOnDemandAssets.
        void BindAssetManager( const std::weak_ptr<Assets::AssetManager>& assets );
        /// That manager, for a CPU reader of a material's chain (Assets::ResolveGrassCoverLookInput); null when
        /// none is bound or it is gone.
        [[nodiscard]] std::shared_ptr<Assets::AssetManager> LockAssetManager() const;

        /// THE TEMPLATE THE RENDERER'S OWN DRAWS USE, found BY ROLE and never by a name: the project's `.deproj`
        /// DefaultSurfaceTemplate when it states one, else the one loaded shader declaring `Default Surface`
        /// (Assets::FindDefaultSurfaceTemplate). Answers its compile key (the name ShaderService registers its
        /// cells under). Refused with the registry's reason when none or several declare it, or when no asset
        /// manager is bound yet.
        [[nodiscard]] Common::ResultStr<std::string> DefaultSurfaceTemplate() const;

        /// THE DEFAULT SURFACE TEMPLATE IS IN THE ROOT SET for the life of the engine (UE: the engine's default
        /// material is AddToRoot'ed at load and never garbage-collected). No scene names it — a slotless mesh
        /// has no material to name it through — so without this pin the first eviction sweep released it, and
        /// every later DefaultSurfaceTemplate() was refused ("no loaded shader declares 'Default Surface'"): the
        /// animation editor's preview drew no character. Called by CompileShaders once the template is
        /// found; a second call (a recompile) moves the pin. Dropped by Clear().
        void PinDefaultSurfaceTemplate( const Common::AssetHandle& handle );

        /// The (path x pass) shader of the default surface template (MeshShaderFor on DefaultSurfaceTemplate),
        /// for a draw that has no material of its own: a slotless mesh, the renderer's pipeline layouts, the
        /// shadow casters. Refused naming the pair when the table has a hole there.
        [[nodiscard]] Common::ResultStr<std::string> DefaultSurfaceShader( Graphic::MeshVertexPath path,
                                                                           Graphic::MeshPass       pass ) const;
        /// The (path x pass) shader of the STAND-IN surface (`Role StandInSurface`, UE WorldGridMaterial): the
        /// checker a draw shows when the material it names is broken, missing or has no cell for that pair.
        /// Refused naming the role or the pair; a name returned may still be unregistered (the caller checks).
        [[nodiscard]] Common::ResultStr<std::string> StandInSurfaceShader( Graphic::MeshVertexPath path,
                                                                           Graphic::MeshPass       pass ) const;

        /// ONE ROW OF A CLOSURE (AL1-8b, plan §2.4(b)): start the worker read of the `.demat` @p handle names
        /// (discovered from its registry row if nobody registered it) and append the loader handle to wait on
        /// to @p awaited; nothing is appended for a material already read or one the project does not have.
        /// Never reads on this thread. The parent of an instance is not walked here: it is a `deps` edge of
        /// the instance's row, so the closure (Runtime::AwaitClosure) already holds it.
        void StartRead( const Assets::AssetHandle& handle, std::vector<Assets::AssetHandle>& awaited ) const;
        // Lazy: register the asset SHELL + the external->internal map only; the runtime Material (which binds
        // its textures) is built on the first Get. Refuses a colliding identity on the same terms as
        // Register above.
        Common::BoolResultStr RegisterAsset( const std::shared_ptr<Assets::MaterialAsset>& materialAsset );

        // Builds-on-miss from a shell, for ONE (vertex path, pass) cell. A material-INSTANCE handle
        // resolves through its parent chain to the BASE material (an instance has no runtime Material of
        // its own). Returns null when the asset resolves to nothing, or when its shader has no variant in
        // that cell (a custom DSL surface shader on the skinned path, say) — CreateSurfaceMaterial names which.
        //
        // The defaults are (Static, Forward) because most callers ask "does this asset resolve to a
        // material at all?" and any cell answers that; the mesh renderers pass the cell they are about to
        // draw with.
        // @p displaced: the sibling drawn over displaced geometry (CreateSurfaceMaterial); its own variant slot,
        // and GetVariant keeps it, so every pass of a displaced draw stays on the base cells.
        Graphic::Material*  Get( const Assets::AssetHandle& handle,
                                 Graphic::MeshVertexPath    path      = Graphic::MeshVertexPath::Static,
                                 Graphic::MeshPass          pass      = Graphic::MeshPass::Forward,
                                 bool                       displaced = false ) const;
        Graphic::Material*  GetByExternalHandle( const Common::UUID& handle ) const;
        Assets::AssetHandle GetAssetHandleByExternal( const Common::UUID& uuid ) const;
        void                Clear();

        // The SAME `.demat`, in a different CELL — built on miss, exactly as Get does. This is how a
        // render pass that owns no material asks for one: it holds the runtime material a mesh slot
        // resolved to (static, forward), and needs the sibling whose descriptor sets were allocated from
        // ITS OWN shader's reflection.
        //
        // It exists rather than the renderer calling Get(handle, path, pass) because the renderer does not
        // have the handle: a draw carries MaterialInstance* slots, not asset handles. Answering from the
        // material keeps the asset->material table the single place that knows which `.demat` a runtime
        // material came from.
        //
        // BOTH AXES, AND THE PATH WAS THE ONE THAT WENT MISSING. This used to take the pass alone and
        // read the path off @p built, argued as "the path is not the caller's to choose: the geometry
        // already decided it when the slot resolved". The geometry decides the SLOT's path; whether the
        // draw is hardware-instanced is decided by the RENDERER, per frame, by counting how many objects
        // share a mesh — which is the definition of axis 2 in MeshVertexPath.hpp. With no way to ask for
        // the instanced sibling, MeshRenderer recorded every batch with a material of its own and every
        // batched surface lost its textures (InstancedRecorder.hpp).
        //
        // Null when the engine has no shader for the requested cell, or when @p built is not service-owned
        // — ask Owns() first if the two need telling apart, because they need different handling and a
        // caller that treats them alike either drops geometry or draws it with the wrong textures.
        //
        // A @p built retired by Invalidate / Register is answered with the sibling of its asset's current build
        // (VariantMiss below): null never means "this pointer was rebuilt a moment ago".
        Graphic::DataDrivenMaterial* GetVariant( const Graphic::Material* built, Graphic::MeshVertexPath path,
                                                 Graphic::MeshPass pass ) const;

        // The same cell as GetVariant, ONE PER VIEW: for a pass that draws one `.demat` under several views
        // in ONE frame — the shadow cascades, each with its own light matrix. A material's per-frame blocks
        // (the camera among them) are the material's, so a single GetVariant sibling drawn into four cascades
        // would have its camera written four times a frame and every recorded draw would read the last — the
        // hazard the renderer's own caster materials are per-cascade for. Built on miss from the asset exactly
        // as GetVariant's sibling is (same parameters, same textures), owned here beside it: an edit reaches
        // it through GetBuiltVariants and Invalidate retires it with the rest. Null on the same terms as
        // GetVariant.
        //
        // `owner` scopes the copy to its asker: a renderer that binds ITS OWN buffers into the copy (a view's
        // GPU-instanced sections, MeshRendererGpuInstanced.cpp) passes itself, so two views never share a copy
        // and the copy dies with the view through ReleaseViewVariants. nullptr = shared by every asker.
        Graphic::DataDrivenMaterial* GetViewVariant( const Graphic::Material* built, Graphic::MeshVertexPath path,
                                                     Graphic::MeshPass pass, uint32_t view,
                                                     const void* owner = nullptr ) const;

        // GetViewVariant in a PERMUTATION of the cell's program (GetVariant's third axis, one per view): a view's
        // GPU-instanced forward section under Shadows.Method VirtualMaps reads the virtual shadow map
        // (DESERT_LOCAL_SHADOW_VSM) through its own copy. A default permutation IS GetViewVariant.
        Graphic::DataDrivenMaterial* GetViewVariant( const Graphic::Material* built, Graphic::MeshVertexPath path,
                                                     Graphic::MeshPass pass, uint32_t view,
                                                     const Core::ShaderVariant& permutation,
                                                     const void*                owner ) const;

        // WHY a variant is null, decided under the same lock as the lookup - a separate IsPending after a null
        // answer races the read's completion on a worker and reports a material that merely finished loading in
        // between as refused.
        //   None     - Material is the sibling to draw.
        //   Pending  - the asset's read (or its parent's) is in flight: the sibling comes on a later frame. The
        //              caller skips the draw THIS frame and does not keep a cached result that lacks it.
        //   Retired  - @p built is parked in the graveyard and its asset is gone (Release): the draw belongs to a
        //              frame already planned, its owner drops it on the next tick. Skipped, never logged.
        //   NotOwned - @p built is neither a live nor a retired service material: a renderer's own dedicated
        //              material has no `.demat`, so it has no sibling.
        //   Refused  - the engine has no shader for the cell, or the cell's program does not compile: a
        //              `[Materials]` line already named the material, the cell and the branch.
        // There is no silent null: every branch of Get / GetVariant / SiblingOf that answers null is one of these.
        //
        // A @p built that Invalidate or Register RETIRED (a texture handed off, a shader swap, a live edit) is not
        // a miss: for the frames that still draw the parked pointer the answer is the sibling of its asset's
        // CURRENT build - same `.demat`, same parameters, the textures that just landed. Never a sibling of the
        // parked material itself (its descriptors die with the graveyard). GetVariant and GetViewVariant answer
        // on the same terms; they return the pointer alone, ResolveViewVariant returns it with the reason.
        enum class VariantMiss : uint8_t
        {
            None,
            Pending,
            Retired,
            NotOwned,
            Refused
        };
        [[nodiscard]] static const char* VariantMissName( VariantMiss miss ) noexcept;
        struct ViewVariantAnswer
        {
            Graphic::DataDrivenMaterial* Material = nullptr;
            VariantMiss                  Miss     = VariantMiss::NotOwned;
        };
        [[nodiscard]] ViewVariantAnswer ResolveViewVariant( const Graphic::Material* built,
                                                            Graphic::MeshVertexPath path, Graphic::MeshPass pass,
                                                            uint32_t view ) const;

        // Destroys, NOW, every view copy GetViewVariant built for `owner` (never nullptr): the owner's teardown.
        // Not through the graveyard, because the owner is a view member and the view's ledger check runs as
        // the view closes — the caller guarantees the device is idle (a SceneRenderer is destroyed after
        // WaitDeviceIdle), which is what makes the immediate destruction safe.
        void ReleaseViewVariants( const void* owner );

        // The same cell as GetVariant, in a PERMUTATION of its program: the third axis of a sibling, keyed by
        // (path, pass, defines). A renderer picks the permutation per frame (the ray-traced sun shadow reads a
        // screen mask in place of the cascades, Pass_Forward DESERT_SUN_SHADOW_SCREEN_MASK), and a permutation
        // declares different resources, so it needs descriptor sets of its own — built on miss from the asset
        // exactly as GetVariant's sibling is, owned beside it, edited and retired with it. A permutation with no
        // defines IS GetVariant. Null on GetVariant's terms, or when the permutation does not compile (logged).
        Graphic::DataDrivenMaterial* GetVariant( const Graphic::Material* built, Graphic::MeshVertexPath path,
                                                 Graphic::MeshPass          pass,
                                                 const Core::ShaderVariant& permutation ) const;

        // Whether this runtime material came from a `.demat` this service holds. FALSE for a material a
        // renderer built for itself — the glass pass, the RSM pass, the instanced batch material, and
        // MeshECSSystem's default material, which stands in for every mesh whose slot does not resolve.
        //
        // It exists because "GetVariant returned null" has two causes and only one of them is an
        // error. Found by rendering, not by reading: a deferred scene containing a mesh with no material
        // slot lost that mesh entirely, because its default material has no asset and so no sibling for
        // any other pass. The caller now recognises that case and draws it with a material of its own.
        bool Owns( const Graphic::Material* material ) const;

        // A service-built material whose asset bound a slot's schema default because a texture was still
        // Pending (RebuildWhenReady). A renderer does not draw such a section — the same gate as a pipeline still
        // in the driver: one frame of a grass variety in default textures is a cell of another colour with a
        // straight edge (GRASS-SETTLE). False for a material the service does not own.
        bool AwaitsTextures( const Graphic::Material* built ) const;

        // How many times the asset behind this built material has been rebuilt (Invalidate: a texture that
        // landed, a shader swap, a live edit). A cache keyed by a built material — a surface-cache card set —
        // keys by this and not by the material's address: a rebuilt material may land at the address its
        // predecessor was freed from, and a key of addresses then never sees the rebuild (GRASS-SETTLE: a card
        // captured in Pending defaults never recaptured). 0 for a material the service does not own.
        uint32_t BuildRevision( const Graphic::Material* built ) const;

        // Every runtime material ALREADY BUILT for this handle, one per (path, pass) cell that has been
        // asked for. Live editing has to reach all of them: a parameter edit that updated only the static
        // forward material would leave the character wearing the old value — and would leave a deferred
        // scene's G-buffer material holding the previous textures, which is the same defect one axis over.
        // Never builds; a cell nobody has asked for is not returned.
        std::vector<Graphic::Material*> GetBuiltVariants( const Assets::AssetHandle& handle ) const;

        // THE way render systems obtain a slot's runtime instance. Base material asset -> a plain
        // instance of it; material-INSTANCE asset -> an instance of the parent chain's base
        // material with every level's overrides applied nearest-last (child wins). Returns null
        // when nothing resolves (caller falls back to its default material).
        // v1 note: instance assets override PARAMS only — texture overrides need per-instance
        // descriptors and are ignored by the batched path.
        //
        // The PATH is the caller's, because the caller is the one that knows what geometry it is about to
        // draw. A skinned mesh component asks for Skinned and gets an instance of the same `.demat` the
        // static twin beside it uses; before the path existed, it asked for "the" material, got the static
        // one, and the renderer dropped it.
        Graphic::MaterialInstancePtr
        CreateRuntimeInstance( const Assets::AssetHandle& handle,
                               Graphic::MeshVertexPath    path      = Graphic::MeshVertexPath::Static,
                               bool                       displaced = false ) const;

        // The same resolution as CreateRuntimeInstance, but delivered as NAMED VALUES instead of a runtime
        // instance — for a renderer that owns one material of its own and applies a material's parameters
        // to it by name. The terrain is that renderer and is currently the only one: its surface is a
        // single Terrain-domain program whose three splat layers are texture parameters of that program,
        // so a terrain material has no per-object Graphic::MaterialInstance to be.
        //
        // Appends base-first, child-last, so a material INSTANCE's override wins where both name a
        // parameter — the same "nearest wins" order CreateRuntimeInstance applies, and the order the
        // consumers of MaterialOverrides already assume (last write wins).
        //
        // Appends rather than returns so the caller can hand the render command the vectors it already
        // owns; this runs once per terrain entity per frame. Returns false when the handle resolves to no
        // material at all, which is what an unset slot means: the caller then leaves the shader's own
        // schema defaults in place.
        bool ResolveOverrides( const Assets::AssetHandle& handle, Graphic::MaterialOverrides& out ) const;

        // WHICH TEMPLATE this handle's material is drawn by — the base of the instance chain's, since an
        // instance overrides values and never the program. IDENTITY IS Shader (the template's handle); a
        // null Shader means the handle resolves to no `.demat`, or to one naming no loaded template, and
        // the caller refuses. CompileName is the ShaderService compile key (the template file's stem) and
        // is used for nothing but building the program.
        //
        // It exists for the same caller ResolveOverrides exists for — one that owns its own runtime
        // material and needs the asset's values by name — except that such a caller must first know WHICH
        // program to build. The UI path is the one that does: Render2D::UIMaterialCache pairs this with
        // ResolveOverrides, and refuses when the program's domain is not UI.
        struct MaterialTemplate
        {
            Assets::AssetHandle Shader = Assets::AssetHandle::Null();
            std::string         CompileName;
        };
        [[nodiscard]] MaterialTemplate ShaderHandleOf( const Assets::AssetHandle& handle ) const;

        // Whether the material at @p handle HAS a (path x pass) cell, asked of its base through the same chain
        // walk (CellShaderOf in the .cpp is the rule — the one CreateSurfaceMaterial builds by). For a caller that
        // must refuse BEFORE it stages a draw instead of photographing the default material the scene substitutes
        // (the skinned thumbnail).
        [[nodiscard]] Common::BoolResultStr CellOf( const Assets::AssetHandle& handle,
                                                    Graphic::MeshVertexPath path, Graphic::MeshPass pass ) const;
        // The registered program name of that cell (the parallax cell when the material assigns its template's
        // height map) - what CreateSurfaceMaterial builds the (path x pass) sibling from. CellOf is this, asked
        // as a yes/no. For the cook, which enumerates the permutations of the program a material draws with
        // (Graphic::System::MeshRenderer::MaterialProgramVariants).
        [[nodiscard]] Common::ResultStr<std::string> CellShaderNameOf( const Assets::AssetHandle& handle,
                                                                       Graphic::MeshVertexPath   path,
                                                                       Graphic::MeshPass         pass ) const;

        // The material ASSET's name (its file's stem, "UI_Gradient" for UI_Gradient.demat) - what a person looks
        // for when a log line names a broken material; the shader name is shared by every material on it. Empty
        // when
        // @p handle names no material asset.
        [[nodiscard]] std::string AssetNameOf( const Assets::AssetHandle& handle ) const;

        // Was @p handle's last read REFUSED (AssetBase::IsBroken)? A renderer that draws its engine default in
        // its place says which of the three it is: still loading (IsPending), broken, or not a material at all.
        [[nodiscard]] bool IsBroken( const Assets::AssetHandle& handle ) const;

        // For editor live-edit of a material-instance asset: entities rebuild their cached
        // runtime instances on the next tick (same mechanism as Invalidate, no graveyard needed —
        // no runtime Material dies here).
        void BumpInvalidationVersion()
        {
            ++m_InvalidationVersion;
        }

        // Drops the built runtime Material so the next Get() rebuilds it from the asset shell.
        // Needed when the asset's SHADER changes (a different runtime material class entirely);
        // plain parameter edits use the Apply*Asset fast path instead.
        //
        // The old material is NOT destroyed here: its descriptor pools may still be referenced
        // by the command buffer being recorded / frames in flight (destroying them mid-frame
        // invalidates the command buffer -> device lost). It parks in a graveyard until
        // CollectGarbage() runs at a safe point.
        void Invalidate( const Assets::AssetHandle& handle );

        // IS ANY RUNTIME MATERIAL BUILT FOR @p handle? Asked, and not answered by calling Get() — Get
        // BUILDS on a miss, so the obvious way to test this is the one way that guarantees the answer is
        // yes. Eviction needs to know whether it is about to drop something without creating it first.
        /// PARSE THE SHELL IF IT IS NOT PARSED. Every read below that touches an asset's `Data()` calls
        /// this first, and the reason is a defect an A -> B -> A round trip found: eviction releases a
        /// material's payload and keeps its shell so the next `Get` can rebuild — and this service's lazy
        /// build read the shell WITHOUT asking whether it still held anything. It built from an emptied
        /// `MaterialData`, so the Cornell scene's green wall came back WHITE after a round trip, with
        /// nothing in the log. §1.4's empty successful answer, at the seam the whole eviction design rests
        /// on. `MeshService::Get` has always done this; this service never had to, because until now
        /// nothing released a material.
        ///
        /// `Load()` AND NOT `AssetBase::EnsureLoaded( manager )`, deliberately: this service is not handed
        /// a registry (five call sites register a material and two of them are in files this task does not
        /// own), and no `MaterialAsset` subclass overrides `ResolveDependencies`, so the two are the same
        /// call. That equality is ASSERTED rather than assumed — Desert/Tests/Engine/AssetRoots goes red
        /// the day a material type declares one, and whoever declares it must give this service a manager.
        Common::BoolResultStr EnsureLoaded( const std::shared_ptr<Assets::MaterialAsset>& asset ) const;

        [[nodiscard]] bool HasBuiltMaterial( const Assets::AssetHandle& handle ) const;

        // IS AN ASSET SHELL ON RECORD FOR @p handle? The other half of the question above, and the two are
        // NOT interchangeable: a registered shell that nothing has drawn yet has no built material, and a
        // built material always has a shell.
        //
        // The scene parse asks THIS one, once per material reference, to decide whether it owes the
        // service a registration. It cannot ask through `Get`, which builds the runtime material on a miss
        // — the guard would then do the work it exists to avoid, which is what the resolver used to do:
        // every material a scene named was built during parsing because `!Get(handle)` was the test.
        [[nodiscard]] bool HasAsset( const Assets::AssetHandle& handle ) const;

        // IS @p handle's READ STILL IN FLIGHT? Get() answers null both for "pending" and for "resolves to
        // nothing"; a caller that reports the second (a renderer falling back to its engine default) asks this
        // first, so a material that simply has not arrived yet is not logged as missing (UE: a material still
        // compiling draws with the default material, silently, until it is ready).
        [[nodiscard]] bool IsPending( const Assets::AssetHandle& handle ) const;

        // The same question of a built material, for a caller whose GetVariant answered null: a built cell outlives
        // its shell's data, so a cell first asked for after the shell was released waits for the re-read.
        [[nodiscard]] bool IsPending( const Graphic::Material* built ) const;

        // FORGET a material asset entirely — its runtime materials, its shell, and its entry in the
        // external -> internal map.
        //
        // Invalidate() above drops the built materials and KEEPS the shell, because the asset is still
        // there and the next draw has to rebuild from it. This is the other case: the asset itself stops
        // existing. The Material Editor's working copy is the asset that does — it is registered beside
        // its subject while a document is open and must leave nothing behind when the window closes, or
        // the service accumulates one dead material per material ever opened and GetAssetHandleByExternal
        // keeps answering for an id nothing holds.
        //
        // The built materials go through the graveyard exactly as Invalidate sends them, and for the same
        // reason: a frame in flight may still be executing against their descriptor pools.
        void Release( const Assets::AssetHandle& handle );

        // Destroys the invalidated materials no frame in flight can still reference. Call at the START of a
        // frame (before any command recording). It does NOT idle the device: a material waits in the
        // graveyard until enough frames have begun that every frame recorded against its descriptor pools
        // has had its fence waited on (Assets::FrameRetireQueue states the margin). A device idle here was
        // affordable once per scene change and is not once per world cell that leaves during a flight (WP13).
        void CollectGarbage();

        // Invalidated materials still waiting for their frames to finish.
        [[nodiscard]] std::size_t GraveyardCount() const noexcept;

        // Monotonic stamp, bumped on every Invalidate(). Consumers that cache raw Material* /
        // instances (the mesh components' RuntimeMaterialInstances) compare their stored stamp
        // and rebuild when it moved — dangling parent pointers become impossible without any
        // "remember to clear the instances" discipline at the Invalidate call sites.
        // Atomic: every mesh entity reads it on the Mesh worker while a load completion or an edit bumps it.
        uint32_t GetInvalidationVersion() const
        {
            return m_InvalidationVersion.load();
        }

        // Monotonic stamp of IN-PLACE VALUE EDITS (UE: PostEditChange ->
        // FMaterialRenderProxy::CacheUniformExpressions): the material editor re-values a base material's built
        // variants without rebuilding anything, so GetInvalidationVersion does not move. A renderer that folds a
        // material's values into a program of its own (WaterRenderer::ApplyMaterial, via ResolveOverrides) keys
        // its cache by both stamps. One counter and not one per handle: an edit of a base reaches every instance
        // chain over it.
        uint32_t GetValuesEditSerial() const noexcept
        {
            return m_ValuesEditSerial.load();
        }
        void NoteValuesEdited() noexcept
        {
            ++m_ValuesEditSerial;
        }

        // Monotonic stamp of the EXTERNAL-ID MAP growing (UE: the asset registry's OnAssetAdded): Register,
        // RegisterAsset, a discovery from the content registry, an asset manager bound. A consumer waiting for a
        // section material (a mesh slot GetAssetHandleByExternal answered Null) asks again only when this or
        // Assets::ContentRegistry::WriteSerial moved — a discovery needs the row, a registration needs neither.
        uint64_t GetRegistrationSerial() const noexcept
        {
            return m_RegistrationSerial.load( std::memory_order_acquire );
        }

    private:
        // BOOLSUCCESS when `handle` is free, or held by the very file that is registering again. Otherwise
        // it LOGS both filepaths and returns the same text as an error, and the caller writes nothing.
        Common::BoolResultStr RefuseOnCollision( const Assets::AssetHandle&                    handle,
                                                 const std::shared_ptr<Assets::MaterialAsset>& incoming ) const;

        // One slot per (vertex path x pass) cell, built lazily. An array and not a second map because both
        // axes are closed sets the renderer enumerates — a map would let a cell exist that no draw can ask
        // for. Most cells stay empty for most assets: a scene with no skinned geometry and no deferred path
        // builds exactly one material per `.demat`, because nothing ever asks for the others.
        // x2: every (path x pass) cell once as authored and once for displaced geometry.
        static constexpr size_t kVariantCount =
             static_cast<size_t>( Graphic::kMeshVertexPathCount ) * Graphic::kMeshPassCount * 2;
        using PathVariants                    = std::array<std::shared_ptr<Graphic::Material>, kVariantCount>;

        static constexpr size_t VariantSlot( Graphic::MeshVertexPath path, Graphic::MeshPass pass,
                                             bool displaced = false )
        {
            return ( displaced ? static_cast<size_t>( Graphic::kMeshVertexPathCount ) * Graphic::kMeshPassCount
                               : 0u ) +
                   static_cast<size_t>( path ) * Graphic::kMeshPassCount + static_cast<size_t>( pass );
        }

        mutable std::atomic<uint32_t> m_InvalidationVersion{ 0 };
        std::atomic<uint32_t>         m_ValuesEditSerial{ 0 }; // GetValuesEditSerial
        mutable std::atomic<uint64_t> m_RegistrationSerial{ 0 }; // GetRegistrationSerial (discovery is const)
        // Per asset: bumped by every Invalidate of it (BuildRevision).
        std::unordered_map<Assets::AssetHandle, uint32_t>             m_BuildRevisions;
        mutable std::unordered_map<Assets::AssetHandle, PathVariants> m_Materials;
        // GetViewVariant's and the permutation GetVariant's materials: per asset, one per (cell slot x view x
        // defines), built on first ask. A permutation sibling is shared by every view (kEveryView).
        static constexpr uint32_t kEveryView = ~0u;
        struct ViewVariant
        {
            size_t                                       Slot = 0;
            uint32_t                                     View = kEveryView;
            std::vector<std::string>                     Defines;
            const void*                                  Owner = nullptr; // GetViewVariant's owner
            std::shared_ptr<Graphic::DataDrivenMaterial> Material;
        };
        // The one find-or-build behind GetViewVariant and the permutation GetVariant.
        Graphic::DataDrivenMaterial* SiblingOf( const Graphic::Material* built, Graphic::MeshVertexPath path,
                                                Graphic::MeshPass pass, uint32_t view,
                                                const Core::ShaderVariant& permutation,
                                                const void*                owner = nullptr ) const;
        mutable std::unordered_map<Assets::AssetHandle, std::vector<ViewVariant>> m_ViewMaterials;
        // Mutable: discovery on a miss fills these from const lookups (Get, ShaderHandleOf, ...), which is a
        // cache fill, not a change of what the service answers.
        mutable std::unordered_map<Common::UUID, Assets::AssetHandle> m_ExternalToInternal;
        mutable std::unordered_map<Assets::AssetHandle, std::shared_ptr<Assets::MaterialAsset>> m_MaterialAssets;
        /// Handles the registry has no row for; logged once each, not once per frame. A handle leaves the set when
        /// the registry writes a material row for it (an import or a save that runs after the reference was
        /// read), so the material is discovered then instead of staying missing for the session.
        mutable std::unordered_set<Assets::AssetHandle> m_ReportedMissing;
        /// The content registry's write serial m_ReportedMissing was last reconciled against (WrittenSince).
        mutable uint64_t m_MissingSerial = 0;
        /// Live metadata reads started by Get(); a handle here answers Pending (nullptr).
        mutable std::unordered_map<Assets::AssetHandle, Assets::LoadRequest> m_Requests;
        std::weak_ptr<Assets::AssetManager>                                  m_Assets;
        /// The engine's hold on the Default Surface template (PinDefaultSurfaceTemplate).
        std::unique_ptr<Assets::AssetRootPin> m_DefaultSurfacePin;

        /// THE ONE LOOKUP every `m_MaterialAssets.find` went through: the held shell, or one discovered
        /// from the registry row now, or `end()`.
        std::unordered_map<Assets::AssetHandle, std::shared_ptr<Assets::MaterialAsset>>::iterator
        FindOrDiscover( const Assets::AssetHandle& handle ) const;
        // The instance chain walked to its base (depth-capped against cycles); null when a link is missing. A
        // strong reference: the walk reads each link with the service UNLOCKED (EnsureLoaded), so a raw pointer
        // into m_MaterialAssets could be released under it.
        std::shared_ptr<const Assets::SurfaceMaterialAsset> BaseOf( const Assets::AssetHandle& handle ) const;

        // THE SHARED-LOCK READERS (CPU-ONE-SYNC R10). They insert nothing, so any number of threads run them at
        // once; a miss returns to its caller, which re-asks under the exclusive lock. The .cpp's ReadGuard /
        // WriteGuard hold the lock; these assume it held and never take it.
        //
        // The read-only half of Get: the built cell when every link of the chain and the cell already exist;
        // `Settled` when the answer is null with nothing to insert (a read in flight, a broken shell, a handle
        // the registry has no row for, a chain that loops); neither = the exclusive path decides.
        struct CellLookup
        {
            Graphic::Material* Material = nullptr;
            bool               Settled  = false;
        };
        CellLookup FindCell( const Assets::AssetHandle& handle, Graphic::MeshVertexPath path,
                             Graphic::MeshPass pass, bool displaced ) const;
        // GetAssetHandleByExternal without discovery: Null when only a discovery could answer.
        Assets::AssetHandle FindHandleByExternal( const Common::UUID& uuid ) const;
        // FindOrDiscover would answer `end()` without inserting: a null handle, no manager, or a handle already
        // reported missing while the registry wrote nothing since.
        bool IsKnownMissing( const Assets::AssetHandle& handle ) const;
        // The view or permutation copy SiblingOf built before, or null.
        Graphic::DataDrivenMaterial* FindSibling( const Graphic::Material* built, Graphic::MeshVertexPath path,
                                                  Graphic::MeshPass pass, uint32_t view,
                                                  const Core::ShaderVariant& permutation,
                                                  const void*                owner ) const;
        // The shell behind @p handle (discovered when unregistered) as a strong reference, for a walk that must
        // LOAD it: it is looked up under the lock and read after the lock is gone.
        std::shared_ptr<Assets::MaterialAsset> ShellOf( const Assets::AssetHandle& handle ) const;
        /// True when @p asset is read; otherwise starts its read once (AsyncAssetLoader) and answers false.
        bool RequestIfUnread( const std::shared_ptr<Assets::MaterialAsset>& asset ) const;

        // Which `.demat` a built runtime material came from — the inverse of m_Materials, and the only way
        // GetVariant can answer without the caller carrying an asset handle it does not have.
        //
        // It is an INDEX and not a second source of truth: m_Materials decides which materials exist, and
        // every one of the four places that changes it (Register, the lazy build in Get, Invalidate,
        // Clear) updates this in the same statement. No test can hold it to that — building a runtime
        // material needs a device, so a headless suite cannot construct this class at all — so what keeps
        // it honest is that a stale entry is not silent: GetVariant would hand a render pass a
        // material that is on its way to the graveyard, and the pass would draw with descriptors the next
        // CollectGarbage destroys. That is why Invalidate erases here and not in CollectGarbage.
        mutable std::unordered_map<const Graphic::Material*, Assets::AssetHandle> m_BuiltToAsset;
        // The built materials of the displaced slots (VariantSlot(.., true)): GetVariant answers their siblings
        // from the displaced slots too. Erased with m_BuiltToAsset.
        mutable std::unordered_set<const Graphic::Material*> m_DisplacedBuilt;

        // A built material Invalidate / Register parked in the graveyard: the asset it was a build of and whether
        // it was a displaced slot's. The frame being recorded (and the mesh system until its next tick,
        // GetInvalidationVersion) still asks for siblings of that pointer, and the asset is still the same `.demat`,
        // so the question has an answer: the sibling of the asset's CURRENT build. This index is what carries the
        // pointer to its asset after m_BuiltToAsset dropped it. When the asset itself is no longer registered
        // (Release) the pointer is still known and has no successor: VariantMiss::Retired.
        //
        // Written in every statement that parks a built material in m_Graveyard, beside the erase from
        // m_BuiltToAsset. `Alive` watches the parked object: OriginOf ignores an entry whose material is gone and
        // CollectGarbage prunes those right after m_Graveyard.Collect, under the same lock (Clear drops all) - so
        // an entry never outlives its material, and an address the allocator hands out again is never found here.
        struct RetiredBuild
        {
            Assets::AssetHandle                  Asset;
            bool                                 Displaced = false;
            std::weak_ptr<const Graphic::Material> Alive;
        };
        mutable std::unordered_map<const Graphic::Material*, RetiredBuild> m_Retired;

        // The asset behind @p built, live (m_BuiltToAsset, m_DisplacedBuilt) or retired (m_Retired): the ONE lookup
        // GetVariant (both), FindSibling, SiblingOf, ResolveViewVariant and IsPending( built ) start from - none of
        // them reads m_BuiltToAsset directly. Known = false: not a service material (VariantMiss::NotOwned).
        // Retired = true: parked in the graveyard; when its Asset is no longer registered the miss is
        // VariantMiss::Retired. The caller holds the lock (shared is enough: OriginOf writes nothing).
        struct BuiltOrigin
        {
            Assets::AssetHandle Asset;
            bool                Displaced = false;
            bool                Retired   = false;
            bool                Known     = false;
        };
        BuiltOrigin OriginOf( const Graphic::Material* built ) const;

        // Why the cell of @p origin's asset has no material, for a caller that already got null from Get /
        // SiblingOf under the same exclusive lock: Pending while the asset's (or its parent's) read is in
        // m_Requests, Retired for a retired origin whose asset is gone, Refused otherwise - and Refused is only past a
        // `[Materials]` line of CreateSurfaceMaterial or of this function, which names the material, the cell and
        // the branch (asset not registered, parent chain broken). No null leaves the service without one of them.
        VariantMiss MissOf( const BuiltOrigin& origin, Graphic::MeshVertexPath path, Graphic::MeshPass pass ) const;

        // Invalidated materials awaiting safe destruction (see Invalidate/CollectGarbage).
        Assets::FrameRetireQueue<std::shared_ptr<Graphic::Material>> m_Graveyard;
    };
} // namespace Desert::Runtime
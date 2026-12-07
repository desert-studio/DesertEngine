#pragma once

#include <Engine/Graphic/Systems/RenderSystem.hpp>
#include <Engine/Graphic/Renderer.hpp>
#include <Engine/Graphic/IndexBuffer.hpp>
#include <Engine/Graphic/RDG/RDGPassBindings.hpp>
#include <Engine/Graphic/RDG/RDGResources.hpp>
#include <Engine/Graphic/Pipeline.hpp>
#include <Engine/Graphic/ShaderBindingLayoutCache.hpp>
#include <Engine/Graphic/Materials/DataDrivenMaterial.hpp>
#include <Engine/Graphic/Materials/MaterialOverrides.hpp>
#include <Engine/Graphic/Materials/SceneFrameBinding.hpp>
#include <Engine/Graphic/Systems/Scene/ShadowCaster.hpp>
#include <Engine/Graphic/Systems/Scene/Terrain/TerrainBatch.hpp>
#include <Engine/Graphic/Systems/Scene/Terrain/TerrainLayerInputs.hpp>
#include <Engine/Graphic/Systems/Scene/Terrain/LandscapeVirtualTexture.hpp>
#include <Engine/Core/ShaderCompiler/ShaderVariant.hpp>
#include <Engine/ShaderResources/StorageBuffer.hpp>
#include <Common/Settings/CapabilityCatalog.hpp>

#include <glm/glm.hpp>
#include <array>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Desert::Graphic
{
    struct ViewFrame;
    class FrameTextures;
    class StorageBufferProperty;
    struct SceneViewInputs;
}

namespace Desert::Graphic::System
{
    // One landscape tile's render parameters, submitted per frame from the ECS (LandscapeECSSystem ->
    // DrawLandscapeTileCommand -> SceneRenderer::SubmitLandscapeTile). Graphic-side, no ECS dependency.
    struct TerrainDrawData
    {
        // The tile's R16 heightmap (LandscapeECSSystem's GPU copy of the tile's samples), and where the tile
        // sits in its root's frame.
        std::shared_ptr<Image2D> Heightmap;
        LandscapeTileDraw Landscape;

        // The tile's ground and painted weight layers (LayerCount 0 = none painted).
        LandscapeWeightDraw Weights;

        // The root's material, as param + texture overrides applied generically to the DataDrivenMaterial by
        // name (e.g. "Tint"). Unset parameters keep the shader's schema defaults. Never null: one object per
        // material revision, shared by every tile of the root (LandscapeECSSystem::m_RootOverrides), so its
        // pointer is the revision the tile proxies (TileProxy) compare.
        std::shared_ptr<const Graphic::MaterialOverrides> Overrides;
    };

    // The surface row values a tile reads (TerrainRenderer.cpp kTerrainRowSlotNames): the material's ten (Porosity
    // the tenth), the displacement's four, and five per weight layer (Tint, TileSize, Blend, NormalStrength,
    // HueVariation).
    inline constexpr size_t   kTerrainRowSlotCount = 14u + ( 5u * World::Landscape::kLandscapeMaxWeightLayers );
    inline constexpr uint32_t kNoTerrainRowSlot    = ~0u;

    // What a surface row resolves to for the frame material and the displacement (TerrainRowValuesOf): the
    // material's Tint and LandscapeMaterialValues, and the displacement's (DisplacementMagnitude,
    // DisplacementCenter, DisplacementFadeStart, DisplacementFadeEnd) as the row holds them.
    struct TerrainRowValues
    {
        glm::vec4               Tint{ 0.0f };
        LandscapeMaterialValues Values;
        glm::vec4               Displacement{ 0.0f };
    };

    // One tile's section LODs for one view (TerrainRenderer's flat tile LOD tables): which landscape (its origin)
    // and which tile of it, and the LODs.
    struct TerrainTileLodEntry
    {
        float                    OriginX = 0.0f;
        float                    OriginZ = 0.0f;
        int32_t                  X       = 0;
        int32_t                  Z       = 0;
        LandscapeSectionLodArray Lods{};
    };

    // GPU landscape renderer. Draws each tile as a triangle grid over its samples into the scene framebuffer's
    // Geometry phase (vertexless draw at the tile's LOD grid; the vertex stage morphs and displaces each vertex
    // from the tile's heightmap — UE's landscape vertex factory, ported, see LandscapeLod.glslh).
    // Driven by the ECS: every drawn LandscapeTileComponent is submitted as a TerrainDrawData each frame.
    // Draws every terrain of the frame, in whichever pass the render path shades opaque geometry with, and
    // into the sun's cascades. One frame's data — materials, param rows, TerrainInstances — is resolved ONCE
    // by PrepareFrame, and every pass that follows draws from it:
    //   - Forward:  the "TerrainPass" graph pass (Terrain.shader, lit by itself);
    //   - Deferred: RenderGBufferManual, after the meshes' G-buffer fill (TerrainGBuffer.shader, lit by the
    //     deferred composite like every other opaque surface — so it receives the cascaded shadows);
    //   - both:     RecordShadowView, from inside the mesh renderer's shadow passes — the sun's cascades and the
    //     point/spot lights' views of the local shadow atlas (TerrainShadow.shader).
    // The three programs share their vertex stage (Programs/Terrain/*.glslh) and differ in what the
    // fragment writes and in the matrix pushed per draw (camera or cascade).
    class TerrainRenderer final : public RenderSystem, public IShadowCaster
    {
    public:
        using RenderSystem::RenderSystem;

        virtual Common::BoolResultStr Initialize() override;

        // The forward terrain program's DESERT_LOCAL_SHADOW_VSM permutation (Shadows.Method VirtualMaps on the
        // Forward path), ShippedByCook - the one statement EnsureForwardVsmPipeline acquires and the cook lists.
        [[nodiscard]] static Core::ShaderVariant ForwardVsmVariant();
        // TerrainDepth.shader's DESERT_TERRAIN_NO_HOLES permutation (early fragment tests, nothing discards): the
        // view depth prepass of a frame whose tiles have no visibility layer (EnsureDepthNoHolesPipelines).
        [[nodiscard]] static Core::ShaderVariant                     DepthNoHolesVariant();
        // TerrainGBuffer.shader's DESERT_TERRAIN_DEPTH_EQUAL permutation (UE: the landscape's base pass after the
        // depth pass, DepthEqual, no clip): the G-buffer over the ground's own depth prepass, EQUAL without depth
        // writes, the hole test not repeated (a hole the prepass discarded holds a farther depth and fails EQUAL),
        // early fragment tests (m_GBufferPrepassedPipeline).
        [[nodiscard]] static Core::ShaderVariant                     GBufferDepthEqualVariant();
        [[nodiscard]] static std::vector<Core::CookedProgramVariant> ProgramVariants()
        {
            return { { "Terrain", ForwardVsmVariant() },
                     { "TerrainDepth", DepthNoHolesVariant() },
                     { "TerrainGBuffer", GBufferDepthEqualVariant() } };
        }

        // The terrain draw on the scene target, after the meshes in SceneRenderer::AddFrameBasePass (LOAD: depth
        // shared, so terrain and meshes resolve against each other). Empty (no TargetFramebuffer) without a target
        // or pipeline.
        [[nodiscard]] SystemRasterPass GeometryPass();

        // The caster pipeline is built against the cascade targets, which the mesh renderer owns and makes.
        // Under a zero-cascade budget there are none and none is built (RecordShadowView is never reached). The
        // local shadow atlas has the cascades' depth format, so the one pipeline serves its views too.
        Common::BoolResultStr CreateShadowPipeline( const std::shared_ptr<Framebuffer>& cascadeFramebuffer );

        // THE FRAME'S SETUP IN THREE STEPS (FPS-ARCH-SETUP2; UE FSceneRenderer's task-based view setup: the CPU
        // work runs as a task with an explicit join before its first reader, the render thread only records):
        //  1. PrepareFrame - render thread, before the render graph records, inside the view's frame (after
        //     SceneViewState::BeginFrame accepted it): resolves every queued terrain's material, binds its group's
        //     textures, packs and uploads the param rows, and keeps each tile's group, layer inputs and row values
        //     (m_TileSetups) for step 2.
        //  2. PrepareTileRows - a High setup task (Common::TaskGroup), with @p frame's matrices (the same view
        //     every other pass of the frame draws for): the tiles' LODs, instance rows, dice pool and dice cull
        //     jobs, camera and virtual-shadow draws, the census. CPU only: no material, buffer, image or service
        //     is touched; the grid index buffers its draws need are noted (m_MissingGridCells). Nothing may call
        //     this renderer between the task's launch and its join.
        //  3. FinishPrepare - render thread, after the join: makes the noted grid index buffers.
        // The instance rows go up in PrepareLocalShadowViews and the scene's blocks in ApplySceneFrame, which
        // must follow: nothing may draw a terrain before all of them ran.
        void PrepareFrame();
        void PrepareTileRows( const ViewFrame& frame ) noexcept;
        void FinishPrepare();

        // After PrepareFrame AND MeshRenderer::UpdateLocalShadows (the lights get their views there, later in the
        // frame than PrepareFrame, whose rows the TLAS and the motion rows read first): for each of @p localLights
        // (MeshRenderer::GetLocalShadowCasterLights) the tiles in its reach at the LOD its own position asks for,
        // with their cache key (LocalShadowSignature); for each sun cascade view v (index of
        // @p cascadeWorldPerTexel, MeshRenderer::GetCascadeWorldPerTexel; 0 = no cascade) the camera's tiles diced
        // to the cascade's own texels; then the instance rows of every group are uploaded.
        void PrepareLocalShadowViews( const std::vector<LocalShadowCasterLight>& localLights,
                                      std::span<const float>                     cascadeWorldPerTexel );

        // After PrepareLocalShadowViews and SceneRenderer::AssignLocalShadowMaskSlots (every point/spot light has
        // its final ShadowView / ShadowMaskSlot): @p scene's lights, shadow block and cloud shadow onto the
        // forward program of every group of the frame (MeshRenderer::CaptureFrameState - the snapshot the meshes'
        // forward materials take). Forward path only; the deferred composite lights the G-buffer terrain.
        void ApplySceneFrame( const SceneFrameBinding& scene );

        // After PrepareFrame, before any node that draws the terrain is declared: "Landscape: Dice Pool"
        // (LandscapeDicePool.shader), the displaced sub-vertices of every tile the camera dices, evaluated ONCE
        // into the frame's dice pool (UE: Nanite displaces a vertex once, its triangles index it) instead of once
        // per triangle corner in every view; every terrain draw of the frame binds the pool. With no diced tile
        // the pool is one zero vertex, still bound (the vertex stage declares it).
        [[nodiscard]] Common::BoolResultStr AddDicePoolPass( RDG::Builder& graph, FrameTextures& textures );

        // Last frame's furthest HZB of the main view for the dice cull (SceneRenderer::FramePrevHzb): invalid =
        // the frustum alone (no history, a camera cut, the forward path, a scene capture).
        struct DiceOcclusion
        {
            RDG::TextureRef Hzb{};
            RDG::TextureRef Neutral{};                  // bound when Hzb is invalid (System.Black)
            glm::mat4       PrevViewProjection{ 1.0f }; // what Hzb was built through, unjittered
            glm::uvec3      Extent{ 0u };               // Hzb's mip-0 size and mip count
            // RenderPipeline.LandscapeDiceCullAsync (FPS-TERRAIN-LOD; UE Nanite / InstanceCulling on the async
            // pipe): the frame code, which knows its first reader (the terrain depth prepass) is far, asks for the
            // async compute queue - the cull reads only the pool's corner nodes, the CPU's uploads and Hzb.
            bool            Async = false;
        };
        // TERRAIN-DICE-CULL (UE Nanite cluster culling: frustum + last frame's HZB into a compact list), after
        // AddDicePoolPass and before the camera's terrain rasters are declared: "Landscape: Dice Cull"
        // (LandscapeDiceCull.shader) keeps the cells of every diced camera row's rings that the camera's
        // (jittered) frustum and, while the eye has not moved since the HZB's frame, @p occlusion's HZB do not
        // reject, into one indirect draw per ring level that the camera's rasters (TerrainGBuffer, the depth
        // prepass, the forward pass) draw instead of the rings' procedural decode. The casters keep the decode.
        // Also reads back the census of the frame the slot held ("[Terrain] triangles in view").
        [[nodiscard]] Common::BoolResultStr AddDiceCullPass( RDG::Builder& graph, FrameTextures& textures,
                                                             const ViewFrame&     frame,
                                                             const DiceOcclusion& occlusion );

        // Deferred path: draws the frame's terrain into the G-buffer, in a LOAD pass after the meshes'. SETUP of
        // that node: one binding block per G-buffer material of the frame's groups, each binding the one
        // scene/view input the G-buffer shader samples - the view's DBuffer (DECALS-DBUFFER,
        // Common/DBuffer.glslh); the exec records through them.
        void DeclareGBufferDraws( RDG::PassBuilder& pass, const SceneViewInputs& view );
        [[nodiscard]] Common::BoolResultStr RenderGBufferManual( const RDG::PassContext& context );

        // THE VIEW'S DEPTH PREPASS of the ground (UE: the DepthPass draws the landscape, an opaque occluder, under
        // every r.EarlyZPass mode that runs one): the frame's terrain into the view's DEPTH alone, through
        // TerrainDepth.shader - the surface's vertex stage, the hole discard, no shading. Forward: into the scene
        // depth before the base pass (SceneRenderer::AddFrameForwardDepthPrepass); "TerrainPass" then tests
        // CloserOrEqual and writes none. Deferred: into the G-buffer depth BEFORE the meshes' masked prepass,
        // which their alpha-tested draws then test against ("Deferred: Terrain Depth Prepass", clearing the depth;
        // SceneRenderer::AddFrameGBuffer, GPU-MASKED-PREPASS) whenever the frame runs an early-Z
        // pass (SetEarlyZPass); "TerrainGBuffer" then tests EQUAL and writes none, so the ground the grass
        // and the meshes cover is rejected before it is shaded. SETUP: one binding block per Depth material of the
        // frame's groups (no scene/view input); the exec records through them. Both are no-ops on a frame whose
        // path does not prepass the ground (ViewDepthPipeline).
        void                                DeclareDepthDraws( RDG::PassBuilder& pass );
        [[nodiscard]] Common::BoolResultStr RenderDepthManual( const RDG::PassContext& context );

        // THE GROUND'S DEFERRED DEPTH PREPASS (UE: the landscape is an occluder the depth pass draws under every
        // r.EarlyZPass mode that runs one, whatever that mode admits of the meshes). Set per frame by
        // SceneRenderer before "Deferred: Masked Depth Prepass" from its own rule (SceneRenderer::OnUpdate), not
        // from the meshes' mode: the meshes' Masked and All both leave the ground in the prepass. false leaves
        // "TerrainGBuffer" writing its own depth.
        void SetDepthPrepass( const bool prepass )
        {
            m_DepthPrepass = prepass;
        }
        // Whether this frame's deferred G-buffer draws the ground over its own depth prepass: the early-Z pass
        // runs and both prepassed pipelines exist. "Deferred: Terrain Depth Prepass" is added exactly then.
        [[nodiscard]] bool PrepassesGBuffer() const;

        // RenderPipeline.LandscapeDicePoolCache (GPU-TERRAIN-HZB), set per frame by SceneRenderer::OnUpdate: true
        // = the dice pool is kept across frames and re-evaluated only when its jobs' keys change; false = a
        // transient evaluated every frame (the old path, the A/B). Turning it off drops the kept pool.
        // Textures.LandscapeVirtualTexture* (LANDSCAPE-RVT), set per frame by SceneRenderer::OnUpdate.
        void SetVirtualTextureQuality( const LandscapeVirtualTextureQuality& quality ) noexcept
        {
            m_VirtualTexture.SetQuality( quality );
        }
        // LANDSCAPE-RVT (UE Runtime Virtual Texture for landscape): after the dice cull, before the G-buffer pass is
        // declared - the RVT's feedback, invalidation and page render over this frame's queued tiles (their rows
        // with the per-frame view fields zeroed). @p enabled = the deferred path and not a scene capture; otherwise
        // DeclareGBufferDraws binds the disabled header and TerrainGBuffer blends per pixel.
        [[nodiscard]] Common::BoolResultStr AddVirtualTexturePasses( RDG::Builder& graph, FrameTextures& textures,
                                                                     const ViewFrame& frame, bool enabled );

        void SetDicePoolCache( const bool cache ) noexcept
        {
            if ( !cache )
                m_DicePoolKeysValid = false;
            m_DicePoolCache = cache;
        }

        // The height error, in screen pixels, the main camera's section LOD may show (CameraSectionLods; UE Nanite's
        // 1 px target, Lindstrom's screen-space error): a section's grid is the coarsest whose largest height
        // error projects under it. Scalability ViewDistance.LandscapeGridErrorPercent / 100 (100 % = 1 px).
        void SetGridErrorPixels( const float pixels )
        {
            m_GridErrorPixels = pixels;
        }
        // THE WIREFRAME VIEW (DebugViewState::WireframeMode, as MeshRenderer::SetWireframe): the forward base pass
        // draws through the line-polygon twin of its pipeline, writing its own depth, and the depth prepass draws
        // no ground. In a player's build the argument is dropped: nothing there can set the flag
        // (ShippingPipelines).
        void SetWireframe( [[maybe_unused]] bool enabled )
        {
#if DESERT_DEV_INSTRUMENTS
            m_Wireframe = enabled;
#endif
        }
        [[nodiscard]] bool WireframeView() const
        {
#if DESERT_DEV_INSTRUMENTS
            return m_Wireframe;
#else
            return false;
#endif
        }

        [[nodiscard]] bool CastsShadowThisFrame() const override
        {
            return !m_Queue.empty();
        }
        // The terrain part of SceneRenderer::LocalShadowMapsRead / SunCascadesRead: this frame shades a queued
        // terrain with the Forward program (render path Forward; in Deferred the terrain is in the G-buffer and
        // the composite reads the screen masks) and that program samples @p textureName.
        [[nodiscard]] bool ForwardReadsTexture( std::string_view textureName ) const;
        // The tiles whose ground (XZ) footprint the light reaches, each by what its depth is made of: placement,
        // LOD (the light's, LocalShadowCasterLight — not the camera's, so a moving camera keeps the cache),
        // holes, and the revisions of its two maps' texels. Resolved by PrepareFrame for this frame's lights.
        [[nodiscard]] std::optional<uint64_t>
                               LocalShadowSignature( const LocalShadowCasterLight& light ) const override;
        // The tiles cascade view @p view draws (ShadowViewDraws: the camera's tiles and LOD at the cascade's
        // dicing), each by every input of its depth: its whole instance row and vertex count, its heightmap and
        // weightmap with their texels' revisions, and the frame's dice pool those rows read (every pooled row,
        // its maps and the layer heights array's device generation, so a streamed mip redraws). Resolved by
        // PrepareLocalShadowViews for this frame; the hash of nothing when no tile is queued.
        [[nodiscard]] std::optional<uint64_t> CascadeShadowSignature( uint32_t view ) const override;
        [[nodiscard]] std::optional<uint64_t>
        CascadeShadowContent( uint32_t view, const glm::mat4& casterViewProj ) const override;
        [[nodiscard]] uint32_t DeclareShadowView( RenderPassDeclaration& declared, uint32_t view ) override;
        [[nodiscard]] Common::BoolResultStr RecordShadowView( const RDG::PassContext& context, uint32_t view,
                                                              uint32_t firstBlock, const glm::mat4& casterViewProj,
                                                              const CascadeCasterBias&   bias,
                                                              std::span<const glm::mat4> region ) override;

        void AppendVirtualShadowEntries( std::vector<ShadowCasterEntry>& entries ) const override;
        [[nodiscard]] uint32_t DeclareVirtualShadow( RDG::PassBuilder&                   pass,
                                                     const VirtualShadowBlockParameters& parameters ) override;
        void AppendVirtualShadowDraws( std::vector<VirtualShadowCasterDraw>& draws ) const override;
        [[nodiscard]] Common::BoolResultStr
        RecordVirtualShadow( const RDG::PassContext& context, uint32_t firstBlock, const glm::mat4& levelViewProj,
                             RDG::BufferRef arguments, uint32_t firstRecord ) override;

        void Submit( const TerrainDrawData& data )
        {
            m_Queue.push_back( data );
        }

        // This frame's tiles and, parallel to them, the row PrepareFrame packed for each (LOD, borders, frame):
        // what the view's ray-tracing landscape (LandscapeRayTracing) builds its BLAS from.
        [[nodiscard]] std::span<const TerrainDrawData> GetQueue() const
        {
            return m_Queue;
        }
        [[nodiscard]] std::span<const TerrainInstance> GetFrameInstances() const
        {
            return m_FrameInstances;
        }
        // ...and the landscape material each tile drew with (its row after the defaults and the tile's overrides,
        // its layer inputs' maps): the landscape's ray tracing hit group shades a hit with the raster's own
        // ground.
        [[nodiscard]] std::span<const TerrainFrameMaterial> GetFrameMaterials() const
        {
            return m_FrameMaterials;
        }

        // THE WORLD WAS TORN DOWN (SceneRenderer::ReleaseWorldResources): the landscape materials and their layer
        // arrays belong to the old world's landscapes. Kept, a reopen of the same scene rebuilt every array from
        // its re-read textures while the old ones were still owed deletion (FIELD-MEM p3: 4 x 64.5 MB twice).
        void ReleaseWorldCaches()
        {
            ClearQueue();
            // The pooled group slots and the tile proxies name the sets and the layer inputs below: they go first.
            m_FrameGroupPool.clear();
            m_TileProxies.clear();
            m_LightDrawCache.clear(); // its draws name the old world's groups
            m_Materials.clear();
            m_LayerInputs.clear();
            // The runtime virtual texture's grow-only square covers the old world's tiles: kept, a new world whose
            // tiles fall inside it was never laid out for them (WATER-AFTER-LOADALL: untextured Shore ground).
            m_VirtualTexture.ReleaseWorld();
        }

        void ClearQueue()
        {
            m_Queue.clear();
            m_FrameInstances.clear();
            m_FrameMaterials.clear();
            // The group slots go back to the pool with their vectors' capacity; the next PrepareFrame takes them.
            std::swap( m_FrameGroups, m_FrameGroupPool );
            m_FrameGroups.clear();
            m_FrameDraws.clear();
            m_ViewDraws.clear();
            ReleaseShadowDrawLists();
        }

    private:
        // One texture set's materials, one per program. Textures are the materials' identity (see
        // TerrainTextureKey), so each program needs its own copy of the set.
        struct ProgramMaterials
        {
            std::unique_ptr<DataDrivenMaterial> Forward;
            // Forward's DESERT_LOCAL_SHADOW_VSM permutation (Shadows.Method VirtualMaps: the view's virtual shadow
            // map in place of the atlas), made on the first frame that draws with it.
            std::unique_ptr<DataDrivenMaterial> ForwardVsm;
            std::unique_ptr<DataDrivenMaterial> GBuffer;
            // TerrainDepth.shader: the forward view's depth prepass (the same vertex stage as Forward).
            std::unique_ptr<DataDrivenMaterial> Depth;
            std::unique_ptr<DataDrivenMaterial> Shadow;
            // TerrainVirtualShadow.shader: the virtual shadow map's caster (the same vertex stage as Shadow).
            std::unique_ptr<DataDrivenMaterial> VirtualShadow;

            // What the surface program's params were last written from (ApplyDefaults + the overrides' params):
            // written again only when another overrides object (a new material revision), another surface
            // program (render path, VSM permutation) or a recompiled program (its code generation) reaches the
            // set. Nothing else writes those params, so the row keeps them from frame to frame.
            std::shared_ptr<const MaterialOverrides> AppliedOverrides;
            const DataDrivenMaterial*                AppliedSurface    = nullptr;
            uint64_t                                 AppliedGeneration = 0u;
            // The PrepareFrame (m_PrepareSerial) the set's group opened in, and that group's index: a tile finds
            // its group with no key.
            uint64_t GroupFrame = 0u;
            size_t   GroupIndex = 0u;

            // THE SURFACE ROW'S SLOTS (UE FMaterialRenderProxy: a parameter's offset is resolved once per shader
            // map): the row slot of every value the frame material and the displacement read
            // (TerrainRenderer.cpp kTerrainRowSlotNames), found by name once per surface program layout - the
            // program, its identity and code generation, the layout and the row's size - never per tile.
            // kNoTerrainRowSlot: the program declares no such numeric parameter (MaterialBinder::ReadRowParam's
            // empty), read as zero.
            struct RowSlots
            {
                bool                                       Resolved   = false;
                const DataDrivenMaterial*                  Surface    = nullptr;
                uint64_t                                   Serial     = 0u;
                uint64_t                                   Generation = 0u;
                const Core::Formats::MaterialLayout*       Layout     = nullptr;
                const Core::Formats::MaterialLayoutParam*  Params     = nullptr;
                size_t                                     ParamCount = 0u;
                size_t                                     RowSize    = 0u;
                std::array<uint32_t, kTerrainRowSlotCount> Slots{};
            } Slots;
            // What the surface row's values resolve to (TerrainRowValuesOf), cached by the row's revision
            // (DataDrivenMaterial::GetParamRowView: process-unique, it moves with every value and texture slot
            // written) and the slot table it was read through: recomputed only when one of them moved.
            bool                      ValuesValid    = false;
            const DataDrivenMaterial* ValuesSurface  = nullptr;
            uint64_t                  ValuesRevision = 0u;
            TerrainRowValues          Values;

            // THE GROUP'S BOUND TEXTURES (UE FLandscapeComponentSceneProxy: its bindings persist): every input the
            // group's SetTexture block binds from, as it last bound them. A group whose inputs equal these binds
            // nothing (every SetTexture of an equal image is no write: Texture2DProperty::SetImage).
            struct BoundTextures
            {
                bool                                              Valid   = false;
                const DataDrivenMaterial*                         Surface = nullptr;
                std::shared_ptr<const MaterialOverrides>          Overrides;
                std::vector<const Image2D*>                       Samplers; // per TileProxy::Samplers entry
                std::array<const Image2D*, kTerrainLayerMapKinds> Arrays{};
                std::array<std::string, kTerrainLayerMapKinds>    ArrayNames{};
                const Image2D*                                    Heightmap = nullptr;
                const Image2D*                                    Weightmap = nullptr;
            } Bound;
            // FPS-MAT-HANDLES3, THE GROUP'S TEXTURE HANDLES (UE FShaderResourceParameter: bound once per shader
            // map): the Texture2D properties the SetTexture block above binds, resolved by name once per
            // (layout stamp, executor, name) - DataDrivenMaterial::SetTexture( MaterialTextureHandle&, ... ) - and
            // bound through the kept property otherwise. The casters are Shadow, VirtualShadow, Depth in that
            // order; the surface's Overrides samplers use the surface's own OverrideTextureHandle( index ).
            struct TextureHandles
            {
                MaterialTextureHandle                                    SurfaceHeightmap;
                MaterialTextureHandle                                    SurfaceWeightmap;
                std::array<MaterialTextureHandle, 3>                     CasterHeightmap;
                std::array<MaterialTextureHandle, 3>                     CasterWeightmap;
                std::array<MaterialTextureHandle, kTerrainLayerMapKinds> LayerArrays;
            } Handles;

            // FPS-CPU2-TAILS, THE GROUP'S ROW BLOCKS (UE: a shader's uniform-buffer slots are resolved once per
            // shader map): each program's Materials[] and TerrainInstances storage-buffer properties, in the
            // order surface, Shadow, VirtualShadow, Depth, found by name once per (program, serial, code
            // generation) - a recompile rebuilds a material's properties. Null: the program declares no block.
            struct RowBlocks
            {
                std::array<const DataDrivenMaterial*, 4> Programs{};
                std::array<uint64_t, 4>                  Serials{};
                std::array<uint64_t, 4>                  Generations{};
                std::array<StorageBufferProperty*, 4>    Params{};
                std::array<StorageBufferProperty*, 4>    Instances{};
                bool                                     Valid = false;
            } Blocks;
            // THE GROUP'S LAST UPLOAD per block (UE FRDGBuilder: an upload of unchanged contents is skipped): the
            // bytes, the buffer they went to and their version. A new version is taken when the bytes or the
            // buffer change; a frame-in-flight copy that already holds the version
            // (StorageBuffer::ActiveAppliedVersion) is not written again. Only this group writes its buffers
            // (ShareGroupRows), so the version is the copy's contents.
            struct RowUpload
            {
                std::vector<std::byte>                Bytes;
                const ShaderResources::StorageBuffer* Target  = nullptr;
                uint64_t                              Version = 0u;
            };
            RowUpload ParamUpload;
            RowUpload InstanceUpload;
        };

        // A frame's terrains sharing one texture set. m_Materials owns the set; the group points at it and at its
        // key (the map is node-based, so both stay put until ReleaseWorldCaches).
        struct FrameGroup
        {
            const std::string*           Key       = nullptr;
            ProgramMaterials*            Materials = nullptr;
            std::vector<glm::vec4>       ParamRows;
            std::vector<TerrainInstance> Instances;
            // The group's layer inputs (m_LayerInputs, keyed by the material's own textures, which the group key
            // contains): resolved once per frame by the tile that opened the group; every other tile of the group
            // and every light's row read them through this, with no TerrainTextureKey of their own.
            TerrainLayerInputs* Layers = nullptr;
        };

        // ONE TILE'S PERSISTENT PROXY (UE: FLandscapeComponentSceneProxy lives in the scene and is rebuilt only when
        // its component changes), by the tile's entity (m_TileProxies). It holds what PrepareFrame used to derive
        // from strings on every frame: the tile's texture set (TerrainTextureKey, spelled only on a rebuild), its
        // layer inputs and the override textures that are samplers of the surface program. Rebuilt when any
        // revision below moved; the frame only reads it. A tile whose heightmap died leaves (owner liveness).
        struct TileProxy
        {
            // The revision: the root's overrides object (one per material revision), the two maps' identity
            // (owner, so a freed and reallocated image at the same address is a new one) and their pixel
            // revisions, the render path and the forward VSM permutation (they pick the surface program).
            std::shared_ptr<const MaterialOverrides> Overrides;
            std::weak_ptr<Image2D>                   Heightmap;
            std::weak_ptr<Image2D>                   Weightmap;
            uint64_t                                 HeightRevision = 0u;
            uint64_t                                 WeightRevision = 0u;
            bool                                     Deferred       = false;
            bool                                     ForwardVirtual = false;

            const std::string*  Key       = nullptr; // m_Materials' key of the set
            ProgramMaterials*   Materials = nullptr;
            TerrainLayerInputs* Layers    = nullptr;
            std::string         LayerTag; // UpdateTerrainLayerInputs' name of the material in an error
            // Indices into Overrides->Textures of the samplers the surface program binds (the layer inputs' maps
            // and layer infos reach the shader through the arrays instead).
            std::vector<uint32_t> Samplers;
        };
        // @p tile's proxy, rebuilt first when one of its revisions moved.
        const TileProxy& ProxyOf( const TerrainDrawData& tile, bool deferred );

        struct FrameDraw
        {
            size_t   Group       = 0;
            uint32_t Row         = 0; // names BOTH the param row and the instance row
            uint32_t VertexCount = 0; // the procedural decode's whole draw (the virtual shadow map's records)
            // What RecordDraws draws instead (TERRAIN-GPU-2): the dice rings procedurally, the other cells through
            // the grid's shared index buffer (m_GridIndices[Split.Cells]).
            LandscapeDrawSplit Split;
            // TERRAIN-DICE-CULL: a camera draw's first indirect record of m_DiceCullArgs (kLandscapeDiceLevels of
            // them, one a ring level) when its rings are culled (QueueDiceCull); kNoDiceCull = the decode.
            uint32_t DiceCull = ~0u;
        };
        static constexpr uint32_t kNoDiceCull = ~0u;
        // TERRAIN-DICE-CULL: @p view (a camera draw of diced row @p row, whose corner nodes start at @p
        // firstCorner in the pool) gets its cull job: the row's list range (DicePool.z) and its records.
        void QueueDiceCull( FrameDraw& view, TerrainInstance& row, uint32_t firstCorner );
        // The camera rasters' indirect records, when this frame's cull ran (else none: the procedural rings).
        [[nodiscard]] RDG::BufferRef CameraDiceCullArgs() const;
        // Reads the census slot @p frameIndex comes back to and logs "[Terrain] triangles in view" when it moved.
        void ReportDiceCullCensus( uint64_t frameIndex );
        // @p draw with its split for row @p row at grid LOD @p gridLod of a @p quadsPerTile tile. CPU only (it
        // runs in PrepareTileRows' task too): a grid with no index buffer yet is noted in m_MissingGridCells, and
        // MakeMissingGridIndices makes it on the render thread before any graph records a draw of it.
        void SplitDraw( FrameDraw& draw, uint32_t quadsPerTile, uint32_t gridLod, const TerrainInstance& row );
        // The shared index buffer of the @p cells-a-side grid (LandscapeGridIndices), made and uploaded on first
        // use, before any graph records a draw of it; an error is logged and the draws of that grid refuse.
        void EnsureGridIndices( uint32_t cells );
        // The grids SplitDraw met with no index buffer (each once), and the render-thread step that makes them
        // (FinishPrepare, the end of PrepareLocalShadowViews). m_GridIndices is only READ while a task runs.
        std::vector<uint32_t> m_MissingGridCells;
        void                  NoteGridCells( uint32_t cells );
        void                  MakeMissingGridIndices();

        // One point/spot light's terrain draws (PrepareFrame): the tiles in its reach, each at the LOD the light
        // asks for (its rows follow the camera's in the group buffers), and the key of what they draw.
        struct LocalLightDraws
        {
            LocalShadowCasterLight Light;
            std::vector<FrameDraw> Draws;
            uint64_t               Signature = 0;
        };

        // The draws shadow view @p view records: its light's (a local view), else its cascade's (the camera's
        // tiles and LOD - the receivers' vertices, so a shadow cannot swim against its caster - diced no finer
        // than the cascade's texels resolve; a movable layer view draws its cascade's).
        [[nodiscard]] const std::vector<FrameDraw>& ShadowViewDraws( uint32_t view ) const;

        // The executors of @p program's material of every frame group, in group order: a node drawing the
        // terrain declares one binding block per entry (block firstBlock + group), and RecordDraws records group
        // g's draws through block firstBlock + g. @p shadowSlope (RecordDraws): a light view's slope term (bias,
        // clamp), the push field ShadowSlope of the shadow programs; nullopt for a program without it.
        // The culled records a virtual shadow map level draws the tiles from (RecordVirtualShadow): tile k's at
        // record FirstRecord + k of Arguments.
        struct VirtualShadowIndirect
        {
            RDG::BufferRef Arguments;
            uint32_t       FirstRecord = 0;
        };

        // CPU-FRAME-ARENA 3: a view over m_FrameGroups yielding each group's executor of one program - no vector
        // per node setup. Valid until the frame's groups change (ClearQueue / PrepareFrame); a setup uses it at
        // once.
        class GroupExecutorRange
        {
        public:
            using Program = std::unique_ptr<DataDrivenMaterial> ProgramMaterials::*;
            class Iterator
            {
            public:
                Iterator( const FrameGroup* group, const Program program ) noexcept
                     : m_Group( group ), m_Program( program )
                {
                }
                [[nodiscard]] const MaterialExecutor* operator*() const; // TerrainRenderer.cpp
                Iterator&                             operator++() noexcept
                {
                    ++m_Group;
                    return *this;
                }
                [[nodiscard]] bool operator!=( const Iterator& other ) const noexcept
                {
                    return m_Group != other.m_Group;
                }

            private:
                const FrameGroup* m_Group;
                Program           m_Program;
            };
            GroupExecutorRange( const std::vector<FrameGroup>& groups, const Program program ) noexcept
                 : m_Groups( &groups ), m_Program( program )
            {
            }
            [[nodiscard]] Iterator begin() const noexcept
            {
                return Iterator( m_Groups->data(), m_Program );
            }
            [[nodiscard]] Iterator end() const noexcept
            {
                return Iterator( m_Groups->data() + m_Groups->size(), m_Program );
            }
            [[nodiscard]] size_t size() const noexcept
            {
                return m_Groups->size();
            }

        private:
            const std::vector<FrameGroup>* m_Groups;
            Program                        m_Program;
        };
        [[nodiscard]] GroupExecutorRange
        GroupExecutors( std::unique_ptr<DataDrivenMaterial> ProgramMaterials::*program ) const;

        [[nodiscard]] Common::BoolResultStr
        RecordDraws( const RDG::PassContext& context, uint32_t firstBlock, const GraphicsPipeline& pipeline,
                     std::unique_ptr<DataDrivenMaterial> ProgramMaterials::*program,
                     const glm::mat4& clipFromWorld, const std::vector<FrameDraw>& draws,
                     const std::optional<glm::vec2>&             shadowSlope = std::nullopt,
                     const std::optional<VirtualShadowIndirect>& indirect    = std::nullopt,
                     RDG::BufferRef diceCull = {}, const GraphicsPipeline* solidPipeline = nullptr );
        // Whether row @p row's tile can discard in a hole: it has layers (its weightmap is bound) and a visibility
        // layer - TerrainCasterHole.glslh's test, on the CPU. A row without one never discards.
        [[nodiscard]] static bool RowHasHoles( const TerrainInstance& row ) noexcept;

        std::shared_ptr<GraphicsPipeline> m_Pipeline;
        // The forward program's DESERT_LOCAL_SHADOW_VSM permutation, built on the first frame whose local shadows
        // are virtual (SceneRenderer::LocalShadowsAreVirtual); a refusal is logged once and kept.
        std::shared_ptr<GraphicsPipeline> m_PipelineVsm;
        bool                              m_PipelineVsmRefused = false;
        // This frame's forward program (PrepareFrame): the VSM permutation while the local shadows are virtual.
        bool m_ForwardVirtual = false;
        bool m_ForwardRefused = false; // VirtualMaps asked for, its permutation refused: no forward terrain
        // Builds m_PipelineVsm on first use; false (said once) when the permutation or its pipeline is refused.
        [[nodiscard]] bool EnsureForwardVsmPipeline();
        using ProgramSlot = std::unique_ptr<DataDrivenMaterial> ProgramMaterials::*;
        [[nodiscard]] ProgramSlot ForwardProgram() const
        {
            return m_ForwardVirtual ? &ProgramMaterials::ForwardVsm : &ProgramMaterials::Forward;
        }
        [[nodiscard]] const std::shared_ptr<GraphicsPipeline>& ForwardPipeline() const
        {
            return m_ForwardVirtual ? m_PipelineVsm : m_Pipeline;
        }
        // The pipeline the base pass records with: ForwardPipeline(), or under the wireframe view its line-polygon
        // twin (built on first use from the same spec; a refusal is said once and the solid pipeline draws).
        [[nodiscard]] GraphicsPipeline* BasePassPipeline();
        float                             m_GridErrorPixels = 1.0f; // SetGridErrorPixels
#if DESERT_DEV_INSTRUMENTS
        bool                              m_Wireframe = false;
        std::shared_ptr<GraphicsPipeline> m_WireframePipeline;    // twin of m_Pipeline
        std::shared_ptr<GraphicsPipeline> m_WireframeVsmPipeline; // twin of m_PipelineVsm
        bool                              m_WireframeRefused = false;
#endif
        std::shared_ptr<GraphicsPipeline> m_GBufferPipeline; // writes its own depth (no depth prepass)
        // The G-buffer program over the ground's own depth prepass (PrepassesGBuffer): its
        // GBufferDepthEqualVariant, EQUAL, no depth write, no hole discard, early fragment tests.
        std::shared_ptr<GraphicsPipeline> m_GBufferPrepassedPipeline;
        std::shared_ptr<GraphicsPipeline> m_DepthPipeline; // the forward depth prepass's (SceneDepthLayout)
        // The deferred depth prepass's (GBufferDepthLayout): TerrainDepth.shader into the G-buffer depth.
        std::shared_ptr<GraphicsPipeline>     m_GBufferDepthPipeline;
        // The no-holes twins of m_DepthPipeline / m_GBufferDepthPipeline (DepthNoHolesVariant): the same layouts
        // and declarations, the depth test before the fragment stage. Built on the first frame without holes; a
        // refused permutation is logged once and the frame keeps the discarding program (still exact).
        std::shared_ptr<GraphicsPipeline> m_DepthNoHolesPipeline;
        std::shared_ptr<GraphicsPipeline> m_GBufferDepthNoHolesPipeline;
        bool                              m_DepthNoHolesRefused = false;
        // Whether a tile of this frame's m_Queue has no visibility layer (PrepareFrame), so the early-tested twin
        // is needed. FPS-TERRAIN-PREPASS (UE: the depth pass picks the depth-only shader per landscape component -
        // a component without a visibility mask is opaque, early-Z, whatever its neighbours have): the holed tiles
        // keep the discarding program in the same frame (RecordDraws' solidPipeline).
        bool                                  m_FrameHasSolidTiles = false;
        void                                  EnsureDepthNoHolesPipelines();
        bool                                  m_DepthPrepass = false; // SetDepthPrepass
        // The pipeline the view's depth prepass declares its blocks with and records its holed tiles with this
        // frame: the forward one, the deferred one under PrepassesGBuffer, or nullptr when the frame's path does
        // not prepass the ground. Every tile when ViewDepthSolidPipeline is nullptr.
        [[nodiscard]] const GraphicsPipeline* ViewDepthPipeline() const;
        // The early-tested twin of ViewDepthPipeline (DESERT_TERRAIN_NO_HOLES, same layout) the prepass records
        // its tiles WITHOUT a visibility layer with (RowHasHoles), first; nullptr when it is not built (refused,
        // or no such tile queued) or ViewDepthPipeline is nullptr.
        [[nodiscard]] const GraphicsPipeline* ViewDepthSolidPipeline() const;
        // The pipeline "TerrainGBuffer" records with this frame: the prepassed twin under PrepassesGBuffer.
        [[nodiscard]] const GraphicsPipeline* GBufferPassPipeline() const;
        std::shared_ptr<GraphicsPipeline> m_ShadowPipeline;
        // m_ShadowPipeline with depth clamp: a sun cascade's terrain, pancaked (EnsureShadowPipeline,
        // RecordShadowView).
        std::shared_ptr<GraphicsPipeline> m_CascadeShadowPipeline;
        // The virtual shadow map's caster: no attachment, no depth test, depth clamp (the mesh renderer's VSM
        // casters' state). Built on the first level that draws the terrain; a refusal is logged once and kept.
        [[nodiscard]] const GraphicsPipeline* VirtualShadowPipeline();
        std::shared_ptr<GraphicsPipeline>     m_VirtualShadowPipeline;
        bool                                  m_VirtualShadowRefused = false;
        ShaderBindingLayoutCache              m_VirtualShadowLayout;

        // Each program's block layout, keyed on the shader of the pipeline its draws record with (kept, not
        // re-derived per frame; a reload re-derives it).
        ShaderBindingLayoutCache m_ForwardLayout;
        ShaderBindingLayoutCache m_ForwardVsmLayout;
        ShaderBindingLayoutCache m_GBufferLayout;
        ShaderBindingLayoutCache m_DepthLayout;
        ShaderBindingLayoutCache m_ShadowLayout;

        std::unordered_map<std::string, ProgramMaterials> m_Materials;
        // The landscape materials' layer inputs (their texture arrays), by the material's texture key: shared
        // by every tile of a landscape, kept between frames so an array is copied only when its sources change.
        std::unordered_map<std::string, TerrainLayerInputs> m_LayerInputs;
        std::shared_ptr<Image2D>                            m_EmptyLayerArray; // CreateTerrainEmptyLayerArray

        std::vector<TerrainDrawData>      m_Queue;
        std::vector<TerrainInstance> m_FrameInstances; // parallel to m_Queue after PrepareFrame
        std::vector<TerrainFrameMaterial> m_FrameMaterials; // parallel to m_Queue after PrepareFrame
        std::vector<FrameGroup>      m_FrameGroups;
        // The previous frame's group slots between ClearQueue and the next PrepareFrame: their vectors keep their
        // capacity, so a frame opens its groups with no allocation.
        std::vector<FrameGroup> m_FrameGroupPool;
        // PrepareFrame's per-frame scratch, cleared and refilled with its capacity kept (no allocation on a frame
        // whose counts did not grow): the group's resolved sampler images (compared with
        // ProgramMaterials::Bound), each landscape's dice slab (OriginX, OriginZ, BaseY, SpacingCm -> lowest and
        // highest sample), and the tiles' section LODs (camera and per light; TileLodTable in the .cpp).
        std::vector<const Image2D*>                             m_GroupSamplerScratch;
        std::vector<std::pair<std::array<float, 4>, glm::vec2>> m_DiceSlabs;
        std::vector<TerrainTileLodEntry> m_TileLods;
        std::vector<TerrainTileLodEntry> m_LightTileLods;
        // PrepareFrame's hand-over to PrepareTileRows, one per queued tile in queue order: the tile's group, its
        // layer inputs (a value of m_LayerInputs: node-stable, nothing inserts between the two steps) and a COPY
        // of its row values - RowValuesOf's answer lives in ProgramMaterials::Values, which the next tile of the
        // same group overwrites.
        struct TileSetup
        {
            size_t                    Group  = 0;
            const TerrainLayerInputs* Layers = nullptr;
            TerrainRowValues          Values;
        };
        std::vector<TileSetup> m_TileSetups;
        // What PrepareFrame read from the scene renderer for PrepareTileRows (the task reads no other system): the
        // view's height in pixels, the displacement dicing rate, whether the frame needs the virtual shadow map's
        // rows, and the fallback weightmap a tile without one hands its dice pool job.
        uint32_t               m_PrepareViewHeight = 0u;
        int                    m_PrepareDicingRate = 0;
        bool                   m_PrepareVsmRows    = false;
        std::shared_ptr<Image> m_PrepareFallbackWeightmap;
        // The shadow views' draw lists of earlier frames (cascades', lights'), cleared, kept for their capacity:
        // PrepareLocalShadowViews takes one per list instead of growing a fresh vector.
        std::vector<std::vector<FrameDraw>> m_DrawListPool;
        // Returns every cascade's and light's draw list to m_DrawListPool and empties both.
        void                                 ReleaseShadowDrawLists();
        [[nodiscard]] std::vector<FrameDraw> TakeDrawList();
        // The surface row's values for this tile (TerrainRowValuesOf): the slot table resolved once per layout,
        // the values once per row revision, both kept in @p materials.
        const TerrainRowValues& RowValuesOf( ProgramMaterials& materials, const DataDrivenMaterial& surface,
                                             const DataDrivenMaterial::ParamRowView& row );
        // The group's row-block properties for this frame's @p surface (ProgramMaterials::RowBlocks): resolved by
        // name only when a program, its serial or its code generation moved.
        const ProgramMaterials::RowBlocks& RowBlocksOf( ProgramMaterials& materials, DataDrivenMaterial* surface );
        // ONE UPLOAD PER GROUP with the unchanged-contents skip of ProgramMaterials::RowUpload:
        // the first non-null block of @p blocks takes @p bytes bytes, every later one reads its buffer.
        static void UploadGroupRows( ProgramMaterials::RowUpload&                 upload,
                                     const std::array<StorageBufferProperty*, 4>& blocks, const void* data,
                                     uint32_t bytes );
        // Every tile's persistent proxy (TileProxy), by entity.
        std::unordered_map<uint32_t, TileProxy> m_TileProxies;
        // Counts PrepareFrame calls: ProgramMaterials::GroupFrame names the frame a set's group opened in.
        uint64_t m_PrepareSerial = 0u;
        std::vector<FrameDraw>       m_FrameDraws;
        // THE CAMERA'S DRAWS (UE: every landscape component is a primitive the view's frustum culls): the tiles of
        // m_FrameDraws whose displaced box meets the camera's frustum, in queue order - what the camera's own
        // rasters draw (TerrainGBuffer, the forward depth prepass and base pass). The casters, the dice pool and
        // the virtual shadow map keep m_FrameDraws: a tile outside the view still casts into it.
        std::vector<FrameDraw>       m_ViewDraws;
        // The triangle count of m_ViewDraws PrepareFrame last logged (TERRAIN-LOD-1's census of the ground).
        uint64_t m_LoggedViewTriangles = 0u;
        // THE VIRTUAL SHADOW MAP'S CASTER (TURN-CACHE-2; UE: a cached VSM page is invalidated by a caster change,
        // never by the camera's step): per queued tile, under Shadows.Method VirtualMaps, the row and draw "VSM:
        // Raster" draws - the camera's tile, LOD and dice rings, with the displacement faded from m_VsmAnchor
        // instead of the eye (LandscapeVirtualShadowRow). Its own dice-pool job evaluates it; its signature
        // (AppendVirtualShadowEntries) moves with the anchor, not the eye. Empty when the frame's shadows are not
        // virtual.
        std::vector<FrameDraw>       m_VsmDraws;
        std::vector<TerrainInstance> m_VsmInstances;
        // The point the virtual shadow map's displacement fade is measured from: the eye where it last left
        // kLandscapeVsmAnchorReachCm of the anchor (PrepareVirtualShadowRows). Every eye within the reach sees a
        // surface at or above the caster's (the shader's lower envelope), so the cached pages hold while it walks.
        glm::vec3 m_VsmAnchor{ 0.0f };
        bool      m_VsmAnchored = false;
        // The rows above for this frame's eye @p eye; @p diceWidthPerCm is DiceWindow.w (DicingRate pixels' width
        // in cm per cm of distance). After PrepareFrame's camera rows, so a group's instance rows past its param
        // rows are casters' only.
        void                         PrepareVirtualShadowRows( const glm::vec3& eye, float diceWidthPerCm );
        std::vector<LocalLightDraws> m_LocalLightDraws; // this frame's point/spot lights, PrepareFrame

        // FPS-CPU2-TAILS, A LIGHT'S TERRAIN DRAWS CACHED (UE: cached shadow-depth mesh draw commands, rebuilt when
        // the primitive or the light changes): what PrepareLocalShadowViews derived for one light - its draws (Row
        // left to the replay), their instance rows and their signature - keyed on the light's LOD view, its reach
        // and the queue key (LightQueueKey: every input of a light's rows besides its own view). A light whose key
        // equals an entry's replays it: its rows go after this frame's camera rows with no LOD, row or hash work.
        struct LightDrawCacheEntry
        {
            glm::vec3                    Origin{ 0.0f };
            glm::mat4                    Projection{ 1.0f };
            float                        Reach     = 0.0f;
            uint64_t                     QueueKey  = 0u;
            uint64_t                     Signature = 0u;
            uint64_t                     UsedFrame = 0u; // m_PrepareSerial of its last use
            std::vector<FrameDraw>       Draws;
            std::vector<TerrainInstance> Rows; // parallel to Draws
        };
        // Entries persist across frames, cleared and refilled with their capacity kept (a light that moved takes
        // an entry no light of this frame used).
        std::vector<LightDrawCacheEntry> m_LightDrawCache;
        // Per-frame scratch, capacity kept: every queued tile's row with no LOD (LandscapeInstance's light
        // independent half, parallel to m_Queue) and each light's cache entry (parallel to m_LocalLightDraws).
        std::vector<TerrainInstance> m_LightBaseRows;
        std::vector<size_t>          m_LightCacheSlots;
        // The base rows of m_Queue for this frame and the key of every input a light's rows read besides its own
        // view: the base rows, the tiles' groups, their heightmaps and weightmaps and those maps' revisions.
        uint64_t LightQueueKey();
        // Per sun cascade view (PrepareLocalShadowViews): the camera's draws at the cascade's dicing; empty for a
        // view with no cascade this frame.
        std::vector<std::vector<FrameDraw>> m_CascadeDraws;

        // THE DICE POOL (AddDicePoolPass): per diced camera row of the frame, what its compute reads; the row's
        // DicePool.x is its first vertex. m_DicePool is this frame's graph buffer, bound by every terrain draw.
        struct DicePoolJob
        {
            TerrainInstance          Row;
            std::shared_ptr<Image2D> Heightmap;
            std::shared_ptr<Image>   Weightmap; // the fallback when the tile has none
            bool                     HasWeightmap = false;
            std::shared_ptr<Image2D> LayerHeights;
            uint32_t                 Vertices = 0;
            // The row's corner nodes (LandscapeDicePoolCornerCount) and the first of them in the frame's corner
            // buffer (AddDicePoolPass).
            uint32_t Corners     = 0;
            uint32_t FirstCorner = 0;
            // The maps' texel revisions (sculpting and painting edit them in place): part of the pool's key.
            uint64_t HeightRevision = 0u;
            uint64_t WeightRevision = 0u;
        };
        std::vector<DicePoolJob>         m_DicePoolJobs;
        // GPU-TERRAIN-HZB, THE PERSISTENT DICE POOL (UE Landscape: displaced geometry kept until its inputs
        // change): everything one job's dispatch reads - its row, counts, ranges and maps (pointer, device
        // generation, texel revision). AddDicePoolPass evaluates the pool and its corner nodes into buffers that
        // outlive the graph and dispatches nothing on a frame whose keys equal the ones they were evaluated for.
        struct DicePoolKey
        {
            TerrainInstance Row;
            const void*     Heightmap        = nullptr;
            const void*     Weightmap        = nullptr;
            const void*     LayerHeights     = nullptr;
            uint64_t        HeightGeneration = 0u;
            uint64_t        WeightGeneration = 0u;
            uint64_t        LayerGeneration  = 0u;
            uint64_t        HeightRevision   = 0u;
            uint64_t        WeightRevision   = 0u;
            uint32_t        Vertices         = 0;
            uint32_t        Corners          = 0;
            uint32_t        FirstCorner      = 0;
        };
        [[nodiscard]] static bool SameDicePoolKey( const DicePoolKey& a, const DicePoolKey& b ) noexcept;
        // RenderPipeline.LandscapeDicePoolCache (SceneRenderer::OnUpdate): false = the old path, the pool a
        // transient evaluated every frame (the A/B and the rollback).
        bool                                            m_DicePoolCache = true;
        std::vector<DicePoolKey>                        m_DicePoolKeys;      // what the persistent pool holds
        std::vector<DicePoolKey>                        m_DicePoolFrameKeys; // this frame's (capacity reused)
        bool                                            m_DicePoolKeysValid = false;
        std::shared_ptr<ShaderResources::StorageBuffer> m_DicePoolBuffer;
        std::shared_ptr<ShaderResources::StorageBuffer> m_DicePoolCornerBuffer;
        RDG::ExternalBuffer                             m_DicePoolImport;
        RDG::ExternalBuffer                             m_DicePoolCornerImport;
        uint64_t                                        m_DicePoolBytes       = 0u; // m_DicePoolBuffer's size
        uint64_t                                        m_DicePoolCornerBytes = 0u;
        // The persistent pool and corner nodes in @p graph, (re)made when they are smaller than @p poolBytes /
        // @p cornerBytes (which drops the keys); sets m_DicePool and m_DicePoolCornerNodes.
        Common::BoolResultStr            ImportPersistentDicePool( RDG::Builder& graph, uint64_t poolBytes,
                                                                   uint64_t cornerBytes );
        uint32_t                         m_DicePoolVertices = 0;
        uint32_t                         m_DicePoolCorners  = 0;
        // Puts @p row's pooled vertices (@p pooled > 0, LandscapeDicePoolVertexCount) at the pool's end: sets its
        // DicePool.x and adds its job with tile @p t's maps and @p layers' height array.
        void PushDicePoolJob( TerrainInstance& row, const TerrainDrawData& t, const TerrainLayerInputs& layers,
                              uint32_t pooled );
        // THE GRIDS' SHARED INDEX BUFFERS (UE FLandscapeSharedBuffers), by cells a side: one per grid size any
        // tile has drawn at (a 255-quad landscape's eight LOD grids, 2.1 MB), kept for the renderer's life.
        // Written only on the render thread (MakeMissingGridIndices), read by SplitDraw and RecordDraws.
        std::unordered_map<uint32_t, std::shared_ptr<IndexBuffer>> m_GridIndices;
        RDG::BufferRef                   m_DicePool;
        RDG::BufferRef                   m_DicePoolCornerNodes; // this frame's corner nodes (AddDicePoolPass)
        std::shared_ptr<ComputePipeline> m_DicePoolPipeline;
        ShaderBindingLayoutCache         m_DicePoolLayout;

        // THE DICE CULL (AddDiceCullPass): per culled camera draw its row (DicePool.z = its first list entry),
        // the fade square's cells it tests and its corner nodes; m_DiceCullCells = the list's length (each job
        // kLandscapeDiceLevels x Cells), m_DiceCells / m_DiceCullArgs this frame's list and records (the list
        // bound by every terrain draw), m_DiceCulled = the cull ran (the camera's rasters draw the records).
        struct DiceCullJob
        {
            TerrainInstance Row;
            uint32_t        Cells       = 0;
            uint32_t        FirstCorner = 0;
            float           Reach       = 0.0f;
        };
        std::vector<DiceCullJob>         m_DiceCullJobs;
        uint32_t                         m_DiceCullCells = 0;
        RDG::BufferRef                   m_DiceCells;
        RDG::BufferRef                   m_DiceCullArgs;
        bool                             m_DiceCulled = false;
        std::shared_ptr<ComputePipeline> m_DiceCullPipeline;
        ShaderBindingLayoutCache         m_DiceCullLayout;
        // The census: per frame in flight the records read back and what the CPU knew of that frame.
        struct DiceCullCensus
        {
            RDG::ExternalBuffer Args;
            uint32_t            Jobs          = 0;
            uint64_t            Tested        = 0; // cells tested (every culled row's fade square)
            uint64_t            GridTriangles = 0; // the camera's undiced grid cells' (not culled here)
        };
        std::vector<DiceCullCensus> m_DiceCullCensus;
        uint64_t                    m_DiceCullGridTriangles = 0;
        uint64_t                    m_LoggedCulledTriangles = 0;
        // LANDSCAPE-RVT: the view's landscape runtime virtual texture (AddVirtualTexturePasses).
        LandscapeVirtualTexture m_VirtualTexture;
    };
} // namespace Desert::Graphic::System

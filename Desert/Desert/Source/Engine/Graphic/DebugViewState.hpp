#pragma once

#include <Common/Json/Json.hpp>

#include <glm/glm.hpp>

#include <optional>

namespace Desert::Graphic
{
    // Directional-shadow debug visualization (CSM). Off = normal lit; ShadowFactor = raw grayscale shadow
    // term; Cascades = tint each fragment by the cascade that shadows it (red/green/blue/yellow front→back).
    enum class ShadowDebugMode : int
    {
        Off = 0,
        ShadowFactor,
        Cascades,
    };

    // Deferred G-buffer debug visualization (UE-style buffer view). Off = normal lit; the others fill the
    // screen with a raw G-buffer channel so the deferred passes can be inspected. Only used in the Deferred path.
    enum class DeferredDebugMode : int
    {
        Off       = 0,
        Albedo    = 1,
        Normal    = 2,
        Metallic  = 3,
        Roughness = 4,
        AO        = 5,
        GI        = 6, // the GI method's diffuse indirect x the diffuse colour — for judging GI in isolation;
                       // drawn by "Debug: Indirect" after the temporal resolve (System::IndirectViewRenderer)
        LightComplexity = 7, // per-pixel count of point/spot light volumes, heat-mapped (UE-style)
        Overdraw        = 8, // additive re-raster of all meshes -> heat-mapped overdraw count (both paths)
        MaterialComplexity =
             9, // per-pixel sampled-texture count (the shading word's TEXTURES field), heat-mapped (UE-style)
        // The other fields of the shading word (G-buffer slot 2, R32_UINT, read by texelFetch only — never through
        // a float sampler): the shading-model index as a flat colour per model (UE "Shading Model" buffer view),
        // and the NO_SUN_SHADOWS bit (green = receives the sun's cascades, red = the material opted out).
        ShadingModel     = 10,
        SunShadowReceive = 11,
        // The view's velocity (screen-space motion since the previous frame, NDC current - previous, written by
        // the G-buffer and scene-target passes for TAA): UE's "Velocity" buffer view - the 2D vector as a colour
        // (hue = direction, brightness = speed), black where the pixel is still. Deferred only, like the G-buffer
        // modes; drawn by "Debug: Velocity" (System::VelocityViewRenderer) after the temporal resolve.
        Velocity = 12,
        // The WORLD light grid (Graphic/LightGrid.hpp, LightGridLayout::WorldClipmaps): per pixel, the number of
        // point/spot lights the radiance-cache clipmap cell around its surface lists — what a GI ray hitting that
        // surface is lit by — heat-mapped, cell edges drawn. Deferred only; drawn by "Debug: LightGridWorld" after
        // the temporal resolve, and the only reason the frame builds the world grid until GI-RADIANCE-CACHE reads
        // it.
        LightGridWorld = 13,
        // The global distance field (Graphic/DistanceField/GlobalDistanceField): UE's "Global DistanceField"
        // visualization - every pixel sphere-traces the four clipmaps; the hit lit by the field's gradient, tinted
        // by the clipmap that answered, the march's step count heat-mapped. Deferred only; drawn by
        // "Debug: Global Distance Field" after the temporal resolve. Today the only reader of the field, so the
        // field is built only while this mode is on.
        GlobalDistanceField = 14,
        // The surface cache (Graphic/GlobalIllumination/SurfaceCacheRenderer): UE's r.Lumen.Visualize views. The
        // atlas
        // - its captured layers, a quadrant each (albedo, normal, depth, opacity) - and the Lumen Scene: the world
        // drawn from the captured cards alone, each card's albedo placed back at its captured depth - and the
        // Lit Lumen Scene: the same cards showing their FinalLighting (direct light of every source with its
        // shadow + emissive), UE r.Lumen.Visualize "Lumen Scene" lit. Deferred only; drawn after the temporal
        // resolve.
        SurfaceCacheAtlas    = 15,
        SurfaceCacheScene    = 16,
        SurfaceCacheSceneLit = 17,
        // The traced reflections alone (UE ShowFlag.Reflections / r.Lumen.Visualize reflections): what the traced
        // path of the reflection trace wrote into the composite's reflection input (DeferredLighting.shader
        // REFLECTION_INPUT_TRACED) - its hits' radiance by their coverage, over black: no environment for a miss,
        // no rough specular of the GI, no direct or diffuse light. Proves the tracer: an object behind the camera
        // shows in a mirror under SoftwareTraced / HardwareTraced. Deferred only; under any other reflection
        // method the frame is black and the renderer refuses by name - never the screen trace in its place.
        Reflections = 18,
        // UE's Local Exposure visualisation (PostProcessVisualizeLocalExposure.cpp): the tonemap draws each
        // pixel's local exposure (green = lifted, red = pulled down, grey = 1) over the scene's luminance. Post
        // only.
        LocalExposure = 19,
        // The deformation field around the view (DEFORM-FIELD; Graphic/Deformation/DeformationFieldRenderer): each
        // surface pixel's world X, Z looked up in the clipmap - blue = sink, red = rim over a grey metre checker
        // (lighter where level 0 answers). Drawn after the temporal resolve, every path.
        DeformationField = 20,
        // The Lumen Scene drawn with one lighting layer of the cards instead of FinalLighting (UE
        // r.Lumen.Visualize 12 "Direct lighting" / 13 "Indirect lighting", LumenVisualize.cpp:44-45, and the
        // radiosity trace the indirect layer integrates): the layer is shown raw - its stored radiance times
        // pre-exposure, no normalisation, so the frame is a measurement. Behave as SurfaceCacheSceneLit in every
        // other respect.
        SurfaceCacheSceneDirect         = 21,
        SurfaceCacheSceneIndirect       = 22,
        SurfaceCacheSceneRadiosityTrace = 23,
        // The water's foam mask (UE's buffer view of one quantity): the single-layer water draws the foam its
        // physics holds - white foam on black water - in place of its lit colour; every other surface is lit.
        // Read by the water surface through the waves block (WaterFoamShape.z, System::WaterRenderer).
        WaterFoamMask                   = 24,
        // The internals of the engine's temporal chain (UE TSRVisualize.usf, r.TSR.Visualize): per history texel,
        // what TSR.UpdateHistory built it from - red = rebuilt from this frame alone, green = the share of the
        // history kept, blue = the noise filter (Common/TSRRebuild.glslh TsrProbePack / TsrProbeColour). The probe
        // variant of the program (TSR_PROBE 1) writes TSR.Probe and "TSR.ProbeView" draws it as the chain's output,
        // under TSR, TAA and TAAU (TemporalSuperResolution::AddPasses); the frame is the lit one, so the chain sees
        // what it sees in Lit. A vendor upscaler's history is inside its SDK: the renderer refuses the view by
        // name there (SceneRenderer AddFrameTemporal).
        TSRProbe = 25,
    };

    // The surface-cache layer a Lumen Scene view draws its cards with (SurfaceCacheRenderer::AddSceneViewPass).
    enum class SurfaceCacheViewLayer : int
    {
        Albedo,
        FinalLighting,
        DirectLighting,
        IndirectLighting,
        RadiosityTrace,
    };

    // The one map from a view mode to the surface-cache layer its Lumen Scene view shows; nullopt = not a Lumen
    // Scene view.
    [[nodiscard]] constexpr std::optional<SurfaceCacheViewLayer>
    SurfaceCacheSceneViewLayer( const DeferredDebugMode mode )
    {
        switch ( mode )
        {
            case DeferredDebugMode::SurfaceCacheScene:
                return SurfaceCacheViewLayer::Albedo;
            case DeferredDebugMode::SurfaceCacheSceneLit:
                return SurfaceCacheViewLayer::FinalLighting;
            case DeferredDebugMode::SurfaceCacheSceneDirect:
                return SurfaceCacheViewLayer::DirectLighting;
            case DeferredDebugMode::SurfaceCacheSceneIndirect:
                return SurfaceCacheViewLayer::IndirectLighting;
            case DeferredDebugMode::SurfaceCacheSceneRadiosityTrace:
                return SurfaceCacheViewLayer::RadiosityTrace;
            default:
                return std::nullopt;
        }
    }

    // A surface-cache view: the atlas, or a Lumen Scene view of any layer. The one list every surface-cache branch
    // of the frame asks.
    [[nodiscard]] constexpr bool IsSurfaceCacheView( const DeferredDebugMode mode )
    {
        return mode == DeferredDebugMode::SurfaceCacheAtlas || SurfaceCacheSceneViewLayer( mode ).has_value();
    }

    // A G-buffer view (UE Buffer Visualization: BaseColor, WorldNormal, Metallic, Roughness, AO, ShadingModel, and
    // the sun-shadow receive bit) shows the stored surface value: no height fog or cloud layer is composited over it
    // (GRASS-ASSET p5: the Albedo view read +0.08 fog blue on the far cover).
    [[nodiscard]] constexpr bool IsGBufferView( const DeferredDebugMode mode )
    {
        return ( mode >= DeferredDebugMode::Albedo && mode <= DeferredDebugMode::AO ) ||
               mode == DeferredDebugMode::ShadingModel || mode == DeferredDebugMode::SunShadowReceive;
    }

    // A view the deferred composite draws LIT, with every Lit-only pass (tile classify, the subsurface split): the
    // post views that only change the tonemap (LocalExposure) or are drawn after the temporal resolve over a lit
    // frame whose scene colour history the next frame's screen traces read back (GI:
    // System::IndirectViewRenderer), or replace the temporal resolve's output and need the chain to see the frame
    // it sees in Lit (TSRProbe).
    [[nodiscard]] constexpr bool DrawsLitComposite( const DeferredDebugMode mode )
    {
        return mode == DeferredDebugMode::Off || mode == DeferredDebugMode::LocalExposure ||
               mode == DeferredDebugMode::GI || mode == DeferredDebugMode::WaterFoamMask ||
               mode == DeferredDebugMode::TSRProbe;
    }

    // A DISPLAY-REFERRED BUFFER VIEW (UE VMI_VisualizeBuffer): the composite writes a stored value or a heat-map
    // colour (DeferredLighting.shader debug channels 1-5, 7, 9-11; TSRProbe: the temporal chain writes the probe's
    // shares in place of its output), not radiance, so the tonemap shows it as is -
    // no eye adaptation, manual exposure, bloom or tonemap curve (UE draws the buffer visualization after the
    // tonemapper and turns eye adaptation off for it). Without this a physically lit scene (sun 100 000 lx, auto
    // exposure EV100 9..15) multiplied the 0..1 channel by ~1/4000 and every buffer view was black (GP1 p8).
    [[nodiscard]] constexpr bool IsDisplayReferredView( const DeferredDebugMode mode )
    {
        return IsGBufferView( mode ) || mode == DeferredDebugMode::LightComplexity ||
               mode == DeferredDebugMode::MaterialComplexity || mode == DeferredDebugMode::WaterFoamMask ||
               mode == DeferredDebugMode::TSRProbe;
    }

    // WHAT A VIEW IS SHOWING ON TOP OF THE WORLD — and the whole point of this struct is that it is NOT a
    // property of the world.
    //
    // Every field below used to be a reflected, serialized member of Core::SceneSettings, so the answer to
    // "is the grid on?" travelled through git in the level file. That is not a hypothetical cost; it was
    // measured over the eighty-three .desce files in this repository before К2 removed them:
    //
    //   * `ShowColliders` defaulted to TRUE and was written `true` in 55 of the 73 scenes that stated it.
    //     Green physics wireframes over everybody's viewport, shipped in the level, because at some point
    //     somebody left the toggle on and pressed Ctrl+S.
    //   * `ShowGrid` was stated by 77 scenes and was `false` in 72 of them — one person's view preference,
    //     smeared across the corpus, overriding the next person's every time they opened a different file.
    //   * The other six were uniform (`ShowBoundingBoxes` false, `WireframeMode` false, `ShadowDebug` 0,
    //     `DeferredDebug` 0 everywhere) — that is, pure noise in the file, but noise that ONE bad save
    //     would have turned into a scene that opens in wireframe for everyone, forever.
    //
    // So the ownership is: the VIEW owns this, one instance per SceneRenderer, and it is pushed in from
    // outside. The struct is deliberately NOT reflected and NOT serialized — a field added here cannot
    // reach a `.desce`, and Desert/Tests/Engine/SceneDebugFields derives its forbidden-key census from
    // THIS declaration, so adding a field here also extends the guard that keeps it out of scene files.
    //
    // DEFAULTS ARE "SHOW NOTHING", AND THAT IS THE LOAD-BEARING PROPERTY. A SceneRenderer nobody pushes to
    // — the shipping Runtime, the asset-thumbnail renderer, the inspector preview, the photogrammetry
    // preview — renders the lit world and no overlay, without having to remember to turn anything off. The
    // editor pushes its own persisted state (Editor::EditorPreferences::DebugView) into the viewport's
    // renderer every frame, exactly as it already does for the selection outline.
    //
    // WHAT IS PUSHED IS NOT ALWAYS WHAT IS STORED, and the difference has an owner. A viewport MODE — 2D
    // UI editing, which hides the ground grid the way Unity's 2D scene view does — suppresses a flag for
    // as long as the mode is on. That suppression is applied to a COPY of the persisted state on its way
    // in (Editor/Core/ViewportModes.hpp), and never to the persisted state itself: it belongs to one
    // viewport and dies with the toggle, while the stored flag belongs to the user and outlives the
    // session. К10 exists because the two were once the same field, which made every unrelated save of
    // the preference file able to write a transient mode into the user's permanent answer.
    // The virtual-geometry views (UE r.Nanite.Visualize). Clusters: every level-0 cluster of each drawn
    // virtual-geometry mesh in its own colour over the lit scene (VirtualGeometry/VirtualGeometryClusterView.hpp);
    // every other mesh unchanged.
    enum class VirtualGeometryView : int
    {
        Off      = 0,
        Clusters = 1,
    };

    struct DebugViewState
    {
        // The editor's infinite ground grid. Drawn by Editor::Render::EditorGridPass, which is compiled
        // into the Editor and into nothing else — it has never been able to reach a packaged game.
        bool ShowGrid = false;
        // The sky drawn behind the geometry (SkyboxRenderer::SetBackdropVisible). Off only hides the
        // backdrop: the environment still lights the scene, which is what a preview's "Show Environment"
        // means in UE.
        bool ShowSkyBackdrop = true;

        // Green physics-collider wireframes (UE-style authoring aid). Same story: the pass that draws them
        // is Editor::Render::EditorColliderPass and lives only in the Editor target, so the 55 scenes that
        // shipped `ShowColliders: true` were costing every EDITOR viewport a line pass, not the player's.
        bool ShowColliders = false;

        // Per-mesh AABB wireframes, drawn by MeshRenderer through the debug line renderer. Unlike the two
        // above this one IS in the engine, so it would have reached a packaged game had a scene ever
        // shipped it on.
        bool      ShowBoundingBoxes    = false;
        glm::vec3 BoundingBoxColor     = glm::vec3( 0.25f, 0.95f, 0.35f );
        float     BoundingBoxLineWidth = 1.5f;

        // The surface-cache card placement (UE r.Lumen.Visualize.CardPlacement): every drawn static mesh's cards
        // as wireframe boxes coloured by the direction they face - the check that cards cover the walls and the
        // kerbs. Drawn by MeshRenderer's debug line pass, like the AABBs (MeshRenderer::SetCardPlacementView).
        bool ShowCardPlacement = false;

        // View modes. These are alternatives to "Lit" rather than overlays, and the editor's View Mode
        // dropdown is what keeps them mutually exclusive; the renderer simply honours whatever it is given.
        //
        // WireframeMode keeps the on-disk spelling of the key it replaces, and deliberately: the census
        // in Desert/Tests/Engine/SceneDebugFields derives the set of names a .desce may not state FROM THIS
        // STRUCT, so a member renamed for tidiness would quietly stop guarding the key it came from.
        //
        // It additionally FORCES the forward path (the deferred G-buffer pipeline has no wireframe
        // variant), which is why a scene file was the worst possible owner for it: one saved `true` and the
        // level silently changed rendering path for everyone who opened it.
        bool WireframeMode = false;
        // Per-pixel normal colour (Lit shader branch) and the per-light "where light lands" branch.
        bool ShowNormals   = false;
        bool LightingDebug = false;

        ShadowDebugMode   ShadowDebug   = ShadowDebugMode::Off;
        DeferredDebugMode DeferredDebug = DeferredDebugMode::Off;
        VirtualGeometryView VirtualGeometry = VirtualGeometryView::Off;

        // The sky, the cloud layer and the height fog are not part of the picture: a G-buffer view shows the
        // stored surface value, the wireframe view the edges over a dark background (UE VMI_Wireframe: the
        // atmosphere, fog and cloud show flags off). The environment still lights what a lit view would show.
        [[nodiscard]] bool HidesAtmosphere() const
        {
            return WireframeMode || IsGBufferView( DeferredDebug );
        }

        // The view modes are ONE choice: every channel off, so the one the caller sets next is the only one
        // on. Shared by the View Mode dropdown and the palette's "View mode: ..." entries, so the two cannot
        // disagree on what leaving a mode resets. LightingDebug is a channel like the others: left out,
        // "Lighting" would be the one mode you could not leave.
        void ClearViewMode()
        {
            WireframeMode = false;
            ShowNormals   = false;
            LightingDebug = false;
            DeferredDebug = DeferredDebugMode::Off;
            ShadowDebug   = ShadowDebugMode::Off;
            VirtualGeometry = VirtualGeometryView::Off;
        }

        // Render-graph pass culling off (RDG::Builder::SetPassCulling, set on the view's graph every frame).
        // Every pass then executes, including those whose output nothing reads: a frame that looks different
        // with this on names a pass whose effect the graph cannot see - it needs a declaration or NeverCull.
        // Costs GPU time only, never the picture of a correct graph.
        bool DisablePassCulling = false;

        // GPU-DRIVEN CULL validation (GpuDriven::InstanceCullValidation): the frame also runs the GPU instance cull
        // for the main view, the sun's cascades and the VSM levels, reads its per (view, instance) words back and
        // logs, per view, how many disagree with the CPU rules (frustum, ISM distance, VSM page mask, LOD). Draws
        // nothing and changes no picture; costs the cull passes and a readback. Set from a scenario through the
        // viewport subject's 'Debug.ValidateGpuCulling'.
        bool ValidateGpuCulling = false;

        // VIRTUAL-GEOMETRY FALLBACK check (VIRT-GEOM step 26; UE: a primitive the cluster path cannot draw renders
        // its fallback mesh): every cluster cut of the frame (main view, sun cascades, VSM levels) is refused
        // AFTER InstanceCull took the VG instances out of the bins, so the CPU walk (MeshRenderer::CpuWalkHidden)
        // must draw them - a picture equal to VG off. Logged once while on. Set from a scenario through the
        // viewport subject's 'Debug.ForceVirtualGeometryCutRefusal'.
        bool ForceVirtualGeometryCutRefusal = false;

        // VIRTUAL-GEOMETRY POST CUT check (VIRT-GEOM step 29; UE Nanite two-pass: the main pass tests occlusion
        // only when the post pass runs): the main view's post-occlusion cluster cut is refused for the frame, and
        // that refusal is decided BEFORE the main cut (SceneRenderer::FrameDrawBins::ClusterMainTestsHzb), so the
        // main cut tests no HZB and holds nothing back - every visible cluster is drawn in phase 1, a picture
        // equal to VG off within the cut's LOD. Logged once while on. Set from a scenario through the viewport
        // subject's 'Debug.ForceVirtualGeometryPostCutRefusal'.
        bool ForceVirtualGeometryPostCutRefusal = false;

        // The viewport's Screen Percentage override (UE: the viewport's "Screen Percentage" menu, an
        // EditorViewportClient setting). Absent = the view renders at the game's RenderScalePercent
        // (Scalability); present = THIS view renders at that percent instead. The viewport menu writes only
        // values in the device catalog's RenderScale range; ResolveViewResolution refuses (by name) or clamps
        // what its split cannot do, exactly as for the setting. A view setting, never the game
        // config: it changes no Scalability value and no packaged game ever has one (nobody pushes it).
        std::optional<int> ScreenPercentage;

        // Keys of editor.json's DebugView block that this build does not declare — a flag a newer build
        // added. Several builds share one editor.json, and Json::Read refuses an undeclared key, so without
        // this member one new flag would make every older build reject the whole file, fall back to
        // defaults and overwrite the owner's settings on its next save. Carried, never read; the renderer
        // ignores it. Always the LAST member, so positional initialisation of the flags is unaffected.
        Common::Json::CarriedKeys UnknownKeys;
    };
} // namespace Desert::Graphic

#pragma once

#include <Common/Core/Profiler.hpp>
#include <Engine/Generated/ShaderPushConstants.gen.hpp>
#include <Engine/Graphic/ViewTargetLayouts.hpp>
#include <Engine/Graphic/ViewTargetFormats.hpp>
#include <Engine/Graphic/Systems/RenderSystem.hpp>

#include <Engine/Graphic/Pipeline.hpp>
#include <Engine/Graphic/RayTracingPipeline.hpp>
#include <Engine/Graphic/Systems/RayTracing/RayTracingHitGroupTable.hpp>
#include <Engine/Graphic/Systems/RayTracing/RayTracingSceneReads.hpp>
#include <Engine/Graphic/Renderer.hpp>
#include <Engine/Graphic/ShaderBindingLayoutCache.hpp>
#include <Engine/Graphic/RDG/RDGBuilder.hpp>
#include <Engine/Graphic/RDG/RDGPassBindings.hpp>
#include <Engine/Graphic/Systems/Scene/Deferred/ScreenSpaceDenoiser.hpp>
#include <Engine/Graphic/View/ViewFrame.hpp>
#include <Engine/Graphic/DistanceField/GlobalDistanceField.hpp>
#include <Engine/Graphic/GlobalIllumination/GITracing.hpp>
#include <Engine/Graphic/GlobalIllumination/WorldRadianceCache.hpp>
#include <Engine/Runtime/ResourceRegistry.hpp>

#include <glm/glm.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <format>
#include <optional>
#include <span>
#include <utility>
#include <Engine/Runtime/Services/Shader/ShaderLookup.hpp>

namespace Desert::Graphic::System
{
    // The slot names this pass binds, spelled once (RDGShaderParameters.hpp).
    struct SSRFrontLayerShaderParameters
    {
        DESERT_SHADER_PARAMETER( Texture, FrontLayerNormalTexture );
        DESERT_SHADER_PARAMETER( Texture, FrontLayerDepthTexture );
        DESERT_SHADER_PARAMETER( Sampler, PointClampSampler );
    };

    // The slot names this pass binds, spelled once (RDGShaderParameters.hpp).
    struct SSRTraceShaderParameters
    {
        DESERT_SHADER_PARAMETER( Texture, GBufferNormalTexture );
        DESERT_SHADER_PARAMETER( Sampler, LinearRepeatSampler );
        DESERT_SHADER_PARAMETER( Texture, GBufferDepthTexture );
        DESERT_SHADER_PARAMETER( Texture, SceneColorTexture );
        DESERT_SHADER_PARAMETER( Sampler, LinearClampSampler );
        DESERT_SHADER_PARAMETER( Texture, HzbTexture );
        DESERT_SHADER_PARAMETER( Texture, VelocityTexture );
        DESERT_SHADER_PARAMETER( Sampler, PointClampSampler );
        DESERT_SHADER_PARAMETER( StorageTexture, SsrTraceTexture );
        DESERT_SHADER_PARAMETER( StorageTexture, TraceRayTexture );
        DESERT_SHADER_PARAMETER( StorageTexture, TileMaskTexture );
        DESERT_SHADER_PARAMETER( UniformBuffer, SSRTraceUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, SsrTraceListArgsUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, SsrTraceListUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, SsrWorldListArgsUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, SsrWorldListUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, SsrWorldFarListUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, SsrWorldHitListUB );
    };

    // The slot names this pass binds, spelled once (RDGShaderParameters.hpp).
    struct SSRHitLightingShaderParameters
    {
        DESERT_SHADER_PARAMETER( Texture, GBufferNormalTexture );
        DESERT_SHADER_PARAMETER( Sampler, LinearRepeatSampler );
        DESERT_SHADER_PARAMETER( Texture, GBufferDepthTexture );
        DESERT_SHADER_PARAMETER( Texture, SceneColorTexture );
        DESERT_SHADER_PARAMETER( Sampler, LinearClampSampler );
        DESERT_SHADER_PARAMETER( Texture, HzbTexture );
        DESERT_SHADER_PARAMETER( Texture, VelocityTexture );
        DESERT_SHADER_PARAMETER( Sampler, PointClampSampler );
        DESERT_SHADER_PARAMETER( StorageTexture, SsrTraceTexture );
        DESERT_SHADER_PARAMETER( StorageTexture, TraceRayTexture );
        DESERT_SHADER_PARAMETER( StorageTexture, TileMaskTexture );
        DESERT_SHADER_PARAMETER( UniformBuffer, SSRTraceUB );
        DESERT_SHADER_PARAMETER( UniformBuffer, CameraUB );
        // The world's table and rain occlusion the hit groups' weather reads (Common/RayTracingSceneReads.glslh).
        DESERT_RAY_TRACING_SCENE_READ_PARAMETERS;
    };

    // The slot names this pass binds, spelled once (RDGShaderParameters.hpp).
    struct SSRShaderParameters
    {
        DESERT_SHADER_PARAMETER( StorageBuffer, GIFrameUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, PointLightsUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, SpotLightsUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, LightGridParamsUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, LightGridWorldCellsUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, RadianceCacheParamsUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, RadianceCacheIndirectionUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, RadianceCacheProbesUB );
        DESERT_SHADER_PARAMETER( Texture, RadianceCacheIrradianceTexture );
        DESERT_SHADER_PARAMETER( Texture, RadianceCacheDepthTexture );
        DESERT_SHADER_PARAMETER( Texture, RadianceCacheRadianceAtlasTexture );
        DESERT_SHADER_PARAMETER( Texture, EnvironmentSpecularTexture );
        DESERT_SHADER_PARAMETER( Sampler, LinearClampSampler );
        DESERT_SHADER_PARAMETER( Texture, GBufferATexture );
        DESERT_SHADER_PARAMETER( Texture, GBufferEmissiveTexture );
        DESERT_SHADER_PARAMETER( Texture, GBufferShadingWordTexture );
        DESERT_SHADER_PARAMETER( Sampler, PointClampSampler );
        DESERT_SHADER_PARAMETER( Texture, DistanceFieldBrickAtlasTexture );
        DESERT_SHADER_PARAMETER( Sampler, LinearRepeatSampler );
        DESERT_SHADER_PARAMETER( StorageBuffer, DFAssetData );
        DESERT_SHADER_PARAMETER( StorageBuffer, DFIndirection );
        DESERT_SHADER_PARAMETER( StorageBuffer, DFObjects );
        DESERT_SHADER_PARAMETER( StorageBuffer, GIMeshSDFObjectRowsUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, GIMeshSDFCulledUB );
        // FPS-SSR-HIT-2: the software tracer's global-field hits read the view's cascades (SSRTrace.glslh).
        DESERT_SHADER_PARAMETER( Texture, ShadowCascadesTexture );
        DESERT_SHADER_PARAMETER( StorageBuffer, SsrShadowUB );
    };

    // Screen-space reflections (SSR2): one compute program dispatched twice, classify then trace (TraceStage; UE
    // Lumen reflections' tile classification into a compacted list of trace texels, traced indirectly); the
    // screen-space denoiser (ScreenSpaceDenoiser, the reflections signal) turns the trace into the reflection the
    // deferred lighting composes (DeferredLighting.shader SsrTexture).
    //  1) CLASSIFY + TRACE (SSR.shader, compute; the classify is one workgroup per kTileSize x kTileSize screen
    //     tile): the tile is marked in the tile mask when any pixel passes the trace's G-buffer gate (sky / too
    //     rough - Common/SSRGate.glslh) and its traced texels are listed (TraceList); the trace then runs one
    //     thread per listed texel (an indirect dispatch the classify sized) at the resolution
    //     Reflections.DownsampleFactor names (UE r.Lumen.Reflections.DownsampleFactor): 1 = every pixel; 2 = HALF
    //     resolution, from the pixel of each 2x2 block that rotates every frame so the temporal accumulation sees
    //     all four: Reflections.RaysPerPixel GGX-VNDF rays per texel, each walked over the closest-depth HZB
    //     (HZBRenderer, Common/HZBTrace.glslh), combined with the ratio estimator (rgb = radiance of the hits,
    //     a = the share of the lobe they answered) and written with the texel's representative hit point + pdf
    //     for the reconstruction. A hit's radiance is LAST frame's lit scene where the hit pixel's VELOCITY says
    //     it was (a moving object is read where it was - no trail): the view's scene colour history
    //     (SceneColorHistoryRenderer, shared with SSGI), which this frame's scene copy refills (UE: the previous
    //     frame's scene colour).
    //  2) DENOISE (ScreenSpaceDenoiser::DenoiseReflections): reconstruction at full resolution from either trace
    //     (the ratio
    //     estimator over the neighbouring trace texels, bilateral by depth plane and specular lobe), temporal
    //     accumulation through the reflected point with variance rejection, and the history convolution. The
    //     tile mask lets the reconstruction skip the tiles that reflect nothing.
    // Runs in the manual chain after the G-buffer and the HZB, BEFORE the deferred lighting.
    //
    // ONE PASS, THREE METHODS. ReflectionMethod::ScreenSpace runs the program's default compile (the screen
    // alone); the traced methods the permutation DESERT_REFLECTIONS_TRACED under a GI tracer's defines
    // (GlobalIllumination::TracerVariant of SceneRenderer::ReflectionsTracer): the rays the screen does not answer
    // go on into the world - SoftwareTraced through the mesh SDFs and the global field, HardwareTraced by ray
    // query over the view's TLAS (alpha-tested, UE Lumen HWRT reflections) - a hit lit from the surface cache (UE
    // Lumen's reflections, SSR.shader's header). The tracer, the cards and the mesh SDFs are the GI's own frame
    // records (TracedReads) - there is no second tracer - and the denoiser is the same, so the methods differ only
    // in which rays come back answered.
    class SSRRenderer final : public RenderSystem
    {
    public:
        using RenderSystem::RenderSystem;

        // WHICH SURFACE THE RAYS LEAVE FROM (UE ELumenReflectionPass: Opaque / FrontLayerTranslucency). Opaque: the
        // G-buffer's. TranslucentFrontLayer: the nearest translucent surface of each pixel ("Translucency: Front
        // Layer G-buffer", Reflections.TranslucentFrontLayer) - every program of this renderer is SSR.shader's
        // DESERT_REFLECTIONS_FRONT_LAYER permutation, the trace's blocks carry FrontLayerInputs, and the denoiser's
        // history is this renderer's own, as UE keeps the front layer's reflection history apart.
        enum class ReflectingSurface : uint8_t
        {
            Opaque,
            TranslucentFrontLayer,
        };
        static constexpr std::string_view kFrontLayerDefine = "DESERT_REFLECTIONS_FRONT_LAYER";

        // Before Initialize: the surface this renderer reflects (Opaque until said otherwise).
        void TraceFrom( const ReflectingSurface surface )
        {
            m_Surface = surface;
        }
        [[nodiscard]] ReflectingSurface Surface() const
        {
            return m_Surface;
        }

        // The front layer's G-buffer (Mesh/Surface/Pass_FrontLayer.glslh) the TranslucentFrontLayer programs start
        // their rays from: normal + roughness and depth, as FrontLayerNormalTexture / FrontLayerDepthTexture.
        struct FrontLayerInputs
        {
            RDG::TextureRef Normal;
            RDG::TextureRef Depth;
        };

        virtual Common::BoolResultStr Initialize() override
        {
            if ( m_Surface == ReflectingSurface::TranslucentFrontLayer )
            {
                auto frontLayer =
                     Runtime::AcquireShaderVariant( "SSR", FrontLayerVariant() );
                if ( !frontLayer )
                    return Common::MakeFormattedError<bool>(
                         "SSR: the front layer's program (SSR, DESERT_REFLECTIONS_FRONT_LAYER) was refused: {}",
                         frontLayer.GetError() );
                m_TraceShader = frontLayer.ExtractValue();
            }
            else
                m_TraceShader = Runtime::FindShader( "SSR" );
            if ( !m_TraceShader )
                return Common::MakeError( "SSR shader not found (SSR)" );

            const auto tracePipeline =
                 ComputePipeline::Create( { .Shader = m_TraceShader, .DebugName = "SSRTrace" } );
            if ( !tracePipeline )
                return Common::MakeError( tracePipeline.GetError() );
            m_TracePipeline = tracePipeline.GetValue();

            // FPS-SSR-FARFIELD: the front layer's denoiser follows its world legs onto the async pipe
            // (WorldStagePassFlags), so its first graphics reader is the water / glass, not the reconstruction.
            m_Denoiser.RunOnAsyncCompute( m_Surface == ReflectingSurface::TranslucentFrontLayer );
            return m_Denoiser.Initialize();
        }

        // What the traced permutation reads beside the screen's inputs (SSR.shader, bindings 10..41), all of this
        // frame's graph: GIHitRadiance's inputs (the GI frame record, the lights and the world light grid, the
        // radiance cache's read - a neutral one covering nothing when the GI does not run it -, the sky's cube,
        // the G-buffer's albedo, emissive and, in set 1, shading word), the tracer (GlobalIllumination::TracerFrame: for the software
        // tracer the view's mesh SDF near field too) and the surface cache's hits.
        struct TracedReads
        {
            GlobalIllumination::TracerFrame Tracer;
            // Hit lighting (Reflections.HitLighting): this frame's hit group table, whose templates built the
            // hit-lit pipeline (EnsureHitLightingPipeline); null = the traced compute walks the world itself.
            // Owned by the SceneRenderer for the frame (SceneRenderer::m_ReflectionHitGroups).
            const RayTracing::RayTracingHitGroupTable*                      HitGroups = nullptr;
            GlobalIllumination::SurfaceCacheFrame                           SurfaceCache;
            GlobalIllumination::RadianceCacheFrame                          RadianceCache;
            RDG::BufferRef                                                  GIFrame;
            RDG::BufferRef                                                  PointLights;
            RDG::BufferRef                                                  SpotLights;
            // The light function atlas the rows' tiles name (ViewLightBuffers::LightFunctionAtlas); invalid = none.
            RDG::TextureRef                                                 LightFunctionAtlas;
            RDG::BufferRef                                                  WorldGridParams;
            RDG::BufferRef                                                  WorldGridCells;
            RDG::TextureRef                                                 EnvSpecular;
            RDG::TextureRef                                                 GBufferA;
            RDG::TextureRef                                                 GBufferEmissive;
            // FPS-SSR-HIT-2: the view's cascade array and its ShadowUB values (PackDeferredShadow, uploaded as
            // SsrShadowUB) - read by the software tracer over the surface cache (SSRTrace.glslh
            // GI_HIT_DIRECTIONAL_CASCADES: a global-field hit inside the cascades takes their shadow, no march).
            // Required exactly when DeclareTracedReads binds them (TracedReadsCascades).
            RDG::TextureRef                                                 ShadowCascades;
            RDG::BufferRef                                                  Shadow;
            // The uint shading word: a hit's EMISSION_IS_LIGHT mark (Common/GIHitLighting.glslh GIHitMaterial).
            RDG::TextureRef                                                 GBufferShadingWord;
            // Hit lighting: the world's table and the view's rain occlusion the hit groups' weather reads
            // (RayTracingSceneReads.hpp); required exactly when HitGroups is set.
            RayTracing::RayTracingSceneReadsInputs                          SceneReads;
        };

        // The traced permutation (cooked: TracerVariant is ShippedByCook) - the one statement EnsureTracedProgram
        // acquires and ProgramVariants lists.
        [[nodiscard]] static Core::ShaderVariant TracedVariant( const GlobalIllumination::Pipeline& pipeline,
                                                                const bool hitLighting, const ReflectingSurface surface )
        {
            Core::ShaderVariant variant = GlobalIllumination::TracerVariant( pipeline );
            variant.Defines.emplace_back( "DESERT_REFLECTIONS_TRACED" );
            if ( hitLighting )
                variant.Defines.emplace_back( "DESERT_REFLECTIONS_HIT_LIGHTING" );
            if ( surface == ReflectingSurface::TranslucentFrontLayer )
                variant.Defines.emplace_back( kFrontLayerDefine );
            return variant;
        }

        // The hit-lit ray generation's permutation (RT-OMM-SER): the traced one, plus kRayTracingReorderDefine
        // when @p reorder - the material ray reordered by its hit's material (SSRTrace.glslh, Shader Execution
        // Reordering). Only the "SSR/HitLighting" ray generation takes it; the classify compute stays @p traced.
        // EnsureHitLightingPipeline asks with RayTracingReorderOffered() (the device's catalog); the cook lists
        // both, since the package runs on devices with and without VK_NV_ray_tracing_invocation_reorder.
        [[nodiscard]] static Core::ShaderVariant HitLightingVariant( Core::ShaderVariant traced, const bool reorder )
        {
            if ( reorder )
                traced.Defines.emplace_back( kRayTracingReorderDefine );
            return traced;
        }

        // The untraced front layer's permutation (screen trace of the translucent front layer), cooked:
        // ShippedByCook - the one statement Initialize acquires and ProgramVariants lists.
        [[nodiscard]] static Core::ShaderVariant FrontLayerVariant()
        {
            return Core::ShaderVariant{ .Defines = { std::string( kFrontLayerDefine ) }, .ShippedByCook = true };
        }

        // The traced methods' screen leg (SSR.shader DESERT_REFLECTIONS_SCREEN_LEG): the classify and the screen
        // walk of a traced frame that is not hit-lit, without the tracer - the world rays it leaves are traced by
        // the traced permutation's compute over the world list (TraceStage::World; UE LumenReflectionTracing's
        // screen trace, then the compacted world traces). One per surface, whatever the tracer; cooked - the one
        // statement EnsureTracedProgram acquires and ProgramVariants lists.
        static constexpr std::string_view        kScreenLegDefine = "DESERT_REFLECTIONS_SCREEN_LEG";
        [[nodiscard]] static Core::ShaderVariant ScreenLegVariant( const ReflectingSurface surface )
        {
            Core::ShaderVariant variant{ .Defines = { std::string( kScreenLegDefine ) }, .ShippedByCook = true };
            if ( surface == ReflectingSurface::TranslucentFrontLayer )
                variant.Defines.emplace_back( kFrontLayerDefine );
            return variant;
        }

        // Every variant the renderer can acquire, cooked by the package (PackageCook CookShaderVariants): the
        // untraced front layer (FrontLayerVariant); "SSR" under each tracer permutation
        // (GlobalIllumination::kTracerPermutations) from either surface. A permutation is hit-lit exactly when its
        // hits are lit in place (SceneRenderer::ReflectionsTracer: Hits = InPlace iff ReflectionsHitLit), and only
        // then does it carry the ray generation ("SSR/HitLighting"). Like UE's ShouldCompilePermutation, a
        // combination the renderer can never select (hit-lit over the surface cache: SSRTrace.glslh's #error) is
        // not cooked at all.
        [[nodiscard]] static std::vector<Core::CookedProgramVariant> ProgramVariants()
        {
            std::vector<Core::CookedProgramVariant> variants{ { "SSR", FrontLayerVariant() } };
            for ( const ReflectingSurface surface : { ReflectingSurface::Opaque, ReflectingSurface::TranslucentFrontLayer } )
            {
                variants.push_back( { "SSR", ScreenLegVariant( surface ) } );
                for ( const GlobalIllumination::Pipeline& pipeline : GlobalIllumination::kTracerPermutations )
                {
                    const bool hitLit = pipeline.Hits == GlobalIllumination::HitLighting::InPlace;
                    variants.push_back( { "SSR", TracedVariant( pipeline, hitLit, surface ) } );
                    if ( hitLit )
                        for ( const bool reorder : { false, true } )
                            variants.push_back( { "SSR/HitLighting",
                                                  HitLightingVariant( TracedVariant( pipeline, true, surface ),
                                                                      reorder ) } );
                }
            }
            return variants;
        }

        // GRAPH BUILD, before DeclareTraceBindings of a traced frame: the traced permutation for @p pipeline's
        // tracer, compiled on first use and again when the tracer changes. An error: the program did not compile.
        // @p hitLighting: Reflections.HitLighting on the hardware tracer - the compute classifies only and the
        // "SSR/HitLighting" ray generation traces (EnsureHitLightingPipeline); the permutation adds
        // DESERT_REFLECTIONS_HIT_LIGHTING to both entry points.
        [[nodiscard]] Common::BoolResultStr EnsureTracedProgram( const GlobalIllumination::Pipeline& pipeline,
                                                                 const bool                          hitLighting )
        {
            // The screen leg serves every tracer of this surface: made once, on the first traced frame that is not
            // hit-lit (the hit-lit permutation classifies itself and traces from its ray generation).
            if ( !hitLighting && !m_ScreenLegPipeline )
            {
                auto screenLeg = Runtime::AcquireShaderVariant(
                     "SSR", ScreenLegVariant( m_Surface ) );
                if ( !screenLeg )
                    return Common::MakeFormattedError<bool>(
                         "SSR: the traced reflections' screen leg ({}) was refused: {}", kScreenLegDefine,
                         screenLeg.GetError() );
                auto       shader = screenLeg.ExtractValue();
                const auto compute =
                     ComputePipeline::Create( { .Shader = shader, .DebugName = "SSRTrace (screen leg)" } );
                if ( !compute )
                    return Common::MakeError( compute.GetError() );
                m_ScreenLegShader   = std::move( shader );
                m_ScreenLegPipeline = compute.GetValue();
            }
            if ( m_TracedPipeline && pipeline == m_TracedFor && hitLighting == m_TracedHitLit )
                return BOOLSUCCESS;
            Core::ShaderVariant variant = TracedVariant( pipeline, hitLighting, m_Surface );
            auto acquired = Runtime::AcquireShaderVariant( "SSR", variant );
            if ( !acquired )
                return Common::MakeFormattedError<bool>(
                     "SSR: the traced reflections' program ({}, {}) was refused: {}",
                     GlobalIllumination::TracerDefine( pipeline.Tracer ),
                     GlobalIllumination::HitLightingDefine( pipeline.Hits ), acquired.GetError() );
            auto       shader  = acquired.ExtractValue();
            const auto compute = ComputePipeline::Create(
                 { .Shader = shader,
                   .DebugName =
                        std::format( "SSRTrace ({})", GlobalIllumination::TracerDefine( pipeline.Tracer ) ) } );
            if ( !compute )
                return Common::MakeError( compute.GetError() );
            m_TracedShader   = std::move( shader );
            m_TracedPipeline = compute.GetValue();
            m_TracedFor      = pipeline;
            m_TracedHitLit   = hitLighting;
            m_TracedVariant  = std::move( variant );
            return BOOLSUCCESS;
        }

        // GRAPH BUILD, after EnsureTracedProgram( ..., true ): the ray tracing pipeline of the hit-lit trace - the
        // "SSR/HitLighting" pass of the same permutation and one hit group per surface template of this frame's
        // hit group table (@p templates = RayTracingHitGroupTable::Templates: each template's `RayTracing.Hit`
        // cell, "<Template>/RayTracing.Hit"). Rebuilt when the permutation or the template list changes. The table
        // holds only templates with a compiled cell (BuildRayTracingHitGroupTable falls back to the default
        // surface), so a missing cell here is a broken invariant; an error names it or what the pipeline refused.
        [[nodiscard]] Common::BoolResultStr EnsureHitLightingPipeline( const std::vector<std::string>& templates )
        {
            if ( !m_TracedHitLit )
                return Common::MakeError(
                     "SSR: the hit-lit pipeline was asked for a permutation without hit lighting" );
            if ( m_HitLightingPipeline && templates == m_HitLightingTemplates &&
                 m_HitLightingFor == m_TracedVariant.Hash() )
                return BOOLSUCCESS;
            const bool reorder  = RayTracingReorderOffered();
            auto       acquired = Runtime::AcquireShaderVariant( "SSR/HitLighting",
                                                                 HitLightingVariant( m_TracedVariant, reorder ) );
            if ( !acquired )
                return Common::MakeFormattedError<bool>(
                     "SSR: the hit-lit ray generation ('SSR/HitLighting'{}) was refused: {}",
                     reorder ? " with DESERT_SER=1, Shader Execution Reordering" : "", acquired.GetError() );
            auto                            program = acquired.ExtractValue();
            RayTracingPipelineSpecification spec{
                 .Program = program, .HitGroups = {}, .DebugName = "SSRHitLighting" };
            for ( const std::string& name : templates )
            {
                const std::string cell = std::format( "{}/RayTracing.Hit", name );
                auto              hit  = Runtime::FindShader( cell );
                if ( !hit || !hit->IsCompiled() )
                    return Common::MakeFormattedError(
                         "SSR: the hit group table names surface template '{}', whose "
                         "hit group '{}' is not compiled",
                         name, cell );
                spec.HitGroups.push_back( std::move( hit ) );
            }
            auto pipeline = RayTracingPipeline::Create( spec );
            if ( !pipeline )
                return Common::MakeError( pipeline.GetError() );
            m_HitLightingShader    = std::move( program );
            // Published whole; the replaced one outlives the frames that may still trace it (a pass of an
            // earlier frame traces the one it captured: HitLightingPipeline()).
            std::shared_ptr<RayTracingPipeline> outgoing =
                 std::exchange( m_HitLightingPipeline, pipeline.GetValue() );
            RayTracingPipeline::Retire( std::move( outgoing ) );
            m_HitLightingTemplates = templates;
            m_HitLightingFor       = m_TracedVariant.Hash();
            return BOOLSUCCESS;
        }

        // The denoiser's history is a reprojection of the previous frame, and the previous frame is now a
        // different world — see IRenderSystem::OnSceneReplaced, kind 1.
        void OnSceneReplaced() override
        {
            m_Denoiser.InvalidateHistory();
        }

        // Camera cut — see IRenderSystem::OnTemporalHistoryReset. The trace seed is the view's noise frame
        // (TraceSeed), not a count of this system's, so only the denoiser's history is dropped here.
        void OnTemporalHistoryReset() override
        {
            m_Denoiser.InvalidateHistory();
        }

        // The two images the trace writes and the tiled passes read, both transients of this frame's graph
        // (Builder::CreateTexture): the trace (one texel per DownsampleFactor x DownsampleFactor pixel block) and the
        // tile mask (one texel per kTileSize tile).
        struct TraceTargets
        {
            RDG::TextureDesc Trace;
            RDG::TextureDesc TraceRay; // the trace texels' hit points + ray pdfs (SSR.shader TraceRayTexture)
            RDG::TextureDesc TileMask;
            // The factor the targets were sized for: the trace's push (TraceSettings) and the denoiser's
            // reconstruction (ReflectionsDenoiserInputs) take it from here, so all three agree within a frame.
            uint32_t DownsampleFactor = 2;
        };

        // The two dispatches of the compute program (SSR.shader, ShaderPush::SSRTracePush::SsrParams3.w), as UE Lumen reflections
        // classify tiles into a compacted list of trace texels and trace that list by an indirect dispatch:
        // Classify = one workgroup per tile, the tile mask + the list (TraceList); Trace = one thread per listed
        // texel. The hit-lit permutation classifies only (its ray generation traces every texel) and keeps no
        // list.
        enum class TraceStage : uint8_t
        {
            Classify,
            Trace,
            // A traced frame that is not hit-lit: Classify and Trace run the screen leg (ScreenLegVariant), which
            // lists the texels that drew a world ray (WorldList); World = the traced permutation's compute, one
            // thread per listed texel. Under the software tracer World is the near field (the mesh SDFs) and two
            // more dispatches of the same program follow over their own compacted lists (WorldList::Legs; UE
            // LumenReflectionTracing's TraceMeshSDFs, CompactReflectionTraces, TraceVoxels): WorldFarField = the
            // global field's march of the rays the near field missed, WorldHitLighting = the lighting of its hits.
            World,
            WorldFarField,
            WorldHitLighting,
        };
        [[nodiscard]] static constexpr bool IsWorldStage( const TraceStage stage )
        {
            return stage == TraceStage::World || stage == TraceStage::WorldFarField ||
                   stage == TraceStage::WorldHitLighting;
        }

        // THE TRACED TEXELS' LIST of one frame (Common/SSRTrace.glslh SsrTraceListArgsUB / SsrTraceListUB), graph
        // buffers: Args = the trace's indirect dispatch (x = workgroups, y = z = 1) + w = the texels listed, reset
        // by the graph's upload; Texels = one packed trace texel each, sized for every texel of the trace.
        struct TraceList
        {
            RDG::BufferRef Args;
            RDG::BufferRef Texels;
        };
        static constexpr std::array<uint32_t, 4> kTraceListArgsReset{ 0u, 1u, 1u, 0u };

        // GRAPH BUILD: this frame's list for @p targets, its arguments reset by the graph's upload pass.
        static TraceList CreateTraceList( RDG::Builder& graph, const TraceTargets& targets )
        {
            const uint64_t  texels = static_cast<uint64_t>( targets.Trace.Size.Width ) * targets.Trace.Size.Height;
            const TraceList list{
                 graph.CreateBuffer( RDG::BufferDesc{ sizeof( kTraceListArgsReset ) }, "SSR.TraceListArgs" ),
                 graph.CreateBuffer( RDG::BufferDesc{ std::max<uint64_t>( texels, 1u ) * sizeof( uint32_t ) },
                                     "SSR.TraceList" ) };
            graph.QueueBufferUpload( list.Args, std::as_bytes( std::span( kTraceListArgsReset ) ) );
            return list;
        }

        // THE WORLD RAYS' LIST of one traced frame (Common/SSRTrace.glslh SsrWorldListArgsUB / SsrWorldListUB),
        // graph buffers: Args = the world stage's indirect dispatch + w = the texels listed, reset by the graph's
        // upload; Rays = one SSRWorldRay (the screen's sums of a texel that drew a world ray), sized for every
        // texel of the trace - the screen leg's writes, the world stage's reads.
        // Legs (the software tracer, Common/SSRTrace.glslh THE SOFTWARE TRACER'S WORLD LEGS): Far = the rays the
        // near field (TraceStage::World) missed, Hits = the far field's hits (TraceStage::WorldFarField's), each a
        // uvec4 header - the next leg's indirect dispatch + w = entries, reset by the graph's upload - then one
        // entry per trace texel at most: Far one SSRWorldFarRay (the march itself, so the far field rebuilds no
        // texel), Hits one uvec4 (its header two: kWorldHitListReset, the list two-ended). Null without legs (the
        // hardware tracer's one ray query).
        struct WorldList
        {
            RDG::BufferRef Args;
            RDG::BufferRef Rays;
            RDG::BufferRef Far;
            RDG::BufferRef Hits;
            bool           Legs = false;
        };
        // sizeof SSRWorldRay under std430: two vec4, three floats and a uint.
        static constexpr uint64_t kWorldRayBytes = 48u;
        // A leg list's header (SsrWorldFarListUB / SsrWorldHitListUB) and a hit list entry: one uvec4 each.
        static constexpr uint64_t kWorldLegEntryBytes = 16u;
        // sizeof SSRWorldFarRay under std430: a uvec4 and two vec4 (the march's start, length, direction, seed).
        static constexpr uint64_t kWorldFarRayBytes = 48u;
        // FPS-SSR-HIT: the hit list's header (SsrWorldHitListUB), two uvec4 - the hit lighting's indirect dispatch
        // + w = the surface hits listed from the list's front, then x = the radiance cache cuts listed from its
        // back, y = both counts' running sum (the dispatch's sizing). The list is two-ended so each hit lighting
        // wave runs one path (Common/SSRTrace.glslh); the dispatch reads its arguments at offset 0 as before.
        static constexpr std::array<uint32_t, 8> kWorldHitListReset{ 0u, 1u, 1u, 0u, 0u, 0u, 0u, 0u };
        static constexpr uint64_t                kWorldHitHeaderBytes = sizeof( kWorldHitListReset );

        // GRAPH BUILD: this frame's world list for @p targets, its arguments reset by the graph's upload pass.
        // @p legs: the software tracer's (the traced frame's tracer is
        // GlobalIllumination::Tracer::SoftwareDistanceField).
        static WorldList CreateWorldList( RDG::Builder& graph, const TraceTargets& targets, const bool legs )
        {
            const uint64_t texels = std::max<uint64_t>(
                 static_cast<uint64_t>( targets.Trace.Size.Width ) * targets.Trace.Size.Height, 1u );
            WorldList list{
                 .Args =
                      graph.CreateBuffer( RDG::BufferDesc{ sizeof( kTraceListArgsReset ) }, "SSR.WorldListArgs" ),
                 .Rays = graph.CreateBuffer( RDG::BufferDesc{ texels * kWorldRayBytes }, "SSR.WorldList" ) };
            graph.QueueBufferUpload( list.Args, std::as_bytes( std::span( kTraceListArgsReset ) ) );
            if ( !legs )
                return list;
            list.Far  = graph.CreateBuffer( RDG::BufferDesc{ kWorldLegEntryBytes + texels * kWorldFarRayBytes },
                                            "SSR.WorldFarList" );
            list.Hits = graph.CreateBuffer( RDG::BufferDesc{ kWorldHitHeaderBytes + texels * kWorldLegEntryBytes },
                                            "SSR.WorldHitList" );
            list.Legs = true;
            static_assert( sizeof( kTraceListArgsReset ) == kWorldLegEntryBytes );
            graph.QueueStaticBufferUpload( list.Far, std::as_bytes( std::span( kTraceListArgsReset ) ) );
            graph.QueueStaticBufferUpload( list.Hits, std::as_bytes( std::span( kWorldHitListReset ) ) );
            return list;
        }

        // FPS-SSR-FARFIELD: the queue of the world stage's nodes for @p world (UE
        // r.Lumen.Reflections.AsyncCompute). The front layer's software legs (near field, far field, hit lighting)
        // run on the async pipe, with its denoiser (Initialize): their first graphics reader is the water / glass
        // after the opaque composite (or the scene copy that rewrites the scene colour history they sample), and
        // by then the async queue has finished the screen probes, so the legs overlap the composite, the forward
        // meshes and the opaque fog instead of lengthening the graphics queue. The opaque surface's legs stay on
        // Graphics: their reader is the composite itself, which already waits for the async screen probes
        // (FPS-SP-COMPOSITE-WAIT) - on the async FIFO behind them they would add their whole time to that wait.
        // The hardware tracer's one ray query stays on Graphics (its TLAS is the graphics queue's build).
        [[nodiscard]] RDG::PassFlags WorldStagePassFlags( const WorldList& world ) const
        {
            if ( m_Surface == ReflectingSurface::TranslucentFrontLayer && world.Legs )
                return RDG::PassFlags::Compute | RDG::PassFlags::AsyncCompute;
            return RDG::PassFlags::Compute;
        }

        // The trace resolutions the shaders know (SSR.shader's source pixel, SSDReconstructReflections' block
        // rotation): every pixel, or one pixel of each 2x2 block. Scalability Reflections.DownsampleFactor's range.
        [[nodiscard]] static constexpr bool IsSupportedDownsampleFactor( const uint32_t factor )
        {
            return factor == 1u || factor == 2u;
        }

        // Called while the frame graph is built, before any pass runs. The trace targets are sized from this
        // frame's view and @p downsampleFactor (IsSupportedDownsampleFactor; the caller reports any other) and kept
        // by no one. Nullopt: nothing to draw.
        std::optional<TraceTargets> Prepare( const uint32_t downsampleFactor )
        {
            const auto& target = m_TargetFramebuffer.lock();
            if ( !target || !m_TracePipeline )
                return std::nullopt;
            const uint32_t w = target->GetFramebufferWidth();
            const uint32_t h = target->GetFramebufferHeight();
            if ( w == 0u || h == 0u || !IsSupportedDownsampleFactor( downsampleFactor ) )
                return std::nullopt;
            const uint32_t traceW = TraceExtent( w, downsampleFactor );
            const uint32_t traceH = TraceExtent( h, downsampleFactor );
            return TraceTargets{
                 .Trace    = RDG::TextureDesc{ .Size   = { .Width = traceW, .Height = traceH },
                                               .Format = ViewTargetFormats::kSSRTrace },
                 .TraceRay = RDG::TextureDesc{ .Size   = { .Width = traceW, .Height = traceH },
                                               .Format = ViewTargetFormats::kSSRTraceRay },
                 .TileMask = RDG::TextureDesc{ .Size   = { .Width = TileGrid( w ), .Height = TileGrid( h ) },
                                               .Format = ViewTargetFormats::kSSRTileMask },
                 .DownsampleFactor = downsampleFactor,
            };
        }

        // Pass 1, the "Deferred: SSR" compute node: classify + trace, one dispatch (one workgroup
        // per tile), writing @p trace and @p tiles. gbuffer = the camera G-buffer's graph textures (albedo/normal/
        // depth at 0/1/2); sceneHistory = the view's scene colour history, imported (last frame's lit opaque
        // scene); hzb = this frame's closest-depth hierarchy (HZBRenderer); velocity = the view's velocity target
        // (FrameTransients::Velocity, written by the G-buffer pass): where a hit was on last frame's screen.
        // The G-buffer textures the three passes sample, as graph textures: albedo, normal, depth (world positions
        // are reconstructed from it, Common/ReconstructPosition.glslh).
        using GBufferInputs = std::array<RDG::TextureRef, 3>;


        // The trace's uniform block (SSR.shader SSRTraceUB, std140: two mat4), from the ViewFrame once per view
        // frame on the CPU - never inverted per workgroup in the shader. InvJitteredViewProjection keeps the name
        // every reconstructing reader uses (SSRReflectionResolveUB, DeferredUB) so the camera block can take it
        // over. Last frame's screen position of a hit is the velocity target's, not a matrix's (SSR.shader).
        struct TraceUniforms
        {
            glm::mat4 InvJitteredViewProjection;
            glm::mat4 JitteredViewProjection;
        };

        // GRAPH BUILD (before "Deferred: SSR"): this frame's TraceUniforms as a graph buffer, uploaded by the
        // graph's upload pass (Builder::QueueBufferUpload) so the trace is ordered after it.
        // The two are ViewFrame's InvJitteredViewProjection and JitteredViewProjection.
        static RDG::BufferRef UploadTraceUniforms( RDG::Builder& graph, const glm::mat4& invJitteredViewProjection,
                                                   const glm::mat4& jitteredViewProjection )
        {
            const TraceUniforms  uniforms{ invJitteredViewProjection, jitteredViewProjection };
            const RDG::BufferRef buffer =
                 graph.CreateBuffer( RDG::BufferDesc{ sizeof( TraceUniforms ) }, "SSR.TraceUB" );
            graph.QueueBufferUpload( buffer, std::as_bytes( std::span<const TraceUniforms>( &uniforms, 1 ) ) );
            return buffer;
        }

        // SETUP of the "Deferred: SSR" compute node: declares its one block (block 0) - the G-buffer normal/depth,
        // @p sceneHistory, @p hzb (all mips) and the velocity as separate textures read through the pass's shared
        // sampler states (the normal linear REPEAT, as the deferred composite reads it; the scene history linear
        // clamped; depth, HZB and velocity point-clamped - none of them in the hit-lit classify but the depth of a
        // front layer's surface test: TraceComputeReadsLinear; SSR.shader names each one's state), @p
        // trace / @p tiles as storage writes, @p uniforms (UploadTraceUniforms) as SSRTraceUB, the
        // ShaderPush::SSRTracePush bytes; the pipeline's own setters are the other route. Not prepared: nothing.
        // @p traced: the traced permutation's reads (EnsureTracedProgram first), or null for the screen alone.
        // @p frontLayer: the TranslucentFrontLayer surface's G-buffer (null for an Opaque renderer).
        // @p stage / @p list: which dispatch of the program the node runs and this frame's TraceList
        // (CreateTraceList)
        // - the classify writes it, the trace reads it and takes its indirect arguments from it. Null for the
        // hit-lit permutation's classify, which keeps no list.
        void DeclareTraceBindings( RDG::PassBuilder& pass, RDG::TextureRef trace, RDG::TextureRef traceRay,
                                   RDG::TextureRef tiles, const GBufferInputs& gbuffer, RDG::TextureRef velocity,
                                   RDG::TextureRef sceneHistory, RDG::TextureRef hzb, RDG::BufferRef uniforms,
                                   const TraceStage stage, const TraceList* list,
                                   const WorldList*        world      = nullptr,
                                   const TracedReads*      traced     = nullptr,
                                   const FrontLayerInputs* frontLayer = nullptr ) const
        {
            // A traced frame with a world list: its classify and trace run the screen leg (no tracer reads), its
            // world stage the traced permutation.
            const bool screenLeg     = traced != nullptr && world != nullptr && !IsWorldStage( stage );
            const bool tracedProgram = traced != nullptr && !screenLeg && m_TracedPipeline;
            const bool screenLegReady = screenLeg && m_ScreenLegPipeline;
            if ( !m_TracePipeline || ( traced != nullptr && !tracedProgram && !screenLegReady ) )
                return;
            const std::shared_ptr<Shader>& shader =
                 screenLeg ? m_ScreenLegShader : ( tracedProgram ? m_TracedShader : m_TraceShader );
            ComputePipeline& pipeline =
                 screenLeg ? *m_ScreenLegPipeline : ( tracedProgram ? *m_TracedPipeline : *m_TracePipeline );
            ShaderBindingLayoutCache& layout =
                 screenLeg ? m_ScreenLegLayout : ( tracedProgram ? m_TracedLayout : m_TraceLayout );
            auto block = pass.Bindings( layout.Get( shader ), Renderer::GetPipelineRouteFill( pipeline ) );
            block.Texture( SSRTraceShaderParameters::GBufferNormalTexture, gbuffer[1], RDG::Access::SampledCompute,
                           RDG::SubresourceRange::All() )
                 .Sampler( SSRTraceShaderParameters::LinearRepeatSampler, RDG::SamplerDesc::LinearRepeat() )
                 .Storage( SSRTraceShaderParameters::SsrTraceTexture, trace, RDG::Access::StorageWrite )
                 .Storage( SSRTraceShaderParameters::TraceRayTexture, traceRay, RDG::Access::StorageWrite )
                 .Storage( SSRTraceShaderParameters::TileMaskTexture, tiles, RDG::Access::StorageWrite )
                 .Uniform( SSRTraceShaderParameters::SSRTraceUB, uniforms )
                 .PushConstants<ShaderPush::SSRTracePush>();
            const bool readsLinear = TraceComputeReadsLinear( tracedProgram, m_TracedHitLit );
            if ( readsLinear )
                block.Texture( SSRTraceShaderParameters::SceneColorTexture, sceneHistory,
                               RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                     .Sampler( SSRTraceShaderParameters::LinearClampSampler, RDG::SamplerDesc::LinearClamp() )
                     .Texture( SSRTraceShaderParameters::HzbTexture, hzb, RDG::Access::SampledCompute,
                               RDG::SubresourceRange::All() )
                     .Texture( SSRTraceShaderParameters::VelocityTexture, velocity, RDG::Access::SampledCompute,
                               RDG::SubresourceRange::All() );
            if ( TraceComputeReadsDepth( readsLinear, m_Surface ) )
                block.Texture( SSRTraceShaderParameters::GBufferDepthTexture, gbuffer[2],
                               RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                     .Sampler( SSRTraceShaderParameters::PointClampSampler, RDG::SamplerDesc::PointClamp() );
            // The world stage's program keeps no trace list (SSRTrace.glslh).
            if ( list != nullptr && !IsWorldStage( stage ) )
            {
                // A storage read and the indirect-argument read of one buffer in one pass are one use
                // (RDGCompile.cpp: a buffer has no layout).
                const RDG::Access listAccess =
                     stage == TraceStage::Classify ? RDG::Access::StorageWrite : RDG::Access::StorageRead;
                block.Storage( SSRTraceShaderParameters::SsrTraceListArgsUB, list->Args, listAccess )
                     .Storage( SSRTraceShaderParameters::SsrTraceListUB, list->Texels, listAccess );
                if ( stage == TraceStage::Trace )
                    pass.Read( list->Args, RDG::Access::IndirectArgs );
            }
            if ( world != nullptr )
            {
                // Both programs declare it: the screen leg writes it (its classify only through the shared
                // declaration), the world stage reads it and takes its indirect arguments from it.
                const RDG::Access worldAccess =
                     IsWorldStage( stage ) ? RDG::Access::StorageRead : RDG::Access::StorageWrite;
                block.Storage( SSRTraceShaderParameters::SsrWorldListArgsUB, world->Args, worldAccess )
                     .Storage( SSRTraceShaderParameters::SsrWorldListUB, world->Rays, worldAccess );
                if ( stage == TraceStage::World )
                    pass.Read( world->Args, RDG::Access::IndirectArgs );
                // The software tracer's legs (one program, every leg declares both lists): the near field writes
                // the far list and the hit list (its cut spans the far field would only miss, FPS-SSR-FAR-2), the
                // far field reads the far list (its indirect arguments too) and writes the hit list, the hit
                // lighting reads that (its indirect arguments too).
                if ( world->Legs && IsWorldStage( stage ) )
                {
                    const RDG::Access farAccess =
                         stage == TraceStage::World ? RDG::Access::StorageWrite : RDG::Access::StorageRead;
                    const RDG::Access hitAccess = stage == TraceStage::WorldHitLighting
                                                       ? RDG::Access::StorageRead
                                                       : RDG::Access::StorageWrite;
                    block.Storage( SSRTraceShaderParameters::SsrWorldFarListUB, world->Far, farAccess )
                         .Storage( SSRTraceShaderParameters::SsrWorldHitListUB, world->Hits, hitAccess );
                    if ( stage == TraceStage::WorldFarField )
                        pass.Read( world->Far, RDG::Access::IndirectArgs );
                    if ( stage == TraceStage::WorldHitLighting )
                        pass.Read( world->Hits, RDG::Access::IndirectArgs );
                }
            }
            if ( tracedProgram && readsLinear )
                DeclareTracedReads( block, *traced );
            DeclareFrontLayerReads( block, frontLayer );
        }

        // SETUP of the "Deferred: Reflections (HitLighting)" node (after the classify): the hit-lit trace's block
        // - DeclareTraceBindings' reads and writes against the ray generation's program, the tile mask READ (the
        // classify wrote it), the view block @p camera (ShaderProtocols::Camera, for the hit cells' SurfaceInput
        // and the ray cone) and the traced reads. EnsureHitLightingPipeline first.
        void DeclareHitLightingBindings( RDG::PassBuilder& pass, RDG::TextureRef trace, RDG::TextureRef traceRay,
                                         RDG::TextureRef tiles, const GBufferInputs& gbuffer,
                                         RDG::TextureRef velocity, RDG::TextureRef sceneHistory,
                                         RDG::TextureRef hzb, RDG::BufferRef uniforms, RDG::BufferRef camera,
                                         const TracedReads& traced,
                                         const FrontLayerInputs* frontLayer = nullptr ) const
        {
            if ( !m_HitLightingPipeline )
                return;
            auto block = pass.Bindings( m_HitLightingLayout.Get( m_HitLightingShader ), RDG::NoOtherRouteFill() );
            block.Texture( SSRHitLightingShaderParameters::GBufferNormalTexture, gbuffer[1],
                           RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                 .Sampler( SSRHitLightingShaderParameters::LinearRepeatSampler, RDG::SamplerDesc::LinearRepeat() )
                 .Texture( SSRHitLightingShaderParameters::GBufferDepthTexture, gbuffer[2],
                           RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                 .Texture( SSRHitLightingShaderParameters::SceneColorTexture, sceneHistory,
                           RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                 .Sampler( SSRHitLightingShaderParameters::LinearClampSampler, RDG::SamplerDesc::LinearClamp() )
                 .Texture( SSRHitLightingShaderParameters::HzbTexture, hzb, RDG::Access::SampledCompute,
                           RDG::SubresourceRange::All() )
                 .Texture( SSRHitLightingShaderParameters::VelocityTexture, velocity, RDG::Access::SampledCompute,
                           RDG::SubresourceRange::All() )
                 .Sampler( SSRHitLightingShaderParameters::PointClampSampler, RDG::SamplerDesc::PointClamp() )
                 .Storage( SSRHitLightingShaderParameters::SsrTraceTexture, trace, RDG::Access::StorageWrite )
                 .Storage( SSRHitLightingShaderParameters::TraceRayTexture, traceRay, RDG::Access::StorageWrite )
                 .Storage( SSRHitLightingShaderParameters::TileMaskTexture, tiles, RDG::Access::StorageRead )
                 .Uniform( SSRHitLightingShaderParameters::SSRTraceUB, uniforms )
                 .Uniform( SSRHitLightingShaderParameters::CameraUB, camera )
                 .PushConstants<ShaderPush::SSRTracePush>();
            RayTracing::BindRayTracingSceneReads<SSRHitLightingShaderParameters>( block, traced.SceneReads );
            DeclareTracedReads( block, traced );
            DeclareFrontLayerReads( block, frontLayer );
        }

        // EXEC of the same node: the block DeclareTraceBindings declared + this frame's push constants.
        // maxDistance and thickness are WORLD distances (a world unit is a centimetre - convert through
        // Common::Units). raysPerPixel / iterations: Reflections.RaysPerPixel / Reflections.MaxSteps.
        // sceneHistoryReadable: whether the scene colour history holds the previous frame (false: the trace
        // answers nothing).
        // seed: TraceSeed( frame ) of this frame, taken at graph build (the denoiser's reconstruction reads it too).
        struct TraceSettings
        {
            int   RaysPerPixel = 1;
            int   Iterations   = 32;
            float MaxDistance  = 0.0f;
            float Intensity    = 1.0f;
            float Thickness    = 0.0f;
            // A traced method: the traced permutation (EnsureTracedProgram).
            bool Traced = false;
            // TraceTargets::DownsampleFactor of this frame's targets.
            uint32_t DownsampleFactor = 2;
            // 1 / ViewFrame::PrevPreExposure: the scene colour history is stored at LAST frame's pre-exposure; a
            // screen hit's radiance is multiplied by this so the trace's output stays absolute (the deferred
            // composite applies this frame's PreExposure to it).
            float InvPrevPreExposure = 1.0f;
            // Traced only: the composite answers the lobe past MaxRoughnessToTrace with the traced GI's rough
            // specular alone (SceneRenderer TracedGatherAnswersRoughSpecular), so a texel that rough is not traced
            // and a tile of such texels is classified empty (Common/SSRGate.glslh TracedReflectionsPixelTraces;
            // UE Lumen reflections' tile classification). False for a front layer, whose glass composes the whole
            // lobe from the trace.
            bool RoughSpecularFromGI = false;
            // Traced only: the hit-lit permutation (its compute classifies, its ray generation traces). Otherwise
            // a traced frame's classify and trace run the screen leg and its world stage the traced permutation.
            bool HitLit = false;
        };
        // The classify (TraceStage::Classify): one workgroup per tile - the tile mask, and the list the trace
        // takes.
        [[nodiscard]] Common::BoolResultStr
        RecordClassify( const RDG::PassContext& context, const glm::vec4& cameraPos, const TraceSettings& settings,
                        const bool sceneHistoryReadable, const uint32_t seed ) const
        {
            // Each pass is timed on its own because EnableSSR's default is a budget decision
            // (SceneSettings.hpp), and the whole-pass line cannot say which part to cut.
            DESERT_PROFILE_PASS( "SSR: Classify" );
            ComputePipeline* const pipeline = StagePipeline( settings, TraceStage::Classify );
            if ( pipeline == nullptr )
                return Common::MakeError( "SSR: the traced reflections' program was not made this frame" );
            const ShaderPush::SSRTracePush push =
                 MakeTracePush( cameraPos, settings, sceneHistoryReadable, seed, TraceStage::Classify );
            RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
            bindings.PushConstants( push );
            return Renderer::GetInstance().DispatchCompute( bindings, *pipeline, TileGrid( Width() ),
                                                            TileGrid( Height() ), 1 );
        }

        // The trace (TraceStage::Trace): one thread per texel the classify listed, the workgroup count from
        // @p listArgs (TraceList::Args, the node's IndirectArgs read).
        [[nodiscard]] Common::BoolResultStr RecordTraceList( const RDG::PassContext& context,
                                                             const glm::vec4&        cameraPos,
                                                             const TraceSettings&    settings,
                                                             const bool sceneHistoryReadable, const uint32_t seed,
                                                             const RDG::BufferRef listArgs ) const
        {
            DESERT_PROFILE_PASS( "SSR: Trace" );
            ComputePipeline* const pipeline = StagePipeline( settings, TraceStage::Trace );
            if ( pipeline == nullptr )
                return Common::MakeError( "SSR: the traced reflections' program was not made this frame" );
            const ShaderPush::SSRTracePush push =
                 MakeTracePush( cameraPos, settings, sceneHistoryReadable, seed, TraceStage::Trace );
            RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
            bindings.PushConstants( push );
            return Renderer::DispatchComputeIndirect( bindings, *pipeline, listArgs, 0u );
        }

        // The world stage (a traced frame that is not hit-lit), one dispatch of @p stage (IsWorldStage): World =
        // one thread per texel the screen leg listed in the world list (the whole ray, or the software tracer's
        // near field), WorldFarField / WorldHitLighting = one per entry of the software tracer's far / hit list
        // (WorldList::Legs). The workgroup count from @p args (WorldList::Args, Far or Hits: the node's
        // IndirectArgs read, its header at offset 0).
        [[nodiscard]] Common::BoolResultStr RecordWorldList( const RDG::PassContext& context,
                                                             const glm::vec4&        cameraPos,
                                                             const TraceSettings&    settings,
                                                             const bool sceneHistoryReadable, const uint32_t seed,
                                                             const TraceStage stage, const RDG::BufferRef args ) const
        {
            // The front layer's legs are profiled apart (they run on the async pipe, WorldStagePassFlags).
            if ( m_Surface == ReflectingSurface::TranslucentFrontLayer )
                return RecordFrontLayerWorldList( context, cameraPos, settings, sceneHistoryReadable, seed, stage,
                                                  args );
            switch ( stage )
            {
            case TraceStage::World:
            {
                DESERT_PROFILE_PASS( "SSR: World trace" );
                return DispatchWorldStage( context, cameraPos, settings, sceneHistoryReadable, seed, stage, args );
            }
            case TraceStage::WorldFarField:
            {
                DESERT_PROFILE_PASS( "SSR: World far field" );
                return DispatchWorldStage( context, cameraPos, settings, sceneHistoryReadable, seed, stage, args );
            }
            case TraceStage::WorldHitLighting:
            {
                DESERT_PROFILE_PASS( "SSR: World hit lighting" );
                return DispatchWorldStage( context, cameraPos, settings, sceneHistoryReadable, seed, stage, args );
            }
            case TraceStage::Classify:
            case TraceStage::Trace:
                break;
            }
            return Common::MakeError( "SSR: RecordWorldList was given a stage that is not the world's" );
        }
        // RecordWorldList of the TranslucentFrontLayer renderer: the same dispatches under their own profiler
        // rows.
        [[nodiscard]] Common::BoolResultStr
        RecordFrontLayerWorldList( const RDG::PassContext& context, const glm::vec4& cameraPos,
                                   const TraceSettings& settings, const bool sceneHistoryReadable,
                                   const uint32_t seed, const TraceStage stage, const RDG::BufferRef args ) const
        {
            switch ( stage )
            {
                case TraceStage::World:
                {
                    DESERT_PROFILE_PASS( "SSR: Front layer world trace" );
                    return DispatchWorldStage( context, cameraPos, settings, sceneHistoryReadable, seed, stage,
                                               args );
                }
                case TraceStage::WorldFarField:
                {
                    DESERT_PROFILE_PASS( "SSR: Front layer far field" );
                    return DispatchWorldStage( context, cameraPos, settings, sceneHistoryReadable, seed, stage,
                                               args );
                }
                case TraceStage::WorldHitLighting:
                {
                    DESERT_PROFILE_PASS( "SSR: Front layer hit lighting" );
                    return DispatchWorldStage( context, cameraPos, settings, sceneHistoryReadable, seed, stage,
                                               args );
                }
                case TraceStage::Classify:
                case TraceStage::Trace:
                    break;
            }
            return Common::MakeError( "SSR: RecordWorldList was given a stage that is not the world's" );
        }

        // EXEC of the hit-lit node: the same push constants as the classify's, one ray generation per trace texel,
        // the shader binding table from @p hits (this frame's RayTracingHitGroupTable, whose Templates built the
        // pipeline).
        // GRAPH BUILD: the hit-lit pipeline published right now, for the pass to capture - its exec traces the
        // one it holds, never the member a later frame's EnsureHitLightingPipeline may republish meanwhile.
        [[nodiscard]] std::shared_ptr<RayTracingPipeline> HitLightingPipeline() const
        {
            return m_HitLightingPipeline;
        }

        // @p pipeline: HitLightingPipeline() taken at this frame's graph build.
        [[nodiscard]] Common::BoolResultStr
        RecordHitLighting( const RDG::PassContext& context, const RayTracingPipeline* pipeline,
                           const glm::vec4& cameraPos, const TraceSettings& settings,
                           const bool sceneHistoryReadable, const uint32_t seed,
                           const RayTracing::RayTracingHitGroupTable& hits ) const
        {
            DESERT_PROFILE_PASS( "SSR: Hit-lit trace" );
            if ( pipeline == nullptr )
                return Common::MakeError( "SSR: the hit-lit pipeline was not made this frame" );
            const ShaderPush::SSRTracePush push =
                 MakeTracePush( cameraPos, settings, sceneHistoryReadable, seed, TraceStage::Trace );
            RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
            bindings.PushConstants( push );
            return Renderer::TraceRays( bindings, *pipeline, hits,
                                        TraceExtent( Width(), settings.DownsampleFactor ),
                                        TraceExtent( Height(), settings.DownsampleFactor ) );
        }

        // GRAPH BUILD: this frame's trace seed (the ray sequence and, at factor 2, the 2x2 block rotation): the view's
        // noise frame (ViewFrame::NoiseIndex; frozen by the measure, FrameDeterminism.hpp). The reflections converge
        // in this system's own denoiser history, so the seed cycles under every temporal method.
        [[nodiscard]] static uint32_t TraceSeed( const ViewFrame& frame )
        {
            return static_cast<uint32_t>( frame.NoiseIndex % 1024u );
        }

        // The view's temporal upscaler takes this signal raw this frame (ITemporalUpscaler::
        // TakesRawLightingSignals: DLSS Ray Reconstruction denoises it): the denoiser does not run, so its history
        // stops being the previous frame's and is dropped - the frame it resumes on starts it afresh.
        void SkipDenoise()
        {
            m_Denoiser.InvalidateHistory();
        }

        // Pass 2 (GRAPH BUILD): the screen-space denoiser over this frame's trace - see ScreenSpaceDenoiser.
        // Returns the denoised reflection the lighting composes (a transient of @p graph); invalid: not prepared.
        [[nodiscard]] RDG::TextureRef Denoise( RDG::Builder& graph, const ReflectionsDenoiserInputs& trace,
                                               const DenoiserSceneTextures& scene, const ViewFrame& frame )
        {
            return m_Denoiser.DenoiseReflections( graph, trace, scene, frame, Width(), Height() );
        }

    private:
        // RecordWorldList's dispatch, under its stage's profile scope.
        [[nodiscard]] Common::BoolResultStr DispatchWorldStage( const RDG::PassContext& context,
                                                                const glm::vec4&        cameraPos,
                                                                const TraceSettings&    settings,
                                                                const bool sceneHistoryReadable, const uint32_t seed,
                                                                const TraceStage stage, const RDG::BufferRef args ) const
        {
            ComputePipeline* const pipeline = StagePipeline( settings, stage );
            if ( pipeline == nullptr )
                return Common::MakeError( "SSR: the traced reflections' program was not made this frame" );
            const ShaderPush::SSRTracePush push = MakeTracePush( cameraPos, settings, sceneHistoryReadable, seed, stage );
            RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
            bindings.PushConstants( push );
            return Renderer::DispatchComputeIndirect( bindings, *pipeline, args, 0u );
        }

        // The compute program of @p stage (DeclareTraceBindings picks the same one): the screen alone; for a
        // traced frame the traced permutation when it is hit-lit or at the world stage, the screen leg otherwise.
        [[nodiscard]] ComputePipeline* StagePipeline( const TraceSettings& settings, const TraceStage stage ) const
        {
            if ( !settings.Traced )
                return m_TracePipeline.get();
            if ( settings.HitLit || IsWorldStage( stage ) )
                return m_TracedPipeline.get();
            return m_ScreenLegPipeline.get();
        }

        // The push constants of both trace entry points (SSR.shader's compute and its "HitLighting" ray generation).
        static ShaderPush::SSRTracePush MakeTracePush( const glm::vec4& cameraPos, const TraceSettings& settings,
                                        const bool sceneHistoryReadable, const uint32_t seed,
                                        const TraceStage stage )
        {
            const float screenLeg   = sceneHistoryReadable ? 1.0f : 0.0f;
            const float roughFromGI = settings.Traced && settings.RoughSpecularFromGI ? 1.0f : 0.0f;
            // SSR.shader's SsrParams3.w: 0 classify, 1 trace, 2 world (the software tracer's near field), 3 its
            // far field, 4 its hit lighting.
            const float traceStage = [stage]
            {
                switch ( stage )
                {
                case TraceStage::Classify:
                    return 0.0f;
                case TraceStage::Trace:
                    return 1.0f;
                case TraceStage::World:
                    return 2.0f;
                case TraceStage::WorldFarField:
                    return 3.0f;
                case TraceStage::WorldHitLighting:
                    return 4.0f;
                }
                return 0.0f;
            }();
            return ShaderPush::SSRTracePush{ glm::vec4( glm::vec3( cameraPos ), static_cast<float>( seed ) ),
                              glm::vec4( static_cast<float>( settings.RaysPerPixel ),
                                         static_cast<float>( settings.Iterations ), settings.Intensity,
                                         settings.Thickness ),
                              glm::vec4( settings.MaxDistance, screenLeg, 0.0f, 0.0f ),
                              glm::vec4( static_cast<float>( settings.DownsampleFactor ),
                                         settings.InvPrevPreExposure, roughFromGI, traceStage ) };
        }

    public:
        // The front layer permutation's reads (Common/SSRTrace.glslh DESERT_REFLECTIONS_FRONT_LAYER): a
        // TranslucentFrontLayer renderer's programs declare them, an Opaque one's do not - an absent @p frontLayer
        // on the former leaves the slots unbound and the node refused by name, never a trace from the wrong surface.
        static void DeclareFrontLayerReads( RDG::BindingBlockBuilder& block, const FrontLayerInputs* frontLayer )
        {
            if ( frontLayer == nullptr )
                return;
            block.Texture( SSRFrontLayerShaderParameters::FrontLayerNormalTexture, frontLayer->Normal,
                           RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                 .Texture( SSRFrontLayerShaderParameters::FrontLayerDepthTexture, frontLayer->Depth,
                           RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                 .Sampler( SSRFrontLayerShaderParameters::PointClampSampler, RDG::SamplerDesc::PointClamp() );
        }

        // The traced permutation's reads (SSR.shader DESERT_REFLECTIONS_TRACED), by the names its includes
        // declare.
        static void DeclareTracedReads( RDG::BindingBlockBuilder& block, const TracedReads& traced )
        {
            constexpr RDG::Access kR  = RDG::Access::StorageRead;
            constexpr RDG::Access kS  = RDG::Access::SampledCompute;
            const auto            all = RDG::SubresourceRange::All();
            block.Storage( SSRShaderParameters::GIFrameUB, traced.GIFrame, kR )
                 .Storage( SSRShaderParameters::PointLightsUB, traced.PointLights, kR )
                 .Storage( SSRShaderParameters::SpotLightsUB, traced.SpotLights, kR )
                 .BindlessRead( traced.LightFunctionAtlas, kS )
                 .Storage( SSRShaderParameters::LightGridParamsUB, traced.WorldGridParams, kR )
                 .Storage( SSRShaderParameters::LightGridWorldCellsUB, traced.WorldGridCells, kR )
                 .Storage( SSRShaderParameters::RadianceCacheParamsUB, traced.RadianceCache.Params, kR )
                 .Storage( SSRShaderParameters::RadianceCacheIndirectionUB, traced.RadianceCache.Indirection, kR )
                 .Storage( SSRShaderParameters::RadianceCacheProbesUB, traced.RadianceCache.Probes, kR )
                 .Texture( SSRShaderParameters::RadianceCacheIrradianceTexture, traced.RadianceCache.Irradiance,
                           kS, all )
                 .Texture( SSRShaderParameters::RadianceCacheDepthTexture, traced.RadianceCache.Depth, kS, all )
                 .Texture( SSRShaderParameters::RadianceCacheRadianceAtlasTexture, traced.RadianceCache.Radiance,
                           kS, all )
                 .Texture( SSRShaderParameters::EnvironmentSpecularTexture, traced.EnvSpecular, kS, all )
                 .Sampler( SSRShaderParameters::LinearClampSampler, RDG::SamplerDesc::LinearClamp() )
                 .Texture( SSRShaderParameters::GBufferATexture, traced.GBufferA, kS, all )
                 .Texture( SSRShaderParameters::GBufferEmissiveTexture, traced.GBufferEmissive, kS, all )
                 .Texture( SSRShaderParameters::GBufferShadingWordTexture, traced.GBufferShadingWord, kS, all )
                 .Sampler( SSRShaderParameters::PointClampSampler, RDG::SamplerDesc::PointClamp() );
            GlobalIllumination::DeclareTracerReads( block, traced.Tracer );
            if ( traced.Tracer.Pipeline.Hits == GlobalIllumination::HitLighting::SurfaceCache )
                GlobalIllumination::DeclareSurfaceCacheReads( block, traced.SurfaceCache );
            if ( TracedReadsCascades( traced.Tracer.Pipeline ) )
            {
                block.Texture( SSRShaderParameters::ShadowCascadesTexture, traced.ShadowCascades, kS, all )
                     .Storage( SSRShaderParameters::SsrShadowUB, traced.Shadow, kR );
                // FPS-GI-VOXEL-LIGHT-2: SSRTrace.glslh GI_VOXEL_LIGHTING_BINDING, the same condition.
                GlobalIllumination::DeclareVoxelLightingReads( block, traced.Tracer, kS );
            }
        }

        // Whether the traced permutation of @p pipeline reads the view's cascades (SSRTrace.glslh: the software
        // tracer over the surface cache, DESERT_GI_TRACER_SOFTWARE without DESERT_GI_HIT_LIGHTING_IN_PLACE) - the
        // one statement of that condition for the shader's #if, DeclareTracedReads and the reads' producer
        // (SceneRenderer::MakeTracedReflectionReads).
        [[nodiscard]] static bool TracedReadsCascades( const GlobalIllumination::Pipeline& pipeline )
        {
            return pipeline.Tracer == GlobalIllumination::Tracer::SoftwareDistanceField &&
                   pipeline.Hits == GlobalIllumination::HitLighting::SurfaceCache;
        }

        // Whether the compute program DeclareTraceBindings binds (@p tracedProgram: the traced permutation, built
        // hit-lit when @p hitLit) carries the texel trace and so its linear, point and traced reads - the scene
        // colour history, LinearClampSampler, the HZB, the velocity, DeclareTracedReads (the depth and
        // PointClampSampler: TraceComputeReadsDepth). The one statement of SSR.shader's compute #if
        // (DESERT_REFLECTIONS_HIT_LIGHTING defines DESERT_SSR_TRACE_NO_LINEAR_READS, Common/SSRTrace.glslh): the
        // hit-lit compute only classifies, its "HitLighting" ray generation traces.
        [[nodiscard]] static bool TraceComputeReadsLinear( const bool tracedProgram, const bool hitLit )
        {
            return !( tracedProgram && hitLit );
        }

        // Whether that compute program reads the G-buffer depth through PointClampSampler: the texel trace does
        // (@p readsLinear, TraceComputeReadsLinear), and a TranslucentFrontLayer @p surface's classify does too -
        // its surface test (SSRSurfaceNormal). SSRTrace.glslh's
        // `!DESERT_SSR_TRACE_NO_LINEAR_READS || DESERT_REFLECTIONS_FRONT_LAYER`.
        [[nodiscard]] static bool TraceComputeReadsDepth( const bool readsLinear, const ReflectingSurface surface )
        {
            return readsLinear || surface == ReflectingSurface::TranslucentFrontLayer;
        }

    private:

        // Screen pixels per tile edge. The grid is ceil(size / kTileSize) and SSR.shader stretches the
        // tiles over the target, so every pixel belongs to exactly one tile.
        static constexpr uint32_t kTileSize = 8;
        static uint32_t           TileGrid( uint32_t pixels )
        {
            return ( pixels + kTileSize - 1u ) / kTileSize;
        }
        // The view's size in pixels (the trace's is TraceExtent of it).
        [[nodiscard]] uint32_t Width() const
        {
            return m_TargetFramebuffer.lock()->GetFramebufferWidth();
        }
        [[nodiscard]] uint32_t Height() const
        {
            return m_TargetFramebuffer.lock()->GetFramebufferHeight();
        }
        // The trace's size along one axis: one texel per @p factor pixels, rounded up so a partial edge block still
        // has a texel.
        static uint32_t TraceExtent( const uint32_t pixels, const uint32_t factor )
        {
            return ( pixels + factor - 1u ) / factor;
        }

        std::shared_ptr<Shader>               m_TraceShader;
        // The trace's block layout, derived from the shader's reflection once per compile (not per frame).
        mutable ShaderBindingLayoutCache      m_TraceLayout;
        std::shared_ptr<ComputePipeline>      m_TracePipeline;
        // The traced permutation (EnsureTracedProgram) and the tracer it was compiled for.
        std::shared_ptr<Shader>          m_TracedShader;
        mutable ShaderBindingLayoutCache m_TracedLayout;
        std::shared_ptr<ComputePipeline> m_TracedPipeline;
        GlobalIllumination::Pipeline     m_TracedFor{};
        bool                             m_TracedHitLit = false;
        Core::ShaderVariant              m_TracedVariant;
        // The traced methods' screen leg (ScreenLegVariant, EnsureTracedProgram): one per surface, any tracer.
        std::shared_ptr<Shader>          m_ScreenLegShader;
        mutable ShaderBindingLayoutCache m_ScreenLegLayout;
        std::shared_ptr<ComputePipeline> m_ScreenLegPipeline;
        // The hit-lit trace (Reflections.HitLighting): its ray generation program (the traced permutation's
        // "SSR/HitLighting" pass), its ray tracing pipeline and the templates whose hit groups it was built with.
        std::shared_ptr<Shader>               m_HitLightingShader;
        mutable ShaderBindingLayoutCache      m_HitLightingLayout;
        std::shared_ptr<RayTracingPipeline>   m_HitLightingPipeline;
        std::vector<std::string>              m_HitLightingTemplates;
        uint64_t                              m_HitLightingFor = 0;
        ScreenSpaceDenoiser                   m_Denoiser{ DenoiserSignal::Reflections };
        ReflectingSurface                     m_Surface = ReflectingSurface::Opaque;
    };
} // namespace Desert::Graphic::System

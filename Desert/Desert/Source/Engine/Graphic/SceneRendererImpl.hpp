#pragma once

// PRIVATE to the renderer (UE: FSceneRenderer in SceneRendering.h): the view's members and passes. Only the
// SceneRenderer*.cpp translation units include it; everything else holds the interface (SceneRenderer.hpp).
#include <Engine/Graphic/Systems/Scene/Weather/RainStreakRenderer.hpp>
#include <Engine/Graphic/SceneRenderer.hpp>
#include <Engine/Graphic/GpuMemoryBudget.hpp>

#include <Engine/Core/Camera.hpp>
#include <Engine/Animation/AnimationUpdateRate.hpp>

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <string_view>
#include <unordered_set>
#include <vector>

#include <Engine/Graphic/VirtualGeometry/VisibilityBuffer.hpp>
#include <Engine/Graphic/Systems/Scene/Grass/GrassRenderer.hpp>
#include <Engine/Graphic/InstanceCullDistance.hpp>
#include <Engine/Graphic/InstanceWind.hpp>
#include <Engine/Graphic/Systems/RenderSystem.hpp>

#include <Engine/Graphic/Renderer.hpp>
#include <Engine/Assets/FrameRetireQueue.hpp>
#include <Engine/Core/Frustum.hpp>
#include <Common/Core/Math/AABB.hpp>
#include <Engine/ShaderResources/StorageBuffer.hpp>
#include <Engine/Graphic/RDG/RDGResources.hpp>
#include <Engine/Graphic/Systems/RayTracing/RayTracingSceneReads.hpp>
#include <Engine/Graphic/RenderMethods.hpp>
#include <Engine/Graphic/RenderPassDeclaration.hpp>
#include <Engine/Graphic/ResourceLedger.hpp>
#include <Engine/Graphic/Materials/MaterialExecutor.hpp>
#include <Engine/Graphic/Materials/MaterialOverrides.hpp>
#include <Engine/Graphic/Materials/SceneResources.hpp>
#include <Engine/Graphic/ShaderProtocols/PointLight.hpp>
#include <Engine/Graphic/ShaderProtocols/SpotLight.hpp>
#include <Engine/Graphic/Systems/Scene/Decals/DecalRenderer.hpp>
#include <Engine/Graphic/Systems/Scene/Lights/LightFunctionAtlas.hpp>
#include <Engine/Graphic/LocalShadows.hpp>
#include <Engine/Graphic/ShadowCascades.hpp>
#include <Engine/Graphic/AtmosphereEnv.hpp>
#include <Engine/Graphic/Clouds/CloudShadowPayload.hpp>
#include <Engine/Graphic/SkySettings.hpp>
#include <Engine/Graphic/SunLightFx.hpp>
#include <Engine/Graphic/ViewMemory.hpp>
#include <Engine/Graphic/ViewTargetFormats.hpp>
#include <Engine/Graphic/ViewTargetLayouts.hpp>
#include <Engine/Graphic/WindGust.hpp>
#include <Engine/Graphic/ViewResources.hpp>
#include <Engine/Graphic/View/SceneViewState.hpp>
#include <Engine/Graphic/GpuDriven/CullPhaseCounts.hpp>
#include <Engine/Graphic/Render/StaticSceneSnapshot.hpp>
#include <Engine/Graphic/GpuDriven/DrawCommandCache.hpp>
#include <Engine/Graphic/GpuDriven/GpuSceneRegistry.hpp>
#include <Engine/Graphic/GpuDriven/InstanceCulling.hpp>
#include <Engine/Graphic/GpuDriven/InstanceCullValidation.hpp>
#include <Engine/Graphic/View/SunVisibilityResolve.hpp>
#include <Engine/Graphic/View/DepthOfField.hpp>
#include <Engine/Graphic/View/MotionBlur.hpp>
#include <Engine/Graphic/View/GrassCoverage.hpp>
#include <Engine/Graphic/View/SpatialUpscale.hpp>
#include <Engine/Graphic/View/TemporalUpscaler.hpp>
#include <Common/Core/Logger.hpp>
#include <Engine/Core/ViewBudget.hpp>
#include <Engine/Core/WorldParameterInstance.hpp>
#include <Engine/Graphic/Environment/SceneEnvironment.hpp>
#include <Engine/Graphic/Pipeline.hpp>
#include <Engine/Graphic/SystemRasterPass.hpp>
#include <Engine/Graphic/PipelineCache.hpp>
#include <Engine/Core/Camera.hpp>

#include <Common/Core/Events/WindowEvents.hpp>
#include <Common/Core/Units.hpp>
#include <unordered_map>
#include <functional>
#include <optional>
#include <string>
#include <span>
#include <Common/Settings/MachineSettings.hpp>
#include <Common/Settings/Scalability.hpp>
#include <Engine/Graphic/LightGrid.hpp>
#include <Engine/Graphic/DistanceField/GlobalDistanceField.hpp>
#include <Engine/Graphic/Deformation/DeformationFieldRenderer.hpp>

#include "Systems/Scene/Mesh/VirtualShadowInvalidation.hpp"
#include "Systems/Scene/Skybox/SkyboxRenderer.hpp"
#include "Systems/Scene/Terrain/TerrainRenderer.hpp"
#include "Systems/Scene/SceneFXSystem.hpp"
#include "Systems/Scene/SingleLayerWaterPass.hpp"
#include "Systems/Scene/PostProcessing/TonemapRenderer.hpp"
#include "Systems/Scene/Deferred/PopulateSceneDepthRenderer.hpp"
#include "Systems/Scene/PostProcessing/JumpFloodOutlineRenderer.hpp"
#include "Systems/Scene/PostProcessing/FXAARenderer.hpp"
#include "Systems/Scene/PostProcessing/SMAARenderer.hpp"
#include "Systems/Scene/PostProcessing/BackdropBlurRenderer.hpp"
#include "Systems/Scene/PostProcessing/BloomRenderer.hpp"
#include "Systems/Scene/PostProcessing/LensFlareRenderer.hpp"
#include "Systems/Scene/PostProcessing/LightShaftRenderer.hpp"
#include "Systems/Scene/PostProcessing/AutoExposureRenderer.hpp"
#include "Systems/Scene/Deferred/DeferredLightingRenderer.hpp"
#include "Systems/Scene/Deferred/SSAORenderer.hpp"
#include "Systems/Scene/Deferred/SSGIRenderer.hpp"
#include "Systems/Scene/Deferred/CopyRenderer.hpp"
#include "Systems/Scene/Deferred/VelocityViewRenderer.hpp"
#include "Systems/Scene/Deferred/IndirectViewRenderer.hpp"
#include <Engine/Graphic/DistanceField/GlobalDistanceField.hpp>
#include <Engine/Graphic/GlobalIllumination/IrradianceFieldGather.hpp>
#include <Engine/Graphic/GlobalIllumination/ScreenProbeGather.hpp>
#include <Engine/Graphic/GlobalIllumination/WorldRadianceCache.hpp>
#include <Engine/Graphic/GlobalIllumination/SurfaceCacheRenderer.hpp>
#include "Systems/Scene/Deferred/DepthExpandRenderer.hpp"
#include "Systems/Scene/Deferred/HZBRenderer.hpp"
#include "Systems/Scene/Deferred/SubsurfaceRenderer.hpp"
#include "Systems/Scene/Deferred/SSRRenderer.hpp"
#include "Systems/Scene/Deferred/SceneColorHistoryRenderer.hpp"
#include "Systems/Scene/Clouds/VolumetricCloudRenderer.hpp"
#include "Systems/Scene/Fog/HeightFogRenderer.hpp"
#include "Systems/Scene/Fog/VolumetricFogRenderer.hpp"
#include "Systems/Scene/Fog/HeterogeneousVolumeRenderer.hpp"
#include "Systems/Scene/Translucency/TranslucencyLightingVolume.hpp"

#include <Engine/Core/PostProcessSettings.hpp>
#include <Engine/Core/SceneSettings.hpp>
#include <Engine/Graphic/DebugViewState.hpp>

#include <Engine/Graphic/IRenderSystem.hpp>
#include <Engine/Graphic/ExtensionPass.hpp>
#include <Engine/Graphic/Systems/RayTracing/RayTracingProgramHit.hpp>
#include <Engine/Graphic/Systems/RayTracing/RayTracingSceneRenderer.hpp>
#include <Engine/Graphic/Systems/Scene/Terrain/LandscapeRayTracing.hpp>
#include <Engine/Graphic/Systems/Scene/Deferred/ScreenSpaceDenoiser.hpp>
#include <Engine/Graphic/Systems/Scene/Shadows/DistanceFieldShadow.hpp>
#include <Engine/Graphic/Systems/Scene/Shadows/MegaLights.hpp>
#include <Engine/Graphic/Systems/Scene/Shadows/MegaLightsVolume.hpp>
#include <Engine/Graphic/Systems/Scene/Shadows/RayTracedLocalShadow.hpp>
#include <Engine/Graphic/Systems/Scene/Shadows/RayTracedSunShadow.hpp>
#include <Engine/Graphic/Systems/Scene/Translucency/RayTracedTranslucency.hpp>
#include <Engine/Graphic/Systems/Scene/Mesh/ForwardPrepassStats.hpp>
#include <Engine/Graphic/Systems/Scene/Shadows/VirtualShadowMap.hpp>
#include <Engine/Graphic/API/UnreadRelease.hpp>
#include <Engine/Graphic/Systems/Scene/PathTracing/PathTracer.hpp>
#include <Engine/Graphic/GlobalIllumination/GITracing.hpp>
#include <Engine/Graphic/PrimitiveReadout.hpp>

namespace Desert::Graphic
{
    /**
     * The view's render systems, ONE TYPED MEMBER PER PASS (UE: FSceneRenderer's passes are members, not a
     * name lookup). A null member is a pass this view did not register (a scene capture, a feature that is off);
     * every reader tests it. SceneRenderer::RegisterSystem fills a member and keeps its registration order.
     */
    struct SceneRenderSystems
    {
        std::shared_ptr<System::SkyboxRenderer>                     Skybox;
        std::shared_ptr<System::MeshRenderer>                       Mesh;
        std::shared_ptr<System::JumpFloodOutlineRenderer>           JumpFlood;
        std::shared_ptr<System::TerrainRenderer>                    Terrain;
        std::shared_ptr<System::GrassRenderer>                      Grass;
        std::shared_ptr<System::ISingleLayerWaterPass>              Water;
        std::shared_ptr<System::TonemapRenderer>                    Tonemap;
        std::shared_ptr<System::CombineLUTsRenderer>                CombineLUTs;
        std::shared_ptr<System::BackdropBlurRenderer>               BackdropBlur;
        std::shared_ptr<System::BloomRenderer>                      Bloom;
        std::shared_ptr<System::LightShaftRenderer>                 LightShaft;
        std::shared_ptr<System::LensFlareRenderer>                  LensFlare;
        std::shared_ptr<System::SSAORenderer>                       SSAO;
        std::shared_ptr<System::DepthExpandRenderer>                DepthExpand;
        std::shared_ptr<System::SceneDepthResolveRenderer>          SceneDepthResolve;
        std::shared_ptr<System::GraphColorResolveRenderer>          GraphColorResolve;
        std::shared_ptr<System::CopyRenderer>                       SceneColorCopy;
        std::shared_ptr<System::VelocityViewRenderer>               VelocityView;
        std::shared_ptr<System::IndirectViewRenderer>               IndirectView;
        std::shared_ptr<System::HeightFogRenderer>                  HeightFog;
        std::shared_ptr<System::VolumetricFogRenderer>              VolumetricFog;
        std::shared_ptr<System::HeterogeneousVolumeRenderer>        HeterogeneousVolume;
        std::shared_ptr<System::TranslucencyLightingVolumeRenderer> TranslucencyLightingVolume;
        std::shared_ptr<System::VolumetricCloudRenderer>            VolumetricCloud;
        std::shared_ptr<System::RainStreakRenderer>                 RainStreaks;
        std::shared_ptr<System::ISceneFXSystem>                     Particle;
        std::shared_ptr<System::DeferredLightingRenderer>           DeferredLighting;
        std::shared_ptr<System::SubsurfaceRenderer>                 Subsurface;
        std::shared_ptr<System::AutoExposureRenderer>               AutoExposure;
        std::shared_ptr<System::LocalExposureRenderer>              LocalExposure;
        std::shared_ptr<System::FXAARenderer>                       FXAA;
        std::shared_ptr<System::SMAARenderer>                       SMAA;
        std::shared_ptr<System::SSRRenderer>                        SSR;
        std::shared_ptr<System::PathTracer>                         PathTracer;
        std::shared_ptr<System::HZBRenderer>                        HZB;
        std::shared_ptr<System::SceneColorHistoryRenderer>          SceneColorHistory;
        // Lumen-style front-layer reflections: an SSR instance of its own, registered on first use.
        std::shared_ptr<System::SSRRenderer> FrontLayerReflections;
    };

    class SceneRendererImpl final : public SceneRenderer
    {
        friend class SceneRenderer; // SceneRenderer::Create and the live-view statics
    public:
        // The SceneRenderer interface (SceneRenderer.hpp documents each call), then the view's passes.
        SceneRendererImpl( const ViewExtent& extent, const ViewProfile& profile = kSceneViewProfile,
                           ResourceOwnerInstance accountUnder = ResourceOwnerInstance{} );
        ~SceneRendererImpl();
        [[nodiscard]] const ShadowQuality& GetShadowQuality() const override
        {
            return m_ViewProfile.Shadows;
        }
        [[nodiscard]] int GetDisplacementDicingRate() const override
        {
            return m_DisplacementDicingRate;
        }
        [[nodiscard]] bool IsSceneCapture() const override
        {
            return m_ViewProfile.SceneCapture;
        }
        [[nodiscard]] LocalShadowCache* GetFrameLocalShadows() const override
        {
            return m_FrameLocalShadows;
        }
        void                                   Init() override;
        bool                                   AdvanceRendererBuild() override;
        [[nodiscard]] Common::BoolResultStr    BeginScene( const Desert::Core::Scene& scene,
                                                           Core::Camera*              camera ) override;
        void                                   OnUpdate( const UpdateInfo& sceneRenderInfo ) override;
        [[nodiscard]] Common::BoolResultStr    EndScene() override;
        [[nodiscard]] bool                     ReadsReflectionCaptures() const override;
        [[nodiscard]] uint64_t                 GetEnvironmentIdentity() override;
        [[nodiscard]] std::shared_ptr<Image2D> GetSceneColorImage() const override;
        void                                   RequestLinearCapture() override;
        [[nodiscard]] std::shared_ptr<Image2D> GetLinearCaptureImage() const override;
        [[nodiscard]] float                    GetLinearCapturePreExposure() const override;
        void                                   SetFrameDeterminism( const FrameDeterminism& determinism ) override;
        [[nodiscard]] std::shared_ptr<Image2D> GetHdrRenditionImage() const override;
        void                                   LogHdrRenditionPeak() const override;
        void                                   Resize( const uint32_t width, const uint32_t height ) override;
        void                                   ResizeRenderTargets( ViewExtent render ) override;
        void                                   ResetTemporalHistory() override;
        void                                   SettleExposure() override;
        void                                   ReleaseWorldResources() override;
        [[nodiscard]] const ViewExtent&        GetViewExtent() const override
        {
            return m_ViewExtent;
        }
        [[nodiscard]] bool IsWithinMaxDrawDistance( const Mesh* mesh, const glm::mat4& transform,
                                                    float maxDrawDistance ) const override;
        void SubmitMesh( const Mesh* mesh, const MaterialSlotBindingPtr& materialSlots, const glm::mat4& transform,
                         const RenderSubmissionExtra& extra ) override;
        void SubmitStaticScene( const Render::StaticSceneSnapshot& scene ) override;
        void SetLODPreview( uint32_t entity, int level ) override;
        [[nodiscard]] int LODPreviewFor( uint32_t entity, int authoredForcedLOD ) const override;
        void SubmitLandscapeTile( const std::shared_ptr<Image2D>& heightmap, const System::LandscapeTileDraw& tile,
                                  const std::shared_ptr<const MaterialOverrides>& overrides,
                                  const System::LandscapeWeightDraw&              weights ) override;
        void SubmitLandscapeGrass( const System::GrassFieldDraw& draw ) override;
        System::ISingleLayerWaterPass* GetSingleLayerWaterPass() override
        {
            return m_Systems.Water.get();
        }
        void SubmitGenericMesh( uint32_t entity, Mesh* mesh, const glm::mat4& transform,
                                const std::string& shaderName, const MaterialOverrides& overrides, bool outlined,
                                Image2D* directTexture, const std::string& directTextureSampler, bool castShadows,
                                bool visibleInRayTracing, const RayTracing::RayTracingProgramHit& rayHit,
                                GenericValuesRevision revision ) override;
        void SubmitSlotMaterialMesh( uint32_t entity, Mesh* mesh, const glm::mat4& transform, Material* material,
                                     uint64_t visibleSubmeshMask, bool outlined = false, bool castShadows = false,
                                     uint32_t motionPart = 0 ) override;
        [[nodiscard]] uint32_t                                          GetIsmInstancesDrawn() const override;
        [[nodiscard]] const Engine::Neural::NrcStats*                   GetRadianceCacheStats() const override;
        [[nodiscard]] System::PathTracerRadianceCacheStatus             GetRadianceCacheStatus() const override;
        [[nodiscard]] const std::vector<GpuDriven::CullPhaseViewCount>& GetDrawBinPhaseCounts() const override
        {
            return m_DrawBinPhaseCounts.LastCounts();
        }
        [[nodiscard]] const System::CloudMarchCounters* GetCloudMarchCounters() const override
        {
            return m_Systems.VolumetricCloud ? &m_Systems.VolumetricCloud->LastMarchCounters() : nullptr;
        }
        // The GI cache getters below read pointers only the game thread changes - BeginScene's transition
        // (ReleaseUnread, MakeReadGICaches) and ReleaseWorldResources, both with the render task joined - never a
        // view task: a reader on the game thread between frames sees the cache the next frame records with.
#if DESERT_DEV_INSTRUMENTS
        [[nodiscard]] const GlobalIllumination::ScreenProbeMissReasons* GetScreenProbeMissReasons() const override
        {
            return m_ScreenProbeGather ? &m_ScreenProbeGather->LastMissReasons() : nullptr;
        }
        [[nodiscard]] const GlobalIllumination::ScreenProbeCensus* GetScreenProbeCensus() const override
        {
            return m_ScreenProbeGather ? &m_ScreenProbeGather->LastCensus() : nullptr;
        }
#endif
        [[nodiscard]] const GlobalIllumination::RadianceCacheUpdateCounts*
        GetRadianceCacheUpdateCounts() const override
        {
            return m_RadianceCache ? &m_RadianceCache->LastUpdateCounts() : nullptr;
        }
        [[nodiscard]] VirtualGeometryCounts              GetVirtualGeometryCounts() const override;
        [[nodiscard]] ExposureReadout                    GetExposureReadout() const override
        {
            return m_ExposureReadout;
        }
        [[nodiscard]] bool                               SunShadowIsVirtual() const override;
        [[nodiscard]] const GpuDriven::DrawCommandCache* GetDrawCommandCache() const override;
        [[nodiscard]] uint32_t                           GetStandInDraws() const override;
        [[nodiscard]] uint64_t                           GetViewTrianglesDrawn() const override;
        [[nodiscard]] System::ForwardPrepassStats        GetForwardPrepassStats() const override;
        float NoteTextureDemand( const Mesh& mesh, std::span<const glm::mat4> transforms,
                                 std::span<const Material* const> materials,
                                 const MaterialOverrides*         overrides = nullptr ) const override;
        float NoteTextureDemandOfBounds( const Common::Math::AABB& local, std::span<const glm::mat4> transforms,
                                         std::span<const Material* const> materials,
                                         const MaterialOverrides*         overrides = nullptr ) const override;
        float NoteInstanceFieldDemand( const Mesh&                                          mesh,
                                       const std::shared_ptr<const std::vector<glm::mat4>>& transforms,
                                       std::span<const Material* const> materials ) const override;
        void  SubmitInstancedScene( const Render::InstancedSceneSnapshot& scene,
                                    const Render::InstancedSceneFrame&    frame ) override;
        void  SetEnvironment( const std::shared_ptr<MaterialSkybox>& material, const SkyLook& look ) override;
        void  SetOutlineSettings( const glm::vec3& color, float width, float smoothness, bool enabled ) override;
        void  SetDebugView( const DebugViewState& state ) override;
#if DESERT_DEV_INSTRUMENTS
        void                                  WatchPrimitive( uint32_t entity ) override;
        [[nodiscard]] const PrimitiveReadout* GetPrimitiveReadout() const override
        {
            return m_PrimitiveReadout.has_value() ? &*m_PrimitiveReadout : nullptr;
        }
#endif
        void SetQuality( const Common::Scalability::ResolvedQuality& quality ) override;
        [[nodiscard]] std::span<const System::ParticleViewEmitterCull> ParticleViewEmitterCulls() const override;
        [[nodiscard]] const RenderMethods&                             GetRenderMethods() const override
        {
            return m_RenderMethods;
        }
        [[nodiscard]] EmissiveLightCounters GetEmissiveLightCounters() const override;
        [[nodiscard]] const DebugViewState& GetDebugView() const override
        {
            return m_DebugView;
        }
        std::optional<Environment> GetEnvironment() override;
        void                       BorrowEnvironment( std::optional<Environment> environment ) override;
        void                       ShareGlobalDistanceField( DistanceField::GlobalDistanceField* field ) override;
        void SetProceduralSky( bool enabled, const glm::vec3& sunDir, bool bakeNow, const SkySettings& sky,
                               const SunLightFx& fx, const AtmosphereLight1& light1 ) override;
        void SetHeightFog( bool present, const ECS::ExponentialHeightFogData& data, float fogHeightY ) override;
        void SetVolumetricClouds( bool present, const ECS::VolumetricCloudData& data, const glm::vec3& windOffset,
                                  const glm::vec3&                      windDirection,
                                  const std::vector<HeroCloudInstance>& heroClouds ) override;
        void SetWindGust( const glm::vec4& gust, const glm::vec4& prevGust,
                          const glm::vec2& directionalVelocityXZ ) override
        {
            m_WindGust                  = gust;
            m_PrevWindGust              = prevGust;
            m_DirectionalWindVelocityXZ = directionalVelocityXZ;
            m_LocalWindCandidates.clear();
        }
        void AddLocalWindSource( const LocalWindCandidate& source ) override
        {
            m_LocalWindCandidates.push_back( source );
        }
        const AtmosphereEnv&                GetAtmosphere() const override;
        CloudEnvironmentBake                BuildCloudEnvironmentBake() override;
        bool                                IsCloudVolumeBaking() const override;
        [[nodiscard]] SkyLightState         GetSkyLightState() const override;
        [[nodiscard]] bool                  SkyLightRecapturesFor( const glm::vec3& sunDir ) const override;
        [[nodiscard]] bool                  DrawsVolumetricClouds() const override;
        float                               CloudVolumeBakeProgress() const override;
        [[nodiscard]] uint64_t              HeldBytes() const override;
        [[nodiscard]] ViewLedgerMemory      TakeLedgerMemory() const override;
        [[nodiscard]] ResourceOwnerInstance GetLedgerInstance() const override
        {
            return m_LedgerView.Instance;
        }
        Core::Camera* const& GetMainCamera() const override
        {
            return m_SceneInfo.ActiveCamera;
        }
        [[nodiscard]] const std::vector<System::VsmLocalLightStats>& GetVirtualShadowLocalStats() const override
        {
            return m_VirtualShadowMap.GetLocalLightStats();
        }
        [[nodiscard]] const System::VsmPageStats& GetVirtualShadowPageStats() const override
        {
            return m_VirtualShadowMap.GetPageStats();
        }
        [[nodiscard]] const ViewFrame* GetViewFrame() const override
        {
            return m_CurrentViewFrame;
        }
        const ShaderProtocols::DirectionLight& GetDirectionLights() const override
        {
            return m_DirectionLights;
        }
        [[nodiscard]] const std::optional<AtmosphereLight1Frame>& GetAtmosphereLight1() const override
        {
            return m_AtmosphereLight1;
        }
        [[nodiscard]] std::shared_ptr<Image2D> GetShadowCascadeCacheImage( uint32_t cascade ) const override;
        [[nodiscard]] uint32_t                 GetShadowCascadeCount() const override;
        const std::shared_ptr<Image2D>         GetFinalImage() override;
        std::shared_ptr<Framebuffer>           GetDisplayFramebuffer() const override;
        std::shared_ptr<Image2D>               GetComputeSceneDepth() const override;
        const std::shared_ptr<Framebuffer>&    GetTargetFramebuffer() const override
        {
            return m_TargetFramebuffer;
        }
        const std::shared_ptr<Framebuffer>& GetGBuffer() const override
        {
            return m_GBuffer;
        }
        Core::RenderPath GetRenderPath() const override
        {
            return m_RenderPath;
        }
        [[nodiscard]] bool ParallelSetup() const override
        {
            return m_ParallelSetup;
        }
        [[nodiscard]] bool                                      LocalShadowsAreVirtual() const override;
        [[nodiscard]] bool                                      LocalLightsReadVirtualPages() const override;
        [[nodiscard]] Common::Scalability::StochasticSources    StochasticTraceSources() const override;
        [[nodiscard]] const std::vector<StochasticLightMethod>& GetStochasticLightMethods() const override
        {
            return m_StochasticLightMethods;
        }
        [[nodiscard]] const System::VirtualShadowMapQuality& GetVirtualShadowQuality() const override
        {
            return m_VirtualShadowQuality;
        }
        PipelineCache& GetPipelineCache() override
        {
            return m_PipelineCache;
        }
        bool IsScenePlaying() const override
        {
            return m_ScenePlaying;
        }
        void                               AddPointLight( const ShaderProtocols::PointLightPayload& pointLight,
                                                          const LocalLightShadowSettings&           shadow,
                                                          const System::LightFunctionProxy&         function ) override;
        const ShaderProtocols::PointLight& GetPointLights() const override
        {
            return m_PointLight;
        }
        void AddDecal( const System::DecalProxy& decal ) override;
        void AddSpotLight( const ShaderProtocols::SpotLightPayload& spotLight,
                           const LocalLightShadowSettings&          shadow,
                           const System::LightFunctionProxy&        function ) override;
        void AddLocalFogVolume( const LocalFogVolumeGpu& volume ) override;
        void AddHeterogeneousVolume( const HeterogeneousVolumeInstance& volume ) override;
        const ShaderProtocols::SpotLight& GetSpotLights() const override
        {
            return m_SpotLight;
        }
        CloudShadowInput    GetCloudShadowInput() const override;
        [[nodiscard]] float GetWorldParameterScalar( std::string_view name ) const override;
        [[nodiscard]] const std::shared_ptr<ShaderResources::StorageBuffer>&
        GetWorldParametersBuffer() const override
        {
            return m_WorldParameters;
        }
        [[nodiscard]] FrameSun GetFrameSun() const override
        {
            FrameSun sun;
            if ( const auto& dl = m_DirectionLights.DirectionLights; !dl.empty() )
            {
                sun.Direction      = dl[0].Direction;
                sun.ColorIntensity = dl[0].ColorIntensity;
            }
            return sun;
        }
        [[nodiscard]] FrameSun GetFrameLight1() const override
        {
            if ( !m_AtmosphereLight1 )
                return FrameSun{ .ColorIntensity = glm::vec4( 0.0f ) };
            return FrameSun{ .Direction      = m_AtmosphereLight1->Light.Direction,
                             .ColorIntensity = m_AtmosphereLight1->Light.ColorIntensity };
        }
        [[nodiscard]] GlobalIllumination::LightingHistoryKey GetFrameLightingHistoryKey() override
        {
            const FrameSun sun    = GetFrameSun();
            const FrameSun light1 = GetFrameLight1();
            GlobalIllumination::LightingHistoryKey key{ .SunDirection         = sun.Direction,
                                                        .SunColorIntensity    = sun.ColorIntensity,
                                                        .Light1Direction      = light1.Direction,
                                                        .Light1ColorIntensity = light1.ColorIntensity };
            if ( const auto& env = GetEnvironment(); env.has_value() )
            {
                const SkyLookGPU look = ToGPU( env->Look );
                key.SkyEnvironment    = EnvironmentIdentity( env );
                key.SkyGain           = look.Gain;
                key.SkyYawCosSin      = look.YawCosSin;
            }
            return key;
        }
        [[nodiscard]] std::span<const GlobalIllumination::LocalLighting> GatherFrameLocalLighting() override;
        [[nodiscard]] SceneResources::ContactShadowSettings
        GetContactShadowSettings( const ViewFrame& frame, bool hasOpaqueDepth ) const override;
        [[nodiscard]] SceneResources::ShadowFilterSettings GetShadowFilterSettings() const override;
        [[nodiscard]] bool                                 SubsurfaceHistoryConverging() const override;
        [[nodiscard]] bool                                 GrassInstancesSettling() const override;

    private:
        // THIS VIEW in the resource ledger (RT-LEDGER-2). Its RT rows — the TLAS storage, the landscape tiles'
        // buffers and BLASes — carry this instance (the RT block's scope in OnUpdate); HeldBytes reads them back
        // from the ledger. DECLARED FIRST so it is destroyed LAST: its destructor reads the ledger after every
        // member that held a row of the view is gone, and logs what is left (0, or a leak by name).
        struct LedgerView
        {
            // The view's own instance, or the scene's it accounts under (the constructor's accountUnder).
            ResourceOwnerInstance Instance;
            // True when Instance is the scene's: the rows are not this view's to check on close or to budget.
            bool Borrowed = false;

            explicit LedgerView( const ResourceOwnerInstance accountUnder )
                 : Instance( accountUnder.IsNone() ? ResourceOwnerInstance::NewView() : accountUnder ),
                   Borrowed( !accountUnder.IsNone() )
            {
            }
            ~LedgerView();
            LedgerView( const LedgerView& )            = delete;
            LedgerView& operator=( const LedgerView& ) = delete;
            LedgerView( LedgerView&& )                 = delete;
            LedgerView& operator=( LedgerView&& )      = delete;
        };
        LedgerView m_LedgerView;
        // The ledger instance of the scene this view last began (Scene::GetLedgerInstance). A value, not the
        // cache pointer: the overlay reads it after EndScene cleared m_FrameRayTracingCache.
        ResourceOwnerInstance m_SceneLedgerInstance;

        // Rows opened while the returned scope lives are this view's (owner SceneRenderer, the view's instance).
        // Opened by every entry point that can allocate; C++17 guaranteed elision returns the pinned scope.
        [[nodiscard]] ResourceAttributionScope OpenViewLedgerScope() const
        {
            return ResourceAttributionScope( ResourceOwner::SceneRenderer, m_LedgerView.Instance );
        }

        // Everything this view keeps per frame in flight, keyed by the shared resource it copies; its name is
        // the view's name in every log line. Made the target of per-frame writes by an ActiveViewScope at the
        // top of each frame phase (BeginScene/OnUpdate/EndScene).
        ViewResources m_ViewResources;

        // TAA1 step 3 — THE one previous-frame source of this view (UE: FSceneViewState): every AddFrame* that
        // reads a matrix, a camera position or a previous-frame value takes the ViewFrame BeginFrame returned.
        SceneViewState m_ViewState;
        // TAA1-B 5c — the temporal resolve of this view's frames: the implementation of the frame's
        // TemporalMethod (CreateTemporalUpscaler), null for None. Re-created only when the method changes
        // (EnsureTemporalUpscaler), so its lazily built pipelines survive frames; it outlives every graph that
        // recorded its node (the graph executes inside OnUpdate). Handed to SceneViewState::BeginFrame.
        std::unique_ptr<ITemporalUpscaler> m_TemporalUpscaler;
        // The view's own global distance field (clipmaps follow this view's camera), made on first use - unless
        // one is lent (ShareGlobalDistanceField): a face view of a reflection capture reads its capture's.
        std::unique_ptr<DistanceField::GlobalDistanceField> m_OwnGlobalDistanceField;
        DistanceField::GlobalDistanceField*                 m_SharedGlobalDistanceField = nullptr;
        // What this view does with the field it reads (its near-field grid, the debug view), made on first use.
        std::unique_ptr<DistanceField::GlobalDistanceFieldView> m_GlobalDistanceFieldView;
        // THE SCENE'S DISTANCE-FIELD OBJECTS, KEPT (UE FDistanceFieldSceneData's primitive add / update / remove
        // operations; AddFrameGlobalDistanceField): rebuilt from the mesh queues only when what they were made of
        // moved on - the GpuScene's primitive change stream past m_GdfObjectsCursor (a static or ISM primitive
        // added, removed, re-meshed, moved, its instances or its sections changed, a discarded frame), a mesh's
        // field landing (MeshDistanceFieldSlot::PublishGeneration), the surface cache's placements (its rows,
        // SurfaceCacheScene::GetPlacementRevision), or the frame after a move (GpuScene::BeginFrame settles
        // PrevLocalToWorld := LocalToWorld without a stream entry), or the landscape's tiles (Landscape: their
        // heightmaps, height revisions and frames - a tile streamed in or out, a sculpt). Otherwise the frame
        // reuses the sealed set.
        struct KeptGdfObjects
        {
            DistanceField::GlobalDistanceFieldObjectSet Set;
            uint64_t                                    Stream            = 0;
            uint64_t                                    Cursor            = 0;
            uint64_t                                    FieldsPublished   = 0;
            uint64_t                                    SurfacePlacements = 0;
            uint64_t                                    Landscape         = 0;
            const void*                                 SurfaceCache      = nullptr;
            bool                                        SettleAfterMove   = false;
        };
        std::optional<KeptGdfObjects> m_GdfObjects;
        // The view's deformation field (DEFORM-FIELD: the clipmap of the world's contacts around this view's
        // camera), and what this frame's graph imported of it (empty while the world never deformed: no pass, no
        // image).
        Deformation::DeformationFieldRenderer             m_DeformationField;
        std::optional<Deformation::DeformationFieldFrame> m_DeformationFrame;
        // The view's world radiance cache (a traced GI method, either tracer; clipmaps follow this view's camera),
        // made on first use.
        std::unique_ptr<GlobalIllumination::WorldRadianceCache> m_RadianceCache;
        // The view's screen probe gather (a traced GI method; its history follows this view), made on first use.
        std::unique_ptr<GlobalIllumination::ScreenProbeGather> m_ScreenProbeGather;
        // The surface cache (GI-SURFACE-CACHE-2): the Lumen scene of the mesh cards, its atlases and capture.
        // Read by the traced GI's hits (GI-CARD-LOOKUP) and by its view modes. The view owns none (UE: the Lumen
        // scene is FScene's): it reads its scene's (m_FrameSurfaceCache, Graphic::SceneRenderState); a reflection
        // capture's face view runs no surface cache (SurfaceCacheRuns). ReadSurfaceCache() is the one the frame
        // reads.
        uint64_t                            m_SurfaceCacheLoggedCensus = 0; // cards << 32 | captured
        // This frame's surface cache (AddFrameSurfaceCache): the scene's records, their graph buffers and what a
        // traced hit reads - for the traced GI and the view modes of the same graph; reset every frame.
        struct SurfaceCacheFrameRecord
        {
            SurfaceCache::SceneFrame                         Scene;
            SurfaceCache::SurfaceCacheRenderer::FrameBuffers Buffers;
            GlobalIllumination::SurfaceCacheFrame            Hits;
            // What the radiance cache's probe hits take their emission from (GI_HIT_EXCLUDES_EMISSION): this
            // frame's emitter list and the cards' Emissive layer a card hit subtracts (SurfaceCacheRenderer).
            RayTracing::EmissiveLightsFrame Emissive;
            RDG::TextureRef                 EmissiveLayer;
            // This view's call updated the cache this frame (SurfaceCacheRenderer::UpdateScene): it records the
            // passes that write the atlases; false - a lent cache another view updated this frame - only reads.
            bool Updated = false;
        };
        std::optional<SurfaceCacheFrameRecord> m_SurfaceCacheFrame;
        // The traced GI's records of this frame that the traced reflections read too: the GI frame record and the
        // radiance cache's read (AddFrameTracedGI, when the GI traces). The mesh SDF near field is the tracer's
        // own (TracerFrame::MeshDistanceFields, the view's froxel grid). Reset by AddFrameTracedGI every frame.
        struct TracedFrameShared
        {
            RDG::BufferRef                                        GIFrame;
            std::optional<GlobalIllumination::RadianceCacheFrame> RadianceCache;
            RDG::BufferRef InstanceSurfaceCacheRows; // AddFrameInstanceSurfaceCacheRows
        };
        TracedFrameShared m_TracedFrameShared;
        // The view's irradiance field gather (GIMethod::ProbeVolume: the radiance cache read per pixel, no screen
        // probes), made on first use.
        std::unique_ptr<GlobalIllumination::IrradianceFieldGather> m_IrradianceFieldGather;
        // The "Scene: PopulateSceneDepth" node's pipeline (made on the first temporal frame).
        std::unique_ptr<System::PopulateSceneDepthRenderer> m_PopulateSceneDepth;
        // The fixed SSAA downsample for a Supersample split (Split.Mode == Supersample, TAA1-B step 6): owns its
        // compute pipeline, so it lives with the view rather than in a static that would outlive the device.
        SupersampleResolve m_SupersampleResolve;
        // SCAL-SPATIAL1: the spatial upscale of a frame below 100 % without a temporal method, and the post
        // sharpen after any resolve (View/SpatialUpscale.hpp). Each owns its compute pipeline, like the above.
        SpatialUpscale m_SpatialUpscale;
        Sharpen        m_Sharpen;
        // GRASS-COVERAGE: the grass's coverage of a pixel counted inside the frame (View/GrassCoverage.hpp ORDER IN
        // A FRAME; AddFrameGrassVisibility / AddFrameGrassVisibilityResolve). Owns the pipelines of its nodes, like
        // the above; no state between frames.
        GrassCoverage m_GrassCoverage;
        // GRASS-AA-PAR: the sun's screen visibility between its estimators (the contact march, the screen mask)
        // and the deferred lighting, reconstructed over the neighbours' sample sets (View/SunVisibilityResolve.hpp).
        // Owns its two compute pipelines, like the above; no state between frames.
        SunVisibilityResolve m_SunVisibility;
        // MR2: the view's motion blur (View/MotionBlur.hpp) and this frame's settings (BeginScene).
        std::unique_ptr<MotionBlur> m_MotionBlur = std::make_unique<MotionBlur>();
        MotionBlurSettings          m_MotionBlurSettings;
        // MR3: the view's depth of field (View/DepthOfField.hpp) and this frame's settings (BeginScene).
        std::unique_ptr<DepthOfField> m_DepthOfField = std::make_unique<DepthOfField>();
        DepthOfFieldSettings          m_DepthOfFieldSettings;
        // GetViewFrame's answer: the ViewFrame OnUpdate's BeginFrame returned, set and cleared by OnUpdate's
        // CurrentViewFrameScope so no exit path leaves it pointing at a finished frame.
        const ViewFrame* m_CurrentViewFrame = nullptr;
        // Set by ResetTemporalHistory (the one cut entry point: ShotDirector, headless capture); consumed by the
        // next BeginFrame that succeeds as ViewInputs::CameraCut.
        bool m_CameraCutPending = false;
        // SetLODPreview's lease: the entity, its level, and the frames it still holds (renewed by the tool).
        struct LODPreviewLease
        {
            uint32_t Entity     = 0;
            int      Level      = -1;
            int      FramesLeft = 0;
        };
        LODPreviewLease m_LODPreview;
        // GetViewTrianglesDrawn's answer: the mesh renderer's count as of the last EndScene (the interface reads
        // it while the next frame records on the render task).
        std::atomic<uint64_t> m_PublishedViewTriangles{ 0 };
        // GetShadowCascadeCacheImage / GetShadowCascadeCount's answer: the mesh renderer's cascade caches as of
        // the last EndScene (written on the render task, read by the interface: hence the lock; one short copy
        // each).
        mutable std::mutex                    m_PublishedCascadesMutex;
        std::vector<std::shared_ptr<Image2D>> m_PublishedCascadeCaches;
        // True while this view records on the render task: from the head of OnUpdate there to the end of
        // EndScene. CheckWriteBetweenRecordings reads it (the Debug write check).
        std::atomic<bool> m_RecordingOnTask{ false };
        // DEBUG WRITE CHECK (DESERT_CONFIG_DEBUG): a field the render task reads is written on another thread
        // while this view records there. Logs once per @p site; a no-op in Release.
        void CheckWriteBetweenRecordings( std::string_view site ) const;
        // ScenePreExposure's source this frame (ViewInputs::LastExposure); 0 = none known.
        float m_LastExposure = 0.0f;
        // render.exposure: this view's exposure as BeginScene last read it (GetExposureReadout).
        ExposureReadout m_ExposureReadout;
        // The AverageLocalExposure the eye adaptation read back with it (1 = none): pre-exposure follows it.
        float m_LastAverageLocalExposure = 1.0f;
        // NG-MEASURE: the measure mode's frozen stochastic terms (BeginFrame) and the linear capture it reads.
        FrameDeterminism         m_FrameDeterminism;
        bool                     m_LinearCaptureRequested = false;
        std::shared_ptr<Image2D> m_LinearCaptureTarget;
        std::shared_ptr<Image2D> m_LinearCaptureImage;
        float                    m_LinearCapturePreExposure = 1.0f;
        // Scene::GetGeneration() of the scene BeginScene was handed (a reload at the same address is a new
        // generation, so a new identity: SceneViewState resets the history).
        uint64_t m_SceneGeneration = 0;
        // The scene's game time at BeginScene, seconds (ViewInputs::TimeSeconds).
        double m_SceneTimeSeconds = 0.0;
        // The world's parameters as of BeginScene (GetWorldParametersBuffer): per (view x frame in flight).
        std::shared_ptr<ShaderResources::StorageBuffer> m_WorldParameters;
        // The values m_WorldParameters was built from this frame (GetWorldParameterScalar).
        std::vector<Desert::Core::WorldParameterValue> m_WorldParameterValues;
        // The bytes m_WorldParameters was written with this frame: the ray tracing passes' copy of the same table
        // (AddFrameRayTracingSceneReads), so a hit reads what the raster read.
        std::vector<std::byte> m_WorldParameterBytes;
        // Uploads Scene::GetWorldParameters into m_WorldParameters (BeginScene, inside the view's scope).
        [[nodiscard]] Common::BoolResultStr UploadWorldParameters( const Desert::Core::Scene& scene );

        // Constructor-set, const in everything but name: MeshRenderer copies it in Initialize and the
        // cascade framebuffers exist from that moment until this renderer dies.
        ViewProfile m_ViewProfile;

        // The last size a Resize() went past the view budget at, so the warning is logged once and not every
        // frame the panel keeps asking.
        ViewExtent m_OverrunWarnedAt{};

        // The surface's size: the constructor's until the first Resize(), then the last one's. The build
        // reads it and nothing reads the window, so a view never holds targets larger than its surface.
        ViewExtent m_ViewExtent;

        // THE RENDER SET'S EXTENT (ViewTargetSet::Render): what the scene target, the G-buffer, the scene depth
        // resolve, the silhouette mask, the overdraw target and the outline were last built at — the frame's
        // ResolutionSplit::Render, set by ResizeRenderTargets. The constructor's extent until the first frame.
        ViewExtent m_RenderExtent;
        // The render scale the view last resolved (ResolveViewResolution): Resize() sizes the render set by it, so
        // a resize does not rebuild the render targets at the output extent only for the next frame to shrink
        // them.
        int m_LastRenderScalePercent = 100;

        // Has EnsureRendererResources() run? Set once, never cleared — see its comment for why there is no
        // path that invalidates it.
        bool m_RendererResourcesBuilt = false;

        // THE STAGED BUILD (AdvanceRendererBuild): the next stage to run, whether every stage has run, and what
        // the stages cost — summed, and the worst one by name, which is what Init() logs.
        std::size_t m_RendererBuildStage      = 0;
        bool        m_RendererBuildDone       = false;
        float       m_RendererBuildMs         = 0.0f;
        float       m_RendererBuildWorstMs    = 0.0f;
        const char* m_RendererBuildWorstStage = "";

        // THE RENDERER'S HALF OF Init(), and it runs exactly ONCE per SceneRenderer. Builds the scene
        // target and the deferred buffers, constructs every engine render system, initialises them (which
        // is where the ~35 graphics pipelines are compiled) and wires the post chain together.
        //
        // Once, and not "once per device generation": device loss is NOT recoverable in this engine by a
        // measured decision (Graphic/DeviceLost.hpp), so there is no second generation to rebuild for, and
        // inventing a re-entry here would be inventing a path nothing can reach. The other thing that could
        // invalidate these resources — the window size — is Resize()'s, and it resizes them in place.
        //
        // Returns false when it has already run, so the caller can tell a first build from a rebind
        // without keeping a second copy of the flag.
        bool EnsureRendererResources();

        // Builds stage @p stage of the above (the scene targets, then one engine render system per stage, in
        // dependency order) and returns its name; nullptr once there is no such stage.
        const char* BuildRendererStage( std::size_t stage );

        // THE SCENE'S HALF, and it runs on EVERY Init() including the first. Tells the engine systems the world
        // they accumulated over is gone and rebuilds the graph. The renderer holds nothing of the scene's to
        // release: the editor's extension passes (grid, colliders, gizmo overlays) live on the Scene and are read
        // from the scene each BeginScene hands over, so a different scene's passes cannot outlive it here.
        //
        // What is deliberately NOT here: any reset of the engine systems' own state. They keep it across a
        // scene load for the same reason they keep it across a frame — every per-frame input is RESTATED by
        // its producer, absence included (SkyboxECSSystem emits an explicit "no sky" command rather than
        // emitting nothing), and everything expensive enough to be cached across frames is keyed on a
        // fingerprint of the content it was built from rather than on "have I built one". Those two
        // properties are what makes a render system survivable, and they are asserted in
        // Desert/Tests/Engine/RendererSceneLifetime rather than left as a claim.
        void RebindScene();

        // The overlay phases' targets after the temporal resolve (ViewTargetSet::Output): the resolved colour, an
        // overlay velocity (never read) and the overlay depth PopulateSceneDepth filled. Invalid: no resolve.
        struct OverlayTargets
        {
            RDG::TextureRef Color;
            RDG::TextureRef Velocity;
            RDG::TextureRef ResponsiveAA;         // never read; cleared by its first overlay writer (OwnClears)
            RDG::TextureRef ThinGeometryCoverage; // never read; cleared by its first overlay writer (OwnClears)
            RDG::TextureRef Depth;
            // The set's OUTPUT extent (ViewFrame::Split.Output), in pixels; read only when IsValid() (no member
            // initializer: the enclosing class's `= {}` default arguments forbid one).
            glm::uvec2         Extent;
            [[nodiscard]] bool IsValid() const
            {
                return Color.IsValid();
            }
        };
        // Adds @p passes, one raster node each, in the given order; consecutive passes on one framebuffer share
        // one render pass (the first on each framebuffer CLEARS iff @p clearFirst, with the pass's clear values).
        // @p overlay: when valid, the OUTPUT-extent target set the passes drawing on the scene target draw into
        // instead of it (colour 0, the velocity slot and the depth replaced, no resolves; same formats and one
        // sample, so the render pass stays compatible with the one their pipelines were built against) - the
        // overlays after the temporal resolve.
        // @p clearDepth false: that first node clears colour only and LOADS the depth (the forward base pass over
        // its depth prepass).
        // The passes are CONSUMED: each body is moved into its node (a SystemRasterPass is move-only).
        void AddSystemRasters( RDG::Builder& graph, FrameTextures& textures, std::span<SystemRasterPass> passes,
                               bool clearFirst, const OverlayTargets& overlay = {}, bool clearDepth = true );
        // The systems' opaque raster, called in this order by OnUpdate: the mesh renderer's cascade depths (each
        // clears its cascade), the scene target's sky + mesh geometry + terrain (the sky clears, the rest load),
        // the outline mask (clears).
        void AddFrameShadowDepths( RDG::Builder& graph, FrameTextures& textures );
        // NG-MEASURE: the linear scene colour of a frame that asked for it, copied into m_LinearCaptureTarget.
        void AddFrameLinearCapture( RDG::Builder& graph, FrameTextures& textures, RDG::TextureRef source,
                                    const ViewFrame& frame );
        // The directional lights' cascade depths (MeshRenderer::ShadowCascadePasses); declared only when
        // m_FrameCascades.
        void AddFrameSunCascades( RDG::Builder& graph, FrameTextures& textures, System::MeshRenderer& mesh );
        // The one-texel far-plane cascade array a view binds when no cascade is drawn this frame ("CSM.None").
        RDG::TextureRef AddFrameNoSunCascades( RDG::Builder& graph );
        // This frame's sun shadow is "Shadows: Ray Traced Sun": the Shadows method resolved to HardwareTraced AND
        // this view-frame's TLAS was built (OnUpdate lowers it with LowerShadowsForFrame before any pass is
        // declared, so every reader of one frame sees one answer). The composite's and the opaque generic
        // programs' DESERT_SUN_SHADOW_SCREEN_MASK permutations read the mask.
        [[nodiscard]] bool SunShadowIsRayTraced() const;
        // "Shadows: Ray Traced Sun" over the G-buffer, then the DENOISE-CORE ShadowVisibility signal (SourceAngle,
        // closest occluder): the composite's screen shadow mask. Invalid (logged) only when the trace pass itself
        // could not be declared; its readers then bind System.White (the sun unshadowed that frame).
        RDG::TextureRef AddFrameRayTracedSunShadow( RDG::Builder& graph, FrameTextures& textures,
                                                    const std::vector<RDG::TextureRef>& gbuffer,
                                                    const glm::vec3& directionToSun, const ViewFrame& frame );
        bool            EnsureRayTracedShadowResources();
        // THE ONE ANSWER TO "does a directional light read a distance-field shadow past its last cascade this
        // frame" (PostProcessSettings DistanceFieldShadows, UE r.DFShadow*): the deferred path's cascade arm with
        // a directional slot (the sun, atmosphere light 1) casting shadows. It makes the frame bring the global
        // distance field up (GlobalDistanceFieldRead), the cascades end nearer (RebudgetShadowsFor) and the
        // composite cross-fade into the mask (CompositeView.x for the sun, .w for light 1).
        [[nodiscard]] bool DistanceFieldShadowRuns() const;
        // The cascade budget's DF key (RebudgetShadowsFor -> ShadowQualityOf): the view's RESOLVED method only -
        // DistanceFieldShadows on the deferred cascade arm, its renderer not latched failed - never the per-frame
        // sun state, so a frame whose sun stops casting does not re-allocate the maps. A failed renderer gives the
        // cascades their full Shadows.Distance back (the composite then has no mask past them).
        [[nodiscard]] bool SunDistanceFieldShadowBudget() const;
        // "Shadows: Distance Field Sun" / "... Light 1" (System::DistanceFieldShadowRenderer) over the G-buffer
        // and this frame's distance fields: one trace per directional slot that casts, each into its channel of
        // the mask the deferred composite's cascade arm reads past the last cascades
        // (FrameTransients::SunDistanceFieldShadow, the slots written in DistanceFieldShadowLights). A slot whose
        // passes could not be declared (logged) keeps its cascades alone; none casting records no pass.
        void AddFrameDistanceFieldShadow( RDG::Builder& graph, FrameTextures& textures,
                                          const std::vector<RDG::TextureRef>& gbuffer,
                                          const glm::vec3& directionToSun, const ViewFrame& frame );
        bool EnsureDistanceFieldShadowResources();
        // This frame's local lights are MegaLights' (the Shadows method resolved to Stochastic, its sun ray
        // traced): the composite's MegaLights program reads AddFrameMegaLights' lighting in place of the
        // light-grid loop.
        [[nodiscard]] bool LocalLightsAreStochastic() const;
        // This frame's point/spot shadows are ray traced (Shadows resolved to HardwareTraced, not path traced):
        // "Shadows: Ray Traced Local" per slot, read by the composite's RayTracedLocal program.
        [[nodiscard]] bool LocalShadowsAreRayTraced() const;
        // THE ONE ANSWER TO "do the point/spot lights read a screen mask per ShadowMaskSlot this frame" (traced or
        // virtual): the slots, the composite's and the opaque programs' mask permutations, the atlas gate ask it.
        [[nodiscard]] bool LocalShadowsAreScreenMask() const;
        // THE ONE ANSWER TO "does a program of this frame read the point/spot shadow maps" while the composite
        // reads the ray-traced masks: a mesh forward draw (MeshRenderer::LocalShadowMapReadersQueued), the forward
        // terrain (TerrainRenderer::ForwardReadsTexture), a view emitter's sprite (ParticleRenderer::
        // ViewEmittersSample) whose program samples LocalShadowAtlasTexture, or the volumetric fog's froxels
        // (VolumetricFogRenderer::IsActive: a froxel has no pixel to read a mask at). OnUpdate draws the maps only
        // when true.
        [[nodiscard]] bool LocalShadowMapsRead() const;
        // The same derivation for the sun's cascades (ShadowCascadesTexture) while the sun is a screen mask.
        [[nodiscard]] bool SunCascadesRead() const;
        // Every point/spot light that casts in this view gets a ShadowMaskSlot (and a record of
        // m_LocalShadowMaskLights) when LocalShadowsAreScreenMask and its attenuation sphere meets @p view (the
        // frame's unjittered frustum) and it was not left to its shadow map (m_LocalShadowMapLights), every other
        // -1. After UpdateLocalShadows.
        void AssignLocalShadowMaskSlots( const Core::Frustum& view );
        // The ray-traced lights whose denoiser history the video memory holds (GpuMemoryBudget), the largest on
        // screen first; the others go to m_LocalShadowMapLights. Before UpdateLocalShadows, which draws their maps.
        void SelectLocalShadowHistories( const ViewFrame& frame );
        // Per slot: trace, denoise (history per light, m_LocalShadowDenoisers) and pack into the frame's 2D-array
        // mask (one White layer when no slot). Invalid (logged) only when the array could not be filled at all;
        // the composite then draws its sun-mask program (the lights' shadow maps, if drawn, or unshadowed).
        RDG::TextureRef AddFrameRayTracedLocalShadows( RDG::Builder& graph, FrameTextures& textures,
                                                       const std::vector<RDG::TextureRef>& gbuffer,
                                                       const ViewFrame&                    frame );
        // MegaLights (System::MegaLightsRenderer) over the G-buffer and the view's light grid and TLAS: the
        // denoised, demodulated local lighting, diffuse and specular. Both invalid when the view has no local
        // light (nothing to shade), or - logged - when the passes could not be declared; the composite then binds
        // System.Black (no local light that frame).
        System::MegaLightsLighting AddFrameMegaLights( RDG::Builder& graph, FrameTextures& textures,
                                                       const std::vector<RDG::TextureRef>& gbuffer,
                                                       const ViewFrame&                    frame );
        bool                       EnsureMegaLightsResources();
        // GIMethod::ScreenSpace's trace + denoiser (m_SSGI) and the screen trace's shared inputs, built with the
        // first frame that resolves GI to ScreenSpace; a program that does not build refuses the method
        // (RefuseProgramMethods), so the next BeginScene resolves GI below it.
        bool EnsureSSGIResources();
        // The MegaLights translucency volume (System::MegaLightsVolumeRenderer) into FrameTransients::
        // MegaLightsVolume, sliced over @p lightGrid's depth range, its froxels' visibility the frame's
        // StochasticVisibility per light (rayquery: the TLAS; vsm+screen: the screen trace from the froxel point
        // over the closest HZB, then the local lights' virtual pages, so it runs after AddFrameVirtualShadows;
        // screen: the screen trace): on under Stochastic with a local light; otherwise, or - logged - when its
        // pass could not be declared, the neutral block OnUpdate set stays. @p hzbDepth: the single-sample opaque
        // depth the HZB is built from on the forward path (the depth prepass's); invalid on the deferred path (the
        // G-buffer's).
        void AddFrameMegaLightsVolume( RDG::Builder& graph, FrameTextures& textures, const ViewFrame& frame,
                                       const LightGridParamsPayload& lightGrid, RDG::TextureRef hzbDepth );
        // THE ONE ANSWER TO "is the sun shadowed from a screen mask this frame" (the ray-traced sun or the virtual
        // shadow map, both ShadowMask.Sun): every mask READER asks it - the composite's and the opaque generic
        // programs' DESERT_SUN_SHADOW_SCREEN_MASK permutations, the depth/normal prepass, the cascade budget (the
        // low-detail cascades kept for the blended ShadowCascadesTexture readers). The producers ask their own
        // method.
        [[nodiscard]] bool SunShadowIsScreenMask() const;
        // "Shadows: Virtual Shadow Map" (System::VirtualShadowMapRenderer): the page passes over this view's
        // G-buffer for the sun (when the scene has a directional light) and, under LocalShadowsAreVirtual, every
        // point/spot light holding a ShadowMaskSlot; the casters' raster; then "VSM: Project" (SMRT inside the
        // sun's SourceAngle) into the sun's screen mask and "VSM: Project Local" into one mask layer per slot.
        // Each invalid (logged) when its passes could not be declared, or when there is nothing for it: the
        // readers then bind System.White for the sun, and the local lights fall back as for a failed trace.
        struct FrameVirtualShadows
        {
            RDG::TextureRef SunMask;
            RDG::TextureRef LocalMasks;
        };
        // @p viewDepth: the view's reversed-Z opaque depth the local lights' pages are marked from - the
        // G-buffer's, or the forward depth prepass's (AddFrameForwardDepthPrepass). @p gbuffer empty: the forward
        // shading path, before its base pass - no sun pages and no masks (its forward cells read the map itself,
        // DESERT_LOCAL_SHADOW_VSM), the local lights' pages from @p viewDepth, @p receiverDepths and their coarse
        // mips. @p receiverDepths: the forward receivers' device depths (the translucent front layer).
        FrameVirtualShadows AddFrameVirtualShadows( RDG::Builder& graph, FrameTextures& textures,
                                                    RDG::TextureRef                     viewDepth,
                                                    const std::vector<RDG::TextureRef>& gbuffer,
                                                    const glm::vec3& directionToSun, const ViewFrame& frame,
                                                    std::span<const RDG::TextureRef> receiverDepths );
        bool                EnsureVirtualShadowResources();
        // GPU-DRIVEN CULL, only under DebugViewState::ValidateGpuCulling (the drawing stays on the CPU path): the
        // InstanceCulling phases over the main view (two-phase FURTHEST-HZB occlusion against m_CullHzbHistory),
        // the sun's cascades (m_FrameCascades) and the VSM clipmap levels (m_FrameVsmPages, with a sun), then
        // this frame's furthest HZB extracted into m_CullHzbHistory. A refusal is logged once per message and
        // skips the frame.
        void AddFrameGpuCull( RDG::Builder& graph, FrameTextures& textures, const ViewFrame& frame );
        // GPU-DRIVEN PASSES, before the cascade depths and the base pass: the draw command cache's upload, the GPU
        // scene's tables (m_FrameGpuSceneTables, reused by AddFrameGpuCull) and the phase-1 cull of the main view
        // (MeshRenderer::MainViewPass) - against last frame's furthest HZB (m_CullHzbHistory) when the view is the
        // deferred G-buffer and the history is its size and previous frame, else frustum only - and of the sun
        // cascades' drawn layers (frustum only), each view's culled draws handed to MeshRenderer::SetFrameBinned.
        // The deferred depth prepass view is not in it: it is culled once against this frame's HZB
        // (AddFrameDrawBinsPostOcclusion). What phase 2 needs is kept in m_FrameDrawBins. A refusal is logged once
        // per message and leaves every pass on the CPU path.
        void AddFrameDrawBins( RDG::Builder& graph, FrameTextures& textures, const ViewFrame& frame );
        // LAST FRAME'S FURTHEST HZB OF THE MAIN VIEW in this graph (m_FramePrevHzb), registered from
        // m_CullHzbHistory by its first reader - the grass generation (GRASS-VIS), the draw bins' phase 1, the GPU
        // cull - and handed to the rest: invalid when the history is not @p width x @p height (the G-buffer depth)
        // or the view has no previous frame (ViewFrame::HistoryValid). Reset per frame before the grass.
        RDG::TextureRef FramePrevHzb( RDG::Builder& graph, const ViewFrame& frame, uint32_t width,
                                      uint32_t height );
        // The main view's G-buffer depth size an HZB is built from this frame (the deferred G-buffer pass, an HZB
        // pipeline), or nothing: the size FramePrevHzb and the draw bins' phase 1 test the history against.
        [[nodiscard]] std::optional<glm::uvec2> FrameHzbSize( RDG::Builder& graph, FrameTextures& textures );
        // VIRT-GEOM, right after AddFrameDrawBins: one "VirtualGeometry: Cluster Cut" + raster binning per cut
        // view of the draw bins (FrameDrawBins::CutViewOf: each drawn cascade layer, static and movable, then the
        // main view)
        // over the VG candidates phase 1
        // appended (m_FrameDrawBins->VgCandidates), at Scalability ViewDistance.VirtualGeometryMaxPixelsPerEdge,
        // attached to each view's phase-1 issue (MeshRenderer::SetFrameVirtualGeometry); the main cut kept in
        // m_FrameVirtualGeometry (what the vg_clusters view draws, the post phase's carry) and every cut's counts
        // handed to m_ClusterCutCounts. A frame with no candidates forgets the counts; a refusal is logged once
        // per message.
        void AddFrameVirtualGeometry( RDG::Builder& graph, const ViewFrame& frame );
        // VIRT-GEOM phase 2 (AddFrameDrawBinsPostOcclusion, after SetFramePostOcclusion and before the GBuffer
        // post pass): the main cut's carry ("Cluster Cut Post") against this frame's furthest HZB, drawn by the
        // GBuffer post-occlusion pass. Nothing when the main cut tested no HZB.
        void AddFrameVirtualGeometryPostOcclusion( RDG::Builder& graph, const ViewFrame& frame );
        // VG-SW-RASTER: whether this frame's main view splits its clusters HW/SW - the view can keep a visibility
        // buffer this frame (the deferred G-buffer path, a device with 64-bit buffer atomics, the buffer's
        // programs loaded, and, when the grass shares the buffer, its rows not overflowing: the VG rows follow
        // them). AddFrameVirtualGeometry records it in FrameVirtualGeometry::SoftwareRaster; the post cut splits
        // by that record (one decision per frame for both phases).
        [[nodiscard]] bool VirtualGeometrySwRasterOn() const;
        // VG-SW-RASTER: the main SW raster's row base in this frame's visibility buffer (past every grass row when
        // the grass shares it, else 0) once VirtualGeometry::SoftwareRasterRowsFit passes for a cut of
        // @p visibleCapacity rows (ClusterCutVisibleCapacity); the refusal otherwise. Asked by the main cut BEFORE
        // its HW/SW split (refused: every cluster stays HW this frame) and by the main SW raster for its row
        // base - one gate, one row base.
        [[nodiscard]] Common::ResultStr<uint32_t> VirtualGeometrySwRasterRowBase( uint32_t visibleCapacity ) const;
        // VIRT-GEOM step 16 (AddFrameVirtualSunShadow, between the page passes and "VSM: Raster"): the virtual
        // shadow map's clipmap levels as cut views - one instance cull over the levels (kVsmPageMask, the level's
        // drawn-page mask) appending only VG candidates, then per level a "Cluster Cut" at the level's texel
        // (VirtualShadowMapFrame::LevelTexelWorld) + raster binning into the ShadowCascade table's groups, handed
        // to MeshRenderer::SetVirtualShadowGeometry (the level's raster draws the clusters; its CPU walk leaves
        // the VG primitives out) and to m_ClusterCutCounts (vsmClustersDrawn). Nothing without this frame's VG
        // candidates; a refusal is logged once per message and that level's VG stays on the CPU walk. UE rasters
        // every VSM view in one Nanite pass (view id per cluster); here one pass per level reuses the level's
        // RasterLevel + camera block (REMAINDER: one pass needs the VG VSM cell to read the level per cluster).
        void AddFrameVirtualGeometryShadowPages( RDG::Builder& graph, const System::VirtualShadowMapFrame& pages );
        // TWO-PHASE OCCLUSION, after the phase-1 G-buffer ("Deferred: GBuffer" + "TerrainGBuffer"; UE
        // FInstanceCullingContext's post pass, HZB.cpp): this frame's furthest HZB of that depth, extracted into
        // m_CullHzbHistory for the next frame's phase 1; when phase 1 tested last frame's HZB, the instances it
        // held back re-tested against this one and the visible drawn by "Deferred: GBuffer Post-Occlusion" (same
        // carriers, their own indirect args). Then the deferred depth prepass view
        // (FrameDrawBins::DepthPrepassView; UE InstanceCulling: a view drawn after this frame's HZB is culled by
        // it in one pass): one main-phase cull against that HZB (frustum only without it), handed to
        // MeshRenderer::SetFrameBinned before AddFrameForwardDepthNormal draws it. Then the per-view phase counts'
        // readback. No-op without draw bins.
        void AddFrameDrawBinsPostOcclusion( RDG::Builder& graph, FrameTextures& textures,
                                            System::MeshRenderer* meshRenderer, const ViewFrame& frame );
        void AddFrameBasePass( RDG::Builder& graph, FrameTextures& textures );
        // The deferred path's sky, after AddFrameDepthResolve: SkyboxRenderer::SkyBehindScenePass on the scene
        // target, shading only the texels whose depth is the far plane.
        void AddFrameSkyBehindScene( RDG::Builder& graph, FrameTextures& textures );
        // THE FORWARD PATH'S DEPTH PREPASS (UE: the full DepthPass of the forward renderer), every forward frame:
        // the opaque meshes and the terrain into the scene target's depth ALONE, cleared here; the base pass
        // (AddFrameBasePass) then loads it, tests CloserOrEqual and writes none. The scene depth it wrote, for
        // AddFrameVirtualShadows' view depth; invalid without a scene target.
        RDG::TextureRef AddFrameForwardDepthPrepass( RDG::Builder& graph, FrameTextures& textures );
        void            AddFrameSilhouette( RDG::Builder& graph, FrameTextures& textures );
        // One raster node for @p pass on its TargetFramebuffer (its whole attachment set, or @p overlay's) or its
        // depth-array layer, with the pass's declared reads; @p color / @p depth are the loads of the node's
        // targets. The pass's body is moved into the node.
        void AddPassNode( RDG::Builder& graph, FrameTextures& textures, SystemRasterPass&& pass,
                          const RDG::LoadOp& color, const RDG::LoadOp& depth, const OverlayTargets& overlay );
        // One system raster pass: one LOAD node on the pass's own target (or @p overlay's set), placed by the
        // position of this call. Nothing when the pass has no target (the system did not initialize).
        void AddSystemRaster( RDG::Builder& graph, FrameTextures& textures, SystemRasterPass&& pass,
                              const OverlayTargets& overlay = {} );
        // One LOAD node for @p pass on the DISPLAY-REFERRED final image @p display (UE: the editor primitives
        // composited after the tonemapper and FXAA), with @p depth - the output-extent scene depth, never written
        // - when valid. @p extent is the render area the pass lays out at. The pass's own TargetFramebuffer is
        // not drawn into (its pipelines are built against ViewTargetLayouts::DisplayOverlayLayout or the display
        // framebuffer). Nothing when the pass has no executor.
        void AddDisplayOverlayRaster( RDG::Builder& graph, FrameTextures& textures, SystemRasterPass&& pass,
                                      RDG::TextureRef display, RDG::TextureRef depth, glm::uvec2 extent );
#if DESERT_DEV_INSTRUMENTS
        // DebugDrawRenderer's lines, points and strings over the final image @p display (after the tonemapper and
        // the AA pass, before the game UI): their colours are the colours on screen. Their depth is @p overlay's
        // (the output extent) or, without a temporal resolve, the single-sample scene depth when it has the
        // display's extent; otherwise the depth-tested items are refused with one log line.
        void AddFrameDebugDraw( RDG::Builder& graph, FrameTextures& textures, RDG::TextureRef display,
                                const OverlayTargets& overlay );
#endif // DESERT_DEV_INSTRUMENTS
       // The frame's translucency, in draw order by call order: the cloud composite (far field), the particles
       // (after the translucency lighting volume their lit cells read, AddFrameTranslucencyLightingVolume), then
       // the AfterTranslucency extension point. The height fog's apply is not here: it fogs the opaque scene
       // only and runs before the scene copy (AddFrameOpaqueFog); what is drawn here fogs itself.
        void AddFrameTranslucency( RDG::Builder& graph, FrameTextures& textures, const ViewFrame& frame );
        // The falling rain (System::RainStreakRenderer) after the particles: its graph inputs from this frame's world
        // parameters, rain occlusion and air; nothing when it does not rain.
        void AddFrameRainStreaks( RDG::Builder& graph, FrameTextures& textures, const ViewFrame& frame );
        // The passes registered at @p point on this frame's scene (m_FrameExtensions), in registration order: one
        // LOAD raster node each on the scene target (or @p overlay's set after the temporal resolve), placed by
        // the position of this call. The frame build calls it once per point, at that point's place.
        void AddExtensionPoint( RDG::Builder& graph, FrameTextures& textures, RDG::ExtensionPoint point,
                                const OverlayTargets& overlay );
        // Makes m_TemporalUpscaler the implementation of @p method (kept when it already is; null for None).
        void EnsureTemporalUpscaler( TemporalMethod method );
        // The frame's temporal resolve, after the translucency: registers the view's histories and adds
        // the upscaler's node on the scene colour, the scene depth, the resolved velocity and @p exposure (last
        // frame's adapted luminance). Returns the temporal output - the colour every later node reads and the
        // overlays draw into; invalid when the frame has no temporal method or the node was refused
        // (logged with the reason), and the frame then continues on the scene colour.
        //
        // With the resolve it returns the OVERLAY TARGET SET at the output extent: Color = the temporal output,
        // Velocity and Depth = transients the "Scene: PopulateSceneDepth" node fills from the render-extent scene
        // depth (at every scale, 100 % included). A frame the resolve cannot run on (a multisampled scene target,
        // no PopulateSceneDepth pipeline, the upscaler's refusal) is RENDERED WITHOUT IT: ERROR "rendered without
        // the temporal resolve this frame: <why>", an invalid set, and the caller draws the overlays into the
        // scene target and post-processes the scene colour.
        // @p opaqueLuma: what the method's AddOpaquePasses returned this frame
        // (TemporalUpscalerInputs::OpaqueLuma).
        OverlayTargets AddFrameTemporal( RDG::Builder& graph, FrameTextures& textures, const ViewFrame& frame,
                                         RDG::TextureRef exposure, RDG::TextureRef opaqueLuma );
        // THE TSR PROBE VIEW (DeferredDebugMode::TSRProbe): whether this frame's temporal method draws its probe in
        // place of its output (TemporalUpscalerInputs::Probe). AddFrameTemporal then adds nothing after it that
        // changes that picture - no sharpen, depth of field or motion blur; above 100 % the SSAA downsample still
        // brings it to the output. Only an implementation that HasProbe() has one: under a vendor method or none
        // the view is refused by name every frame, as the Reflections view is. @p temporal: a method runs.
        [[nodiscard]] bool TsrProbeRuns( const bool temporal ) const
        {
            if ( m_DebugView.DeferredDebug != DeferredDebugMode::TSRProbe )
                return false;
            if ( temporal && m_TemporalUpscaler->HasProbe() )
                return true;
            LOG_ERROR( "[SceneRenderer] {}: TSR Probe view: {} has no probe; the view shows TSR, TAA and TAAU only",
                       m_ViewResources.GetName(),
                       temporal ? m_TemporalUpscaler->DebugName() : std::string_view( "no temporal method" ) );
            return false;
        }
        // AutoExposure's build-time step (Prepare advances its ping-pong), taken before the temporal node so that
        // node and the exposure nodes agree on which image is last frame's: returns the imported previous
        // adapted luminance ("AutoExposure.Previous"); invalid when no exposure runs this frame.
        RDG::TextureRef PrepareFrameAutoExposure( FrameTextures& textures );
        // THE FOG OF THE OPAQUE SCENE, and the inputs the translucency fogs itself with (UE: the fog volumes are
        // built before the translucent draws). Called once the OPAQUE scene is complete - after the deferred
        // composite and the generic/skinned forward meshes, before the scene copy, the water, the glass and the
        // particles - in both render paths: the scene depth resolve (MSAA > 1), the sky's AP/LUT nodes, the
        // volumetric fog's froxels, then AddFrameAtmosphericFog. The deferred lit frame adds the froxels earlier,
        // between the traced GI's async fork and its join (they read nothing the GI writes): @p froxels says so.
        enum class OpaqueFogFroxels : uint8_t
        {
            AddHere,     // the froxels are added here, before the height fog that composes them
            AddedEarlier // this frame's AddFrameVolumetricFog already declared them
        };
        void AddFrameOpaqueFog( RDG::Builder& graph, FrameTextures& textures, const ViewFrame& frame,
                                OpaqueFogFroxels froxels );
        // The cloud march and its noise bake. Issued after the opaque fog and the water/glass: in-frame compute
        // outside an open render pass, once the scene depth (water included) is final and this frame's atmosphere
        // LUTs have been filled. The composite itself is the first node of AddFrameTranslucency, over the fogged
        // opaque scene and BELOW the particles.
        // The cloud layer's shadow on the WORLD, which is a different pass at a different point in the
        // frame from the march above and belongs to a different consumer. Issued BEFORE the render graph
        // records, because the deferred lighting pass reads it and runs immediately after the graph. It
        // depends on nothing the frame produces — no scene depth, no G-buffer, no atmosphere LUT — so
        // nothing forces it later, and its consumer forces it earlier.

        // Frame assembly: one graph pass each, moved out of OnUpdate (SceneRendererFrame*.cpp).
        // A view that draws decals (FPS-GRASS-VISBUF-DECALS; UE: the DBuffer runs after every opaque depth writer,
        // Nanite's included) runs @p grassVisibility's phase-1 "Grass: Visibility Raster" + "Grass: Visibility
        // Depth" here, after the full early-Z and BEFORE "Deferred: Decals", so the decals project onto the
        // blades and the resolve receives them. True when it did: the caller adds no second phase-1 raster.
        [[nodiscard]] bool AddFrameGBuffer( RDG::Builder& graph, FrameTextures& textures,
                                            System::MeshRenderer*                         meshRenderer,
                                            const VirtualGeometry::VisibilityBufferFrame& grassVisibility );
        // "Deferred: Decals" (UE RenderDBuffer), from AddFrameGBuffer between the full early-Z and the base pass:
        // m_Decals' prepared boxes over @p sceneDepth into DBufferA/B/C, published as FrameTransients::DBuffer*
        // for every G-buffer writer after it; no node and no DBuffer when this view draws no decal.
        void AddFrameDecals( RDG::Builder& graph, FrameTextures& textures, RDG::TextureRef sceneDepth );
        // "Deferred: GBuffer Post-Occlusion" (AddFrameDrawBinsPostOcclusion): the main view's phase-2 bins over
        // the loaded G-buffer, preceded (early-Z on) by "Deferred: Depth Prepass Post-Occlusion": the phase-2 bins
        // and post-cut clusters the early-Z split pairs, through their depth twins (MeshRenderer::EarlyZSplit).
        void AddFrameGBufferPostOcclusion( RDG::Builder& graph, FrameTextures& textures,
                                           System::MeshRenderer* meshRenderer );
        void AddFrameTerrainGBuffer( RDG::Builder& graph, FrameTextures& textures );
        // GRASS-VIS (after the G-buffer, the terrain and the particles - or, in a view with decals, from
        // AddFrameGBuffer before "Deferred: Decals" - and always BEFORE the draw bins' HZB, so this frame's HZB
        // still holds the grass): "Grass: Visibility Raster" into @p visibility over the G-buffer's depth, then
        // "Grass: Visibility Depth". Nothing when the mesh renderer chose no section.
        // @p postOcclusion (AddFrameGrassPostOcclusion): the two nodes over the grass's phase-2 records.
        void AddFrameGrassVisibility( RDG::Builder& graph, FrameTextures& textures,
                                      System::MeshRenderer*                         meshRenderer,
                                      const VirtualGeometry::VisibilityBufferFrame& visibility,
                                      bool                                          postOcclusion );
        // FPS-GRASS-RASTER-VS (Ghost of Tsushima, GDC 2021: a compute pass evaluates each visible blade once; the
        // raster and the shading read it): "Grass: Blade Setup" (GrassRenderer::AddFrameBladeSetup, @p frame's
        // camera block, the frame's deformation field) over phase 1's records (@p postOcclusion false: from
        // OnUpdate once the grass visibility frame is made, before any phase-1 raster) or phase 2's (true: from
        // AddFrameGrassPostOcclusion, before its raster). The visibility raster's vertex stage and the blade
        // resolve read those records instead of placing each blade per vertex / per pixel. A refusal is logged.
        // GRASS-VIS-23: the ONE material pass over the visibility buffer, after both phases' rasters (UE Nanite's
        // base pass after the post pass): every word - phase 1's and phase 2's - shaded once into the G-buffer.
        // The blade resolve reads both phases' setup records (AddFrameGrassBladeSetup) instead of rebuilding each
        // blade per pixel.
        void AddFrameGrassVisibilityResolve( RDG::Builder& graph, FrameTextures& textures,
                                             System::MeshRenderer*                         meshRenderer,
                                             const VirtualGeometry::VisibilityBufferFrame& visibility );
        // GRASS-VIS phase 2, after AddFrameDrawBinsPostOcclusion built this frame's furthest HZB: the grass's
        // "Grass: Post-Occlusion" re-test (GrassRenderer::AddFramePostOcclusion), then "Grass: GBuffer
        // Post-Occlusion" and, with @p visibility, the visibility raster and resolve over phase 2's records.
        void AddFrameGrassPostOcclusion( RDG::Builder& graph, FrameTextures& textures,
                                         System::MeshRenderer* meshRenderer, const ViewFrame& frame,
                                         const VirtualGeometry::VisibilityBufferFrame& visibility );
        // "Deferred: Forward Depth/Normal": the generic queue's opaque draws into G-buffer depth + normal.
        void AddFrameForwardDepthNormal( RDG::Builder& graph, FrameTextures& textures,
                                         System::MeshRenderer* meshRenderer );
        // @p sunShadowMask: the ray-traced sun's screen mask (invalid when the sun is not ray traced), bound where
        // a generic program's DESERT_SUN_SHADOW_SCREEN_MASK permutation reads it (SceneViewInputs.SunShadowMask).
        // @p localShadowMasks: the ray-traced local shadows' masks (invalid when not traced), likewise for
        // DESERT_LOCAL_SHADOW_SCREEN_MASK (SceneViewInputs.LocalShadowMasks).
        void AddFrameGeneric( RDG::Builder& graph, FrameTextures& textures, System::MeshRenderer* meshRenderer,
                              RDG::TextureRef sunShadowMask, RDG::TextureRef localShadowMasks );
        // THE TRANSLUCENT FRONT LAYER of the frame (UE FFrontLayerTranslucencyData,
        // Reflections.TranslucentFrontLayer): the nearest translucent surface's normal + roughness, motion and
        // depth ("Translucency: Front Layer G-buffer", Mesh/Surface/Pass_FrontLayer.glslh), graph transients of
        // the frame - the surface AddFrameSSR's front layer renderer starts its rays from.
        struct FrontLayerSurface
        {
            RDG::TextureRef Normal;
            RDG::TextureRef Velocity;
            RDG::TextureRef Depth;
        };
        // What the glass reads of it: the denoised reflection and the depth it belongs to, and the surface's normal
        // (a = roughness) the traced refraction bends through. Invalid all: no front layer. Normal and Depth are
        // valid whenever the surface was drawn; Reflection alone is invalid when the layer's reflections were not
        // asked for (Reflections.TranslucentFrontLayer 0) or could not run - the glass then reflects the sky alone
        // and the traced refraction still starts from the surface.
        struct FrameFrontLayer
        {
            RDG::TextureRef Reflection;
            RDG::TextureRef Normal;
            RDG::TextureRef Depth;
            // "Translucency: Ray Traced Refraction"'s RefractionOutputs::Radiance (RayTracedTranslucency.hpp);
            // invalid = Translucency.Refraction ScreenSpace, the glass reads the scene copy.
            RDG::TextureRef Refraction;
        };
        // "Translucency: Ray Traced Refraction" (RayTracedTranslucency.hpp) through @p frontLayer, from the opaque
        // G-buffer @p gbuffer: the radiance the glass refracts, one ray per 2x2 quad. @p sceneCopy: this frame's
        // scene snapshot (the one the glass node reads), which lights a hit the view sees. Invalid result:
        // !RefractionIsHardwareTraced(), no front layer is visible, or the pass was refused (logged once per
        // reason, the view stays ScreenSpace). The dependencies it used to refuse on (the front layer, the TLAS)
        // are declared by TranslucentFrontLayerRequired / ViewRayTracingSceneRequired, and the device without a ray
        // tracing pipeline is Resolve's statement; what is left to refuse is what failed this frame: an invalid
        // @p sceneCopy, a hit group, the pipeline or a read.
        [[nodiscard]] RDG::TextureRef AddFrameRayTracedRefraction( RDG::Builder& graph, FrameTextures& textures,
                                                                   const std::vector<RDG::TextureRef>& gbuffer,
                                                                   const FrameFrontLayer&              frontLayer,
                                                                   RDG::TextureRef                     sceneCopy,
                                                                   const ViewFrame&                    frame );
        // @p sceneCopy: this frame's scene snapshot (FrameTransients::SceneColorCopy); invalid -> no glass node.
        void AddFrameGlass( RDG::Builder& graph, FrameTextures& textures, RDG::TextureRef sceneCopy,
                            System::MeshRenderer* meshRenderer, const FrameFrontLayer& frontLayer );
        // The water surface (WATER-W6), into the scene target with depth, after the scene copy and before the
        // glass. @p frontLayer: the front layer's reflection, which the water reads where it is the front layer
        // (UE single layer water's SSR leg); invalid -> the graph's black, the water's captures and sky alone.
        void AddFrameWater( RDG::Builder& graph, FrameTextures& textures, RDG::TextureRef sceneCopy,
                            const FrameFrontLayer& frontLayer );
        // THE FRAME'S WATER (ISingleLayerWaterPass::AddFramePasses): waves, foam, shore and river, recorded into
        // @p graph by their first reader, the same refs after; invalid when no water of the frame can draw.
        System::WaterFrameRefs FrameWater( RDG::Builder& graph, FrameTextures& textures );
#if DESERT_DEV_INSTRUMENTS
        void AddFrameOverdraw( RDG::Builder& graph, FrameTextures& textures );
        // The vg_clusters view (DebugViewState::VirtualGeometry = Clusters): "Debug: Virtual Geometry Clusters"
        // over the scene target, after the translucency (VirtualGeometry/VirtualGeometryClusterView.hpp).
        void AddFrameVirtualGeometryClusters( RDG::Builder& graph, FrameTextures& textures );
        // The Velocity view mode (DeferredDebugMode::Velocity, Deferred only): "Debug: Velocity" draws the view's
        // velocity over @p target, the post input, after the temporal resolve.
        void AddFrameVelocityView( RDG::Builder& graph, FrameTextures& textures, RDG::TextureRef target );
        // The Indirect Lighting view mode (DeferredDebugMode::GI, Deferred only): "Debug: Indirect" draws the GI
        // method's diffuse indirect x the diffuse colour over @p target, the post input, after the temporal
        // resolve (System::IndirectViewRenderer: why not in the composite).
        void AddFrameIndirectView( RDG::Builder& graph, FrameTextures& textures, RDG::TextureRef target,
                                   const ViewFrame& frame );
        // The surface cache view modes (DeferredDebugMode::SurfaceCacheAtlas / SurfaceCacheScene / SceneLit,
        // Deferred only): "Debug: Surface Cache Atlas" or "Debug: Lumen Scene" over @p target, from the cache
        // AddFrameSurfaceCache brought up in this frame.
        void AddFrameSurfaceCacheView( RDG::Builder& graph, FrameTextures& textures, const ViewFrame& frame,
                                       RDG::TextureRef target );
        // "Debug: LightGridWorld" — the world light grid's count per surface, over the post input.
        void AddFrameLightGridWorldView( RDG::Builder& graph, FrameTextures& textures, RDG::TextureRef target,
                                         const ViewFrame& frame );
        // The Global Distance Field view mode (DeferredDebugMode::GlobalDistanceField, Deferred only): draws
        // "Debug: Global Distance Field" over @p target from the field AddFrameGlobalDistanceField brought up.
        void AddFrameGlobalDistanceFieldView( RDG::Builder& graph, FrameTextures& textures, const ViewFrame& frame,
                                              RDG::TextureRef target );
        // The Deformation Field view mode (DeferredDebugMode::DeformationField): "Debug: Deformation Field" over
        // @p target from the field AddFrameDeformationField brought up.
        void AddFrameDeformationFieldView( RDG::Builder& graph, FrameTextures& textures, const ViewFrame& frame,
                                           RDG::TextureRef target );
#endif // DESERT_DEV_INSTRUMENTS
       // The view's deformation field (DEFORM-FIELD): scrolls its clipmap to the unjittered camera and applies the
       // world's new contacts, before the base pass (its readers - terrain, grass - draw there). No pass while the
       // world never deformed and the debug view is off.
        void AddFrameDeformationField( RDG::Builder& graph, FrameTextures& textures, const ViewFrame& frame );
        void AddFrameClearMainFramebuffer( RDG::Builder& graph, FrameTextures& textures );
        void AddFrameDepthResolve( RDG::Builder& graph, FrameTextures& textures );
        // "Scene: DepthResolve" (@p name): the scene depth as the single-sample texture a compute or sampling pass
        // reads - the resolved copy at MSAA, the scene depth itself at one sample; invalid when MSAA has no
        // resolve.
        RDG::TextureRef AddFrameSceneDepthResolve( RDG::Builder& graph, FrameTextures& textures,
                                                   std::string_view name = "Scene: DepthResolve" );
        // The shader resolves of the scene target's SampleZero graph colours ("Velocity: Resolve", MSAA only).
        void AddFrameGraphColorResolves( RDG::Builder& graph, FrameTextures& textures );
        // THE PATH-TRACED FRAME (PathTraced( m_RenderMethods ), after the G-buffer): System::PathTracer's restart,
        // trace and resolve over the scene colour, fed this frame's TLAS, hit groups, camera, GI record, lights
        // and environment, and the hash of what the accumulation integrated (PathTracingSceneHash). An error names
        // what was refused.
        [[nodiscard]] Common::BoolResultStr AddFramePathTracing( RDG::Builder& graph, FrameTextures& textures,
                                                                 const ViewFrame& frame );
        // The scene reads the hit groups' weather makes (Common/RayTracingSceneReads.glslh) for one tracing pass of
        // this frame: the world's table (this frame's bytes, uploaded into the graph), the view's rain occlusion map
        // and its block - the raster's own values. And the hash of them a path-traced sum stands on (a rain that
        // starts or a box that recentres restarts it).
        [[nodiscard]] RayTracing::RayTracingSceneReadsInputs AddFrameRayTracingSceneReads( RDG::Builder& graph,
                                                                                           FrameTextures& textures );
        [[nodiscard]] uint64_t RayTracingSceneReadsHash() const;
        // What a path-traced view's sum stands on besides the camera (UE: the path tracer's invalidation on any
        // scene change): the TLAS rows, the lights, the GI record (sun, sky look), the environment, the hit
        // groups' templates, records and material rows, and the material service's invalidations. @p environment:
        // GetEnvironmentIdentity().
        [[nodiscard]] uint64_t PathTracingSceneHash( const GlobalIllumination::GIFramePayload& giFrame,
                                                     uint64_t environment, uint64_t emissive,
                                                     const CloudShadowUniforms& cloudShadow ) const;
        // THE SCENE'S EMISSIVE TRIANGLE LIST in this frame's graph (RayTracing::EmissiveLights.hpp): built from
        // this frame's TLAS instances and segment records (a built m_RayTracingScene), each segment's emission
        // estimated from its material's effective row; m_EmissiveLights keeps the static part on the GPU and
        // rebuilds it when its hash moves, and expands the skinned primitives' segments every frame from the skin
        // cache's positions (RayTracingPrimitive::DeformedPositions). Every consumer of emissive lights reads the
        // frame this returns. @p emissive in PathTracingSceneHash: its Hash.
        [[nodiscard]] Common::ResultStr<RayTracing::EmissiveLightsFrame>
        AddFrameEmissiveLights( RDG::Builder& graph );
        // THE SCENE-LIGHTING EMISSIVE LIST (EMISSIVE-MEGALIGHTS; UE MegaLights' emissive-mesh lights): a SECOND
        // instance of the emissive list over the same gather, its estimate the shared one's for the segments whose
        // material (or instance) has Emissive Lights Scene on and dark for every other - so it holds those
        // triangles only, and the shared list (the path tracer's, the surface cache's) is untouched. MegaLights
        // samples it as lights after the points and spots (MegaLightsInputs::Emissive). With no such material its
        // parts are empty and nothing is sampled.
        [[nodiscard]] Common::ResultStr<RayTracing::EmissiveLightsFrame>
        AddFrameSceneEmissiveLights( RDG::Builder& graph );
        // THE FRAME'S ONE SCENE GATHER for the emissive lists (RayTracingSceneRenderer::GatherScene): a second
        // call in the same frame on a frame without a TLAS would clear the moved-primitives list the first one
        // filled, so the list built second would miss its movers. Every emissive list of the frame reads this one.
        [[nodiscard]] Common::BoolResultStr GatherFrameEmissiveScene();
        // The emission estimate of a gather segment record (the surface templates' SurfaceEmission in the row the
        // raster draws it with): what both emissive lists' power trees are made of.
        [[nodiscard]] static RayTracing::EmissiveMaterialEstimate
        EstimateSegmentEmission( const RayTracing::RayTracingSegmentRecord& segment );
        // The view's path tracer system on first use (latched like EnsureSSRResources); false lowers the frame
        // (LowerPathTracingForFrame).
        bool EnsurePathTracerResources();

        // The scene sample count the device can run for `requested` (the method's effective count).
        // Recreates the scene target at `samples` when it differs (an anti-aliasing change), next frame.
        void ApplySceneSampleCount( uint32_t samples );
        // "Deferred: Tile Classify" (async compute) into FrameTransients::DeferredTiles, after the G-buffer and
        // before SSAO; nothing when RenderPipeline.TileClassify is 0 or the view is a G-buffer view.
        void AddFrameTileClassify( RDG::Builder& graph, FrameTextures& textures,
                                   const std::vector<RDG::TextureRef>& gbuffer );
        void AddFrameSSAO( RDG::Builder& graph, FrameTextures& textures,
                           const std::vector<RDG::TextureRef>& gbuffer, const ViewFrame& frame );
        // The view's lights as graph buffers and its light grid ("LightGrid" compute node), into
        // FrameTransients::Lights — before the first lit node, on both paths.
        // Returns the grid's parameters (a default payload, logged, when the view has no DeferredLightingSystem).
        LightGridParamsPayload AddFrameLightGrid( RDG::Builder& graph, FrameTextures& textures,
                                                  const ViewFrame& frame );
        // The WORLD layout of the same lights ("LightGridWorld" compute node: the radiance cache's clipmap cells
        // around the camera), into FrameTransients::Lights.World* — only when WorldLightGridRead().
        void AddFrameLightGridWorld( RDG::Builder& graph, FrameTextures& textures, const ViewFrame& frame );
        // WATER-CAUSTICS: the water's caustics map and frame row (System::WaterCaustics::AddPasses) into
        // FrameTransients::WaterCausticsMap / WaterCausticsFrame - before the first sun receiver, on both paths.
        void AddFrameWaterCaustics( RDG::Builder& graph, FrameTextures& textures, const ViewFrame& frame );
        // Whether a node of this frame reads the world light grid: the radiance cache's trace (a traced GI method
        // lights its hits with it) and the "Light Grid (World)" view mode (Deferred).
        [[nodiscard]] bool WorldLightGridRead() const;
        // Whether this frame updates and reads the world radiance cache: the GI pipeline (m_GIPipeline) runs it —
        // either tracer — on the Deferred path (its reader is the deferred composite).
        [[nodiscard]] bool RadianceCacheRuns() const;
        // THE TRANSITION GIVES BACK BEFORE IT CREATES (MEM-BUDGET4 D1, D4). BeginScene, after the frame's methods
        // are resolved: what they do not read - the GI caches, the surface cache's view of them, the raster
        // shadows when PathTraced, the path tracer's targets when not - is released and destroyed at once
        // (Graphic::ReleaseUnreadNow), then the host heap trimmed; one log line with what each owner gave back.
        // Nothing to give back: no join, no idle. Then makes the GI caches the frame reads (MakeReadGICaches).
        void ReleaseUnread();
        // ReleaseUnread's release, for the owners it found held and unread (each flag: that owner drops).
        void ReleaseNow( bool dropCache, bool dropScreenProbes, bool dropIrradianceField, bool dropVirtualShadows,
                         bool dropCascades, bool dropPathTracer );
        // A transition's host heap trim (Common::Memory::TrimHostHeap) and its one log line: @p what was released.
        void TrimAndLogRelease( std::string_view what, const UnreadRelease& released );
        // Makes the GI caches the frame's methods read (RadianceCacheRuns), on the game thread after ReleaseUnread:
        // the view task only reads them (AddFrameTracedGIUpdate). A cache that fails to initialize refuses its
        // methods (RefuseProgramMethods), as a program failure does.
        void MakeReadGICaches();
        // The screen probe gather runs this frame with its short-range AO: its contact occlusion replaces SSAO,
        // which is then not computed at all (UE: SSAO is off under Lumen, r.Lumen.DiffuseIndirect.SSAO 0).
        [[nodiscard]] bool ScreenProbeAOReplacesSSAO() const;
        // Whether a node of this frame reads the global distance field: the GI tracer when it is the software walk
        // (GlobalIllumination::TracerReadsGlobalDistanceField), the debug view.
        [[nodiscard]] bool GlobalDistanceFieldRead() const;
        // Whether this frame brings the surface cache up: the GI pipeline reads it (m_GIPipeline.SurfaceCache),
        // the traced reflections read it (ReflectionsTraced), or one of its view modes is on. Deferred only.
        [[nodiscard]] bool SurfaceCacheRuns() const;
        // The surface cache of this view's scene (m_FrameSurfaceCache, Graphic::SceneRenderState) - once
        // initialised (AddFrameSurfaceCache brings it up); null before.
        [[nodiscard]] SurfaceCache::SurfaceCacheRenderer* ReadSurfaceCache() const;
        // Whether this frame's reflections are traced (ReflectionMethod::SoftwareTraced or HardwareTraced): SSR's
        // pass in its traced permutation, over the tracer of ReflectionsTracer(), the surface cache and the world
        // light grid (and, for the software walk, the global distance field and the mesh SDFs). Deferred only.
        [[nodiscard]] bool ReflectionsTraced() const;
        // THE traced reflections' tracer (UE Lumen reflections: one pipeline, the world tracer chosen by the
        // method): HardwareTraced walks the view's TLAS by ray query, SoftwareTraced the distance fields; hits lit
        // from the surface cache either way. Only meaningful when ReflectionsTraced().
        [[nodiscard]] GlobalIllumination::Pipeline ReflectionsTracer() const;
        // THE one statement of the tier's hit lighting (UE Lumen: hits lit in place only on the top tier): the
        // quality's Reflections.HitLighting is on and the device offers the ray tracing pipeline. Asked by the
        // hardware-traced reflections (ReflectionsHitLit) and the traced refraction
        // (System::RayTracedTranslucencyTracer), whatever the reflection method.
        [[nodiscard]] bool HitLightingInPlace() const;
        // Whether this frame's traced reflections are HIT-LIT (UE Lumen reflections, hit lighting): the effective
        // method is HardwareTraced and HitLightingInPlace(). A request the device cannot honour is reported once
        // (m_ReportedHitLightingDevice) and the reflections stay on the surface cache.
        [[nodiscard]] bool ReflectionsHitLit() const;
        // GRAPH BUILD of a hit-lit frame: m_ReflectionHitGroups from the view's ray tracing scene - each segment's
        // surface template and effective row (RayTracingHitGroupTable.hpp). An error: no default surface, or the
        // two sides of the per-segment table disagree.
        [[nodiscard]] Common::BoolResultStr BuildReflectionHitGroups();
        // This frame's TLAS custom index (GPU-scene row) -> surface cache instance-table row (contract B3), the
        // hardware tracer's GIInstanceSurfaceCacheRows: made by the first reader of the frame, kept in
        // m_TracedFrameShared. Invalid with no surface cache or no TLAS.
        [[nodiscard]] RDG::BufferRef AddFrameInstanceSurfaceCacheRows( RDG::Builder& graph );
        // This frame's GI record for a G-buffer of @p extent: the payload (also what the path tracer hashes), and
        // the payload uploaded as "GIFrameUB".
        [[nodiscard]] GlobalIllumination::GIFramePayload MakeFrameGIPayload( const ViewFrame& frame,
                                                                             const glm::vec4& lightDir,
                                                                             const glm::vec4& lightColor,
                                                                             glm::uvec2       extent );
        [[nodiscard]] RDG::BufferRef AddFrameGIRecord( RDG::Builder& graph, const ViewFrame& frame,
                                                       const glm::vec4& lightDir, const glm::vec4& lightColor,
                                                       glm::uvec2 extent );
        // The hit lighting's reads of @p tracer for this frame (the one producer of a TracedReads: the reflections
        // and the traced refraction ask it): TLAS and scene reads, GI record, radiance cache (or one covering
        // nothing), lights, EnvSpecular, G-buffer; this frame's hit group table when @p hitGroups (the reader
        // traces a ray tracing pipeline over it: the hit-lit reflections, the traced refraction under either
        // tracer), which the caller built first (BuildReflectionHitGroups); and the surface cache's hit reads
        // (m_SurfaceCacheFrame) when the tracer's Hits is SurfaceCache. Shadow and ShadowCascades stay empty for
        // the caller. The error names the missing read (the surface cache not brought up this frame among them).
        [[nodiscard]] Common::ResultStr<System::SSRRenderer::TracedReads>
        MakeHitLitReads( RDG::Builder& graph, FrameTextures& textures, const GlobalIllumination::Pipeline& tracer,
                         bool hitGroups, const std::vector<RDG::TextureRef>& gbuffer, const ViewFrame& frame );
        // The traced permutation's reads of SSR (System::SSRRenderer::TracedReads) for this frame; nullopt
        // (logged): a read is missing and the frame reflects the screen alone.
        [[nodiscard]] std::optional<System::SSRRenderer::TracedReads>
        MakeTracedReflectionReads( RDG::Builder& graph, FrameTextures& textures, System::SSRRenderer& ssr,
                                   const std::vector<RDG::TextureRef>& gbuffer, const ViewFrame& frame );
        // The surface cache of this view's scene (m_FrameSurfaceCache, Graphic::SceneRenderState) bound this
        // frame - initialised or not; null outside BeginScene/EndScene.
        [[nodiscard]] SurfaceCache::SurfaceCacheRenderer* BoundSurfaceCache() const;
        // What the bound cache's owner stated for this engine frame (SurfaceCacheRenderer::BeginFrame): every
        // view's origin, the budget and the card tracer. Null when it stated nothing.
        [[nodiscard]] const SurfaceCache::SurfaceCacheRenderer::FrameViews* SurfaceCacheFrameViews() const;
        // The tracer of the surface cache's shadow rays: the cache's for this frame (FrameViews::Tracer, resolved
        // from the scene, not from this view); untraced when its owner stated no views.
        [[nodiscard]] GlobalIllumination::Pipeline SurfaceCacheTracer() const;
        // This view updates the bound cache this frame (the frame's first to reach it) with the hardware tracer:
        // its frame builds the TLAS the card lighting's shadow rays walk, whatever its own methods need.
        [[nodiscard]] bool SurfaceCacheUpdateTracesRayQuery() const;
        // The active tracer's reads of this frame for @p pipeline (GlobalIllumination::TracerFrame).
        [[nodiscard]] GlobalIllumination::TracerFrame
        MakeTracerFrame( RDG::Builder& graph, const FrameTextures& textures,
                         const GlobalIllumination::Pipeline& pipeline );
        // The surface cache of this frame - only when SurfaceCacheRuns(), after the G-buffer, the shadow depths,
        // the light grids and the global distance field, before the traced GI: the Lumen scene update, the card
        // captures and their copy, the cards' direct lighting, into m_SurfaceCacheFrame.
        void AddFrameSurfaceCache( RDG::Builder& graph, FrameTextures& textures, const ViewFrame& frame );
        // Brings the view's global distance field up to this frame's camera and meshes, into
        // FrameTransients::GlobalDistanceField* — only when GlobalDistanceFieldRead().
        void AddFrameGlobalDistanceField( RDG::Builder& graph, FrameTextures& textures, const ViewFrame& frame );
        // The traced GI of this frame — only when RadianceCacheRuns(), after the G-buffer: the GI frame record and
        // the tracer's frame (GlobalIllumination::TracerFrame), the world radiance cache's update
        // (GlobalIllumination::WorldRadianceCache), then the final gather that reads it — the screen probe gather
        // (GlobalIllumination::ScreenProbeGather) or, under ProbeVolume, the irradiance field gather
        // (GlobalIllumination::IrradianceFieldGather) — into FrameTransients::GIDiffuse / GISpecular.
        // The screen traces' shared inputs of this frame (UE: the view's ClosestHZB and PrevSceneColor): the
        // closest-depth hierarchy of the G-buffer depth and the view's scene colour history
        // (SceneColorHistoryRenderer), imported; SceneHistoryReadable: whether it holds the previous frame. All
        // invalid when no screen trace runs (EnsureScreenTraceResources failed or nobody asked).
        struct FrameScreenTrace
        {
            RDG::TextureRef HZB;
            RDG::TextureRef SceneHistory;
            bool            SceneHistoryReadable = false;
        };
        FrameScreenTrace AddFrameScreenTrace( RDG::Builder& graph, FrameTextures& textures,
                                              const ViewFrame& frame );
        // The traced GI in two declarations (FPS-PROBE-WAIT-2, UE Lumen: the radiance cache update forks right
        // after the depth): the update - the radiance cache's Mark .. Trace - before the screen trace's HZB, so
        // its async run forks at the depth's last writer; the gather after it - the cache's Filter declared by the
        // screen probes right before their first cache reader (ScreenProbeGatherInputs::FinishRadianceCache), so
        // the far field overlaps the filter. Empty: no traced GI this frame (said once by the update).
        struct TracedGIUpdate
        {
            GlobalIllumination::RadianceCacheUpdateInputs Inputs;
            GlobalIllumination::RadianceCacheFrame        Cache;
            // FPS-ASYNC-WAIT: set when Cache is the last filtered update, read before this frame's update - the
            // resources registered for it, which AddFrameRadianceCacheDeferredUpdate's update reuses after the
            // last reader. Empty: Cache is this frame's update, declared before its readers.
            std::optional<GlobalIllumination::WorldRadianceCache::GraphResources> UpdateAfterReaders;
        };
        // The frame's update after its readers (FPS-ASYNC-WAIT), from AddFrameTracedGIUpdate to
        // AddFrameRadianceCacheDeferredUpdate in the same graph; reset by the frame's head and by that call.
        std::optional<TracedGIUpdate> m_FrameRadianceCacheUpdate;
        // This frame's radiance cache update (Mark .. Filter) after the last reader of the cache, when
        // AddFrameTracedGIUpdate gave the readers the last filtered update (TracedGIUpdate::UpdateAfterReaders);
        // nothing otherwise. Its refusal is said once (m_TracedGIRefusal): the readers keep the last update.
        void AddFrameRadianceCacheDeferredUpdate( RDG::Builder& graph, FrameTextures& textures );
        std::optional<TracedGIUpdate> AddFrameTracedGIUpdate( RDG::Builder& graph, FrameTextures& textures,
                                                              const std::vector<RDG::TextureRef>& gbuffer,
                                                              const glm::vec4&                    lightDir,
                                                              const glm::vec4&                    lightColor,
                                                              const ViewFrame&                    frame );
        void                          AddFrameTracedGIGather( RDG::Builder& graph, FrameTextures& textures,
                                                              const std::vector<RDG::TextureRef>&  gbuffer,
                                                              const std::optional<TracedGIUpdate>& update,
                                                              const FrameScreenTrace& screenTrace, const ViewFrame& frame );
        // The cache's Filter (WorldRadianceCache::AddFilterPass) and what reads the filtered cache first: the
        // cards' radiosity of the view that updated the cache.
        [[nodiscard]] Common::BoolResultStr
        AddFrameRadianceCacheFinish( RDG::Builder& graph, FrameTextures& textures, const TracedGIUpdate& update );
        // GIMethod::ScreenSpace's diffuse indirect of this frame (System::SSGIRenderer: the HZB trace over the
        // scene colour history, then the diffuse-indirect denoiser) into FrameTransients::GIDiffuse, which the
        // composite reads as GI mode 1 - only when the frame's GI is ScreenSpace and @p screenTrace is valid.
        void AddFrameSSGI( RDG::Builder& graph, FrameTextures& textures,
                           const std::vector<RDG::TextureRef>& gbuffer, const FrameScreenTrace& screenTrace,
                           const ViewFrame& frame );
        // The pending reflection capture's cube, written in this view's graph with its capture point measured by
        // the view's diffuse estimator (ReflectionCaptureLighting): the world radiance cache when @p tracedGI and
        // this frame's AddFrameTracedGI produced one, otherwise the sky's irradiance cube.
        void AddFrameReflectionCaptureUpdate( RDG::Builder& graph, FrameTextures& textures, bool tracedGI );
        void AddFrameComposite( RDG::Builder& graph, FrameTextures& textures,
                                const std::vector<RDG::TextureRef>& gbuffer, RDG::TextureRef ssr,
                                RDG::TextureRef sunShadowMask, RDG::TextureRef localShadowMasks,
                                const System::MegaLightsLighting& megaLights, System::MeshRenderer* meshRenderer,
                                const glm::vec4& lightDir, const glm::vec4& lightColor, const ViewFrame& frame,
                                RDG::TextureRef subsurfaceDiffuse );
        // SSS-PROFILE (CONTRACT §5): whether this view scatters - SubsurfaceScattering on with a Scale above 0,
        // the Lit view, a profile registered and the SubsurfaceRenderer built.
        [[nodiscard]] bool SubsurfaceRuns() const;
        // "Subsurface: Burley" + "Subsurface: Recombine" over the composite's @p subsurfaceDiffuse (its split).
        void AddFrameSubsurface( RDG::Builder& graph, FrameTextures& textures,
                                 const std::vector<RDG::TextureRef>& gbuffer, RDG::TextureRef subsurfaceDiffuse,
                                 const ViewFrame& frame );
        // The scene snapshot (UE: CreateTexture from the scene colour's desc, copied by a raster node): published
        // as FrameTransients::SceneColorCopy and returned; invalid when no copy was made (no copy system, no scene
        // colour, its desc refused - logged). @p into: the imported image to copy into (the view's scene
        // colour history, which next frame's screen traces read), or invalid for a per-frame transient; @p
        // recorded runs in the copy's exec once the copy was recorded (the history's stamp), may be empty.
        static RDG::TextureRef AddFrameSceneCopy( RDG::Builder& graph, FrameTextures& textures,
                                                  const std::vector<RDG::TextureRef>& sceneColor,
                                                  System::CopyRenderer* copy, RDG::TextureRef into,
                                                  std::function<void()> recorded );
        // The closest-depth hierarchy (HZBRenderer) of the opaque scene depth, built once per graph by its first
        // caller into FrameTransients::ClosestHzb and returned from there to every later one: of @p depth (the
        // forward path's single-sample prepass depth) or, invalid, of the G-buffer depth. Invalid when it was not
        // built.
        RDG::TextureRef AddFrameHZB( RDG::Builder& graph, FrameTextures& textures, RDG::TextureRef depth = {} );
        // Whether a casting point or spot light of this frame has no shadow map (no atlas room, or no virtual
        // map): its shadow is the screen trace over the HZB (Mesh/LocalLightShadow.glslh).
        [[nodiscard]] bool LocalLightsNeedScreenTrace() const;
        // SSR's trace + denoiser over @p screenTrace, before the lighting. Resolved: the reflection the lighting
        // composes (SsrTexture); invalid when SSR did not run.
        // Reflections.TranslucentFrontLayer of the resolved quality.
        [[nodiscard]] bool TranslucentFrontLayerReflections() const;
        // Whether this view's glass refraction is "Translucency: Ray Traced Refraction" this frame: the resolved
        // Translucency.Refraction is HardwareTraced (Common::Scalability's Resolve already lowered it to
        // ScreenSpace, with the reason, on a device without a ray tracing pipeline - the device is not asked
        // again here), the frame is the deferred lit one (m_RenderPath Deferred with a G-buffer, not path traced)
        // and the view's profile traces the screen (m_ViewProfile.ScreenSpaceReflections: not a preview, thumbnail
        // or capture view). THE ONE STATEMENT of "the refraction traces": the front layer, the TLAS and
        // AddFrameRayTracedRefraction all ask it, none repeats a term of it.
        [[nodiscard]] bool RefractionIsHardwareTraced() const;
        // Whether "Translucency: Front Layer G-buffer" is drawn this frame: its reflections are on
        // (TranslucentFrontLayerReflections) or the traced refraction starts from it (RefractionIsHardwareTraced).
        [[nodiscard]] bool TranslucentFrontLayerRequired() const;
        // Whether this view needs the frame's ray tracing scene (TLAS, hit group instances, grass blade BLAS):
        // RayTracing::RayTracingSceneRequired( m_RenderMethods ) or RefractionIsHardwareTraced(). The surface
        // cache's own term (SurfaceCacheUpdateTracesRayQuery) stays at the TLAS plan, its one user.
        [[nodiscard]] bool ViewRayTracingSceneRequired() const;
        // The front layer's G-buffer and, when @p reflect, its reflections through the
        // "FrontLayerReflectionsSystem" (an SSRRenderer tracing from TranslucentFrontLayer: the same tracer, hit
        // lighting and denoiser as the opaque reflections; registered on the first frame that reflects). Called
        // when TranslucentFrontLayerRequired(); @p reflect = the screen-trace reflections run and
        // TranslucentFrontLayerReflections(). Empty: no translucent object is visible or the surface could not be
        // drawn. Reflections not asked for or refused (said by the step that refused): Reflection invalid, Normal
        // and Depth kept. @p screenTrace is read only when @p reflect.
        FrameFrontLayer AddFrameTranslucentFrontLayer( RDG::Builder& graph, FrameTextures& textures,
                                                       System::MeshRenderer*               meshRenderer,
                                                       const std::vector<RDG::TextureRef>& gbuffer,
                                                       const FrameScreenTrace& screenTrace, const ViewFrame& frame,
                                                       bool reflect, const FrontLayerSurface* prepared );
        // "Translucency: Front Layer G-buffer": the nearest translucent surface of each pixel (FrontLayerSurface).
        // Nothing when no translucent object is visible or a target cannot be described (logged). Under Shadows
        // VirtualMaps it is drawn before the virtual shadow map, whose receivers its depth marks, and @p prepared
        // above hands it to the reflections rather than drawing it twice.
        // WHO WRITES THE FRONT LAYER this frame: the translucent meshes (MeshRenderer::BuildFrontLayerDraws, which
        // builds their list - asked once per frame, by BuildFrontLayerWriters) and the water surface
        // (WaterRenderer::HasFrontLayerDraws: UE's single layer water in the G-buffer its reflections trace from).
        struct FrontLayerWriters
        {
            bool               Meshes = false;
            bool               Water  = false;
            [[nodiscard]] bool Any() const
            {
                return Meshes || Water;
            }
        };
        [[nodiscard]] FrontLayerWriters BuildFrontLayerWriters( System::MeshRenderer* meshRenderer );
        // The meshes' pass when @p writers has meshes, then the water's ("... (Water)") over it, or cleared.
        std::optional<FrontLayerSurface> AddFrameFrontLayerSurface( RDG::Builder& graph, FrameTextures& textures,
                                                                    System::MeshRenderer* meshRenderer,
                                                                    const std::vector<RDG::TextureRef>& gbuffer,
                                                                    const FrontLayerWriters&            writers );
        bool                             m_FrontLayerReflectionsFailed = false;

        struct FrameSSR
        {
            RDG::TextureRef Resolved;
        };
        FrameSSR AddFrameSSR( RDG::Builder& graph, FrameTextures& textures, System::SSRRenderer& ssr,
                              const std::vector<RDG::TextureRef>& gbuffer, const FrameScreenTrace& screenTrace,
                              const ViewFrame& frame, const FrontLayerSurface* frontLayer = nullptr );
        void     AddFrameParticlesSimulate( RDG::Builder& graph );
        // PORT-VFX-MODULES: the PostOpaque tick stage after the scene depth resolve @p sceneDepth - its scene
        // inputs, its chain (simulating view), this view's PostOpaque sort, then the tick's readbacks.
        void AddFrameParticlesPostOpaque( RDG::Builder& graph, RDG::TextureRef sceneDepth );
        // MESH-PB1: imports this frame's scene/view inputs (CSM cascades, the environment's cubes, the BRDF LUT)
        // into FrameTransients before any node is added; what is absent stays invalid (SceneViewInputsOf).
        void ImportSceneViewTextures( RDG::Builder& graph, FrameTextures& textures );
        // The sun's cascade array (or the far-plane stand-in) and the local lights' atlas, imported once per frame
        // AFTER the frame's sun-shadow path is decided; the cascade budget was taken at the head of the frame
        // (RebudgetShadowsFor).
        void ImportViewShadowMaps( RDG::Builder& graph, FrameTextures& textures );
        // Re-budgets the sun's cascades when the quality generation or the view's RESOLVED sun path the budget was
        // taken for moved (ShadowReallocation): a screen-mask sun keeps only the low-detail cascades, CascadedMaps
        // the full ones. Called at the head of OnUpdate, before any shadow view of the frame is planned.
        void RebudgetShadowsFor( const Common::Scalability::ResolvedQuality& quality, bool sunRayTraced,
                                 bool sunDistanceField );
        void AddFrameCloudShadowMap( RDG::Builder& graph, FrameTextures& textures );
        // A path-traced frame: the cloud layer's sky-occlusion volume alone
        // (VolumetricCloudRenderer::DeclareSkyOcclusionNodes).
        void AddFrameCloudSkyOcclusion( RDG::Builder& graph, FrameTextures& textures );
        // The sky light, at the head of the graph: the atmosphere nodes that depend on the sky alone (the cached
        // LUT pair, the distant sky light), then this frame's slice of the sky capture, which marches them. Before
        // ImportSceneViewTextures, so the environment it imports is the one this frame's capture completed.
        void AddFrameSkyLight( RDG::Builder& graph, FrameTextures& textures );
        void AddFrameSkyAtmosphereLuts( RDG::Builder& graph, FrameTextures& textures );
        // The height fog's evaluation of the opaque depth and its apply over the scene target (the opaque
        // composite only), and FrameTransients::FogParams / FogAerialPerspective / FogDistantSkyLight / FogVolume,
        // with which every translucent surface after it evaluates the same fog at its own depth
        // (Mesh/Surface/SceneFog.glslh over Common/ViewFog.glslh). The froxels are AddFrameVolumetricFog's, added
        // just before.
        // It adds no apply in a G-buffer view (IsGBufferView, DebugViewState.hpp: the stored surface value, no
        // fog over it; the translucency's fog inputs are still published).
        void AddFrameAtmosphericFog( RDG::Builder& graph, FrameTextures& textures );
        // The volumetric fog's two compute nodes (VolumetricFogRenderer), after the light grid and the shadow
        // depths, before AddFrameAtmosphericFog, which composes its integrated volume: on the deferred lit frame
        // while the traced GI gathers on the async pipe (UE ComputeVolumetricFog before the lights), otherwise
        // inside AddFrameOpaqueFog.
        void AddFrameVolumetricFog( RDG::Builder& graph, FrameTextures& textures, const ViewFrame& frame );
        // The sun and its cascades as the surfaces receive them, for a volume lit by them (the volumetric fog,
        // the translucency lighting volume): Radiance = DirLights[0]'s irradiance after the atmosphere x
        // @p scale.
        [[nodiscard]] System::VolumetricFogSunInput GatherVolumeSunInput( float scale ) const;
        // The translucency lighting volume's fill (TranslucencyLightingVolumeRenderer) into FrameTransients::
        // TranslucencyLightingVolume, on a frame this view draws a lit particle (ParticleRenderer::
        // DrawsLitSprites); after the light grid, the shadow depths, the cloud shadow and the PostOpaque particle
        // stage, right before the particles' DrawPass (AddFrameTranslucency).
        void AddFrameTranslucencyLightingVolume( RDG::Builder& graph, FrameTextures& textures,
                                                 const ViewFrame& frame );
        // The queue the cloud layer's nodes ask for (FPS-CLOUDS-MARCH): AsyncCompute where the deferred lighting
        // traces them between the probes' fork and join, far ahead of their composite; Graphics after the opaque
        // scene, where the composite follows at once and a run would only be waited for.
        enum class CloudQueue : uint8_t
        {
            Graphics,
            AsyncCompute
        };
        void AddFrameVolumetricClouds( RDG::Builder& graph, FrameTextures& textures, const ViewFrame& frame,
                                       CloudQueue queue );
        // The selection outline composited over @p scene (the post input: the temporal resolve's output with the
        // overlays, or the scene colour). Returns what the tonemap reads - the outlined scene - or an invalid ref
        // when the outline system cannot record this frame (the tonemap then reads @p scene).
        [[nodiscard]] RDG::TextureRef AddFrameJumpFlood( RDG::Builder& graph, FrameTextures& textures,
                                                         RDG::TextureRef scene );
        // @p previous: PrepareFrameAutoExposure's result (nothing is added when it is invalid).
        void AddFrameAutoExposure( RDG::Builder& graph, FrameTextures& textures,
                                   const std::vector<RDG::TextureRef>& sceneColor, RDG::TextureRef previous );
        // UE Local Exposure (Bilateral): Setup (grid + 1/32 log luminance) then BlurH/BlurV of the latter, into
        // FrameTransients::LocalExposureGrid / BlurredLogLuminance. Nothing is added at identity settings.
        void AddFrameLocalExposure( RDG::Builder& graph, FrameTextures& textures,
                                    const std::vector<RDG::TextureRef>& sceneColor );
        // Fusion half of AddFrameLocalExposure (UE 5.4 AddLocalExposureFusionPass): sets
        // Transients.ExposureFusion.
        void AddFrameLocalExposureFusion( RDG::Builder& graph, FrameTextures& textures,
                                          System::LocalExposureRenderer& le,
                                          const System::TonemapRenderer& tonemap, RDG::TextureRef scene,
                                          uint32_t width, uint32_t height );
        void AddFrameBloom( RDG::Builder& graph, FrameTextures& textures,
                            const std::vector<RDG::TextureRef>& sceneColor );
        void AddFrameLightShafts( RDG::Builder& graph, FrameTextures& textures,
                                  const std::vector<RDG::TextureRef>& sceneColor,
                                  const std::shared_ptr<FrameValues>& values );
        void AddFrameLensFlare( RDG::Builder& graph, FrameTextures& textures,
                                const std::vector<RDG::TextureRef>& sceneColor,
                                const std::shared_ptr<FrameValues>& values );
        // @p source: the colour the post chain reads (the temporal output, or the scene colour without one).
        // @p frame: the view whose lens the composite applies (LENS-POST: Panini's FOV, the grain's frame seed).
        void AddFrameTonemap( RDG::Builder& graph, FrameTextures& textures, RDG::TextureRef source,
                              const ViewFrame& frame );
        // GRASS-COVERAGE D9: FXAA / SMAA on the HDR scene colour at the render extent, before the spatial upscale
        // and the SSAA downsample (AddFrameTemporal). @p sceneColor: the scene colour; the result is its
        // anti-aliased copy, a graph transient of the same extent and format. Error (named) when the renderer is
        // missing or not ready.
        [[nodiscard]] Common::ResultStr<RDG::TextureRef> AddFrameFXAA( RDG::Builder& graph, RDG::TextureRef sceneColor );
        [[nodiscard]] Common::ResultStr<RDG::TextureRef> AddFrameSMAA( RDG::Builder& graph, FrameTextures& textures,
                                                                       RDG::TextureRef sceneColor );
        // The backdrop pyramid the UI samples (invalid when the blur is not recorded this frame).
        RDG::TextureRef AddFrameBackdropBlur( RDG::Builder& graph, FrameTextures& textures,
                                              const std::vector<RDG::TextureRef>& sceneColor );

    private:
        struct
        {
            Core::Camera* ActiveCamera = nullptr;
        } m_SceneInfo;

        // The atmosphere sun light's render-effect slice, refreshed by SetProceduralSky each frame; the
        // post chain reads it to run (or zero out) the light shafts.
        SunLightFx m_SunLightFx;

        ShaderProtocols::DirectionLight m_DirectionLights;
        float                           m_SunVolumetricScatteringIntensity = 1.0f; // this frame's, see RenderInfo
        // This frame's atmosphere light 1 (the moon) as the deferred pass shades it: the scene's value times
        // AtmosphereEnv::Light1TransmittanceAtGround (OnUpdate), or nothing.
        std::optional<AtmosphereLight1Frame> m_AtmosphereLight1;
        ShaderProtocols::PointLight          m_PointLight;
        ShaderProtocols::SpotLight           m_SpotLight;
        // "Deferred: Decals" (DECALS-DBUFFER): this frame's decals, faded and sorted per view; a typed member, its
        // lists reserved once and cleared each frame beside the lights.
        System::DecalRenderer m_Decals;
        // The lights' light function tiles (UE FLightFunctionAtlas): filled by AddPointLight / AddSpotLight, drawn
        // before the G-buffer by "Lights: Light Function Atlas".
        System::LightFunctionAtlas m_LightFunctions;
        // What each light of m_PointLight / m_SpotLight asks of its shadow, index for index.
        std::vector<LocalLightShadowSettings>    m_PointLightShadows;
        std::vector<LocalFogVolumeGpu>           m_LocalFogVolumes;      // this frame's, AddLocalFogVolume
        std::vector<HeterogeneousVolumeInstance> m_HeterogeneousVolumes; // this frame's, AddHeterogeneousVolume
        std::vector<LocalLightShadowSettings>    m_SpotLightShadows;
        std::vector<GlobalIllumination::LocalLighting> m_FrameLocalLighting; // GatherFrameLocalLighting

        // Selected post-process anti-aliasing technique, taken from m_Quality each BeginScene.
        Common::Scalability::AntiAliasingMethod m_AAMode = Common::Scalability::AntiAliasingMethod::FXAA;
        // The anti-aliasing this view's frames ACTUALLY render, as ViewInputs::AntiAliasing (BeginScene).
        Common::Scalability::PathAntiAliasing m_RenderedAntiAliasing;
        // The vendor-method fallback last logged (ReplaceUnavailableVendorMethods::Why): logged when it changes.
        std::string m_VendorFallbackSaid;

        // Lens flare, refreshed from SceneSettings each BeginScene. The tint is held apart from the rest
        // because the pass never sees it — the tonemap applies it, the way the shafts' tint works.
        System::LensFlareRenderer::Params m_LensFlare;
        glm::vec3                         m_LensFlareTint = glm::vec3( 1.0f );
        // Raised by the UI canvas when it drew glass; consumed at the top of the next frame's UI extension point.
        bool m_BackdropBlurNeeded = false;
        bool m_ScenePlaying       = false; // set per frame in BeginScene (hides authoring aids)
        // The extension passes of the scene BeginScene was handed: read by AddExtensionPoint while OnUpdate
        // builds the frame, cleared by EndScene. The scene owns them; null outside a BeginScene/EndScene bracket.
        const ExtensionPassRegistry* m_FrameExtensions = nullptr;
        // The view's camera as BeginScene saw it; m_SceneInfo.ActiveCamera points here (RenderTask).
        Core::FrozenCamera m_FrozenCamera;
        // The reflection captures of the scene BeginScene was handed (Core::Scene owns them, one set for all its
        // views): published into this view's graph by OnUpdate, cleared by EndScene.
        ReflectionCaptureRenderer* m_FrameReflectionCaptures = nullptr;
        // The ray-tracing geometry of the scene BeginScene was handed (Core::Scene owns it, shared by its views):
        // read by this view's TLAS gather in OnUpdate, cleared by EndScene.
        RayTracing::RayTracingSceneCache* m_FrameRayTracingCache = nullptr;
        // The GPU scene of the scene BeginScene was handed (Core::Scene owns it, shared by its views): synced by
        // this view's MeshRenderer::SyncGpuScene in OnUpdate, committed after the view's graph executed, cleared
        // by EndScene.
        GpuDriven::GpuSceneRegistry* m_FrameGpuScene = nullptr;
        // The scene's local-light shadow cache, the same bracket (GetFrameLocalShadows).
        LocalShadowCache* m_FrameLocalShadows = nullptr;
        // The scene's mesh distance fields (brick atlas, records, streaming), the same bracket: what this view's
        // global distance field composites from (AddFrameGlobalDistanceField).
        DistanceField::DistanceFieldSceneData* m_FrameDistanceFields = nullptr;
        // The scene's deformation contacts were captured into this view's field (CaptureContacts at BeginScene),
        // the same bracket: AddFrameDeformationField applies that copy. The job never reads the world's log, which
        // the tick of the next frame appends to while this one records.
        bool m_FrameDeformationCaptured = false;
        // DEFORM-RT-TRAMPLE: where this frame's deformation contacts write (DeformationFieldRenderer::
        // PendingFootprints), taken before AddFrameDeformationField applies them (it consumes the pending
        // contacts, and it now runs before the TLAS, ahead of the cascade cache plan that reads this). Empty: no
        // capture this frame, or a reflection capture's face.
        std::vector<glm::vec4> m_FramePendingFootprints;
        // The scene's surface cache (Graphic::SceneRenderState::GetSurfaceCache), the same bracket: what this view
        // reads and, the first view of an engine frame, updates (AddFrameSurfaceCache).
        SurfaceCache::SurfaceCacheRenderer* m_FrameSurfaceCache = nullptr;
#if DESERT_DEV_INSTRUMENTS
        // The gameplay debug drawing of the scene BeginScene was handed (Core/DebugDraw.hpp): this view's lines
        // and strings passes, fed the scene's store by BeginScene and emptied by EndScene. Made on first use.
        std::unique_ptr<DebugDrawRenderer> m_DebugDraw;
        // The depth-tested debug items had no depth of the final image's extent (logged once, AddFrameDebugDraw).
        bool m_DebugDrawDepthRefused = false;
        // The vg_clusters view's shader and pipeline. Made on first use.
        std::unique_ptr<VirtualGeometry::ClusterView> m_VirtualGeometryClusterView;
        // WatchPrimitive's request: the entity and the absolute frame it was asked in.
        struct PrimitiveWatch
        {
            uint32_t Entity = 0;
            uint64_t Frame  = 0;
        };
        std::optional<PrimitiveWatch>   m_PrimitiveWatch;
        std::optional<PrimitiveReadout> m_PrimitiveReadout;
#endif
        // VIRT-GEOM (AddFrameVirtualGeometry): the cluster cut's programs and its frame-in-flight counts, made on
        // first use; the last refusal logged; Scalability ViewDistance.VirtualGeometryMaxPixelsPerEdge in pixels
        // (the parameter is tenths), refreshed per frame.
        std::unique_ptr<VirtualGeometry::VirtualGeometryRenderer> m_VirtualGeometry;
        std::unique_ptr<VirtualGeometry::ClusterCutCounts>        m_ClusterCutCounts;
        // The VSM levels' drawn groups (MeshRenderer::SetVirtualShadowGeometry's out-param), kept across frames.
        std::vector<uint8_t> m_VsmDrawnGroups;
        // The VSM's caster invalidation (MeshRenderer::CollectVirtualShadowInvalidation's out-param), kept.
        System::VirtualShadowInvalidation m_VsmInvalidation;
        std::string                       m_VirtualGeometryLastError;
        // DebugViewState::ForceVirtualGeometryPostCutRefusal as last logged (logged once when it turns on).
        bool  m_VirtualGeometryPostRefusalLogged = false;
        float m_VirtualGeometryMaxPixelsPerEdge  = 1.0f;
        // Scalability VirtualGeometry.SoftwareRaster (VG-SW-RASTER): the main cut hands small clusters to the
        // compute raster when the view also has its visibility buffer (AddFrameVirtualGeometry).
        bool m_VirtualGeometrySoftwareRaster = false;
        // The main cut's last SW raster refusal (VirtualGeometrySwRasterRowBase) as logged: once per reason,
        // cleared when the gate passes again.
        std::string m_VirtualGeometrySwRefusal;
        // The main / post SW raster's last error as logged (SceneRenderer.cpp): once per reason (a new reason
        // logs). Not m_VirtualGeometryLastError, which AddFrameVirtualGeometry clears every frame its cuts pass -
        // a raster error kept there was logged every frame.
        std::string m_VirtualGeometrySwRasterError;
        // This frame's cut (reset by AddFrameVirtualGeometry): what the vg_clusters view draws.
        struct FrameVirtualGeometry
        {
            RDG::BufferRef VisibleClusters;
            RDG::BufferRef RasterArgs;
            uint32_t       VisibleCapacity = 0;
            uint32_t       Pass            = 0; // the cut view's MeshPass (its draw slots resolve the world)
            // The post phase's candidates (ClusterCullResult::OccludedCandidates / OccludedCount): invalid when
            // the main cut tested no HZB.
            RDG::BufferRef OccludedCandidates;
            RDG::BufferRef OccludedCount;
            // VG-SW-RASTER R2: the main cut split HW/SW this frame (AddFrameVirtualGeometry's gate): the view then
            // keeps a visibility buffer even without grass on it, its SW rows rastered, depth-written and
            // resolved.
            bool SoftwareRaster = false;
            // VG-SW-RASTER: the post cut's counters (its ClusterCullResult::RasterArgs; it appends to
            // VisibleClusters above, GpuClusterRasterArgs::SwFirst / HwFirst): "VirtualGeometry: Software Raster
            // Post" reads its SW rows from them. Invalid when no post cut ran.
            RDG::BufferRef PostRasterArgs;
        };
        std::optional<FrameVirtualGeometry> m_FrameVirtualGeometry;
        uint32_t                            m_VirtualGeometryInstances = 0; // this frame's VG candidate instances

    public:
        void SetBackdropBlurNeeded( bool needed ) override
        {
            m_BackdropBlurNeeded = needed;
        }

    private:
        std::shared_ptr<Framebuffer> m_TargetFramebuffer;
        std::shared_ptr<Framebuffer> m_GBuffer;                    // deferred G-buffer (MRT)
        Core::RenderPath m_RenderPath = Core::RenderPath::Forward; // refreshed from SceneSettings each BeginScene
        // The volumetric cloud layer's cost ceiling, taken from m_Quality each BeginScene and handed to
        // the cloud renderer with the layer itself. The default scale is the calibrated reference, so a
        // renderer nobody pushes to renders correctly rather than cheaply.
        CloudQualityScale m_CloudQuality;
        // Scalability Effects.CloudFootprintSteps, refreshed with m_CloudQuality and handed with it.
        bool m_CloudFootprintSteps = true;
        // Scalability Effects.CloudLightLocalSamples, refreshed with m_CloudQuality and handed with it: the
        // ceiling on the clouds' near sun ray (VolumetricCloudRenderer::SetCloudSettings); identity until then.
        int32_t m_CloudLightLocalSamples = ECS::kCloudLightMarchLocalMaxSamples;
        // WHAT THIS MACHINE CAN AFFORD. NOT read from the scene — pushed in by whoever owns the view
        // (SetQuality). See Common/Settings/MachineSettings.hpp for why it stopped being scene data.
        //
        // INITIALISED FROM THE MACHINE'S OWN ANSWER, and this is where it differs from m_DebugView beside
        // it, whose "nobody pushed to me" default is deliberately all-off. Two of these five escape into
        // GLOBAL state — RenderConfig::TextureFilter and AnisotropyLevel, which the Vulkan sampler path
        // reads off whichever thread is cooking a texture — so a renderer holding the schema defaults
        // would overwrite the user's choice for every other renderer the moment it drew a frame. The
        // offscreen thumbnail and photogrammetry previews are exactly such renderers: nobody pushes to
        // them, and before this initialiser they would have quietly reset the sampler to Trilinear/8x.
        // "Not pushed to" therefore has to mean "this machine's answer" here rather than "the defaults".
        // The RESOLVED quality (SCAL1): the only product of the scalability system a renderer reads.
        Common::Scalability::ResolvedQuality m_Quality = Common::Scalability::QualityState::Resolved();
        bool m_ParallelSetup                           = false; // set per frame where the view's setup starts
        // CPU-FRAME-ARENA: the view's ONE render graph (UE: FRDGBuilder over FRDGAllocator), kept across frames so
        // its record arrays and its frame arena keep their capacity; OnUpdate resets it when the frame's graph
        // scope ends (RDG::Builder::Reset). Built on the first frame.
        std::unique_ptr<RDG::Builder> m_Graph;
        // When this view last logged its '[Memory] frame arena' line (one a second, dev instruments).
        std::chrono::steady_clock::time_point m_FrameArenaLoggedAt{};
        // What this VIEW is drawing on top of the world. NOT refreshed from the scene — pushed in by
        // whoever owns the view (SetDebugView), and "show nothing" until someone does. See
        // Graphic/DebugViewState.hpp for why it stopped being scene data.
        DebugViewState m_DebugView;
        bool           m_EnableSSAO = true; // deferred SSAO pass on/off (refreshed from SceneSettings)
        // Grass through the 64-bit visibility buffer this frame: what PostProcessSettings::GrassRaster asks for
        // (GrassRasterPath::Scalability: the level's Foliage.GrassVisibilityBuffer) AND the device's
        // SupportsVisibilityBuffer64. The refusal is logged once per renderer; the chosen path each time it
        // changes (m_GrassRasterLogged: 0 none yet, 1 G-buffer, 2 visibility buffer).
        bool    m_GrassVisibilityBuffer  = false;
        bool    m_GrassVisibilityRefusal = false;
        uint8_t m_GrassRasterLogged      = 0;
        // The view's visibility buffer (GRASS-VIS): initialised with the grass system; the last error its frame
        // returned, logged when it changes (a view that cannot allocate it keeps the G-buffer grass path).
        VirtualGeometry::VisibilityBuffer m_GrassVisibility;
        std::string                       m_GrassVisibilityError;
        // The view's grass handed out more raster-stream rows than a visibility word addresses
        // (GrassRenderer::VisibilityRowsOverflow) last frame: logged when it starts, the path refused while it
        // lasts.
        bool m_GrassVisibilityRowsOverflow = false;
        // What this view renders for GI / reflections / shadows: Graphic::ResolveRenderMethods of the view's
        // request, the machine's ceiling and the device, refreshed in BeginScene. The passes read `.Effective`.
        RenderMethods m_RenderMethods;
        // The methods the view's renderers could not build a program for on this device, an input of every
        // ResolveRenderMethods: Shadows from the DeferredLightingRenderer's initialisation, GI and Reflections
        // from their renderers' programs as each is first built (RefuseProgramMethods), PathTraced on both from
        // the path tracer's bring-up (RefusePathTracer). Every refusal stands until the shader service recompiles
        // a program (RetryRefusedProgramsAfterRecompile): the same bytes fail the same way, new bytes are tried
        // again on the next frame.
        ProgramRefusals m_ProgramRefusals;
        bool            m_DeferredWithoutGBufferLogged = false; // BeginScene's lowering of Deferred, said once
        // The refusals that stood when the shader service last recompiled, and the
        // ShaderService::RecompileGeneration they were dropped at. A method refused again for the same program
        // and the same reason (another shader was recompiled, not this one) is NOT said again.
        ProgramRefusals m_RetriedProgramRefusals;
        std::uint64_t   m_ProgramRefusalsGeneration = 0;
        // At BeginScene, before the resolution: when the shader service has recompiled since the standing refusals
        // were made, they are moved to m_RetriedProgramRefusals, the renderers' latched failures cleared and the
        // deferred composite's refused permutations built again, so each refused method is resolved again and its
        // programs asked for again.
        void RetryRefusedProgramsAfterRecompile();
        // A program only @p methods need did not build (@p program: its name, static storage; @p error: why). Each
        // method not yet refused is added to m_ProgramRefusals with one ERROR line naming it and the program (none
        // when it is the same refusal retried after a recompile); the next BeginScene resolves the method below it
        // (MethodLimit::Program), the rest of the frame is untouched.
        void RefuseProgramMethods( std::span<const Common::Scalability::GIMethod> methods,
                                   std::string_view program, std::string_view error );
        void RefuseProgramMethods( std::span<const Common::Scalability::ShadowMethod> methods,
                                   std::string_view program, std::string_view error );
        // The ReSTIR final gather's programs (ScreenProbeGather::EnsureReSTIRPrograms on m_GIPipeline), asked where
        // the final gather was chosen: false when one did not build - ReSTIR is refused by name on the FinalGather
        // axis (one ERROR line, RefuseProgramMethods' rule) and the next BeginScene gathers with the screen probes.
        [[nodiscard]] bool EnsureReSTIRGatherPrograms();
        // The DeferredLightingRenderer's refused Shadows programs (its Refusals) through RefuseProgramMethods.
        void RefuseShadowPrograms( const ProgramRefusals& deferred );
        // The path tracer (@p program: "PathTracer" or "EmissiveLightList", static storage) could not be brought
        // up: GI and Reflections PathTraced are refused together with one ERROR line (none when it is the same
        // refusal retried after a recompile); EnsurePathTracerResources is asked again once a recompile retries
        // it.
        void RefusePathTracer( std::string_view program, std::string_view error );
        void RefuseProgramMethods( std::span<const Common::Scalability::ReflectionMethod> methods,
                                   std::string_view program, std::string_view error );
        // The Reflections methods each reflection program serves. The screen trace (SSR's programs, the HZB, the
        // scene colour history) serves the three that trace the screen; the reflection captures' programs every
        // method that reads the captures (all above Off); the surface cache the two traced methods, whose hits
        // it lights.
        static constexpr std::array<Common::Scalability::ReflectionMethod, 3> kScreenTraceReflectionMethods{
             Common::Scalability::ReflectionMethod::ScreenSpace,
             Common::Scalability::ReflectionMethod::SoftwareTraced,
             Common::Scalability::ReflectionMethod::HardwareTraced };
        static constexpr std::array<Common::Scalability::ReflectionMethod, 4> kCaptureReflectionMethods{
             Common::Scalability::ReflectionMethod::Captures, Common::Scalability::ReflectionMethod::ScreenSpace,
             Common::Scalability::ReflectionMethod::SoftwareTraced,
             Common::Scalability::ReflectionMethod::HardwareTraced };
        static constexpr std::array<Common::Scalability::ReflectionMethod, 2> kTracedReflectionMethods{
             Common::Scalability::ReflectionMethod::SoftwareTraced,
             Common::Scalability::ReflectionMethod::HardwareTraced };
        // The view's TLAS (built when a resolved method traces rays; RT-SHADOWS reads GetFrame().Tlas).
        RayTracing::RayTracingSceneRenderer m_RayTracingScene;
        // Hit-lit reflections: this frame's hit group table (BuildReflectionHitGroups; the pass reads it at exec,
        // the next frame's build replaces it), the default surface's material for segments without a template,
        // and whether a hit-lighting request the device cannot run was reported.
        RayTracing::RayTracingHitGroupTable m_ReflectionHitGroups;
        // The absolute frame m_ReflectionHitGroups was built in (~0: none yet): one build per frame.
        uint64_t m_ReflectionHitGroupsFrame = ~0ull;
        // The scene's emissive triangles as lights, kept on the GPU across frames (AddFrameEmissiveLights).
        std::unique_ptr<RayTracing::EmissiveLightsRenderer> m_EmissiveLights;
        // The CPU list across frames (rebuilt only on a regathered frame or a moved material estimate), and the
        // RT scene's layout serial it was last given (RayTracingSceneRenderer::GetLayoutSerial; ~0: none yet).
        std::unique_ptr<RayTracing::EmissiveTriangleListCache> m_EmissiveList;
        uint64_t                                               m_EmissiveLayoutSerial = ~0ull;
        // The scene-lighting emissive list (AddFrameSceneEmissiveLights): MegaLights' emissive lights, its own GPU
        // part and CPU list and the layout serial it was last given.
        std::unique_ptr<RayTracing::EmissiveLightsRenderer>    m_SceneEmissiveLights;
        std::unique_ptr<RayTracing::EmissiveTriangleListCache> m_SceneEmissiveList;
        uint64_t                                               m_SceneEmissiveLayoutSerial = ~0ull;
        // The absolute frame GatherFrameEmissiveScene last gathered in (~0: none yet).
        uint64_t m_EmissiveGatherFrame = ~0ull;
        // AddFrameMegaLights: why the scene-lighting emissive list was last missing (said once per cause; empty
        // while it builds).
        std::string                         m_ReportedSceneEmissive;
        std::shared_ptr<DataDrivenMaterial> m_ReflectionDefaultSurface;
        bool                                m_ReportedHitLightingDevice = false;
        // Templates already reported as shading on the default hit group (no compiled `RayTracing.Hit` cell):
        // each is warned about once per session, not per frame.
        std::vector<std::string> m_ReportedHitGroupFallbacks;
        // The view's landscape tiles in that TLAS (their BLAS at the view's raster LOD).
        RayTracing::LandscapeRayTracing m_LandscapeRayTracing;
#if DESERT_DEV_INSTRUMENTS
        // The TLAS storage size the RT scene's [ViewMemory] lines were last logged at (logged again when it
        // steps).
        uint64_t m_LoggedRayTracingTlasBytes = 0;
#endif
        // AddFrameEmissiveLights: skinned emitters left out, last logged. Every configuration: the warning names
        // lights a player's frame is missing, not a development counter.
        uint32_t m_LoggedUnplacedEmissive = 0;
        // SyncGpuScene's landscape tile records, kept across frames (no per-frame allocation).
        std::vector<MotionRecord> m_ScratchTileMotions;
        // What the effective GI method runs of the traced machinery and which tracer walks its rays
        // (GlobalIllumination::PipelineFor of the effective method, the quality and the device), with
        // m_RenderMethods.
        GlobalIllumination::Pipeline m_GIPipeline;

    public:
        [[nodiscard]] const RayTracing::RayTracingSceneRenderer& GetRayTracingScene() const override
        {
            return m_RayTracingScene;
        }

    private:
        // PostProcessSettings SubsurfaceScattering / SubsurfaceScale of this view (SSS-PROFILE, CONTRACT §6).
        bool  m_SubsurfaceScattering = true;
        float m_SubsurfaceScale      = 1.0f;
        float m_SSRIntensity         = 1.0f;
        // World units (= centimetres). Mirrors SceneSettings::SSRMaxDistance's default; refreshed from
        // SceneSettings every frame, so this value only matters before the first Update.
        float m_SSRMaxDistance = Common::Units::Metres( 40.0f );
        // Cost knobs taken from m_Quality each BeginScene (Scalability: Reflections.MaxSteps,
        // PostProcess.AmbientOcclusionSamples). They reach their shaders as uniform
        // values, so one pipeline serves every level. The initialisers are the High column, only read before
        // the first BeginScene.
        int m_SSRMaxSteps = 32;
        // Reflections.RaysPerPixel (Scalability), refreshed per frame like m_SSRMaxSteps.
        int m_SSRRaysPerPixel = 1;
        // Reflections.DenoiserRadius (Scalability): the reflections denoiser's reconstruction kernel, taps per
        // side from the centre. High column: 2 (5x5).
        uint32_t m_ReflectionDenoiserRadius = 2;
        // PathTracing.SamplesPerPixel / PathsPerFrame / MaxBounces / MaxPathIntensity (Scalability), taken each
        // BeginScene.
        System::PathTracer::Settings m_PathTracingSettings;
        bool                         m_PathTracerReady = false;
        // Mesh displacement (Scalability ViewDistance.DisplacementDicingRate / DisplacementPoolMiB), handed to the
        // scene's DisplacementCache before this view requests levels. Rate 0 = runtime displacement off.
        int      m_DisplacementDicingRate = 2;
        uint32_t m_DisplacementPoolMiB    = 256;
        int      m_SSAOSamples            = 16;
        // Adaptive screen probes per uniform one, percent (Scalability GlobalIllumination.
        // AdaptiveProbeAllocationPercent, UE r.Lumen.ScreenProbeGather.AdaptiveProbeAllocationFraction), refreshed
        // each BeginScene and handed to the screen probe gather's layout.
        uint32_t m_ScreenProbeAdaptivePercent = 50;
        // The screen probe gather's short-range AO (Scalability GlobalIllumination.ShortRangeAO, UE
        // r.Lumen.ScreenProbeGather.ShortRangeAO), refreshed each BeginScene. On, the gather occludes its own
        // diffuse and rough specular and the composite applies no SSAO to it; off, SSAO does — one AO source
        // either way.
        bool m_ScreenProbeShortRangeAO = true;
        // Settled uniform screen probes trace a checkerboard half of their texels a frame (Scalability
        // GlobalIllumination.ScreenProbeSparseStableRays, ScreenProbeGatherInputs::SparseStableRays), refreshed
        // each BeginScene.
        bool m_ScreenProbeSparseStableRays = true;
        // The gather's denoiser stages (Scalability GlobalIllumination.ScreenProbeTemporalMaxFrames,
        // ScreenProbeTemporalFastUpdatePercent / 100, ScreenProbeSpatialFilter; ScreenProbeGatherInputs::
        // TemporalMaxFrames, TemporalMaxFastUpdate, SpatialFilter), refreshed each BeginScene.
        float m_ScreenProbeTemporalMaxFrames     = 10.0f;
        float m_ScreenProbeTemporalMaxFastUpdate = 0.9f; // 0..1
        bool  m_ScreenProbeSpatialFilter         = true;
        // The traced GI's final gather is the ReSTIR one (ReSTIRGathers( m_RenderMethods ): Scalability
        // GlobalIllumination.FinalGather = ReSTIR on the hardware tracer, its programs not refused -
        // ResolveFinalGather; ScreenProbeGatherInputs::ReSTIR), refreshed each BeginScene.
        bool m_ReSTIRGather = false;
        // The surface cache's radiosity on the async compute queue (Scalability
        // GlobalIllumination.SurfaceCacheAsyncRadiosity, SurfaceCacheRenderer::IndirectLightingInputs::Async),
        // refreshed each BeginScene.
        bool     m_SurfaceCacheAsyncRadiosity = true;
        uint32_t m_ScreenProbeDownsample      = 16; // Scalability GlobalIllumination.ScreenProbeDownsample
        uint32_t m_ScreenProbeTracedTexels    = 8;  // Scalability GlobalIllumination.ScreenProbeTracedTexels
        // Contact-shadow ray steps (Scalability: Shadows.ContactShadowSteps; 0 = the march is skipped for every
        // light) and the sun's contact shadow (ViewShadowSettings, from the elected sun), taken each BeginScene
        // and handed to the deferred composite (Common/ContactShadow.glslh).
        int m_ContactShadowSteps = 12;
        // Shading.Parallax*Steps, read in BeginScene; every view's frame carries them (ViewFrame::Parallax).
        ParallaxQuality m_ParallaxQuality;
        // The ECS's gust fronts (SetWindGust): 0 = no gusts until a scene's systems say otherwise.
        glm::vec4 m_WindGust{ 0.0f };
        glm::vec4 m_PrevWindGust{ 0.0f };
        // The directional wind's horizontal velocity (cm/s, world XZ; SetWindGust): its length is the speed the
        // per-draw direction stands for and the local sources' reference speed (SelectLocalWind), and the scene
        // view carries it to the particle simulation (ViewFrame::WindVelocityXZ). 0 = no directional wind.
        glm::vec2 m_DirectionalWindVelocityXZ{ 0.0f };
        // This step's point sources (AddLocalWindSource): retained storage, cleared by SetWindGust, so a steady
        // scene allocates nothing per frame.
        std::vector<LocalWindCandidate> m_LocalWindCandidates;
        // The sources BeginScene picked (SelectLocalWind) this frame and the frame before, and what every view's
        // frame and the light cameras carry (ViewFrame::LocalWind / PrevLocalWind, MeshRenderer::SetSceneWind).
        LocalWindSelection m_LocalWindSelection;
        LocalWindSources   m_LocalWind;
        LocalWindSources   m_PrevLocalWind;
        // Foliage.GrassCullDistanceScalePercent (and the density), read in BeginScene; the scene view's frame
        // carries the lens made of it for the grass generator (ViewFrame::GrassLens, OnUpdate).
        System::GrassQuality m_GrassQuality;
        float                m_SunContactShadowLength              = 0.0f;
        bool                 m_SunContactShadowLengthInWorldSpace  = false;
        float                m_SunContactShadowCastingIntensity    = 1.0f;
        float                m_SunContactShadowNonCastingIntensity = 0.0f;
        // The light grid's cut (Scalability: Shadows.LightGrid*), taken each BeginScene like the knobs above; the
        // initialiser is the High column.
        LightGridQuality m_LightGridQuality;
        // The world radiance cache's shape and budgets (RadianceCache::MakeRadianceCacheInputs), taken each
        // BeginScene: the world light grid is cut by its clipmaps.
        RadianceCache::RadianceCacheInputs m_RadianceCacheInputs;
        // The quality generation the shadow budget was last compared at (constructor, then BeginScene).
        uint64_t m_ShadowBudgetGeneration = 0;

        // Allocate the SSR targets + their system on FIRST USE, not in the constructor: each PreviewViewport
        // (thumbnails, the Details mesh preview) owns a SceneRenderer, and a preview never enables SSR —
        // building them up front multiplied a lot of VRAM by the preview count. Return false when the feature is
        // unavailable; the failure is latched so it is not retried each frame.
        bool EnsureSSRResources();
        // The screen traces' view resources (HZBRenderer, SceneColorHistoryRenderer) on first use by SSR or the
        // screen probe gather's screen trace; latched like EnsureSSRResources.
        bool EnsureScreenTraceResources();
        bool m_ScreenTraceResourcesReady  = false;
        bool m_ScreenTraceResourcesFailed = false;
        bool m_SSRResourcesReady          = false;
        // "Shadows: Ray Traced Sun" and its denoiser (per view: the denoiser keeps this view's history), created
        // on the first frame that resolves the sun to HardwareTraced.
        System::RayTracedSunShadowRenderer m_RayTracedSunShadow;
        System::ScreenSpaceDenoiser        m_SunShadowDenoiser{ System::DenoiserSignal::ShadowVisibility };
        // "Translucency: Ray Traced Refraction" (Translucency.Refraction HardwareTraced), and the refusal last
        // reported (said once per reason; empty while the pass runs).
        System::RayTracedTranslucencyRenderer m_RayTracedTranslucency;
        std::string                           m_ReportedRayTracedRefraction;
        // "Shadows: Ray Traced Local", this frame's slots, and one ShadowVisibility denoiser per light (keyed by
        // LocalLightShadowSettings::SourceId: slots move between frames, the history follows the light - UE keys
        // its shadow denoiser history per light too). Pruned each frame to the frame's lights.
        System::RayTracedLocalShadowRenderer           m_RayTracedLocalShadow;
        std::vector<System::RayTracedLocalShadowLight> m_LocalShadowMaskLights;
        // Shadows Stochastic, this frame (AssignLocalShadowMaskSlots): the lights per resolved source
        // (StochasticVisibility order), the non-Auto lights' methods, and the (SourceId, method) pairs whose clamp
        // was logged (once per light and method).
        std::array<uint32_t, 3>            m_StochasticSourceLights{};
        bool                               m_LocalLightsVirtualPages = false; // LocalLightsReadVirtualPages
        std::vector<StochasticLightMethod> m_StochasticLightMethods;
        std::unordered_set<uint64_t>       m_ReportedLightMethodClamps;
        std::unordered_map<uint32_t, std::unique_ptr<System::ScreenSpaceDenoiser>> m_LocalShadowDenoisers;
        // A pruned light's denoiser (its extracted history textures) is PARKED here, not destroyed: frames still
        // in flight may read its history; released once no frame recorded before the prune can (FrameRetireQueue).
        Assets::FrameRetireQueue<std::unique_ptr<System::ScreenSpaceDenoiser>> m_RetiredLocalShadowDenoisers;
        // This frame's lights past the histories' grant (SourceIds): no trace, no history - their shadow map is read.
        std::unordered_set<uint32_t> m_LocalShadowMapLights;
        GpuMemoryBudget::Client      m_LocalShadowHistoryBudget{ "Local shadow histories", 1.0f };
        bool                                                                   m_RayTracedShadowReady  = false;
        bool                                                                   m_RayTracedShadowFailed = false;
        // "Shadows: Distance Field Sun", created on the first frame DistanceFieldShadowRuns; latched like the
        // ray-traced sun's.
        System::DistanceFieldShadowRenderer m_DistanceFieldShadow;
        bool                                m_DistanceFieldShadowReady  = false;
        bool                                m_DistanceFieldShadowFailed = false;
        // MegaLights (per view: its visible-light hash and denoiser histories are this view's), created on the first frame
        // that resolves Shadows to Stochastic; its quality (Shadows.MegaLights*) taken each BeginScene.
        System::MegaLightsRenderer m_MegaLights;
        System::MegaLightsQuality  m_MegaLightsQuality;
        bool                       m_MegaLightsReady  = false;
        bool                       m_MegaLightsFailed = false;
        // GIMethod::ScreenSpace (per view: its denoiser history is this view's), created on the first frame that
        // resolves GI to ScreenSpace; its quality (GlobalIllumination.ScreenSpace*) taken each BeginScene.
        System::SSGIRenderer           m_SSGI;
        System::SSGIRenderer::Settings m_SSGISettings;
        bool                           m_SSGIReady  = false;
        bool                           m_SSGIFailed = false;
        // The MegaLights translucency volume (per view: its history is this view's), created on the first frame
        // that needs it; its quality (Shadows.MegaLightsVolume*) taken each BeginScene.
        System::MegaLightsVolumeRenderer m_MegaLightsVolume;
        System::MegaLightsVolumeQuality  m_MegaLightsVolumeQuality;
        // "Shadows: Virtual Shadow Map" (per view: the page cache is this view's), created on the first frame that
        // resolves the sun to VirtualMaps; its quality (Shadows.Virtual*) taken each BeginScene.
        System::VirtualShadowMapRenderer m_VirtualShadowMap;
        System::VirtualShadowMapQuality  m_VirtualShadowQuality;
        bool                             m_VirtualShadowReady  = false;
        bool                             m_VirtualShadowFailed = false;
        // This frame draws the directional cascade array (OnUpdate's frame decision): CascadedMaps; or a
        // screen-mask sun with a cascade reader queued (MeshRenderer::SunCascadeReadersQueued), or with another
        // directional light (the moon) that casts its own cascades. Last frame's, to redraw the static caches
        // after a gap in which nothing drew them.
        bool m_FrameCascades = true;
        // This frame's clouds were added between the screen probes' fork and join (SceneRenderer.cpp, after the
        // traced GI), not after the opaque scene. Reset at the graph head.
        bool m_FrameCloudsTraced      = false;
        bool m_CascadesDrawnLastFrame = false;
        // Last frame's FURTHEST HZB of the main view, phase 1's occlusion input (registered only when its size is
        // this frame's depth size): written by the draw bins' phase 2 (AddFrameDrawBinsPostOcclusion), or by the
        // GPU-DRIVEN CULL validation (DebugViewState::ValidateGpuCulling) on a frame without them.
        RDG::ExternalTexture       m_CullHzbHistory;
        GpuDriven::InstanceCulling m_GpuCull;
        // FPS-SET-MEMO4: the cull's kept visible rows, ONE store per call site (a site's rows must not be shared
        // by two culls in one graph): the draw bins' main view (AddFrameDrawBins + its phase 2), the depth
        // prepass view, the GPU-DRIVEN CULL validation (+ its phase 2) and the VG shadow-page cut.
        GpuDriven::CulledRowStore m_GpuCullRowsMain;
        GpuDriven::CulledRowStore m_GpuCullRowsPrepass;
        GpuDriven::CulledRowStore m_GpuCullRowsValidation;
        GpuDriven::CulledRowStore m_GpuCullRowsVsm;
        // FPS-SET-MEMO4: the view's per-frame light buffers (AddFrameLightGrid -> UploadLights) and tile lists
        // (AddFrameTileClassify -> CreateTileLists), kept with a stable VkBuffer per frame slot.
        System::DeferredLightBufferStore m_KeptLights;
        FrameKeptBuffer                  m_KeptDeferredTiles;
        // This frame graph's import of the GPU scene's tables (AddFrameDrawBins), reset before it each frame.
        std::optional<GpuDriven::GpuSceneBuffers> m_FrameGpuSceneTables;
        std::string                               m_DrawBinsLastError;
        // This frame's draw-bin cull (AddFrameDrawBins) as phase 2 (AddFrameDrawBinsPostOcclusion) re-runs it:
        // the views in cull order, their MeshRenderer view keys and names, phase 1's carry, the upload, and
        // whether the main view (Views[0]) tested last frame's HZB. Reset at the start of AddFrameDrawBins.
        struct FrameDrawBins
        {
            std::vector<GpuDriven::CullViewInput> Views;
            std::vector<uint32_t>                 ViewKeys;
            // The cascade views of the content-hash cull views, by region (CullViewFlags::kContentHash).
            std::vector<uint32_t>         ContentViews;
            std::vector<std::string>      ViewNames;
            GpuDriven::OcclusionCarry     Carry;
            GpuDriven::DrawCommandBuffers Upload;
            GpuDriven::GpuSceneBuffers    Scene;
            bool                          MainTestsHzb = false;
            // TWO-PASS OCCLUSION OF THE CLUSTERS (UE Nanite: the main pass tests last frame's HZB only when the
            // post pass runs): whether the main view's cluster cut tests last frame's HZB and carries what it
            // holds back. Decided in AddFrameDrawBins BEFORE AddFrameVirtualGeometry's main cut: the instances'
            // rule (MainTestsHzb) AND phase 2's consumer (the main view issues its bins: SetFramePostOcclusion's
            // precondition) AND the post cut not refused (DebugViewState::ForceVirtualGeometryPostCutRefusal).
            // False: the main cut is frustum-only, holds nothing back, and there is no post cut to lose it.
            bool ClusterMainTestsHzb = false;
            // THE CUT VIEWS (UE: Nanite cuts only the views declared to it): per cull view (Views order), the
            // cluster-cut view its VG instances append as (VirtualGeometryCandidateInput::CutViewOf, numbered in
            // that order from 0), GpuDriven::kInvalidIndex = it takes no cut and bins them like any other
            // instance. The main view is cut view 0 and each drawn cascade layer one - its static layer and its
            // movable layer (the swaying VG instances, cut with the wind's reach: ClusterCut.shader); the deferred
            // depth prepass view takes none (DepthPrepassView).
            std::vector<uint32_t> CutViewOf;
            // The VG candidates phase 1 appended per cut view (CutViewOf); invalid Rows = none this frame.
            // VgVisibleCapacity: one view's exact cluster bound (each candidate instance x its DAGs'
            // ClusterCount).
            GpuDriven::VirtualGeometryCandidateOutput VgCandidates;
            uint32_t                                  VgVisibleCapacity = 0;
            uint32_t                                  VgInstances       = 0;
            // The texture the culls bind where a view has no HZB (System.Black: nothing occluded).
            RDG::TextureRef NeutralHzb{};
            // The deferred path's depth prepass view ("Deferred: Forward Depth/Normal", the generic programs'
            // DepthNormal.Binned cells) as AddFrameDrawBins made it - the main camera, frustum only, no cut view -
            // when its pass has bins; AddFrameDrawBinsPostOcclusion adds this frame's HZB and culls it.
            std::optional<GpuDriven::CullViewInput> DepthPrepassView;
        };
        std::optional<FrameDrawBins> m_FrameDrawBins;
        // This graph's furthest HZBs of the main view when the draw bins built them: last frame's (registered from
        // m_CullHzbHistory; invalid when phase 1 did not test it) and this frame's. AddFrameGpuCull reuses them
        // instead of registering and building its own (FramePrevHzb). The previous one is reset before the grass
        // generation (its first reader), this frame's at the start of AddFrameDrawBins.
        RDG::TextureRef            m_FramePrevHzb{};
        RDG::TextureRef            m_FrameFurthestHzb{};
        GpuDriven::CullPhaseCounts m_DrawBinPhaseCounts;
        // The CPU recount of the cull's Visibility words, logged per view (one frame-in-flight late).
        GpuDriven::InstanceCullValidation m_GpuCullValidation;
        // This frame's VSM page passes (AddFrameVirtualShadows), for the cull's VSM level views; reset before
        // the sun shadow is declared each frame, so a frame without VSM culls no level.
        std::optional<System::VirtualShadowMapFrame> m_FrameVsmPages;
        // The last cull refusal logged (AddFrameGpuCull): the same message is not logged again every frame.
        std::string m_GpuCullLastError;
        // One per-frame step that can be refused: Claim answers true for a reason that is not the one last said
        // (the caller logs it), false for the same reason again; Clear when the step records again, so a later
        // failure - even with the old reason - is said once more.
        class RepeatedRefusal
        {
        public:
            [[nodiscard]] bool Claim( std::string reason )
            {
                if ( reason == m_Last )
                    return false;
                m_Last = std::move( reason );
                return true;
            }
            void Clear()
            {
                m_Last.clear();
            }
            [[nodiscard]] const std::string& Last() const
            {
                return m_Last;
            }

        private:
            std::string m_Last;
        };
        // AddFrameTracedGI's refusals that skip the frame's GI (a frame input missing, the cache update or the
        // gather refused - ScreenProbeLayoutFits among them), and its card-lighting refusal, which does not.
        RepeatedRefusal m_TracedGIRefusal;
        RepeatedRefusal m_TracedGICardLightingRefusal;
        // The sun path the cascade budget was taken for (ShadowQualityOf): a ray-traced sun's cascades are the
        // low-detail ones. Re-budgeted when it or the quality generation moves.
        bool m_ShadowBudgetSunRayTraced = false;
        // The DF-shadow key the cascade budget was taken for (SunDistanceFieldShadowBudget).
        bool m_ShadowBudgetSunDistanceField = false;
        // Scalability Shadows.RayTracedSamplesPerPixel and the elected sun's SourceAngle, taken each BeginScene.
        uint32_t m_RayTracedShadowSamples = 1;
        // Shadows.RayTracedDenoiserRadius (Scalability): the ShadowVisibility reconstruction kernel. High: 2.
        uint32_t m_ShadowDenoiserRadius = 2;
        // Shadows.BlockerSearchTaps / Shadows.FilterTaps (Scalability): the sun's PCSS kernel, taken each
        // BeginScene and packed into every ShadowUB (GetShadowFilterSettings).
        SceneResources::ShadowFilterSettings m_ShadowFilter;
        float                                m_SunSourceAngleDegrees = 0.0f;
        // The elected sun's CastShadows (ViewShadowSettings::Enabled), taken each BeginScene: the GI frame
        // record's SunRadiance.w, so the path tracer and the GI hit lighting leave its rays unoccluded as the
        // raster does.
        bool               m_SunCastsShadows    = true;
        bool               m_SSRResourcesFailed = false;
        SceneRenderSystems m_Systems;

        // The members of m_Systems that are registered, in the order they were first registered (non-owning;
        // never a null). RebindScene and ResetTemporalHistory walk THIS. The draw order is not this order: it
        // is the order of the AddFrame* calls.
        std::vector<IRenderSystem*> m_RenderSystemOrder;
        PipelineCache               m_PipelineCache;

        // Puts @p system in the registration order: in the place of @p replaced when that one is registered
        // (a re-registered pass keeps its position), at the back otherwise.
        void TrackRenderSystem( const IRenderSystem* replaced, IRenderSystem* system ) noexcept;

        // THE VIEW'S ADMITTED STATIC LIST as SubmitStaticScene last built it, compared entry by entry while it
        // is rebuilt (no second pass), and its revision: process-unique, a new one whenever the list differs
        // from the one before. MeshRenderer::SubmitStaticScene keeps its prefix while the revision holds.
        std::vector<Render::StaticSceneAdmission> m_StaticAdmitted;
        uint64_t                                  m_StaticAdmittedRevision = 0;

    private:
        template <typename System, typename... Args>
        void RegisterSystem( std::shared_ptr<System>& slot, Args&&... args )
        {
            std::shared_ptr<System> created = std::make_shared<System>( std::forward<Args>( args )... );
            TrackRenderSystem( slot.get(), created.get() );
            slot = std::move( created );
        }
    };
} // namespace Desert::Graphic
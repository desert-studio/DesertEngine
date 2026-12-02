#include "VolumetricCloudRenderer.hpp"
#include <Engine/Generated/ShaderPushConstants.gen.hpp>
#include <Engine/Graphic/ViewTargetLayouts.hpp>

#include <utility>
#include <Engine/Graphic/ViewTargetFormats.hpp>

#include <Engine/Core/Camera.hpp>
#include <Engine/Core/EngineContext.hpp>
#include <Engine/Graphic/Clouds/CloudMaterialBake.hpp>
#include <Engine/Graphic/DefaultTextures.hpp>
#include <Engine/Graphic/FallbackTextures.hpp>
#include <Engine/Graphic/Materials/MaterialExecutor.hpp>
#include <Engine/Graphic/RDG/RDGPassBindings.hpp>
#include <Engine/Graphic/RenderConfig.hpp> // GlobalTextureFilterSampler, VolumeSampler
#include <Engine/Graphic/SceneRenderer.hpp>
#include <Engine/Graphic/SceneRendererFrame.hpp>
#include <Engine/Runtime/ResourceRegistry.hpp>

#include <Common/Core/JobSystem.hpp>
#include <Common/Core/Logger.hpp>
#include <Common/Core/Profiler.hpp>

#include <glm/gtc/packing.hpp>

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <span>
#include <Engine/Runtime/Services/CloudLayout/CloudLayoutService.hpp>
#include <Engine/Runtime/Services/CloudModelling/CloudModellingService.hpp>
#include <Engine/Runtime/Services/CloudNoise/CloudNoiseService.hpp>
#include <Engine/Runtime/Services/CloudType/CloudTypeService.hpp>
#include <Engine/Runtime/Services/Image/ImageService.hpp>
#include <Engine/Runtime/Services/Material/MaterialService.hpp>
#include <Engine/Runtime/Services/Texture/TextureService.hpp>
#include <Engine/Runtime/Services/Shader/ShaderService.hpp>

namespace
{
    // The slot names this pass binds, spelled once (RDGShaderParameters.hpp).
    struct VolumetricCloudShaderParameters
    {
        DESERT_SHADER_PARAMETER( StorageTexture, CloudShadowMapTexture );
        DESERT_SHADER_PARAMETER( Sampler, CloudMediumSampler );
        DESERT_SHADER_PARAMETER( StorageTexture, CloudSkyOcclusionTexture );
        DESERT_SHADER_PARAMETER( StorageTexture, CloudScatterTexture );
        DESERT_SHADER_PARAMETER( StorageTexture, CloudGuideTexture );
        DESERT_SHADER_PARAMETER( Texture, SceneDepthTexture );
        DESERT_SHADER_PARAMETER( Sampler, GlobalFilterSampler );
        DESERT_SHADER_PARAMETER( Texture, CloudSkyOcclusionVolumeTexture );
        DESERT_SHADER_PARAMETER( Sampler, LinearRepeatSampler );
        DESERT_SHADER_PARAMETER( Texture, DistantSkyLightTexture );
        DESERT_SHADER_PARAMETER( Texture, CloudAerialPerspectiveTexture );
        DESERT_SHADER_PARAMETER( Texture, CloudSunTransmittanceLutTexture );
        DESERT_SHADER_PARAMETER( Texture, CloudTraceTexture );
        DESERT_SHADER_PARAMETER( Sampler, LinearClampSampler );
        DESERT_SHADER_PARAMETER( Texture, CloudTraceGuideTexture );
        DESERT_SHADER_PARAMETER( Texture, CloudHistoryTexture );
        DESERT_SHADER_PARAMETER( Texture, CloudHistoryGuideTexture );
        DESERT_SHADER_PARAMETER( StorageTexture, ReconstructedScatterTexture );
        DESERT_SHADER_PARAMETER( StorageTexture, ReconstructedGuideTexture );
        DESERT_SHADER_PARAMETER( StorageTexture, UpsampledCloudTexture );
        DESERT_SHADER_PARAMETER( StorageTexture, UpsampledCloudFrontDepthTexture );
        DESERT_SHADER_PARAMETER( Texture, CloudModellingTexture );
        // The modelling clipmap's conservative density (CloudProceduralClipmap::GetColumnImage), the march's
        // own entry: only its coarse-tier probe reads it, so it is not one of the field's SampledVolumes.
        DESERT_SHADER_PARAMETER( Texture, CloudColumnMaxTexture );
        // Its max-mip chain (CloudProceduralClipmap::GetColumnMipImage): the km-scale empty-space map the march's
        // hierarchical DDA trims each ray's stretch on (FPS-CLOUD-3).
        DESERT_SHADER_PARAMETER( Texture, CloudColumnMipTexture );
        DESERT_SHADER_PARAMETER( Texture, CloudFarWeatherTexture );
        // The weather map's min/max pyramid (EnsureFarWeatherMap), the march's own entry: the far path's
        // conservative density, read by its probe and cell test only (FPS-CLOUD-RECON).
        DESERT_SHADER_PARAMETER( Texture, CloudFarWeatherBoundTexture );
        DESERT_SHADER_PARAMETER( Texture, CloudLayoutPatternTexture );
        DESERT_SHADER_PARAMETER( Texture, CloudLayoutMaskTexture );
        DESERT_SHADER_PARAMETER( Texture, CloudAuthoredAtlasTexture );
        // The cloud shadow map as the march's far shadow term - a SAMPLED read under its own name, since the
        // producer's CloudShadowMapTexture above is the storage image it writes.
        DESERT_SHADER_PARAMETER( Texture, CloudSelfShadowMapTexture );
        // GPU-FARFIELD-4: the march's counters (CloudMarchCounters), zeroed per frame and read back.
        DESERT_SHADER_PARAMETER( StorageBuffer, CloudMarchCountersUB );
    };
} // namespace

namespace Desert::Graphic::System
{
    namespace
    {
        // 8x8 for the screen-space march, matching the LocalSize the shader declares. 64 invocations is
        // inside every implementation's guaranteed maximum and the dispatch bounds-checks, so any target
        // size is fine.
        constexpr uint32_t kMarchWorkGroupSize = 8;

        // The fused reconstruction's tile, CloudTemporalResolve.shader kTile / LocalSize(16, 16, 1): one group
        // reconstructs a 16x16 half-res tile (plus a one-texel apron) into groupshared memory and composes every
        // full-res pixel whose footprint starts in it. 16 rather than 8 halves the apron's recomputed share
        // (33 of 256 texels instead of 17 of 64).
        constexpr uint32_t kReconstructTile = 16;

        // GPU-FARFIELD-4: lanes per view ray, CloudRaymarch.shader CLOUD_MARCH_SEGMENT_LANES. The lanes march the
        // ray as one packet (CLOUD_MARCH_PACKET): lane j takes the j-th next lattice point or fine sample of the
        // ray's single march, so the dispatch is kMarchSegmentLanes times as wide for the same rays and one group
        // row is one ray. SIXTEEN (FPS-CLOUDS-MARCH-4): at eight the pass was still the serial chain of its
        // longest ray (ceil(samples / 8) dependent fetch rounds); sixteen halves that chain with the same
        // samples. See the shader for why.
        constexpr uint32_t kMarchSegmentLanes = 16;

        // THE MARCH'S OWN GROUP SHAPE, CloudRaymarch.shader LocalSize(16, 4, 1): one ray per group row, 64
        // invocations as every other pass of this renderer. Its own constants rather than kMarchWorkGroupSize
        // because a 16-lane ray no longer fits that pass family's 8-wide row.
        constexpr uint32_t kMarchGroupWidth  = 16;
        constexpr uint32_t kMarchGroupHeight = 4;
        static_assert( kMarchGroupWidth % kMarchSegmentLanes == 0,
                       "a ray's lanes must sit in one group row, aligned, for the shader's subgroup shuffles" );
        static_assert( kMarchGroupWidth * kMarchGroupHeight == kMarchWorkGroupSize * kMarchWorkGroupSize,
                       "the march keeps the 64-invocation group of the renderer's other passes" );

        // One spelling with the material schema's own — the march program IS the cloud material shader.
        constexpr const char* kMarchShaderName        = kCloudMaterialShaderName;
        constexpr const char* kResolveShaderName      = "CloudTemporalResolve";
        constexpr const char* kCompositeShaderName    = "CloudComposite";
        constexpr const char* kShadowMapShaderName    = kCloudShadowMapShaderName;
        constexpr const char* kSkyOcclusionShaderName = kCloudSkyOcclusionShaderName;

        constexpr uint32_t GroupCount( uint32_t extent, uint32_t groupSize )
        {
            return ( extent + groupSize - 1 ) / groupSize;
        }

        // Half resolution, rounded UP. Rounding down would leave the right and bottom column of the frame
        // uncovered by any cloud texel, which the composite's filter then stretches — a one-pixel smear
        // along two edges of the screen that is very hard to attribute. Applied TWICE to reach the trace's
        // quarter resolution, and written that way rather than as a single round-up by four because the
        // invariant the jitter depends on is "the trace grid covers the HALF grid in 2x2 blocks". Chaining
        // the same function states that invariant; a separate QuarterExtent would be a second expression
        // that has to keep agreeing with this one.
        //
        // THE TWO APPLICATIONS ARE NOT A DOUBLE-APPLICATION, and the difference has now cost one
        // measurement, so it is written down. The call at ExecuteInFrame produces the HALF extent — the
        // reconstruction the composite upsamples from. EnsureTraceTargets applies it again to produce the
        // QUARTER extent — the trace the march writes. They are two targets at two sizes, both bound at
        // their own size, and the march is told the half size explicitly through ShaderPush::CloudRaymarch::CloudTraceParams.zw
        // because imageSize() reports only the quarter one. Removing either call does not "undo a
        // doubling"; it moves the whole pyramid up an octave.
        //
        // AND THAT OCTAVE WAS MEASURED AND REFUSED. Р0 (Docs/Clouds/DIAGNOSIS_CARTOON.md §4.5, §8) found
        // that over cloud pixels our fine-scale energy is about half the UE reference's and named the
        // quarter-resolution trace as the last un-eliminated suspect. Р6 raised the pyramid one octave —
        // trace at half, reconstruction at native, so EVERY displayed pixel gets its own traced ray and
        // no resolution deficit remains — and shot the six protocol points at 90 and 3 frames on a
        // measured zero noise floor (Clouds_Protocol, 1280x766, --play, Debug/MoltenVK):
        //
        //     E1 over cloud pixels    quarter (shipped)   half     UE reference
        //     zenith away, 42 deg          0.00165       0.00167      0.00318
        //     mid away, 24 deg             0.00198       0.00204      0.00375
        //
        // +1.2 % and +3.0 % of a quantity short by ~48 %, contrast unchanged to 0.001 at all six points,
        // and the frames are indistinguishable except for a marginal crispening of the far-field band at
        // 7 deg. The price, per-pass GPU self time, minimum of six interleaved runs on a SHARED machine:
        // Clouds: March 12.695 -> 35.907 ms (2.83x, +23.2 ms); pass memory 8.42 -> 33.66 MiB, which at
        // 1920x1080 is 71.2 MiB and exceeds decision D-9's whole 64 MB subsystem budget on its own.
        //
        // So the quarter is a budget and not a defect, and the fine-scale deficit is NOT resolution — a
        // native-resolution march does not close it. What limits the surface is still open; §4.5's
        // signature (our frames surviving a 4x round trip better than the reference) barely moves at
        // native resolution too, 58.7 -> 58.2 % and 60.8 -> 59.4 % against the reference's 45.7 / 53.8 %,
        // so that statistic was reading the smoothness of the cloud itself, not the sampling grid.
        // What would change the answer: a subject-matched reference (§8's near cumulus deck), or a
        // mechanism that adds surface rather than sampling it more finely.
        constexpr uint32_t HalfExtent( uint32_t extent )
        {
            return ( extent + 1u ) / 2u;
        }

        double BytesToMiB( uint64_t bytes )
        {
            return static_cast<double>( bytes ) / ( 1024.0 * 1024.0 );
        }
    } // namespace

    VolumetricCloudRenderer::~VolumetricCloudRenderer()
    {
        // TELL THE BAKE TO STOP, AND DO NOT WAIT FOR IT. It was `= default` while the future came from
        // std::async, and that was correct only by accident: ~future of an async future BLOCKS, so closing a
        // material document mid-bake stalled the editor for the remainder of a bake nobody would see. On the
        // JobSystem the future's destructor waits for nothing, so the closing is instant — and the flag is
        // what keeps that from leaking a worker for seconds afterwards. Nothing the job touches belongs to
        // this object: the parameters, the origin and the flag are all captured BY VALUE, which is what
        // makes not waiting safe rather than merely fast.
        m_Clipmap.CancelAll();

        // THE PIPELINE BUILD IS CANCELLED, AND WAITED FOR ONLY IF IT RUNS (MediumBuildState). A build no worker
        // has picked up yet builds nothing once it reads Cancelled, so it holds no pipeline and is not waited
        // for. A running one stops at its next program boundary; it IS waited for, because the pipelines it
        // already built retire their records past the frames in flight (VulkanPipelineCompute's destructor),
        // which belongs on this thread and not on whichever worker would drop the abandoned result. The wait
        // is therefore bounded by ONE driver compile, not by the whole set: the headless builder hung here on
        // an unconditional wait for the set while its Background-priority build sat in the Metal compiler.
        if ( m_MediumBuild.valid() && m_MediumBuildControl &&
             m_MediumBuildControl->exchange( MediumBuildState::Cancelled ) == MediumBuildState::Running )
            m_MediumBuild.wait();
    }

    Common::BoolResultStr VolumetricCloudRenderer::Initialize()
    {
        if ( !CreatePipelines() )
            return Common::MakeError( "VolumetricCloudRenderer: the cloud shaders could not be resolved "
                                      "(CloudRaymarch / CloudTemporalResolve / CloudComposite)" );

        // Non-persistent, so the backend keeps one copy per (frame x recording renderer slot) — the
        // Docs/RENDERER_FRAME_STATE.md rule. A shared buffer would let an asset-thumbnail renderer
        // overwrite the viewport's cloud parameters halfway through a frame.
        m_ParamsBuffer = ShaderResources::StorageBuffer::Create( "CloudParams", kCloudPayloadBytes,
                                                                 kCloudParamsBinding, /*persistent=*/false );
        if ( !m_ParamsBuffer )
            return Common::MakeError( "VolumetricCloudRenderer: could not create the cloud parameter buffer" );

        // The reconstruction's camera matrices, on the same terms and for the same reason. It is a buffer
        // rather than a push constant because two 4x4 matrices already fill the 128 bytes Vulkan
        // guarantees for push constants — see the comment on Graphic::CloudResolveParams.
        m_ResolveParamsBuffer = ShaderResources::StorageBuffer::Create(
             "CloudResolveParams", kCloudResolveParamsBytes, kCloudResolveParamsBinding, /*persistent=*/false );
        if ( !m_ResolveParamsBuffer )
            return Common::MakeError(
                 "VolumetricCloudRenderer: could not create the cloud reconstruction parameter buffer" );

        // The shadow map's own copy of the same block, on the same non-persistent terms. Two buffers
        // because two dispatches on opposite sides of the render graph read them, not because there are
        // two sets of numbers — see the member's comment.
        m_ShadowParamsBuffer = ShaderResources::StorageBuffer::Create(
             "CloudShadowParams", kCloudPayloadBytes, kCloudShadowParamsBinding, /*persistent=*/false );
        if ( !m_ShadowParamsBuffer )
            return Common::MakeError(
                 "VolumetricCloudRenderer: could not create the cloud shadow parameter buffer" );

        // The march's view of this frame's shadow map (Graphic::CloudSelfShadowParams), on the same
        // non-persistent terms: written every frame beside the march's own block, read by the march alone.
        m_SelfShadowParamsBuffer = ShaderResources::StorageBuffer::Create(
             "CloudSelfShadowParams", kCloudSelfShadowParamsBytes, kCloudSelfShadowBinding, /*persistent=*/false );
        if ( !m_SelfShadowParamsBuffer )
            return Common::MakeError(
                 "VolumetricCloudRenderer: could not create the cloud self-shadow parameter buffer" );

        // Slot A's instance list, doubled for the same reason the parameter block is: two dispatches on
        // opposite sides of the render graph read it. Non-persistent, so the backend keeps one copy per
        // (frame x recording renderer slot) — the Docs/RENDERER_FRAME_STATE.md rule.
        //
        // ALLOCATED UNCONDITIONALLY, 656 bytes each, and that is the one place this feature costs a scene
        // that does not use it. A buffer created lazily would have to be created inside the dispatch path,
        // where a failure has nowhere to go but a silent skip — and the descriptor has to exist anyway,
        // because a declared storage block with no buffer is the same invalid descriptor set a missing
        // sampler is.
        m_AuthoredBuffer = ShaderResources::StorageBuffer::Create( "CloudAuthored", kCloudAuthoredPayloadBytes,
                                                                   kCloudAuthoredBinding, /*persistent=*/false );
        if ( !m_AuthoredBuffer )
            return Common::MakeError( "VolumetricCloudRenderer: could not create the hero cloud instance buffer" );

        m_ShadowAuthoredBuffer =
             ShaderResources::StorageBuffer::Create( "CloudShadowAuthored", kCloudAuthoredPayloadBytes,
                                                     kCloudShadowAuthoredBinding, /*persistent=*/false );
        if ( !m_ShadowAuthoredBuffer )
            return Common::MakeError(
                 "VolumetricCloudRenderer: could not create the hero cloud instance buffer for the shadow map" );

        // THE AUTHORED MEDIUM'S OWN PARAMETER BLOCK, on the same non-persistent terms and doubled for the
        // same reason as the two above. 256 bytes each, allocated whether or not any material in the scene
        // authors a medium: a buffer created on the frame the first medium arrives would be created inside
        // the frame, and a failed device allocation there has nowhere to report itself but a dispatch that
        // silently does not happen.
        m_MediumParamsBuffer = ShaderResources::StorageBuffer::Create(
             "CloudMediumParams", Core::kCloudMediumParamsBytes, Core::kCloudMediumParamsBinding,
             /*persistent=*/false );
        if ( !m_MediumParamsBuffer )
            return Common::MakeError(
                 "VolumetricCloudRenderer: could not create the authored medium's parameter buffer" );

        m_ShadowMediumParamsBuffer = ShaderResources::StorageBuffer::Create(
             "CloudShadowMediumParams", Core::kCloudMediumParamsBytes, Core::kCloudMediumParamsBinding,
             /*persistent=*/false );
        if ( !m_ShadowMediumParamsBuffer )
            return Common::MakeError( "VolumetricCloudRenderer: could not create the authored medium's "
                                      "parameter buffer for the shadow map" );

        m_CompositeMaterial = std::make_unique<MaterialCloudComposite>();
        if ( const auto valid = m_CompositeLayout.Validate( m_CompositePipeline->GetSpecification().Shader, VolumetricCloudCompositeShaderParameters::kAll );
             !valid )
            return valid;
        return BOOLSUCCESS;
    }

    uint32_t VolumetricCloudRenderer::ResolveSpecies( CloudTypeShape ( &shapes )[kCloudSpeciesSlots],
                                                      Assets::AssetHandle ( &handles )[kCloudSpeciesSlots] ) const
    {
        // The component has four type fields and the payload has four species channels, and this is the
        // one place both are indexed by the same number. If they ever part, every array below overflows
        // by exactly as much as they differ.
        static_assert( ECS::kCloudTypeSlots == kCloudSpeciesSlots,
                       "a layer's cloud type slots and the payload's species slots are indexed together" );

        auto* types = Runtime::ResourceRegistry::GetCloudTypeService();

        // WHICH SLOTS BECOME SPECIES IS STATED ONCE, IN ECS::ResolveCloudSpecies, and it stopped being the
        // renderer's private business the moment a painted layout indexed its channels by SPECIES: the
        // Cloud Layout panel has to name the type behind channel 2, and a panel that compacted the slots
        // for itself would name a different one the day this rule moved. Empty slots are skipped and a
        // repeated type is dropped there, for the reason given there.
        Assets::AssetHandle authored[ECS::kCloudTypeSlots];
        m_Material.TypeSlots( authored );

        const ECS::CloudSpeciesResolution resolved = ECS::ResolveCloudSpecies( authored );

        uint32_t speciesCount = resolved.Count;

        if ( resolved.BuiltInDefault )
        {
            // ALL FOUR EMPTY IS A DOCUMENTED ANSWER, and it is the SAME answer an empty single slot gave
            // before there were four: one built-in cumulus congestus. A scene nobody has authored a type
            // for still has to have a sky.
            handles[0]   = Assets::AssetHandle::Null();
            shapes[0]    = Assets::CloudTypeDefaultShape();
            speciesCount = 1;
        }
        else
        {
            for ( uint32_t species = 0; species < speciesCount; ++species )
            {
                handles[species] = authored[resolved.AuthoredSlot[species]];
                shapes[species]  = types->GetShape( handles[species] );
            }
        }

        // THE SCENE'S OWN LIFT, APPLIED HERE AND NOWHERE ELSE — which is the only reason it needs no
        // second number kept in agreement with anything. Both readers of this array reach it through this
        // one function: BuildProceduralParams builds the bake's shell and its bodies from it, and
        // BuildPayload packs the march's shell from it. Lifting the SHAPES rather than either shell is
        // what makes the two move together by construction; see Graphic::CloudLiftSpeciesSet for what
        // lifting only the shell would empty. The built-in default is lifted too: a scene with no type in
        // its slots is still a scene, and a knob that worked only once a type had been dropped in would
        // be the worst kind of dead — dead in exactly the state a new user is in.
        CloudLiftSpeciesSet( m_Data, shapes, speciesCount );

        return speciesCount;
    }

    Assets::CloudProceduralFieldParams
    VolumetricCloudRenderer::BuildProceduralParams( const CloudTypeShape* shapes, uint32_t speciesCount ) const
    {
        Assets::CloudProceduralFieldParams params;

        // EVERYTHING THE BAKE TAKES FROM THE MATERIAL IS APPLIED BY ONE FREE FUNCTION, and the reason it is
        // not written out here is the census that stands on it. Graphic::ApplyCloudMaterialToBakeParams is
        // callable with no ResourceRegistry, so Desert/Tests/Engine/CloudMaterialTiming can perturb one
        // material field at a time and ask Assets::CloudProceduralParamsEqual — this renderer's OWN rebake
        // decision, unchanged — whether the volume has to be built again. That is what makes the schema's
        // `Timing(Rebake)` a checked fact rather than a comment: while this code lived inside a renderer
        // method, nothing could measure which knob cost 14 seconds and which cost none, and the owner
        // reported the layer as "not updating" twice.
        CloudBakeLayerInputs layerInputs;
        layerInputs.RegionSize = m_Data.RegionSize;
        // THIS VIEW'S BAKE BUDGET. It is a property of the VIEW rather than of the layer's look — a preview
        // and a viewport of the same scene legitimately want different answers — which is why it travels
        // through the component beside Max Steps rather than through the material.
        layerInputs.VolumeResolution = m_Data.VolumeResolution;
        layerInputs.MaxSteps         = m_Data.MaxSteps;
        layerInputs.WindDirection    = m_WindDirection;

        ApplyCloudMaterialToBakeParams( m_Material, layerInputs, shapes, speciesCount, params );

        // THE PAINTED LAYOUT'S TWO SOURCES. Resolved through the service exactly as the cloud types above
        // are, so the renderer never learns how to read a file and three viewports resolve one asset once.
        // The numbers that POSITION a painting were applied by the call above; only the handles need a
        // service, which is precisely why they are the two lines that stayed here.
        //
        // TWO SLOTS, RESOLVED INDEPENDENTLY — Unreal's `Layout_CloudGlobalPattern` and
        // `Layout_GlobalCloudMask` are two texture parameters and since O-4 so are ours. Pointing both at
        // one `.dclayout` is the ordinary case and the service returns the same shared object twice.
        //
        // A NULL HERE IS THE SHIPPED STATE AND NOT A FAILURE — every scene in this repository carries empty
        // slots, and the bake reads null as "there is no painting" and places the sky exactly as it did
        // before these fields existed. A handle that names a layout nobody registered is logged by the
        // service, once, and also arrives here as null.
        auto*      layouts = Runtime::ResourceRegistry::GetCloudLayoutService();
        const auto pattern = layouts->Require( m_Material.LayoutPattern );
        const auto mask    = layouts->Require( m_Material.LayoutMask );

        // PENDING IS NOT "NO PAINTING", AND HERE THE TWO ARE THE SAME POINTER.
        //
        // An empty slot and a painting still being read both produce a null `shared_ptr`, and the bake
        // reads null as "place the clouds procedurally". For an empty slot that is correct and shipped.
        // For a painting in flight it is the quiet degradation this tier exists to remove: the layer the
        // artist painted would be placed procedurally, baked, and then silently re-baked a few frames
        // later when the pixels arrived — two different skies for one scene, neither of them reported.
        //
        // So the WHOLE bake waits. It is the caller of this function that can refuse (EnsureModellingVolume
        // returns false and the layer draws nothing this frame), which is why this const function records
        // the fact rather than acting on it.
        m_LayoutPending = pattern.IsPending() || mask.IsPending();

        params.PatternSource = pattern.Share();
        params.MaskSource    = mask.Share();

        // WHEN A PAINTING CANNOT BE HONOURED IT IS DROPPED, NOT THE SKY, AND NOT THE OTHER SLOT. The narrow
        // per-table validator is the one called here on purpose, twice — handed the whole one, a mistyped
        // patch tile would have dropped the artist's painting and blamed the painting for it, and a pattern
        // too coarse for the lattice would have taken the mask down with it.
        //
        // Said out loud, because a painting that silently stopped applying is the least diagnosable thing
        // these slots can do — and said ONCE per painting rather than once per frame, because this function
        // runs every frame and a message at sixty hertz is a log nobody reads.
        DropUnusableLayout( params, Assets::CloudLayoutTable::Pattern, params.PatternSource,
                            m_ReportedBadPatternHash );
        DropUnusableLayout( params, Assets::CloudLayoutTable::Mask, params.MaskSource, m_ReportedBadMaskHash );

        return params;
    }

    void VolumetricCloudRenderer::DropUnusableLayout( Assets::CloudProceduralFieldParams&             params,
                                                      Assets::CloudLayoutTable                        table,
                                                      std::shared_ptr<const Assets::CloudLayoutData>& source,
                                                      uint32_t& reportedHash )
    {
        if ( !source )
            return;

        if ( const auto usable = Assets::ValidateCloudProceduralLayoutTable( params, table ); !usable )
        {
            if ( reportedHash != source->ContentHash )
            {
                reportedHash = source->ContentHash;
                LOG_ERROR( "[Clouds] The layout bound to the cloud {} input is not usable and that input "
                           "will contribute nothing: {}",
                           Assets::CloudLayoutTableName( table ), usable.GetError() );
            }
            source = nullptr;
            return;
        }

        reportedHash = 0u;
    }

    bool VolumetricCloudRenderer::EnsureModellingVolume()
    {
        auto* types = Runtime::ResourceRegistry::GetCloudTypeService();

        CloudTypeShape      shapes[kCloudSpeciesSlots]{};
        Assets::AssetHandle handles[kCloudSpeciesSlots]{};
        const uint32_t      speciesCount = ResolveSpecies( shapes, handles );

        const uint32_t generation = types->GetGeneration();

        const auto* camera = m_SceneRenderer->GetMainCamera();
        if ( !camera )
            return false;

        const Assets::CloudProceduralFieldParams wanted = BuildProceduralParams( shapes, speciesCount );

        // A PAINTING THIS LAYER NAMES IS STILL BEING READ. Baking now would bake the procedural placement
        // and then have to throw it away — fourteen seconds of volume work on some tiers — and in between
        // the frame would show a sky the artist did not paint. Refuse the frame instead; the host holds
        // its loading overlay up for exactly this.
        if ( m_LayoutPending )
        {
            if ( !m_LayoutWaiting )
            {
                m_LayoutWaiting = true;
                LOG_INFO( "[Clouds] Waiting for this layer's painted layout; the read is on a worker and "
                          "the placement bake does not run until it lands." );
            }
            return false;
        }
        m_LayoutWaiting = false;

        // WHERE THE LEVELS WANT TO BE. The camera MINUS the accumulated wind, because the march asks the
        // volume about `position - wind`: the sky drifting downwind for an hour must not carry the clipmap
        // away from the camera that is looking at it.
        const glm::vec3 cameraKm = camera->GetPosition() / kCloudWorldUnitsPerKm;
        const glm::vec3 windKm   = m_WindOffset / kCloudWorldUnitsPerKm;
        const glm::vec2 clipCameraKm( cameraKm.x - windKm.x, cameraKm.z - windKm.z );

        // A REFUSAL APPLIES TO THE PARAMETERS THAT EARNED IT, AND IS LIFTED THE MOMENT THEY MOVE: an artist
        // cannot reach a positive thickness without passing through zero, and zero is rejected.
        if ( m_ModellingFailed && !Assets::CloudProceduralParamsEqual( m_FailedParams, wanted ) )
            m_ModellingFailed = false;
        if ( m_ModellingFailed )
            return m_ModellingValid;

        // A NEW SHAPE (parameters, types or the files behind them) re-bakes every level whole; a moving
        // camera only scrolls them, inside CloudProceduralClipmap::Update. A shape in flight that is still
        // the wanted one is left alone, so a slider held still does not restart it every frame; one that is
        // not is cancelled by BeginShape.
        {
            const bool sameSet =
                 m_ModellingValid && m_ProfileSpeciesCount == speciesCount && m_ProfileGeneration == generation;
            bool sameTypes = sameSet;
            for ( uint32_t slot = 0; sameTypes && slot < speciesCount; ++slot )
                sameTypes = m_ProfileTypes[slot] == handles[slot];
            const bool sameParams =
                 m_ModellingValid && Assets::CloudProceduralParamsEqual( m_ModellingParams, wanted );

            bool pendingShapeIsWanted = m_Clipmap.IsShapeInFlight() && m_PendingSpeciesCount == speciesCount &&
                                        m_PendingGeneration == generation &&
                                        Assets::CloudProceduralParamsEqual( m_PendingParams, wanted );
            for ( uint32_t slot = 0; pendingShapeIsWanted && slot < speciesCount; ++slot )
                pendingShapeIsWanted = m_PendingTypes[slot] == handles[slot];

            if ( !pendingShapeIsWanted && !( sameTypes && sameParams ) )
            {
                if ( auto valid = Assets::ValidateCloudProceduralParams( wanted ); !valid )
                {
                    m_ModellingFailed = true;
                    m_FailedParams    = wanted;
                    LOG_ERROR( "[Clouds] The cloud layer cannot be turned into a modelling volume: {}",
                               valid.GetError() );
                    return m_ModellingValid;
                }
                m_PendingParams       = wanted;
                m_PendingSpeciesCount = speciesCount;
                m_PendingGeneration   = generation;
                for ( uint32_t slot = 0; slot < kCloudSpeciesSlots; ++slot )
                    m_PendingTypes[slot] = slot < speciesCount ? handles[slot] : Assets::AssetHandle::Null();
                m_Clipmap.BeginShape( wanted, clipCameraKm );
            }
        }

        // COLLECT, WRITE, SCROLL. The first shape of a view blocks (nothing to march meanwhile — a headless
        // shot of ninety frames once finished before an 800 ms bake and wrote an empty sky); later ones do
        // not, and the previous shape stays on the device until the new one has landed whole.
        auto updated = m_Clipmap.Update( clipCameraKm, /*block=*/!m_ModellingValid );
        if ( !updated )
        {
            m_ModellingFailed = true;
            m_FailedParams    = m_PendingParams;
            LOG_ERROR( "[Clouds] The procedural modelling clipmap could not be baked or written: {}",
                       updated.GetError() );
            return m_ModellingValid;
        }

        if ( updated.GetValue() )
        {
            const CloudProceduralClipmap::ShapeLanded& landed    = *updated.GetValue();
            const uint32_t                             bakedSide = m_PendingParams.VolumeSideVoxels;

            // WHAT THE SKY'S ENVIRONMENT BAKE ASKS ABOUT, and it is deliberately NOT "the clipmap scrolled".
            if ( !m_ModellingValid || !Assets::CloudProceduralParamsEqual( m_ModellingParams, m_PendingParams ) )
                ++m_ModellingShapeGeneration;

            m_ModellingParams = m_PendingParams;
            m_ModellingValid  = true;

            if ( !EnsureFarWeatherMap() || !EnsureLayoutTextures() )
            {
                m_ModellingValid = false;
                return false;
            }

            // FROM THE PENDING SET AND NOT FROM THIS FRAME'S: what is recorded as "what the volume on the
            // device was built from" has to be what the finished shape was started with.
            for ( uint32_t slot = 0; slot < kCloudSpeciesSlots; ++slot )
                m_ProfileTypes[slot] = m_PendingTypes[slot];
            m_ProfileSpeciesCount = m_PendingSpeciesCount;
            m_ProfileGeneration   = m_PendingGeneration;

            if ( !landed.CacheWriteError.empty() )
                LOG_WARN( "[Clouds] The modelling clipmap was baked but not all levels were cached: {}",
                          landed.CacheWriteError );
            const glm::vec2 regionOrigin = m_Clipmap.RegionOriginKm();
            LOG_INFO(
                 "[Clouds] Modelling clipmap for {} cloud type(s) in {:.0f} ms ({} of {} levels from the "
                 "DDC) — region {:.0f} km at ({:.1f}, {:.1f}), envelope {:.2f} to {:.2f} km (scene lift "
                 "{:.2f} km), {}x{}x{} RGBA8 ({:.2f} MiB), {} lumps in the region, {:.0f} m per voxel on "
                 "the finest level, {} stale bake(s) cancelled.",
                 m_ProfileSpeciesCount, landed.Ms, landed.LevelsFromCache, CloudProceduralClipmap::kLevels,
                 m_ModellingParams.RegionSizeKm, regionOrigin.x, regionOrigin.y, m_ModellingParams.LayerBottomKm,
                 m_ModellingParams.LayerBottomKm + m_ModellingParams.LayerThicknessKm, CloudLayerLiftKm( m_Data ),
                 bakedSide, Assets::kCloudProceduralVolumeHeight * CloudProceduralClipmap::kLevels, bakedSide,
                 BytesToMiB( static_cast<size_t>( Assets::CloudProceduralVoxelBytes( bakedSide ) ) *
                             CloudProceduralClipmap::kLevels ),
                 Assets::CountCloudProceduralBlobs( m_ModellingParams, regionOrigin ),
                 Assets::CloudProceduralLevelVoxelKm( m_ModellingParams, 0u ) * 1000.0f,
                 m_Clipmap.CancelledBakes() );

            // THE GRID WAS RAISED, AND THE READER IS TOLD SO AT THE PLACE THE SIDE IS ALREADY PRINTED.
            // Graphic::CloudBakeSideForSpecies only ever raises, and only when the asked-for grid could not
            // express a type's authored placement cell — at which point the cheaper grid does not draw a
            // coarser sky, it draws a DIFFERENT one, so the budget has to give. Saying nothing is what let
            // the asset preview place altocumulus on a 1.50 km lattice while the level used 0.90 km.
            const uint32_t askedSide = static_cast<uint32_t>( std::clamp(
                 m_Data.VolumeResolution, static_cast<int32_t>( Assets::kCloudProceduralVolumeSideMin ),
                 static_cast<int32_t>( Assets::kCloudProceduralVolumeSide ) ) );
            if ( bakedSide > askedSide )
            {
                float smallestCellKm = 0.0f;
                for ( const Assets::CloudProceduralSpecies& one : m_ModellingParams.Species )
                    if ( smallestCellKm <= 0.0f || one.CellKm < smallestCellKm )
                        smallestCellKm = one.CellKm;

                LOG_INFO( "[Clouds] The bake grid was raised from the {} voxels this view asked for to {}: "
                          "the finest type places cells {:.2f} km apart and a {} grid can only express "
                          "{:.2f} km, which would have placed the clouds on a different lattice rather than "
                          "drawn the same ones more coarsely.",
                          askedSide, bakedSide, smallestCellKm, askedSide,
                          4.0f * m_ModellingParams.RegionSizeKm / static_cast<float>( askedSide ) );
            }
        }

        return m_ModellingValid;
    }

    VolumetricCloudRenderer::MediumPipelineBuild
    VolumetricCloudRenderer::BuildMediumPipelineSet( Core::ShaderVariant variant, const uint64_t hash,
                                                     const bool                            withFrameStatics,
                                                     const std::atomic<MediumBuildState>& control ) noexcept
    {
        // THE CANCEL POINTS are the program boundaries: a variant compile and a driver compile cannot be
        // interrupted once entered, so the renderer's destructor waits for at most the one in flight.
        const auto cancelled = [&control]() noexcept
        { return control.load( std::memory_order_acquire ) == MediumBuildState::Cancelled; };

        const auto shaderService = Runtime::ResourceRegistry::GetShaderService();
        if ( !shaderService )
            return Common::MakeError<MediumPipelineSet>( std::string( "the shader service is gone" ) );

        MediumPipelineSet set;
        set.Hash = hash;

        // THE VARIANT DECIDES WHICH OBJECT, NOT WHICH FILE. All three names are the shipped programs'
        // own; what changes with an authored medium is the bytes one of their includes was compiled
        // from, so a variant program is the same `.shader` under a different substitution. Asking for
        // the registered program when the variant is default is deliberate: a default variant must be
        // ONE object shared with everything else that draws it, not a private copy per renderer.
        // ShaderService is safe from any thread (AcquireVariant: "Any thread may take either path").
        const auto acquire = [&]( const char* name, std::shared_ptr<Shader>& hold ) -> std::shared_ptr<Shader>
        {
            if ( cancelled() )
                return nullptr; // `build` names the cancellation before it reads the null program
            if ( variant.IsDefault() )
                return shaderService->GetByName( name );

            auto acquired = shaderService->AcquireVariant( name, variant );
            if ( !acquired )
            {
                // Named, and then the SHIPPED program is used: an authored medium that will not compile
                // must not take the sky away with it. The material editor's own error is the place the
                // artist reads why; here the frame keeps drawing.
                if ( shaderService->ClaimRefusalReport( name, variant ) )
                    LOG_ERROR( "[Clouds] the authored medium could not be compiled into '{}' — that program "
                               "falls back to the shipped medium, so this frame's sky is judged by two "
                               "different fields: {}",
                               name, acquired.GetError() );
                return shaderService->GetByName( name );
            }
            hold = acquired.ExtractValue();
            return hold;
        };

        // One pipeline: the program, then the driver compile. A refusal is the set's error, named by program.
        const auto build = [&]( const char* name, const std::shared_ptr<Shader>& shader,
                                std::shared_ptr<ComputePipeline>& out ) -> std::optional<std::string>
        {
            if ( cancelled() )
                return std::string( "cancelled: the renderer that asked for the set is being destroyed" );
            if ( !shader )
                return std::string( "compute shader '" ) + name +
                       "' is not registered. Expected Editor/Resources/Shaders/Programs/Clouds/" + name +
                       ".shader.";
            auto pipeline = ComputePipeline::Create( { .Shader = shader, .DebugName = name } );
            if ( !pipeline )
                return std::string( "the '" ) + name + "' pipeline was not built: " + pipeline.GetError();
            out = pipeline.GetValue();
            return std::nullopt;
        };

        // THE SKY-LIGHT OCCLUSION VOLUME'S PRODUCER is built with the other two even though the default layer
        // never dispatches it: a pipeline created lazily inside the dispatch path is a failure with nowhere to
        // go but a silent skip. What is conditional is the IMAGE and the DISPATCH, below the layer's flag.
        if ( auto refused = build( kMarchShaderName, acquire( kMarchShaderName, set.MarchShader ), set.March ) )
            return Common::MakeError<MediumPipelineSet>( std::move( *refused ) );
        if ( auto refused = build( kShadowMapShaderName, acquire( kShadowMapShaderName, set.ShadowMapShader ),
                                   set.ShadowMap ) )
            return Common::MakeError<MediumPipelineSet>( std::move( *refused ) );
        if ( auto refused = build( kSkyOcclusionShaderName,
                                   acquire( kSkyOcclusionShaderName, set.SkyOcclusionShader ), set.SkyOcclusion ) )
            return Common::MakeError<MediumPipelineSet>( std::move( *refused ) );

        // The medium-independent half of the march's chain, on the first set only: it is as cold as the march
        // on an empty cache, and the layer cannot draw without it anyway.
        if ( withFrameStatics )
        {
            if ( auto refused =
                      build( kResolveShaderName, shaderService->GetByName( kResolveShaderName ), set.Resolve ) )
                return Common::MakeError<MediumPipelineSet>( std::move( *refused ) );
        }

        set.Variant = std::move( variant );
        return Common::MakeSuccess( std::move( set ) ); // ResultStr's value constructor is private (clang)
    }

    void VolumetricCloudRenderer::AdoptLandedMediumBuild()
    {
        if ( !m_MediumBuild.valid() ||
             m_MediumBuild.wait_for( std::chrono::seconds( 0 ) ) != std::future_status::ready )
            return;

        MediumPipelineBuild landed = m_MediumBuild.get(); // invalidates the future: no build in flight
        if ( !landed )
        {
            // ONE MESSAGE, and the previous set (if any) keeps drawing; with none the layer does not march.
            LOG_ERROR( "[Clouds] the cloud pipeline set for medium {:016x} could not be built — {}: {}",
                       m_MediumBuildHash,
                       m_MediumSetAdopted ? "the previous medium keeps drawing" : "the layer will not march",
                       landed.GetError() );
            m_MediumRefusedHash = m_MediumBuildHash;
            return;
        }

        // THE SWAP, AT THE START OF A FRAME, WHOLE. The replaced pipelines are dropped here, on the game thread,
        // and their records retire past the frames in flight (VulkanPipelineCompute's destructor:
        // RetirePastFramesInFlight) — the WaitDeviceIdle that stood in front of the synchronous rebuild is gone.
        MediumPipelineSet set  = landed.ExtractValue();
        m_MarchPipeline        = std::move( set.March );
        m_ShadowMapPipeline    = std::move( set.ShadowMap );
        m_SkyOcclusionPipeline = std::move( set.SkyOcclusion );
        if ( set.Resolve )
            m_ResolvePipeline = std::move( set.Resolve );
        // Dropping the previous variant programs IS their release (ShaderService holds variants weakly).
        m_MarchMediumShader        = std::move( set.MarchShader );
        m_ShadowMapMediumShader    = std::move( set.ShadowMapShader );
        m_SkyOcclusionMediumShader = std::move( set.SkyOcclusionShader );
        m_MediumIsDefault          = set.Variant.IsDefault();
        m_MediumVariant            = std::move( set.Variant );
        m_MediumVariantHash        = set.Hash;
        m_MediumSetAdopted         = true;
        LOG_INFO( "[Clouds] cloud pipeline set for medium {:016x} adopted.", m_MediumVariantHash );
    }

    bool VolumetricCloudRenderer::ResolveMedium()
    {
        // A SET THAT LANDED SINCE THE LAST FRAME IS ADOPTED FIRST, so the comparison below is against what draws.
        AdoptLandedMediumBuild();

        Core::ShaderVariant next;
        if ( !m_Material.Medium.IsNull() )
        {
            if ( const auto shaderService = Runtime::ResourceRegistry::GetShaderService() )
            {
                // Read from the asset's current content every frame: hot reload re-reads it in place, and
                // a cached copy here would be the one thing standing between an edited graph and a
                // changed sky. A refusal (missing asset, or a shader with no Medium block) comes back
                // empty and is logged there, which leaves `next` default — the shipped medium.
                if ( std::string source = shaderService->MediumSourceOf( m_Material.Medium ); !source.empty() )
                    next = CloudMediumVariant( std::move( source ) );
            }
        }

        // COMPARED BY CONTENT AND NOT BY HANDLE. Editing the graph produces new bytes under the same handle —
        // which a handle comparison would miss entirely — and swapping two materials whose media are the same
        // text must NOT throw three pipelines away and pay three compiles for a picture that cannot change.
        const uint64_t hash = next.Hash();
        if ( m_MediumSetAdopted && hash == m_MediumVariantHash )
        {
            m_MediumRefusedHash.reset();
            return true;
        }
        if ( m_MediumBuild.valid() )
            return !m_MediumSetAdopted; // one set compiling at a time; this one starts when it lands
        if ( m_MediumRefusedHash && *m_MediumRefusedHash == hash )
            return !m_MediumSetAdopted; // said once; rebuilt only when the medium moves on
        m_MediumRefusedHash.reset();

        LOG_INFO( "[Clouds] authored medium {:016x} -> {:016x} ({} bytes); building the march, the shadow map "
                  "and the sky-occlusion volume against it in the background — {}.",
                  m_MediumVariantHash, hash,
                  next.IsDefault() ? std::size_t{ 0 } : next.VirtualSources.front().Source.size(),
                  m_MediumSetAdopted ? "the previous medium draws until it lands" : "no clouds until it lands" );

        // THE JOB OWNS ITS INPUTS: the variant moves in and nothing of this renderer is captured, so the job is
        // valid whatever happens to the renderer meanwhile. The destructor still waits for it: the set it
        // returns holds pipelines whose release (RetirePastFramesInFlight) belongs on this thread.
        const bool statics   = !m_ResolvePipeline;
        m_MediumBuildHash    = hash;
        m_MediumBuildControl = std::make_shared<std::atomic<MediumBuildState>>( MediumBuildState::Queued );
        m_MediumBuild        = Common::JobSystem::Get().Async(
             [variant = std::move( next ), hash, statics, control = m_MediumBuildControl]() mutable noexcept -> MediumPipelineBuild
             {
                 // Queued -> Running, or nothing: a build the destructor cancelled before a worker took it
                 // must not start a compile nobody waits for (MediumBuildState).
                 MediumBuildState expected = MediumBuildState::Queued;
                 if ( !control->compare_exchange_strong( expected, MediumBuildState::Running,
                                                         std::memory_order_acq_rel ) )
                     return Common::MakeError<MediumPipelineSet>(
                         std::string( "cancelled before a worker started it" ) );
                 return BuildMediumPipelineSet( std::move( variant ), hash, statics, *control );
             },
             Common::JobPriority::Background );
        return !m_MediumSetAdopted;
    }

    bool VolumetricCloudRenderer::CreatePipelines()
    {
        const auto shaderService = Runtime::ResourceRegistry::GetShaderService();
        if ( !shaderService )
            return false;

        // THE COMPUTE CHAIN IS NOT BUILT HERE (CLOUD-PSO-ASYNC). March, shadow map, sky occlusion and the
        // reconstruct (resolve + upsample in one pass) are compiled by a background job the first frame that has a cloud layer asks for its medium
        // (ResolveMedium -> BuildMediumPipelineSet) and adopted whole when they land: on a cold Metal cache the
        // march alone is minutes, and Initialize runs on the game thread. Until they land the layer does not
        // march (each dispatch path checks its pipeline). What IS asked here is that the programs exist, so a
        // missing `.shader` still refuses the renderer at once and by name rather than one frame later.
        for ( const char* name : { kMarchShaderName, kShadowMapShaderName, kSkyOcclusionShaderName,
                                   kResolveShaderName } )
        {
            if ( !shaderService->GetByName( name ) )
            {
                LOG_ERROR( "[Clouds] Compute shader '{}' is not registered. Expected "
                           "Editor/Resources/Shaders/Programs/Clouds/{}.shader.",
                           name, name );
                return false;
            }
        }

        const auto target = m_TargetFramebuffer.lock();
        if ( !target )
            return false;

        const auto compositeShader = shaderService->GetByName( kCompositeShaderName );
        if ( !compositeShader )
        {
            LOG_ERROR( "[Clouds] Graphics shader '{}' is not registered.", kCompositeShaderName );
            return false;
        }

        GraphicsPipelineSpecification spec;
        spec.DebugName   = kCompositeShaderName;
        spec.Shader      = compositeShader;
        spec.TargetLayout = SceneTargetLayout();

        // The fullscreen triangle takes each pixel's cloud-front depth as its fragment depth (CloudComposite.shader,
        // CloudFrontDepthTexture) and is depth-TESTED, never written: the march cut every ray at the depth it read,
        // so against that depth the test always passes, and what it drops is the cloud behind a surface drawn
        // after the march - the water of a frame whose clouds were traced at the early (async) placement against
        // the G-buffer depth (UE: the volumetric render target composed over the scene with the water's depth).
        spec.DepthTestEnabled  = true;
        spec.DepthCompareOp    = DepthCompare::CloserOrEqual;
        spec.DepthWriteEnabled = false;
        spec.CullMode          = CullMode::None;
        spec.Topology          = PrimitiveTopology::Triangles;

        // scene = cloud.rgb * One + scene * cloud.a — the premultiplied over-operator with alpha carrying
        // TRANSMITTANCE. The march emits exactly that pair.
        spec.BlendEnable         = true;
        spec.SrcColorBlendFactor = BlendFactor::One;
        spec.DstColorBlendFactor = BlendFactor::SrcAlpha;

        const auto composite = GraphicsPipeline::Create( spec );
        if ( !composite )
        {
            LOG_ERROR( "[Clouds] the composite pipeline was not built: {}", composite.GetError() );
            return false;
        }
        m_CompositePipeline = composite.GetValue();

        // The final `return m_MarchPipeline && ... && m_CompositePipeline;` that stood here is gone: each
        // of those five members is assigned from a Result that was checked at the line above it, so the
        // conjunction could not be false and hid nothing. Each refusal now names WHICH pipeline it was.
        return true;
    }

    bool VolumetricCloudRenderer::EnsureSkyOcclusionVolume()
    {
        if ( m_SkyOcclusionFailed )
            return false;
        if ( m_SkyOcclusionVolume )
            return true;

        // ALLOCATED ON THE FIRST FRAME THE LAYER ACTUALLY ASKS FOR IT, and never reallocated: unlike the
        // six trace targets its size is not a property of the view, and unlike the shadow map its size is
        // not a property of the quality tier either. It is a fixed grid over the modelling volume's own
        // region, so nothing a session can do changes how many texels it needs.
        //
        // NO TIER LEVER, and that is a decision rather than an omission. The cost of this pass is
        // resolution^2 columns of a fixed sample count and it is already a fraction of the shadow map's;
        // halving the grid would buy a fraction of a fraction while coarsening a term that is applied to
        // every cloud pixel in the frame. If it ever needs one, the lever is this constant and the
        // relation in Common/CloudLighting.glslh says what it must stay inside.
        const Core::Formats::Image3DSpecification spec{
             .Tag        = "CloudSkyOcclusionVolume",
             .Width      = kCloudSkyOcclusionResolution,
             .Height     = kCloudSkyOcclusionSlices,
             .Depth      = kCloudSkyOcclusionResolution,
             .Format     = Core::Formats::ImageFormat::RGBA16F,
             .Properties = Core::Formats::Storage | Core::Formats::Sample,
        };

        m_SkyOcclusionVolume = Image3D::Create( spec );
        if ( !m_SkyOcclusionVolume )
        {
            LOG_ERROR( "[Clouds] The {}x{}x{} RGBA16F sky-light occlusion volume could not be created on the "
                       "device; the clouds will fall back to occluding their ambient by the sample's own "
                       "profile for this view.",
                       kCloudSkyOcclusionResolution, kCloudSkyOcclusionSlices, kCloudSkyOcclusionResolution );
            m_SkyOcclusionFailed = true;
            return false;
        }

        LOG_INFO( "[Clouds] Sky-light occlusion volume {}x{}x{} RGBA16F ({:.2f} MiB) — {:.0f} km across the "
                  "world at {:.0f} m per texel, {} altitude slices over the shell.",
                  kCloudSkyOcclusionResolution, kCloudSkyOcclusionSlices, kCloudSkyOcclusionResolution,
                  BytesToMiB( kCloudSkyOcclusionBytes ), m_ModellingParams.RegionSizeKm,
                  m_ModellingParams.RegionSizeKm / static_cast<float>( kCloudSkyOcclusionResolution ) * 1000.0f,
                  kCloudSkyOcclusionSlices );
        return true;
    }

    float VolumetricCloudRenderer::GetShadowStrength() const
    {
        // ZERO WHEN THE LAYER IS NOT CASTING, so a consumer that reads only this number cannot light the
        // world through a map that was never written. It is the same gate DeclareShadowMapNodes uses,
        // stated once here rather than repeated at every call site.
        if ( !m_Present || !m_Data.Enabled || !m_Data.CastShadows )
            return 0.0f;
        return std::clamp( m_Data.ShadowStrength, 0.0f, 1.0f );
    }

    bool VolumetricCloudRenderer::BuildFieldPayload( CloudGpuPayload& payload )
    {
        // Without a sky there is no sun to light the clouds and no ambient to fill their shadowed sides.
        const AtmosphereEnv& atmosphere = m_SceneRenderer->GetAtmosphere();
        if ( !atmosphere.Valid )
            return false;

        // THE SPECIES COME FIRST, and the order is load-bearing rather than tidy: the volumes a layer
        // binds are named by its TYPES, so the set has to be resolved before there is anything to look
        // them up with.
        CloudTypeShape      shapes[kCloudSpeciesSlots]{};
        Assets::AssetHandle handles[kCloudSpeciesSlots]{};
        const uint32_t      speciesCount = ResolveSpecies( shapes, handles );

        if ( !EnsureNoiseVolumes( handles, speciesCount ) )
            return false;
        if ( !EnsureModellingVolume() )
            return false;

        // THE TIER'S TWO CEILINGS COME FROM ONE CALL for every consumer, because the passes march the same
        // field and a shadow ray of two different lengths in one frame is the class of disagreement
        // §2.3.1 of the contract is about.
        const CloudQualityScale& quality = m_Quality;

        payload = PackCloudParams(
             m_Data, m_Material, shapes, speciesCount, atmosphere, m_WindOffset,
             CloudRegionBinding{ m_Clipmap.LevelUniforms(), Assets::CloudFarWeatherUniform( m_ModellingParams ),
                                 Assets::CloudLayoutPlaceUniform( m_ModellingParams ),
                                 Assets::CloudLayoutStrengthUniform( m_ModellingParams ),
                                 m_Clipmap.FarStatistics().Presence, m_Clipmap.FarStatistics().Profile },
             quality.LightMarchSampleCeiling, quality.StopTransmittanceFloor, m_NoiseSlots );
        return true;
    }

    bool VolumetricCloudRenderer::EnsureFarWeatherMap()
    {
        // KEYED ON WHAT THE MAP IS A FUNCTION OF, and nothing else: the seed and the shortest wave. The
        // cover and the strength are read by the march through CloudGpuPayload::Weather, so moving the
        // Coverage slider re-uploads nothing here.
        const uint32_t seed   = Assets::CloudFarWeatherSeed( m_ModellingParams );
        const float    tileKm = m_ModellingParams.PatchTileKm;

        if ( m_FarWeatherMap && m_FarWeatherBoundMap && !m_FarWeatherStale && m_FarWeatherSeed == seed &&
             m_FarWeatherTileKm == tileKm )
            return true;

        const std::vector<float> weather = Assets::BakeCloudFarWeatherMap( seed, tileKm );

        // RGBA16F WITH W IN .r: a half keeps W (|W| < 5) to 2e-3, a thousandth of the weather map W's sensitivity
        // band, and is filterable on every device this engine targets where R32F is not.
        std::vector<std::byte> texels( weather.size() * 4u * sizeof( uint16_t ), std::byte{ 0 } );
        for ( size_t i = 0; i < weather.size(); ++i )
        {
            const uint16_t half = static_cast<uint16_t>( glm::packHalf1x16( weather[i] ) );
            std::memcpy( texels.data() + i * 4u * sizeof( uint16_t ), &half, sizeof( half ) );
        }

        // CREATED EMPTY: the texels reach it on the frame graph (AddInputUploads), recorded on the frame's own
        // command buffer, so a seed change costs no submit-and-wait.
        const Core::Formats::Image2DSpecification spec{
             .Tag    = "CloudFarWeatherMap",
             .Width  = Assets::kCloudFarWeatherMapSide,
             .Height = Assets::kCloudFarWeatherMapSide,
             .Format = Core::Formats::ImageFormat::RGBA16F,
             .Usage  = Core::Formats::Image2DUsage::Image2D,
             // LINEAR ALWAYS: the weather map reads W between texels (1.95 km apart); under the user's "Nearest"
             // the cut would follow texel-block edges — straight walls in the sky.
             .Properties = Core::Formats::Sample | Core::Formats::AlgorithmicLinear,
        };

        // NO DEVICE IDLE before dropping the old map: the allocator defers an image's destruction by frame index
        // (VulkanAllocator::RT_DestroyImage), and a sky capture still marching it co-owns it (CloudBakeBinding).
        m_FarWeatherMap = Image2D::Create( spec );
        if ( !m_FarWeatherMap )
        {
            LOG_ERROR( "[Clouds] The {}^2 world weather map could not be created on the device; the clouds will "
                       "not render for this view.",
                       Assets::kCloudFarWeatherMapSide );
            return false;
        }

        // THE FAR PATH'S CONSERVATIVE DENSITY (FPS-CLOUD-RECON), a pure function of the same texels and therefore
        // built in the same call, on the same key: a min/max pyramid of W the march's probe and cell test bound
        // the far path with (Common/CloudField.glslh CloudFarColumnsEmpty). Mip 0 texel k holds the range of
        // texels k - 1 .. k + 1 (toroidal), every texel a bilinear read at a texel coordinate in [k, k + 1) can
        // touch; mip m the range of its four children; mip m packed along x at 2 side - 2 (side >> m), so the
        // whole chain fits in 2 side x side. CPU work only on a seed or wave change, never per frame.
        constexpr uint32_t     side       = Assets::kCloudFarWeatherMapSide;
        // The pyramid halves to 1 x 1 and the march finds its top mip as findMSB( side ) (CloudFarWeatherRange).
        static_assert( side > 0u && ( side & ( side - 1u ) ) == 0u, "the far weather map side must be a power of two" );
        constexpr uint32_t     boundWidth = 2u * side;
        std::vector<glm::vec2> level( static_cast<size_t>( side ) * side );
        {
            std::vector<glm::vec2> rows( level.size() );
            for ( uint32_t z = 0; z < side; ++z )
                for ( uint32_t x = 0; x < side; ++x )
                {
                    glm::vec2 range( weather[static_cast<size_t>( z ) * side + x] );
                    for ( const uint32_t nx : { ( x + side - 1u ) % side, ( x + 1u ) % side } )
                    {
                        const float w = weather[static_cast<size_t>( z ) * side + nx];
                        range         = glm::vec2( std::min( range.x, w ), std::max( range.y, w ) );
                    }
                    rows[static_cast<size_t>( z ) * side + x] = range;
                }
            for ( uint32_t z = 0; z < side; ++z )
                for ( uint32_t x = 0; x < side; ++x )
                {
                    glm::vec2 range = rows[static_cast<size_t>( z ) * side + x];
                    for ( const uint32_t nz : { ( z + side - 1u ) % side, ( z + 1u ) % side } )
                    {
                        const glm::vec2 other = rows[static_cast<size_t>( nz ) * side + x];
                        range = glm::vec2( std::min( range.x, other.x ), std::max( range.y, other.y ) );
                    }
                    level[static_cast<size_t>( z ) * side + x] = range;
                }
        }
        std::vector<std::byte> boundTexels( static_cast<size_t>( boundWidth ) * side * 4u * sizeof( uint16_t ),
                                            std::byte{ 0 } );
        const auto             storeLevel =
             [&boundTexels]( const std::vector<glm::vec2>& ranges, uint32_t levelSide, uint32_t offset )
        {
            for ( uint32_t z = 0; z < levelSide; ++z )
                for ( uint32_t x = 0; x < levelSide; ++x )
                {
                    const glm::vec2 range     = ranges[static_cast<size_t>( z ) * levelSide + x];
                    const uint16_t  halves[2] = { static_cast<uint16_t>( glm::packHalf1x16( range.x ) ),
                                                  static_cast<uint16_t>( glm::packHalf1x16( range.y ) ) };
                    const size_t    at =
                         ( static_cast<size_t>( z ) * boundWidth + offset + x ) * 4u * sizeof( uint16_t );
                    std::memcpy( boundTexels.data() + at, halves, sizeof( halves ) );
                }
        };
        storeLevel( level, side, 0u );
        for ( uint32_t levelSide = side / 2u; levelSide > 0u; levelSide /= 2u )
        {
            std::vector<glm::vec2> next( static_cast<size_t>( levelSide ) * levelSide );
            const uint32_t         childSide = levelSide * 2u;
            for ( uint32_t z = 0; z < levelSide; ++z )
                for ( uint32_t x = 0; x < levelSide; ++x )
                {
                    glm::vec2 range( std::numeric_limits<float>::max(), std::numeric_limits<float>::lowest() );
                    for ( uint32_t dz = 0; dz < 2u; ++dz )
                        for ( uint32_t dx = 0; dx < 2u; ++dx )
                        {
                            const glm::vec2 child =
                                 level[static_cast<size_t>( 2u * z + dz ) * childSide + 2u * x + dx];
                            range = glm::vec2( std::min( range.x, child.x ), std::max( range.y, child.y ) );
                        }
                    next[static_cast<size_t>( z ) * levelSide + x] = range;
                }
            storeLevel( next, levelSide, boundWidth - 2u * levelSide );
            level = std::move( next );
        }

        const Core::Formats::Image2DSpecification boundSpec{
             .Tag        = "CloudFarWeatherBoundMap",
             .Width      = boundWidth,
             .Height     = side,
             .Format     = Core::Formats::ImageFormat::RGBA16F,
             .Usage      = Core::Formats::Image2DUsage::Image2D,
             .Properties = Core::Formats::Sample,
        };
        m_FarWeatherBoundMap = Image2D::Create( boundSpec );
        if ( !m_FarWeatherBoundMap )
        {
            LOG_ERROR( "[Clouds] The {}x{} far weather bound map could not be created on the device; the clouds "
                       "will not render for this view.",
                       boundWidth, side );
            return false;
        }

        m_FarWeatherSeed   = seed;
        m_FarWeatherTileKm = tileKm;
        m_FarWeatherStale  = false;
        std::erase_if( m_PendingUploads,
                       []( const PendingUpload& upload )
                       {
                           return std::string_view( upload.Name ) == "Clouds.FarWeather" ||
                                  std::string_view( upload.Name ) == "Clouds.FarWeatherBound";
                       } );
        m_PendingUploads.push_back(
             PendingUpload{ m_FarWeatherMap, std::move( texels ), "Clouds.FarWeather", &m_FarWeatherStale } );
        m_PendingUploads.push_back( PendingUpload{ m_FarWeatherBoundMap, std::move( boundTexels ),
                                                   "Clouds.FarWeatherBound", &m_FarWeatherStale } );
        return true;
    }

    bool VolumetricCloudRenderer::EnsureLayoutTextures()
    {
        // KEYED ON THE PAINTING'S CONTENT HASH, the number Assets::CloudProceduralParamsEqual compares it by;
        // strength and placement reach the march through CloudGpuPayload, so moving them uploads nothing.
        const Assets::CloudLayoutData* pattern     = m_ModellingParams.PatternSource.get();
        const Assets::CloudLayoutData* mask        = m_ModellingParams.MaskSource.get();
        const bool                     hasPattern  = pattern != nullptr && pattern->HasPattern();
        const bool                     hasMask     = mask != nullptr && mask->HasMask();
        const uint32_t                 patternHash = hasPattern ? pattern->ContentHash : 0u;
        const uint32_t                 maskHash    = hasMask ? mask->ContentHash : 0u;

        if ( m_LayoutPatternTexture && m_LayoutMaskTexture && !m_LayoutStale &&
             m_LayoutPatternHash == patternHash && m_LayoutMaskHash == maskHash )
            return true;

        // CREATED EMPTY, like the weather map: the texels reach them on the frame graph (AddInputUploads).
        const auto create = []( const char* tag, uint32_t side )
        {
            const Core::Formats::Image2DSpecification spec{
                 .Tag    = tag,
                 .Width  = side,
                 .Height = side,
                 .Format = Core::Formats::ImageFormat::RGBA8F,
                 .Usage  = Core::Formats::Image2DUsage::Image2D,
                 // LINEAR ALWAYS and REPEAT: the CPU's BilinearWrapped is exactly this filter, and the
                 // painting tiles the region by construction.
                 .Properties = Core::Formats::Sample | Core::Formats::AlgorithmicLinear,
            };
            return Image2D::Create( spec );
        };

        // THE STAND-INS ARE THE NEUTRALS: white (the slider's own sky) and a mask at 128 (adds nothing).
        std::vector<unsigned char> patternTexels =
             hasPattern ? pattern->Pattern : std::vector<unsigned char>{ 255u, 255u, 255u, 255u };
        std::vector<unsigned char> maskTexels;
        if ( hasMask )
        {
            maskTexels.assign( mask->Mask.size() * 4u, 0u );
            for ( size_t i = 0; i < mask->Mask.size(); ++i )
                maskTexels[i * 4u] = mask->Mask[i];
        }
        else
            maskTexels = { Assets::kCloudLayoutMaskNeutral, 0u, 0u, 0u };

        // No device idle, for the reason EnsureFarWeatherMap gives.
        m_LayoutPatternTexture = create( "CloudLayoutPattern", hasPattern ? pattern->Resolution : 1u );
        m_LayoutMaskTexture    = create( "CloudLayoutMask", hasMask ? mask->Resolution : 1u );
        if ( !m_LayoutPatternTexture || !m_LayoutMaskTexture )
        {
            LOG_ERROR( "[Clouds] The painted layout's textures could not be created on the device; the clouds "
                       "will not render for this view." );
            return false;
        }

        m_LayoutPatternHash = patternHash;
        m_LayoutMaskHash    = maskHash;
        m_LayoutStale       = false;
        const auto bytes    = []( const std::vector<unsigned char>& texels )
        {
            std::vector<std::byte> out( texels.size() );
            std::memcpy( out.data(), texels.data(), texels.size() );
            return out;
        };
        std::erase_if( m_PendingUploads,
                       []( const PendingUpload& upload )
                       {
                           const std::string_view name( upload.Name );
                           return name == "Clouds.LayoutPattern" || name == "Clouds.LayoutMask";
                       } );
        m_PendingUploads.push_back( PendingUpload{ m_LayoutPatternTexture, bytes( patternTexels ),
                                                   "Clouds.LayoutPattern", &m_LayoutStale } );
        m_PendingUploads.push_back(
             PendingUpload{ m_LayoutMaskTexture, bytes( maskTexels ), "Clouds.LayoutMask", &m_LayoutStale } );
        return true;
    }

    CloudEnvironmentBake VolumetricCloudRenderer::BuildEnvironmentBake()
    {
        DESERT_PROFILE_SCOPE( "Clouds: BuildEnvironmentBake" );

        CloudEnvironmentBake bake{};

        // THE SAME ZERO-COST LADDER THE TWO DISPATCHES HAVE, and it is checked before any allocation
        // rather than after: the editor builds a SceneRenderer for every asset thumbnail and every mesh
        // preview, none of them has a sky, and none of them may pay for a modelling volume here.
        if ( !m_Present || !m_Data.Enabled )
            return bake;

        if ( !BuildFieldPayload( bake.Params ) )
        {
            // WAITING IS NOT FAILING. A read still on a worker or the first modelling bake still running
            // will complete; a refused resource will not, and that layer bakes as sky alone.
            bake.InputsPending = m_NoiseWaiting || m_LayoutWaiting || m_Clipmap.IsShapeInFlight();
            return bake;
        }

        bake.InputsPending = m_Data.SkyOcclusionVolume && !m_SkyOcclusionDecided;

        // Slot A, on the same terms the two in-frame passes build it on. A hero cloud is part of the
        // field, so it lights the world through the environment for the same reason it shades the ground.
        BuildAuthoredPayload( bake.Params );
        bake.Authored = m_AuthoredPayload;

        for ( uint32_t slot = 0; slot < kCloudSpeciesSlots; ++slot )
            bake.Noise[slot] = m_NoiseVolume[slot];

        bake.Modelling     = m_Clipmap.GetImage();
        bake.FarWeather    = m_FarWeatherMap;
        bake.LayoutPattern = m_LayoutPatternTexture;
        bake.LayoutMask    = m_LayoutMaskTexture;
        bake.AuthoredAtlas = m_AuthoredAtlas;

        // THE PREVIOUS FRAME'S VOLUME, and it can be nothing else: this runs before the frame's own
        // dispatch of it. The first bake of a scene therefore marches with the profile-driven occlusion
        // the layer would fall back to anyway, and the fingerprint below carries the flag so that the
        // frame the volume appears asks for one more bake rather than leaving a permanently brighter dome.
        bake.SkyOcclusionValid  = m_SkyOcclusionValid && m_SkyOcclusionVolume != nullptr;
        bake.SkyOcclusionVolume = m_SkyOcclusionVolume;

        // WHAT THE BLOCK ABOVE MEANS, asked of the same function PackCloudParams asked. BuildFieldPayload
        // has just chosen which illuminance SunColour carries; the bake marches that block and has to
        // apply the matching transmittance, or the panorama is lit by the sun as seen from space.
        bake.PerSampleSunTransmittance =
             CloudUsesPerSampleSunTransmittance( m_Data, m_SceneRenderer->GetAtmosphere() );

        // THE AUTHORED MEDIUM CROSSES HERE, into the one consumer that is not this renderer's. Copied
        // rather than pointed at: the bake outlives this call by a submit-and-wait, and the variant is a
        // few kilobytes of text against three quarters of a second of device time.
        bake.Medium = m_MediumVariant;

        // AND ITS VALUES, which are NOT in the packed block above and never will be: they belong to a
        // schema the graph author wrote. Copied for the same reason the variant is -- the capture outlives
        // this call by its slices -- and the IMAGES are shared, exactly like the noise volumes beside them,
        // so a material edit mid-capture cannot free one a later slice samples.
        bake.MediumValues = m_MediumValues.Params;
        bake.MediumImages = m_MediumImages;

        bake.Marched = true;
        bake.Fingerprint =
             CloudEnvironmentFingerprint( bake.Params, true, bake.SkyOcclusionValid, m_ModellingShapeGeneration,
                                          m_MediumVariantHash, m_MediumValuesFingerprint );
        return bake;
    }

    namespace
    {
        // A cloud compute node's one binding block (block 0): the pipeline's shader layout, the pipeline route
        // the node's setup filled with the pipeline's setters, and the push block its exec gives. The exec opens
        // it with RDG::PassBindings( context, context.GetBindingBlock( 0 ) ) and only records.
        // @p layout is the one the renderer keeps for @p pipeline (keyed on its shader, not re-derived per frame).
        auto DeclareComputeBlock( RenderPassDeclaration& declared, const ComputePipeline* pipeline,
                                  ShaderBindingLayoutCache& layout )
        {
            return declared.Bindings( layout.Get( pipeline->GetSpecification().Shader ),
                                      Renderer::GetPipelineRouteFill( *pipeline ) );
        }
        // The same with the block's generated push struct @p Push.
        template <ShaderPush::Block Push>
        auto DeclareComputeBlock( RenderPassDeclaration& declared, const ComputePipeline* pipeline,
                                  ShaderBindingLayoutCache& layout )
        {
            auto block = DeclareComputeBlock( declared, pipeline, layout );
            block.template PushConstants<Push>();
            return block;
        }

        // An image a cached producer samples, in its key: by IDENTITY — Image::GetHash, a random 64-bit id minted
        // per image object and never reused, where the pointer is recycled the moment a hot-reloaded volume
        // (CloudNoiseService::Register makes a fresh Image3D) lands at its predecessor's address — and, for a 2D
        // image, by the device image it names now (GetResourceGeneration: a streaming swap replaces it in place).
        // Bytes rewritten in place through this renderer's uploads are counted by m_UploadEpoch instead.
        template <class ImageType>
        void KeyImage( CloudRefreshKey& key, const std::shared_ptr<ImageType>& image )
        {
            if ( !image )
            {
                key.Value( uint64_t{ 0 } );
                return;
            }
            key.Value( static_cast<uint64_t>( image->GetHash() ) );
            if constexpr ( std::is_base_of_v<Image2D, ImageType> )
                key.Value( image->GetResourceGeneration() );
        }

        // The scene depth a cloud node of the frame chain reads (the march and the reconstruction - one depth
        // for both, so the guide's scene distances agree): the caller's graph depth when it gave one (the
        // G-buffer depth of the early placement, DeclareFrameNodes), else the scene target's single-sample image.
        RenderPassDeclaration::BlockDeclaration& DeclareSceneDepth( RenderPassDeclaration::BlockDeclaration& block,
                                                                    const RDG::TextureRef            graphDepth,
                                                                    const std::shared_ptr<Image2D>& image )
        {
            if ( graphDepth.IsValid() )
                return block.Texture( VolumetricCloudShaderParameters::SceneDepthTexture, graphDepth,
                                      RDG::Access::SampledCompute, RDG::SubresourceRange::All() );
            return block.Texture( VolumetricCloudShaderParameters::SceneDepthTexture, image,
                                  RDG::Access::SampledCompute, "SceneDepth.Compute" );
        }
    } // namespace

    ComputeNodeDeclaration VolumetricCloudRenderer::SkyOcclusionNode( Common::Memory::FrameArena& arena )
    {
        ComputeNodeDeclaration occlusion( arena );
        occlusion.Name = "Clouds: SkyOcclusion";
        // SETUP: the pipeline route (the renderer's own sampled volumes and buffers) and the node's block over
        // it; the volume it writes is the block's entry.
        m_SkyOcclusionPipeline->SetStorageBuffer( kCloudSkyOcclusionParamsBinding, m_ParamsBuffer.get() );
        m_SkyOcclusionPipeline->SetStorageBuffer( kCloudSkyOcclusionAuthoredBinding, m_AuthoredBuffer.get() );
        // The same buffer the march binds, and legitimately so: this dispatch is issued inside
        // ExecuteInFrame between the march's own upload and the march itself, which is exactly the
        // window m_ParamsBuffer is already shared across.
        BindMedium( m_SkyOcclusionPipeline.get(), m_MediumParamsBuffer.get() );
        SampledMedium( SampledVolumes( DeclareComputeBlock( occlusion.Access, m_SkyOcclusionPipeline.get(),
                                                            m_SkyOcclusionLayout ) ) )
             .Storage( VolumetricCloudShaderParameters::CloudSkyOcclusionTexture, m_SkyOcclusionVolume,
                       RDG::Access::StorageWrite, "Clouds.SkyOcclusion" );
        occlusion.Record = [this, pipeline = m_SkyOcclusionPipeline]( RDG::PassContext& context,
                                                                const FrameGraphRefs& ) -> Common::BoolResultStr
        {
            DESERT_PROFILE_PASS( "Clouds: SkyOcclusion" );
            // ONE INVOCATION PER COLUMN — the altitude axis is walked inside the shader, because the whole
            // point of the pass is that a column's optical depth accumulates downward and a thread per
            // texel would have to re-integrate everything above it.
            const RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
            Common::BoolResultStr   dispatched =
                 Renderer::DispatchCompute( bindings, *pipeline,
                                            GroupCount( kCloudSkyOcclusionResolution, kMarchWorkGroupSize ),
                                            GroupCount( kCloudSkyOcclusionResolution, kMarchWorkGroupSize ), 1 );
            // A march that did not run leaves bytes no key describes: the next frame's setup marches again
            // (DeclareSkyOcclusionIfStale takes the flag; the exec writes no renderer field).
            if ( !dispatched )
                m_SkyOcclusionMarchFailed.store( true, std::memory_order_release );
            return dispatched;
        };
        return occlusion;
    }

    bool VolumetricCloudRenderer::WindIsRigid() const
    {
        return CloudWindIsRigid( !m_HeroClouds.empty(), m_MediumIsDefault );
    }

    uint64_t VolumetricCloudRenderer::FieldInputsKey( const CloudGpuPayload& payload, const bool windRigid,
                                                      const bool withHeroClouds ) const
    {
        // EVERYTHING THE TWO PRODUCERS SAMPLE, by value where it is a value and by identity plus write count where
        // it is an image: SampledVolumes and SampledMedium name the images, BindMedium the medium's values, the
        // two uploads the blocks. An image whose texels change in place either goes through m_PendingUploads
        // (counted by m_UploadEpoch, a batch still pending included) or is the clipmap (its WriteGeneration).
        CloudRefreshKey key;
        key.Value( CloudFieldPayloadForKey( payload, m_MediumIsDefault, windRigid ) );
        key.Value( withHeroClouds );
        if ( withHeroClouds )
        {
            key.Bytes( &m_AuthoredPayload, sizeof( m_AuthoredPayload ) );
            KeyImage( key, m_AuthoredAtlas );
        }
        key.Value( m_MediumVariantHash );
        if ( !m_MediumValues.Params.empty() )
            key.Bytes( m_MediumValues.Params.data(), m_MediumValues.Params.size() * sizeof( glm::vec4 ) );
        for ( const std::shared_ptr<Image2D>& image : m_MediumImages )
            KeyImage( key, image );
        for ( const std::shared_ptr<Image3D>& volume : m_NoiseVolume )
            KeyImage( key, volume );
        KeyImage( key, m_Clipmap.GetImage() );
        key.Value( m_Clipmap.WriteGeneration() );
        key.Value( m_ModellingShapeGeneration );
        KeyImage( key, m_FarWeatherMap );
        KeyImage( key, m_LayoutPatternTexture );
        KeyImage( key, m_LayoutMaskTexture );
        key.Value( m_UploadEpoch + ( m_PendingUploads.empty() ? 0u : 1u ) );
        return key.Get();
    }

    void VolumetricCloudRenderer::DeclareSkyOcclusionIfStale( ComputeNodeList&            nodes,
                                                              Common::Memory::FrameArena& arena,
                                                              const CloudGpuPayload&      payload )
    {
        // THE VOLUME IS A PURE FUNCTION OF THE FIELD, and in the frame it is addressed in (wind-shifted, by
        // producer and consumer alike) the wind is not one of its inputs while the field is rigid in it. It used
        // to be re-marched every frame — 128 x 128 columns x 64 field samples, ~41 ms of a FIELD_Barn frame on
        // MoltenVK — for the same bytes. Now only when what it marches moved
        // (Graphic/Clouds/CloudAmortizedRefresh.hpp).
        CloudRefreshKey key;
        key.Value( FieldInputsKey( payload, WindIsRigid(), /*withHeroClouds=*/true ) );
        KeyImage( key, m_SkyOcclusionVolume );
        const uint64_t inputs = key.Get();

        m_SkyOcclusionPendingKey.reset();
        // The previous frame's march that did not run (its exec set the flag after the graph joined).
        if ( m_SkyOcclusionMarchFailed.exchange( false, std::memory_order_acq_rel ) )
            m_SkyOcclusionBuilt = false;
        if ( m_SkyOcclusionBuilt && m_SkyOcclusionBuiltKey == inputs )
            return;
        nodes.push_back( SkyOcclusionNode( arena ) );
        m_SkyOcclusionPendingKey = inputs;
    }

    void VolumetricCloudRenderer::NoteSkyOcclusionAccepted( const bool accepted )
    {
        // A refused node never ran: the volume still holds the bytes of the key it was last marched from.
        const std::optional<uint64_t> pending = std::exchange( m_SkyOcclusionPendingKey, std::nullopt );
        if ( !pending || !accepted )
            return;
        m_SkyOcclusionBuilt    = true;
        m_SkyOcclusionBuiltKey = *pending;
    }

    ComputeNodeList VolumetricCloudRenderer::DeclareSkyOcclusionNodes( Common::Memory::FrameArena& arena )
    {
        ComputeNodeList nodes = MakeComputeNodeList( arena );
        m_SkyOcclusionValid = false;

        if ( !m_SkyOcclusionPipeline || !m_ParamsBuffer || !m_Present || !m_Data.Enabled )
            return nodes;
        if ( !m_SceneRenderer->GetAtmosphere().Valid )
            return nodes;

        // The same field payload and the same two uploads DeclareFrameNodes makes ahead of the volume: a frame
        // runs one of the two declarations, never both, so the buffer slot is this frame's either way.
        CloudGpuPayload payload{};
        if ( !BuildFieldPayload( payload ) )
            return nodes;
        m_SkyOcclusionDecided = true;
        const auto params     = m_ParamsBuffer->SetData( &payload, static_cast<uint32_t>( sizeof( payload ) ) );
        BuildAuthoredPayload( payload );
        const auto authored =
             m_AuthoredBuffer->SetData( &m_AuthoredPayload, static_cast<uint32_t>( sizeof( m_AuthoredPayload ) ) );
        if ( !params.IsSuccess() || !authored.IsSuccess() )
        {
            LOG_ERROR( "[Clouds] the sky-occlusion volume is not rebuilt this frame; its parameters were not "
                       "uploaded. field: {} | authored: {}",
                       params.IsSuccess() ? "ok" : params.GetError(),
                       authored.IsSuccess() ? "ok" : authored.GetError() );
            return nodes;
        }

        if ( m_Data.SkyOcclusionVolume && EnsureSkyOcclusionVolume() )
        {
            DeclareSkyOcclusionIfStale( nodes, arena, payload );
            m_SkyOcclusionValid = true;
        }
        return nodes;
    }

    void VolumetricCloudRenderer::SettleSkyOcclusionNodes( const bool accepted )
    {
        NoteSkyOcclusionAccepted( accepted );
        if ( !accepted )
            m_SkyOcclusionValid = false;
    }

    ComputeNodeList VolumetricCloudRenderer::DeclareShadowMapNodes( Common::Memory::FrameArena& arena )
    {
        ComputeNodeList nodes = MakeComputeNodeList( arena );
        // Cleared FIRST and set only at the end, so every early return below leaves consumers with "no
        // cloud shadow this frame" rather than with the projection of a frame the sun has since left.
        m_ShadowMapValid   = false;
        m_ShadowMapPending = false;
        m_ShadowMap        = nullptr;

        // THE PREVIOUS FRAME'S OUTCOME, taken before anything reads the refresh state: a shadow march whose
        // dispatch did not run (its exec set the flag on a worker; the graph has joined since) left bytes no key
        // describes, so both copies are re-marched whole and the hero patch with them.
        if ( m_ShadowMarchFailed.exchange( false, std::memory_order_acq_rel ) )
        {
            m_ShadowRefresh       = {};
            m_ShadowHeroBuilt     = false;
            m_ShadowHeroFrontRect = {};
        }

        if ( !m_ShadowMapPipeline || !m_ShadowParamsBuffer )
            return nodes;

        // THE ZERO-COST LADDER, and it is the march's own: a scene with no cloud component or with the
        // clouds off dispatches nothing and — because the transient is declared below this line and not
        // above it — the graph places no memory for it either. The editor builds a SceneRenderer for every
        // asset thumbnail and every mesh preview, and none of them has a sky.
        //
        // NOT GATED ON CASTING ANY MORE (GPU-CLOUD-MARCH). The map is also the far half of the clouds' OWN
        // shadow ray (CloudSelfShadowOpticalDepth in Programs/Clouds/CloudRaymarch.shader), so a layer that
        // casts nothing on the ground still needs it to light itself. Whether the GROUND reads it stays
        // GetShadowStrength()'s answer, carried to every receiver as CloudShadowInput::Strength: zero there
        // and CloudShadowInput::IsLive() is false, so no receiver fetches.
        if ( !m_Present || !m_Data.Enabled )
            return nodes;

        const AtmosphereEnv& atmosphere = m_SceneRenderer->GetAtmosphere();
        if ( !atmosphere.Valid )
            return nodes;

        const auto* camera = m_SceneRenderer->GetMainCamera();
        if ( !camera )
            return nodes;

        // THE TIER'S THREE NUMBERS, DERIVED FROM ONE SCALE. Resolution, extent and snap move together so
        // that the texel — and therefore the relation against the chord the view march can find, which
        // Desert/Tests/Engine/CloudShadow asserts for every tier — does not move at all. What the cheaper
        // tier buys is a smaller square of world, not a coarser one.
        const CloudQualityScale& quality    = m_Quality;
        const uint32_t          resolution = CloudShadowResolutionForScale( quality.ShadowMapScale );
        const float             extentKm   = CloudShadowExtentKmForScale( quality.ShadowMapScale );
        const float             snapKm     = CloudShadowSnapKmForScale( quality.ShadowMapScale );

        CloudGpuPayload payload{};
        if ( !BuildFieldPayload( payload ) )
            return nodes;
        // Slot A, for the shadow map as well as for the eye: a hero cloud shades the ground under it because it IS
        // the cloud field. Built before the key, which hashes it.
        BuildAuthoredPayload( payload );

        // TWO PERSISTENT COPIES AT THE TIER'S SIZE (Graphic/Clouds/CloudAmortizedRefresh.hpp), replaced together
        // when the tier changes it; announced then.
        if ( m_ShadowMapImageResolution != resolution || !m_ShadowMapImages[0] || !m_ShadowMapImages[1] )
        {
            m_ShadowRefresh            = {};
            m_ShadowMapImageResolution = 0;
            for ( uint32_t copy = 0; copy < 2u; ++copy )
            {
                const Core::Formats::Image2DSpecification spec{
                     .Tag        = copy == 0u ? "CloudShadowMapA" : "CloudShadowMapB",
                     .Width      = resolution,
                     .Height     = resolution,
                     .Format     = Core::Formats::ImageFormat::RGBA32F,
                     .Usage      = Core::Formats::Image2DUsage::Image2D,
                     .Properties = Core::Formats::Storage | Core::Formats::Sample,
                };
                m_ShadowMapImages[copy] = Image2D::Create( spec );
                if ( !m_ShadowMapImages[copy] )
                {
                    LOG_ERROR( "[Clouds] the {}x{} RGBA32F cloud shadow map could not be created; the world is "
                               "lit without cloud shadow.",
                               resolution, resolution );
                    m_ShadowMapImages = {};
                    return nodes;
                }
            }
            m_ShadowMapImageResolution = resolution;
            m_ShadowMapScaleInUse      = quality.ShadowMapScale;
            LOG_INFO(
                 "[Clouds] Cloud shadow map {}x{} RGBA32F, two copies ({:.2f} MiB each) — {:.0f} km across the "
                 "world, {:.1f} m per texel, snapped to a {:.0f} km grid, quality scale {:.2f}; re-marched "
                 "only when its inputs move, in {} bands while only the wind does.",
                 resolution, resolution,
                 BytesToMiB( Core::Formats::CalculateImageSize( resolution, resolution,
                                                                Core::Formats::ImageFormat::RGBA32F ) ),
                 2.0f * extentKm, 2.0f * extentKm * 1000.0f / static_cast<float>( resolution ), snapKm,
                 quality.ShadowMapScale, kCloudShadowRefreshBands );
        }

        // THE PLANET RADIUS IS TAKEN FROM THE PACKED BLOCK, not from the component, because the packer is
        // where it is floored — and a map centred on a different sphere than the one the march intersects
        // is a shadow displaced by the curvature.
        const CloudShadowMapView marchedView =
             CloudBuildShadowMapView( camera->GetPosition(), atmosphere.SunDirection, payload.Layer.x, extentKm,
                                      snapKm, static_cast<float>( resolution ) );

        ShaderPush::CloudShadowMap push{};
        push.CloudShadowMapToWorld = marchedView.MapToWorld;
        push.CloudShadowTrace      = glm::vec4( marchedView.LightDirection, marchedView.SampleCount );
        // The far plane the producer encodes its depths against, taken from the projection it is handed
        // rather than compiled from a constant — see ShaderPush::CloudShadowMap. y: the first row marched.
        push.CloudShadowDepth = glm::vec4( marchedView.FarDepthKm, 0.0f, 0.0f, 0.0f );

        // WHAT THIS FRAME MARCHES. The map is a pure function of the field, the medium, the sun and the snapped
        // anchor (the push constant): keyed on those and re-marched whole only when they move; while only the wind
        // does, the front is read translated by the wind delta and the back is re-marched in bands at a frozen
        // wind (CloudPlanShadowRefresh). Before this all 512 x 512 rays were re-marched every frame (~55 ms of a
        // FIELD_Barn frame on MoltenVK) for the same bytes.
        //
        // THE TWO COPIES HOLD THE WIND-RIGID FIELD ALONE, without slot A: a hero cloud stands in the world, not in
        // the wind, and is re-marched on top of the front below (CloudShadowHeroRect), so it neither enters their
        // key nor takes the band refresh away. Only an authored medium does (CloudAmortizedRefresh.hpp).
        const bool      windRigid = m_MediumIsDefault;
        const glm::vec3 windKm( payload.Wind.x, payload.Wind.y, payload.Wind.z );
        CloudRefreshKey key;
        key.Value( FieldInputsKey( payload, windRigid, /*withHeroClouds=*/false ) );
        key.Value( push ); // Wind and the band's origin unwritten yet: they are what the plan decides
        key.Value( resolution );
        m_ShadowRefreshKey        = key.Get();
        m_ShadowRefreshResolution = resolution;
        // The front is carried by the wind delta at most one texel of the map (CloudPlanShadowRefresh).
        const float texelKm = 2.0f * extentKm / static_cast<float>( resolution );
        m_ShadowRefreshPlan =
             CloudPlanShadowRefresh( m_ShadowRefresh, m_ShadowRefreshKey, windKm, windRigid, resolution, texelKm );
        const CloudShadowRefreshPlan plan = m_ShadowRefreshPlan;

        // The front the lit passes read, and the wind it was marched at: a Full plan rewrites it at this wind.
        const uint32_t  front = m_ShadowRefresh.Front;
        const glm::vec3 frontWindKm =
             plan.Kind == CloudShadowRefreshKind::Full ? windKm : m_ShadowRefresh.FrontWindKm;
        m_ShadowMap        = m_ShadowMapImages[front];
        m_ShadowMapView    = CloudShadowReprojectedView( marchedView, frontWindKm, windKm, kCloudWorldUnitsPerKm );
        m_ShadowMapPending = true;

        // THE HERO CLOUDS' PART: every texel whose ray can meet a hero cloud's box, re-marched whole — slot A, the
        // current wind — into the front through the view the consumer reads it with (m_ShadowMapView), so those
        // texels hold exactly the full march and every other texel the rigid field, which is the full march where
        // no ray meets slot A. The rectangle the front's content already carries a patch in is re-marched with it:
        // a hero cloud that moved or was removed must not leave its old shadow behind. A Full plan rewrites the
        // whole front without slot A, so only this frame's rectangle needs it then.
        const float                bottomRadiusKm = payload.Layer.x + std::max( payload.Layer.y, 0.0f );
        const CloudShadowTexelRect heroRect =
             CloudShadowHeroRect( m_AuthoredPayload, m_ShadowMapView.WorldToMap, payload.Layer.x, bottomRadiusKm,
                                  resolution, kCloudWorldUnitsPerKm );
        CloudShadowTexelRect patchRect = heroRect;
        if ( plan.Kind != CloudShadowRefreshKind::Full && !m_ShadowHeroFrontRect.Empty() )
        {
            if ( patchRect.Empty() )
                patchRect = m_ShadowHeroFrontRect;
            else
            {
                const uint32_t x0 = std::min( patchRect.X, m_ShadowHeroFrontRect.X );
                const uint32_t y0 = std::min( patchRect.Y, m_ShadowHeroFrontRect.Y );
                const uint32_t x1 = std::max( patchRect.X + patchRect.Width,
                                              m_ShadowHeroFrontRect.X + m_ShadowHeroFrontRect.Width );
                const uint32_t y1 = std::max( patchRect.Y + patchRect.Height,
                                              m_ShadowHeroFrontRect.Y + m_ShadowHeroFrontRect.Height );
                patchRect         = CloudShadowTexelRect{ x0, y0, x1 - x0, y1 - y0 };
            }
        }
        CloudRefreshKey heroKey;
        heroKey.Value( m_ShadowRefreshKey );
        heroKey.Value( FieldInputsKey( payload, /*windRigid=*/false, /*withHeroClouds=*/true ) );
        heroKey.Value( front );
        heroKey.Value( frontWindKm );
        heroKey.Value( m_ShadowMapView.MapToWorld );
        heroKey.Value( patchRect );
        // Nothing to patch when no ray meets slot A and the front carries no earlier patch; nothing to re-patch
        // when the front was not rewritten and the patch it carries was marched from the same inputs (no wind).
        m_ShadowHeroPlanned =
             !patchRect.Empty() && ( plan.Kind == CloudShadowRefreshKind::Full || !m_ShadowHeroBuilt ||
                                     m_ShadowHeroBuiltKey != heroKey.Get() );
        m_ShadowHeroPendingRect = heroRect;
        m_ShadowHeroPendingKey  = heroKey.Get();
        const bool marchRigid   = plan.Kind != CloudShadowRefreshKind::Reuse;
        if ( !marchRigid && !m_ShadowHeroPlanned )
            return nodes;

        // BUILD TIME: the nodes exist only when these uploads land, and they fill this frame's slot of the buffers
        // before the graph executes. The field block as it stands; the wind each dispatch marches at is its own
        // push constant (a band of the back copy is marched at the wind its first band was).
        const auto shadowParams =
             m_ShadowParamsBuffer->SetData( &payload, static_cast<uint32_t>( sizeof( payload ) ) );
        const auto shadowAuthored = m_ShadowAuthoredBuffer->SetData(
             &m_AuthoredPayload, static_cast<uint32_t>( sizeof( m_AuthoredPayload ) ) );

        // NO BLOCK, NO DISPATCH, AND NO MAP: a march against the PREVIOUS frame's parameters would disagree with
        // the projection computed from the payload in hand (the "seam at 30 km" this subsystem paid for once).
        if ( !shadowParams.IsSuccess() || !shadowAuthored.IsSuccess() )
        {
            LOG_ERROR( "[Clouds] the shadow map is not rendered this frame; its parameters were not "
                       "uploaded. field: {} | authored: {}",
                       shadowParams.IsSuccess() ? "ok" : shadowParams.GetError(),
                       shadowAuthored.IsSuccess() ? "ok" : shadowAuthored.GetError() );
            m_ShadowMapPending  = false;
            m_ShadowHeroPlanned = false;
            m_ShadowMap         = nullptr;
            return nodes;
        }

        // One pipeline route for both nodes: the same three buffers at the same bytes; what differs is the push
        // constant each Record carries.
        m_ShadowMapPipeline->SetStorageBuffer( kCloudShadowParamsBinding, m_ShadowParamsBuffer.get() );
        m_ShadowMapPipeline->SetStorageBuffer( kCloudShadowAuthoredBinding, m_ShadowAuthoredBuffer.get() );
        BindMedium( m_ShadowMapPipeline.get(), m_ShadowMediumParamsBuffer.get() );
        // @p passName a string literal: the profiler's GPU sink reads it a frame or two later.
        const auto declare = [this]( ComputeNodeDeclaration& node, const char* passName,
                                     const std::shared_ptr<Image>& target, const char* label,
                                     const ShaderPush::CloudShadowMap& nodePush, uint32_t columns, uint32_t rows )
        {
            node.Name = passName;
            SampledMedium(
                 SampledVolumes( DeclareComputeBlock<ShaderPush::CloudShadowMap>( node.Access, m_ShadowMapPipeline.get(),
                                                                                 m_ShadowMapLayout ) ) )
                 .Storage( VolumetricCloudShaderParameters::CloudShadowMapTexture, target,
                           RDG::Access::StorageWrite, label );
            node.Record = [this, pipeline = m_ShadowMapPipeline, passName, nodePush, columns,
                           rows]( RDG::PassContext& context, const FrameGraphRefs& ) -> Common::BoolResultStr
            {
                DESERT_PROFILE_PASS_DYNAMIC( passName );
                RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                bindings.PushConstants( nodePush );
                Common::BoolResultStr dispatched = Renderer::DispatchCompute(
                     bindings, *pipeline, GroupCount( columns, kMarchWorkGroupSize ),
                     GroupCount( rows, kMarchWorkGroupSize ), 1 );
                // A march that did not run leaves bytes no key describes: both copies are re-marched next frame.
                // Only the outcome is written here; DeclareShadowMapNodes drops the state in the next setup.
                if ( !dispatched )
                    m_ShadowMarchFailed.store( true, std::memory_order_release );
                return dispatched;
            };
        };

        // The rigid field: the whole front, or a band of the back, without slot A, at the plan's wind.
        if ( marchRigid )
        {
            ShaderPush::CloudShadowMap rigid = push;
            rigid.CloudShadowDepth.y         = static_cast<float>( plan.RowBegin );
            rigid.CloudShadowWind            = glm::vec4( plan.WindKm, 0.0f );
            ComputeNodeDeclaration shadow( arena );
            // m_ShadowMapImage: the copy the plan writes, which the lit passes sample as a scene view input
            // (SceneViewInputsOf) once it is the front.
            const std::shared_ptr<Image> m_ShadowMapImage = m_ShadowMapImages[plan.Target];
            declare( shadow, "Clouds: ShadowMap", m_ShadowMapImage,
                     plan.Target == front ? "Clouds.ShadowMap" : "Clouds.ShadowMapRefresh", rigid, resolution,
                     plan.RowCount );
            nodes.push_back( std::move( shadow ) );
        }

        // The hero clouds' rectangle of the front, after the rigid march wrote it (the graph orders the two writes
        // of the one image): slot A, the current wind, the consumer's view. Its own pass name, so the per-pass
        // table shows what the hero clouds cost apart from the field.
        if ( m_ShadowHeroPlanned )
        {
            ShaderPush::CloudShadowMap hero = push;
            hero.CloudShadowMapToWorld      = m_ShadowMapView.MapToWorld;
            hero.CloudShadowDepth.y         = static_cast<float>( patchRect.Y );
            hero.CloudShadowDepth.z         = static_cast<float>( patchRect.X );
            hero.CloudShadowWind            = glm::vec4( windKm, 1.0f );
            ComputeNodeDeclaration patch( arena );
            declare( patch, "Clouds: ShadowMapHero", m_ShadowMapImages[front], "Clouds.ShadowMap", hero,
                     patchRect.Width, patchRect.Height );
            nodes.push_back( std::move( patch ) );
        }
        return nodes;
    }

    void VolumetricCloudRenderer::SettleShadowMapNodes( bool accepted )
    {
        // BUILD TIME: the lit passes declared after this read HasShadowMap() to decide whether they import the
        // map. A refused node never ran, so the copies still hold what the state says; only an accepted one
        // advances it.
        m_ShadowMapValid = m_ShadowMapPending && accepted;
        if ( m_ShadowMapValid )
        {
            const uint32_t frontBefore = m_ShadowRefresh.Front;
            // The front's texels are new when this frame re-marched it whole or patched the hero rectangle into
            // it; a band into the back counts once the back is swapped in (below).
            if ( m_ShadowHeroPlanned || m_ShadowRefreshPlan.Kind == CloudShadowRefreshKind::Full )
                ++m_ShadowMapContentGeneration;
            if ( m_ShadowHeroPlanned )
            {
                // The front now carries this frame's slot-A march over the hero rectangle, and nothing of slot A
                // outside it (the earlier rectangle was re-marched with it).
                m_ShadowHeroBuilt     = true;
                m_ShadowHeroBuiltKey  = m_ShadowHeroPendingKey;
                m_ShadowHeroFrontRect = m_ShadowHeroPendingRect;
            }
            else if ( m_ShadowRefreshPlan.Kind == CloudShadowRefreshKind::Full )
            {
                m_ShadowHeroBuilt     = false; // rewritten without slot A, and no hero cloud to patch in
                m_ShadowHeroFrontRect = {};
            }
            CloudCommitShadowRefresh( m_ShadowRefresh, m_ShadowRefreshPlan, m_ShadowRefreshKey,
                                      m_ShadowRefreshResolution );
            // A completed back became the front: it was marched without slot A and carries no patch yet.
            if ( m_ShadowRefresh.Front != frontBefore )
            {
                ++m_ShadowMapContentGeneration;
                m_ShadowHeroBuilt     = false;
                m_ShadowHeroFrontRect = {};
            }
        }
        m_ShadowHeroPlanned = false;
        m_ShadowMapPending  = false;
        if ( !m_ShadowMapValid )
            m_ShadowMap = nullptr;
    }

    void VolumetricCloudRenderer::SetCloudSettings( bool present, const ECS::VolumetricCloudData& data,
                                                    const glm::vec3& windOffset, const glm::vec3& windDirection,
                                                    const CloudQualityScale&              quality,
                                                    bool                                  footprintSteps,
                                                    int32_t lightLocalSampleCeiling,
                                                    const std::vector<HeroCloudInstance>& heroClouds )
    {
        m_Present    = present;
        m_Data       = data;
        m_WindOffset    = windOffset;
        m_WindDirection = windDirection;
        m_Quality    = quality;
        m_FootprintSteps = footprintSteps;
        m_LightLocalSampleCeiling = lightLocalSampleCeiling;

        // RE-ARM THE WARNINGS WHEN THE ARRANGEMENT CHANGES. A latch that is never released says a thing
        // once and then lies for the rest of the session: an artist who moves a body back inside the
        // layer and out again would hear nothing the second time. Comparing the count is the cheap half
        // of "the arrangement changed" and it is the half that matters — adding or removing a hero cloud
        // is what re-opens both questions.
        if ( heroClouds.size() != m_HeroClouds.size() )
        {
            m_AuthoredFitWarned = false;
            m_AuthoredCrowdWarned = false;
        }

        m_HeroClouds = heroClouds;

        ResolveMaterial();
    }

    void VolumetricCloudRenderer::ResolveMaterial()
    {
        // THE LOOK IS RESOLVED HERE, ONCE PER FRAME, AND NOWHERE ELSE (O1, D-35). The march schema —
        // CloudRaymarch's own Properties block — supplies every default, the `.demat` chain overwrites by
        // name, and everything downstream (the packer, the bake decision, the species resolve) reads the
        // one m_Material this fills. Resolving per frame is what the terrain does for the same reason:
        // an artist dragging a slider in the Material Editor must see the sky move the same frame, and
        // the whole resolve is two vector copies plus a name map.
        const Core::Formats::ShaderProgramMeta* schema = nullptr;
        if ( const auto shaderService = Runtime::ResourceRegistry::GetShaderService() )
        {
            if ( const auto marchShader = shaderService->GetByName( kMarchShaderName ) )
                schema = &marchShader->GetProgramMeta();
        }
        // A missing march shader is already a loud failure in CreatePipelines — nothing marches at all —
        // so no second message here; BuildCloudMaterialValues degrades to its pinned mirror of the schema.

        MaterialOverrides overrides;
        if ( static_cast<uint64_t>( m_Data.Material ) != 0 )
        {
            auto* materialService = Runtime::ResourceRegistry::GetMaterialService();
            if ( !materialService || !materialService->ResolveOverrides( m_Data.Material, overrides ) )
            {
                // Not a silent default: a handle that resolves to nothing is a material the scene names
                // and the asset database does not have — the sky then renders the schema defaults, which
                // LOOKS like an unauthored layer rather than a broken one. Said once per handle; this
                // runs every frame.
                const uint64_t raw = static_cast<uint64_t>( m_Data.Material );
                if ( m_WarnedMissingMaterials.insert( raw ).second )
                {
                    LOG_WARN( "[Clouds] material handle {} does not resolve to a registered material — "
                              "the layer renders with the CloudRaymarch schema defaults.",
                              raw );
                }
            }
            else if ( schema && !schema->Params.empty() )
            {
                // A NAME THE SHADER DOES NOT DECLARE IS DROPPED, AND UNTIL NOW SILENTLY. The surface path
                // has warned about this since it was written (MaterialService's ApplySurfaceAsset); the
                // cloud path never did, because BuildCloudMaterialValues skips an unknown key by design —
                // a `.demat` may be a shader revision ahead of this binary. That is right for a VALUE and
                // wrong for an ASSET reference: a dropped number falls back to a default that still looks
                // authored, but a dropped layout is a painting that stops applying with nothing anywhere
                // to say so. O-4 renamed `CloudLayout` to `LayoutPattern` and `LayoutMask`, and this is
                // what makes a material nobody ran the migrator over report itself instead of rendering a
                // sky with the painting quietly missing.
                //
                // Once per material handle, on the same latch as the miss above: this runs every frame.
                const uint64_t raw = static_cast<uint64_t>( m_Data.Material );
                for ( const auto& texture : overrides.Textures )
                {
                    // A MEDIUM'S IMAGE IS NOT AN UNKNOWN SLOT, and without this line every medium that
                    // declared one would report itself as a material somebody forgot to migrate. The two
                    // schemas share this map and are told apart by the prefix, which is the whole reason
                    // the prefix exists — see Core::kCloudMediumOverridePrefix.
                    if ( Core::IsCloudMediumOverrideKey( texture.first ) )
                        continue;

                    const bool declared = std::any_of( schema->Params.begin(), schema->Params.end(),
                                                       [&texture]( const Core::Formats::ShaderParam& p )
                                                       { return p.Name == texture.first; } );
                    if ( declared )
                        continue;

                    if ( m_WarnedUnknownSlots.insert( raw ).second )
                        LOG_WARN( "[Clouds] material handle {} carries a value for '{}', which the cloud "
                                  "shader does not declare, so it is ignored. The slot was renamed or "
                                  "removed since this material was authored — run Tools/SceneMigrator over "
                                  "the .demat to bring it forward.",
                                  raw, texture.first );
                }
            }
        }

        // THE LAYER'S DYNAMIC PARAMETERS LAST (UE's material instance dynamic on the cloud material): what the
        // world sets at runtime — the weather's Coverage (Core::WeatherState) — by the SAME names the `.demat`
        // authors, through the same BuildCloudMaterialValues, so there is no second coverage path; last write
        // wins.
        for ( const auto& param : m_Data.DynamicParams )
            overrides.Params.push_back( param );
        m_Material = BuildCloudMaterialValues( schema, overrides );

        // AND THE ONE VALUE OF THE MATERIAL THAT IS NOT A NUMBER: the authored medium, which is a body of
        // code and therefore reaches the frame through the shader compiler rather than through the packed
        // parameter block. Costs one integer comparison per frame in the shipped case.
        const bool mediumSetCurrent = ResolveMedium();

        // AND THE MEDIUM'S OWN VALUES, out of the SAME overrides — after ResolveMedium, so a frame in which
        // the new set was adopted resolves the values of the medium it was built for. While a changed medium
        // compiles in the background the PREVIOUS set draws, and it keeps the values, images and sampler names
        // it was built for: the new medium's schema bound to the old programs would name samplers they do not
        // declare.
        if ( mediumSetCurrent )
            ResolveMediumValues( overrides );
    }

    namespace
    {
        /// The DefaultTexture of the @p slot-th IMAGE property of @p schema. Counted over the schema in
        /// its own order because that order IS the binding layout — the same walk BuildCloudMediumValues
        /// makes, so slot i here and Textures[i] there are the same property.
        Core::Formats::DefaultTextureKind
        DefaultTextureOfSlot( const std::vector<Core::Formats::ShaderParam>& schema, std::size_t slot )
        {
            std::size_t seen = 0;
            for ( const Core::Formats::ShaderParam& p : schema )
            {
                if ( !p.IsTexture )
                    continue;
                if ( seen++ == slot )
                    return p.DefaultTexture;
            }
            return Core::Formats::DefaultTextureKind::White;
        }
    } // namespace

    void VolumetricCloudRenderer::ResolveMediumValues( const MaterialOverrides& overrides )
    {
        // Co-owned: a hot reload of the medium may replace the service's entry while this worker reads it.
        std::shared_ptr<const std::vector<Core::Formats::ShaderParam>> schema;
        if ( !m_Material.Medium.IsNull() )
        {
            if ( const auto shaderService = Runtime::ResourceRegistry::GetShaderService() )
                schema = shaderService->MediumSchemaOf( m_Material.Medium );
            // A null schema is not said here: MediumSourceOf was asked about the same handle a moment ago
            // in ResolveMedium and latches the one message for it. Two lines for one mistake is how a log
            // stops being read.
        }

        m_MediumValues            = schema ? BuildCloudMediumValues( *schema, overrides ) : CloudMediumValues{};
        m_MediumValuesFingerprint = CloudMediumValuesFingerprint( m_MediumValues );

        // THE IMAGES, RESOLVED EVERY FRAME AND BORROWED, one entry per DECLARED slot and NEVER NULL. The
        // count is what all four consumers bind, and a short vector would leave a declared sampler
        // unwritten — which invalidates the descriptor set and costs the whole dispatch, in silence.
        //
        // AN UNASSIGNED SLOT GETS THE SCHEMA'S OWN DEFAULT TEXTURE, not "some fallback". White is the
        // multiplicative identity and is what a Texture2D property declares unless its author said
        // otherwise, so a medium whose image the artist has not chosen yet draws the sky it drew before
        // the slot existed. A generic backend fallback would be a different colour by accident.
        m_MediumImages.assign( m_MediumValues.Textures.size(), nullptr );
        m_MediumTextureNames.clear();
        if ( schema != nullptr )
        {
            for ( const Core::Formats::ShaderParam& p : *schema )
            {
                if ( p.IsTexture )
                    m_MediumTextureNames.push_back( p.Name );
            }
        }

        auto* textures = Runtime::ResourceRegistry::GetTextureService();
        auto* images   = Runtime::GetImageService();
        for ( std::size_t slot = 0; slot < m_MediumValues.Textures.size(); ++slot )
        {
            const Assets::AssetHandle handle = m_MediumValues.Textures[slot];
            if ( !handle.IsNull() && textures && images )
            {
                auto* texture = textures->Get( handle );
                if ( auto image = texture != nullptr ? std::static_pointer_cast<Image2D>(
                                                            images->Share( texture->GetImageHandle() ) )
                                                     : nullptr )
                {
                    m_MediumImages[slot] = image;
                    continue;
                }

                // NAMED, ONCE PER HANDLE. The slot still gets the declared default below — a medium must
                // keep drawing — but "the artist assigned a texture that is not there" and "the artist
                // assigned nothing" are the same picture, and this is the only place they differ.
                if ( m_WarnedMediumImages.insert( static_cast<uint64_t>( handle ) ).second )
                    LOG_ERROR( "[Clouds] the authored medium's image slot {} names texture {}, which does "
                               "not resolve to an image. That slot reads the schema's default texture in "
                               "all four programs until it does.",
                               slot, static_cast<uint64_t>( handle ) );
            }

            const Core::Formats::DefaultTextureKind kind = schema && slot < schema->size()
                                                                ? DefaultTextureOfSlot( *schema, slot )
                                                                : Core::Formats::DefaultTextureKind::White;
            m_MediumImages[slot]                         = DefaultTextures::Get().Share( kind );
        }
    }

    void VolumetricCloudRenderer::BindMedium( ComputePipeline*                pipeline,
                                              ShaderResources::StorageBuffer* buffer ) const
    {
        if ( !pipeline )
            return;

        // NOTHING IS BOUND FOR A MEDIUM THAT DECLARES NOTHING, and that is not an optimisation. The emitter
        // only declares a block for properties the five functions actually READ, so a medium with none
        // declares none — and this backend writes a descriptor for every binding a caller names, whether
        // the shader's layout has it or not. Binding into a layout that does not declare the slot is a
        // validation error, not a no-op.
        if ( !m_MediumValues.Params.empty() && buffer )
        {
            const auto uploaded =
                 buffer->SetData( m_MediumValues.Params.data(),
                                  static_cast<uint32_t>( m_MediumValues.Params.size() * sizeof( glm::vec4 ) ) );
            if ( !uploaded )
            {
                LOG_ERROR( "[Clouds] the authored medium's {} value(s) were not uploaded: {}. This "
                           "dispatch reads whatever the previous frame left in that buffer.",
                           m_MediumValues.Params.size(), uploaded.GetError() );
            }
            pipeline->SetStorageBuffer( Core::kCloudMediumParamsBinding, buffer );
        }
    }

    RenderPassDeclaration::BlockDeclaration
    VolumetricCloudRenderer::SampledMedium( RenderPassDeclaration::BlockDeclaration block ) const
    {
        // ResolveMediumValues leaves no null here — an unassigned slot already carries the schema's own
        // default image. The fallback is for the one case it cannot cover, a default-texture service that has
        // not come up. Each image is a separate texture read through the generated medium's one shared state,
        // CloudMediumSampler (ShaderGraph's Volume-domain emitter), with the global texture filter, REPEAT.
        const std::shared_ptr<Image> fallback =
             FallbackTextures::Get().GetFallbackTexture2D( Core::Formats::ImageFormat::RGBA32F );
        const std::size_t named = std::min( m_MediumImages.size(), m_MediumTextureNames.size() );
        for ( std::size_t slot = 0; slot < named; ++slot )
        {
            // The medium's slots are the cloud material's own texture properties (its schema, read above), so the
            // name is the asset's, not an engine spelling.
            block.Texture( RDG::TextureParameter( m_MediumTextureNames[slot] ),
                           m_MediumImages[slot] ? std::shared_ptr<Image>( m_MediumImages[slot] ) : fallback,
                           RDG::Access::SampledCompute, std::format( "Clouds.Medium{}", slot ) )
                 .Sampler( VolumetricCloudShaderParameters::CloudMediumSampler, GlobalTextureFilterSampler() );
        }
        return block;
    }

    void VolumetricCloudRenderer::BuildAuthoredPayload( const CloudGpuPayload& payload )
    {
        m_AuthoredPayload = CloudAuthoredPayload{};
        m_AuthoredAtlas.reset();

        if ( m_HeroClouds.empty() )
            return;

        auto* service = Runtime::ResourceRegistry::GetCloudModellingService();

        // WHICH BODIES THIS FRAME NEEDS, before a single instance is packed. The atlas has to exist before
        // an instance can say where in it to look, and TWO ENTITIES NAMING ONE `.dcmv` SHARE A SLAB —
        // which is what makes a scene of forty copies of one sculpted body cost 4.00 MiB and not 160.
        std::vector<Assets::AssetHandle> bodies;
        bodies.reserve( kCloudModellingAtlasMaxSlabs );

        for ( const HeroCloudInstance& hero : m_HeroClouds )
        {
            const auto body = service->RequireBody( hero.Data.Volume );

            // A BODY STILL BEING READ STOPS THE WHOLE ATLAS, not just its own slab. Building an atlas
            // without it would upload up to twelve megabytes and then have to upload them again on the
            // frame the body landed — and in between the scene would show some of its hero clouds and not
            // others, which looks like a scene with missing content rather than a scene still loading.
            if ( body.IsPending() )
            {
                if ( !m_HeroWaiting )
                {
                    m_HeroWaiting = true;
                    LOG_INFO( "[Clouds] Waiting for hero cloud '{}' body {}; the read is on a worker and "
                              "no hero cloud draws until the whole set has landed.",
                              hero.Name, static_cast<uint64_t>( body.Handle() ) );
                }
                return;
            }

            if ( !body.IsValid() )
                continue; // empty slot, or already logged by the service with the handle in the message

            if ( std::find( bodies.begin(), bodies.end(), hero.Data.Volume ) != bodies.end() )
                continue;

            if ( bodies.size() >= kCloudModellingAtlasMaxSlabs )
            {
                // NOT a silent drop, and the number that ran out is named: it is the ATLAS and not the
                // instance list, so the fix is fewer DIFFERENT bodies rather than fewer entities.
                if ( !m_AuthoredBodiesWarned )
                {
                    LOG_WARN( "[Clouds] Hero cloud '{}' names the {}th different modelling volume in this "
                              "scene and the atlas holds {}; it is not drawn. Instances that SHARE a .dcmv "
                              "are free — it is the number of DIFFERENT bodies that is capped, by the "
                              "4.00 MiB each of them costs.",
                              hero.Name, bodies.size() + 1, kCloudModellingAtlasMaxSlabs );
                    m_AuthoredBodiesWarned = true;
                }
                continue;
            }

            bodies.push_back( hero.Data.Volume );
        }

        m_HeroWaiting = false;

        if ( bodies.empty() )
            return;

        // A CANONICAL SLAB ORDER, so that the atlas is a function of WHICH bodies are live and not of the
        // order the ECS happened to hand them over in. The service rebuilds when the list changes, and a
        // list that reorders itself would rebuild — twelve megabytes of upload — on a frame where nothing
        // about the sky moved.
        //
        // MEASURED RATHER THAN FEARED: without this sort the engine's own log line already appeared
        // exactly ONCE in a 900-frame render, so EnTT's view order is stable in practice. Sorting makes
        // it stable by construction, which is a cheaper guarantee than the observation — at most eight
        // handles, once a frame.
        std::sort( bodies.begin(), bodies.end() );

        const Runtime::CloudModellingAtlasBinding atlas = service->EnsureAtlas( bodies );
        if ( !atlas.Volume )
            return; // already logged by the service

        m_AuthoredAtlas             = atlas.Volume;
        m_AuthoredPayload.SlabCount = static_cast<int32_t>( atlas.SlabCount );

        for ( const HeroCloudInstance& hero : m_HeroClouds )
        {
            const auto slab = std::find( bodies.begin(), bodies.end(), hero.Data.Volume );
            if ( slab == bodies.end() )
                continue; // unregistered, or past the atlas — both already said above

            const uint32_t slot = static_cast<uint32_t>( std::distance( bodies.begin(), slab ) );

            const CloudAuthoredPackResult packed = PackCloudAuthoredInstance(
                 hero.WorldTransform, service->GetSizeKm( hero.Data.Volume ), payload.Layer.y, hero.Data,
                 CloudAuthoredAtlasSlabBaseW( slot, atlas.SlabCount ) );

            if ( !packed.Valid )
            {
                LOG_ERROR( "[Clouds] Hero cloud '{}' has a degenerate transform — a scale of zero on some "
                           "axis leaves no way back from the world into the body — so it is not drawn.",
                           hero.Name );
                continue;
            }

            // THE RELATION, STATED RATHER THAN HOPED FOR. The march only samples between the two shells,
            // so a body whose top is above the layer's top is not clipped by anything the artist can see
            // — it is simply never sampled there, and the symptom is a cumulus with its crown sliced flat
            // by an altitude nobody set. Both numbers are in the message, which is the house pattern for
            // two values obliged to agree (desert-engine-verify section 4).
            if ( !CloudAuthoredInstanceFitsLayer( packed.Instance, payload.Layer.z ) && !m_AuthoredFitWarned )
            {
                LOG_WARN( "[Clouds] Hero cloud '{}' spans {:.2f} to {:.2f} km above the layer's base, and the "
                          "layer is {:.2f} km thick starting at {:.2f} km. The part outside the shell is "
                          "never marched, so the body will look cut off there. Move the entity, or give the "
                          "layer a cloud type whose altitudes contain it.",
                          hero.Name, packed.Instance.BoundsMin.y, packed.Instance.BoundsMax.y, payload.Layer.z,
                          payload.Layer.y );
                m_AuthoredFitWarned = true;
            }

            m_AuthoredPayload.Instances[m_AuthoredPayload.Count] = packed.Instance;
            ++m_AuthoredPayload.Count;

            if ( static_cast<uint32_t>( m_AuthoredPayload.Count ) >= kCloudAuthoredSlots )
            {
                // The OTHER limit, and it is worth telling them apart: this one is the march's, paid at
                // every field sample by every instance, where the atlas's is memory.
                if ( m_HeroClouds.size() > kCloudAuthoredSlots && !m_AuthoredCrowdWarned )
                {
                    LOG_WARN( "[Clouds] {} hero clouds are live and the march carries {}; the rest are not "
                              "drawn. Each instance costs a bounds test at every sample of every view ray "
                              "AND of every shadow ray, which is what the limit is for.",
                              m_HeroClouds.size(), kCloudAuthoredSlots );
                    m_AuthoredCrowdWarned = true;
                }
                break;
            }
        }

        // THE RELATION BETWEEN THE PAYLOAD AND THE IMAGE, asserted where both are in hand. An instance
        // packed for one atlas and dispatched against another reads a body at the wrong depth and draws a
        // cloud nobody sculpted, silently — see Graphic::CloudAuthoredPayloadIsBindable.
        if ( !CloudAuthoredPayloadIsBindable( m_AuthoredPayload, atlas.SlabCount ) )
        {
            LOG_ERROR( "[Clouds] The authored payload ({} instances over {} slabs) does not address the "
                       "atlas that is about to be bound ({} slabs); no hero cloud is drawn this frame.",
                       m_AuthoredPayload.Count, m_AuthoredPayload.SlabCount, atlas.SlabCount );
            m_AuthoredPayload = CloudAuthoredPayload{};
            m_AuthoredAtlas.reset();
        }
    }

    void VolumetricCloudRenderer::UpdateTraceExtent( uint32_t halfWidth, uint32_t halfHeight )
    {
        if ( halfWidth == m_HalfWidth && halfHeight == m_HalfHeight )
            return;
        m_HalfWidth  = halfWidth;
        m_HalfHeight = halfHeight;

        // The cost is announced once per size, not discovered in a memory graph later. Nothing is allocated here:
        // the trace pair is a transient of the frame graph, the reconstruction pair a transient extracted into
        // the view (SceneViewState::Clouds) that holds two of them across frames. RGBA16F for the guide because
        // Core::Formats offers no two-channel float; half a kilometre resolves to about thirty metres.
        const uint32_t traceWidth  = HalfExtent( halfWidth );
        const uint32_t traceHeight = HalfExtent( halfHeight );
        const double   traceMiB    = BytesToMiB(
             Core::Formats::CalculateImageSize( traceWidth, traceHeight, ViewTargetFormats::kCloudTrace ) );
        const double halfMiB = BytesToMiB(
             Core::Formats::CalculateImageSize( halfWidth, halfHeight, ViewTargetFormats::kCloudTrace ) );
        // THE TRACED RAYS PER FRAME, the march's whole workload count: one 2x2 lattice phase of the quarter grid
        // (CloudTraceGridPhase), each half-res pixel once per kCloudTraceWalkFrames frames whether the camera is
        // still or turning. Phase (0,0) holds ceil(w / 2) * ceil(h / 2) texels, the most of the four, and is the
        // one reported. The dispatch is ceil(w / 2) x ceil(h / 2) threads for every phase, so on an odd extent
        // the last column or row of threads of the phases that start at 1 returns without a ray.
        const uint32_t marchRays = HalfExtent( traceWidth ) * HalfExtent( traceHeight );
        LOG_INFO( "[Clouds] Trace {}x{} RGBA16F ({:.2f} MiB each, scatter + guide, frame-graph transients) — a "
                  "QUARTER of the {}x{} view, one jittered sub-pixel and one 2x2 lattice phase per frame: {} rays "
                  "marched a frame ({:.2f} % of the view's pixels), each half-res pixel once every {} frames.",
                  traceWidth, traceHeight, traceMiB, halfWidth * 2u, halfHeight * 2u, marchRays,
                  100.0 * static_cast<double>( marchRays ) /
                       static_cast<double>( std::max( 1u, halfWidth * halfHeight * 4u ) ),
                  kCloudTraceWalkFrames );
        LOG_INFO( "[Clouds] Reconstruction {}x{} RGBA16F ({:.2f} MiB each, scatter + guide) — the view's history: "
                  "{:.2f} MiB held across frames, {:.2f} MiB with this frame's pair.",
                  halfWidth, halfHeight, halfMiB, 2.0 * halfMiB, 4.0 * halfMiB );
    }

    bool VolumetricCloudRenderer::EnsureNoiseVolumes( const Assets::AssetHandle ( &handles )[kCloudSpeciesSlots],
                                                      uint32_t speciesCount )
    {
        auto* service = Runtime::ResourceRegistry::GetCloudNoiseService();
        auto* types   = Runtime::ResourceRegistry::GetCloudTypeService();

        // Asked EVERY frame rather than cached behind a "have I got one" flag, because the answer changes
        // for three independent reasons now — the artist picks a different cloud TYPE, the type they
        // already picked is edited to name a different volume, or the volume itself is re-baked and
        // hot-reloaded. A flag would answer none of them. Every lookup is a hash-map probe against a
        // handle; they are not worth a cache that can be wrong.
        //
        // THE VOLUME COMES THROUGH THE TYPE, which is the one structural change T1 made to this path: the
        // character of a cloud's edge is a property of what kind of cloud it is, so the type names it and
        // the layer does not. An empty slot on either side lands on the built-in default volume.
        //
        // ONE VOLUME PER SPECIES, AND THIS FUNCTION USED TO TAKE THE FIRST NON-EMPTY SLOT'S AND GIVE IT TO
        // THE WHOLE LAYER. That was the programme's last recorded debt, and it was a dead setting: three
        // of a layer's four slots could name a volume the frame never read, silently, while the Cloud Type
        // panel's own tooltip promised the opposite. What paid for it is four descriptors instead of one —
        // and they cost only the volumes the layer names: a `.dcnv` is read when named (AL1-2).
        //
        // THE HANDLES ARE THE SPECIES' AND NOT THE SLOTS', which matters when a layer's filled slots have
        // holes in them: ResolveSpecies has already compacted slot 3 down to species 1, and the march
        // indexes SpeciesNoise by the same compacted number. Two statements of that compaction is exactly
        // the defect this task found in the code it replaced.
        Assets::AssetHandle perSpecies[kCloudSpeciesSlots] = {};

        const uint32_t species = std::min( speciesCount, kCloudSpeciesSlots );
        // A TYPE STILL BEING READ (AL1-7) names no volume yet; asking now would answer "the default volume"
        // and start a read of it that the type may be about to override. Not drawn, like a pending volume.
        for ( uint32_t k = 0; k < species; ++k )
            if ( types->IsPending( handles[k] ) )
                return false;
        for ( uint32_t k = 0; k < species; ++k )
            perSpecies[k] = types->GetNoiseVolume( handles[k] );

        m_NoiseSlots  = ResolveCloudNoiseVolumes( perSpecies, species );
        m_NoiseNeeded = m_NoiseSlots.DistinctCount;

        for ( uint32_t slot = 0; slot < kCloudSpeciesSlots; ++slot )
        {
            const Assets::AssetRef<Image3D> volume = service->Require( m_NoiseSlots.Volume[slot] );

            // PENDING IS NOT MISSING, AND THIS BRANCH IS THE WHOLE POINT OF THE THREE-STATE ANSWER.
            //
            // Until the cloud kinds became demand-driven, a null from the service could only mean "the
            // scene names a .dcnv that is not in the project", so one branch was enough and it logged an
            // error. Now the same absence also means "a worker is reading it", which happens on every
            // scene load and is not a defect. Taking the old branch for it would put an error in the log
            // for normal loading, latch this renderer's failure flag over a condition that clears
            // itself, and teach the reader to ignore the one line that reports a genuinely broken
            // reference.
            //
            // The ACTION is the same — do not draw this layer — and that is not an argument for merging
            // the states: it is why merging them was survivable for so long and why nobody would have
            // noticed. The log is the difference, and the log is what the next investigation reads.
            if ( volume.IsPending() )
            {
                if ( !m_NoiseWaiting )
                {
                    m_NoiseWaiting = true;
                    LOG_INFO( "[Clouds] Waiting for noise volume {} for slot {} of this layer; the read is "
                              "on a worker and this view draws no clouds until it lands.",
                              static_cast<uint64_t>( volume.Handle() ), slot );
                }
                return false;
            }

            if ( !volume.IsValid() )
            {
                // The service has already logged which volume is missing and why. Latched so a scene with a
                // broken reference does not print once per frame forever.
                if ( !m_NoiseFailed )
                {
                    m_NoiseFailed = true;
                    LOG_ERROR( "[Clouds] No noise volume could be resolved for slot {} of this layer (of {} "
                               "distinct volumes over {} species); the clouds will not render for this view "
                               "until one is registered.",
                               slot, m_NoiseNeeded, species );
                }
                return false;
            }

            m_NoiseVolume[slot] = volume.Share();
        }

        // Cleared as soon as the volumes do resolve: the failure above is a state of the SCENE, not of this
        // renderer, and dropping a project's clouds for the rest of the session because one scene was
        // opened with a stale reference is the kind of latch that reads as a broken build. The waiting
        // latch clears for the same reason and one step earlier — a volume that arrives must be able to
        // put the log back to quiet, or the next wait says nothing.
        m_NoiseFailed  = false;
        m_NoiseWaiting = false;

        return true;
    }

    ComputeNodeList VolumetricCloudRenderer::DeclareFrameNodes( RDG::Builder& graph, const ViewFrame& frame,
                                                                VolumetricCloudHistory& history,
                                                                const RDG::TextureRef  marchDepth )
    {
        Common::Memory::FrameArena& arena = graph.GetFrameArena();
        ComputeNodeList             nodes = MakeComputeNodeList( arena );
        m_FrameResult = {};
        m_PendingResult.reset();

        // Cleared with it, and read by the NEXT frame's environment bake rather than by anything here: a
        // frame that skipped this pass must leave "there is no sky-occlusion volume to read" behind it,
        // not the answer of the last frame that ran.
        m_SkyOcclusionValid = false;

        if ( !m_MarchPipeline || !m_ResolvePipeline || !m_CompositePipeline ||
             !m_ParamsBuffer || !m_ResolveParamsBuffer || !m_SelfShadowParamsBuffer )
            return nodes;

        // The scale the scene colour is stored at this frame: the composite multiplies the cloud radiance by it.
        // SetExposure only stores the value; the composite's DrawFullscreen uploads it into CloudCompositeUB at use
        // (MaterialExecutor::Apply -- MAT-EXECUTOR-BIND), so no Bind here (CLOUD-PREEXP-BLACK: it stayed zero).
        if ( m_CompositeMaterial )
            m_CompositeMaterial->SetExposure( glm::vec4( frame.PreExposure, 0.0f, 0.0f, 0.0f ) );

        if ( !m_Present || !m_Data.Enabled )
            return nodes;

        // Without a sky there is no sun to light the clouds and no ambient to fill their shadowed sides.
        // Marching anyway would draw black cut-outs across the frame, which is worse than drawing nothing
        // and much harder to diagnose — so the layer is simply absent, exactly as the sky's own contract
        // says a consumer must treat Valid == false.
        const AtmosphereEnv& atmosphere = m_SceneRenderer->GetAtmosphere();
        if ( !atmosphere.Valid )
            return nodes;

        const auto* camera = m_SceneRenderer->GetMainCamera();
        if ( !camera )
            return nodes;

        const auto target = m_TargetFramebuffer.lock();
        if ( !target || target->GetDepthAttachmentCount() == 0 )
            return nodes;

        UpdateTraceExtent( HalfExtent( target->GetFramebufferWidth() ),
                           HalfExtent( target->GetFramebufferHeight() ) );

        // RESOLVED AGAIN RATHER THAN CACHED FROM EnsureModellingVolume. Two hash-map probes per slot
        // against handles that have not moved is not worth a member that can disagree with the volume it
        // was built beside — and the one thing that must not diverge is exactly the set whose channels the
        // volume carries. BuildFieldPayload is the one place that sequence is written.
        CloudGpuPayload payload{};
        if ( !BuildFieldPayload( payload ) )
            return nodes;

        // From here on this frame decides the sky-occlusion volume, whichever way it goes.
        m_SkyOcclusionDecided = true;

        // BUILD TIME: the march exists only when these uploads land, and they fill this frame's buffer slot.
        const auto traceParams = m_ParamsBuffer->SetData( &payload, static_cast<uint32_t>( sizeof( payload ) ) );

        // Slot A. Rebuilt here rather than reused from the shadow map's call: the two dispatches sit on
        // opposite sides of the render graph and the shadow map may not have run at all this frame (no
        // casting, no strength, a failed allocation), so a payload built there is a payload that might
        // not exist. It is a handful of matrix inversions for at most four entities.
        BuildAuthoredPayload( payload );
        const auto traceAuthored =
             m_AuthoredBuffer->SetData( &m_AuthoredPayload, static_cast<uint32_t>( sizeof( m_AuthoredPayload ) ) );

        // The far half of the clouds' own shadow ray: this frame's shadow map, when the frame built one
        // (declared before the lit passes, at the other end of the graph, and settled there). Without one
        // the block says so and the march traces the full ray everywhere.
        const bool                  selfShadowMap = HasShadowMap() && m_ShadowMap != nullptr;
        const CloudSelfShadowParams selfShadow =
             CloudSelfShadowPack( selfShadowMap, m_ShadowMapView, m_Data.LightMarchLocalSamples,
                                  m_LightLocalSampleCeiling );
        const auto traceSelfShadow =
             m_SelfShadowParamsBuffer->SetData( &selfShadow, static_cast<uint32_t>( sizeof( selfShadow ) ) );

        // NO BLOCK, NO MARCH. Both dispatches below — the sky-light occlusion volume and the trace
        // itself — read this one upload, so half of it arriving is worse than none: the occlusion volume
        // would be built from this frame's field and the march from last frame's, and the two are then
        // asserting different clouds at the same time.
        if ( !traceParams.IsSuccess() || !traceAuthored.IsSuccess() || !traceSelfShadow.IsSuccess() )
        {
            LOG_ERROR( "[Clouds] the cloud march does not run this frame; its parameters were not "
                       "uploaded. field: {} | authored: {} | self-shadow: {}",
                       traceParams.IsSuccess() ? "ok" : traceParams.GetError(),
                       traceAuthored.IsSuccess() ? "ok" : traceAuthored.GetError(),
                       traceSelfShadow.IsSuccess() ? "ok" : traceSelfShadow.GetError() );
            return nodes;
        }

        // THE NOISE FRAME (ViewFrame::NoiseIndex, FrameDeterminism.hpp): the sub-pixel walk, the lattice phase and the
        // march's dither cycle on the view's one noise sequence, which the measure freezes; no count of this system's.
        const auto          noiseFrame     = static_cast<uint32_t>( frame.NoiseIndex & 0xFFFFFFFFu );
        const CloudSubPixel subPixel       = CloudTraceSubPixel( noiseFrame );
        // The quarter of the trace grid this frame marches, one phase of its 2x2 lattice (CloudTraceGridPhase); the
        // resolve is handed the same phase, so the two agree on which texels hold a sample.
        const CloudTracePhase gridPhase = CloudTraceGridPhase( noiseFrame );

        // ---- THE SKY-LIGHT OCCLUSION VOLUME ----------------------------------------------------------
        //
        // HERE AND NOT IN ITS OWN Execute*, and the placement is the whole of its correctness. It is
        // dispatched AFTER m_ParamsBuffer was written just above and BEFORE the march below, so the two
        // dispatches read ONE upload of one block — where the shadow map, which sits on the far side of
        // the render graph, needs a second buffer for exactly the bytes this one shares. It writes an
        // image the march then samples, which fixes the order and forbids reordering them.
        //
        // ZERO COST WHEN OFF: no allocation, no dispatch, and the march's gate is a push constant of 0, so
        // a scene without the flag is the frame it was before this pass existed.
        const bool wantsSkyOcclusion = m_Data.SkyOcclusionVolume;
        bool       skyOcclusionReady = false;

        if ( wantsSkyOcclusion && EnsureSkyOcclusionVolume() )
        {
            DeclareSkyOcclusionIfStale( nodes, arena, payload );
            skyOcclusionReady = true;
        }

        // Published for the NEXT frame's environment bake, which runs before this pass and can therefore
        // only ask about the volume this frame leaves behind.
        m_SkyOcclusionValid = skyOcclusionReady;

        // The trace cycle, not the frame: the march's start offset advances once per trace of a pixel
        // (ShaderPush::CloudRaymarch::CameraPosition), and the walk visits each pixel once every kCloudTraceWalkFrames frames
        // (four sub-pixels times four lattice phases).
        const uint32_t traceCycle = ( noiseFrame / kCloudTraceWalkFrames ) & 0xFFFFFFu;

        ShaderPush::CloudRaymarch push{};
        // THE UNJITTERED INVERSE (SKY-FLICKER) — Unreal's VolumetricCloudRendering.cpp, which builds the
        // volumetric render target's view with ViewMatrices.HackRemoveTemporalAAProjectionJitter() ("We jitter
        // and reconstruct the volumetric view before TAA so we do not want any of its jitter"): this layer's
        // sub-pixel walk is its own (Trace below), and its temporal reconstruction reprojects through the
        // UNJITTERED PrevViewProjection. Tracing through the jittered inverse put this frame's TAA jitter into
        // every ray and none of it into the reprojection, so at a still camera the history was read up to a
        // quarter of a texel off its own position, the bilinear history guide mixed a leaf's distance with the
        // sky's, the disocclusion test threw the history away along every silhouette on most frames of the
        // jitter sequence, and each such frame showed a fresh trace there instead: the edges of everything in
        // front of the clouds flickered. The scene depth is still the jittered raster; un-projecting it through
        // this matrix moves the point sideways by under half a pixel, which changes its DISTANCE — the only
        // thing the march takes from it — by a few parts in ten thousand.
        push.InverseViewProjection = frame.InvViewProjection;
        push.CameraPosition = glm::vec4( frame.CameraPosition, static_cast<float>( traceCycle ) );
        push.CloudTraceParams = glm::vec4( static_cast<float>( subPixel.X ), static_cast<float>( subPixel.Y ),
                                         static_cast<float>( m_HalfWidth ), static_cast<float>( m_HalfHeight ) );
        // THE GATES ARE "WAS IT WRITTEN", not "was it asked for". A layer whose flag is on but whose volume
        // failed to allocate must fall back to the profile term, not read an image nobody filled; and a
        // layer that asked for per-sample sun transmittance under an artistic-gradient sky has no LUT to
        // read at all.
        //
        // THE SECOND GATE IS NOT DECIDED HERE. CloudUsesPerSampleSunTransmittance is what PackCloudParams
        // asked when it chose which illuminance to put in the block, and asking it again with the same two
        // arguments is what keeps the two answers from being two answers.
        const bool perSampleSun = CloudUsesPerSampleSunTransmittance( m_Data, atmosphere );

        // The radii are written whatever the gate says. They are two numbers on a wire that is paid for
        // either way — a push constant is laid out in vec4s — and a lane that changes meaning with a gate
        // is harder to read than one that is simply ignored.
        push.CloudFrame =
             glm::vec4( skyOcclusionReady ? 1.0f : 0.0f, perSampleSun ? 1.0f : 0.0f,
                        atmosphere.TransmittanceLutBottomRadiusKm, atmosphere.TransmittanceLutTopRadiusKm );
        // z: the footprint step's gate (Scalability Effects.CloudFootprintSteps, CloudFootprintStepKm).
        const float footprintSteps = m_FootprintSteps ? 1.0f : 0.0f;
        push.CloudVisualize             = glm::vec4( static_cast<float>( RenderConfig::CloudVisualize() ),
                                                static_cast<float>( gridPhase.Index() ), footprintSteps, 0.0f );

        // The march: samples the scene depth, the cloud volumes, the sky occlusion written above and the
        // atmosphere's LUTs; writes the half-resolution trace and its guide.
        // Single-sample: the scene depth at MSAA 1, SceneDepthResolved at MSAA > 1 (a sampler2D over a
        // multisampled image is invalid). With a depth target it always exists: at MSAA > 1 the resolve is part
        // of the renderer, and a resolve that failed to build said so at startup and is said again here.
        // Or the caller's graph depth (marchDepth: the G-buffer depth of the early placement), and then no image.
        std::shared_ptr<Image2D> depth;
        if ( !marchDepth.IsValid() )
            depth = m_SceneRenderer->GetComputeSceneDepth();
        if ( !marchDepth.IsValid() && !depth )
        {
            LOG_ERROR( "[Clouds] the cloud march has no single-sample scene depth: SceneDepthResolve was not "
                       "built for the multisampled scene target (see the startup error)" );
            return {};
        }
        const uint32_t traceWidth  = HalfExtent( m_HalfWidth );
        const uint32_t traceHeight = HalfExtent( m_HalfHeight );
        // The march's two QUARTER-resolution outputs live this frame only: the scatter (premultiplied radiance
        // in .rgb, transmittance in .a) and the depth guide beside it (.x cloud front distance, .y scene
        // distance, both kilometres). RGBA16F for the guide because Core::Formats offers no two-channel float.
        const RDG::TextureDesc traceDesc{ .Size   = RDG::Extent3D{ .Width = traceWidth, .Height = traceHeight },
                                          .Format = ViewTargetFormats::kCloudTrace };
        const RDG::TextureRef  trace      = graph.CreateTexture( traceDesc, "Clouds.Trace" );
        const RDG::TextureRef  traceGuide = graph.CreateTexture( traceDesc, "Clouds.TraceGuide" );
        ComputeNodeDeclaration march( graph.GetFrameArena() );
        march.Name = "Clouds: March";
        // SETUP: everything but the graph's two transients is the renderer's own (or the sky's), bound by the
        // pipeline's setters here; the two transients are the block's entries, each the declaration of its write.
        m_MarchPipeline->SetStorageBuffer( kCloudParamsBinding, m_ParamsBuffer.get() );
        m_MarchPipeline->SetStorageBuffer( kCloudSelfShadowBinding, m_SelfShadowParamsBuffer.get() );
        // The noise, modelling and atlas volumes are the block's entries (SampledVolumes).

        // Slot A's instance list and the atlas of sculpted bodies it addresses. The image is ALWAYS bound,
        // even when the count is zero and nothing will read it, on exactly the terms the two samplers above
        // are bound on: a declared sampler with no image is an invalid descriptor set, and this backend
        // answers an invalid set by skipping the dispatch — every cloud in the frame would disappear with
        // nothing in the log, which is a rake this subsystem has already stood on.
        m_MarchPipeline->SetStorageBuffer( kCloudAuthoredBinding, m_AuthoredBuffer.get() );
        BindMedium( m_MarchPipeline.get(), m_MediumParamsBuffer.get() );

        // The sky's three images, entries of the block on the same always-bound terms: a declared sampler with
        // no image is an invalid descriptor set, so a null handle (the artistic gradient, LUTs not baked, a
        // sky switched off) is the engine fallback, and the payload's gates (Ambient.w, Aerial.z,
        // push.Frame.y) say it is never read. The distant sky light is what lights a cloud from the physical
        // sky; the aerial-perspective volume is what makes a cloud at the horizon the colour of the sky
        // instead of an opaque white wall; the transmittance LUT re-evaluates the sun at each sample.
        const std::shared_ptr<Image> fallback2D =
             FallbackTextures::Get().GetFallbackTexture2D( Core::Formats::ImageFormat::RGBA8F );
        const std::shared_ptr<Image> distantSkyLight =
             atmosphere.DistantSkyLight ? std::shared_ptr<Image>( atmosphere.DistantSkyLight ) : fallback2D;
        const std::shared_ptr<Image> aerialPerspective =
             atmosphere.AerialPerspectiveVolume
                  ? std::shared_ptr<Image>( atmosphere.AerialPerspectiveVolume )
                  : FallbackTextures::Get().GetFallbackTexture3D( Core::Formats::ImageFormat::RGBA8F );
        const std::shared_ptr<Image> sunTransmittanceLut =
             atmosphere.TransmittanceLut ? std::shared_ptr<Image>( atmosphere.TransmittanceLut ) : fallback2D;
        // The block's entries: the two transients it writes, the scene depth and the sky-light occlusion volume,
        // on the same always-bound terms as the samplers above -- when the layer does not want it the image does
        // not exist at all, so the fallback is the entry and push.Frame.x is 0. Each is read with the sampler the
        // image carries as its own (depth: the global texture filter, REPEAT; a volume: VolumeSampler).
        const std::shared_ptr<Image> skyOcclusion =
             skyOcclusionReady
                  ? std::shared_ptr<Image>( m_SkyOcclusionVolume )
                  : FallbackTextures::Get().GetFallbackTexture3D( Core::Formats::ImageFormat::RGBA8F );
        // Named locals rather than two ternaries in the argument list (an MSVC hang on exactly that shape
        // has cost this project a build before).
        const std::shared_ptr<Image> selfShadowImage = selfShadowMap ? m_ShadowMap : fallback2D;
        const char* const selfShadowName = selfShadowMap ? "Clouds.ShadowMap" : "Clouds.SelfShadowMapFallback";
        // GPU-FARFIELD-4: the march's counters (CloudMarchCounters), zeroed per frame. Always bound: the shader
        // declares the block unconditionally, and a declared buffer with nothing bound is an invalid set.
        constexpr std::array<uint32_t, CloudMarchCounters::kWords> kMarchCountersReset{};
        const RDG::BufferRef marchCounters =
             graph.CreateBuffer( RDG::BufferDesc{ sizeof( kMarchCountersReset ) }, "Clouds.MarchCounters" );
        graph.QueueBufferUpload( marchCounters, std::as_bytes( std::span( kMarchCountersReset ) ) );
        DeclareSceneDepth(
             SampledMedium( SampledVolumes( DeclareComputeBlock<ShaderPush::CloudRaymarch>(
                                 march.Access, m_MarchPipeline.get(), m_MarchLayout ) ) )
                  .Storage( VolumetricCloudShaderParameters::CloudScatterTexture, trace, RDG::Access::StorageWrite )
                  .Storage( VolumetricCloudShaderParameters::CloudGuideTexture, traceGuide,
                            RDG::Access::StorageWrite ),
             marchDepth, depth )
             .Sampler( VolumetricCloudShaderParameters::GlobalFilterSampler, GlobalTextureFilterSampler() )
             .Texture( VolumetricCloudShaderParameters::CloudSkyOcclusionVolumeTexture, skyOcclusion,
                       RDG::Access::SampledCompute,
                       skyOcclusionReady ? "Clouds.SkyOcclusion" : "Clouds.SkyOcclusionFallback" )
             .Sampler( VolumetricCloudShaderParameters::LinearRepeatSampler, VolumeSampler() )
             .Texture( VolumetricCloudShaderParameters::DistantSkyLightTexture, distantSkyLight,
                       RDG::Access::SampledCompute,
                       atmosphere.DistantSkyLight ? "Sky.DistantLight" : "Clouds.DistantSkyLightFallback" )
             .Texture( VolumetricCloudShaderParameters::CloudAerialPerspectiveTexture, aerialPerspective,
                       RDG::Access::SampledCompute,
                       atmosphere.AerialPerspectiveVolume ? "Sky.AerialPerspectiveLut"
                                                          : "Clouds.AerialPerspectiveFallback" )
             .Texture( VolumetricCloudShaderParameters::CloudSunTransmittanceLutTexture, sunTransmittanceLut,
                       RDG::Access::SampledCompute,
                       atmosphere.TransmittanceLut ? "Sky.TransmittanceLut"
                                                   : "Clouds.SunTransmittanceLutFallback" )
             // The FRONT copy the lit passes read, under the name they import it by (SceneRenderer::
             // AddFrameCloudShadowMap), so the graph orders this read after the map's writer. Always bound on
             // the terms above; CloudSelfShadowParams::Map.y is 0 for the fallback and the shader never fetches.
             .Texture( VolumetricCloudShaderParameters::CloudSelfShadowMapTexture, selfShadowImage,
                       RDG::Access::SampledCompute, selfShadowName )
             // The column maximum of the clipmap's levels, written by the same Write as the volume above it
             // (CloudProceduralClipmap), so it exists exactly when CloudModellingTexture does.
             .Texture( VolumetricCloudShaderParameters::CloudColumnMaxTexture, m_Clipmap.GetColumnImage(),
                       RDG::Access::SampledCompute, "Clouds.ColumnMax" )
             .Texture( VolumetricCloudShaderParameters::CloudColumnMipTexture, m_Clipmap.GetColumnMipImage(),
                       RDG::Access::SampledCompute, "Clouds.ColumnMip" )
             // The far path's conservative density, built beside the weather map it bounds (EnsureFarWeatherMap),
             // so it exists exactly when CloudFarWeatherTexture does.
             .Texture( VolumetricCloudShaderParameters::CloudFarWeatherBoundTexture, m_FarWeatherBoundMap,
                       RDG::Access::SampledCompute, "Clouds.FarWeatherBound" )
             .Storage( VolumetricCloudShaderParameters::CloudMarchCountersUB, marchCounters,
                       RDG::Access::StorageWrite );
        // ONE 2x2 LATTICE PHASE PER FRAME (CloudTraceGridPhase): thread (x, y) marches texel
        // (2x + phase.X, 2y + phase.Y), so the dispatch is half the grid's width and half its height, rounded up,
        // and no lane idles on a texel of another phase (CloudRaymarch.shader main).
        // GPU-FARFIELD-4: kMarchSegmentLanes lanes a ray, side by side in x (CLOUD_MARCH_SEGMENT_LANES).
        const uint32_t marchColumns = HalfExtent( traceWidth ) * kMarchSegmentLanes;
        const uint32_t marchRows    = HalfExtent( traceHeight );
        march.Record                = [pipeline = m_MarchPipeline, push, marchColumns, marchRows]( RDG::PassContext& context,
                                                              const FrameGraphRefs& ) -> Common::BoolResultStr
        {
            DESERT_PROFILE_PASS( "Clouds: March" );
            RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
            bindings.PushConstants( push );
            return Renderer::DispatchCompute( bindings, *pipeline,
                                              GroupCount( marchColumns, kMarchGroupWidth ),
                                              GroupCount( marchRows, kMarchGroupHeight ), 1 );
        };
        nodes.push_back( std::move( march ) );

        // GPU-FARFIELD-4: the slot of this frame count was handed its words slots-in-flight frames ago, so its
        // fence has passed (the ScreenProbeMissCounts pattern); read it, then hand it this frame's counters.
        {
            const uint32_t slots = std::max( 1u, EngineContext::GetInstance().GetMaxFramesInFlight() );
            if ( m_MarchCounterSlots.size() != slots )
            {
                m_MarchCounterSlots.clear();
                m_MarchCounterSlots.resize( slots );
            }
            const std::size_t    index = static_cast<std::size_t>( m_MarchCounterFrame % slots );
            RDG::ExternalBuffer& slot  = m_MarchCounterSlots[index];
            if ( slot.Physical )
            {
                const std::span<const std::byte> bytes = slot.Physical->ReadForHost();
                if ( bytes.size() >= sizeof( m_MarchCounters.Words ) )
                {
                    std::memcpy( m_MarchCounters.Words.data(), bytes.data(), sizeof( m_MarchCounters.Words ) );
                    m_MarchCounters.Valid = true;
                }
            }
            slot = RDG::ExternalBuffer{};
            graph.Extract( marchCounters, slot, RDG::Access::HostRead );
            ++m_MarchCounterFrame;
        }

        // S2 — THE TEMPORAL RECONSTRUCTION, through the VIEW's history (SceneViewState::Clouds): last frame's
        // pair registered back into this graph, this frame's a transient pair extracted for the next. Readable
        // only when the view says its previous frame may be reprojected at all (a cut, a scene change, a
        // resize: ViewFrame::HistoryValid) and the view still holds the pair its previous frame resolved.
        const ViewExtent                   halfExtent{ .Width = m_HalfWidth, .Height = m_HalfHeight };
        const VolumetricCloudHistory::Refs previous = history.RegisterPrevious( graph, halfExtent );
        bool historyReadable = frame.HistoryValid() && previous.Scatter.IsValid() && previous.Guide.IsValid();

        CloudResolveParams resolve{};
        resolve.InverseViewProjection = push.InverseViewProjection;
        resolve.PrevViewProjection    = frame.PrevViewProjection;
        // The march's shell and reach, from the payload uploaded to it above: the resolve classifies each ray
        // (occluded in front of the layer or not) by the march's own expression and bits.
        resolve.CloudShell     = payload.Layer;
        resolve.CameraPosition = frame.CameraPosition;
        resolve.HistoryValid   = historyReadable ? 1.0f : 0.0f;
        resolve.SubPixelOffset =
             glm::ivec2( static_cast<int32_t>( subPixel.X ), static_cast<int32_t>( subPixel.Y ) );
        resolve.TraceGridPhase = static_cast<int32_t>( gridPhase.Index() );
        resolve.CloudReach = glm::vec2( payload.March.z, payload.Phase.w );
        // The wind's step since the frame the history was traced in, from the march's own payload value: the
        // resolve reprojects each front from where the wind carried it (CloudTemporalResolve.shader).
        const glm::vec3 windOffsetKm( payload.Wind.x, payload.Wind.y, payload.Wind.z );
        resolve.WindStepKm = historyReadable ? windOffsetKm - previous.WindOffsetKm : glm::vec3( 0.0f );
        // BUILD TIME, like the trace's upload: the resolve node exists only when it lands.
        const auto resolveParams =
             m_ResolveParamsBuffer->SetData( &resolve, static_cast<uint32_t>( sizeof( resolve ) ) );
        if ( !resolveParams.IsSuccess() )
        {
            // AND THE HISTORY GOES WITH IT: no pair is created this frame, so the view's EndFrame keeps none and
            // the next frame restarts the reconstruction rather than reprojecting a pair its previous matrices
            // never described.
            LOG_ERROR( "[Clouds] the temporal reconstruction is skipped and the history dropped; its "
                       "parameters were not uploaded: {}",
                       resolveParams.GetError() );
            return nodes;
        }

        // THE RECONSTRUCTION, ONE NODE (FPS-CLOUDS-RESOLVE-FUSE; Unreal's ReconstructVolumetricRenderTarget and
        // ComposeVolumetricRT, VolumetricRenderTarget.usf, fused): samples this frame's trace and, when valid, last
        // frame's history; writes this frame's half-res history pair, and composes the FULL-resolution image from
        // the same group's reconstructed tile (groupshared, CloudTemporalResolve.shader) against every pixel's OWN
        // scene depth, which the raster composite cannot sample (it draws with that depth attached). The half-res
        // pair is never read back this frame, so there is no second dispatch and no barrier between the stages.
        // The same parameter block serves both stages: the march's unjittered inverse, which un-projects the
        // jittered depth to within a few parts in ten thousand of its distance, and the camera.
        const uint32_t         fullWidth  = target->GetFramebufferWidth();
        const uint32_t         fullHeight = target->GetFramebufferHeight();
        const RDG::TextureDesc upsampledDesc{ .Size   = RDG::Extent3D{ .Width = fullWidth, .Height = fullHeight },
                                              .Format = ViewTargetFormats::kCloudTrace };
        const RDG::TextureRef  upsampled = graph.CreateTexture( upsampledDesc, "Clouds.Upsampled" );
        // Beside it, each pixel's cloud-front device depth: the composite writes it as its fragment depth and
        // tests it against the scene depth of that moment, which holds the water the early placement's march did
        // not see (DeclareFrameNodes' marchDepth).
        const RDG::TextureDesc frontDepthDesc{ .Size = RDG::Extent3D{ .Width = fullWidth, .Height = fullHeight },
                                               .Format = ViewTargetFormats::kCloudFrontDepth };
        const RDG::TextureRef  upsampledFrontDepth =
             graph.CreateTexture( frontDepthDesc, "Clouds.UpsampledFrontDepth" );
        ComputeNodeDeclaration temporal( graph.GetFrameArena() );
        temporal.Name = "Clouds: Reconstruct";
        // SETUP: the parameters are the renderer's own buffer, bound by the pipeline's setter here; this frame's
        // trace pair, last frame's history (or the fallback) and this frame's history slot are the block's
        // entries.
        m_ResolvePipeline->SetStorageBuffer( kCloudResolveParamsBinding, m_ResolveParamsBuffer.get() );
        // THE HISTORY, OR SOMETHING REAL IN ITS PLACE. With no previous pair the sampler still needs an image
        // (a declared sampler with no image is an invalid descriptor set, which this backend answers by
        // skipping the whole dispatch): the engine's fallback, and CloudResolveParams::HistoryValid tells the
        // shader to ignore it. RGBA8F because FallbackTextures only provides RGBA8F and RGBA32F, and the
        // sampler reads floats either way.
        const std::shared_ptr<Image> fallback =
             FallbackTextures::Get().GetFallbackTexture2D( Core::Formats::ImageFormat::RGBA8F );
        // This frame's pair, written by the reconstruction: transients of this graph that the view extracts for
        // the next frame.
        const VolumetricCloudHistory::Refs current = history.CreateCurrent( graph, halfExtent, windOffsetKm );
        // This frame's trace pair, by shader name. Only texelFetched: the reconstruction reads the texel it owns
        // and blends the written texels of this frame's lattice phase for the ones it does not (TraceFiltered);
        // the other three phases' texels are unwritten transient memory, so no filtered read may touch them.
        RenderPassDeclaration::BlockDeclaration resolveBlock =
             DeclareComputeBlock( temporal.Access, m_ResolvePipeline.get(), m_ResolveLayout );
        resolveBlock
             .Texture( VolumetricCloudShaderParameters::CloudTraceTexture, trace, RDG::Access::SampledCompute,
                       RDG::SubresourceRange::All() )
             .Sampler( VolumetricCloudShaderParameters::LinearClampSampler, RDG::SamplerDesc::LinearClamp() )
             .Texture( VolumetricCloudShaderParameters::CloudTraceGuideTexture, traceGuide,
                       RDG::Access::SampledCompute, RDG::SubresourceRange::All() );
        // The march's depth again: the resolve gives every half-res pixel its OWN scene distance rather than the
        // one the jitter cycle's traced sub-pixel saw (CloudTemporalResolve.shader, SceneDepthTexture).
        DeclareSceneDepth( resolveBlock, marchDepth, depth )
             .Sampler( VolumetricCloudShaderParameters::GlobalFilterSampler, GlobalTextureFilterSampler() )
             .Storage( VolumetricCloudShaderParameters::ReconstructedScatterTexture, current.Scatter,
                       RDG::Access::StorageWrite )
             .Storage( VolumetricCloudShaderParameters::ReconstructedGuideTexture, current.Guide,
                       RDG::Access::StorageWrite )
             .Storage( VolumetricCloudShaderParameters::UpsampledCloudTexture, upsampled, RDG::Access::StorageWrite )
             .Storage( VolumetricCloudShaderParameters::UpsampledCloudFrontDepthTexture, upsampledFrontDepth,
                       RDG::Access::StorageWrite );
        if ( historyReadable )
            resolveBlock
                 .Texture( VolumetricCloudShaderParameters::CloudHistoryTexture, previous.Scatter,
                           RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                 .Texture( VolumetricCloudShaderParameters::CloudHistoryGuideTexture, previous.Guide,
                           RDG::Access::SampledCompute, RDG::SubresourceRange::All() );
        else
            resolveBlock
                 .Texture( VolumetricCloudShaderParameters::CloudHistoryTexture, fallback,
                           RDG::Access::SampledCompute, "Clouds.HistoryFallback" )
                 .Texture( VolumetricCloudShaderParameters::CloudHistoryGuideTexture, fallback,
                           RDG::Access::SampledCompute, "Clouds.HistoryFallback" );
        temporal.Record = [this, pipeline = m_ResolvePipeline]( RDG::PassContext& context,
                                                                const FrameGraphRefs& ) -> Common::BoolResultStr
        {
            DESERT_PROFILE_PASS( "Clouds: Reconstruct" );
            const RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
            // One group per half-res tile; the shader assigns each full-res pixel to the tile its bilinear
            // footprint starts in, so the half-res grid alone sizes the dispatch.
            return Renderer::DispatchCompute( bindings, *pipeline,
                                              GroupCount( m_HalfWidth, kReconstructTile ),
                                              GroupCount( m_HalfHeight, kReconstructTile ), 1 );
        };
        const uint32_t resolveNode = static_cast<uint32_t>( nodes.size() );
        nodes.push_back( std::move( temporal ) );

        // Published by SettleFrameNodes, i.e. once the graph accepted the nodes.
        m_PendingResult = FrameResult{ .Reconstruction      = current,
                                       .Upsampled           = upsampled,
                                       .UpsampledFrontDepth = upsampledFrontDepth,
                                       .ResolveNode         = resolveNode };
        return nodes;
    }

    void VolumetricCloudRenderer::SettleFrameNodes( bool accepted )
    {
        NoteSkyOcclusionAccepted( accepted );
        const std::optional<FrameResult> pending = std::exchange( m_PendingResult, std::nullopt );
        if ( !accepted )
        {
            // Nothing of this frame is recorded: no occlusion volume and no resolve. The view's pair has no
            // writer (the caller sets none), so its EndFrame keeps no history of this frame.
            m_SkyOcclusionValid = false;
            m_FrameResult       = {};
            return;
        }
        if ( !pending )
            return;
        m_FrameResult = *pending;
    }

    void VolumetricCloudRenderer::AddInputUploads( RDG::Builder& graph, FrameTextures& textures )
    {
        // UE: a texture upload recorded on the graph (QueueBufferUpload into a staging buffer, then a copy into
        // the texture) — never a submit-and-wait. The image is imported through @p textures, the one registration
        // of it this graph has, so the block entries and the sky capture that sample it later in the graph read
        // the same graph texture and are ordered after this copy.
        // The cached field producers key on this count (FieldInputsKey): the images below change bytes they
        // marched.
        if ( !m_PendingUploads.empty() )
            ++m_UploadEpoch;
        for ( PendingUpload& upload : m_PendingUploads )
        {
            const RDG::TextureRef target = textures.Import( upload.Image, upload.Name );
            if ( !target.IsValid() )
            {
                // Import already said why; the input is re-baked next frame rather than sampled unwritten.
                *upload.Stale = true;
                continue;
            }
            const RDG::BufferRef staging = graph.CreateBuffer( RDG::BufferDesc{ .Bytes = upload.Texels.size() },
                                                               std::format( "{}.Texels", upload.Name ) );
            graph.QueueBufferUpload( staging, upload.Texels );
            graph.AddPass(
                 std::format( "Clouds: Upload {}", upload.Name ), RDG::PassFlags::Copy,
                 [staging, target]( RDG::PassBuilder& pass )
                 {
                     pass.Read( staging, RDG::Access::CopySrc );
                     pass.Write( target, RDG::Access::CopyDst );
                 },
                 [staging, target]( RDG::PassContext& context ) -> Common::BoolResultStr
                 {
                     DESERT_PROFILE_PASS( "Clouds: Upload" );
                     return Renderer::CopyGraphBufferToTexture( context, staging, target );
                 } );
            // A fault that removes the copy leaves the image unwritten: its owner re-bakes it next frame.
            bool* stale = upload.Stale;
            textures.MarkHistory( target, [stale]() { *stale = true; } );
        }
        m_PendingUploads.clear();
    }

    RenderPassDeclaration::BlockDeclaration
    VolumetricCloudRenderer::SampledVolumes( RenderPassDeclaration::BlockDeclaration block ) const
    {
        // ALL FOUR noise slots, always, whatever the layer needs: slots past the distinct count repeat slot 0's
        // image (ResolveCloudNoiseVolumes), which the frame imports once, so two entries read one graph texture
        // in one state. The atlas is ALWAYS an entry, the 3D fallback while there is none -- a declared sampler
        // with no image is an invalid descriptor set. Each with the sampler the volume carries as its own.
        static constexpr std::array<RDG::TextureParameter, kCloudSpeciesSlots> kNoiseTextures{
             RDG::TextureParameter( "CloudNoiseTexture" ), RDG::TextureParameter( "CloudNoise1Texture" ),
             RDG::TextureParameter( "CloudNoise2Texture" ), RDG::TextureParameter( "CloudNoise3Texture" ) };
        for ( uint32_t slot = 0; slot < kCloudSpeciesSlots; ++slot )
            block.Texture( kNoiseTextures[slot], m_NoiseVolume[slot], RDG::Access::SampledCompute,
                           std::format( "Clouds.Noise{}", slot ) )
                 .Sampler( VolumetricCloudShaderParameters::LinearRepeatSampler, VolumeSampler() );
        const std::shared_ptr<Image> atlas =
             m_AuthoredAtlas ? std::shared_ptr<Image>( m_AuthoredAtlas )
                             : FallbackTextures::Get().GetFallbackTexture3D( Core::Formats::ImageFormat::RGBA8F );
        // The clipmap's one image (three toroidal levels), the world weather map and the painted layout's two
        // textures: always present once EnsureInputs has run, each LINEAR and REPEAT -- the weather and the
        // layout tile over their own periods, and a "Nearest" read would cut the sky along texel edges.
        block.Texture( VolumetricCloudShaderParameters::CloudModellingTexture, m_Clipmap.GetImage(),
                       RDG::Access::SampledCompute, "Clouds.Modelling" )
             .Sampler( VolumetricCloudShaderParameters::LinearRepeatSampler, VolumeSampler() )
             .Texture( VolumetricCloudShaderParameters::CloudFarWeatherTexture, m_FarWeatherMap,
                       RDG::Access::SampledCompute, "Clouds.FarWeather" )
             .Sampler( VolumetricCloudShaderParameters::LinearRepeatSampler, RDG::SamplerDesc::LinearRepeat() )
             .Texture( VolumetricCloudShaderParameters::CloudLayoutPatternTexture, m_LayoutPatternTexture,
                       RDG::Access::SampledCompute, "Clouds.LayoutPattern" )
             .Texture( VolumetricCloudShaderParameters::CloudLayoutMaskTexture, m_LayoutMaskTexture,
                       RDG::Access::SampledCompute, "Clouds.LayoutMask" )
             .Texture( VolumetricCloudShaderParameters::CloudAuthoredAtlasTexture, atlas,
                       RDG::Access::SampledCompute,
                       m_AuthoredAtlas ? "Clouds.AuthoredAtlas" : "Clouds.AuthoredAtlasFallback" );
        return block;
    }

    SystemRasterPass VolumetricCloudRenderer::CompositePass()
    {
        SystemRasterPass config;
        const auto       target = m_TargetFramebuffer.lock();
        if ( !target || !m_CompositePipeline )
            return config;

        config.Name        = "CloudComposite";
        config.ExecuteFunc = [this]( RDG::PassContext&     context,
                                     const FrameGraphRefs& refs ) -> Common::BoolResultStr
        {
            if ( !refs.Transients.CloudScatter.IsValid() || !refs.Transients.CloudFrontDepth.IsValid() ||
                 !m_CompositeMaterial )
                return BOOLSUCCESS;
            // Through the block Declare declared below.
            const RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
            return Renderer::GetInstance().DrawFullscreen( bindings, *m_CompositePipeline,
                                                           m_CompositeMaterial->GetMaterialExecutor() );
        };
        config.TargetFramebuffer = target;

        // The composite reads the full-resolution image the reconstruction node composed this frame.
        config.Declare = [this]( RenderPassDeclaration& declared, const FrameGraphRefs& refs )
        {
            // The UPSAMPLED image (CloudTemporalResolve.shader, full resolution, published by SceneRenderer),
            // texelFetched 1:1: the compose needs each pixel's scene depth, which this pass draws with attached.
            const RDG::TextureRef scatter    = refs.Transients.CloudScatter;
            const RDG::TextureRef frontDepth = refs.Transients.CloudFrontDepth;
            if ( !scatter.IsValid() || !frontDepth.IsValid() || !m_CompositeMaterial )
                return;
            // The composite's one block: the shader's layout, the material route, the image and its sampler
            // state (linear, REPEAT; the fetch never filters). Each entry is the read's declaration.
            const MaterialExecutor& executor = *m_CompositeMaterial->GetMaterialExecutor();
            declared.Prepares( executor );
            declared
                 .Bindings( m_CompositeLayout.Get( m_CompositePipeline->GetSpecification().Shader ),
                            executor.GetRouteFill() )
                 .Texture( VolumetricCloudCompositeShaderParameters::CloudScatterTexture, scatter,
                           RDG::Access::SampledGraphics, RDG::SubresourceRange::All() )
                 .Texture( VolumetricCloudCompositeShaderParameters::CloudFrontDepthTexture, frontDepth,
                           RDG::Access::SampledGraphics, RDG::SubresourceRange::All() )
                 .Sampler( VolumetricCloudCompositeShaderParameters::LinearRepeatSampler,
                           RDG::SamplerDesc::LinearRepeat() );
        };

        return config;
    }
} // namespace Desert::Graphic::System

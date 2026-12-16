#pragma once

#include <Engine/Core/Formats/ImageFormat.hpp>

#include <array>
#include <optional>

namespace Desert::Graphic::ViewTargetFormats
{
    /**
     * @brief THE FORMAT OF EVERY TARGET A VIEW HOLDS — one spelling, read by the creator AND by the census.
     *
     * WHY ONE PLACE. The view-memory census (ViewMemory.hpp) listed each target's format as a mirror of the
     * file that allocated it, twelve files each spelling its own ImageFormat literal. A format change then
     * had to be made twice, and a census row that disagreed with its creator was a lie nothing caught.
     * Every creator reads its constant from here and the census reads the same constant, so changing a
     * format is one line and the pinned totals in Desert/Tests/Engine/ViewMemory move with it.
     *
     * This header only depends on ImageFormat so that ShadowCascades.hpp (which ViewMemory.hpp itself
     * includes) can derive its per-texel shadow budget from the same two constants.
     */
    using Core::Formats::ImageFormat;

    // SceneRenderer::EnsureRendererResources.
    inline constexpr ImageFormat kSceneColor      = ImageFormat::RGBA16F;
    // SSS-PROFILE (CONTRACT §9 Q3): the composite's demodulated diffuse of the scattered texels and the Burley
    // pass's result - RGBA16F, not R11G11B10F (skin gradients band in a 6-bit mantissa; a = the profile row + 1).
    inline constexpr ImageFormat kSubsurfaceDiffuse = ImageFormat::RGBA16F;
    // GPU-TURN-3: "Deferred: Direct Lighting"'s sum, the composite's input (DeferredLighting.shader oDirect) -
    // RGBA16F like kSceneColor, because it is stored PRE-EXPOSED as the scene colour is (UE keeps pre-exposed
    // scene colour in FP16): a 100 000 lx sun stays inside half range, and the composite multiplies the
    // exposure back off before adding the ambient. Half the bandwidth of the RGBA32F it was (FPS-SMALL-PASSES).
    inline constexpr ImageFormat kDeferredDirectLighting = ImageFormat::RGBA16F;
    // ...and a scattered texel's direct specular, which the composite's subsurface split takes off it.
    inline constexpr ImageFormat kDeferredDirectSpecular = ImageFormat::RGBA32F;
    inline constexpr ImageFormat kSceneDepth      = ImageFormat::DEPTH32F;
    inline constexpr ImageFormat kSceneColorCopy  = kSceneColor; // snapshot of the scene target, same texel
    inline constexpr ImageFormat kGBufferA        = ImageFormat::RGBA8F;  // albedo.rgb + metallic
    inline constexpr ImageFormat kGBufferB        = ImageFormat::RGBA16F; // normal.xyz + roughness
    // The shading word (ShadingModels/ShadingModelContract.glslh): model index, the four-float payload (UE's
    // GBufferD CustomData), texture count and the no-sun-shadows bit, as a uvec2. World position is NOT stored:
    // every reader rebuilds it from kGBufferDepth (Common/ReconstructPosition.glslh).
    inline constexpr ImageFormat kGBufferShadingWord = ImageFormat::RG32_UINT;
    // Emissive.rgb; a = the material AO and, in its sign, the model's far side (Common/GBufferOcclusion.glslh).
    inline constexpr ImageFormat kGBufferEmissive = ImageFormat::RGBA16F;
    inline constexpr ImageFormat kGBufferDepth    = ImageFormat::DEPTH32F;
    // The view's DBuffer (DECALS-DBUFFER, Common/DBuffer.glslh; UE DBufferA/B/C, all RGBA8): premultiplied base
    // colour, encoded world normal, roughness / metallic / AO, each with the transmittance in alpha.
    inline constexpr ImageFormat kDBufferA = ImageFormat::RGBA8F;
    inline constexpr ImageFormat kDBufferB = ImageFormat::RGBA8F;
    inline constexpr ImageFormat kDBufferC = ImageFormat::RGBA8F;
    // Screen motion of the surface each pixel shows: current minus previous UNJITTERED NDC.xyz, w = 0 (TAA1, see
    // View/SceneViewState.hpp "Velocity" — kVelocityFormat there is this constant; z = the device depth's change,
    // UE's VELOCITY_ENCODE_DEPTH, which the screen probe gather's history test reprojects by). A colour attachment
    // of the G-buffer AND of the scene target, because both hold passes that write the view's depth.
    inline constexpr ImageFormat kVelocity = ImageFormat::RGBA16F;
    // Responsive AA (UE: the stencil bit STENCIL_TEMPORAL_RESPONSIVE_AA_MASK a `bResponsiveAA` material writes): how
    // much of each pixel a responsive translucent surface or particle covers, 0..1, blended like the colour it
    // composites. The temporal resolve raises the current frame's weight to UE's 1/4 by it, so a surface that
    // writes no velocity of its own leaves no trail. A colour attachment of the scene target only: nothing on the
    // G-buffer is translucent. Our depth has no stencil, hence a target of its own.
    inline constexpr ImageFormat kResponsiveAA    = ImageFormat::R8_UNORM;
    // Thin-geometry coverage (UE TSRMeasureCoverage.usf, there measured from the G-buffer's shading model): what
    // material each pixel's depth belongs to, 0 unlit / nothing, 0.5 a regular surface, 1 two-sided foliage
    // (Shaders Common/ThinGeometryCoverage.glslh). TSR's thin-geometry detection reads it. A colour attachment of
    // the G-buffer AND of the scene target, written by the passes that write the view's depth, as the velocity.
    inline constexpr ImageFormat kThinGeometryCoverage = ImageFormat::R8_UNORM;
    // GTAO's AO factor (SSAO.shader, a compute pass): written as a storage image, so the shader spells this format
    // in its image qualifier (rgba8) - change the two together.
    inline constexpr ImageFormat kSSAO            = ImageFormat::RGBA8F;

    // Post stack. A target written by a compute shader as a storage image (bloom, light shafts, lens flare,
    // height fog, clouds) also spells its format in the shader's image qualifier (rgba32f / rgba16f): change
    // the two together.
    inline constexpr ImageFormat kSilhouetteMask = ImageFormat::RGBA8F;
    // Seeds are PIXEL COORDINATES (JFA_Init.shader: o_Seed = vec4(pixelCoord, ...)): half floats stop being
    // exact integers above 2048 px, so 16F would misplace the outline on a wide window. Keep 32F.
    inline constexpr ImageFormat kJFASeed        = ImageFormat::RGBA32F;
    // Half float (HDR-OUTPUT): on an HDR output the tonemap writes display values above 1.0 (extended sRGB
    // encoding, up to the display's headroom). On SDR the values stay in [0,1] and are quantised to 8 bits where
    // they always were: at the back buffer. The tonemap's output is the final image under every AA mode.
    inline constexpr ImageFormat kTonemap        = ImageFormat::RGBA16F;
    // FXAA and SMAA run on the HDR scene colour at the render extent, before any upscale (GRASS-COVERAGE D9,
    // SceneRenderer::AddFrameTemporal): their outputs are the scene colour again, in its format - graph
    // transients the spatial upscale, the SSAA downsample or the post chain read in its place.
    inline constexpr ImageFormat kFXAA           = kSceneColor;
    // SMAA's input: the scene colour through the reversible encoding (Programs/FXAA/PostAAEncoding.glslh) the
    // edge detection's luma threshold and the neighbourhood blend work in; values in [0, 1). Single float, not
    // the scene colour's half: the encoding crowds bright values just below 1, where a half float steps by 2^-11
    // and SMAABlend's decode would round a colour of 100 by 5 %, of 1000 by 50 % (the sun disk, specular glints)
    // - single float keeps the round trip near 1e-4 at 1000 and under 1 % up to the half float maximum.
    inline constexpr ImageFormat kSMAAEncoded    = ImageFormat::RGBA32F;
    inline constexpr ImageFormat kSMAAEdges      = ImageFormat::RGBA8F;
    inline constexpr ImageFormat kSMAABlend      = kSceneColor;
    inline constexpr ImageFormat kBloom          = ImageFormat::RGBA16F;
    // Convolution bloom (the volume's BloomMethod Convolution, BloomRenderer): the frame's and the kernel's 2D
    // spectra - FFT butterflies accumulate in full float (UE's FFT targets are 32F too); BloomFFT.glslh's rgba32f.
    inline constexpr ImageFormat kBloomSpectrum  = ImageFormat::RGBA32F;
    inline constexpr ImageFormat kLightShaft     = ImageFormat::RGBA16F;
    inline constexpr ImageFormat kLensFlare      = ImageFormat::RGBA16F;
    inline constexpr ImageFormat kHeightFog      = ImageFormat::RGBA16F;

    // VolumetricCloudRenderer::EnsureTraceTargets.
    inline constexpr ImageFormat kCloudTrace = ImageFormat::RGBA16F;
    // The cloud reconstruction's (CloudTemporalResolve.shader) full-resolution cloud-front device depth (reversed-Z), the composite's fragment depth: one
    // 32-bit float, the depth attachment's own precision.
    inline constexpr ImageFormat kCloudFrontDepth = ImageFormat::R32F;

    // The path tracer (System::PathTracer). The accumulation sums up to PathTracing.MaxSamples paths per pixel
    // (rgb) and counts them (a): a half float stops adding 1 at 2048, so it is 32-bit. The sky's equal-area
    // radiance square (rgb) with each texel's sampling weight (a), read texel by texel
    // (Common/PathTracingSky.glslh).
    inline constexpr ImageFormat kPathTracingAccumulation = ImageFormat::RGBA32F;
    inline constexpr ImageFormat kPathTracingSkyRadiance  = ImageFormat::RGBA32F;
    // The path tracer's spatial denoiser (PathTracerDenoise.shader): demodulated radiance (rgb, radiance / an
    // albedo floored at 0.01, so past a half float's 65504 on a bright emitter) and its variance (a).
    inline constexpr ImageFormat kPathTracingDenoise = ImageFormat::RGBA32F;

    // Screen-space reflections.
    inline constexpr ImageFormat kSSRTrace  = ImageFormat::RGBA16F;
    // The trace texel's ray (SSR.shader TraceRayTexture): xyz = the WORLD point it hit (centimetres: half floats step
    // by 4 cm at 50 m, too coarse to re-aim a mirror's ray from a neighbour), w = log2 of its pdf.
    inline constexpr ImageFormat kSSRTraceRay = ImageFormat::RGBA32F;
    // One texel per SSR tile, 0 or 1 (SSRRenderer). RGBA8 because ImageFormat has no single-channel 8-bit
    // colour format; at 1/64 of the screen the three unused channels cost nothing worth a new format.
    inline constexpr ImageFormat kSSRTileMask = ImageFormat::RGBA8F;
    // Screen-space diffuse indirect (SSGI.shader SsgiSignalTexture, GIMethod::ScreenSpace): the trace's estimate
    // in linear radiance (rgb, a sunlit wall's bounce is past RGBA8) and its coverage (a), the diffuse-indirect
    // denoiser's input signal.
    inline constexpr ImageFormat kSSGISignal = ImageFormat::RGBA16F;
    // The closest-depth hierarchy (HZBRenderer): one 32-bit float per texel, the reversed-Z device depth exactly
    // as the depth attachment stores it (a 16-bit depth would quantise the far half of the scene into a few
    // hundred values).
    inline constexpr ImageFormat kHZB = ImageFormat::R32F;
    // The screen-space denoiser (System::ScreenSpaceDenoiser), every signal: the reconstructed signal, its
    // accumulation history and its output (premultiplied / straight rgb + coverage); the history's sample count
    // and the view depth (cm) of the surface that wrote it (the temporal pass's disocclusion test).
    inline constexpr ImageFormat kDenoiserSignal      = ImageFormat::RGBA16F;
    inline constexpr ImageFormat kDenoiserSampleCount = ImageFormat::RG16F;
    // The luminance moments beside a surface light's history: its mean and the root of its mean square.
    inline constexpr ImageFormat kDenoiserMoments = ImageFormat::RG16F;
    // The traced GI's final gather, per pixel: diffuse irradiance and specular radiance (rgb), written by the
    // screen probe gather (GlobalIllumination::ScreenProbeGather: its temporal filter's output, which the view
    // keeps as the next frame's history, ScreenProbeGatherHistory) or the irradiance field gather
    // (GlobalIllumination::IrradianceFieldGather, graph transients), read by the deferred composite.
    inline constexpr ImageFormat kGIFinalGather = ImageFormat::RGBA16F;
    // The screen probe gather's temporal guide, per pixel (ScreenProbeGatherHistory): the world normal and the
    // frames the history accumulated.
    inline constexpr ImageFormat kGIFinalGatherGuide = ImageFormat::RGBA16F;
    // The screen probe gather's short-range AO history, per half-resolution texel (ScreenProbeGatherHistory,
    // written by ScreenProbeShortRangeAO, read by the integrate): xy = the bent normal (octahedral, world space),
    // z = the AO, w = the frames it accumulated including this one (0 = no surface, the sky).
    inline constexpr ImageFormat kGIShortRangeAO = ImageFormat::RGBA16F;
    // The ReSTIR final gather's reservoirs (GlobalIllumination::ReSTIRGather,
    // ScreenProbeGatherHistory::Reservoir): the sample's hit point and the reservoir's state (W, M, the visible
    // point's distance, its packed normal) in 32-bit floats - a world position in cm and a packed normal's bits do
    // not survive half floats; the sample's radiance in half floats (the final gather's own precision).
    inline constexpr ImageFormat kReSTIRReservoirHit      = ImageFormat::RGBA32F;
    inline constexpr ImageFormat kReSTIRReservoirRadiance = ImageFormat::RGBA16F;
    inline constexpr ImageFormat kReSTIRReservoirState    = ImageFormat::RGBA32F;

    // EVERY SHADOW MAP IS ONE DEPTH-ONLY D32F IMAGE (UE: the shadow depth pass writes depth and nothing else,
    // ShadowDepthPixelShader.usf). The cascades (two per cascade: the sampled map and its cache of static casters,
    // MeshRenderer::SetupShadowPass) and the local lights' atlas (MeshRenderer::UpdateLocalShadows). It used to be
    // an R32F colour copy of the depth next to a D24S8 attachment: twice the bandwidth for the same number, and a
    // 24-bit depth test under a 32-bit sampled value. The receivers read this image itself.
    inline constexpr ImageFormat kShadowDepth = ImageFormat::DEPTH32F;
} // namespace Desert::Graphic::ViewTargetFormats

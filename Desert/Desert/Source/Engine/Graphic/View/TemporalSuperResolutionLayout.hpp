#pragma once
// THE TSR PASS CHAIN'S SHARED PARAMETERS, declared once: Tools/ShaderProtocolGen generates
// Generated/Post/TsrParams.glslh (`struct TsrParams` + DESERT_TsrParams_MEMBERS) from it, and
// Common/TSRCommon.glslh declares TSRParamsBuffer (std430, binding 0 of every TSR shader) with those members.
// The history counts are UE TemporalSuperResolution.cpp :3220-3226 (r.TSR.History.SampleCount 16,
// r.TSR.ShadingRejection.SampleCount 2, r.TSR.Velocity.WeightClampingSampleCount 4,
// r.TSR.Velocity.WeightClampingPixelSpeed 1) at this history / output ratio. One render pixel at view depth d
// spans d * DepthPixelRadiusScale + DepthPixelRadiusBias world units (UE GetDepthPixelRadiusForProjectionType).
// ClipToResurrectionClip is this frame's unjittered clip -> the resurrection frame's clip (UE
// ClipToResurrectionClip). Layout only: MakeTsrParams (TemporalSuperResolution.hpp) fills it.
//
// THE TEMPORAL CYCLE (GRASS-FLICKER-SRC, GRASS-FLICKER-RESIDUE): TSR.UpdateHistory closes
// ViewFrame::NoiseCycleLength through the functions of Common/TemporalAntiFlicker.glslh, under every method the
// chain resolves (TSR, TAA, TAAU: GRASS-TAA-ZERO). Cycle* below are filled by MakeTsrParams from ViewFrame
// (NoiseCycleLength, NoiseIndex).
// REST IS ONE DEFINITION: a pixel is at rest exactly when AntiFlickerCycleRest says so on its luma envelope,
// travel, velocity and responsive mark - and its cycle is kept exactly while the pixel is on screen and
// CycleHistoryValid is 1. No TSR heuristic (shading rejection, parallax disocclusion, resurrection, validity
// clamping) enters the rest test or restarts the cycle: at zero velocity they measure the jitter, not a change of
// the scene, and a change of the scene leaves the envelope.
// THE CYCLE'S INPUTS ARE HISTORY-FREE (GRASS-FLICKER-TSR50): the luma box of the rest test, the sample the cycle
// accumulates and its weight are a function of this frame's input and jitter alone - UE's fully accepted
// ("refining") history sample: the input about the jitter's own pixel with no spatial anti-aliasing offset,
// filtered by the kernel of InputToHistoryFactor and weighed by ComputeSampleWeigth(InputToHistoryFactor,
// dInputKO, 0) x the tone weight (UE TSRUpdateHistory.usf :1093-1097, :1160-1164, :1187). The running path's
// kernel, alignment and offset follow the shading rejection against the history and the history's validity; a
// cycle mean built from them would be a function of the mean it replaces (m(N+1) = F(m(N), rejection)) and would
// not close once InputToHistoryFactor is above 1. The cycle keeps three more histories, declared by
// TemporalSuperResolution::HistoryDescs right after the moire history (indices 3, 4, 5; the persistent and
// coverage histories follow them), all at TsrHistoryExtent, all HistoryLifetime::Persistent - ONE image each,
// never swapped, no .Previous side: every pixel reads and writes only its own texel, so the pass loads last
// frame's value and stores this frame's into the same image:
//   TSR.History.CycleEnvelope  RGBA16F  r,g: luma box min / max over the last closed cycle,
//                                       b,a: over the open one (AntiFlickerCycleEnvelope)
//   TSR.History.CycleAccum     RGBA16F  rgb: weighted sum of the open cycle's filtered frames,
//                                       a: the sum of the weights; a < 0: the cycle is broken
//   TSR.History.CycleTravel    RGBA16F  r,g: the luma box's travel over the closed / the open cycle
//                                       (AntiFlickerCycleTravel); b: 1 while the colour history holds a closed
//                                       cycle's mean, else 0; a: the unit of the validity in TSR.History.Color (1 written at rest, 0 in motion)
// TSR.History.Color's alpha stays UE's validity (0..1): the closed mark lives in CycleTravel.b, so no TSR pass
// that reads the validity changes.
// THEIR SLOTS in TsrUpdateHistoryLayout and in TSRUpdateHistory.shader: OutputTexture keeps binding 13 and the
// samplers 14 and 15, so the three take the numbers after the samplers, in both variants (with and without
// OutputTexture), in this order and under these names, each a read-write storage image:
//   16 CycleEnvelopeTexture (StorageTexture, rgba16f, imageLoad + imageStore at the pixel)
//   17 CycleAccumTexture    (StorageTexture, rgba16f, imageLoad + imageStore at the pixel)
//   18 CycleTravelTexture   (StorageTexture, rgba16f, imageLoad + imageStore at the pixel)
// Bindings 19, 20, 21 and the names Previous*Texture / *OutTexture of the cycle are gone. Binding 19 is now the
// "TSR Probe" view's ProbeOutTexture (TSR.Probe, rgba16f, imageStore only), declared and bound in the TSR_PROBE=1
// variant alone (Common/TSRRebuild.glslh TSR_PROBE_BINDING; TsrUpdateHistoryLayout( writesOutput, probe )).
// Every pixel of the history extent is stored every frame, so the three hold the previous frame exactly when the
// colour history does. On a history reset (HistoryValid 0) CycleHistoryValid is 0, none of them is loaded and the
// cycle opens broken.
// PRE-EXPOSURE: ViewFrame::PreExposure is a power of two (ViewFrame.hpp ScenePreExposure), so
// HistoryPreExposureCorrection is exactly 1 on a frame that keeps it and an exact power of two on a frame that
// changes it: rescaling a half-float history by it loses no bit.
// THE WEIGHTS' WORKING SPACE (GRASS-FLICKER-CYCLE): every TSR pass weights the PRE-EXPOSED colour times the
// constant WeightExposure = 1 / kExposureMiddleGrey (UE HdrWeightY: Exposure = 1, TSRColorSpace.ush :191-195). No
// pass reads the adapted luminance, so the picture a temporal cycle closes on is a function of its inputs only;
// the adapted luminance reaches the weights only through the power-of-two pre-exposure, whose history rescale is
// exact. It takes PreExposure's former slot: no TSR shader reads the pre-exposure itself.
#include <Engine/Graphic/ShaderProtocols/ShaderLayout.hpp>
#include <Engine/Graphic/ShaderProtocols/ShaderProtocol.hpp>

#include <glm/glm.hpp>


// X( C++ type, member, "GLSL name", initialiser )
#define DESERT_TSR_PARAMS_FIELDS( X )                                                                             \
    X( glm::mat4, InvViewProjection, "InverseViewProjection",                                                     \
       glm::mat4( 1.0f ) ) /* this frame, unjittered: uv (+ device depth) -> world */                             \
    X( glm::mat4, PrevViewProjection, "PreviousViewProjection",                                                   \
       glm::mat4( 1.0f ) ) /* previous frame, unjittered: world -> previous clip */                               \
    X( glm::mat4, PrevInvProjection, "PreviousInverseProjection",                                                 \
       glm::mat4( 1.0f ) ) /* previous frame, unjittered: previous device depth -> view depth */                  \
    X( glm::vec2, RenderSize, "RenderSize", glm::vec2( 0.0f ) )   /* pixels */                                    \
    X( glm::vec2, HistorySize, "HistorySize", glm::vec2( 0.0f ) ) /* pixels */                                    \
    X( glm::vec2, OutputSize, "OutputSize", glm::vec2( 0.0f ) )   /* pixels */                                    \
    X( glm::vec2, JitterUv, "JitterUv",                                                                           \
       glm::vec2( 0.0f ) ) /* this frame's jitter in uv: JitterNdc * (0.5, -0.5) */                               \
    X( float, HistoryValid, "HistoryValid", 0.0f )                                                                \
    X( float, HistorySampleCount, "HistorySampleCount", 16.0f ) /* UE TemporalSuperResolution.cpp :3220-3226 */   \
    X( float, HistoryHisteresis, "HistoryHysteresis", 1.0f / 16.0f )                                              \
    X( float, WeightClampingRejection, "WeightClampingRejection", 0.0f )                                          \
    X( float, WeightClampingPixelSpeedAmplitude, "WeightClampingPixelSpeedAmplitude", 0.0f )                      \
    X( float, InvWeightClampingPixelSpeed, "InverseWeightClampingPixelSpeed", 1.0f )                              \
    X( float, InputToHistoryFactor, "InputToHistoryFactor", 1.0f ) /* History.Width / Render.Width */             \
    X( float, FlickeringFramePeriod, "FlickeringFramePeriod",                                                     \
       2.0f ) /* UE r.TSR.ShadingRejection.Flickering.Period */                                                   \
    X( float, DepthPixelRadiusScale, "DepthPixelRadiusScale", 0.0f )                                              \
    X( float, DepthPixelRadiusBias, "DepthPixelRadiusBias", 0.0f )                                                \
    X( float, EnableFlickeringHeuristic, "EnableFlickeringHeuristic",                                             \
       1.0f ) /* TsrQuality::ShadingRejectionFlickering (UE: a uniform) */                                        \
    X( float, ReprojectionField, "ReprojectionField",                                                             \
       1.0f ) /* TsrQuality::ReprojectionField (UE bReprojectionField) */                                         \
    X( glm::mat4, InvProjection, "InverseProjection",                                                             \
       glm::mat4( 1.0f ) ) /* this frame, unjittered: device depth -> view */                                     \
    X( glm::mat4, Projection, "Projection", glm::mat4( 1.0f ) ) /* this frame, unjittered: view -> clip */        \
    X( glm::mat4, ClipToResurrectionClip, "ClipToResurrectionClip",                                               \
       glm::mat4( 1.0f ) ) /* identity while ResurrectionEnabled is 0 */                                          \
    X( float, ReprojectionFieldAntiAliasVelocityThreshold, "ReprojectionFieldAntiAliasVelocityThreshold",         \
       0.0f )                                                          /* UE :2531 */                             \
    X( float, ResurrectionEnabled, "ResurrectionEnabled", 0.0f )       /* a persistent frame is resurrectable */  \
    X( float, ThinGeometryDetection, "ThinGeometryDetection", 0.0f )   /* TsrQuality::ThinGeometryDetection */    \
    X( float, ThinGeometryFrameIndex, "ThinGeometryFrameIndex", 0.0f ) /* TsrHistory::AccumulatedFrames mod 64 */ \
    X( float, WeightExposure, "WeightExposure",                                                                   \
       1.0f ) /* 1 / kExposureMiddleGrey (MakeTsrParams): the constant exposure of the resolve weights */         \
    X( float, HistoryPreExposureCorrection, "HistoryPreExposureCorrection",                                       \
       1.0f ) /* PreExposure / PrevPreExposure */                                                                 \
    X( float, ResurrectionPreExposureCorrection, "ResurrectionPreExposureCorrection",                             \
       1.0f ) /* PreExposure / the resurrected frame's; 1 without resurrection */                                 \
    X( float, InvFlickeringMaxParallaxVelocity, "InvFlickeringMaxParallaxVelocity",                               \
       0.0f ) /* UE InvFlickeringMaxParralaxVelocity: 1 / the parallax pixel speed that makes a pixel moving */   \
    X( glm::mat4, PrevInvViewProjection, "PreviousInverseViewProjection",                                         \
       glm::mat4( 1.0f ) ) /* previous frame, unjittered: previous uv (+ device depth) -> world */                \
    X( glm::mat4, RotationalClipToPrevClip, "RotationalClipToPrevClip",                                           \
       glm::mat4(                                                                                                 \
            1.0f ) ) /* UE RotationalClipToPrevClip: this clip -> previous clip by the camera's rotation alone */ \
    X( float, CycleLength, "CycleLength",                                                                         \
       32.0f ) /* ViewFrame::NoiseCycleLength, frames of one temporal cycle: the span of the luma envelope and of \
                  the cycle accumulator; never 0 */                                                               \
    X( float, CyclePhase, "CyclePhase",                                                                           \
       0.0f ) /* ViewFrame::NoiseIndex % NoiseCycleLength: 0 opens a cycle, CycleLength - 1 closes it */          \
    X( float, CycleHistoryValid, "CycleHistoryValid",                                                             \
       0.0f ) /* 1 when the three cycle histories hold this view's previous frame (== HistoryValid) */            \
    X( float, CycleCapacity, "CycleCapacity",                                                                     \
       32.0f ) /* the weight sum a whole cycle reaches: CycleLength * max( 1, InputToHistoryFactor^2 ) */

namespace Desert::Graphic
{
    DESERT_SHADER_STRUCT( TsrParams, "TsrParams", Std430, DESERT_TSR_PARAMS_FIELDS );

    inline constexpr const ShaderProtocols::ShaderStructDecl* kTsrParamsStructs[] = { &kTsrParamsStruct };
    inline constexpr ShaderProtocols::ShaderIncludeDecl kTsrParamsShaderInclude{
         .Path         = "Generated/Post/TsrParams.glslh",
         .SourceHeader = "Desert/Desert/Source/Engine/Graphic/View/TemporalSuperResolutionLayout.hpp",
         .Structs      = kTsrParamsStructs };
} // namespace Desert::Graphic

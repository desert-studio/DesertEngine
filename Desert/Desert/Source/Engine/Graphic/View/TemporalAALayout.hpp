#pragma once
// THE TAA RESOLVE'S PARAMETERS, declared once: Tools/ShaderProtocolGen generates
// Generated/Post/TemporalAAParams.glslh (`struct TemporalAAParams` + DESERT_TemporalAAParams_MEMBERS) from it,
// and Programs/TemporalAA/TemporalAA.shader declares its TemporalAABuffer (std430) with those members. A buffer
// and not a push constant: two matrices are already the 128 bytes Vulkan guarantees for push constants. Layout
// only: MakeTemporalAAParams (TemporalAA.hpp) fills it.
#include <Engine/Graphic/ShaderProtocols/ShaderLayout.hpp>
#include <Engine/Graphic/ShaderProtocols/ShaderProtocol.hpp>

#include <glm/glm.hpp>

#include <array>

// X( C++ type, member, "GLSL name", initialiser )
namespace Desert::Graphic
{
    // A field type with a template comma cannot pass through X( ... ): named here.
    // Two floats: 2 x mat4 + 3 x vec2 + 8 floats + the pad = 192 bytes, the std430 size rounded to the mat4's 16.
    using TemporalAAPad = std::array<float, 2>;
} // namespace Desert::Graphic

#define DESERT_TEMPORAL_AA_PARAMS_FIELDS( X )                                                                     \
    X( glm::mat4, InvViewProjection, "InverseViewProjection",                                                     \
       glm::mat4( 1.0f ) ) /* this frame, unjittered: output pixel uv (+ device depth) -> world */                \
    X( glm::mat4, PrevViewProjection, "PreviousViewProjection",                                                   \
       glm::mat4( 1.0f ) ) /* previous frame, unjittered: world -> previous clip */                               \
    X( glm::vec2, RenderSize, "RenderSize", glm::vec2( 0.0f ) ) /* pixels */                                      \
    X( glm::vec2, OutputSize, "OutputSize", glm::vec2( 0.0f ) ) /* pixels */                                      \
    X( glm::vec2, JitterUv, "JitterUv",                                                                           \
       glm::vec2( 0.0f ) )                         /* this frame's jitter in uv: JitterNdc * (0.5, -0.5) */       \
    X( float, HistoryValid, "HistoryValid", 0.0f ) /* 1 when the history holds this view's previous frame */      \
    X( float, HistoryPreExposureCorrection, "HistoryPreExposureCorrection",                                       \
       1.0f ) /* ViewFrame::PreExposure / PrevPreExposure (UE HistoryPreExposureCorrection) */                    \
    X( float, PreExposure, "PreExposure", 1.0f ) /* ViewFrame::PreExposure: the scene colour arrives x this */    \
    X( float, WeightExposure, "WeightExposure",                                                                   \
       0.0f ) /* 1 / kExposureMiddleGrey (AutoExposureRules.hpp): the CONSTANT exposure of the HdrWeight of every \
                 sample, on the pre-exposed colour (UE TSR HdrWeightY, Exposure = 1); never the adapted           \
                 luminance, which the auto exposure meters from this pass's own output */                         \
    X( float, CycleLength, "CycleLength",                                                                         \
       32.0f ) /* TAA-CYCLE: ViewFrame::NoiseCycleLength, frames of one temporal cycle: the span of the luma      \
                  envelope and of the cycle accumulator */                                                        \
    X( float, CyclePhase, "CyclePhase",                                                                           \
       0.0f ) /* ViewFrame::NoiseIndex % NoiseCycleLength: 0 opens a cycle, CycleLength - 1 closes it */          \
    X( float, FlickerHistoryValid, "FlickerHistoryValid",                                                         \
       0.0f ) /* 1 when the envelope history holds this view's previous frame */                                  \
    X( float, CycleHistoryValid, "CycleHistoryValid",                                                             \
       0.0f ) /* 1 when the cycle accumulator holds this view's previous frame */                                 \
    X( TemporalAAPad, Pad, "Pad", {} )

namespace Desert::Graphic
{
    DESERT_SHADER_STRUCT( TemporalAAParams, "TemporalAAParams", Std430, DESERT_TEMPORAL_AA_PARAMS_FIELDS );

    inline constexpr const ShaderProtocols::ShaderStructDecl* kTemporalAAParamsStructs[] = { &kTemporalAAParamsStruct };
    inline constexpr ShaderProtocols::ShaderIncludeDecl kTemporalAAParamsShaderInclude{
         .Path         = "Generated/Post/TemporalAAParams.glslh",
         .SourceHeader = "Desert/Desert/Source/Engine/Graphic/View/TemporalAALayout.hpp",
         .Structs      = kTemporalAAParamsStructs };
} // namespace Desert::Graphic

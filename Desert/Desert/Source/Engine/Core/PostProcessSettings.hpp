#pragma once

#include <cstdint>
#include <string_view>

#include <glm/glm.hpp>

#include <Common/Core/Units.hpp>
#include <Common/Settings/RenderMethods.hpp>
#include <Engine/Assets/Common.hpp>
#include <CoreReflection/ReflectionMacros.hpp>

namespace Desert::Core
{
    // The curve that maps HDR scene luminance onto the 0..1 the display can show. Both branches are
    // authored features, and which one a view is graded through is part of its grade.
    //
    //  Filmic   — UE's default tonemapper (FilmToneMap, PostProcessCombineLUTs.usf): the ACES-fitted film curve
    //             with Slope / Toe / Shoulder / Black Clip / White Clip below. OURS by default since v74
    //             (POST-LOOK-LAND): decision D-10 (ACES by default, Docs/Clouds/CALIBRATION.md) is revisited
    //             there - the clouds are calibrated in scene radiance, before the tone curve.
    //  ACES     — the ACES 1.x RRT + ODT fit (TonemapACES.glslh), and on an HDR output ACES's SSTS shoulder up to
    //             the display's peak. It takes no white point — the ODT carries its own.
    //  Reinhard — extended Reinhard with an explicit WhitePoint (below). Scenes authored before
    //             2026-08-19 had their Exposure and WhitePoint chosen by eye on this curve.
    // Every operator is applied by the baked colour-grading table (CombineLUTs.shader, UE's CombineLUTs), after
    // the white balance and the colour grading below.
    enum class TonemapOperator : int
    {
        ACES     = 0,
        Reinhard = 1,
        Filmic   = 2,
        // AgX (Troy Sobotka; Blender 4+ default view transform, base look): the sRGB-in/sRGB-out inset matrix,
        // log2 encoding over [-12.47393, 4.026069] EV, the sixth-order sigmoid fit, the outset matrix. A scene
        // imported from Blender whose view transform is AgX carries this operator so its tones match the source.
        AgX      = 3,
    };

    // UE ELocalExposureMethod (Scene.h:45). Bilateral — a bilateral grid of log luminance plus a blurred log
    // luminance give each pixel its base layer (Graphic/PostProcessing/LocalExposureRules.hpp). Fusion — UE 5.4's
    // exposure fusion: three synthetic exposures blended by well-exposedness through a Laplacian pyramid
    // (LocalExposureRenderer, Shaders/Common/LocalExposure.glslh); no halos at shade/sun edges.
    enum class LocalExposureMethod : int
    {
        Bilateral = 0,
        Fusion    = 1,
    };

    // UE EBloomMethod (Scene.h): BM_SOG - the sum of six Gaussians over a downsample chain (BloomGaussianRules);
    // BM_FFT - the setup output convolved with BloomConvolutionKernel in the frequency domain. The method is the
    // volume's choice, as in UE; scalability only sets the Gaussian's stage count (PostProcess.BloomQuality).
    enum class BloomMethod : int
    {
        Gaussian    = 0,
        Convolution = 1,
    };

    // HOW A VIEW'S GRASS IS RASTERISED (FPS-GRASS-VISBUF; UE 5 Nanite foliage: the visibility buffer is the
    // renderer's choice, a project/scalability setting, not the look's). Both paths write the same G-buffer texel
    // through one writer (Mesh/Surface/GBufferOutputs.glslh), so the choice is a cost, never a picture:
    //  Scalability      — the machine's Foliage.GrassVisibilityBuffer (Common::Scalability) decides. The default:
    //                     a volume that states nothing renders what the level's scalability picks.
    //  GBuffer          — the masked depth prepass + the EQUAL G-buffer pass (the blade rasterised twice).
    //  VisibilityBuffer — the blades rasterise once into a 64-bit visibility buffer (depth | row | triangle,
    //                     atomicMax) and the material is evaluated once per pixel by a tiled resolve.
    // VisibilityBuffer, asked for by either, needs GpuCapabilities::SupportsVisibilityBuffer64; a device
    // without it keeps the G-buffer path and logs the refusal once. v75
    // (Core/SceneUpgrade/Steps/V75GrassRasterPath.hpp, MigrateGrassRasterPathV74ToV75) restated the former bool
    // GrassVisibilityBuffer: false (the former default, which every volume serialised) -> Scalability, true ->
    // VisibilityBuffer.
    enum class GrassRasterPath : int
    {
        Scalability      = 0,
        GBuffer          = 1,
        VisibilityBuffer = 2,
    };

    // THE GRADE OF A VIEW — UE's FPostProcessSettings. Until SET1 these fields were Core::SceneSettings, one
    // value per level, which made "a darker cave inside a bright level" inexpressible and put the level's
    // grade in the same block as its gravity. They are now authored on PostProcessVolume entities
    // (ECS::PostProcessVolumeData::Settings) and BLENDED per view by Graphic::ResolveViewSettings, the one
    // point the renderer reads them from — UE's FFinalPostProcessSettings. The defaults below are the
    // grade of a view that no volume touches, and they are exactly the defaults SceneSettings had, so a
    // scene migrated to an Unbound volume and a scene that never stated a value render the same frame.
    struct PostProcessSettings
    {
        REFLECT()

        // Deferred screen-space effects (Deferred path only). Each costs a full-screen multi-sample pass.
        PROPERTY( DisplayName( "Enable SSAO" ), Category( "Rendering Features" ) )
        bool EnableSSAO = true;

        // How the view's grass is rasterised (GrassRasterPath above). Scalability by default: the machine's
        // Foliage.GrassVisibilityBuffer decides; a volume states GBuffer or VisibilityBuffer only to override it.
        PROPERTY( DisplayName( "Grass Raster Path" ), Category( "Rendering Features" ) )
        GrassRasterPath GrassRaster = GrassRasterPath::Scalability;

        // THE THREE RENDER METHODS this view ASKS for (Common/Settings/RenderMethods.hpp). What it gets is
        // Graphic::ResolveRenderMethods' minimum of this, the machine's Scalability ceiling and the device, walked
        // down to an implemented method; a downgrade is one log line and an overlay row. A declared method whose
        // renderer has not landed is refused where it is set (Refuse) — the loader, Details and scripts alike.
        // Taken whole when volumes blend (a method has no value between two). GI and reflections ask for a method
        // FAMILY (GIRequest / ReflectionRequest): Traced names no tracer - hardware or software rays are the
        // machine's Scalability ceiling and the device's (TRACED-METHOD-AXIS; UE r.Lumen.HardwareRayTracing).
        //
        //  Off                  — the sky light and ambient occlusion only; the default. GI comes from a method's
        //                         own passes, never from a bounce the lighting composite adds.
        //  ScreenSpace          — UE ScreenSpaceGI (System::SSGIRenderer): cosine rays over the HZB return last
        //                         frame's lit scene where they hit; the sky's ambient along GTAO's bent normal
        //                         is occluded by the trace's own hit share (its AO) where it sees more than GTAO.
        //                         Deferred only; the off-screen world is not bounced (ProbeVolume and Traced are).
        //  ProbeVolume          — the world radiance cache (probes on the global distance field, every light and
        //                         the sky, off screen too) read per pixel: the cheap traced path.
        //  Traced               — the same cache behind screen probes traced per frame: contact detail and
        //                         rough reflections; ray query over the TLAS where the machine and the device
        //                         admit hardware rays, else the distance fields.
        PROPERTY( DisplayName( "Method" ), Category( "Global Illumination" ),
                  Refuse( "Common::Scalability::RefuseGIRequest" ),
                  Tooltip( "Requested method; Traced runs hardware or software rays by the machine's "
                           "Scalability and the device. The viewport overlay shows the effective one." ) )
        Common::Scalability::GIRequest GlobalIlluminationMethod = Common::Scalability::GIRequest::Off;

        // Screen space by default (SSR1B, scene v48; the method since v52): the trace + resolve cost 0.25-0.29 ms
        // after SSR1, so a view no volume touches reflects, as UE's ScreenSpaceReflectionIntensity default does.
        // Off = the sky's prefiltered environment only.
        PROPERTY( DisplayName( "Method" ), Category( "Reflections" ),
                  Refuse( "Common::Scalability::RefuseReflectionRequest" ),
                  Tooltip( "Requested method; Traced runs hardware or software rays by the machine's "
                           "Scalability and the device. The viewport overlay shows the effective one." ) )
        Common::Scalability::ReflectionRequest ReflectionsMethod =
             Common::Scalability::ReflectionRequest::ScreenSpace;
        PROPERTY( DisplayName( "SSR Intensity" ), Category( "Reflections" ), Range( 0.0f, 1.0f ) )
        float SSRIntensity = 1.0f;
        PROPERTY( DisplayName( "SSR Max Distance" ), Category( "Reflections" ), Length, Range( 100.0f, 20000.0f ) )
        float SSRMaxDistance = Common::Units::Metres( 40.0f );

        PROPERTY( DisplayName( "Method" ), Category( "Shadows" ),
                  Refuse( "Common::Scalability::RefuseShadowMethod" ),
                  Tooltip( "Requested method; the viewport overlay shows the effective one." ) )
        Common::Scalability::ShadowMethod ShadowsMethod = Common::Scalability::ShadowMethod::CascadedMaps;
        // The two supplements every shadow method takes: screen-space contact shadows for the detail a map
        // misses, distance-field shadows for the sun beyond the maps' reach (refused until it lands).
        PROPERTY( DisplayName( "Contact Shadows" ), Category( "Shadows" ),
                  Refuse( "Common::Scalability::RefuseContactShadows" ),
                  Tooltip( "Screen-space contact shadows for every light whose Contact Shadow Length is above 0 "
                           "(steps: Scalability Shadows.ContactShadowSteps)." ) )
        bool ContactShadows = false;
        PROPERTY( DisplayName( "Distance Field Shadows" ), Category( "Shadows" ),
                  Refuse( "Common::Scalability::RefuseDistanceFieldShadows" ) )
        bool DistanceFieldShadows = false;

        PROPERTY( DisplayName( "Tonemapper" ), Category( "Film" ) )
        TonemapOperator Tonemapper = TonemapOperator::Filmic;
        // UE's film curve (FPostProcessSettings::FilmSlope..FilmWhiteClip, Scene.cpp defaults): Filmic only.
        PROPERTY( DisplayName( "Slope" ), Category( "Film" ), Range( 0.0f, 1.0f ) )
        float FilmSlope = 0.88f;
        PROPERTY( DisplayName( "Toe" ), Category( "Film" ), Range( 0.0f, 1.0f ) )
        float FilmToe = 0.55f;
        PROPERTY( DisplayName( "Shoulder" ), Category( "Film" ), Range( 0.0f, 1.0f ) )
        float FilmShoulder = 0.26f;
        PROPERTY( DisplayName( "Black Clip" ), Category( "Film" ), Range( 0.0f, 1.0f ) )
        float FilmBlackClip = 0.0f;
        PROPERTY( DisplayName( "White Clip" ), Category( "Film" ), Range( 0.0f, 1.0f ) )
        float FilmWhiteClip = 0.04f;
        PROPERTY( DisplayName( "Blue Correction" ), Category( "Film" ), Range( 0.0f, 1.0f ) )
        float BlueCorrection = 0.6f;
        PROPERTY( DisplayName( "Expand Gamut" ), Category( "Film" ), Range( 0.0f, 1.0f ) )
        float ExpandGamut = 1.0f;
        PROPERTY( DisplayName( "Tone Curve Amount" ), Category( "Film" ), Range( 0.0f, 1.0f ) )
        float ToneCurveAmount = 1.0f;

        // UE's White Balance (WhiteTemp / WhiteTint): the scene white chromatically adapted to D65 in the table.
        PROPERTY( DisplayName( "Temp" ), Category( "White Balance" ), Range( 1500.0f, 15000.0f ) )
        float WhiteTemp = 6500.0f;
        PROPERTY( DisplayName( "Tint" ), Category( "White Balance" ), Range( -1.0f, 1.0f ) )
        float WhiteTint = 0.0f;

        // UE's Color Grading (FPostProcessSettings::ColorSaturation..ColorOffsetHighlights): rgb per channel,
        // w the luminance term; identity = 1 (0 for Offset). Baked into the table with the tone curve.
        PROPERTY( DisplayName( "Saturation" ), Category( "Color Grading" ), Header( "Global" ),
                  Range( 0.0f, 2.0f ) )
        glm::vec4 ColorSaturation = glm::vec4( 1.0f );
        PROPERTY( DisplayName( "Contrast" ), Category( "Color Grading" ), Range( 0.0f, 2.0f ) )
        glm::vec4 ColorContrast = glm::vec4( 1.0f );
        PROPERTY( DisplayName( "Gamma" ), Category( "Color Grading" ), Range( 0.0f, 2.0f ) )
        glm::vec4 ColorGamma = glm::vec4( 1.0f );
        PROPERTY( DisplayName( "Gain" ), Category( "Color Grading" ), Range( 0.0f, 2.0f ) )
        glm::vec4 ColorGain = glm::vec4( 1.0f );
        PROPERTY( DisplayName( "Offset" ), Category( "Color Grading" ), Range( -1.0f, 1.0f ) )
        glm::vec4 ColorOffset = glm::vec4( 0.0f );
        PROPERTY( DisplayName( "Saturation" ), Category( "Color Grading" ), Header( "Shadows" ),
                  Range( 0.0f, 2.0f ) )
        glm::vec4 ColorSaturationShadows = glm::vec4( 1.0f );
        PROPERTY( DisplayName( "Contrast" ), Category( "Color Grading" ), Range( 0.0f, 2.0f ) )
        glm::vec4 ColorContrastShadows = glm::vec4( 1.0f );
        PROPERTY( DisplayName( "Gamma" ), Category( "Color Grading" ), Range( 0.0f, 2.0f ) )
        glm::vec4 ColorGammaShadows = glm::vec4( 1.0f );
        PROPERTY( DisplayName( "Gain" ), Category( "Color Grading" ), Range( 0.0f, 2.0f ) )
        glm::vec4 ColorGainShadows = glm::vec4( 1.0f );
        PROPERTY( DisplayName( "Offset" ), Category( "Color Grading" ), Range( -1.0f, 1.0f ) )
        glm::vec4 ColorOffsetShadows = glm::vec4( 0.0f );
        PROPERTY( DisplayName( "Shadows Max" ), Category( "Color Grading" ), Range( -1.0f, 1.0f ) )
        float ColorCorrectionShadowsMax = 0.09f;
        PROPERTY( DisplayName( "Saturation" ), Category( "Color Grading" ), Header( "Midtones" ),
                  Range( 0.0f, 2.0f ) )
        glm::vec4 ColorSaturationMidtones = glm::vec4( 1.0f );
        PROPERTY( DisplayName( "Contrast" ), Category( "Color Grading" ), Range( 0.0f, 2.0f ) )
        glm::vec4 ColorContrastMidtones = glm::vec4( 1.0f );
        PROPERTY( DisplayName( "Gamma" ), Category( "Color Grading" ), Range( 0.0f, 2.0f ) )
        glm::vec4 ColorGammaMidtones = glm::vec4( 1.0f );
        PROPERTY( DisplayName( "Gain" ), Category( "Color Grading" ), Range( 0.0f, 2.0f ) )
        glm::vec4 ColorGainMidtones = glm::vec4( 1.0f );
        PROPERTY( DisplayName( "Offset" ), Category( "Color Grading" ), Range( -1.0f, 1.0f ) )
        glm::vec4 ColorOffsetMidtones = glm::vec4( 0.0f );
        PROPERTY( DisplayName( "Saturation" ), Category( "Color Grading" ), Header( "Highlights" ),
                  Range( 0.0f, 2.0f ) )
        glm::vec4 ColorSaturationHighlights = glm::vec4( 1.0f );
        PROPERTY( DisplayName( "Contrast" ), Category( "Color Grading" ), Range( 0.0f, 2.0f ) )
        glm::vec4 ColorContrastHighlights = glm::vec4( 1.0f );
        PROPERTY( DisplayName( "Gamma" ), Category( "Color Grading" ), Range( 0.0f, 2.0f ) )
        glm::vec4 ColorGammaHighlights = glm::vec4( 1.0f );
        PROPERTY( DisplayName( "Gain" ), Category( "Color Grading" ), Range( 0.0f, 2.0f ) )
        glm::vec4 ColorGainHighlights = glm::vec4( 1.0f );
        PROPERTY( DisplayName( "Offset" ), Category( "Color Grading" ), Range( -1.0f, 1.0f ) )
        glm::vec4 ColorOffsetHighlights = glm::vec4( 0.0f );
        PROPERTY( DisplayName( "Highlights Min" ), Category( "Color Grading" ), Range( -1.0f, 1.0f ) )
        float ColorCorrectionHighlightsMin = 0.5f;
        PROPERTY( DisplayName( "Highlights Max" ), Category( "Color Grading" ), Range( 1.0f, 10.0f ) )
        float ColorCorrectionHighlightsMax = 1.0f;
        // UE's Manual metering mode, in EV100: the meter reading the exposure is fixed at when auto-exposure is
        // off. The scale is Graphic::ManualExposureScale (key / EV100ToLuminance) — the auto path's own law, so a
        // manual EV100 matches an auto-exposure adapted to the same EV100. Higher EV100 = darker picture: ~15 a
        // 100 000 lux sunlit scene, ~0 a lit interior. Scenes before v57 stated a multiplier; the migration
        // re-states it as the EV100 giving the same scale at that scene's key. The default is the former
        // multiplier 1 at the default key 0.18.
        PROPERTY( DisplayName( "Manual EV100" ), Category( "Exposure" ), Range( -15.0f, 25.0f ), Units( "EV100" ),
                  Tooltip( "Exposure when Auto Exposure is off (UE Manual): the scene EV100 shown as middle "
                           "grey. ~15 clear sun (100 000 lux), ~10 overcast, ~0 interior, ~-3 night street." ) )
        float ManualExposureEV100 = 0.5260688f;
        PROPERTY( DisplayName( "White Point (Reinhard)" ), Category( "Film" ), Range( 1.0f, 20.0f ) )
        float WhitePoint = 8.0f;

        // UE's Metering Mode Auto Exposure Histogram is on by default (Scene.cpp:494-523): a volume that states
        // nothing adapts. Files at post process v0 had their value stated by the v1 step and keep it.
        PROPERTY( DisplayName( "Auto Exposure" ), Category( "Exposure" ) )
        bool AutoExposure = true;
        // UE AutoExposureLowPercent / HighPercent: the histogram's darkest Low % and brightest (100 - High) % are
        // left out of the average. Clamped to 1..99 with Low <= High at use (Graphic::MakeAutoExposureWindow, UE
        // PostProcessEyeAdaptation.cpp:607-608). Post process v1 stated 0 / 95 on older files, the window they
        // were graded under.
        PROPERTY( DisplayName( "Low Percent" ), Category( "Exposure" ), Range( 1.0f, 99.0f ), Units( "%" ),
                  Tooltip( "Darkest share of the histogram left out of the average (UE Low Percent)." ) )
        float AutoExposureLowPercent = 10.0f;
        PROPERTY( DisplayName( "High Percent" ), Category( "Exposure" ), Range( 1.0f, 99.0f ), Units( "%" ),
                  Tooltip( "The average stops at this share of the histogram: the brightest rest is left out." ) )
        float AutoExposureHighPercent = 90.0f;
        // UE AutoExposureSpeedUp / SpeedDown, stops per second: adaptation runs in log2 luminance, exponential
        // within 1.5 stops of the target and linear beyond (PostProcessHistogramCommon.ush:222-240).
        PROPERTY( DisplayName( "Speed Up" ), Category( "Exposure" ), Range( 0.02f, 20.0f ),
                  Tooltip( "Adaptation speed from dark to bright (UE Speed Up), stops per second." ) )
        float AutoExposureSpeedUp = 3.0f;
        PROPERTY( DisplayName( "Speed Down" ), Category( "Exposure" ), Range( 0.02f, 20.0f ),
                  Tooltip( "Adaptation speed from bright to dark (UE Speed Down), stops per second." ) )
        float AutoExposureSpeedDown = 1.0f;
        // UE AutoExposureMinBrightness / MaxBrightness with "Extend default luminance range" (the only mode UE5
        // ships): the range the metered average may adapt over, in EV100 - luminance = 2^(EV100 - 3) cd/m^2
        // (Graphic::EV100ToLuminance). The UE defaults span night to a 100 000 lux sun, so physical light values
        // (ECS::LightUnits, lux) expose correctly without retuning. Scenes before v56 stated luminance clamps
        // (0.02 / 8 by default): the migration re-states them in EV100, the same clamp.
        PROPERTY(
             DisplayName( "Min EV100" ), Category( "Exposure" ), Range( -15.0f, 25.0f ), Units( "EV100" ),
             Tooltip( "Darkest scene the eye adapts to (UE Min EV100): -10 starlight .. 20 beyond sunlit snow." ) )
        float AutoExposureMinEV100 = -10.0f;
        PROPERTY( DisplayName( "Max EV100" ), Category( "Exposure" ), Range( -15.0f, 25.0f ), Units( "EV100" ),
                  Tooltip( "Brightest scene the eye adapts to (UE Max EV100); a 100 000 lux sun meters ~15." ) )
        float AutoExposureMaxEV100 = 20.0f;
        // UE's Exposure Compensation (AutoExposureBias, EV): 2^bias multiplies the exposure, manual or auto - the
        // only offset of the exposure law, whose middle grey is the constant Graphic::kExposureMiddleGrey (v78
        // folded the former AutoExposureKey in as log2(key / 0.18)). The default 0 keeps the exposure every scene
        // before v74 was graded under.
        PROPERTY( DisplayName( "Exposure Compensation" ), Category( "Exposure" ), Range( -15.0f, 15.0f ),
                  Units( "EV" ) )
        float AutoExposureBias = 0.0f;
        // UE's Exposure Compensation Curve (AutoExposureBiasCurve: EV100 of the adapted average -> extra bias in
        // EV), auto-exposure only. In UE a UCurveFloat asset; here up to four keys, piecewise linear between
        // them and flat past the ends (Graphic::ExposureCompensationCurveBias). Key count 0 = no curve.
        PROPERTY( DisplayName( "Compensation Curve Keys" ), Category( "Exposure" ), Range( 0, 4 ) )
        int AutoExposureCurveKeyCount = 0;
        PROPERTY( DisplayName( "Compensation Curve EV100" ), Category( "Exposure" ), Range( -15.0f, 25.0f ),
                  Tooltip( "The keys' EV100 (ascending), the first Compensation Curve Keys of x, y, z, w." ) )
        glm::vec4 AutoExposureCurveEV100 = glm::vec4( 0.0f );
        PROPERTY( DisplayName( "Compensation Curve Bias" ), Category( "Exposure" ), Range( -15.0f, 15.0f ),
                  Tooltip( "The bias (EV) at each key of Compensation Curve EV100." ) )
        glm::vec4 AutoExposureCurveBias = glm::vec4( 0.0f );

        // LOCAL EXPOSURE — UE's Local Exposure, Bilateral method (Scene.h:2025-2115, defaults Scene.cpp:525-534).
        // The defaults are the IDENTITY: contrast 1 / 1 and detail 1 give every pixel exactly 1 whatever the rest,
        // and no pass runs (Graphic::IsLocalExposureIdentity). Below 1 the contrast scales compress the base layer
        // toward the exposed middle grey: shade is lifted, highlights pulled down, local detail kept.
        PROPERTY( DisplayName( "Method" ), Category( "Local Exposure" ) )
        Core::LocalExposureMethod LocalExposureMethod = Core::LocalExposureMethod::Bilateral;
        PROPERTY( DisplayName( "Highlight Contrast Scale" ), Category( "Local Exposure" ), Range( 0.0f, 1.0f ),
                  Tooltip( "Contrast of the base layer above middle grey: < 1 pulls bright regions down." ) )
        float LocalExposureHighlightContrastScale = 1.0f;
        PROPERTY( DisplayName( "Shadow Contrast Scale" ), Category( "Local Exposure" ), Range( 0.0f, 1.0f ),
                  Tooltip( "Contrast of the base layer below middle grey: < 1 lifts dark regions." ) )
        float LocalExposureShadowContrastScale = 1.0f;
        PROPERTY( DisplayName( "Detail Strength" ), Category( "Local Exposure" ), Range( 0.0f, 4.0f ),
                  Tooltip( "Scale of the detail (pixel minus base layer): > 1 sharpens local contrast." ) )
        float LocalExposureDetailStrength = 1.0f;
        PROPERTY( DisplayName( "Blurred Luminance Blend" ), Category( "Local Exposure" ), Range( 0.0f, 1.0f ),
                  Tooltip( "Base layer = bilateral grid blended toward the blurred luminance by this much." ) )
        float LocalExposureBlurredLuminanceBlend = 0.6f;
        PROPERTY( DisplayName( "Blurred Luminance Kernel Size" ), Category( "Local Exposure" ), Range( 0.0f, 100.0f ),
                  Units( "%" ), Tooltip( "Width of the blurred-luminance window, percent of the view width." ) )
        float LocalExposureBlurredLuminanceKernelSizePercent = 50.0f;
        PROPERTY( DisplayName( "Middle Grey Bias" ), Category( "Local Exposure" ), Range( -15.0f, 15.0f ),
                  Units( "EV" ), Tooltip( "Shifts the grey the base layer is compressed toward." ) )
        float LocalExposureMiddleGreyBias = 0.0f;
        PROPERTY( DisplayName( "Highlight Threshold" ), Category( "Local Exposure" ), Range( 0.0f, 4.0f ),
                  Units( "EV" ), Tooltip( "Stops above middle grey left uncompressed." ) )
        float LocalExposureHighlightThreshold = 0.0f;
        PROPERTY( DisplayName( "Shadow Threshold" ), Category( "Local Exposure" ), Range( 0.0f, 4.0f ),
                  Units( "EV" ), Tooltip( "Stops below middle grey left uncompressed." ) )
        float LocalExposureShadowThreshold = 0.0f;
        PROPERTY( DisplayName( "Highlight Threshold Strength" ), Category( "Local Exposure" ), Range( 0.0f, 1.0f ),
                  Tooltip( "How fully the highlight threshold holds back compression (1 = fully)." ) )
        float LocalExposureHighlightThresholdStrength = 1.0f;
        PROPERTY( DisplayName( "Shadow Threshold Strength" ), Category( "Local Exposure" ), Range( 0.0f, 1.0f ),
                  Tooltip( "How fully the shadow threshold holds back compression (1 = fully)." ) )
        float LocalExposureShadowThresholdStrength = 1.0f;

        // BLOOM — UE FPostProcessSettings bloom (Scene.cpp:453-485, defaults). On when Bloom Intensity > 0 and the
        // method's own intensity (Gaussian Intensity or Convolution Intensity) > 0 - no separate switch, as in UE
        // (PostProcessing.cpp:862-864). Gaussian: stage N of the six (1/2 .. 1/64 of the view) is blurred by a
        // Gaussian Bloom N Size % of the view wide (x Size Scale) and added with Bloom N Tint x 1/6 x Intensity
        // x Gaussian Intensity (Graphic::BloomGaussian). Post process v1 turned the former Enable Bloom = false
        // into Intensity 0.
        PROPERTY( DisplayName( "Method" ), Category( "Bloom" ) )
        Core::BloomMethod BloomMethod = Core::BloomMethod::Gaussian;
        PROPERTY( DisplayName( "Intensity" ), Category( "Bloom" ), Range( 0.0f, 8.0f ),
                  Tooltip( "Scales the whole bloom (UE Bloom Intensity); 0 turns bloom off." ) )
        float BloomIntensity = 0.675f;
        PROPERTY( DisplayName( "Threshold" ), Category( "Bloom" ), Range( -1.0f, 8.0f ),
                  Tooltip( "Exposed luminance where bloom starts to fade in (UE Bloom Threshold). -1: every pixel "
                           "blooms in proportion to its energy - the physically correct default." ) )
        float BloomThreshold = -1.0f;
        PROPERTY( DisplayName( "Gaussian Intensity" ), Category( "Bloom" ), Range( 0.0f, 8.0f ) )
        float BloomGaussianIntensity = 1.0f;
        PROPERTY( DisplayName( "Size Scale" ), Category( "Bloom" ), Range( 0.0f, 64.0f ),
                  Tooltip( "Multiplies every Bloom N Size (UE Bloom Size Scale)." ) )
        float BloomSizeScale = 4.0f;
        PROPERTY( DisplayName( "#1 Tint" ), Category( "Bloom" ), Color )
        glm::vec3 Bloom1Tint = glm::vec3( 0.3465f );
        PROPERTY( DisplayName( "#1 Size" ), Category( "Bloom" ), Range( 0.0f, 100.0f ), Units( "%" ),
                  Tooltip( "Gaussian width of the 1/2 stage, percent of the view width (x Size Scale)." ) )
        float Bloom1Size = 0.3f;
        PROPERTY( DisplayName( "#2 Tint" ), Category( "Bloom" ), Color )
        glm::vec3 Bloom2Tint = glm::vec3( 0.138f );
        PROPERTY( DisplayName( "#2 Size" ), Category( "Bloom" ), Range( 0.0f, 100.0f ), Units( "%" ) )
        float Bloom2Size = 1.0f;
        PROPERTY( DisplayName( "#3 Tint" ), Category( "Bloom" ), Color )
        glm::vec3 Bloom3Tint = glm::vec3( 0.1176f );
        PROPERTY( DisplayName( "#3 Size" ), Category( "Bloom" ), Range( 0.0f, 100.0f ), Units( "%" ) )
        float Bloom3Size = 2.0f;
        PROPERTY( DisplayName( "#4 Tint" ), Category( "Bloom" ), Color )
        glm::vec3 Bloom4Tint = glm::vec3( 0.066f );
        PROPERTY( DisplayName( "#4 Size" ), Category( "Bloom" ), Range( 0.0f, 100.0f ), Units( "%" ) )
        float Bloom4Size = 10.0f;
        PROPERTY( DisplayName( "#5 Tint" ), Category( "Bloom" ), Color )
        glm::vec3 Bloom5Tint = glm::vec3( 0.066f );
        PROPERTY( DisplayName( "#5 Size" ), Category( "Bloom" ), Range( 0.0f, 100.0f ), Units( "%" ) )
        float Bloom5Size = 30.0f;
        PROPERTY( DisplayName( "#6 Tint" ), Category( "Bloom" ), Color )
        glm::vec3 Bloom6Tint = glm::vec3( 0.061f );
        PROPERTY( DisplayName( "#6 Size" ), Category( "Bloom" ), Range( 0.0f, 100.0f ), Units( "%" ),
                  Tooltip( "Gaussian width of the 1/64 stage, the widest halo." ) )
        float Bloom6Size = 64.0f;
        // UE Bloom Dirt Mask (PostProcessTonemap.usf:394-396): the bloom is scaled by 1 + mask x Intensity x Tint,
        // the mask stretched over the view. None or intensity 0 = no dirt.
        PROPERTY( DisplayName( "Dirt Mask" ), Category( "Bloom" ), Asset<TextureAsset> )
        Assets::AssetHandle BloomDirtMask;
        PROPERTY( DisplayName( "Dirt Mask Intensity" ), Category( "Bloom" ), Range( 0.0f, 8.0f ) )
        float BloomDirtMaskIntensity = 0.0f;
        PROPERTY( DisplayName( "Dirt Mask Tint" ), Category( "Bloom" ), Color )
        glm::vec3 BloomDirtMaskTint = glm::vec3( 0.5f );
        PROPERTY( DisplayName( "Convolution Intensity" ), Category( "Bloom" ), Range( 0.0f, 8.0f ),
                  Tooltip( "Scales the convolution bloom (UE Bloom Convolution Intensity)." ) )
        float BloomConvolutionIntensity = 1.0f;
        PROPERTY( DisplayName( "Lens Dispersion" ), Category( "Bloom" ), Range( 0.0f, 3.0f ) )
        float LensDispersion = 0.0f; // ours, beyond UE: chromatic rainbow fringe on the bloom halo; 0 = off
        // CONVOLUTION BLOOM (UE BloomConvolutionTexture / BloomConvolutionSize; PostProcessFFTBloom). Read where
        // Method is Convolution: the bloom setup output (Threshold above) is convolved with this image in the
        // frequency domain, so a bright source wears the kernel's shape (diffraction star, streaks, glare). The
        // kernel's centre is the image's centre (UE's default BloomConvolutionCenterUV 0.5, 0.5); its sum is
        // normalised to 1, so the shape, not the energy, is what the image authors. None = nothing to convolve
        // with: that view keeps the Gaussian chain and says so once ("[Bloom] method=Gaussian ... no kernel").
        PROPERTY( DisplayName( "Convolution Kernel" ), Category( "Bloom" ), Asset<TextureAsset> )
        Assets::AssetHandle BloomConvolutionKernel;
        PROPERTY( DisplayName( "Convolution Scale" ), Category( "Bloom" ), Range( 0.0f, 1.0f ),
                  Tooltip( "Kernel image size relative to the viewport's minor axis (UE BloomConvolutionSize)." ) )
        float BloomConvolutionScale = 1.0f;

        // MR3 (Graphic/View/DepthOfField.hpp): UE DepthOfFieldFocalDistance / DepthOfFieldFstop /
        // DepthOfFieldSensorWidth, UE's defaults (focal distance 0 = no depth of field), and the largest bokeh
        // radius (UE r.DOF.Kernel.MaxBackgroundRadius 0.025 of the width). UE keeps the lens in the post-process
        // settings and a CineCamera writes its filmback / focus into them; the focal length is not authored - it
        // follows from the view's FOV and this sensor width. The gather ring count is a cost knob (Scalability
        // PostProcess.DepthOfFieldQuality), not authored here.
        PROPERTY( DisplayName( "Focal Distance" ), Category( "Depth of Field" ), Length, Range( 0.0f, 100000.0f ),
                  Tooltip( "Distance to the plane in focus. 0 turns depth of field off." ) )
        float DepthOfFieldFocalDistance = 0.0f;
        PROPERTY( DisplayName( "Aperture (F-stop)" ), Category( "Depth of Field" ), Range( 1.0f, 32.0f ) )
        float DepthOfFieldFstop = 4.0f; // f / aperture diameter; smaller = shallower focus
        PROPERTY( DisplayName( "Sensor Width (mm)" ), Category( "Depth of Field" ), Range( 0.1f, 1000.0f ) )
        float DepthOfFieldSensorWidth = 24.576f; // filmback width (Super 35); with the FOV gives the focal length
        PROPERTY( DisplayName( "Max Bokeh Size (% of width)" ), Category( "Depth of Field" ),
                  Range( 0.0f, 10.0f ) )
        float DepthOfFieldMaxBokehSize = 2.5f; // largest circle-of-confusion RADIUS, percent of the output width

        // MR2 (Graphic/View/MotionBlur.hpp): UE MotionBlurAmount / MotionBlurMax / MotionBlurTargetFPS, UE's
        // defaults. The sample count is a cost knob (Scalability PostProcess.MotionBlurQuality), not authored
        // here.
        PROPERTY( DisplayName( "Amount" ), Category( "Motion Blur" ), Range( 0.0f, 1.0f ) )
        float MotionBlurAmount = 0.5f; // shutter fraction of the frame's motion; 0 = off
        PROPERTY( DisplayName( "Max (% of screen)" ), Category( "Motion Blur" ), Range( 0.0f, 100.0f ) )
        float MotionBlurMax = 5.0f; // longest blur, percent of the output width
        PROPERTY( DisplayName( "Target FPS" ), Category( "Motion Blur" ), Range( 0.0f, 120.0f ) )
        float MotionBlurTargetFPS = 30.0f; // > 0: blur length as at this frame rate; 0: per rendered frame

        // LENS-POST: the camera lens's own marks on the picture, applied in ONE stage, the scene composite
        // (SceneComposite.shader, System::TonemapRenderer::SetLens): UE's PostProcessSettings film grain,
        // chromatic aberration (SceneFringe) and vignette, and UE's Panini projection (r.Upscale.Panini.D / .S,
        // here authored per volume). Every default is 0 = off: a scene that states none of them draws as before.
        PROPERTY( DisplayName( "Film Grain Intensity" ), Category( "Lens" ), Range( 0.0f, 1.0f ),
                  Tooltip( "Strength of the per-frame film grain over the exposed scene colour. 0 = off." ) )
        float FilmGrainIntensity = 0.0f;
        PROPERTY( DisplayName( "Film Grain Texel Size" ), Category( "Lens" ), Range( 1.0f, 8.0f ),
                  Tooltip( "Size of one grain cell in output pixels." ) )
        float FilmGrainTexelSize = 1.0f;
        PROPERTY(
             DisplayName( "Chromatic Aberration" ), Category( "Lens" ), Range( 0.0f, 5.0f ),
             Tooltip( "UE SceneFringeIntensity: red and green displaced radially, as a lens does. 0 = off." ) )
        float ChromaticAberrationIntensity = 0.0f;
        PROPERTY( DisplayName( "Chromatic Aberration Start Offset" ), Category( "Lens" ), Range( 0.0f, 1.0f ),
                  Tooltip( "Normalised distance from the centre where the aberration starts." ) )
        float ChromaticAberrationStartOffset = 0.0f;
        PROPERTY( DisplayName( "Vignette Intensity" ), Category( "Lens" ), Range( 0.0f, 1.0f ),
                  Tooltip( "UE VignetteIntensity: the cosine-fourth falloff toward the corners. 0 = off." ) )
        float VignetteIntensity = 0.0f;
        PROPERTY(
             DisplayName( "Panini Distance" ), Category( "Lens" ), Range( 0.0f, 1.0f ),
             Tooltip( "UE r.Upscale.Panini.D: 0 = rectilinear, 1 = full Panini (less stretch at wide FOV)." ) )
        float PaniniD = 0.0f;
        PROPERTY( DisplayName( "Panini Vertical Squeeze" ), Category( "Lens" ), Range( -1.0f, 1.0f ),
                  Tooltip( "UE r.Upscale.Panini.S: straightens horizontal lines (> 0) or keeps them (0)." ) )
        float PaniniS = 0.0f;

        PROPERTY( DisplayName( "Enable Lens Flare" ), Category( "Lens Flare" ) )
        bool EnableLensFlare = false;
        PROPERTY( DisplayName( "Intensity" ), Category( "Lens Flare" ), Range( 0.0f, 5.0f ) )
        float LensFlareIntensity = 0.35f;
        PROPERTY( DisplayName( "Tint" ), Category( "Lens Flare" ), Color )
        glm::vec3 LensFlareTint = glm::vec3( 1.0f );
        PROPERTY( DisplayName( "Threshold" ), Category( "Lens Flare" ), Range( 0.0f, 50.0f ) )
        float LensFlareThreshold = 4.0f;

        PROPERTY( DisplayName( "Ghost Count" ), Category( "Lens Flare" ), Range( 0.0f, 8.0f ) )
        int LensFlareGhostCount = 4;
        PROPERTY( DisplayName( "Ghost Spacing" ), Category( "Lens Flare" ), Range( 0.05f, 1.5f ) )
        float LensFlareGhostSpacing = 0.35f;
        PROPERTY( DisplayName( "Ghost Size Near" ), Category( "Lens Flare" ), Range( 0.05f, 16.0f ) )
        float LensFlareGhostSizeNear = 1.0f;
        PROPERTY( DisplayName( "Ghost Size Far" ), Category( "Lens Flare" ), Range( 0.05f, 16.0f ) )
        float LensFlareGhostSizeFar = 3.0f;
        PROPERTY( DisplayName( "Ghost Tint Inner" ), Category( "Lens Flare" ), Color )
        glm::vec3 LensFlareGhostTintInner = glm::vec3( 1.0f, 0.86f, 0.62f );
        PROPERTY( DisplayName( "Ghost Tint Outer" ), Category( "Lens Flare" ), Color )
        glm::vec3 LensFlareGhostTintOuter = glm::vec3( 0.45f, 0.68f, 1.0f );

        PROPERTY( DisplayName( "Halo Intensity" ), Category( "Lens Flare" ), Range( 0.0f, 3.0f ) )
        float LensFlareHaloIntensity = 0.25f;
        PROPERTY( DisplayName( "Halo Radius" ), Category( "Lens Flare" ), Range( 0.02f, 1.0f ) )
        float LensFlareHaloRadius = 0.18f;

        PROPERTY( DisplayName( "Streak Intensity" ), Category( "Lens Flare" ), Range( 0.0f, 30.0f ) )
        float LensFlareStreakIntensity = 8.0f;
        PROPERTY( DisplayName( "Streak Length" ), Category( "Lens Flare" ), Range( 0.0f, 1.0f ) )
        float LensFlareStreakLength = 0.35f;
        PROPERTY( DisplayName( "Streak Angle" ), Category( "Lens Flare" ), Range( -180.0f, 180.0f ) )
        float LensFlareStreakAngle = 0.0f;

        PROPERTY( DisplayName( "Chromatic Shift" ), Category( "Lens Flare" ), Range( 0.0f, 1.0f ) )
        float LensFlareChromaShift = 0.15f;

        // SSS-PROFILE (CONTRACT §6): the screen-space Burley scatter of the materials that name a Subsurface Profile
        // (UE r.SubsurfaceScattering / ShowFlag.SubsurfaceScattering). Off: those materials shade unsplit, one
        // formula, as every other texel (UE SUBSURFACE_RECOMBINE_MODE_NO_SCATTERING).
        PROPERTY( DisplayName( "Subsurface Scattering" ), Category( "Subsurface Scattering" ) )
        bool SubsurfaceScattering = true;
        // Scales every profile's mean free path (UE r.SSS.Scale): 0 = no scatter, 4 = four times the radius.
        PROPERTY( DisplayName( "Scale" ), Category( "Subsurface Scattering" ), Range( 0.0f, 10.0f ) )
        float SubsurfaceScale = 1.0f;
    };

    // UE's white balance is the identity at D65 with no tint (PostProcessCombineLUTs.usf: the temperature
    // white balance is off at 6500 / 0); the table then skips the adaptation.
    inline bool IsIdentityWhiteBalance( float whiteTemp, float whiteTint )
    {
        return whiteTemp == 6500.0f && whiteTint == 0.0f;
    }
} // namespace Desert::Core

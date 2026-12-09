#pragma once

#include <Common/Settings/CapabilityCatalog.hpp>
#include <Common/Settings/RenderMethods.hpp>
#include <Common/Settings/Scalability.hpp>
#include <Engine/Core/PostProcessSettings.hpp>

#include <optional>
#include <string>
#include <string_view>
#include <vector>

// WHAT A VIEW RENDERS: THE ONE RESOLUTION OF THE THREE RENDER METHODS (Common/Settings/RenderMethods.hpp).
//
//   effective = the highest IMPLEMENTED method at or below
//               min( the view's request (PostProcessSettings, blended from its volumes), REPLACED by an
//                    explicit machine.json override of *.Method (ResolvedQuality::Overridden,
//                    MethodLimit::Override), the machine's ceiling (Scalability *.Method level, ResolvedQuality),
//                    what the device can run (CapabilityCatalog: ray query for the traced methods,
//                    the ray tracing pipeline for PathTraced),
//                    what the view's renderers built on it (ProgramRefusals: a program only that method needs),
//                    what the render path feeds (the G-buffer: NeedsGBuffer, deferred only) )
//
// Each axis records the FIRST limit that lowered it, so a downgrade names one cause. The renderer reads
// `Effective` and nothing else; the log gets one line per distinct downgrade (ReportRenderMethods) and the
// viewport overlay draws the same rows (FormatRenderMethod). There is no other place a method is lowered.
namespace Desert::Graphic
{
    // Why a method came out below the request. The first limit met wins.
    enum class MethodLimit : int
    {
        None = 0,       // rendered as requested
        Scalability,    // the machine's ceiling (Scalability "<Group>.Method") is lower
        Override,       // machine.json overrides "<Group>.Method": it replaces the request, up or down
        Device,         // the device cannot run it (no ray query in the CapabilityCatalog; worded "emulated RT"
                        // when its RayTracingAccel is Emulated, whose catalog lists no ray tracing mode)
        DevicePipeline, // the device has no ray tracing pipeline (CapabilityCatalog RayTracingPipeline):
                        // PathTraced
        PathTracerPair, // PathTraced on one of GI / reflections only: the path tracer is one integrator for both
        RenderPath,     // the view renders forward: no G-buffer for a method that reads one (NeedsGBuffer)
        NotImplemented, // declared, but this build has no renderer for it (only a ceiling can name one)
        FrameScene,     // this view-frame's ray-traced scene (TLAS, trace resources) could not be built
        RenderArea,     // the device's framebuffer / viewport is below the method's render area (NeedsRenderArea)
        FragmentStores, // the device has no stores / atomics in the fragment stage (NeedsFragmentStores)
        Program,        // a program only this method needs did not build on this device (ProgramRefusals)
        SoftwareTracer, // the final gather: ReSTIR is a hardware ray from the pixel and the GI tracer is the
                        // software one (GlobalIllumination::ReSTIRGatherRuns)
    };

    template <typename Method>
    struct ResolvedMethod
    {
        // The view's PostProcessSettings on this ladder (Common::Scalability::LadderOf): a Traced request is its
        // best tracer, HardwareTraced; `TracedRequest` says so, and the rows print "Traced" for it.
        Method      Requested{};
        Method      Ceiling{};   // the machine's Scalability value (a level's ceiling, or an override's choice)
        Method      Effective{}; // what the frame renders
        MethodLimit Limit = MethodLimit::None;
        // Limit == Program: the program that did not build (MethodRefusal::Program, static storage).
        std::string_view Program;
        // The request was the Traced family: the tracer (hardware or software rays) was the machine's ceiling and
        // the device's, never the view's (TRACED-METHOD-AXIS).
        bool TracedRequest = false;

        [[nodiscard]] bool Lowered() const
        {
            return Effective != Requested;
        }
        bool operator==( const ResolvedMethod& ) const = default;
    };

    // A method one of the view's renderers cannot draw on this device because a program ONLY that method needs did
    // not build (DeferredLightingRenderer: the MegaLights composite is Stochastic's alone). The method is refused
    // by name and the resolution walks on down its ladder; the renderer and every other method keep working. A
    // program every method needs failing is the renderer's own initialisation error, never a refusal.
    template <typename Method>
    struct MethodRefusal
    {
        Method           Refused{};
        std::string_view Program; // the program's debug name, static storage
        std::string      Reason;  // why it did not build, as said in the refusal's one ERROR line
    };
    // One list per axis; the view's renderers append the methods whose own program did not build. FinalGather:
    // the traced GI's final gather (ReSTIR refused when GlobalIllumination::ReSTIRGather's programs did not build).
    struct ProgramRefusals
    {
        std::vector<MethodRefusal<Common::Scalability::GIMethod>>                GlobalIllumination;
        std::vector<MethodRefusal<Common::Scalability::ReflectionMethod>>        Reflections;
        std::vector<MethodRefusal<Common::Scalability::ShadowMethod>>            Shadows;
        std::vector<MethodRefusal<Common::Scalability::ScreenProbeGatherMethod>> FinalGather;
    };

    // Records @p method refused for @p program because of @p reason; false when it already was (the caller logs
    // only a new refusal).
    template <typename Method>
    bool AddRefusal( std::vector<MethodRefusal<Method>>& refusals, const Method method,
                     const std::string_view program, const std::string_view reason )
    {
        for ( const MethodRefusal<Method>& refusal : refusals )
            if ( refusal.Refused == method )
                return false;
        refusals.push_back( { .Refused = method, .Program = program, .Reason = std::string( reason ) } );
        return true;
    }
    // Whether @p refusals holds @p method refused for @p program with exactly @p reason - the same refusal again.
    template <typename Method>
    [[nodiscard]] bool HoldsRefusal( const std::vector<MethodRefusal<Method>>& refusals, const Method method,
                                     const std::string_view program, const std::string_view reason )
    {
        for ( const MethodRefusal<Method>& refusal : refusals )
            if ( refusal.Refused == method && refusal.Program == program && refusal.Reason == reason )
                return true;
        return false;
    }

    struct RenderMethods
    {
        ResolvedMethod<Common::Scalability::GIMethod>         GlobalIllumination;
        ResolvedMethod<Common::Scalability::ReflectionMethod> Reflections;
        ResolvedMethod<Common::Scalability::ShadowMethod>     Shadows;
        // The traced GI's final gather (Scalability GlobalIllumination.FinalGather, ResolveFinalGather); none when
        // the GI does not gather through screen probes. Its request is the machine's value: only the tracer and a
        // refused program lower it, to ScreenProbes (never refused: its programs are the GI method's own).
        std::optional<ResolvedMethod<Common::Scalability::ScreenProbeGatherMethod>> FinalGather;
        // Shadows Stochastic's visibility source (Common::Scalability::StochasticVisibility): the best the device
        // runs (`DeviceVisibility`) and this frame's (`Visibility`: the device's, or, a ray-query device whose frame
        // has no traceable scene, the best source without rays - LowerShadowsForFrame). Meaningless under any
        // other Shadows method.
        Common::Scalability::StochasticVisibility DeviceVisibility = Common::Scalability::StochasticVisibility::RayQuery;
        Common::Scalability::StochasticVisibility Visibility       = Common::Scalability::StochasticVisibility::RayQuery;
        // The best source without rays on this device (VirtualMapsAndScreen or Screen): where a RayQuery frame
        // without a TLAS lands.
        Common::Scalability::StochasticVisibility RaylessVisibility = Common::Scalability::StochasticVisibility::Screen;
        // The shadow supplements, after the same rule (distance-field shadows refused at load until they land).
        bool ContactShadows       = false;
        bool DistanceFieldShadows = false;
        // The catalog's RayTracingAccel: words a Device limit ("emulated RT" / "no ray query",
        // FormatRenderMethods). The same for every view on the device; nothing branches on it.
        Common::Scalability::RayTracingAcceleration RayTracingAccel =
             Common::Scalability::RayTracingAcceleration::None;

        bool operator==( const RenderMethods& ) const = default;
    };

    // PURE: no log, no globals. `gBuffer` = the view renders this frame on the deferred path (SceneRenderer's
    // m_RenderPath, after a debug view forced forward), so a method that reads the G-buffer can run. `refusals` =
    // the methods the view's renderers could not build a program for (ProgramRefusals).
    [[nodiscard]] RenderMethods ResolveRenderMethods( const Core::PostProcessSettings&              post,
                                                      const Common::Scalability::ResolvedQuality&   quality,
                                                      const Common::Scalability::CapabilityCatalog& catalog,
                                                      bool gBuffer, const ProgramRefusals& refusals );

    // THE FRAME'S SUN-SHADOW PATH, decided ONCE per view-frame before any pass is declared
    // (SceneRenderer::OnUpdate, right after the view's TLAS is declared): HardwareTraced whose frame has no
    // traceable scene (`rayTracedSceneReady` false: TLAS not built, or the trace resources could not be created)
    // is lowered here to CascadedMaps with MethodLimit::FrameScene; Stochastic keeps its method and its
    // Visibility drops from RayQuery to RaylessVisibility. Every pass of the frame (cascades, prepass, composite,
    // forward) reads one decision and the overlay / log name the cause. PURE. The next BeginScene resolves afresh.
    void LowerShadowsForFrame( RenderMethods& methods, bool rayTracedSceneReady );

    // THE TRACED GI'S FINAL GATHER, resolved in BeginScene right after the GI pipeline is chosen from
    // methods.GlobalIllumination: none unless @p screenProbes (the pipeline gathers through screen probes);
    // @p requested = Scalability GlobalIllumination.FinalGather; ReSTIR without @p reSTIRRuns
    // (GlobalIllumination::ReSTIRGatherRuns: the hardware tracer) resolves to ScreenProbes with
    // MethodLimit::SoftwareTracer, ReSTIR in @p refusals (its program did not build) with MethodLimit::Program.
    // The renderer reads `FinalGather->Effective` and nothing else. PURE.
    void ResolveFinalGather( RenderMethods& methods, Common::Scalability::ScreenProbeGatherMethod requested,
                             bool screenProbes, bool reSTIRRuns, const ProgramRefusals& refusals );
    // This frame's final gather is the ReSTIR one (ResolveFinalGather).
    [[nodiscard]] bool ReSTIRGathers( const RenderMethods& methods );

    // One light's Shadow Method this frame and what it resolved to (ResolveLightVisibility); SourceId =
    // LocalLightShadowSettings::SourceId (entity + 1).
    struct StochasticLightMethod
    {
        uint32_t                                  SourceId  = 0;
        Common::Scalability::LightShadowMethod    Requested = Common::Scalability::LightShadowMethod::Auto;
        Common::Scalability::StochasticVisibility Effective = Common::Scalability::StochasticVisibility::Screen;
    };

    // THE VISIBILITY SOURCE OF ONE LIGHT'S MegaLights SAMPLES this frame (Common::Scalability::LightShadowMethod,
    // the light component's Shadow Method), after LowerShadowsForFrame: Auto is the frame's Visibility; RayQuery
    // only while the frame traces the ray query (its TLAS built), else the frame's Visibility; VirtualMaps only on a
    // device that runs them (RaylessVisibility vsm+screen), else RaylessVisibility; Screen always. PURE.
    [[nodiscard]] Common::Scalability::StochasticVisibility
    ResolveLightVisibility( Common::Scalability::LightShadowMethod requested, const RenderMethods& methods );

    // This frame's Shadows trace hardware rays: HardwareTraced, or Stochastic whose visibility is the ray query.
    [[nodiscard]] bool ShadowsTraceRays( const RenderMethods& methods );

    // THE VIEW PATH-TRACES this frame: GI and reflections both resolved to PathTraced (they are one integrator,
    // ResolveRenderMethods pairs them). The path tracer's image replaces the lit scene before post.
    [[nodiscard]] bool PathTraced( const RenderMethods& methods );

    // THE LOCAL LIGHTS' SHADOWS ARE VIRTUAL MAPS: Shadows resolved to VirtualMaps on a view that does not path-trace.
    // Every reader of a point or spot light's shadow picks its permutation by this one rule (DESERT_LOCAL_SHADOW_VSM:
    // the opaque composite, the forward / translucent cells, the terrain, the froxel fog, the surface cache's cards);
    // false = they read the local shadow atlas. PURE.
    [[nodiscard]] bool LocalShadowsVirtual( const RenderMethods& methods );

    // THE LOCAL LIGHTS HAVE VIRTUAL-SHADOW-MAP PAGES this frame: LocalShadowsVirtual, or Shadows Stochastic (not
    // path traced) with @p lightsOnVirtualMaps > 0 casting lights whose own source resolved to vsm+screen
    // (ResolveLightVisibility). Resolved once per view frame (SceneRenderer::AssignLocalShadowMaskSlots) into the
    // one value both the view's page passes and the surface cache's cards read (SceneRenderer::
    // LocalLightsReadVirtualPages), so the cards are lit through exactly the local shadows the updating view
    // built. PURE.
    [[nodiscard]] bool LocalLightsVirtualPages( const RenderMethods& methods, uint32_t lightsOnVirtualMaps );

    // WHETHER THIS DEVICE CAN PATH-TRACE AT ALL, whatever a view requests: empty when it can, else the reason a
    // PathTraced request is refused - the same walk and the same words as ResolveRenderMethods' Device /
    // DevicePipeline limit ("the device offers no ray query" / "... no ray tracing pipeline"). Reader: DesertCtl
    // `state device`, so a no-RT device names its path-tracing refusal even on a scene that never asked for it.
    // PURE.
    [[nodiscard]] std::string_view PathTracingRefusal( const Common::Scalability::CapabilityCatalog& catalog );

    // As LowerShadowsForFrame, for the path tracer: a path-traced view whose frame has no traceable scene (TLAS not
    // built) is lowered here to HardwareTraced on both axes with MethodLimit::FrameScene, before any pass is
    // declared, so the frame renders - and the overlay names - one decision. PURE.
    void LowerPathTracingForFrame( RenderMethods& methods, bool rayTracedSceneReady );

    // The tracer GI / reflections run this frame, one row each, only for an axis on a traced rung
    // (Common::Scalability::IsTracerRung): "GI tracer: Hardware", or "GI tracer: Software (<the limit that stopped
    // hardware rays>)" - the device ("emulated RT: ..." / "the device offers no ray query"), the machine's ceiling
    // ("Scalability GlobalIllumination.Method is SoftwareTraced") or an override. ReportRenderMethods logs each
    // distinct row once.
    [[nodiscard]] std::vector<std::string> FormatTracers( const RenderMethods& methods );

    // One row per axis: "GI: ScreenSpace" or, lowered, "GI: HardwareTraced -> ScreenSpace (device: no ray query)",
    // the final gather's last when it has one ("Final gather: ReSTIR -> ScreenProbes (its program ...)").
    // The log line and the overlay print exactly these.
    [[nodiscard]] std::vector<std::string> FormatRenderMethods( const RenderMethods& methods );
    // Whether each row of FormatRenderMethods (same order, same count) is a lowered axis.
    [[nodiscard]] std::vector<bool> LoweredRenderMethods( const RenderMethods& methods );

    // Logs each LOWERED axis once per process (every SceneRenderer resolves its own view; one cause is one line,
    // not one per viewport and frame).
    void ReportRenderMethods( const RenderMethods& methods );
} // namespace Desert::Graphic

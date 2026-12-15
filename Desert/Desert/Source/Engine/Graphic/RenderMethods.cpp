#include "RenderMethods.hpp"

#include <Common/Core/Logger.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <format>
#include <mutex>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include <Common/Json/Detail/RflBridge.hpp>

namespace Desert::Graphic
{
    namespace
    {
        using namespace Common::Scalability;

        // What the device runs that a method may need: inline ray query and the ray tracing pipeline (two facts:
        // neither implies the other, and an emulated-RT device's catalog lists neither), fragment-stage stores
        // and atomics, the largest framebuffer / viewport side, and how it executes rays (the Device limit's
        // words).
        struct DeviceOffers
        {
            bool                   RayQuery        = false;
            bool                   Pipeline        = false;
            bool                   FragmentStores  = false;
            uint32_t               RenderArea      = 0;
            RayTracingAcceleration RayTracingAccel = RayTracingAcceleration::None;
        };

        [[nodiscard]] DeviceOffers OffersOf( const CapabilityCatalog& catalog )
        {
            return { .RayQuery = CapabilityCatalog::Offers( catalog.RayTracingModes, RayTracingMode::RayQuery ),
                     .Pipeline =
                          CapabilityCatalog::Offers( catalog.RayTracingModes, RayTracingMode::RayTracingPipeline ),
                     .FragmentStores  = catalog.FragmentStores,
                     .RenderArea      = catalog.MaxRenderArea,
                     .RayTracingAccel = catalog.RayTracingAccel };
        }

        // The program a view's renderer could not build for @p method, empty when every one it needs built.
        template <typename Method>
        [[nodiscard]] std::string_view RefusedProgram( std::span<const MethodRefusal<Method>> refusals,
                                                       Method                                 method )
        {
            const auto it =
                 std::find_if( refusals.begin(), refusals.end(),
                               [method]( const MethodRefusal<Method>& r ) { return r.Refused == method; } );
            return it == refusals.end() ? std::string_view{} : it->Program;
        }

        // Down the ladder from r.Effective past every method the device cannot run, the render path cannot feed,
        // this build does not implement or a renderer could not build a program for; the first limit met is
        // kept. The front (Off / CascadedMaps) is implemented, needs nothing and is never refused (its programs
        // failing is the renderer's initialisation error), so the walk always ends.
        template <typename Method>
        void WalkDown( ResolvedMethod<Method>& r, const DeviceOffers device, const bool gBuffer,
                       std::span<const MethodRefusal<Method>> refusals )
        {
            for ( ;; )
            {
                MethodLimit blocked = MethodLimit::None;
                if ( NeedsRayQuery( r.Effective ) && !device.RayQuery )
                    blocked = MethodLimit::Device;
                else if ( NeedsRayTracingPipeline( r.Effective ) && !device.Pipeline )
                    blocked = MethodLimit::DevicePipeline;
                else if ( NeedsFragmentStores( r.Effective ) && !device.FragmentStores )
                    blocked = MethodLimit::FragmentStores;
                else if ( NeedsRenderArea( r.Effective ) > device.RenderArea )
                    blocked = MethodLimit::RenderArea;
                else if ( NeedsGBuffer( r.Effective ) && !gBuffer )
                    blocked = MethodLimit::RenderPath;
                else if ( !IsImplemented( r.Effective ) )
                    blocked = MethodLimit::NotImplemented;
                else if ( const std::string_view program = RefusedProgram( refusals, r.Effective );
                          !program.empty() )
                {
                    blocked = MethodLimit::Program;
                    if ( r.Limit == MethodLimit::None )
                        r.Program = program;
                }
                if ( blocked == MethodLimit::None )
                    return;
                if ( r.Limit == MethodLimit::None )
                    r.Limit = blocked;
                r.Effective = static_cast<Method>( static_cast<int>( r.Effective ) - 1 );
            }
        }

        // The one rule, per axis: a Scalability LEVEL is a ceiling, min( request, ceiling ); an explicit machine
        // override of "<Group>.Method" is the user's choice and REPLACES the request (UE: the console variable set
        // by hand beats the post-process volume). Either way the result then walks down the ladder (the enum's
        // order): WalkDown, so an override still yields to the device, the render path and a refused program.
        // Shadows have no request family: the view's ShadowMethod is its own rung and names no tracer.
        [[nodiscard]] constexpr ShadowMethod LadderOf( const ShadowMethod method )
        {
            return method;
        }
        [[nodiscard]] constexpr bool IsTracedRequest( const GIRequest request )
        {
            return request == GIRequest::Traced;
        }
        [[nodiscard]] constexpr bool IsTracedRequest( const ReflectionRequest request )
        {
            return request == ReflectionRequest::Traced;
        }
        [[nodiscard]] constexpr bool IsTracedRequest( const ShadowMethod )
        {
            return false;
        }

        // A Traced request enters as HardwareTraced (LadderOf): the ceiling's traced rung and the device's rays
        // then decide the tracer through the same walk - SoftwareTraced is the rung below.
        template <typename Request, typename Method>
        ResolvedMethod<Method> ResolveAxis( Request request, Method ceiling, const bool overridden,
                                            const DeviceOffers device, const bool gBuffer,
                                            std::span<const MethodRefusal<Method>> refusals )
        {
            const Method           requested = LadderOf( request );
            ResolvedMethod<Method> r{ .Requested     = requested,
                                      .Ceiling       = ceiling,
                                      .Effective     = requested,
                                      .TracedRequest = IsTracedRequest( request ) };
            if ( overridden ? ceiling != requested : ceiling < requested )
            {
                r.Effective = ceiling;
                r.Limit     = overridden ? MethodLimit::Override : MethodLimit::Scalability;
            }
            WalkDown( r, device, gBuffer, refusals );
            return r;
        }

        [[nodiscard]] bool OverriddenIn( const ResolvedQuality& quality, const Parameter parameter )
        {
            return quality.Overridden[static_cast<std::size_t>( parameter )];
        }

        // The path tracer is ONE integrator for GI and reflections: an axis that resolved to PathTraced while the
        // other did not is lowered one step and walked on, naming the pair as its limit.
        template <typename Method>
        void LowerUnpairedPathTraced( ResolvedMethod<Method>& r, const DeviceOffers device, const bool gBuffer,
                                      std::span<const MethodRefusal<Method>> refusals )
        {
            if ( r.Effective != Method::PathTraced )
                return;
            r.Effective = static_cast<Method>( static_cast<int>( Method::PathTraced ) - 1 );
            // The pair IS the reason, whatever put this axis on PathTraced: an override that set it there is not
            // what lowered it ("GI: ScreenSpace -> HardwareTraced (machine override ... = PathTraced)" named the
            // override that asked for PathTraced as the cause of not getting it).
            r.Limit = MethodLimit::PathTracerPair;
            WalkDown( r, device, gBuffer, refusals );
        }

        // @p rayTracingAccel words the Device limit: an emulated-RT device has the extensions, so "no ray query"
        // would be wrong about it.
        std::string_view LimitText( MethodLimit limit, const RayTracingAcceleration rayTracingAccel,
                                    std::string_view scalabilityKey, std::string& scratch,
                                    std::string_view ceiling, std::string_view program )
        {
            switch ( limit )
            {
                case MethodLimit::None:
                    return {};
                case MethodLimit::Scalability:
                    scratch = std::format( "Scalability {} is {}", scalabilityKey, ceiling );
                    return scratch;
                case MethodLimit::Override:
                    scratch = std::format( "machine override {} = {}", scalabilityKey, ceiling );
                    return scratch;
                case MethodLimit::Device:
                    if ( rayTracingAccel == RayTracingAcceleration::Emulated )
                        return "emulated RT: the device traces rays on its shader cores, and traced methods run "
                               "on hardware RT only";
                    return "the device offers no ray query";
                case MethodLimit::DevicePipeline:
                    return "the device offers no ray tracing pipeline";
                case MethodLimit::PathTracerPair:
                    return "the path tracer integrates GI and reflections together; the other axis is not "
                           "PathTraced";
                case MethodLimit::RenderPath:
                    return "the forward render path has no G-buffer";
                case MethodLimit::NotImplemented:
                    return "not implemented in this build";
                case MethodLimit::FrameScene:
                    return "the view's ray-traced scene was not built this frame";
                case MethodLimit::FragmentStores:
                    return "the device offers no fragmentStoresAndAtomics";
                case MethodLimit::RenderArea:
                    scratch = std::format( "the device's framebuffer / viewport is below {0}x{0}",
                                           kVirtualShadowMapResolution );
                    return scratch;
                case MethodLimit::Program:
                    scratch = std::format( "its program '{}' did not build on this device", program );
                    return scratch;
                case MethodLimit::SoftwareTracer:
                    return "ReSTIR traces a hardware ray from the pixel; the GI tracer is software";
            }
            return {};
        }

        template <typename Method, std::size_t N>
        std::string FormatAxis( std::string_view label, std::string_view scalabilityKey,
                                const ResolvedMethod<Method>& m, const std::array<std::string_view, N>& names,
                                const RayTracingAcceleration rayTracingAccel )
        {
            const auto name = [&]( Method v ) { return names[static_cast<std::size_t>( v )]; };
            if ( !m.Lowered() )
                return std::format( "{}: {}", label, name( m.Effective ) );
            std::string            scratch;
            const std::string_view limit =
                 LimitText( m.Limit, rayTracingAccel, scalabilityKey, scratch, name( m.Ceiling ), m.Program );
            const std::string_view requested =
                 m.TracedRequest ? std::string_view( "Traced" ) : name( m.Requested );
            return std::format( "{}: {} -> {} ({})", label, requested, name( m.Effective ), limit );
        }

        // The axis' tracer row; empty when the axis is on no traced rung. Software names the first limit that
        // stopped hardware rays (the walk's Limit: a Traced request starts on HardwareTraced).
        template <typename Method, std::size_t N>
        std::string FormatTracer( std::string_view label, std::string_view scalabilityKey,
                                  const ResolvedMethod<Method>& m, const std::array<std::string_view, N>& names,
                                  const RayTracingAcceleration rayTracingAccel )
        {
            if ( !IsTracerRung( m.Effective ) )
                return {};
            const Tracer           tracer = TracerOf( m.Effective );
            const std::string_view tracerName = kTracerNames[static_cast<std::size_t>( tracer )];
            if ( tracer == Tracer::Hardware || m.Limit == MethodLimit::None )
                return std::format( "{} tracer: {}", label, tracerName );
            std::string            scratch;
            const std::string_view limit = LimitText( m.Limit, rayTracingAccel, scalabilityKey, scratch,
                                                      names[static_cast<std::size_t>( m.Ceiling )], m.Program );
            return std::format( "{} tracer: {} ({})", label, tracerName, limit );
        }

        constexpr std::string_view kGIKey          = "GlobalIllumination.Method";
        constexpr std::string_view kReflectionsKey = "Reflections.Method";
        constexpr std::string_view kShadowsKey     = "Shadows.Method";
        constexpr std::string_view kFinalGatherKey = "GlobalIllumination.FinalGather";
    } // namespace

    RenderMethods ResolveRenderMethods( const Core::PostProcessSettings& post, const ResolvedQuality& quality,
                                        const CapabilityCatalog& catalog, bool gBuffer,
                                        const ProgramRefusals& refusals )
    {
        const DeviceOffers device = OffersOf( catalog );
        RenderMethods      out;
        out.GlobalIllumination = ResolveAxis(
             post.GlobalIlluminationMethod, quality.As<GIMethod>( Parameter::GlobalIlluminationMethod ),
             OverriddenIn( quality, Parameter::GlobalIlluminationMethod ), device, gBuffer,
             std::span<const MethodRefusal<GIMethod>>( refusals.GlobalIllumination ) );
        out.Reflections =
             ResolveAxis( post.ReflectionsMethod, quality.As<ReflectionMethod>( Parameter::ReflectionsMethod ),
                          OverriddenIn( quality, Parameter::ReflectionsMethod ), device, gBuffer,
                          std::span<const MethodRefusal<ReflectionMethod>>( refusals.Reflections ) );
        if ( ( out.GlobalIllumination.Effective == GIMethod::PathTraced ) !=
             ( out.Reflections.Effective == ReflectionMethod::PathTraced ) )
        {
            LowerUnpairedPathTraced( out.GlobalIllumination, device, gBuffer,
                                     std::span<const MethodRefusal<GIMethod>>( refusals.GlobalIllumination ) );
            LowerUnpairedPathTraced( out.Reflections, device, gBuffer,
                                     std::span<const MethodRefusal<ReflectionMethod>>( refusals.Reflections ) );
        }
        out.Shadows = ResolveAxis( post.ShadowsMethod, quality.As<ShadowMethod>( Parameter::ShadowsMethod ),
                                   OverriddenIn( quality, Parameter::ShadowsMethod ), device, gBuffer,
                                   std::span<const MethodRefusal<ShadowMethod>>( refusals.Shadows ) );
        // Stochastic's visibility source, down the same order as the methods: the ray query, else what VirtualMaps
        // needs (the virtual map's pages), else the screen trace, which needs nothing but the G-buffer.
        const bool virtualMaps = device.FragmentStores &&
                                 device.RenderArea >= NeedsRenderArea( ShadowMethod::VirtualMaps ) &&
                                 RefusedProgram( std::span<const MethodRefusal<ShadowMethod>>( refusals.Shadows ),
                                                 ShadowMethod::VirtualMaps )
                                      .empty();
        out.RaylessVisibility = virtualMaps ? StochasticVisibility::VirtualMapsAndScreen : StochasticVisibility::Screen;
        out.DeviceVisibility  = device.RayQuery ? StochasticVisibility::RayQuery : out.RaylessVisibility;
        out.Visibility        = out.DeviceVisibility;
        out.ContactShadows       = post.ContactShadows && kContactShadowsImplemented;
        out.DistanceFieldShadows = post.DistanceFieldShadows && kDistanceFieldShadowsImplemented;
        out.RayTracingAccel      = device.RayTracingAccel;
        return out;
    }

    void LowerShadowsForFrame( RenderMethods& methods, const bool rayTracedSceneReady )
    {
        methods.Visibility = methods.DeviceVisibility;
        if ( rayTracedSceneReady )
            return;
        if ( methods.Shadows.Effective == ShadowMethod::Stochastic )
        {
            // MegaLights runs without rays: the frame's samples test the rayless source (the overlay row names it).
            methods.Visibility = methods.RaylessVisibility;
            return;
        }
        if ( !NeedsRayQuery( methods.Shadows.Effective ) )
            return;
        methods.Shadows.Effective = ShadowMethod::CascadedMaps;
        if ( methods.Shadows.Limit == MethodLimit::None )
            methods.Shadows.Limit = MethodLimit::FrameScene;
    }

    StochasticVisibility ResolveLightVisibility( const LightShadowMethod requested, const RenderMethods& methods )
    {
        switch ( requested )
        {
        case LightShadowMethod::Auto:
            return methods.Visibility;
        case LightShadowMethod::RayQuery:
            return methods.Visibility == StochasticVisibility::RayQuery ? StochasticVisibility::RayQuery
                                                                         : methods.Visibility;
        case LightShadowMethod::VirtualMaps:
            return methods.RaylessVisibility == StochasticVisibility::VirtualMapsAndScreen
                        ? StochasticVisibility::VirtualMapsAndScreen
                        : methods.RaylessVisibility;
        case LightShadowMethod::Screen:
            return StochasticVisibility::Screen;
        }
        return methods.Visibility;
    }

    bool ShadowsTraceRays( const RenderMethods& methods )
    {
        return NeedsRayQuery( methods.Shadows.Effective ) ||
               ( methods.Shadows.Effective == ShadowMethod::Stochastic &&
                 methods.Visibility == StochasticVisibility::RayQuery );
    }

    bool PathTraced( const RenderMethods& methods )
    {
        return methods.GlobalIllumination.Effective == GIMethod::PathTraced &&
               methods.Reflections.Effective == ReflectionMethod::PathTraced;
    }

    bool LocalShadowsVirtual( const RenderMethods& methods )
    {
        return methods.Shadows.Effective == ShadowMethod::VirtualMaps && !PathTraced( methods );
    }

    bool LocalLightsVirtualPages( const RenderMethods& methods, const uint32_t lightsOnVirtualMaps )
    {
        return LocalShadowsVirtual( methods ) || ( methods.Shadows.Effective == ShadowMethod::Stochastic &&
                                                   !PathTraced( methods ) && lightsOnVirtualMaps > 0u );
    }

    std::string_view PathTracingRefusal( const CapabilityCatalog& catalog )
    {
        // WalkDown's device checks, in its order, on the PathTraced rung.
        const DeviceOffers device = OffersOf( catalog );
        std::string        unused;
        if ( NeedsRayQuery( GIMethod::PathTraced ) && !device.RayQuery )
            return LimitText( MethodLimit::Device, device.RayTracingAccel, kGIKey, unused, {}, {} );
        if ( NeedsRayTracingPipeline( GIMethod::PathTraced ) && !device.Pipeline )
            return LimitText( MethodLimit::DevicePipeline, device.RayTracingAccel, kGIKey, unused, {}, {} );
        return {};
    }

    void LowerPathTracingForFrame( RenderMethods& methods, const bool rayTracedSceneReady )
    {
        if ( rayTracedSceneReady || !PathTraced( methods ) )
            return;
        methods.GlobalIllumination.Effective = GIMethod::HardwareTraced;
        methods.Reflections.Effective        = ReflectionMethod::HardwareTraced;
        if ( methods.GlobalIllumination.Limit == MethodLimit::None )
            methods.GlobalIllumination.Limit = MethodLimit::FrameScene;
        if ( methods.Reflections.Limit == MethodLimit::None )
            methods.Reflections.Limit = MethodLimit::FrameScene;
    }

    void ResolveFinalGather( RenderMethods& methods, const ScreenProbeGatherMethod requested,
                             const bool screenProbes, const bool reSTIRRuns, const ProgramRefusals& refusals )
    {
        methods.FinalGather.reset();
        if ( !screenProbes )
            return;
        ResolvedMethod<ScreenProbeGatherMethod> r{ .Requested = requested, .Ceiling = requested, .Effective = requested };
        if ( r.Effective == ScreenProbeGatherMethod::ReSTIR )
        {
            if ( !reSTIRRuns )
                r.Limit = MethodLimit::SoftwareTracer;
            else if ( const std::string_view program =
                           RefusedProgram( std::span<const MethodRefusal<ScreenProbeGatherMethod>>( refusals.FinalGather ),
                                           ScreenProbeGatherMethod::ReSTIR );
                      !program.empty() )
            {
                r.Limit   = MethodLimit::Program;
                r.Program = program;
            }
            if ( r.Limit != MethodLimit::None )
                r.Effective = ScreenProbeGatherMethod::ScreenProbes;
        }
        methods.FinalGather = r;
    }

    bool ReSTIRGathers( const RenderMethods& methods )
    {
        return methods.FinalGather && methods.FinalGather->Effective == ScreenProbeGatherMethod::ReSTIR;
    }

    std::vector<std::string> FormatTracers( const RenderMethods& methods )
    {
        std::vector<std::string> rows;
        for ( std::string row : { FormatTracer( "GI", kGIKey, methods.GlobalIllumination, kGIMethodNames,
                                                methods.RayTracingAccel ),
                                  FormatTracer( "Reflections", kReflectionsKey, methods.Reflections,
                                                kReflectionMethodNames, methods.RayTracingAccel ) } )
            if ( !row.empty() )
                rows.push_back( std::move( row ) );
        return rows;
    }

    std::vector<std::string> FormatRenderMethods( const RenderMethods& methods )
    {
        std::vector<std::string> rows{ FormatAxis( "GI", kGIKey, methods.GlobalIllumination, kGIMethodNames, methods.RayTracingAccel ),
                 FormatAxis( "Reflections", kReflectionsKey, methods.Reflections, kReflectionMethodNames,
                             methods.RayTracingAccel ),
                 FormatAxis( "Shadows", kShadowsKey, methods.Shadows, kShadowMethodNames,
                             methods.RayTracingAccel ) +
                      ( methods.Shadows.Effective == ShadowMethod::Stochastic
                             ? std::format( " (visibility {})",
                                            kStochasticVisibilityNames[static_cast<std::size_t>( methods.Visibility )] )
                             : std::string{} ) };
        if ( methods.FinalGather )
            rows.push_back( FormatAxis( "Final gather", kFinalGatherKey, *methods.FinalGather,
                                        kScreenProbeGatherMethodNames, methods.RayTracingAccel ) );
        return rows;
    }

    std::vector<bool> LoweredRenderMethods( const RenderMethods& methods )
    {
        std::vector<bool> lowered{ methods.GlobalIllumination.Lowered(), methods.Reflections.Lowered(),
                                   methods.Shadows.Lowered() };
        if ( methods.FinalGather )
            lowered.push_back( methods.FinalGather->Lowered() );
        return lowered;
    }

    void ReportRenderMethods( const RenderMethods& methods )
    {
        // Process-wide: several SceneRenderers resolve the same downgrade, and it is still one cause.
        static std::mutex            s_Mutex;
        static std::set<std::string> s_Logged;

        // The tracer is stated whether or not anything was lowered: hardware rays on an RTX are the answer a run
        // checks as much as software rays on a GTX (one line per distinct row, process-wide).
        const std::vector<std::string> tracers = FormatTracers( methods );
        const std::vector<bool> lowered = LoweredRenderMethods( methods );
        const std::lock_guard   lock( s_Mutex );
        for ( const std::string& tracer : tracers )
            if ( s_Logged.insert( tracer ).second )
                LOG_INFO( "[RenderMethods] {}", tracer );
        if ( std::find( lowered.begin(), lowered.end(), true ) == lowered.end() )
            return;
        const std::vector<std::string> rows = FormatRenderMethods( methods );
        for ( std::size_t i = 0; i < rows.size(); ++i )
            if ( lowered[i] && s_Logged.insert( rows[i] ).second )
                LOG_WARN( "[RenderMethods] {}", rows[i] );
    }
} // namespace Desert::Graphic

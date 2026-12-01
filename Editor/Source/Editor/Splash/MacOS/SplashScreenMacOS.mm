// The macOS splash. See SplashScreen.hpp for why it is a native window and why this arrangement.
//
// THE ONE RULE THIS FILE LIVES BY: after `Show` returns, nothing here needs the main thread's run loop.
// The window is created and ordered front on the main thread (AppKit's requirement), and every later
// change — the picture, the status text, the bar — is a Core Animation layer property set on the
// splash's own thread inside an explicit `[CATransaction begin] ... commit` followed by `flush`. That
// pushes the change to WindowServer, which composites it whether or not the application ever returns to
// its event loop. An IMPLICIT transaction (a property set with no begin/commit) is committed only at the
// end of a run-loop turn, and the splash's thread has no run loop: measured with the probe described in
// SplashScreen.hpp, the implicit form never reached the screen at all.
//
// THE TEXT IS PULLED, NOT PUSHED (STARTUP-PROGRESS, R6). The splash's thread samples the start's progress
// (`Desert::Core::StartupProgress::Sample`) every kSamplePeriod and sets the layers from it, so the phase, the
// running items with their ages, the time left and the bar move while the main thread is blocked inside one
// long call. The thread is the progress's only sampler, as `Sample` requires.
//
// Manual retain/release: this target is not built with -fobjc-arc (neither is Common's MacOS code).

#include <Common/Core/EngineThread.hpp>
#include <Editor/Core/StartupRecord.hpp>
#include <Editor/Splash/SplashControls.hpp>
#include <Editor/Splash/SplashImage.hpp>
#include <Editor/Splash/SplashLayout.hpp>
#include <Editor/Splash/SplashScreen.hpp>

#include <Common/Core/Logger.hpp>

#include <stb_image/stb_image_write.h>

#import <AppKit/AppKit.h>
#import <CoreText/CoreText.h>
#import <QuartzCore/QuartzCore.h>


#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

// A patch of the splash a mouse-down cannot drag the window by: the two buttons. Everything else of the
// splash moves the window (movableByWindowBackground), the way the editor's title bar does.
@interface DesertSplashButtonArea : NSView
@end
@implementation DesertSplashButtonArea
- (BOOL)mouseDownCanMoveWindow
{
    return NO;
}
@end

namespace Desert::Editor::Splash
{
    namespace
    {
        CGColorRef MakeColour( const CGFloat r, const CGFloat g, const CGFloat b, const CGFloat a )
        {
            return CGColorCreateSRGB( r, g, b, a );
        }

        CGRect ToCG( const Rect& rect )
        {
            return CGRectMake( rect.X, rect.Y, rect.W, rect.H );
        }

        // A text layer for one line of the live text, with the soft dark shadow under it that keeps small
        // white type legible over the brightest part of the sky.
        CATextLayer* MakeTextLayer( CALayer* parent, NSFont* font, const CGFloat alpha, NSString* alignment,
                                    const CGFloat scale )
        {
            CATextLayer* layer    = [[CATextLayer alloc] init];
            layer.font            = (__bridge CFTypeRef)font;
            layer.fontSize        = font.pointSize;
            CGColorRef colour     = MakeColour( 1, 1, 1, alpha );
            layer.foregroundColor = colour;
            CGColorRelease( colour );
            layer.alignmentMode  = alignment;
            layer.truncationMode = kCATruncationEnd;
            layer.contentsScale  = scale;
            CGColorRef shadow    = MakeColour( 0, 0, 0, 1 );
            layer.shadowColor    = shadow;
            CGColorRelease( shadow );
            layer.shadowOpacity = 0.55f;
            layer.shadowRadius  = 3.0;
            layer.shadowOffset  = CGSizeMake( 0, -1 );
            [parent addSublayer:layer];
            return layer; // +1, released in the destructor
        }

        NSString* ToNS( const std::string& text )
        {
            NSString* string = [NSString stringWithUTF8String:text.c_str()];
            return ( string != nullptr ) ? string : @"";
        }

        // The editor's icon font, loaded from its file (it is not installed in the system). Null, and said
        // once, when the file is missing: the buttons then draw the system font's closest characters.
        CTFontRef LoadIconFont( const CGFloat size )
        {
            NSURL* const url = [NSURL fileURLWithPath:ToNS( UI::IconFontFile().string() )];
            // The toll-free bridge NSURL -> CFURLRef has no C++ cast spelling.
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-cstyle-cast)
            CFArrayRef descriptors = CTFontManagerCreateFontDescriptorsFromURL( (__bridge CFURLRef)url );
            CTFontRef  font        = nullptr;
            if ( descriptors != nullptr && CFArrayGetCount( descriptors ) > 0 )
                font = CTFontCreateWithFontDescriptor(
                     static_cast<CTFontDescriptorRef>( CFArrayGetValueAtIndex( descriptors, 0 ) ), size, nullptr );
            if ( descriptors != nullptr )
                CFRelease( descriptors );
            if ( font == nullptr )
                LOG_WARN( "[Splash] icon font '{}' could not be read; the window buttons draw system characters",
                          UI::IconFontFile().string() );
            return font; // +1 or null
        }

        void SetFill( CALayer* layer, const UI::ButtonColour& colour )
        {
            CGColorRef fill       = MakeColour( colour.R, colour.G, colour.B, colour.A );
            layer.backgroundColor = fill;
            CGColorRelease( fill );
        }

        // Where the pointer is and whether its left button is down, asked of the window server rather than
        // of the event stream: the event stream is the main thread's, and the main thread is loading.
        struct Pointer
        {
            CGPoint Location{};
            bool    Down = false;
        };
        Pointer ReadPointer()
        {
            Pointer    pointer;
            CGEventRef event = CGEventCreate( nullptr );
            if ( event != nullptr )
            {
                pointer.Location = CGEventGetLocation( event );
                CFRelease( event );
            }
            pointer.Down = CGEventSourceButtonState( kCGEventSourceStateCombinedSessionState, kCGMouseButtonLeft );
            return pointer;
        }

        // The window's frame as the window server has it now — top-origin, points — including every move a
        // drag made since. Nothing when it is not on screen (minimized).
        std::optional<CGRect> OnScreenBounds( const CGWindowID window )
        {
            // CGWindowListCreateDescriptionFromArray takes the window ids stored AS the array's pointer values.
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast,performance-no-int-to-ptr)
            const void*           ids[] = { reinterpret_cast<const void*>( static_cast<uintptr_t>( window ) ) };
            CFArrayRef            list  = CFArrayCreate( nullptr, ids, 1, nullptr );
            CFArrayRef            info  = CGWindowListCreateDescriptionFromArray( list );
            std::optional<CGRect> bounds;
            if ( info != nullptr && CFArrayGetCount( info ) > 0 )
            {
                const auto* entry = static_cast<CFDictionaryRef>( CFArrayGetValueAtIndex( info, 0 ) );
                const auto* onScreen =
                     static_cast<CFBooleanRef>( CFDictionaryGetValue( entry, kCGWindowIsOnscreen ) );
                const auto* rect = static_cast<CFDictionaryRef>( CFDictionaryGetValue( entry, kCGWindowBounds ) );
                CGRect      frame{};
                if ( onScreen != nullptr && CFBooleanGetValue( onScreen ) != 0 && rect != nullptr &&
                     CGRectMakeWithDictionaryRepresentation( rect, &frame ) )
                    bounds = frame;
            }
            if ( info != nullptr )
                CFRelease( info );
            CFRelease( list );
            return bounds;
        }
    } // namespace

    class SplashScreenMacOS final : public SplashScreen
    {
    public:
        SplashScreenMacOS( const SplashContent& content, std::shared_ptr<Desert::Core::StartupProgress> progress )
            : m_CookedImage( content.CookedImage ), m_CaptureDir( content.CaptureDir ),
              m_Progress( std::move( progress ) )
        {
            [NSApplication sharedApplication];
            // The same policy GLFW sets a moment later. Without it a process started from a terminal is a
            // background app, and its first window is ordered in behind the terminal.
            [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
            // A bare executable has no bundle, so the Dock would show the generic "exec" icon. A missing
            // file keeps that generic icon and says so once; it is not a reason to stop the start.
            if ( NSImage* const icon = [[NSImage alloc] initWithContentsOfFile:ToNS( AppIconFile().string() )] )
                [NSApp setApplicationIconImage:icon];
            else
                LOG_WARN( "[Splash] application icon '{}' not found; the Dock keeps the generic icon",
                          AppIconFile().string() );

            NSScreen* const screen = [NSScreen mainScreen];
            const NSRect    visible =
                 ( screen != nullptr ) ? screen.visibleFrame : NSMakeRect( 0, 0, kWidth, kHeight );
            const CGFloat backing = ( screen != nullptr ) ? screen.backingScaleFactor : 2.0;
            const CGFloat fit     = FitScale( (float)visible.size.width, (float)visible.size.height );
            // One device pixel of the bar, for the progress's bar regulator (the sampling thread reads it).
            m_MinVisibleStep = BarMinVisibleStep( static_cast<float>( fit * backing ) );
            const CGFloat w       = kWidth * fit;
            const CGFloat h       = kHeight * fit;
            const NSRect  frame   = NSMakeRect( visible.origin.x + ( visible.size.width - w ) * 0.5,
                                                visible.origin.y + ( visible.size.height - h ) * 0.5, w, h );

            m_Window                    = [[NSWindow alloc]
                 initWithContentRect:frame
                           styleMask:NSWindowStyleMaskBorderless | NSWindowStyleMaskMiniaturizable
                             backing:NSBackingStoreBuffered
                               defer:NO];
            m_Window.releasedWhenClosed = NO;
            m_Window.opaque             = NO;
            m_Window.backgroundColor    = [NSColor clearColor];
            m_Window.hasShadow          = YES;
            // A normal window: brought to the front once as it appears (orderFrontRegardless below), then it
            // stacks like any other — the owner switches to other windows while the editor loads, and a
            // floating splash stayed above all of them.
            m_Window.level = NSNormalWindowLevel;
            m_Window.title = @"Desert Engine";
            // Moved by its background, as the editor's title bar moves the editor. The drag is the window
            // server's once AppKit has handed it the draggable region, so it does not wait on the loading
            // main thread either.
            m_Window.movableByWindowBackground = YES;
            m_Fit                              = fit;

            NSView* view    = m_Window.contentView;
            view.wantsLayer = YES;

            [CATransaction begin];
            [CATransaction setDisableActions:YES];

            // The design is laid out once, in its own 1200x675 points, inside a container that is scaled
            // as one picture to the window: FitScale is the only place the screen size enters.
            m_Root                 = [[CALayer alloc] init];
            m_Root.anchorPoint     = CGPointZero;
            m_Root.bounds          = CGRectMake( 0, 0, kWidth, kHeight );
            m_Root.position        = CGPointZero;
            m_Root.affineTransform = CGAffineTransformMakeScale( fit, fit );
            m_Root.masksToBounds   = YES;
            m_Root.cornerRadius    = 10.0;
            // The plain dark background is what shows when there is no cooked picture yet (first run on a
            // fresh clone), and under the picture's first frame while it decodes.
            CGColorRef dark        = MakeColour( 0.08, 0.075, 0.07, 1 );
            m_Root.backgroundColor = dark;
            CGColorRelease( dark );
            [view.layer addSublayer:m_Root];

            m_Image                 = [[CALayer alloc] init];
            m_Image.frame           = CGRectMake( 0, 0, kWidth, kHeight );
            m_Image.contentsGravity = kCAGravityResizeAspectFill;
            [m_Root addSublayer:m_Image];

            const CGFloat scale = backing * fit;
            m_Project =
                 MakeTextLayer( m_Root, [NSFont systemFontOfSize:kProjectFontSize weight:NSFontWeightSemibold],
                                1.0, kCAAlignmentLeft, scale );
            m_Version =
                 MakeTextLayer( m_Root, [NSFont systemFontOfSize:kVersionFontSize weight:NSFontWeightRegular],
                                kStageAlpha, kCAAlignmentRight, scale );
            m_Stage   = MakeTextLayer( m_Root, [NSFont systemFontOfSize:kStageFontSize weight:NSFontWeightRegular],
                                       kStageAlpha, kCAAlignmentLeft, scale );
            m_Percent = MakeTextLayer( m_Root,
                                       [NSFont monospacedDigitSystemFontOfSize:kPercentFontSize
                                                                        weight:NSFontWeightRegular],
                                       kStageAlpha, kCAAlignmentRight, scale );
            m_Item    = MakeTextLayer( m_Root, [NSFont systemFontOfSize:kItemFontSize weight:NSFontWeightRegular],
                                       kItemAlpha, kCAAlignmentLeft, scale );
            m_Time    = MakeTextLayer( m_Root,
                                       [NSFont monospacedDigitSystemFontOfSize:kTimeFontSize
                                                                        weight:NSFontWeightRegular],
                                       kLogAlpha, kCAAlignmentRight, scale );

            // The detail log: its backing first, so the lines are drawn over it. Hidden while the log is empty.
            m_LogPanel                 = [[CALayer alloc] init];
            CGColorRef panel           = MakeColour( 0, 0, 0, kLogPanelAlpha );
            m_LogPanel.backgroundColor = panel;
            CGColorRelease( panel );
            m_LogPanel.cornerRadius = kLogPanelRadius;
            m_LogPanel.hidden       = YES;
            [m_Root addSublayer:m_LogPanel];
            for ( CATextLayer*& line : m_LogLines )
                line = MakeTextLayer( m_Root, [NSFont systemFontOfSize:kLogFontSize weight:NSFontWeightRegular],
                                      kLogAlpha, kCAAlignmentLeft, scale );

            m_Track                 = [[CALayer alloc] init];
            CGColorRef track        = MakeColour( 1, 1, 1, kBarTrackAlpha );
            m_Track.backgroundColor = track;
            CGColorRelease( track );
            [m_Root addSublayer:m_Track];

            m_Fill                 = [[CALayer alloc] init];
            CGColorRef sand        = MakeColour( kBarFillRed, kBarFillGreen, kBarFillBlue, 1 );
            m_Fill.backgroundColor = sand;
            CGColorRelease( sand );
            [m_Root addSublayer:m_Fill];

            // THE WINDOW BUTTONS: the editor frame's minimize and close, same squares, colours and glyphs
            // (WindowButtonStyle.hpp), in the splash's top-right corner.
            CTFontRef iconFont = LoadIconFont( kButtonGlyphSize );
            for ( const SplashButton button : { SplashButton::Minimize, SplashButton::Close } )
            {
                const Rect     rect      = ButtonRect( button );
                CALayer* const square    = [[CALayer alloc] init];
                square.frame             = ToCG( rect );
                CATextLayer* const glyph = [[CATextLayer alloc] init];
                const bool         close = button == SplashButton::Close;
                glyph.font               = iconFont != nullptr ? (CFTypeRef)iconFont
                                                               : (__bridge CFTypeRef)[NSFont systemFontOfSize:kButtonGlyphSize];
                glyph.fontSize           = kButtonGlyphSize;
                if ( iconFont != nullptr )
                    glyph.string = ToNS( close ? UI::kCloseGlyph : UI::kMinimizeGlyph );
                else
                    glyph.string = close ? @"\u2715" : @"\u2013";
                glyph.alignmentMode   = kCAAlignmentCenter;
                glyph.contentsScale   = scale;
                CGColorRef white      = MakeColour( 1, 1, 1, 0.9 );
                glyph.foregroundColor = white;
                CGColorRelease( white );
                const CGFloat line = LineHeight( kButtonGlyphSize );
                glyph.frame        = CGRectMake( 0, ( rect.H - line ) * 0.5, rect.W, line );
                [square addSublayer:glyph];
                [m_Root addSublayer:square];
                m_ButtonSquares[close ? 1 : 0] = square;
                m_ButtonGlyphs[close ? 1 : 0]  = glyph;

                NSView* const area = [[DesertSplashButtonArea alloc]
                     initWithFrame:NSMakeRect( rect.X * fit, rect.Y * fit, rect.W * fit, rect.H * fit )];
                [view addSubview:area];
                [area release];
            }
            if ( iconFont != nullptr )
                CFRelease( iconFont );

            m_Project.string = ToNS( content.ProjectName );
            m_Version.string = ToNS( content.Version );
            // Not sampled here: the splash's thread is the progress's only sampler. Its first sample comes
            // within kSamplePeriod of the thread's start.
            ApplyStatus( Desert::Core::StartupView{} );

            // The fade is handed to Core Animation whole: its render server runs it on its own clock.
            CABasicAnimation* fadeIn = [CABasicAnimation animationWithKeyPath:@"opacity"];
            fadeIn.fromValue         = @0.0;
            fadeIn.toValue           = @1.0;
            fadeIn.duration          = kFadeInSeconds;
            [m_Root addAnimation:fadeIn forKey:@"fade-in"];

            [CATransaction commit];

            [m_Window orderFrontRegardless];
            [CATransaction flush];

            // HOW EARLY, measured from the kernel's own record of when this process began — the one clock
            // that includes the loader and the static initialisers (Editor/Core/StartupRecord.hpp, one copy).
            if ( const auto started = ProcessStartTime() )
            {
                LOG_INFO( "[Splash] on screen {:.0f} ms after the process started",
                          std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() -
                                                                     started.GetValue() )
                               .count() );
            }
            else
            {
                LOG_WARN( "[Splash] on screen; the process start could not be read ({})", started.GetError() );
            }

            OpenCapture();
            m_WindowId = static_cast<CGWindowID>( m_Window.windowNumber );
            m_Thread   = Common::StartEngineThread( "Splash Screen", Common::ThreadPriority::Normal,
                                                  [this]() noexcept { Run(); } );
        }

        ~SplashScreenMacOS() override
        {
            Close();
        }

        // On the main thread, which is where AppKit wants a window minimized: a minimize clicked while the
        // main thread was inside a long call is carried out the next time the start pumps.
        void PumpMainThread() override
        {
            MinimizeIfAsked( m_Window, m_MinimizeAsked );
        }

        void Close() override
        {
            if ( m_Closed )
                return;
            m_Closed = true;

            {
                const std::lock_guard<std::mutex> lock( m_Mutex );
                m_Stop = true;
            }
            m_Wake.notify_one();
            if ( m_Thread.joinable() )
                m_Thread.join();

            // THE CROSSFADE: the editor's window is already shown underneath, so fading the splash's layers
            // out reveals it. The window itself is ordered out once the fade is over, by the main run loop
            // that the editor pumps every frame (glfwPollEvents) — not by sleeping here, which would
            // freeze the editor that just appeared for the length of the fade.
            [CATransaction begin];
            CABasicAnimation* fadeOut = [CABasicAnimation animationWithKeyPath:@"opacity"];
            fadeOut.fromValue         = @1.0;
            fadeOut.toValue           = @0.0;
            fadeOut.duration          = kFadeOutSeconds;
            m_Root.opacity            = 0.0f;
            [m_Root addAnimation:fadeOut forKey:@"fade-out"];
            [CATransaction commit];
            [CATransaction flush];
            // The delayed perform retains the window until it has run, so the release below is safe.
            [m_Window performSelector:@selector( orderOut: ) withObject:nil afterDelay:kFadeOutSeconds];

            for ( CALayer* const layer :
                  { (CALayer*)m_Project, (CALayer*)m_Version, (CALayer*)m_Stage, (CALayer*)m_Percent,
                    (CALayer*)m_Item, m_Track, m_Fill, m_Image, (CALayer*)m_ButtonGlyphs[0],
                    (CALayer*)m_ButtonGlyphs[1], m_ButtonSquares[0], m_ButtonSquares[1], (CALayer*)m_Time,
                    m_LogPanel } )
                [layer release];
            for ( CATextLayer* const line : m_LogLines )
                [line release];
            [m_Root release];
            [m_Window release];
            m_Window = nil;
        }

    private:
        static void MinimizeIfAsked( NSWindow* window, const std::shared_ptr<std::atomic<bool>>& asked )
        {
            if ( window != nil && asked->exchange( false ) )
                [window miniaturize:nil];
        }

        // One look at the pointer, on the splash's thread: hover and pressed colours, and a click on
        // either button. Returns whether anything visible changed.
        bool TrackPointer()
        {
            const Pointer pointer = ReadPointer();
            SplashButton  under   = SplashButton::None;
            if ( const auto bounds = OnScreenBounds( m_WindowId ) )
            {
                const DesignPoint at =
                     ScreenToDesign( (float)pointer.Location.x, (float)pointer.Location.y, (float)bounds->origin.x,
                                     (float)bounds->origin.y, (float)m_Fit );
                under = HitTestButtons( at.X, at.Y );
            }
            const SplashButton before[2] = { m_Buttons.Hovered(), m_Buttons.Pressed() };
            const SplashButton clicked   = m_Buttons.Update( under, pointer.Down );
            if ( clicked == SplashButton::Close && !m_Progress->StopRequested() )
            {
                // The start's one stop flag: the long calls ask it between their items.
                LOG_INFO( "[Splash] close clicked; the editor stops loading and exits" );
                m_Progress->RequestStop();
            }
            else if ( clicked == SplashButton::Minimize )
            {
                m_MinimizeAsked->store( true );
                // And through the main queue too, which the main run loop drains whenever the editor
                // pumps events between stages; whichever comes first minimizes, the other finds nothing.
                NSWindow* const window = m_Window;
                auto            asked  = m_MinimizeAsked;
                [window retain];
                dispatch_async( dispatch_get_main_queue(), ^{
                  MinimizeIfAsked( window, asked );
                  [window release];
                } );
            }
            return clicked == SplashButton::Close || before[0] != m_Buttons.Hovered() ||
                   before[1] != m_Buttons.Pressed();
        }

        // Called inside a transaction the caller owns.
        void ApplyButtons()
        {
            SetFill( m_ButtonSquares[0], ButtonFill( SplashButton::Minimize, m_Buttons ) );
            SetFill( m_ButtonSquares[1], ButtonFill( SplashButton::Close, m_Buttons ) );
        }

        // Called inside a transaction the caller owns.
        void ApplyStatus( const Desert::Core::StartupView& view )
        {
            const Layout layout = ComputeLayout( view.Fraction );
            m_Project.frame     = ToCG( layout.Project );
            m_Version.frame     = ToCG( layout.Version );
            m_Stage.frame       = ToCG( layout.Stage );
            m_Percent.frame     = ToCG( layout.Percent );
            m_Item.frame        = ToCG( layout.Item );
            m_Time.frame        = ToCG( layout.Time );
            m_Track.frame       = ToCG( layout.BarTrack );
            m_Fill.frame        = ToCG( layout.BarFill );
            m_LogPanel.frame    = ToCG( layout.LogPanel );
            m_LogPanel.hidden   = view.Log.empty() ? YES : NO;
            for ( std::size_t row = 0; row < kLogLines; ++row )
            {
                m_LogLines[row].frame  = ToCG( layout.LogLines[row] );
                m_LogLines[row].string = ToNS( LogRowText( view, row ) );
            }
            m_Stage.string   = ToNS( StageText( view ) );
            m_Item.string    = ToNS( ItemText( view ) );
            m_Percent.string = ToNS( PercentText( view ) );
            m_Time.string    = ToNS( TimeText( view ) );
        }

        // --splash-capture: the folder and the CSV are made before the splash's thread starts, so a refusal
        // is said once and the start goes on without the capture.
        void OpenCapture()
        {
            if ( m_CaptureDir.empty() )
                return;
            std::error_code error;
            std::filesystem::create_directories( m_CaptureDir, error );
            if ( error )
            {
                LOG_WARN( "[Splash] capture folder '{}' could not be made ({}); the splash is not captured",
                          m_CaptureDir.string(), error.message() );
                return;
            }
            const std::filesystem::path csv = m_CaptureDir / "progress.csv";
            m_Csv.open( csv, std::ios::out | std::ios::trunc );
            if ( !m_Csv )
            {
                LOG_WARN( "[Splash] '{}' could not be opened for writing; the splash is not captured", csv.string() );
                return;
            }
            m_Csv << kCaptureCsvHeader << '\n';
            m_Capturing = true;
            LOG_INFO( "[Splash] capturing into '{}' (splash-<ms>.png every {} ms, progress.csv per sample)",
                      m_CaptureDir.string(), kCapturePeriodMs );
        }

        // --splash-capture: the layer tree at its design size (1200x675 points, one pixel each) as
        // splash-<ms>.png once per kCapturePeriodMs, <ms> since the process started. Rendered from the
        // layers' model values, so the fade in is not in it.
        void CaptureIfDue( const Desert::Core::StartupView& view )
        {
            const auto atMs = static_cast<int64_t>( view.ElapsedSeconds * 1000.0 );
            if ( m_LastCaptureMs >= 0 && atMs - m_LastCaptureMs < kCapturePeriodMs )
                return;
            m_LastCaptureMs = atMs;
            m_Csv.flush();

            const int                  w = static_cast<int>( kWidth );
            const int                  h = static_cast<int>( kHeight );
            std::vector<unsigned char> pixels( static_cast<std::size_t>( w ) * static_cast<std::size_t>( h ) * 4u );
            CGColorSpaceRef            space   = CGColorSpaceCreateWithName( kCGColorSpaceSRGB );
            CGContextRef               context = CGBitmapContextCreate(
                 pixels.data(), static_cast<size_t>( w ), static_cast<size_t>( h ), 8, static_cast<size_t>( w ) * 4u,
                 space, (CGBitmapInfo)kCGImageAlphaPremultipliedLast | kCGBitmapByteOrderDefault );
            CGColorSpaceRelease( space );
            if ( context == nullptr )
            {
                LOG_WARN( "[Splash] capture at {} ms: no bitmap context", atMs );
                return;
            }
            // A bitmap context's rows are stored top first, as PNG wants; the layers draw bottom-up into it.
            [m_Root renderInContext:context];
            CGContextRelease( context );
            const std::filesystem::path file = m_CaptureDir / ( "splash-" + std::to_string( atMs ) + ".png" );
            if ( stbi_write_png( file.string().c_str(), w, h, 4, pixels.data(), w * 4 ) == 0 )
                LOG_WARN( "[Splash] capture '{}' could not be written", file.string() );
        }

        void Run()
        {
            // THE PICTURE FIRST, on this thread: the window is already up with its live text on the dark
            // background, so the decode delays nothing a person is waiting for.
            auto pixels = LoadSplashPixels( m_CookedImage );
            if ( pixels.IsSuccess() )
            {
                const SplashPixels& image = pixels.GetValue();
                CFDataRef           data  = CFDataCreate( nullptr, image.Rgba.data(), (CFIndex)image.Rgba.size() );
                CGDataProviderRef   provider = CGDataProviderCreateWithCFData( data );
                CGColorSpaceRef     space    = CGColorSpaceCreateWithName( kCGColorSpaceSRGB );
                CGImageRef          picture =
                     CGImageCreate( image.Width, image.Height, 8, 32, static_cast<size_t>( image.Width ) * 4u,
                                    space, (CGBitmapInfo)kCGImageAlphaNoneSkipLast | kCGBitmapByteOrderDefault,
                                    provider, nullptr, false, kCGRenderingIntentDefault );
                [CATransaction begin];
                [CATransaction setDisableActions:YES];
                m_Image.contents = (__bridge id)picture;
                [CATransaction commit];
                [CATransaction flush];
                CGImageRelease( picture );
                CGColorSpaceRelease( space );
                CGDataProviderRelease( provider );
                CFRelease( data );
                LOG_INFO( "[Splash] {}x{} picture decoded from '{}' in {:.1f} ms (BC7 on the CPU, off the main "
                          "thread)",
                          image.Width, image.Height, m_CookedImage.string(), image.DecodeMs );
            }
            else
            {
                LOG_WARN( "[Splash] no picture, drawing on the plain background: {}", pixels.GetError() );
            }

            // Every kPointerPeriod a look at the pointer (the buttons answer from this thread, because the
            // main thread that owns the event stream is loading), and every kSamplePeriod a sample of the
            // progress. Woken early only by Close.
            constexpr auto                        kPointerPeriod = std::chrono::milliseconds( 16 );
            Desert::Core::StartupView                     view;
            std::chrono::steady_clock::time_point sampledAt;
            for ( ;; )
            {
                {
                    std::unique_lock<std::mutex> lock( m_Mutex );
                    m_Wake.wait_for( lock, kPointerPeriod, [this] { return m_Stop; } );
                    if ( m_Stop )
                        return;
                }
                const auto now     = std::chrono::steady_clock::now();
                const bool sampled = now - sampledAt >= kSamplePeriod;
                if ( sampled )
                {
                    sampledAt = now;
                    view      = m_Progress->Sample( Desert::Core::StartupClock::now(), m_MinVisibleStep );
                    if ( m_Capturing )
                        m_Csv << CaptureCsvRow( view ) << '\n';
                }
                const bool buttonsChanged = TrackPointer();
                if ( !sampled && !buttonsChanged )
                    continue;
                [CATransaction begin];
                [CATransaction setDisableActions:YES];
                ApplyStatus( view );
                ApplyButtons();
                [CATransaction commit];
                [CATransaction flush];
                if ( sampled && m_Capturing )
                    CaptureIfDue( view );
            }
        }

        // The repaint period of both platforms (the Windows splash's frame timer is the same 33 ms).
        static constexpr auto    kSamplePeriod    = std::chrono::milliseconds( 33 );
        static constexpr int64_t kCapturePeriodMs = 1000;

        std::filesystem::path                  m_CookedImage;
        std::filesystem::path                  m_CaptureDir;
        std::shared_ptr<Desert::Core::StartupProgress> m_Progress; // sampled by the splash's thread only
        double m_MinVisibleStep = 0.1; // set before the splash's thread starts (BarMinVisibleStep)
        // --splash-capture (opened on the main thread before the splash's thread starts, then its only).
        std::ofstream m_Csv;
        bool          m_Capturing     = false;
        int64_t       m_LastCaptureMs = -1;

        NSWindow*    m_Window  = nil;
        CALayer*     m_Root    = nil;
        CALayer*     m_Image   = nil;
        CATextLayer* m_Project = nil;
        CATextLayer* m_Version = nil;
        CATextLayer* m_Stage   = nil;
        CATextLayer* m_Percent = nil;
        CATextLayer* m_Item    = nil;
        CATextLayer* m_Time    = nil;
        CALayer*     m_LogPanel = nil;
        // [0] the bottom line, the newest entry.
        CATextLayer* m_LogLines[kLogLines] = {};
        CALayer*     m_Track   = nil;
        CALayer*     m_Fill    = nil;
        // [0] minimize, [1] close.
        CALayer*     m_ButtonSquares[2] = { nil, nil };
        CATextLayer* m_ButtonGlyphs[2]  = { nil, nil };
        CGWindowID   m_WindowId         = 0;
        CGFloat      m_Fit              = 1.0;
        // Touched by the splash's thread only.
        ButtonTracker m_Buttons;
        // Set by the splash's thread, carried out on the main thread (AppKit's rule for window changes).
        std::shared_ptr<std::atomic<bool>> m_MinimizeAsked = std::make_shared<std::atomic<bool>>( false );

        std::thread             m_Thread;
        std::mutex              m_Mutex;
        std::condition_variable m_Wake;
        bool                    m_Stop   = false;
        bool                    m_Closed = false;
    };

    std::unique_ptr<SplashScreen> SplashScreen::Show( const SplashContent&                    content,
                                                      std::shared_ptr<Desert::Core::StartupProgress> progress )
    {
        return std::make_unique<SplashScreenMacOS>( content, std::move( progress ) );
    }
} // namespace Desert::Editor::Splash

// The engine header first: AppKit pulls AssertMacros.h, whose check/verify/require macros must not reach C++.
#include <Platform/MacOS/MacOSWindow.hpp>

#include <Common/Core/Logger.hpp>

#include <string>

#define GLFW_EXPOSE_NATIVE_COCOA
#include <GLFW/glfw3native.h>

#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>

// THE COCOA HALF OF MacOSWindow's BOOT FRAME AND KEEP-ALIVE (RUNTIME-BOOT-SHOW). Written to compile with and
// without ARC: an object kept across calls crosses as a CFBridgingRetain'd handle, and the one +1 of an alloc is
// balanced under manual reference counting by autorelease.
namespace Desert::Platform::MacOS::Cocoa
{
    namespace
    {
        // The label's size in points (AppKit scales points to the display).
        constexpr CGFloat kBootFrameLabelPoints = 15.0;

        NSRect ContentRectOnScreen( NSWindow* parent )
        {
            return [parent contentRectForFrameRect:parent.frame];
        }

        // The drawing reaches the screen now, not at the end of a run-loop turn this thread is not taking. Through the
        // runtime, not the CATransaction symbol: QuartzCore is in the process (AppKit loads it) but not in this
        // module's link (AppKit and Foundation, Desert/Desert/CMakeLists.txt).
        void CommitDrawing()
        {
            [NSClassFromString( @"CATransaction" ) flush];
        }

        NSTextField* LabelOf( NSWindow* cover )
        {
            return (NSTextField*)cover.contentView.subviews.firstObject;
        }
    } // namespace

    void* InstallBootFrame( GLFWwindow* window )
    {
        @autoreleasepool
        {
            NSWindow* const parent = glfwGetCocoaWindow( window );
            if ( parent == nil )
            {
                LOG_ERROR( "[Window] boot frame not installed: GLFW gave no NSWindow; the window stays unpainted "
                           "until the first present" );
                return nullptr;
            }

            const NSRect content = ContentRectOnScreen( parent );
            NSWindow*    cover   = [[NSWindow alloc] initWithContentRect:content
                                                          styleMask:NSWindowStyleMaskBorderless
                                                            backing:NSBackingStoreBuffered
                                                              defer:NO];
#if !__has_feature( objc_arc )
            [cover autorelease];
#endif
            cover.releasedWhenClosed = NO;
            cover.opaque             = YES;
            cover.backgroundColor    = [NSColor blackColor];
            cover.ignoresMouseEvents = YES; // clicks reach the window under it
            cover.hasShadow          = NO;

            // The label centred above the bottom tenth, following the cover's width.
            NSTextField* const label = [NSTextField labelWithString:@""];
            label.font               = [NSFont systemFontOfSize:kBootFrameLabelPoints];
            label.textColor          = [NSColor colorWithWhite:0.78 alpha:1.0];
            label.alignment          = NSTextAlignmentCenter;
            label.frame =
                 NSMakeRect( 0.0, NSHeight( content ) / 10.0, NSWidth( content ), kBootFrameLabelPoints * 2.0 );
            label.autoresizingMask = NSViewWidthSizable | NSViewMaxYMargin;
            [cover.contentView addSubview:label];

            [parent addChildWindow:cover ordered:NSWindowAbove];
            [cover displayIfNeeded];
            CommitDrawing();
            return const_cast<void*>( CFBridgingRetain( cover ) );
        }
    }

    void PaintBootFrame( GLFWwindow* window, void* cover, const std::string_view label )
    {
        @autoreleasepool
        {
            NSWindow* const parent = glfwGetCocoaWindow( window );
            NSWindow* const frame  = (__bridge NSWindow*)cover;

            // The cover follows the content area (a resize or a move of the window while the start runs).
            const NSRect content = ContentRectOnScreen( parent );
            if ( !NSEqualRects( frame.frame, content ) )
                [frame setFrame:content display:NO];

            NSString* text = [NSString stringWithUTF8String:std::string( label ).c_str()];
            if ( text == nil )
                text = @"";
            NSTextField* const field = LabelOf( frame );
            if ( ![field.stringValue isEqualToString:text] )
                field.stringValue = text;

            [frame displayIfNeeded];
            CommitDrawing();
        }
    }

    void RemoveBootFrame( GLFWwindow* window, void* cover )
    {
        @autoreleasepool
        {
            NSWindow* const parent = glfwGetCocoaWindow( window );
            NSWindow* const frame  = (NSWindow*)CFBridgingRelease( cover );
            if ( parent != nil )
                [parent removeChildWindow:frame];
            [frame orderOut:nil];
        }
    }

    void KeepAlive()
    {
        @autoreleasepool
        {
            // untilDate:nil returns at once; dequeue:NO leaves the event for glfwPollEvents.
            (void)[NSApp nextEventMatchingMask:NSEventMaskAny
                                     untilDate:nil
                                        inMode:NSDefaultRunLoopMode
                                       dequeue:NO];
        }
    }
} // namespace Desert::Platform::MacOS::Cocoa

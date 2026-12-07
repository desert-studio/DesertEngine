// The engine header first: AppKit pulls AssertMacros.h, whose check/verify/require macros must not reach C++.
#include <Platform/MacOS/MacOSWindow.hpp>

#include <Common/Core/Logger.hpp>
#include <Engine/UI/LoadingScreen/LoadingScreenPicture.hpp>

#include <cstring>

#define GLFW_EXPOSE_NATIVE_COCOA
#include <GLFW/glfw3native.h>

#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>

// THE COCOA HALF OF MacOSWindow's BOOT COVER AND KEEP-ALIVE (RUNTIME-BOOT-SHOW, LOADING-SCREEN). Written to
// compile with and without ARC: an object kept across calls crosses as a CFBridgingRetain'd handle, and the one +1
// of an alloc is balanced under manual reference counting by autorelease. Only AppKit and Foundation are linked
// (Desert/Desert/CMakeLists.txt), so no CoreGraphics or QuartzCore function is called: the picture goes through
// NSBitmapImageRep, the colours through NSColor.
namespace Desert::Platform::MacOS::Cocoa
{
    namespace
    {
        NSRect ContentRectOnScreen( NSWindow* parent )
        {
            return [parent contentRectForFrameRect:parent.frame];
        }

        // The drawing reaches the screen now, not at the end of a run-loop turn this thread is not taking. Through
        // the runtime, not the CATransaction symbol: QuartzCore is in the process (AppKit loads it) but not in
        // this module's link.
        void CommitDrawing()
        {
            [NSClassFromString( @"CATransaction" ) flush];
        }

        NSImageView* PictureOf( NSWindow* cover )
        {
            return (NSImageView*)cover.contentView;
        }

        // The cover follows the parent's content area (the maximize of the first show, a resize while the start
        // runs).
        void FollowContent( NSWindow* parent, NSWindow* cover )
        {
            const NSRect content = ContentRectOnScreen( parent );
            if ( !NSEqualRects( cover.frame, content ) )
                [cover setFrame:content display:NO];
        }
    } // namespace

    void* InstallCover( GLFWwindow* window )
    {
        @autoreleasepool
        {
            NSWindow* const parent = glfwGetCocoaWindow( window );
            if ( parent == nil )
            {
                LOG_ERROR( "[Window] boot cover not installed: GLFW gave no NSWindow" );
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
            cover.ignoresMouseEvents = YES; // clicks reach the window under it
            cover.hasShadow          = NO;

            // The picture fills the content area, stretched only between a resize and the recompose that follows
            // it.
            NSImageView* picture = [[NSImageView alloc]
                 initWithFrame:NSMakeRect( 0.0, 0.0, NSWidth( content ), NSHeight( content ) )];
#if !__has_feature( objc_arc )
            [picture autorelease];
#endif
            picture.imageScaling     = NSImageScaleAxesIndependently;
            picture.imageFrameStyle  = NSImageFrameNone;
            picture.editable         = NO;
            picture.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
            cover.contentView        = picture;

            [parent addChildWindow:cover ordered:NSWindowAbove];
            return const_cast<void*>( CFBridgingRetain( cover ) );
        }
    }

    void ShowCoverPicture( GLFWwindow* window, void* cover, const UI::LoadingScreenPicture& picture )
    {
        @autoreleasepool
        {
            NSWindow* const frame = (__bridge NSWindow*)cover;
            FollowContent( glfwGetCocoaWindow( window ), frame );

            const NSInteger   width  = static_cast<NSInteger>( picture.Width );
            const NSInteger   height = static_cast<NSInteger>( picture.Height );
            NSBitmapImageRep* rep    = [[NSBitmapImageRep alloc] initWithBitmapDataPlanes:nullptr
                                                                            pixelsWide:width
                                                                            pixelsHigh:height
                                                                         bitsPerSample:8
                                                                       samplesPerPixel:4
                                                                              hasAlpha:YES
                                                                              isPlanar:NO
                                                                        colorSpaceName:NSDeviceRGBColorSpace
                                                                           bytesPerRow:width * 4
                                                                          bitsPerPixel:32];
#if !__has_feature( objc_arc )
            [rep autorelease];
#endif
            // Top row first in both; the picture is opaque, so straight and premultiplied alpha are the same
            // bytes.
            std::memcpy( rep.bitmapData, picture.Rgba.data(), picture.Rgba.size() );
            NSBitmapImageRep* const srgb =
                 [rep bitmapImageRepByRetaggingWithColorSpace:[NSColorSpace sRGBColorSpace]];

            NSImage* image = [[NSImage alloc] initWithSize:NSMakeSize( width, height )];
#if !__has_feature( objc_arc )
            [image autorelease];
#endif
            [image addRepresentation:( srgb != nil ? srgb : rep )];
            PictureOf( frame ).image = image;

            [frame displayIfNeeded];
            CommitDrawing();
        }
    }

    void PaintCoverMotion( GLFWwindow* window, void* cover, const std::span<const UI::LoadingRect> rects,
                           const uint32_t pictureWidth, const uint32_t pictureHeight, const float red,
                           const float green, const float blue )
    {
        @autoreleasepool
        {
            NSWindow* const frame = (__bridge NSWindow*)cover;
            FollowContent( glfwGetCocoaWindow( window ), frame );

            NSImageView* const picture = PictureOf( frame );
            const NSRect       bounds  = picture.bounds;
            const CGFloat      scaleX  = NSWidth( bounds ) / static_cast<CGFloat>( pictureWidth );
            const CGFloat      scaleY  = NSHeight( bounds ) / static_cast<CGFloat>( pictureHeight );
            NSColor* const     accent  = [NSColor colorWithSRGBRed:red green:green blue:blue alpha:1.0];

            // One layer-backed subview per motion rect, reused from tick to tick; the extras go.
            NSArray<NSView*>* const existing = [picture.subviews copy];
#if !__has_feature( objc_arc )
            [existing autorelease];
#endif
            for ( NSUInteger i = rects.size(); i < existing.count; ++i )
                [existing[i] removeFromSuperview];
            for ( size_t i = 0; i < rects.size(); ++i )
            {
                const UI::LoadingRect& rect = rects[i];
                // Picture pixels, origin top-left, to the view's points, origin bottom-left.
                const NSRect place =
                     NSMakeRect( rect.X * scaleX, NSHeight( bounds ) - ( rect.Y + rect.Height ) * scaleY,
                                 rect.Width * scaleX, rect.Height * scaleY );
                NSView* fill = i < existing.count ? existing[i] : nil;
                if ( fill == nil )
                {
                    fill = [[NSView alloc] initWithFrame:place];
#if !__has_feature( objc_arc )
                    [fill autorelease];
#endif
                    fill.wantsLayer = YES;
                    [picture addSubview:fill];
                }
                fill.frame                 = place;
                fill.layer.backgroundColor = accent.CGColor;
            }

            [frame displayIfNeeded];
            CommitDrawing();
        }
    }

    void RemoveCover( GLFWwindow* window, void* cover )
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

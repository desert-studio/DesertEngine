#include <Platform/MacOS/MacOSWindow.hpp>

#include <algorithm>
#include <Engine/Core/GlfwWindowMode.hpp>

#include <Common/Core/Events/WindowEvents.hpp>
#include <Common/Core/Events/MouseEvents.hpp>
#include <Common/Core/Events/KeyEvents.hpp>

#include <Engine/Core/GlfwVulkan.hpp>
#include <Engine/Graphic/RendererAPI.hpp>
#include <Engine/Graphic/ViewMemory.hpp>
#include <Engine/Graphic/RendererContext.hpp>
#include <Engine/Graphic/Renderer.hpp>

#include <glm/common.hpp>
#include <glm/gtc/color_space.hpp>

namespace Desert::Platform::MacOS
{

    static void GLFWErrorCallback( int error, const char* description )
    {
        LOG_ERROR( "GLFW Error: ({}: {})", error, description );
    }

    // GLFW is one library-wide state behind every window: glfwInit by the first window that opens, glfwTerminate
    // by the last that closes. Counted rather than flagged, because a flag cannot tell the last window from the
    // first, and terminating under a live window frees its native handle out from under it.
    static int s_GLFWWindows = 0;

    Common::ResultStr<bool> MacOSWindow::Init()
    {
        if ( s_GLFWWindows == 0 )
        {
            // GLFW's Cocoa backend chdir()s into <bundle>/Contents/Resources at init whenever that folder
            // exists (GLFW_COCOA_CHDIR_RESOURCES defaults to true). A packaged game keeps Contents/Resources
            // for the Vulkan ICD manifest, and every engine path is relative to the working directory the
            // launcher set (Contents/MacOS, where the pak is mounted) - so the chdir made every pak lookup
            // after window creation miss and the runtime died with no shaders (PKG2c).
            glfwInitHint( GLFW_COCOA_CHDIR_RESOURCES, GLFW_FALSE );
            // ONE VULKAN LOADER PER PROCESS. The engine links the loader; left alone, GLFW dlopen()s its own
            // copy by the bare name libvulkan.1.dylib, which the default dyld search never finds outside
            // /usr/lib — so a start without DYLD_FALLBACK_LIBRARY_PATH failed glfwVulkanSupported() even
            // though the linked loader and the driver manifest were both in hand (ENG-ROOT-6). The linked
            // entry point is handed over instead, as VulkanContext hands it to vk-bootstrap. Must precede
            // glfwInit: GLFW reads it there. Unconditional: Vulkan is the only backend on macOS (RhiSelection
            // refuses d3d12 off Windows).
            glfwInitVulkanLoader( vkGetInstanceProcAddr );
            int success = glfwInit();
            if ( !success )
            {
                return Common::MakeError<bool>( "Could not intialize GLFW!" );
            }

            glfwSetErrorCallback( GLFWErrorCallback );
        }
        if ( !m_HoldsGLFW )
        {
            ++s_GLFWWindows;
            m_HoldsGLFW = true;
        }

        // No GL context for any backend: Vulkan and D3D12 both present through their own swap chain.
        glfwWindowHint( GLFW_CLIENT_API, GLFW_NO_API );

        auto width  = m_Data.Specification.Width;
        auto height = m_Data.Specification.Height;

        // A closed lid with no external display leaves CGGetOnlineDisplayList empty: glfwGetPrimaryMonitor
        // returns NULL and glfwGetVideoMode asserts on it. The window itself is still creatable (the
        // headless --shot path renders offscreen through it), so fall back to the authored size instead of
        // the video mode — but say so, because a fullscreen request cannot be honoured without a monitor.
        GLFWmonitor*       monitor = glfwGetPrimaryMonitor();
        const GLFWvidmode* mode    = monitor ? glfwGetVideoMode( monitor ) : nullptr;
        if ( !monitor )
            LOG_ERROR( "No monitor is online (lid closed?): window falls back to {}x{}, fullscreen ignored", width,
                       height );
        int        posX = 0, posY = 0;
        bool       setPos       = false;
        const bool coverTaskbar = m_Data.Specification.Mode == WindowMode::WindowedFullscreen;
        // The two modes whose size is the monitor's, not the specification's.
        const bool fillsMonitor = m_Data.Specification.Mode == WindowMode::Maximized || coverTaskbar;

        // Covering the taskbar means covering the Dock and the menu bar too: that window has no frame
        // whatever the specification says, because there is nowhere on the monitor to put one.
        const bool wantsFrame = m_Data.Specification.Decorated && !coverTaskbar;

        if ( fillsMonitor && monitor && mode )
        {
            if ( coverTaskbar )
            {
                width  = mode->width;
                height = mode->height;
                posX   = 0;
                posY   = 0;
                setPos = true;
            }
            else
            {
                // MAXIMIZED to the work area: leaves the menu bar/Dock visible.
                //
                // WHAT IS PASSED TO glfwCreateWindow HERE IS THE RESTORE SIZE, NOT THE OPEN SIZE — the hint
                // zooms the window immediately, and the rect handed over is the one the OS returns to when
                // the window is un-maximized. It used to be the whole work area, which made "restore down"
                // a no-op, and worse once the title bar was dropped: changing the style mask keeps the
                // FRAME rect and grows the CONTENT rect by the bar's height, so the already-recorded
                // restore frame came back 28 px taller than the screen. Measured through the control
                // channel: Window ▸ Restore gave 2056x1317 against a 1289-tall work area, hanging off the
                // bottom. Four fifths of the work area is a window that is obviously not maximized and
                // obviously still usable.
                //
                // NEVER ZOOMED AT CREATION. Every window is created hidden (Window.hpp) - behind the editor's
                // splash or until the boot cover shows it - and a zoom is a window-manager operation on a window
                // that is not on screen yet. It keeps the restore size and is maximized by Show().
                m_MaximizeOnShow = true;
                int wx, wy, ww, wh;
                glfwGetMonitorWorkarea( monitor, &wx, &wy, &ww, &wh );
                width  = (uint32_t)( ww * 4 / 5 );
                height = (uint32_t)( wh * 4 / 5 );
            }

            m_Data.Specification.Width  = width;
            m_Data.Specification.Height = height;
        }

        // Hidden through the hint, so the window is never on screen for even one frame before Show / ShowCover;
        // reset below with the other sticky hint.
        glfwWindowHint( GLFW_VISIBLE, GLFW_FALSE );
        m_GLFWWindow =
             glfwCreateWindow( (int)width, (int)height, m_Data.Specification.Title.c_str(), nullptr, nullptr );

        // THE FRAME IS TAKEN OFF AFTER CREATION, NOT ASKED FOR THROUGH THE HINT, AND THE DIFFERENCE IS
        // MEASURED. `glfwWindowHint( GLFW_DECORATED, GLFW_FALSE )` makes Cocoa build the NSWindow with
        // NSWindowStyleMaskBorderless and WITHOUT NSWindowStyleMaskResizable (cocoa_window.m only adds
        // the resizable bit on the decorated branch), and AppKit's -zoom: does nothing to a window that
        // is not resizable. Probed on this machine against a freshly created 800x600 borderless window:
        //
        //   hint  GLFW_DECORATED=FALSE : GLFW_MAXIMIZED reads 1 on the untouched 800x600 window,
        //                               glfwMaximizeWindow leaves it 800x600, restore is a no-op.
        //   create decorated, then
        //   glfwSetWindowAttrib(FALSE) : GLFW_MAXIMIZED reads 0 -> 1 -> 0, and Maximize gives the whole
        //                               work area, 2056x1289 at 0,40.
        //
        // _glfwSetWindowDecoratedCocoa only clears Titled/Closable and sets Borderless, so the resizable
        // bit the decorated creation put there survives. IsWindowMaximized asks the OS precisely so that
        // there is one owner of that fact — with the hint, the OS's own answer is the wrong one.
        if ( !wantsFrame && m_GLFWWindow )
        {
            glfwSetWindowAttrib( m_GLFWWindow, GLFW_DECORATED, GLFW_FALSE );
            // Dropping the title bar grows the CONTENT rect (setStyleMask keeps the frame rect); the zoom that
            // fills the monitor is owed to Show(), on a window that is on screen, so the OS's own maximized flag
            // and the window agree from the first frame.
            if ( fillsMonitor && !coverTaskbar )
                m_MaximizeOnShow = true;
        }

        if ( setPos && m_GLFWWindow )
            glfwSetWindowPos( m_GLFWWindow, posX, posY );

        // EXCLUSIVE FULLSCREEN is the one mode glfwCreateWindow is not asked for: the window is created at its
        // size and then handed the monitor through the one door that changes a mode (Core/GlfwWindowMode.hpp).
        // Without a monitor the window stays windowed, and GetWindowMode says so.
        if ( m_GLFWWindow && m_Data.Specification.Mode == WindowMode::Fullscreen )
        {
            if ( const auto moved =
                      ApplyGlfwWindowMode( m_GLFWWindow, WindowMode::Fullscreen, width, height, m_RequestedFrame );
                 !moved )
            {
                LOG_ERROR( "Exclusive fullscreen {}x{} refused, the window stays windowed: {}", width, height,
                           moved.GetError() );
                m_Data.Specification.Mode = WindowMode::Windowed;
            }
        }

        // The open size differs from the restore size whenever the window was maximized or undecorated
        // above -> sync the spec to the real client size so the swapchain/camera use the correct
        // dimensions.
        if ( m_GLFWWindow )
        {
            int fw = 0, fh = 0;
            glfwGetWindowSize( m_GLFWWindow, &fw, &fh );
            if ( fw > 0 && fh > 0 )
            {
                m_Data.Specification.Width  = (uint32_t)fw;
                m_Data.Specification.Height = (uint32_t)fh;
            }
        }

        glfwWindowHint( GLFW_MAXIMIZED, GLFW_FALSE ); // reset sticky hint
        glfwWindowHint( GLFW_VISIBLE, GLFW_TRUE );    // and this one

        // WRITTEN BACK, because IsDecorated() answers out of this field and a caller that asks "do I own
        // the frame?" must get what HAPPENED, not what was requested. A fullscreen-over-the-taskbar
        // window is frameless whatever the specification said.
        m_Data.Specification.Decorated = wantsFrame;

        LOG_INFO( "The Window (macOS) was created with: Title = {}, Width = {}, Height = {}, Frame = {}",
                  m_Data.Specification.Title.c_str(), m_Data.Specification.Width, m_Data.Specification.Height,
                  wantsFrame ? "system" : "drawn by the application" );

        glfwSetWindowUserPointer( m_GLFWWindow, &m_Data );

        glfwSetWindowCloseCallback( m_GLFWWindow,
                                    []( GLFWwindow* window )
                                    {
                                        auto& data = *(WindowData*)glfwGetWindowUserPointer( window );

                                        Common::EventWindowClose event;
                                        if ( data.Events != nullptr )
                                            data.Events->Route( event );
                                    } );

        glfwSetWindowSizeCallback( m_GLFWWindow,
                                   []( GLFWwindow* window, int width, int height )
                                   {
                                       auto& data = *( (WindowData*)glfwGetWindowUserPointer( window ) );

                                       Common::EventWindowResize event( (uint32_t)width, (uint32_t)height );
                                       if ( data.Events != nullptr )
                                           data.Events->Route( event );
                                       data.Specification.Width  = width;
                                       data.Specification.Height = height;
                                   } );

        glfwSetKeyCallback( m_GLFWWindow,
                            []( GLFWwindow* window, int key, int /*scancode*/, int action, int /*mods*/ )
                            {
                                auto& data = *(WindowData*)glfwGetWindowUserPointer( window );

                                switch ( action )
                                {
                                    case GLFW_PRESS:
                                    {
                                        Common::KeyPressedEvent event( (Common::KeyCode)key, 0 );
                                        if ( data.Events != nullptr )
                                            data.Events->Route( event );
                                        break;
                                    }
                                    case GLFW_REPEAT:
                                    {
                                        Common::KeyPressedEvent event( (Common::KeyCode)key, 1 );
                                        if ( data.Events != nullptr )
                                            data.Events->Route( event );
                                        break;
                                    }
                                    case GLFW_RELEASE:
                                    {
                                        Common::KeyReleasedEvent event( (Common::KeyCode)key );
                                        if ( data.Events != nullptr )
                                            data.Events->Route( event );
                                        break;
                                    }
                                }
                            } );

        glfwSetScrollCallback( m_GLFWWindow,
                               []( GLFWwindow* window, double xOffset, double yOffset )
                               {
                                   auto& data = *( (WindowData*)glfwGetWindowUserPointer( window ) );
                                   Common::MouseScrolledEvent event( (float)xOffset, (float)yOffset );
                                   if ( data.Events != nullptr )
                                       data.Events->Route( event );
                               } );

        glfwSetCharCallback( m_GLFWWindow,
                             []( GLFWwindow* window, unsigned int codepoint )
                             {
                                 auto&                 data = *( (WindowData*)glfwGetWindowUserPointer( window ) );
                                 Common::KeyTypedEvent event( codepoint );
                                 if ( data.Events != nullptr )
                                     data.Events->Route( event );
                             } );

        glfwSetDropCallback( m_GLFWWindow,
                             []( GLFWwindow* window, int count, const char** paths )
                             {
                                 auto& data = *( (WindowData*)glfwGetWindowUserPointer( window ) );

                                 std::vector<std::string> dropped;
                                 dropped.reserve( count );
                                 for ( int i = 0; i < count; ++i )
                                     dropped.emplace_back( paths[i] );

                                 if ( data.Events != nullptr )
                                     data.Events->Defer( Common::EventWindowFileDrop( std::move( dropped ) ) );
                             } );

        glfwSetMouseButtonCallback( m_GLFWWindow,
                                    []( GLFWwindow* window, int button, int action, int /*mods*/ )
                                    {
                                        auto& data = *( (WindowData*)glfwGetWindowUserPointer( window ) );

                                        switch ( action )
                                        {
                                            case GLFW_PRESS:
                                            {
                                                Common::MouseButtonPressedEvent event(
                                                     (Common::MouseButton)button );
                                                if ( data.Events != nullptr )
                                                    data.Events->Route( event );
                                                break;
                                            }
                                            case GLFW_RELEASE:
                                            {
                                                Common::MouseButtonReleasedEvent event(
                                                     (Common::MouseButton)button );
                                                if ( data.Events != nullptr )
                                                    data.Events->Route( event );
                                                break;
                                            }
                                        }
                                    } );

        // The swapchain object (no Vulkan objects yet: SetupSwapChain builds them) with the pacing it is built
        // with, so its first build presents as the game will (WindowSpecification::Display).
        m_SwapChain = Graphic::SwapChain::Create( m_GLFWWindow );
        m_SwapChain->SetDisplay( m_Data.Specification.Display );
        m_SwapChainAskWidth  = m_Data.Specification.Width;
        m_SwapChainAskHeight = m_Data.Specification.Height;

        return Common::MakeSuccess( true );
    }

    // The application answers the window server and no event is taken off the queue: no GLFW callback runs and no
    // engine event is routed (Window::KeepAlive).
    void MacOSWindow::KeepAlive()
    {
        Cocoa::KeepAlive();
    }

    // ON THE MAIN THREAD. The first call shows the window - created hidden - and lays the cover over its content
    // area (a child of a hidden parent would be ordered on screen alone); every call swaps the picture and draws.
    bool MacOSWindow::ShowCover( const CoverPicture& picture )
    {
        if ( m_GLFWWindow == nullptr || picture.Width == 0 || picture.Height == 0 ||
             picture.Rgba.size() != size_t( picture.Width ) * picture.Height * 4u )
        {
            LOG_ERROR( "[Window] boot cover refused: a {}x{} picture with {} bytes", picture.Width, picture.Height,
                       picture.Rgba.size() );
            return false;
        }
        if ( m_Cover == nullptr )
        {
            if ( glfwGetWindowAttrib( m_GLFWWindow, GLFW_VISIBLE ) == GLFW_FALSE )
                Show();
            m_Cover = Cocoa::InstallCover( m_GLFWWindow );
            if ( m_Cover == nullptr )
                return false;
        }
        m_CoverWidth  = picture.Width;
        m_CoverHeight = picture.Height;
        Cocoa::ShowCoverPicture( m_GLFWWindow, m_Cover, picture );
        return true;
    }

    // ON THE MAIN THREAD, every kBootCoverPeriodMs while the cover is held.
    bool MacOSWindow::PaintCoverMotion( const std::span<const CoverRect> rects, const glm::vec4& accent )
    {
        if ( m_Cover == nullptr )
            return false;
        const glm::vec3 srgb = glm::convertLinearToSRGB( glm::clamp( glm::vec3( accent ), 0.0f, 1.0f ) );
        Cocoa::PaintCoverMotion( m_GLFWWindow, m_Cover, rects, m_CoverWidth, m_CoverHeight, srgb.r, srgb.g, srgb.b );
        return true;
    }

    // ON THE MAIN THREAD: the cover comes off once the swapchain is about to present the same screen
    // (BootCover::Release) and before the window dies; idempotent.
    void MacOSWindow::EndCover()
    {
        if ( m_Cover == nullptr )
            return;
        Cocoa::RemoveCover( m_GLFWWindow, m_Cover );
        m_Cover       = nullptr;
        m_CoverWidth  = 0;
        m_CoverHeight = 0;
    }

    MacOSWindow::MacOSWindow( const WindowSpecification& specification )
    {
        m_Data.Specification = specification;
        m_RequestedFrame     = specification.Decorated;
    }

    // Width/Height in the specification are a CACHE of the OS's answer, normally refilled by the resize
    // callback — which fires out of glfwPollEvents, i.e. on the NEXT frame. That is one frame too late for
    // a caller that maximizes or restores and then immediately asks how big the window now is, and the
    // title bar's drag does exactly that: it restores a maximized window and places it so the cursor stays
    // at the same fraction across the bar. Reading the stale maximized width there would drop the window
    // several hundred pixels away from the pointer. Refilled from the same source the callback uses, so
    // this is the cache catching up, not a second owner of the size.
    void MacOSWindow::RefreshCachedSize()
    {
        int w = 0, h = 0;
        glfwGetWindowSize( m_GLFWWindow, &w, &h );
        if ( w > 0 && h > 0 )
        {
            m_Data.Specification.Width  = (uint32_t)w;
            m_Data.Specification.Height = (uint32_t)h;
        }
    }

    Common::BoolResultStr MacOSWindow::SetWindowMode( WindowMode mode, uint32_t width, uint32_t height )
    {
        const Common::BoolResultStr moved =
             ApplyGlfwWindowMode( m_GLFWWindow, mode, width, height, m_RequestedFrame );
        if ( !moved )
            return moved;
        m_Data.Specification.Mode      = mode;
        m_Data.Specification.Decorated = WindowModeHasFrame( mode, m_RequestedFrame );
        RefreshCachedSize();
        if ( m_SwapChain )
            m_SwapChain->RequestRebuild( m_Data.Specification.Width, m_Data.Specification.Height );
        return moved;
    }

    void MacOSWindow::SetTitle( const std::string& title )
    {
        m_Data.Specification.Title = title;
        glfwSetWindowTitle( m_GLFWWindow, title.c_str() );
    }

    // THE OS IS TOLD, not just the cache. The version Г12 deleted assigned Width/Height and stopped
    // there — a setter that set nothing, and one nobody noticed because nobody called it. The spec fields
    // are a cache of the OS's answer: the resize callback writes them when the move actually happens.
    void MacOSWindow::SetWindowSize( uint32_t width, uint32_t height )
    {
        glfwSetWindowSize( m_GLFWWindow, (int)width, (int)height );
    }

    void MacOSWindow::SetWindowPos( int x, int y )
    {
        glfwSetWindowPos( m_GLFWWindow, x, y );
    }

    void MacOSWindow::GetWindowPos( int& x, int& y ) const
    {
        glfwGetWindowPos( m_GLFWWindow, &x, &y );
    }

    // glfwMaximizeWindow, not glfwSetWindowMonitor. The deleted version made the window FULLSCREEN on the
    // primary monitor and called it "Maximize", which is a different thing with a different exit: it
    // cannot be restored by a restore button, it moves the window to a monitor the user did not pick, and
    // it made IsWindowMaximized (which asked glfwGetWindowMonitor) answer "maximized" for a window that
    // was merely fullscreen. Two wrong answers that agreed with each other.
    void MacOSWindow::Maximize()
    {
        glfwMaximizeWindow( m_GLFWWindow );
        RefreshCachedSize();
    }

    // THE MAXIMIZE A HIDDEN WINDOW WAS OWED HAPPENS HERE, AFTER IT IS ON SCREEN. Issued on the hidden
    // window (as Init used to, right after taking the frame off) it is a zoom performed on a window the
    // splash is meant to be covering for, and the owner saw the editor's own title-bar buttons appear
    // next to the splash. Shown first, then zoomed: the zoom is a visible window's ordinary maximize, so
    // the OS records the creation size as the restore size exactly as for a click on the button.
    void MacOSWindow::Show()
    {
        glfwShowWindow( m_GLFWWindow );
        if ( m_MaximizeOnShow )
        {
            m_MaximizeOnShow = false;
            glfwMaximizeWindow( m_GLFWWindow );
            RefreshCachedSize();
        }
        glfwFocusWindow( m_GLFWWindow );
    }

    void MacOSWindow::Restore()
    {
        glfwRestoreWindow( m_GLFWWindow );
        RefreshCachedSize();
    }

    void MacOSWindow::Minimize()
    {
        glfwIconifyWindow( m_GLFWWindow );
    }

    bool MacOSWindow::IsWindowMaximized() const
    {
        return glfwGetWindowAttrib( m_GLFWWindow, GLFW_MAXIMIZED ) == GLFW_TRUE;
    }

    float MacOSWindow::GetContentScale() const
    {
        // The larger of the two axes: the scale the window system resolves the framebuffer at (they are equal on
        // every display GLFW reports today). Never below 1 -- a scale under one is not a high-DPI display.
        float x = 1.0f;
        float y = 1.0f;
        glfwGetWindowContentScale( m_GLFWWindow, &x, &y );
        return std::max( 1.0f, std::max( x, y ) );
    }

    glm::uvec2 MacOSWindow::GetFramebufferSize() const
    {
        int width  = 0;
        int height = 0;
        glfwGetFramebufferSize( m_GLFWWindow, &width, &height );
        return { static_cast<uint32_t>( std::max( width, 0 ) ), static_cast<uint32_t>( std::max( height, 0 ) ) };
    }

    bool MacOSWindow::HasDrawableArea() const
    {
        // Mirrors WindowsWindow: the FRAMEBUFFER size, asked of GLFW, because the cached specification
        // deliberately keeps the last non-degenerate size across a minimise. On a Retina display the
        // framebuffer is also the size that matters — it is the one the surface is built at.
        const glm::uvec2 pixels = GetFramebufferSize();
        return Graphic::IsUsableViewExtent( pixels.x, pixels.y );
    }

    uint32_t MacOSWindow::GetWidth() const
    {
        return m_Data.Specification.Width;
    }

    uint32_t MacOSWindow::GetHeight() const
    {
        return m_Data.Specification.Height;
    }

    const void* MacOSWindow::GetNativeWindow() const
    {
        return m_GLFWWindow;
    }

    void MacOSWindow::ProcessEvents()
    {
        glfwPollEvents();
    }

    Common::BoolResultStr MacOSWindow::PresentFinalImage() const
    {
        return Graphic::Renderer::GetInstance().PresentFinalImage();
    }

    Common::BoolResultStr MacOSWindow::PrepareNextFrame( const Graphic::RendererContext& context ) const
    {
        return context.BeginFrame();
    }

    Common::ResultStr<bool> MacOSWindow::SetupSwapChain( const std::shared_ptr<Engine::Device>& device )
    {
        // Any thread (Window::SetupSwapChain): the extent comes back from the surface and stays the swapchain's;
        // the window's cached size is the main thread's and a later resize rebuilds through RequestRebuild.
        uint32_t   width  = m_SwapChainAskWidth;
        uint32_t   height = m_SwapChainAskHeight;
        auto       built  = m_SwapChain->CreateSwapChain( device, &width, &height );
        if ( built.IsSuccess() )
            m_SwapChainBuilt.store( true, std::memory_order_release );
        return built;
    }

    MacOSWindow::~MacOSWindow()
    {
        // In the order the objects were made from one another: the swapchain and its VkSurface were built
        // FROM this native window, so they go first (Vulkan forbids a surface outliving its window), then the
        // window, then GLFW itself once no window is left.
        m_SwapChain.reset();
        // The cover is a child of the native window: taken off and released before the window dies.
        EndCover();
        if ( m_GLFWWindow != nullptr )
        {
            glfwDestroyWindow( m_GLFWWindow );
            m_GLFWWindow = nullptr;
        }
        if ( m_HoldsGLFW && --s_GLFWWindows == 0 )
            glfwTerminate();
    }

    std::string MacOSWindow::GetClipboardText() const
    {
        const char* text = ( m_GLFWWindow != nullptr ) ? glfwGetClipboardString( m_GLFWWindow ) : nullptr;
        return ( text != nullptr ) ? std::string( text ) : std::string{};
    }

    void MacOSWindow::SetClipboardText( const std::string& text )
    {
        if ( m_GLFWWindow != nullptr )
            glfwSetClipboardString( m_GLFWWindow, text.c_str() );
    }
} // namespace Desert::Platform::MacOS

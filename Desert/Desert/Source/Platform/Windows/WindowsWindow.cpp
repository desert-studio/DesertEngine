#include <Platform/Windows/WindowsWindow.hpp>

#include <algorithm>
#include <Engine/Core/GlfwWindowMode.hpp>

#include <Common/Core/Events/WindowEvents.hpp>
#include <Common/Core/Events/MouseEvents.hpp>
#include <Common/Core/Events/KeyEvents.hpp>
#include <Common/Core/Events/WindowEvents.hpp>

#include <Engine/Graphic/RendererAPI.hpp>
#include <Engine/Graphic/ViewMemory.hpp>
#include <Engine/Graphic/RendererContext.hpp>
#include <Engine/Graphic/Renderer.hpp>

#include <string>
#include <string_view>

// The native window behind GLFW's, for the boot frame's window procedure (glfwGetWin32Window). glfw3native.h opens
// <windows.h> itself, after undoing glfw3.h's APIENTRY (the D3D12Present.cpp pattern).
#ifndef GLFW_EXPOSE_NATIVE_WIN32
#define GLFW_EXPOSE_NATIVE_WIN32
#endif
#include <GLFW/glfw3native.h>

namespace Desert::Platform::Windows
{
    namespace
    {
        // The property the boot frame's procedure finds its state through (GLFW keeps its own under "GLFW").
        constexpr wchar_t kBootFrameProperty[] = L"DesertBootFrame";

        // The label's pixel height at a content scale of 1; GDI draws it at the window's scale.
        constexpr float kBootFrameLabelPixels = 20.0f;

        std::wstring WidenUtf8( const std::string_view utf8 )
        {
            if ( utf8.empty() )
                return {};
            const int count =
                 MultiByteToWideChar( CP_UTF8, 0, utf8.data(), static_cast<int>( utf8.size() ), nullptr, 0 );
            if ( count <= 0 )
                return {};
            std::wstring wide( static_cast<size_t>( count ), L' ' );
            MultiByteToWideChar( CP_UTF8, 0, utf8.data(), static_cast<int>( utf8.size() ), wide.data(), count );
            return wide;
        }

        // THE BOOT FRAME'S WINDOW PROCEDURE, in front of GLFW's. Until the swapchain has presented, WM_PAINT is
        // answered here - black over the client area and the label centred above the bottom tenth - because
        // nothing else draws into the window (GLFW registers no background brush and swallows WM_ERASEBKGND).
        // Every other message, and WM_PAINT once the swapchain owns the pixels, goes to GLFW's procedure
        // unchanged. The property is set before this procedure is installed and removed after GLFW's is given
        // back, so it is there whenever this runs.
        LRESULT CALLBACK BootFrameProc( HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam )
        {
            auto* const frame = static_cast<WindowsWindow::BootFrame*>( GetPropW( hwnd, kBootFrameProperty ) );
            if ( !frame->SwapChainPresented.load( std::memory_order_acquire ) )
            {
                if ( message == WM_ERASEBKGND )
                    return 1; // WM_PAINT fills the whole client area
                if ( message == WM_PAINT )
                {
                    PAINTSTRUCT paint{};
                    const HDC   dc     = BeginPaint( hwnd, &paint );
                    RECT        client = {};
                    GetClientRect( hwnd, &client );
                    FillRect( dc, &client, static_cast<HBRUSH>( GetStockObject( BLACK_BRUSH ) ) );
                    if ( !frame->Label.empty() )
                    {
                        SetBkMode( dc, TRANSPARENT );
                        SetTextColor( dc, RGB( 200, 200, 200 ) );
                        const HGDIOBJ previousFont = frame->Font != nullptr
                                                          ? SelectObject( dc, static_cast<HFONT>( frame->Font ) )
                                                          : nullptr;
                        RECT          line         = client;
                        line.bottom                = client.bottom - ( client.bottom - client.top ) / 10;
                        DrawTextW( dc, frame->Label.c_str(), static_cast<int>( frame->Label.size() ), &line,
                                   DT_CENTER | DT_BOTTOM | DT_SINGLELINE | DT_NOPREFIX );
                        if ( previousFont != nullptr )
                            SelectObject( dc, previousFont );
                    }
                    EndPaint( hwnd, &paint );
                    return 0;
                }
            }
            return CallWindowProcW( reinterpret_cast<WNDPROC>( frame->PreviousProc ), hwnd, message, wParam,
                                    lParam );
        }
    } // namespace

    static void GLFWErrorCallback( int error, const char* description )
    {
        LOG_ERROR( "GLFW Error: ({}: {})", error, description );
    }

    // GLFW is one library-wide state behind every window: glfwInit by the first window that opens, glfwTerminate
    // by the last that closes. Counted rather than flagged, because a flag cannot tell the last window from the
    // first, and terminating under a live window frees its native handle out from under it.
    static int s_GLFWWindows = 0;

    Common::ResultStr<bool> WindowsWindow::Init()
    {
        if ( s_GLFWWindows == 0 )
        {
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

        // NO MONITOR IS A REAL STATE ON THIS SIDE TOO, and this file did not say so. MacOSWindow::Init has
        // carried the guard and the explanation since a closed lid produced an empty display list there;
        // the same two calls stood here unguarded, so a Windows host with every display asleep or detached
        // (a headless CI runner, an RDP session that has dropped its console) dereferenced null in
        // glfwGetVideoMode before it reached a single frame. Found while У9 was reading both files to keep
        // them one shape; the fallback is the authored size, as on macOS, and it says so.
        GLFWmonitor*       monitor = glfwGetPrimaryMonitor();
        const GLFWvidmode* mode    = monitor ? glfwGetVideoMode( monitor ) : nullptr;
        if ( !monitor )
            LOG_ERROR( "No monitor is online: window falls back to {}x{}, fullscreen ignored", width, height );

        int        posX = 0, posY = 0;
        bool       setPos       = false;
        const bool coverTaskbar = m_Data.Specification.Mode == WindowMode::WindowedFullscreen;
        // The two modes whose size is the monitor's, not the specification's.
        const bool fillsMonitor = m_Data.Specification.Mode == WindowMode::Maximized || coverTaskbar;

        // Covering the taskbar means the window has no frame whatever the specification says: there is
        // nowhere on the monitor to put one.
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
                // MAXIMIZED to the work area, leaving the taskbar visible. As on macOS, the size handed to
                // glfwCreateWindow is the RESTORE size — the hint zooms the window straight afterwards —
                // and the work area was the wrong answer for it: "restore down" then gave back a window
                // the size of the screen, which is not a restore. See the longer note in MacOSWindow::Init
                // for the measurement, including the 28 px overhang the old value produced there.
                //
                // ONLY A VISIBLE WINDOW IS ZOOMED AT CREATION. The hint makes GLFW call -zoom: (Cocoa) /
                // create with WS_MAXIMIZE (Win32) on a window the editor keeps hidden behind its splash,
                // and a zoom is a window-manager operation on a window that is not meant to be on screen
                // yet. A hidden window keeps the restore size and is maximized by Show().
                if ( m_Data.Specification.Visible )
                    glfwWindowHint( GLFW_MAXIMIZED, GLFW_TRUE );
                else
                    m_MaximizeOnShow = true;
                int wx, wy, ww, wh;
                glfwGetMonitorWorkarea( monitor, &wx, &wy, &ww, &wh );
                width  = (uint32_t)( ww * 4 / 5 );
                height = (uint32_t)( wh * 4 / 5 );
            }

            m_Data.Specification.Width  = width;
            m_Data.Specification.Height = height;
        }

        // Through the hint, so a hidden window is never on screen for even one frame; reset below with the
        // other sticky hint.
        glfwWindowHint( GLFW_VISIBLE, m_Data.Specification.Visible ? GLFW_TRUE : GLFW_FALSE );
        m_GLFWWindow =
             glfwCreateWindow( (int)width, (int)height, m_Data.Specification.Title.c_str(), nullptr, nullptr );

        // Applied after creation rather than through the hint, and the reason is written out in full over
        // the same call in MacOSWindow::Init — a borderless-at-creation NSWindow loses the resizable style
        // bit, which makes both Maximize and IsWindowMaximized answer wrongly there. Win32 does not have
        // that defect (getWindowStyle recomputes the same WS_POPUP either way), but the two files stay one
        // shape: a platform difference that exists in one of them and not the other is how the pair drifts.
        if ( !wantsFrame && m_GLFWWindow )
        {
            glfwSetWindowAttrib( m_GLFWWindow, GLFW_DECORATED, GLFW_FALSE );
            if ( fillsMonitor && !coverTaskbar && m_Data.Specification.Visible )
                glfwMaximizeWindow( m_GLFWWindow );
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

        // EngineContext::GetInstance().m_CurrentWindow = m_GLFWWindow;

        // WRITTEN BACK, because IsDecorated() answers out of this field and a caller asking "do I own the
        // frame?" must get what HAPPENED, not what was requested.
        m_Data.Specification.Decorated = wantsFrame;

        LOG_INFO( "The Window (windows) was created with: Title = {}, Width = {}, Height = {}, Frame = {}",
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
                            []( GLFWwindow* window, int key, int scancode, int action, int mods )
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
                                    []( GLFWwindow* window, int button, int action, int mods )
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

        m_SwapChain = Graphic::SwapChain::Create( m_GLFWWindow );

        if ( m_GLFWWindow )
            InstallBootFrame();

        return Common::MakeSuccess( true );
    }

    void WindowsWindow::InstallBootFrame()
    {
        const HWND hwnd = glfwGetWin32Window( m_GLFWWindow );
        // The label at the window's own scale in the shell's face; a font GDI refuses is said, and the label is
        // then drawn in the DC's system font - still the stage, only plainer.
        const int pixels = static_cast<int>( kBootFrameLabelPixels * GetContentScale() );
        m_BootFrame.Font =
             CreateFontW( -pixels, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                          CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI" );
        if ( m_BootFrame.Font == nullptr )
            LOG_WARN( "[Window] boot frame font not created (Win32 error {}): the label uses the system font",
                      GetLastError() );

        if ( !SetPropW( hwnd, kBootFrameProperty, &m_BootFrame ) )
        {
            LOG_ERROR( "[Window] boot frame not installed: SetPropW failed (Win32 error {}); the window stays "
                       "unpainted until the first present",
                       GetLastError() );
            EndBootFrame();
            return;
        }
        m_BootFrame.PreviousProc =
             SetWindowLongPtrW( hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>( &BootFrameProc ) );
        if ( m_BootFrame.PreviousProc == 0 )
        {
            LOG_ERROR( "[Window] boot frame not installed: SetWindowLongPtrW failed (Win32 error {}); the window "
                       "stays unpainted until the first present",
                       GetLastError() );
            RemovePropW( hwnd, kBootFrameProperty );
            EndBootFrame();
            return;
        }
        m_BootFrame.Installed = true;
    }

    // ON THE WINDOW'S THREAD: GLFW's procedure is given back, then the property and the font go. Reached once the
    // swapchain has presented (ProcessEvents, PaintBootFrame) and from the destructor before the window dies.
    void WindowsWindow::EndBootFrame()
    {
        if ( m_BootFrame.Installed )
        {
            const HWND hwnd = glfwGetWin32Window( m_GLFWWindow );
            SetWindowLongPtrW( hwnd, GWLP_WNDPROC, static_cast<LONG_PTR>( m_BootFrame.PreviousProc ) );
            RemovePropW( hwnd, kBootFrameProperty );
            m_BootFrame.Installed    = false;
            m_BootFrame.PreviousProc = 0;
        }
        if ( m_BootFrame.Font != nullptr )
        {
            DeleteObject( static_cast<HGDIOBJ>( m_BootFrame.Font ) );
            m_BootFrame.Font = nullptr;
        }
    }

    // PeekMessageW with PM_NOREMOVE is a call Windows counts as "the thread answers" (IsHungAppWindow: no message
    // retrieved for 5 s) and it takes nothing off the queue, so no GLFW callback runs and no engine event is
    // routed. What Win32 does inside any PeekMessage - handing over a message another thread SENT to this one -
    // is the OS's contract, not a dispatch of ours.
    void WindowsWindow::KeepAlive()
    {
        MSG message{};
        PeekMessageW( &message, nullptr, 0, 0, PM_NOREMOVE );
    }

    void WindowsWindow::PaintBootFrame( const std::string_view label )
    {
        if ( m_BootFrame.Installed && m_BootFrame.SwapChainPresented.load( std::memory_order_acquire ) )
            EndBootFrame();
        if ( !m_BootFrame.Installed )
            return;

        const HWND   hwnd = glfwGetWin32Window( m_GLFWWindow );
        std::wstring wide = WidenUtf8( label );
        if ( wide != m_BootFrame.Label )
        {
            m_BootFrame.Label = std::move( wide );
            InvalidateRect( hwnd, nullptr, FALSE );
        }
        // Paints now, through BootFrameProc, whatever is invalid - a new label, the first show, a window uncovered
        // or restored - and nothing when nothing is.
        UpdateWindow( hwnd );
    }

    WindowsWindow::WindowsWindow( const WindowSpecification& specification )
    {
        m_Data.Specification = specification;
        m_RequestedFrame     = specification.Decorated;
    }

    // The cache catching up, not a second owner of the size — the reason one frame of staleness matters is
    // written out over the same function in MacOSWindow.cpp.
    void WindowsWindow::RefreshCachedSize()
    {
        int w = 0, h = 0;
        glfwGetWindowSize( m_GLFWWindow, &w, &h );
        if ( w > 0 && h > 0 )
        {
            m_Data.Specification.Width  = (uint32_t)w;
            m_Data.Specification.Height = (uint32_t)h;
        }
    }

    Common::BoolResultStr WindowsWindow::SetWindowMode( WindowMode mode, uint32_t width, uint32_t height )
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

    void WindowsWindow::SetTitle( const std::string& title )
    {
        m_Data.Specification.Title = title;
        glfwSetWindowTitle( m_GLFWWindow, title.c_str() );
    }

    // THE OS IS TOLD, not just the cache. The version Г12 deleted assigned Width/Height and stopped there
    // — a setter that set nothing. The spec fields are a cache of the OS's answer; the resize callback
    // writes them when the move actually happens.
    void WindowsWindow::SetWindowSize( uint32_t width, uint32_t height )
    {
        glfwSetWindowSize( m_GLFWWindow, (int)width, (int)height );
    }

    void WindowsWindow::SetWindowPos( int x, int y )
    {
        glfwSetWindowPos( m_GLFWWindow, x, y );
    }

    void WindowsWindow::GetWindowPos( int& x, int& y ) const
    {
        glfwGetWindowPos( m_GLFWWindow, &x, &y );
    }

    // glfwMaximizeWindow, not glfwSetWindowMonitor. The deleted version made the window FULLSCREEN on the
    // primary monitor and called it "Maximize": it could not be undone by a restore button, it moved the
    // window to a monitor the user did not pick, and it made IsWindowMaximized (which asked
    // glfwGetWindowMonitor) report "maximized" for a window that was merely fullscreen — two wrong
    // answers that agreed with each other.
    void WindowsWindow::Maximize()
    {
        glfwMaximizeWindow( m_GLFWWindow );
        RefreshCachedSize();
    }

    // THE MAXIMIZE A HIDDEN WINDOW WAS OWED HAPPENS HERE, AFTER IT IS ON SCREEN. Issued on the hidden
    // window (as Init used to, right after taking the frame off) it is a zoom performed on a window the
    // splash is meant to be covering for, and the owner saw the editor's own title-bar buttons appear
    // next to the splash. Shown first, then zoomed: the zoom is a visible window's ordinary maximize, so
    // the OS records the creation size as the restore size exactly as for a click on the button.
    void WindowsWindow::Show()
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

    void WindowsWindow::Restore()
    {
        glfwRestoreWindow( m_GLFWWindow );
        RefreshCachedSize();
    }

    void WindowsWindow::Minimize()
    {
        glfwIconifyWindow( m_GLFWWindow );
    }

    bool WindowsWindow::IsWindowMaximized() const
    {
        return glfwGetWindowAttrib( m_GLFWWindow, GLFW_MAXIMIZED ) == GLFW_TRUE;
    }

    float WindowsWindow::GetContentScale() const
    {
        // The larger of the two axes: the scale the window system resolves the framebuffer at (they are equal on
        // every display GLFW reports today). Never below 1 -- a scale under one is not a high-DPI display.
        float x = 1.0f;
        float y = 1.0f;
        glfwGetWindowContentScale( m_GLFWWindow, &x, &y );
        return std::max( 1.0f, std::max( x, y ) );
    }

    bool WindowsWindow::HasDrawableArea() const
    {
        // THE FRAMEBUFFER, NOT THE WINDOW, and not m_Data.Specification either. RefreshCachedSize keeps
        // the last non-degenerate size on purpose, so the cached width and height still read 1280x720 for
        // a window sitting in the taskbar; asking GLFW is what makes this answer the current truth.
        int width  = 0;
        int height = 0;
        glfwGetFramebufferSize( m_GLFWWindow, &width, &height );

        // Negative is not a size GLFW documents, but the cast below would turn one into four billion, and
        // the whole point of IsUsableViewExtent is that both ends of that range are refused.
        if ( width < 0 || height < 0 )
            return false;

        return Graphic::IsUsableViewExtent( static_cast<uint32_t>( width ), static_cast<uint32_t>( height ) );
    }

    uint32_t WindowsWindow::GetWidth() const
    {
        return m_Data.Specification.Width;
    }

    uint32_t WindowsWindow::GetHeight() const
    {
        return m_Data.Specification.Height;
    }

    const void* WindowsWindow::GetNativeWindow() const
    {
        return m_GLFWWindow;
    }

    void WindowsWindow::ProcessEvents()
    {
        // The swapchain has presented: GLFW's procedure gets the window back, on the window's own thread.
        if ( m_BootFrame.Installed && m_BootFrame.SwapChainPresented.load( std::memory_order_acquire ) )
            EndBootFrame();
        glfwPollEvents();
    }

    Common::BoolResultStr WindowsWindow::PresentFinalImage() const
    {
        Common::BoolResultStr presented = Graphic::Renderer::GetInstance().PresentFinalImage();
        // THE BOOT FRAME ENDS HERE: from the first present the swapchain owns the pixels (any presenting thread).
        if ( presented.IsSuccess() )
            m_BootFrame.SwapChainPresented.store( true, std::memory_order_release );
        return presented;
    }

    Common::BoolResultStr WindowsWindow::PrepareNextFrame( const Graphic::RendererContext& context ) const
    {
        return context.BeginFrame();
    }

    Common::ResultStr<bool> WindowsWindow::SetupSwapChain( const std::shared_ptr<Engine::Device>& device )
    {
        return m_SwapChain->CreateSwapChain( device, &m_Data.Specification.Width, &m_Data.Specification.Height );
    }

    WindowsWindow::~WindowsWindow()
    {
        // In the order the objects were made from one another: the swapchain and its VkSurface were built
        // FROM this native window, so they go first (Vulkan forbids a surface outliving its window), then the
        // window, then GLFW itself once no window is left.
        m_SwapChain.reset();
        // GLFW's procedure back before the window dies.
        EndBootFrame();
        if ( m_GLFWWindow != nullptr )
        {
            glfwDestroyWindow( m_GLFWWindow );
            m_GLFWWindow = nullptr;
        }
        if ( m_HoldsGLFW && --s_GLFWWindows == 0 )
            glfwTerminate();
    }

    std::string WindowsWindow::GetClipboardText() const
    {
        const char* text = ( m_GLFWWindow != nullptr ) ? glfwGetClipboardString( m_GLFWWindow ) : nullptr;
        return ( text != nullptr ) ? std::string( text ) : std::string{};
    }

    void WindowsWindow::SetClipboardText( const std::string& text )
    {
        if ( m_GLFWWindow != nullptr )
            glfwSetClipboardString( m_GLFWWindow, text.c_str() );
    }
} // namespace Desert::Platform::Windows
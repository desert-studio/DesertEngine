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

#include <glm/common.hpp>
#include <glm/gtc/color_space.hpp>

// The native window behind GLFW's, for the boot cover's window procedure (glfwGetWin32Window). glfw3native.h opens
// <windows.h> itself, after undoing glfw3.h's APIENTRY (the D3D12Present.cpp pattern).
#ifndef GLFW_EXPOSE_NATIVE_WIN32
#define GLFW_EXPOSE_NATIVE_WIN32
#endif
#include <GLFW/glfw3native.h>

namespace Desert::Platform::Windows
{
    namespace
    {
        // The property the cover's procedure finds its state through (GLFW keeps its own under "GLFW").
        constexpr wchar_t kCoverProperty[] = L"DesertBootCover";

        // A picture rect in client pixels: the picture is composed at the window's size, so this is 1:1 unless the
        // window changed size since (the host recomposes then; until it does, the picture is stretched).
        RECT ToClient( const CoverRect& rect, const WindowsWindow::Cover& cover, const RECT& client )
        {
            const LONG clientW = client.right - client.left;
            const LONG clientH = client.bottom - client.top;
            const auto scaleX  = [&]( const int32_t x ) { return static_cast<LONG>( int64_t( x ) * clientW / cover.Width ); };
            const auto scaleY  = [&]( const int32_t y ) { return static_cast<LONG>( int64_t( y ) * clientH / cover.Height ); };
            return RECT{ scaleX( rect.X ), scaleY( rect.Y ), scaleX( rect.X + rect.Width ), scaleY( rect.Y + rect.Height ) };
        }

        // Paints @p region of the client area (client pixels) in ONE BitBlt: the picture scaled to the client and the
        // motion rects in the accent are composed off screen first, so the window never shows the picture under a
        // bar that is about to be filled. Every paint of the cover - WM_PAINT and every motion step - goes here, so
        // the two never disagree about a pixel.
        bool PaintCoverRegion( const HDC target, const WindowsWindow::Cover& cover, const RECT& client, const RECT& region )
        {
            const LONG width  = region.right - region.left;
            const LONG height = region.bottom - region.top;
            if ( width <= 0 || height <= 0 || cover.Width <= 0 || cover.Height <= 0 )
                return false;

            const HDC memory = CreateCompatibleDC( target );
            if ( memory == nullptr )
                return false;
            const HBITMAP bitmap = CreateCompatibleBitmap( target, width, height );
            if ( bitmap == nullptr )
            {
                DeleteDC( memory );
                return false;
            }
            const HGDIOBJ previous = SelectObject( memory, bitmap );

            BITMAPINFO info{};
            info.bmiHeader.biSize        = sizeof( BITMAPINFOHEADER );
            info.bmiHeader.biWidth       = cover.Width;
            info.bmiHeader.biHeight      = -cover.Height; // top-down, as the picture is stored
            info.bmiHeader.biPlanes      = 1;
            info.bmiHeader.biBitCount    = 32;
            info.bmiHeader.biCompression = BI_RGB;
            SetStretchBltMode( memory, COLORONCOLOR );
            // The whole picture at the client's scale, shifted so the region's corner is the bitmap's origin; GDI
            // clips the rest.
            const int drawn =
                 StretchDIBits( memory, -region.left, -region.top, client.right - client.left, client.bottom - client.top,
                                0, 0, cover.Width, cover.Height, cover.Bgra.data(), &info, DIB_RGB_COLORS, SRCCOPY );

            if ( !cover.Motion.empty() )
            {
                const HBRUSH accent = CreateSolidBrush( static_cast<COLORREF>( cover.Accent ) );
                for ( const CoverRect& rect : cover.Motion )
                {
                    RECT fill = ToClient( rect, cover, client );
                    OffsetRect( &fill, -region.left, -region.top );
                    FillRect( memory, &fill, accent );
                }
                DeleteObject( accent );
            }

            const BOOL copied = BitBlt( target, region.left, region.top, width, height, memory, 0, 0, SRCCOPY );
            SelectObject( memory, previous );
            DeleteObject( bitmap );
            DeleteDC( memory );
            return drawn != 0 && copied != FALSE;
        }

        // THE COVER'S WINDOW PROCEDURE, in front of GLFW's while the cover is held. WM_PAINT is answered with the
        // picture and the motion rects, WM_ERASEBKGND with "done" (the paint covers the whole client area, so the
        // background is never filled first and the window never blinks). Every other message goes to GLFW's
        // procedure unchanged. The property is set before this procedure is installed and removed after GLFW's is
        // given back, so it is there whenever this runs.
        LRESULT CALLBACK CoverProc( HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam )
        {
            auto* const cover = static_cast<WindowsWindow::Cover*>( GetPropW( hwnd, kCoverProperty ) );
            if ( message == WM_ERASEBKGND )
                return 1;
            if ( message == WM_PAINT )
            {
                PAINTSTRUCT paint{};
                const HDC   dc     = BeginPaint( hwnd, &paint );
                RECT        client = {};
                GetClientRect( hwnd, &client );
                PaintCoverRegion( dc, *cover, client, client );
                EndPaint( hwnd, &paint );
                return 0;
            }
            return CallWindowProcW( reinterpret_cast<WNDPROC>( cover->PreviousProc ), hwnd, message, wParam, lParam );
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

        // Applied after creation rather than through the hint, and the reason is written out in full over
        // the same call in MacOSWindow::Init — a borderless-at-creation NSWindow loses the resizable style
        // bit, which makes both Maximize and IsWindowMaximized answer wrongly there. Win32 does not have
        // that defect (getWindowStyle recomputes the same WS_POPUP either way), but the two files stay one
        // shape: a platform difference that exists in one of them and not the other is how the pair drifts.
        if ( !wantsFrame && m_GLFWWindow )
        {
            glfwSetWindowAttrib( m_GLFWWindow, GLFW_DECORATED, GLFW_FALSE );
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

        // The swapchain object (no Vulkan objects yet: SetupSwapChain builds them) with the pacing it is built
        // with, so its first build presents as the game will (WindowSpecification::Display).
        m_SwapChain = Graphic::SwapChain::Create( m_GLFWWindow );
        m_SwapChain->SetDisplay( m_Data.Specification.Display );
        m_SwapChainAskWidth  = m_Data.Specification.Width;
        m_SwapChainAskHeight = m_Data.Specification.Height;

        return Common::MakeSuccess( true );
    }

    bool WindowsWindow::InstallCover()
    {
        const HWND hwnd = glfwGetWin32Window( m_GLFWWindow );
        if ( !SetPropW( hwnd, kCoverProperty, &m_Cover ) )
        {
            LOG_ERROR( "[Window] boot cover not installed: SetPropW failed (Win32 error {})", GetLastError() );
            return false;
        }
        m_Cover.PreviousProc = SetWindowLongPtrW( hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>( &CoverProc ) );
        if ( m_Cover.PreviousProc == 0 )
        {
            LOG_ERROR( "[Window] boot cover not installed: SetWindowLongPtrW failed (Win32 error {})",
                       GetLastError() );
            RemovePropW( hwnd, kCoverProperty );
            return false;
        }
        m_Cover.Installed = true;
        return true;
    }

    // ON THE WINDOW'S THREAD. The first call installs the procedure and SHOWS the window - created hidden, it goes on
    // screen with the picture already in it, the WM_PAINT of the show answered by CoverProc - and every later call
    // swaps the picture (a recompose at a new size or a new stage line) and repaints the whole client area.
    bool WindowsWindow::ShowCover( const CoverPicture& picture )
    {
        if ( m_GLFWWindow == nullptr || picture.Width == 0 || picture.Height == 0 ||
             picture.Rgba.size() != size_t( picture.Width ) * picture.Height * 4u )
        {
            LOG_ERROR( "[Window] boot cover refused: a {}x{} picture with {} bytes", picture.Width, picture.Height,
                       picture.Rgba.size() );
            return false;
        }

        // RGBA (the picture) to BGRA (a DIB): the same bytes with red and blue swapped.
        m_Cover.Bgra.resize( picture.Rgba.size() );
        for ( size_t i = 0; i < picture.Rgba.size(); i += 4 )
        {
            m_Cover.Bgra[i + 0] = picture.Rgba[i + 2];
            m_Cover.Bgra[i + 1] = picture.Rgba[i + 1];
            m_Cover.Bgra[i + 2] = picture.Rgba[i + 0];
            m_Cover.Bgra[i + 3] = 255;
        }
        m_Cover.Width  = static_cast<int32_t>( picture.Width );
        m_Cover.Height = static_cast<int32_t>( picture.Height );
        m_Cover.MotionAreas.clear();
        for ( const CoverRect& area : picture.MotionAreas )
            if ( area.Width > 0 && area.Height > 0 )
                m_Cover.MotionAreas.push_back( area );

        if ( !m_Cover.Installed && !InstallCover() )
            return false;

        const HWND hwnd = glfwGetWin32Window( m_GLFWWindow );
        if ( !IsWindowVisible( hwnd ) )
            Show();
        InvalidateRect( hwnd, nullptr, FALSE );
        // Paints now, through CoverProc, not at the next message pump: the thread may be inside a long wait.
        return UpdateWindow( hwnd ) != FALSE;
    }

    // ON THE WINDOW'S THREAD, every kBootCoverPeriodMs while the cover is held: only the motion areas are repainted,
    // each in one BitBlt (PaintCoverRegion), so the rest of the picture is never touched between two pictures.
    bool WindowsWindow::PaintCoverMotion( const std::span<const CoverRect> rects, const glm::vec4& accent )
    {
        if ( !m_Cover.Installed )
            return false;
        m_Cover.Motion.assign( rects.begin(), rects.end() );
        const glm::vec3 srgb = glm::convertLinearToSRGB( glm::clamp( glm::vec3( accent ), 0.0f, 1.0f ) );
        const auto      byte = []( const float c ) { return static_cast<BYTE>( c * 255.0f + 0.5f ); };
        m_Cover.Accent       = RGB( byte( srgb.r ), byte( srgb.g ), byte( srgb.b ) );

        const HWND hwnd   = glfwGetWin32Window( m_GLFWWindow );
        RECT       client = {};
        GetClientRect( hwnd, &client );
        const HDC dc = GetDC( hwnd );
        if ( dc == nullptr )
            return false;
        bool painted = !m_Cover.MotionAreas.empty();
        for ( const CoverRect& area : m_Cover.MotionAreas )
            painted = PaintCoverRegion( dc, m_Cover, client, ToClient( area, m_Cover, client ) ) && painted;
        ReleaseDC( hwnd, dc );
        return painted;
    }

    // ON THE WINDOW'S THREAD: GLFW's procedure is given back and the picture freed. Called once the swapchain is about
    // to present the same screen (BootCover::Release) and by the destructor before the window dies; idempotent.
    void WindowsWindow::EndCover()
    {
        if ( m_Cover.Installed )
        {
            const HWND hwnd = glfwGetWin32Window( m_GLFWWindow );
            SetWindowLongPtrW( hwnd, GWLP_WNDPROC, static_cast<LONG_PTR>( m_Cover.PreviousProc ) );
            RemovePropW( hwnd, kCoverProperty );
        }
        m_Cover = Cover{};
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

    glm::uvec2 WindowsWindow::GetFramebufferSize() const
    {
        int width  = 0;
        int height = 0;
        glfwGetFramebufferSize( m_GLFWWindow, &width, &height );
        return { static_cast<uint32_t>( std::max( width, 0 ) ), static_cast<uint32_t>( std::max( height, 0 ) ) };
    }

    bool WindowsWindow::HasDrawableArea() const
    {
        // THE FRAMEBUFFER, NOT THE WINDOW, and not m_Data.Specification either. RefreshCachedSize keeps
        // the last non-degenerate size on purpose, so the cached width and height still read 1280x720 for
        // a window sitting in the taskbar; asking GLFW is what makes this answer the current truth.
        // GetFramebufferSize reads a negative size (not one GLFW documents) as 0, which IsUsableViewExtent
        // refuses.
        const glm::uvec2 pixels = GetFramebufferSize();
        return Graphic::IsUsableViewExtent( pixels.x, pixels.y );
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
        glfwPollEvents();
    }

    Common::BoolResultStr WindowsWindow::PresentFinalImage() const
    {
        return Graphic::Renderer::GetInstance().PresentFinalImage();
    }

    Common::BoolResultStr WindowsWindow::PrepareNextFrame( const Graphic::RendererContext& context ) const
    {
        return context.BeginFrame();
    }

    Common::ResultStr<bool> WindowsWindow::SetupSwapChain( const std::shared_ptr<Engine::Device>& device )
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

    WindowsWindow::~WindowsWindow()
    {
        // In the order the objects were made from one another: the swapchain and its VkSurface were built
        // FROM this native window, so they go first (Vulkan forbids a surface outliving its window), then the
        // window, then GLFW itself once no window is left.
        m_SwapChain.reset();
        // GLFW's procedure back before the window dies.
        EndCover();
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
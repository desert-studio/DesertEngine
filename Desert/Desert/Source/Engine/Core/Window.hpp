#pragma once

#include <cstdint>
#include <span>
#include <string>

#include <glm/vec2.hpp>
#include <glm/vec4.hpp>

#include <Common/Core/Events/EventTree.hpp>
#include <Common/Core/ResultStr.hpp>

#include <Engine/Graphic/SwapChain.hpp>

namespace Desert::Graphic
{
    class SwapChain;
    class RendererContext;
}

namespace Desert
{
    // THE BOOT COVER'S OWN PLAIN TYPES. The window is a RenderCore type and names no engine UI type: the
    // Application's BootCoverHost (Engine) converts a UI::LoadingScreenPicture into these views before every call.
    struct CoverRect
    {
        int32_t X = 0, Y = 0, Width = 0, Height = 0; ///< picture pixels, origin top-left
    };

    /// A view of one composed loading-screen picture, valid for the duration of the call (the window copies it).
    struct CoverPicture
    {
        uint32_t                   Width = 0, Height = 0;
        std::span<const uint8_t>   Rgba;        ///< straight-alpha RGBA8, sRGB-encoded, top-down rows
        std::span<const CoverRect> MotionAreas; ///< the areas the motion repaints (the layout's Bar and Spinner)
    };

    // HOW THE WINDOW SITS ON THE MONITOR — UE's EWindowMode plus the editor's own maximized frame. One value
    // where there were two flags (Fullscreen + FullscreenCoverTaskbar) that spelled three states between them.
    //   Windowed           — a framed window of Width x Height;
    //   Maximized          — zoomed to the monitor's work area, taskbar/Dock visible (the editor's start);
    //   WindowedFullscreen — borderless over the whole monitor at its native mode (UE: WindowedFullscreen);
    //   Fullscreen         — the monitor itself is switched to Width x Height (UE: Fullscreen, exclusive).
    // No narrow underlying type: reflect-cpp names an enum over an int range (get_enum_names).
    enum class WindowMode
    {
        Windowed,
        Maximized,
        WindowedFullscreen,
        Fullscreen,
    };

    struct WindowSpecification
    {
        std::string Title;
        uint32_t    Width  = 1600;
        uint32_t    Height = 900;
        // FALSE = THE APPLICATION DRAWS ITS OWN TITLE BAR and the OS draws no frame at all. The editor
        // asks for false (it has drawn a menu bar carrying the project, the level and the window's
        // commands for a long time, with the system bar still stacked above it — two title bars, one
        // window); the packaged Runtime leaves it true, because a game has nothing to draw there.
        //
        // Г12 deleted this field because it had ZERO readers — the only `glfwWindowHint( GLFW_DECORATED )`
        // calls in the tree live inside each platform's fullscreen branch and answer a different question
        // (borderless OVER the monitor). У9 gave it the reader: both platforms' Init() applies it, and
        // both apply it AFTER glfwCreateWindow rather than through the hint. That is not a style choice
        // and the reason is measured — see the block above the call in MacOSWindow::Init.
        bool       Decorated = true;
        WindowMode Mode      = WindowMode::Windowed;
        // THE PRESENT PACING THE SWAPCHAIN IS CREATED WITH (LOADING-GAP-3 D4): Settings::ResolvePresentPacing of
        // machine.json's Display and the host's, resolved by the Application once machine.json is loaded. The
        // window hands it to its swapchain at Init, so the first swapchain already presents as the game will, and
        // the apply at start (ApplyGameUserSettings) compares equal and rebuilds nothing.
        Common::Scalability::DisplaySettings Display;
        // NO VISIBILITY FIELD: every window is CREATED HIDDEN, and only `Window::Show` (the editor, from behind
        // its splash) or `Window::ShowCover` (a game, with its authored loading screen already painted in it)
        // puts it on screen. A window shown before it has anything to paint is the blank rectangle the cover
        // exists to remove; the swapchain renders into a hidden window exactly as into a visible one.
    };

    class Window
    {
    public:
        virtual ~Window()                   = default;
        virtual Common::ResultStr<bool> Init() = 0;

        virtual void ProcessEvents() = 0;

        // ===== The window before the swapchain presents (RUNTIME-BOOT-SHOW) ===============================

        // THE THREAD LIVES AND NOTHING IS DELIVERED (Core/MainThreadKeepAlive.hpp). Tells the OS the window's
        // thread is alive without taking a message off the queue: no input or posted message is dispatched, so a
        // wait deep inside a render system's constructor is not re-entered by a resize or a close; those events
        // wait for ProcessEvents (Windows still hands over a message another thread SENDS, as any message wait
        // does). Caller: the Application's KeepAliveScope hook (Core::KeepMainThreadAlive). The window's thread
        // only.
        virtual void KeepAlive() = 0;

        // THE BOOT COVER (Core/BootCover.hpp; UE FWindowsPlatformSplash, showing the game's authored loading
        // screen instead of a fixed bitmap). Before the swapchain presents, the platform paints the composed
        // picture (Windows: GDI; macOS: a CGImage in a child window) and the motion over it, so the first thing
        // on screen is the authored screen and never a black or white rectangle. The three calls are made by the
        // Application's BootCoverHost alone, on the window's thread.
        //
        // Paints @p picture now, scaled to the client area when the sizes differ (a recompose at the new size
        // follows), and SHOWS THE WINDOW on the first call: every window is created hidden, and the cover is
        // what puts a game's window on screen. Returns whether the picture reached the window.
        [[nodiscard]] virtual bool ShowCover( const CoverPicture& picture ) = 0;
        // Repaints only the motion areas of the shown picture (CoverPicture::MotionAreas): the picture under
        // them, then @p rects filled with @p accent (linear sRGB, as LoadingScreenSettings::Accent). Cheap
        // enough for every kBootCoverPeriodMs. Returns whether anything was painted (false before ShowCover).
        [[nodiscard]] virtual bool PaintCoverMotion( std::span<const CoverRect> rects, const glm::vec4& accent ) = 0;
        // Takes the cover off: the swapchain owns the pixels from the caller's next present. Idempotent; the
        // window's destructor ends a cover still up.
        virtual void EndCover() = 0;
        // THE COVER'S PIXELS: the framebuffer size, asked of the window system every time (glfwGetFramebufferSize)
        // - on a Retina panel twice GetWidth/GetHeight, which are points there. The BootCoverHost composes the
        // cover at this size, the size the swapchain presents at, so the hand-off shows the same pixels. 0x0 while
        // the window is minimised.
        [[nodiscard]] virtual glm::uvec2 GetFramebufferSize() const = 0;

        // ===== The window's own frame, for an application that draws its title bar itself ==========
        //
        // Г12 deleted six methods from here (GetTitle, SetTitle, SetWindowSize, Maximize,
        // IsWindowMaximized, IsWindowMinimized): they were implemented on both platforms and called from
        // nowhere — the platform half of ONE unfinished feature whose other half, the bar, nobody had
        // written. У9 wrote the bar, so the half comes back; and because a pure virtual with no caller is
        // an instruction to every future implementer to write a body nothing runs, EVERY declaration below
        // names the caller that makes it live. If you remove that caller, remove the method with it.
        //
        // FIVE of the six came back, not six. `IsWindowMinimized` stayed out because У9 found no caller:
        // the candidates were a restore button, which cannot be clicked on a window you cannot see, and a
        // frame the run loop skips while the window is iconified — and both of its implementations
        // returned a literal `false`, so restoring it would have restored a stub.
        //
        // RT1j WROTE THAT CALLER, and it asks a different question, which is why the name below is not
        // `IsWindowMinimized`. What the frame loop needs to know is not whether the OS considers the
        // window iconified but whether there is anything to draw INTO: those differ while a window is
        // being dragged shut, and it is the drawable area that decides whether an image can be acquired.
        // See HasDrawableArea below.
        //
        // У9's warning about that caller stands and is now a MEASURED cost, not a predicted one: while the
        // loop stands down nothing is presented, and the control channel releases a reply on a PRESENTED
        // frame (Editor/Core/Control/FrameGate.hpp), so a command sent to a minimised editor is answered
        // when the window comes back rather than while it is away. It is the cost of the fix and not a
        // choice made here: the frames that answered it before were acquiring no image, waiting on an
        // unsignalled semaphore and presenting a stale one.

        // The OS-visible title. With the system frame gone this is the only place the OS shows the
        // window's name — the Dock, Mission Control, the taskbar and the window switcher all read it —
        // so the editor composes "engine — project — level" and pushes it whenever the level changes.
        // GetTitle is what makes THIS the single owner of that string: the pusher compares against it
        // rather than keeping a second copy of what it last wrote (EditorLayer::SyncWindowTitle).
        [[nodiscard]] virtual const std::string& GetTitle() const                     = 0;
        virtual void                             SetTitle( const std::string& title ) = 0;

        // Where the window is and how big it is, in screen coordinates. Called by the title bar's drag and
        // by the resize borders the editor draws in place of the frame the OS no longer provides
        // (Editor::UI::WindowChrome).
        virtual void SetWindowSize( uint32_t width, uint32_t height ) = 0;
        virtual void SetWindowPos( int x, int y )                     = 0;
        virtual void GetWindowPos( int& x, int& y ) const             = 0;

        // The title bar's three buttons, and its double-click.
        virtual void Maximize() = 0;
        virtual void Restore()  = 0;
        virtual void Minimize() = 0;

        // ASKED OF THE OS EVERY TIME, never remembered. "Is this window maximized" is a fact with two
        // possible owners — a flag of ours and the window manager — and the pair goes out of step the
        // first time anything else maximizes the window. The implementations are one glfwGetWindowAttrib
        // call each for that reason. Read by the bar to pick between the maximize and restore icons, and
        // by the double-click to decide which way to toggle.
        [[nodiscard]] virtual bool IsWindowMaximized() const = 0;

        // Moves the live window into @p mode — GameUserSettings::Apply's door to the window. @p width x
        // @p height is the client size for Windowed and the monitor's video mode for Fullscreen; the other
        // two modes take their size from the monitor. The swapchain is rebuilt for the new size.
        // Refuses, with the reason, when there is no monitor to put the window on (a closed lid).
        [[nodiscard]] virtual Common::BoolResultStr SetWindowMode( WindowMode mode, uint32_t width,
                                                                   uint32_t height ) = 0;
        [[nodiscard]] virtual WindowMode            GetWindowMode() const            = 0;

        // Whether the OS draws this window's frame. Read by the editor: the chrome is drawn only when the
        // application owns the frame, so one build serves both answers and neither is a second code path
        // nobody exercises.
        [[nodiscard]] virtual bool IsDecorated() const = 0;

        // WHETHER THERE IS ANYTHING TO DRAW INTO — false while the window is minimised, when the window
        // system reports a 0x0 FRAMEBUFFER. Read by Application::Run, which stands the whole frame down
        // while it is false (see the note above on IsWindowMinimized).
        //
        // THE FRAMEBUFFER SIZE, ASKED OF THE WINDOW SYSTEM, and not GetWidth/GetHeight below: those two
        // answer from a cache that is deliberately NOT updated while the size is degenerate, so that the
        // last good size survives a minimise for whoever restores the layout. That cache is the right
        // answer to "how big is this window normally" and the wrong one to "can I acquire an image now" —
        // it reports 1280x720 for a window that is in the taskbar.
        [[nodiscard]] virtual bool HasDrawableArea() const = 0;

        // THE DISPLAY'S PIXELS PER LOGICAL POINT for this window (glfwGetWindowContentScale; 2 on a Retina panel,
        // the Windows DPI setting / 96 there, 1 on a plain display). Read by the game's viewport to render at the
        // logical resolution and upscale at present (UE r.SecondaryScreenPercentage.GameViewport, auto mode),
        // unless the project lets the game render at the native pixels (RendererSettings::GameViewportHighDPI).
        [[nodiscard]] virtual float GetContentScale() const = 0;

        // Puts the (hidden-created) window on screen and gives it the focus. Called by ShowCover's first paint,
        // and by the editor when its start is over — every stage run and the scene's content settled — immediately
        // before the first frame a person is meant to see (EditorLayer::RevealWhenReady).
        virtual void Show() = 0;

        // Present pacing (Settings::ResolvePresentPacing). Once the swapchain is built, rebuilds it when the value
        // changes; before (WindowSpecification::Display already reached it at Init), stores it without a rebuild.
        // The swapchain is the only holder of the live value.
        virtual void                      SetDisplay( const Common::Scalability::DisplaySettings& display ) = 0;
        [[nodiscard]] virtual uint32_t    GetWidth() const         = 0;
        [[nodiscard]] virtual uint32_t    GetHeight() const        = 0;
        [[nodiscard]] virtual const void* GetNativeWindow() const  = 0;

        // The frame's own result, passed through rather than swallowed. See Renderer.cpp: this link
        // declared them void, which is one of the three places a failed present used to vanish.
        // The window's frame boundary on @p context (the one Application made from this window): the caller
        // hands it in, so the window, a RenderCore type, reaches no engine-level locator.
        [[nodiscard]] virtual Common::BoolResultStr PrepareNextFrame( const Graphic::RendererContext& context ) const = 0;
        [[nodiscard]] virtual Common::BoolResultStr PresentFinalImage() const = 0;

        virtual std::shared_ptr<Graphic::SwapChain> GetWindowSwapChain() = 0;

        virtual void                             SetEventTree( Common::EventTree& events ) = 0;

        // The system clipboard as UTF-8 text (GLFW's clipboard of this window). Empty when it holds no text.
        [[nodiscard]] virtual std::string        GetClipboardText() const                    = 0;
        virtual void                             SetClipboardText( const std::string& text ) = 0;
        [[nodiscard]] virtual Common::EventTree* GetEventTree() const                      = 0;

        template <Common::RoutedEvent E>
        Common::EventReply Route( E& event )
        {
            Common::EventTree* events = GetEventTree();
            return events != nullptr ? events->Route( event ) : Common::EventReply{};
        }

        bool OnWindowResized( Common::EventWindowResize& resize )
        {
            if ( const std::shared_ptr<Graphic::SwapChain> swapChain = GetWindowSwapChain() )
                swapChain->RequestRebuild( resize.width, resize.height );
            return false;
        }

        // THE SWAPCHAIN'S STEP 2 (Graphic/SwapChainSurface.hpp): formats, present mode, images. ANY THREAD, after
        // the caller made the surface on the main thread (Graphic::CreateSwapChainSurface); refused without it. It
        // writes no window state the main thread owns (the cached size is the size callback's): the extent built is
        // the surface's own, asked with the size the window had at Init.
        virtual Common::ResultStr<bool> SetupSwapChain( const std::shared_ptr<Engine::Device>& device ) = 0;

        static std::shared_ptr<Window> Create( const WindowSpecification& specification );
    };
} // namespace Desert
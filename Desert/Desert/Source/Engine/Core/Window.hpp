#pragma once

#include <cstdint>
#include <string>
#include <string_view>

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
        bool       VSync     = true;
        // FALSE = CREATED HIDDEN, and nothing but `Window::Show` puts it on screen. The editor asks for it:
        // a full-size window that is blank and not answering for the seconds its start takes is what its
        // own splash exists to replace (Editor/Splash/SplashScreen.hpp), and the swapchain renders into a
        // hidden window exactly as into a visible one. The packaged Runtime leaves it true.
        bool Visible = true;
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

        // THE BOOT FRAME: what the window shows before the swapchain has presented into it - black, with @p label
        // centred near the bottom, drawn by the platform (Windows: GDI; macOS: AppKit), so the window is never the
        // white, unpainted rectangle of the 12-07 start. Repaints when the label changed or the OS damaged the
        // window; cheap to call every kKeepAlivePeriod. The boot frame ENDS AT THE SWAPCHAIN'S FIRST PRESENT: from
        // then the swapchain owns the pixels and a call paints nothing over them. Callers: the Application's
        // device bring-up and the Runtime's loading screen until its first present. The window's thread only.
        virtual void PaintBootFrame( std::string_view label ) = 0;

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

        // Puts a window created with `Visible = false` on screen and gives it the focus. Called by the
        // editor when its start is over — every stage run and the scene's content settled — immediately
        // before the first frame a person is meant to see (EditorLayer::RevealWhenReady).
        virtual void Show() = 0;

        // Present pacing from machine.json (MachineSettings::Display, applied by QualityBoot). Rebuilds the
        // swapchain when it changes; the swapchain is the only holder of the live value.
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

        virtual Common::ResultStr<bool> SetupSwapChain( const std::shared_ptr<Engine::Device>& device ) = 0;

        static std::shared_ptr<Window> Create( const WindowSpecification& specification );
    };
} // namespace Desert
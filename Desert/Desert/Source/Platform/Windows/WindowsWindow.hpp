#pragma once

#include <Engine/Core/Glfw.hpp>

#include <Engine/Core/Window.hpp>

#include <Common/Core/Events/WindowEvents.hpp>

#include <atomic>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace Desert::Platform::Windows
{
    class WindowsWindow : public Desert::Window
    {
    public:
        WindowsWindow( const WindowSpecification& specification );
        virtual ~WindowsWindow();

        virtual Common::ResultStr<bool> Init() override;

        virtual void ProcessEvents() override;
        void         KeepAlive() override;
        [[nodiscard]] bool ShowCover( const CoverPicture& picture ) override;
        [[nodiscard]] bool PaintCoverMotion( std::span<const CoverRect> rects, const glm::vec4& accent ) override;
        void               EndCover() override;

        [[nodiscard]] virtual const std::string& GetTitle() const override
        {
            return m_Data.Specification.Title;
        }
        virtual void SetTitle( const std::string& title ) override;

        virtual void SetWindowSize( uint32_t width, uint32_t height ) override;
        virtual void SetWindowPos( int x, int y ) override;
        virtual void GetWindowPos( int& x, int& y ) const override;

        virtual void Maximize() override;
        virtual void Restore() override;
        virtual void Minimize() override;
        virtual void Show() override;

        [[nodiscard]] virtual bool IsWindowMaximized() const override;
        [[nodiscard]] virtual bool IsDecorated() const override
        {
            return m_Data.Specification.Decorated;
        }

        [[nodiscard]] bool HasDrawableArea() const override;
        [[nodiscard]] glm::uvec2 GetFramebufferSize() const override;
        [[nodiscard]] float GetContentScale() const override;

        [[nodiscard]] Common::BoolResultStr SetWindowMode( WindowMode mode, uint32_t width,
                                                           uint32_t height ) override;
        [[nodiscard]] WindowMode            GetWindowMode() const override
        {
            return m_Data.Specification.Mode;
        }

        [[nodiscard]] virtual uint32_t GetWidth() const override;
        [[nodiscard]] virtual uint32_t GetHeight() const override;
        // Runtime toggle: the swapchain picks its present mode at creation, so the new pacing only takes
        // effect once it is rebuilt (RequestRebuild does that). Storing the flag alone — which is all this used
        // to do — left the setting inert.
        void SetDisplay( const Common::Scalability::DisplaySettings& display ) override
        {
            if ( !m_SwapChain || m_SwapChain->Display() == display )
            {
                return;
            }
            m_SwapChain->SetDisplay( display );
            // Before the swapchain is built the stored value is what it is built with: nothing to rebuild.
            if ( m_SwapChainBuilt.load( std::memory_order_acquire ) )
                m_SwapChain->RequestRebuild( m_Data.Specification.Width, m_Data.Specification.Height );
        }
        [[nodiscard]] virtual const void* GetNativeWindow() const override;

        [[nodiscard]] virtual Common::BoolResultStr PrepareNextFrame( const Graphic::RendererContext& context ) const override;
        [[nodiscard]] virtual Common::BoolResultStr PresentFinalImage() const override;

        virtual std::shared_ptr<Graphic::SwapChain> GetWindowSwapChain() override
        {
            return m_SwapChain;
        }

        [[nodiscard]] std::string GetClipboardText() const override;
        void                      SetClipboardText( const std::string& text ) override;

        void SetEventTree( Common::EventTree& events ) override
        {
            m_Data.Events = &events;
        }

        [[nodiscard]] Common::EventTree* GetEventTree() const override
        {
            return m_Data.Events;
        }

        virtual Common::ResultStr<bool> SetupSwapChain( const std::shared_ptr<Engine::Device>& device ) override;

    private:
        /// Refill the cached Width/Height from the OS after a call that resized the window without going
        /// through the resize callback yet. See the definition for why one frame of staleness matters.
        void RefreshCachedSize();

        // Puts the cover's window procedure in front of GLFW's (the first ShowCover); false when Win32 refused.
        [[nodiscard]] bool InstallCover();

    public:
        // THE BOOT COVER (Window::ShowCover) - the window procedure GLFW gave the native window, wrapped so that
        // WM_PAINT is answered with the loading-screen picture and the motion rects while nothing else draws into
        // the window. Win32 types are held as integers so this header does not open <windows.h>; the painting is in
        // the .cpp. Public only for the window procedure there, which reaches it through a window property. Window
        // thread only: ShowCover, PaintCoverMotion, EndCover and the procedure all run on it.
        struct Cover
        {
            intptr_t             PreviousProc = 0; // GLFW's WNDPROC, given back by EndCover
            bool                 Installed    = false;
            std::vector<uint8_t> Bgra;              // the picture, top-down BGRA8 (a GDI DIB's byte order)
            int32_t              Width  = 0;        // picture pixels
            int32_t              Height = 0;
            std::vector<CoverRect> MotionAreas;     // the layout's Bar and Spinner, repainted on every motion step
            std::vector<CoverRect> Motion;          // the motion rects last given, picture pixels
            uint32_t               Accent = 0;      // COLORREF, sRGB
        };

    private:
        struct WindowData
        {
            WindowSpecification Specification;
            Common::EventTree*  Events = nullptr;
        } m_Data;

        GLFWwindow* m_GLFWWindow = nullptr; // owned: glfwDestroyWindow in the destructor
        // Whether this window counted itself into the GLFW users (Init got past glfwInit); the destructor
        // takes back exactly what Init gave, so a window whose Init failed early cannot terminate GLFW.
        bool m_HoldsGLFW = false;
        // A window created hidden is maximized when it is SHOWN, never before: see Show().
        bool                                m_MaximizeOnShow = false;
        // The Decorated the application ASKED for. Specification.Decorated holds what the window HAS, which a
        // monitor-covering mode turns off; the windowed modes give the request back (SetWindowMode).
        bool                                m_RequestedFrame = true;
        std::shared_ptr<Graphic::SwapChain> m_SwapChain;
        // Set by SetupSwapChain (any thread) once the swapchain is built; SetDisplay before it stores only.
        std::atomic<bool> m_SwapChainBuilt{ false };
        // The size SetupSwapChain asks for: the window's at the end of Init, taken on the main thread so the
        // build (on a job) reads nothing the size callback writes.
        uint32_t m_SwapChainAskWidth  = 0;
        uint32_t m_SwapChainAskHeight = 0;
        Cover                               m_Cover;
    };
} // namespace Desert::Platform::Windows

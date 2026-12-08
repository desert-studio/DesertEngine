#pragma once

#include <Engine/Core/Glfw.hpp>

#include <Engine/Core/Window.hpp>

#include <Common/Core/Events/WindowEvents.hpp>

#include <atomic>
#include <cstdint>
#include <span>

namespace Desert::Platform::MacOS
{
    class MacOSWindow : public Desert::Window
    {
    public:
        MacOSWindow( const WindowSpecification& specification );
        virtual ~MacOSWindow();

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
        void         Show() override;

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
        // Mirrors WindowsWindow: the swapchain picks its present mode at creation, so the new pacing only
        // applies once it is rebuilt. MoltenVK exposes FIFO + IMMEDIATE, so switching VSync off works here
        // too — storing the flag alone (which is all this used to do) left the setting inert.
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

        // THE BOOT COVER (Window::ShowCover): a borderless child window showing the loading-screen picture and the
        // motion rects, laid over the content area by the first ShowCover and taken off by EndCover. A child window
        // and not a subview: the surface makes the content view host a CAMetalLayer, and a layer-hosting view does
        // not show subviews. The handle is the child NSWindow, retained by Cocoa::InstallCover. Main thread only.
        void*    m_Cover        = nullptr;
        uint32_t m_CoverWidth   = 0; // the picture's pixels, the space the motion rects are given in
        uint32_t m_CoverHeight  = 0;
    };

    // THE COCOA HALF OF THE BOOT COVER AND THE KEEP-ALIVE (MacOSWindowCocoa.mm): AppKit is Objective-C, and this
    // window's source is C++. Every function runs on the main thread, the one AppKit allows.
    namespace Cocoa
    {
        /// Orders the cover - a borderless child window whose content is the picture, stretched to it - over
        /// @p window's content area. Returns the retained child NSWindow; null, said in the log, when AppKit gives
        /// no window to lay it over.
        [[nodiscard]] void* InstallCover( GLFWwindow* window );
        /// Follows the content area, swaps the picture (straight RGBA8 sRGB, top row first) and draws now.
        void ShowCoverPicture( GLFWwindow* window, void* cover, const CoverPicture& picture );
        /// Follows the content area, lays the motion rects (picture pixels of a pictureWidth x pictureHeight
        /// picture) over the picture in the sRGB accent and draws now.
        void PaintCoverMotion( GLFWwindow* window, void* cover, std::span<const CoverRect> rects,
                               uint32_t pictureWidth, uint32_t pictureHeight, float red, float green, float blue );
        /// Takes the cover off and releases it; the swapchain's layer is what the content area shows from then.
        void RemoveCover( GLFWwindow* window, void* cover );
        /// [NSApp nextEventMatchingMask:… dequeue:NO]: the application answers, and no event is taken.
        void KeepAlive();
    } // namespace Cocoa
} // namespace Desert::Platform::MacOS

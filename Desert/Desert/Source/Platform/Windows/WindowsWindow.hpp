#pragma once

#include <Engine/Core/Glfw.hpp>

#include <Engine/Core/Window.hpp>

#include <Common/Core/Events/WindowEvents.hpp>

#include <atomic>
#include <cstdint>
#include <string>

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
        void         PaintBootFrame( std::string_view label ) override;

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

        // The boot frame's GDI painter (see BootFrame below): installed on the native window by Init, taken off on
        // the window's thread once the swapchain has presented (ProcessEvents, PaintBootFrame, the destructor).
        void InstallBootFrame();
        void EndBootFrame();

    public:
        // THE BOOT FRAME (Window::PaintBootFrame) — the window procedure GLFW gave the native window, wrapped so
        // that WM_PAINT is answered with black and the label while nothing else draws into the window. Win32
        // types are held as integers so this header does not open <windows.h>; the definitions are in the .cpp.
        // Public only for the window procedure in the .cpp, which reaches it through a window property.
        struct BootFrame
        {
            std::wstring Label;
            intptr_t     PreviousProc = 0;       // GLFW's WNDPROC, given back by EndBootFrame
            void*        Font         = nullptr; // HFONT made at install, deleted by EndBootFrame
            bool         Installed    = false;
            // Set by the first PresentFinalImage, on whichever thread presents (the render task): from then the
            // swapchain owns the pixels, WM_PAINT goes straight to GLFW, and the window's thread unhooks.
            std::atomic<bool> SwapChainPresented{ false };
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
        // Mutable for its one atomic: PresentFinalImage (const) says the swapchain has presented.
        mutable BootFrame m_BootFrame;
    };
} // namespace Desert::Platform::Windows

#pragma once

// LOADING-SCREEN package A: THE APPLICATION'S BOOT COVER (Core/BootCover.hpp).
//
// One per Application that shows its own window (ApplicationInfo::Visible), made right after the window and kept
// for the Application's whole life. It owns what the platform cover shows - the newest picture, the motion, the
// stage line - and the paint-gap measure; the Window (Window::ShowCover / PaintCoverMotion / EndCover) only paints
// what it is given, in its own plain types (Desert::CoverPicture), converted here.
//
// THE BOOT PICTURE IS COMPOSED ON A WORKER. StartBootPicture copies its inputs on the main thread (the project's
// GameSettings::LoadingScreen, the default scene's path, the window's framebuffer size) and one JobSystem job reads the default
// scene's `Settings.LoadingScreen` override, resolves the screen (Project::ResolveLoadingScreen), decodes the art,
// reads the font and composes. The main thread adopts the result in PaintDue and shows the window with it already
// painted: the first paint is the authored screen.
//
// WHO PAINTS WHEN. PaintDue is the keep-alive's hook (Core::KeepAliveScope) and the loop's cover tick, so it runs
// inside every long main-thread wait as well as between slices: it shows a newer picture at once and repaints the
// motion every kBootCoverPeriodMs. Every completed paint is one sample of the paint gap.
//
// THE GAP HAS ONE OWNER PER PHASE. The cover owns it while held, plus exactly one hand-off sample: the first
// present after Release, measured from the cover's last paint. Every later present is the presenting layer's gap
// (it excludes its own measuring tool, the frame shot), so NotePresent returns at once after the hand-off.
//
// A PICTURE GIVEN FROM OUTSIDE (BootCover::SetPicture, a layer's own compose) WINS for good: from the first one
// on, the host composes nothing of its own (no stage or size recompose); it still paints the motion from the
// screen settings of its boot compose.
//
// Main thread, except where a BootCover override says "any thread".

#include <Engine/Core/BootCover.hpp>
#include <Engine/Core/Window.hpp>

#include <Projects/LoadingScreenSettings.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Desert::Core
{
    class BootCoverHost final : public BootCover
    {
    public:
        using Clock = std::chrono::steady_clock; ///< Core::StartupClock (asserted equal in BootCoverHost.cpp)

        /// @p window outlives the host (the Application declares the host after it). @p processStart is what
        /// FirstPictureMs counts from. Installs the host as this thread's ApplicationBootCover.
        BootCoverHost( Window& window, Clock::time_point processStart );
        ~BootCoverHost() override;

        BootCoverHost( const BootCoverHost& )            = delete;
        BootCoverHost& operator=( const BootCoverHost& ) = delete;

        // ===== BootCover =====
        void                      SetPicture( std::shared_ptr<const UI::LoadingScreenPicture> picture ) override;
        void                      SetProgress( float fraction ) override;
        [[nodiscard]] bool        IsHeld() const override;
        void                      Release() override;
        [[nodiscard]] double      FirstPictureMs() const override;
        [[nodiscard]] double      LongestPaintGapMs() const override;
        [[nodiscard]] std::string LongestPaintGapAt() const override;

        /// Main thread, once, right after the window exists: starts the boot compose job (see the header note).
        void StartBootPicture();
        /// Main thread: adopts a finished compose, shows a newer picture, recomposes for a new size, stage or tip,
        /// and repaints the motion when kBootCoverPeriodMs has passed since the last motion paint. Nothing once
        /// released.
        void PaintDue();
        /// Main thread: the stage line (Development builds, or LoadingStageVisibility::Always). A change
        /// recomposes on a worker, one compose in flight at a time.
        void SetStage( std::string_view stage );
        /// Main thread: one present was handed over. The first one after Release is the cover's hand-off sample
        /// (logged as `[BootCover] hand-off gap`); every other call does nothing.
        void NotePresent();
        /// The hand-off sample: the last cover paint to the first present after Release (0 until it happened).
        [[nodiscard]] double HandOffGapMs() const;
        /// The smallest bar change a painter can show (one pixel of the bar), for StartupProgress::Sample.
        [[nodiscard]] double MinVisibleStep() const;

        /// What one compose job (a JobSystem job of BootCoverHost.cpp) hands back. Errors are said on the main
        /// thread; a picture may come with errors (an image that did not decode is left out of it, said).
        struct Composed
        {
            std::shared_ptr<const UI::LoadingScreenPicture> Picture; ///< null: nothing could be composed
            std::shared_ptr<const UI::LoadingScreenArt>     Art;     ///< the boot compose only
            std::optional<Project::LoadingScreenSettings>   Screen; ///< the boot compose only: the resolved screen
            std::string                                     Stage;  ///< the stage line it was composed with
            uint32_t                                        TipIndex = 0;
            std::vector<std::string>                        Errors;
        };

    private:

        void                 AdoptComposed();
        void                 StartRecompose( uint32_t width, uint32_t height, uint32_t tipIndex );
        void                 ShowPicture( std::shared_ptr<const UI::LoadingScreenPicture> picture );
        void                 PaintMotion( Clock::time_point now );
        void                 RecordPaint( Clock::time_point now );
        [[nodiscard]] bool   StageShown() const;
        [[nodiscard]] double MsSinceStart( Clock::time_point now ) const;

        Window&                 m_Window;
        const Clock::time_point m_ProcessStart;
        BootCoverHost* m_OuterHost = nullptr; ///< the ambient this one replaced (nesting, as KeepAliveScope)

        // Any thread.
        std::atomic<bool>                               m_Held{ true };
        std::atomic<float>                              m_Progress{ 0.0f };
        std::atomic<double>                             m_FirstPictureMs{ 0.0 };
        mutable std::mutex                              m_PendingMutex;
        std::shared_ptr<const UI::LoadingScreenPicture> m_Pending; ///< SetPicture's newest, taken by PaintDue

        // Main thread.
        std::future<Composed>                           m_Compose; ///< the one compose in flight (invalid: none)
        bool                                            m_External = false; ///< a SetPicture picture was shown
        std::optional<Project::LoadingScreenSettings>   m_Screen;           ///< the boot compose's resolved screen
        std::shared_ptr<const UI::LoadingScreenArt>     m_Art;
        std::shared_ptr<const UI::LoadingScreenPicture> m_Shown;
        std::vector<CoverRect>                          m_MotionAreas;     ///< m_Shown's, in the window's types
        std::string                                     m_Stage;           ///< the stage line asked for
        std::string                                     m_ComposedStage;   ///< the stage line m_Shown carries
        uint32_t                                        m_TipBase     = 0; ///< the launch's first tip
        uint32_t                                        m_ComposedTip = 0;
        bool                                            m_WindowShown = false;
        Clock::time_point                               m_PictureSince{}; ///< the first picture's paint
        Clock::time_point                               m_LastMotion{};

        // The paint gap: written on the main thread, read by any thread.
        mutable std::mutex               m_GapMutex;
        std::optional<Clock::time_point> m_LastPaint;
        double                           m_LongestGapMs = 0.0;
        std::string                      m_LongestGapAt;
        std::string                      m_LastPaintAt;            ///< the main-thread step of m_LastPaint
        double                           m_HandOffGapMs   = 0.0;
        bool                             m_HandOffSampled = false; ///< main thread only
    };

    /// Main thread: a present was handed over outside Application::Run (PresentInterimFrame) - NotePresent of
    /// this thread's cover host, if there is one.
    void NoteApplicationPresent();
} // namespace Desert::Core

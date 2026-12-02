#pragma once

// THE PROFILER WINDOW (UE: the Stats / SProfilerWindow pair). The CPU+GPU scope table as a window and as log
// lines (--gpu-profile) and the engine stats at the right of the menu bar. The --flight capture's per-frame rows
// are the play session's frame log (FrameLogRecorder.hpp), not this window's.
//
// A member of EditorLayer BY VALUE; what it reads arrives by reference. It knows nothing of EditorLayer: the
// layer decides WHEN (the capture's last frame, the menu bar) and this decides
// WHAT.

#include <array>
#include <cstdint>
#include <vector>

namespace Desert::Engine
{
    class Application;
}

namespace Desert::Core
{
    class Scene;
}

namespace Desert::Graphic
{
    class SceneRenderer;
}

namespace Desert::Editor
{
    class PlaySession;
    class SceneWorkspace;
    class ShotDirector;

    class ProfilerWindow
    {
    public:
        // The play session and the shot director are no longer read here (the --flight rows moved to the session's
        // frame log); the parameters stay until EditorLayer's construction drops them.
        ProfilerWindow( Engine::Application* application, SceneWorkspace& workspace, PlaySession& /*play*/,
                        const ShotDirector& /*shots*/ )
             : m_Application( application ), m_Workspace( workspace )
        {
        }

        // View ▸ Profiler and the toolbar toggle this.
        [[nodiscard]] bool& Shown()
        {
            return m_ShowProfiler;
        }

        /// @p rightMargin is how much of the bar's right-hand end is already spoken for — the window
        /// buttons — so the stats right-align against them instead of underneath them.
        void DrawEngineStats( float rightMargin );
        void DrawProfilerWindow();
        /// The profiler's CPU+GPU table as log lines — the panel's button and --gpu-profile share it.
        /// @p renderer: the view whose draw bins and mesh passes the DrawBins / MeshPasses lines read (the
        /// workspace's primary renderer; null = those lines say none). A parameter, not m_Workspace: the
        /// dump is static, called by the shot director, the control channel and the palette.
        static void DumpProfilerToLog( const Graphic::SceneRenderer* renderer, ::Desert::Core::Scene* scene );

    private:
        // THE TABLE'S CELLS, formatted ONCE PER PUBLICATION (UE: the stat HUD formats a group when the stats
        // thread publishes a frame, Insights' tables virtualise their rows). The profiler publishes a window
        // twice a second; the window is painted every frame, so the numbers are printed here when
        // Profiler::PublishCount moves and the paint only submits the rows the clipper says are visible.
        struct TableRow
        {
            std::array<char, 16> Cpu{};
            std::array<char, 16> Wait{}; // "-" when the scope waited for nothing
            std::array<char, 16> Gpu{};  // "-" when no GPU time reached the row
            std::array<char, 16> GpuSelf{};
            std::array<char, 16> Pct{};
            std::array<char, 16> Calls{};
            bool                 Waited = false;
            bool                 Timed  = false; // GPU columns carry a measurement
            bool                 Hot    = false; // over 25 % of the frame
        };
        // Re-formats m_TableRows from the profiler's published window when it is a new one.
        void RefreshTable();
        void DrawFrameTimeGraph() const;

        Engine::Application* m_Application;
        SceneWorkspace&      m_Workspace;

        std::vector<TableRow> m_TableRows;                    // by row of Profiler::LastFrame
        uint64_t              m_TablePublish    = UINT64_MAX; // the publication m_TableRows was formatted from
        double                m_TableGpuFrameMs = 0.0;        // that publication's GPU frame bracket

        // THE FRAME-TIME GRAPH (UE `stat unitgraph`): every frame's own wall time, not the averaged window above -
        // an average over half a second hides exactly the one long frame a hitch is. A ring of the last
        // kFrameHistory frames, oldest first when drawn.
        static constexpr std::size_t           kFrameHistory = 240;
        std::array<float, kFrameHistory>       m_FrameHistory{};
        std::size_t                            m_FrameHistoryNext  = 0;
        std::size_t                            m_FrameHistoryCount = 0;

        bool m_ShowProfiler = true; // View ▸ Profiler toggles the profiler window
    };
} // namespace Desert::Editor

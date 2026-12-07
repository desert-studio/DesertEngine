# LOADING-SCREEN-A — remainder (agent ran out of calls)

Brief: C:/Users/danil/.claude/studio/briefs/LOADING-SCREEN-A-BRIEF.md, design S:/aftmp/DESIGN-LOADING-SCREEN.md «### Пакет A».

## Done in this branch (not built)
- Window.hpp: PaintBootFrame -> ShowCover / PaintCoverMotion / EndCover; WindowSpecification::Visible deleted (every window created hidden).
- Platform/Windows/WindowsWindow.cpp/.hpp: CoverProc (WM_ERASEBKGND=1, WM_PAINT = picture + motion rects in one BitBlt, PaintCoverRegion), ShowCover (installs proc on first call, shows window), PaintCoverMotion (repaints Layout.Bar/Spinner areas), EndCover; label/font path and SwapChainPresented deleted; creation always hidden (m_MaximizeOnShow).
- Platform/MacOS/MacOSWindow.cpp/.hpp, MacOSWindowCocoa.mm: child NSWindow with NSImageView (NSBitmapImageRep, sRGB) + layer-backed subviews for motion rects; same three calls; SwapChainPresented deleted; always hidden.
- MainThreadKeepAlive.hpp/.cpp: gap measuring (MainThreadGaps/TakeMainThreadGaps) deleted; KeepAliveScope(keepAlive, paintDue); NoteMainThreadBeat calls paintDue; MainThreadStep() added.
- Common/Core/Layer.hpp: virtual void OnCoverTick() {}.

## OPEN: arch_census RISE layer-matrix (mine)
- Platform/Windows/WindowsWindow.cpp:20 and Platform/MacOS/MacOSWindow.cpp:15 (+ MacOSWindowCocoa.mm:5) include
  Engine/UI/LoadingScreen/LoadingScreenPicture.hpp: RenderCore -> Engine is not a DEP. Fix first: Window.hpp
  (RenderCore) must not name UI types. Give Window.hpp its own plain cover types (e.g. `struct CoverRect {int32 X,Y,W,H}`,
  `struct CoverPicture { uint32 Width, Height; std::span<const uint8_t> Rgba; std::span<const CoverRect> MotionAreas; }`)
  and convert UI::LoadingScreenPicture -> CoverPicture in BootCoverHost.cpp (Engine), which calls the window.
  The Windows .hpp already has CoverRect (move it to Window.hpp). Then drop the UI includes and the UI forward
  declarations from Window.hpp.
- The third RISE (Projects -> CoreReflection, LoadingScreenSettings.hpp:13) is the contract's; package D's cmake line.

## NEXT (the branch does not compile until these are done)
1. NEW Engine/Core/BootCoverHost.hpp/.cpp: class BootCoverHost : public Core::BootCover.
   - ctor(Window&, StartupClock::time_point processStart); lives the Application's whole life (pointer stays valid after Release).
   - BootCover overrides: SetPicture (mutex, pending picture), SetProgress (atomic<float>), IsHeld, Release (EndCover; Show() the window if no picture ever showed; idempotent), FirstPictureMs, LongestPaintGapMs/At.
   - PaintDue() main thread: poll the compose future; newer pending picture -> Window::ShowCover + RecordPaint; else every kBootCoverPeriodMs PaintCoverMotion(UI::LoadingScreenMotion(layout, settings, progress, ms), settings.Accent) + RecordPaint; recompose when window size != picture size.
   - NotePresent(): RecordPaint after release (gap = presents).
   - SetStage(label): Development only (DESERT_DEV_INSTRUMENTS) and ShowStage visible: recompose, one job in flight + dirty flag.
   - RecordPaint: gap = now - lastPaint, at = Core::MainThreadStep().
   - Boot job (Common::JobSystem::Get().Async, noexcept): inputs copied on main thread: Project::CurrentGameSettings().LoadingScreen (D adds the field), Project::ProjectContext::DefaultScenePath(), Common::Constants::Path::ASSETS_PATH, FONTS_PATH / "Roboto-Regular.ttf", window size, state {Stage, TipIndex = launch seconds % tips, Development}. Worker: read the scene "Settings.LoadingScreen" via Common::Json::TextDocument + Reflection::DeserializeReflected (see SceneSerializer.cpp:461-470, ReflectionRegistry Find("LoadingScreenOverride")), ResolveLoadingScreen, UI::DecodeLoadingArt(Background/Logo if IsSet), font bytes, UI::ComposeLoadingScreen. Errors -> strings, LOG_ERROR on main thread; on failure Show() the window.
   - ApplicationBootCover(): thread_local BootCoverHost* in anonymous namespace; null when no host or released.
2. Application.hpp: ApplicationInfo::Visible doc = "the Application shows the window itself behind the boot cover"; add std::optional<Core::StartupClock::time_point> ProcessStart (unset -> LOG_WARN, measure from ctor); member std::unique_ptr<Core::BootCoverHost> declared after m_Window, before m_KeepAlive.
3. Application.cpp:
   - :128 delete windowSpec.Visible; after window Init (:173-176) create the host when appInfo.Visible.
   - :182 m_KeepAlive.emplace([window]{window->KeepAlive();}, host ? [host]{host->PaintDue();} : {}).
   - :199-211 enterPhase/followPhases: host->SetStage(PhaseLabel), host->SetProgress(startup->Sample(now, minStep).Fraction), host->PaintDue() instead of m_Window->PaintBootFrame.
   - :64-94 RunWhileMainThreadAnswers waits by kBootCoverPeriodMs (static_assert <= kKeepAlivePeriod).
   - Run after ProcessEvents (:516): if host held -> every layer OnCoverTick(); still held -> PaintDue, sleep_until(tick + 16 ms), continue (like the drawable skip :537-554).
   - Present enqueue (:772-785): host->NotePresent(); the NoteMainThreadBeat at :519/:785/:862 go.
4. Re-read all, python scripts/Dev/arch_census.py, commit, reviewer chain, accept.

## NEEDS (other packages' files)
- Runtime/Source/RuntimeLayer.cpp:967 TakeMainThreadGaps removed -> BootCover::LongestPaintGapMs/At; :1369 PaintBootFrame removed; implement OnCoverTick + Release.
- Runtime/Source/Main.cpp:515 set appInfo.ProcessStart = s_ProcessStart.
- Desert/Tests/Engine/GameUserSettings/game_user_settings_test.cpp:43 RecordingWindow: ShowCover/PaintCoverMotion/EndCover instead of PaintBootFrame.
- Desert/Desert/Source/Engine/UI/Fonts/FontService.cpp: expose DefaultFontPath (font name spelled twice).

## Contract note
- BootCover.hpp ApplicationBootCover "null once released" vs B reading LongestPaintGap after release: B keeps the pointer from before Release (host lives with the Application).

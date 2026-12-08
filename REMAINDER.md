# GRASS-AA-PAR-A remainder (call budget ran out)

Done in this branch: Runtime flags and series (steps 1-5). The branch merges int/LOADING-SCREEN (f7a77809b), because the
design's lines (m_GameFrames, runtime-boot) exist only there.

- Runtime/Source/RuntimeShot.hpp:67-94 fields Count/AntiAliasing/HoldKey/HoldFromFrame/Step, FramePath; 160-221 parse and refusals.
- Runtime/Source/Main.cpp OnCreate: Step>0 -> SetFixedDeltaTime; kDevelopmentFlags carry the four flags.
- Runtime/Source/RuntimeLayer.cpp: ThisProcess persistence for a shot run (constructor); OnAttach applies --shot-aa;
  RecordShotIfDue series; OnFramePresented writes FramePath(i), releases the key after the last frame;
  ApplyShotAntiAliasing / SendHeldKey (dev region near RecordShotIfDue); hold press beside SetSdrCaptureRendition.

## NEXT

1. Tools/DesertCtl/Source/Main.cpp: `runtime-burst <series> <deproj> [--scene S] [--aa M] [--frames N] [--at F]
   [--hold k,f] [--step s]`, modelled on RuntimeBoot() (~line 800): each flag at most once, else kRefused;
   user dir out/"runtime-burst-user"; delete stale out/<series>_<digits>.png first; child args
   `--project p [--scene S] --shot out/<series>.png --shot-count N --shot-frames F [--shot-aa M] [--shot-hold k,f]
   [--shot-step s]` through RunChild (limit kRuntimeBootLimitSeconds); after exit 0 every out/<series>_0..N-1.png must
   exist, else kRefused naming the missing one. Usage line beside runtime-boot (~143), dispatch beside line ~970.
2. Scenarios/Foliage/GRASS-AA-PAR.scn: copy S:/wt/BASE-DEV/Scenarios/Foliage/GRASS-AA-PAR.scn (untracked there) and
   append after coststill, per method M in DLSS TAA TSR SMAA FXAA None (series rt<m>):
   `Когда runtime-burst rt<m> Projects/Desert/Desert.deproj --scene Projects/Desert/Content/Scenes/FIELD_Barn.desce --aa M --frames 16 --at 90 --hold w,60 --step 0.0333`
   `Тогда rt<m>_15 <кадр после 16 кадров ходьбы>`
   Thresholds: `Порог rttaa_15 sparkleexcess:rttaa,rtdlss < 5`, `Порог rttsr_15 sparkleexcess:rttsr,rtdlss < 5`;
   rtdlss/rtsmaa/rtfxaa/rtnone `sparkle:<s> < 100000` (print-only until the first play's До, then 0.70 x До).
   coststill: До+0.3 cannot be set - the До profile-dump (scn-1208-115042/line_317_profile-dump.txt) held no systems.
3. Scenarios/Foliage/GRASS-DLSS-PAR.scn is tracked in no branch (untracked in S:/wt/BASE-DEV and S:/wt/LAND-MSVC-ENV):
   the lead deletes it there.

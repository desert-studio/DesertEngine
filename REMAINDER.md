# NG-PT-REF2-A remainder

Blocked by CONTRACT-BREAK on Desert/Water/Source/Water/Public/WaterRayTracing.hpp (frozen):
- `Update(Graphic::RDG::RDGBuilder&, ...)` names a type that does not exist (RDG::Builder, RDGBuilder.hpp:220) - every includer fails to compile.
- No member owns the per-body BLAS targets (std::vector<std::unique_ptr<RayTracingDynamicMeshGeometryTarget>>, LandscapeRayTracing.cpp:182-333 pattern) nor the Changed list (std::vector<uint32_t>) RayTracingExternalPrimitives::Changed needs.
- Layering: the engine (SceneRenderer.cpp, package D) cannot hold a Water:: member; needs ISingleLayerWaterPass virtuals (SingleLayerWaterPass.hpp).

## NEXT
- Desert/Water/Source/Water/Private/WaterRayTracing.cpp: per body a dynamic mesh BLAS of the surface grid, RayTracingPrimitive{ .Water = true, GpuSceneRow = kPathTracingWaterRowFirst + i } (RayTracingScene.hpp:66, :150 already carry kMaskWater / Water).
- WaterRenderer.hpp:105 / WaterRenderer.cpp:856-881: replace m_UnderwaterMedium by a per-material cache of WaterBodyMedium; m_FrameBodyMedia beside m_FrameBodies; GetFrameBodyMedia() feeds GatherPathTracingWater (PathTracingWaterGather.hpp, done).
- Desert/Water/Source/Water/Sources.cmake: add Public/WaterRayTracing.hpp, Private/WaterRayTracing.cpp (scripts/Dev/sources_sync.py).
- Risk: SceneRendererFrameSurfaceCache.cpp:175-190 sizes its table by the max GpuSceneRow; a water row (0xFFF000+) in its list would make a 16M-entry table.

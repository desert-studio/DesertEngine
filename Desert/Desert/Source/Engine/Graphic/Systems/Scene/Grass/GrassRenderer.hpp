#pragma once

#include <Common/Core/Math/AABB.hpp>
#include <Engine/Assets/FrameRetireQueue.hpp>
#include <Engine/Graphic/GpuMemoryBudget.hpp>
#include <Engine/Graphic/GpuInstances.hpp>
#include <Engine/Graphic/InstanceWind.hpp>
#include <Engine/Graphic/Materials/MaterialInstance.hpp>
#include <Engine/Graphic/Materials/SceneResources.hpp>
#include <Engine/Graphic/Pipeline.hpp>
#include <Engine/Graphic/RDG/RDGBuilder.hpp>
#include <Engine/Graphic/ShaderBindingLayoutCache.hpp>
#include <Engine/Graphic/Systems/RenderSystem.hpp>
#include <Engine/Graphic/Systems/Scene/Grass/GrassBladeRayTracing.hpp>
#include <Engine/Graphic/Systems/Scene/Grass/GrassFieldLens.hpp>
#include <Engine/Graphic/Systems/Scene/Grass/GrassTileLevels.hpp>
#include <Engine/Graphic/VirtualGeometry/VirtualGeometryLayout.hpp>
#include <Engine/ShaderResources/StorageBuffer.hpp>

#include <glm/glm.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Desert
{
    class Mesh;
}

namespace Desert::Graphic
{
    struct ViewFrame;
    struct DeformationFieldReads;
}

namespace Desert::Graphic::System
{
    class MeshRenderer;

    // One landscape root's heights and grass-layer weights on ONE sample grid over all its tiles (tiles share
    // their edge samples), packed as the generator reads it (Programs/Grass/GrassGenerate.shader, FieldData):
    //   [0] samples X, [1] samples Z, [2] grass layer count, [3] 0, [4] origin X (float bits), [5] origin Z,
    //   [6] spacing cm, [7] 0, then one float world height per sample (kGrassNoHeight where no tile is loaded),
    //   then per grass layer one byte of weight per sample, four to a word.
    struct GrassFieldData
    {
        std::vector<uint32_t> Words;
        uint64_t              Revision = 0; // changes whenever Words do
    };
    inline constexpr float kGrassNoHeight = -2.0e30f;

    // UE FGrassVariety's placement, resolved by the ECS (LandscapeECSSystem) from the layer info's variety: units
    // are the asset's (Density per 1000 x 1000 cm, cm distances, Z up).
    struct GrassPlacement
    {
        float     Density           = 400.0f;
        float     PlacementJitter   = 1.0f;
        float     StartCullDistance = 0.0f;
        float     EndCullDistance   = 10000.0f;
        glm::vec2 AllowedDensityRange{ 0.0f, 1.0f };
        // The variety's world patches (Assets::Serialization::GrassPatches): Coverage 1 = everywhere.
        float     PatchCoverage = 1.0f, PatchSize = 1500.0f, PatchSoftness = 0.15f;
        uint32_t  PatchGroup = 0;
        uint32_t  Scaling    = 0; // 0 uniform, 1 free, 2 lock XY
        glm::vec2 ScaleX{ 1.0f }, ScaleY{ 1.0f }, ScaleZ{ 1.0f };
        bool      WeightAttenuatesMaxScale  = false;
        float     MaxScaleWeightAttenuation = 0.5f;
        bool      RandomRotation            = true;
        bool      AlignToSurface            = true;
        bool      CastDynamicShadow         = true;
    };

    // A procedural blade's shape (Assets::Serialization::GrassBlade, colours linear), resolved by the ECS. The
    // vertex stage reads the shape, colours and bend spreads (GrassBladeShapeGpu); the generator the clump, the
    // tilt, the facing jitter and the levels.
    struct GrassBladeDraw
    {
        float Height = 45.0f, Curvature = 0.35f, CurvatureSpread = 0.4f;
        float BendSpread = 0.0f, Tilt = 0.0f, FacingJitter = 0.0f, Stiffness = 0.3f;
        float TrampledLength = 0.4f; // the share of its length a pressed-flat blade keeps (DEFORM-LOOK-5)
        /// The material atlas's cards (u0, v tip, u1, v root) the blades draw from, and the widest one's width,
        /// cm at scale 1 (the bounds).
        std::vector<glm::vec4> Cards;
        float                  MaxWidth = 0.0f;
        float                  Clumping = 0.5f, ClumpSize = 35.0f, ClumpPull = 0.0f;
        float    Scatter = 0.0f, Patchiness = 0.0f, PatchSize = 800.0f;
        uint32_t Segments       = 6;
        float    LodDistance    = 700.0f;
        float    MinScreenWidth = 1.5f; // render pixels; 0 = no floor (Assets::Serialization::GrassBlade)
        // FPS-GRASS-HULL: the cards' cooked hulls (Assets::GrassCardHull, UE SubUV cutout), packed as the shape
        // buffer holds them - card k, class c, bands 2j and 2j + 1 in vec4 (k x classes + c) x bands / 2 + j as
        // (lo, hi, lo, hi) - and the opacity mask's level-0 texels; empty = the strip spans the full card.
        std::vector<glm::vec4> CardHulls;
        glm::vec2              HullTexels{ 0.0f };
    };
    // kGrassBladeHullClasses, kGrassBladeHullBands and kGrassBladeMaxCards: GrassLayout.hpp.

    // The mean blade's width (cm) at the ScaleX range's middle @p scaleX: the mean of its first
    // kGrassBladeMaxCards cards' widths (Height x du / dv) - the width the screen-width floor's distance is
    // measured by.
    [[nodiscard]] inline float GrassBladeMeanWidth( const GrassBladeDraw& blade, const glm::vec2 scaleX )
    {
        const size_t cards = std::min( blade.Cards.size(), kGrassBladeMaxCards );
        if ( cards == 0u )
            return 0.0f;
        float sum = 0.0f;
        for ( size_t i = 0; i < cards; ++i )
        {
            const glm::vec4& card = blade.Cards[i];
            sum += blade.Height * ( card.z - card.x ) / std::max( card.w - card.y, 1.0e-4f );
        }
        return sum * 0.5f * ( scaleX.x + scaleX.y ) / static_cast<float>( cards );
    }

    // A grass mesh's bounding radius about its root (cm at scale 1, from its local bounds): its bounds' half
    // diagonal plus the centre's horizontal offset - what the far LOD measures an instance's screen size by
    // (GrassRenderer::PrepareVariety).
    [[nodiscard]] inline float GrassFarLodRadius( const Common::Math::AABB& bounds )
    {
        const glm::vec3 centre = ( bounds.Min + bounds.Max ) * 0.5f;
        return glm::length( bounds.Max - bounds.Min ) * 0.5f + glm::length( glm::vec2( centre.x, centre.z ) );
    }

    struct GrassSectionDraw
    {
        MaterialInstancePtr Material;
        uint64_t            HiddenSubmeshes = 0;
    };

    struct GrassVarietyDraw
    {
        uint64_t Key   = 0; // stable: (root, layer, grass type, variety)
        uint32_t Layer = 0; // the grass layer's index in the field
        // Kind Mesh: the mesh every instance draws. Kind Blade: null - the renderer draws its blade strip.
        class Desert::Mesh* Mesh = nullptr;
        // Kind Blade: the shape; Sections then holds the one blade material.
        std::optional<GrassBladeDraw> Blade;
        std::vector<GrassSectionDraw> Sections;
        GrassPlacement                Placement;
        InstanceWind                  Wind;
    };

    struct GrassFieldDraw
    {
        uint64_t                              Root = 0;
        std::shared_ptr<const GrassFieldData> Field;
        std::vector<GrassVarietyDraw>         Varieties;
    };

    // UE's landscape grass (ALandscapeProxy::UpdateGrass) on the GPU: every frame, for the main view, each variety
    // of each landscape grows its instances on a world grid around the camera (GrassGenerate, one thread per cell,
    // culled to the view and faded out to EndCullDistance) into a buffer of its own, and its sections are drawn
    // through the mesh renderer's instanced cells - G-buffer or forward, and the cascades - by indirect draws
    // (GpuInstances.hpp). Nothing is stored in the level and nothing is read back. A Blade variety draws the
    // renderer's own blade strip (one per segment count, a level per halving) through the GrassBlade vertex path:
    // the generator sorts its instances into one bucket per level by distance, so a far blade has fewer segments.
    // GRASS-VIS: the previous frame's furthest HZB GrassGenerate culls the CAMERA's list by (GpuCull_IsOccludedByHzb,
    // the instance cull's test); the cascades and the TLAS keep every kept instance (UE: occlusion per view). Hzb
    // invalid: nothing is tested and Neutral is bound in its place; the camera still draws a list of its own, culled
    // by its side planes, while the full list is swept along the shadowed lights (GRASS-VIS-6), else the full list.
    struct GrassOcclusion
    {
        RDG::TextureRef Hzb{};     // last frame's furthest HZB of the view (SceneRenderer::FramePrevHzb)
        RDG::TextureRef Neutral{}; // bound when Hzb is invalid (System.Black)
        glm::mat4       PrevViewProjection{ 1.0f }; // what Hzb was built through, unjittered
        glm::uvec3      Extent{ 0u };               // Hzb's mip-0 size and mip count
    };

    class GrassRenderer final : public RenderSystem
    {
    public:
        // Out of line (GrassRenderer.cpp): m_Plan's deleter needs the complete GrassFramePlan.
        GrassRenderer( SceneRenderer* sceneRenderer, const std::shared_ptr<Framebuffer>& targetFramebuffer );

        Common::BoolResultStr Initialize() override;

        // BY REFERENCE (SceneRenderer::SubmitLandscapeGrass, REVIEW-FIX R6): @p draw is the recorded command's,
        // which outlives the bracket; the queue holds it until ClearQueue (EndScene). Nothing of it is copied
        // per capture face or per view.
        void Submit( GrassFieldDraw&& ) = delete; // the queue keeps a reference: a temporary would dangle
        void Submit( const GrassFieldDraw& draw )
        {
            m_Queue.emplace_back( draw );
        }
        // The Foliage quality every later AddFrame grows its varieties under (GrassQuality).
        void SetQuality( const GrassQuality& quality )
        {
            m_Quality = quality;
        }
        // RenderPipeline.GrassCullAsync (GPU-HZB-SPD): the camera cull's passes (CullPassFlags) request the
        // async compute pipe, or record on the graphics queue (the A/B). Set before AddFrame.
        void SetCullAsync( bool enabled )
        {
            m_CullAsync = enabled;
        }
        // DEFORM-GRASS-3 (UE: a deformed instance widens its bounds by its largest displacement): where the view's
        // deformation field holds a press this frame (GRASS-RASTER-COST: DeformationFieldRenderer::TrampledBox,
        // the box of what its contacts wrote, not its whole window) - xy its world X, Z minimum, zw its maximum
        // (cm); min > max (the default, NoTrampleWindow()) when nothing is pressed. The camera cull tests a blade
        // rooted inside it by the root-centred sphere of its laid-flat reach, so a blade pressed past its upright
        // bounds is not culled. Set before AddFrame.
        [[nodiscard]] static glm::vec4 NoTrampleWindow() noexcept
        {
            return glm::vec4( 1.0f, 1.0f, -1.0f, -1.0f );
        }
        // RT-PRESS-LAZY: @p window (SetTrampleWindow's) holds a press - its minimum is not past its maximum.
        [[nodiscard]] static bool HoldsPress( const glm::vec4& window ) noexcept
        {
            return window.x <= window.z && window.y <= window.w;
        }
        void SetTrampleWindow( const glm::vec4& window ) noexcept
        {
            m_TrampleWindow = window;
        }

        void ClearQueue()
        {
            m_Queue.clear();
        }

        // Before the cascades and the geometry: the generation nodes of this frame's view, and the sections handed
        // to @p meshes. A view that is not the main one (a capture face) grows nothing. @p rayTracing: the view
        // builds a TLAS this frame (RayTracingSceneRequired): the Blade varieties' level BLASes are prepared and
        // handed with the sections (GrassBladeRayTracing.hpp). @p occlusion: what the camera cull tests the
        // camera's list against. GRASS-VIS-24 (UE: grass built once per component, culled per view every frame):
        // a variety generates only when its inputs change (VarietyGpu::GenerateKey); a tested frame's camera list
        // depends on last frame's depth, so the camera cull runs every such frame over the kept instances.
        // GRASS-VIS-6: the full list (the cascades, the TLAS) is culled by the camera's side planes swept along
        // every directional light @p meshes fitted cascades for this frame
        // (MeshRenderer::DirectionalCasterSweeps), the camera's own list by the camera's planes; AddFrame runs
        // after MeshRenderer::UpdateCascades.
        // FPS-GRASS-PLAN (UE FSceneRenderer setup tasks: the CPU plan on a task into a plain struct, the resources
        // and the graph after the join) - the frame in three steps:
        // PrepareFrame, render thread, once @p occlusion is known (after UpdateCascades): the view volumes, the
        // frame's resets, and every planned variety's mesh (BladeStrip), entry and read-back counts.
        // PlanFrame, noexcept, on a setup task the caller launches after PrepareFrame and joins before
        // CommitFrame: every planned variety's PrepareVariety (capacities, pool ranges, records, visibility rows)
        // then its PlanVariety (on TaskGroup slices) - no GPU object, no service, no graph. Nothing else calls the
        // grass between the launch and the join. CommitFrame, render thread after the join: the field buffers, the
        // varieties' shape and visibility tables, the applies, the varieties past a repeated key (prepared
        // serially, as before), the pools and the passes. A frame refused between PrepareFrame and CommitFrame
        // draws no grass; the next PrepareFrame starts anew.
        // @p parallelSetup: RenderPipeline.ParallelSetup - off, the caller's task runs inline at its launch and
        // the plans inline in it: the same plan, the same frame.
        void PrepareFrame( const ViewFrame& frame, const MeshRenderer& meshes, bool rayTracing,
                           const GrassOcclusion& occlusion, bool parallelSetup );
        void PlanFrame() noexcept;
        void CommitFrame( RDG::Builder& graph, MeshRenderer& meshes );
        ~GrassRenderer();

        // GRASS-VIS phase 2 (UE two-phase occlusion): after this frame's furthest HZB of the phase-1 depth, the
        // instances last frame's HZB held back from the camera are re-tested against @p hzb (through the unjittered
        // @p viewProjection it was built from; @p extent its mip-0 size and mip count) and the visible ones appended
        // to the camera's list, drawn by the sections' PostRefs. @p hzb invalid (this frame built none): every
        // candidate is appended untested (the Neutral texture AddFrame was given is bound in its place), so a
        // missing HZB never drops the grass phase 1 held back. False: nothing was added (no tested list this frame).
        [[nodiscard]] bool AddFramePostOcclusion( RDG::Builder& graph, RDG::TextureRef hzb,
                                                  const glm::mat4& viewProjection, const glm::uvec3& extent );

        // FPS-GRASS-RESOLVE-2 / FPS-GRASS-SETUP-FUSE, THE BLADE SETUP (Ghost of Tsushima, GDC 2021: each visible
        // blade evaluated once into a compact record, by the compute that appends it): GrassCull's appending threads
        // (the camera cull, phase 2, the held lists' mode 7) write the GrassBladeSetupData of every camera slot they
        // fill at its raster-stream row (WriteCullSetup); the visibility raster, "Grass: Visibility Resolve" and
        // the software raster read them through the bound records.
        // This frame's setup records (CommitFrame imports them): the resolve declares its read of them.
        [[nodiscard]] RDG::BufferRef BladeSetupRef() const noexcept
        {
            return m_BladeSetupRef;
        }

        // GRASS-VIS: the last AddFrame handed out more raster-stream rows than a visibility word addresses
        // (kGrassVisibilityMaxRows): the view refuses its grass visibility buffer path this frame.
        [[nodiscard]] bool VisibilityRowsOverflow() const noexcept
        {
            return m_VisibilityRows > kGrassVisibilityMaxRows;
        }
        // The raster-stream rows the last AddFrame handed out: another raster of the same visibility buffer (the
        // virtual geometry's SW raster, VG-SW-RASTER) numbers its rows from here.
        [[nodiscard]] uint64_t VisibilityRows() const noexcept
        {
            return m_VisibilityRows;
        }

        // FPS-GRASS-RESOLVE: the first raster-stream row of every BLADE variety the last AddFrame handed rows to,
        // ascending, in [0, B) - the sections' table "Grass: Visibility Material Depth" maps a word's row to its
        // section's material depth with (VirtualGeometry::GrassVisibilitySections::BladeFirstRows).
        [[nodiscard]] std::span<const uint32_t> VisibilitySectionFirstRows() const noexcept
        {
            return m_VisibilitySectionFirstRows;
        }
        // GRASS-GPU-BASES: the setup record (GrassMeshSectionRows, in BladeSetupRef's buffer) of every tabled mesh
        // section of the last AddFrame's section list, in list order - their first rows ascend in [B, E), written
        // by GrassCull's FIRSTS (VirtualGeometry::GrassVisibilitySections::MeshSectionRecords). Empty when the
        // frame has no setup buffer.
        [[nodiscard]] std::span<const uint32_t> VisibilityMeshSectionRecords() const noexcept
        {
            return m_VisibilityMeshSectionRecords;
        }
        // GRASS-GPU-BASES: the view's mesh range [x = B, y = E) of the last AddFrame (VarietyMeshRows): the blades'
        // rows end at B; E = VisibilityRows().
        [[nodiscard]] glm::uvec2 VisibilityMeshRows() const noexcept
        {
            return m_VisibilityMeshRows;
        }

        // This frame's blade BLAS requests and resident BLASes (after AddFrame): the view's TLAS block hands them
        // to the RT scene with the landscape's.
        [[nodiscard]] const GrassBladeRayTracing& GetBladeRayTracing() const
        {
            return m_BladeRayTracing;
        }

        // THE CONTROL GATE'S QUESTION (PendingWork::GrassInstances, GRASS-SETTLE p14; GRASS-STABLE): the last
        // AddFrame drew a variety with a tile that draws short (missing, stale, approached) still to build that a
        // coming frame CAN build - a slot of its pool is free for it. A tile with no slot, or whose records pass
        // the view's fixed row budget (GrassCull drops it, the far edge), never waits: it is dropped and counted.
        // GRASS-CUT-SETTLE D3: the short tiles are built first, at a quota latched to ceil(short tiles /
        // kGrassSettleFrames) (at least kGrassTileBuildsPerFrame, VarietyGpu::TileBuildQuota), so the gate clears
        // within kGrassSettleFrames walked frames of the eye's last jump - a constant, not the content's tile
        // count - and never on a read-back. UE's automated screenshot waits for the grass builds the same way (the
        // async grass tasks must finish).
        [[nodiscard]] bool InstancesSettling() const noexcept
        {
            return m_Settling;
        }

    private:
        // GRASS-VIS-6: what the camera draws this frame. None: the full list (it is the camera's own volume, and
        // no HZB is tested); Planes: its own list, culled by its side planes; PlanesAndHzb: that list culled by
        // last frame's HZB too, with phase 2's candidates (GrassGenerate.shader Hzb.w 0 / 3 / 1).
        // GRASS-CULL-UNIFY-1: the full list is the view-independent field about the field eye, so the camera
        // always culls its own list (None, "the full list is the camera's volume", is gone with the swept volume).
        enum class CameraList : uint8_t
        {
            Planes,
            PlanesAndHzb
        };
        // The view's volumes for GrassCull.shader (the variety table's header), decided once per AddFrame: the
        // camera's side planes and the cascades' caster boxes. The tile cull sees none of them.
        struct ViewVolumes
        {
            glm::vec4  Camera[4]{};
            CameraList List = CameraList::Planes;
            // GPU-COST-21: the cascade views this frame draws (bit v: view v, MeshRenderer::CascadeCasterBoxSet)
            // and their caster boxes as GrassCull culls them, list k's six planes (the k-th set bit's) at 6k: the
            // guard box held about the view's caster box (GrassRenderer.cpp kCascadeGuardTurn).
            uint32_t  CascadeMask = 0;
            glm::vec4 CascadePlanes[kGrassCascadeLists * 6u]{};
            // GRASS-SHADOW-1: list k's cascade view (the k-th set bit of CascadeMask) - the view a variety asks
            // MeshRenderer::ShadowWindInnerOf for its ring's inner distance by its own reach.
            uint32_t CascadeViews[kGrassCascadeLists]{};
            // ...and the rule's measure that view's light camera carries (MeshRenderer::CasterWindOrigin: xyz the
            // main camera's origin, w ShadowWindDistanceOf - 0 where every instance casts its rest pose).
            glm::vec4 CascadeWind[kGrassCascadeLists]{};
            // DEFORM-GRASS-3: where the deformation field holds a press this frame (SetTrampleWindow): xy its
            // world X, Z minimum, zw its maximum (cm); min > max is none.
            glm::vec4 TrampleWindow{ 1.0f, 1.0f, -1.0f, -1.0f };
        };
        // GPU-GRASS-CULL-1: what the camera cull of a variety reads beyond its cascades' key
        // (VarietyGpu::CameraKey; compared member by member).
        struct CameraCullKey
        {
            glm::vec4  Planes[4]{};
            glm::mat4  HzbViewProjection{ 0.0f };
            glm::uvec4 Hzb{ 0u }; // the HZB's mip-0 size and mip count, w = 1 when the cull tests it
            glm::uvec2 CameraIds{ 0u };
            glm::uvec2 CameraArgs{ 0u };
            glm::uvec2 PostArgs{ 0u };
            glm::uvec2 Candidates{ 0u };
            uint32_t   CameraIdsBase = 0;
            uint32_t   InstancesBase = 0;
            uint64_t   Builds        = 0;
            glm::vec4  TrampleWindow{ 0.0f }; // DEFORM-GRASS-3: ViewVolumes::TrampleWindow

            [[nodiscard]] bool operator==( const CameraCullKey& ) const = default;
        };
        // CPU-GRASS-POOL-1, ONE BUFFER PER KIND OF DATA (UE GPUScene / FInstanceCullingManager: the instances'
        // data live in a few pooled buffers registered once a frame, and a primitive owns a range of them): a
        // variety holds a byte range of its kind's pool instead of a buffer of its own, so the frame graph
        // imports, registers and declares the kind once, not once per variety. A pooled kind is one the grass
        // passes alone read and write, by the variety table's addresses (pool + offset), so the shaders are
        // unchanged.
        static constexpr uint32_t kNoFeedbackSlot = 0xFFFFFFFFu; // VarietyGpu::FeedbackSlot: none handed out
        static constexpr uint32_t kParamsWords    = 60u; // GrassLayout.hpp GrassParamsGpu's words (asserted)
        struct PoolRange
        {
            uint64_t Offset = 0;
            uint64_t Bytes  = 0; // 0: no range held
        };
        // CPU-GRASS-POOL-7: where a pool's buffer lives. DeviceLocal: one video-memory buffer every frame shares,
        // carried over a growth by a Copy pass. Readback (UE FRHIGPUBufferReadback, one staging buffer for every
        // primitive): per frame in flight, host-cached (StorageBuffer::CreateReadback), so the host reads a
        // range FramesInFlight frames after the GPU wrote it; a growth carries nothing (Epoch moves) and the
        // address is the frame in flight's copy, taken every Commit.
        enum class PoolMemory : uint8_t
        {
            DeviceLocal,
            Readback
        };
        class BufferPool
        {
        public:
            // @p alignment: the bytes a range starts on and is rounded to (a power of two, at most 256); a pool
            // whose ranges are all one record's size at an alignment dividing it holds an array of records
            // (CPU-GRASS-POOL-7: the params pool, read as GrassParamsData[Offset / record]).
            BufferPool( const char* name, uint32_t binding, uint64_t alignment = 256u,
                        PoolMemory memory = PoolMemory::DeviceLocal ) noexcept
                 : m_Name( name ), m_Binding( binding ), m_Alignment( alignment ), m_Memory( memory )
            {
            }

            // Hands @p range @p bytes (aligned) of the pool. MEM-BUDGET2 D12: a range that already holds that
            // many keeps them (same offset, nothing parked, nothing appended); otherwise what it held is released
            // first and it takes the lowest free run that fits, else the end. The pool knows @p range as the
            // holder until Release (Repack moves its Offset): a holder lives at one address while it holds a range
            // (a VarietyGpu node, a renderer member) and is never copied over. False (@p range empty): the pool
            // would pass a storage buffer's 4 GB.
            [[nodiscard]] bool Allocate( PoolRange& range, uint64_t bytes );
            // Gives @p range's bytes back once no frame in flight reads them (SCAL-COVER: frame-fenced, see
            // m_Retired); @p range is empty at once.
            void Release( PoolRange& range );
            // MEM-BUDGET2 D12, render thread, at the frame's start before any Allocate or any read of an Offset
            // (GrassRenderer::PrepareFrame): when the last Commits found the live bytes under 3/4 of the room for
            // MaxFramesInFlight frames, every live range is packed from offset 0 in offset order (its holder's
            // Offset moves) and the next Commit remakes the pool at the live bytes, its Copy passes carrying each
            // range from its old offset. A readback pool is never packed (its frame copies are the GPU's).
            void Repack();
            // Once a frame, after every Allocate of it: the device-local buffer is (re)made when the ranges
            // handed out passed its room - to exactly the bytes they span (MEM-BUDGET2 D12) - or when Repack
            // packed them, then imported into @p graph and registered once (Ref). CPU-GRASS-POOL-3 (UE GPU
            // Scene's resize, AddCopyBufferPass): a grown pool's predecessor is copied into it by a Copy pass of
            // @p graph, so every range keeps its contents (a grown one its offset too, a packed one its new
            // offset) and Epoch moves. Epoch also counts the pools whose ranges hold nothing carried: the first,
            // and one whose copy could not run.
            [[nodiscard]] Common::BoolResultStr Commit( RDG::Builder& graph );
            // The last Commit remade the pool for a Repack (not for a growth).
            [[nodiscard]] bool Repacked() const noexcept
            {
                return m_Repacked;
            }
            [[nodiscard]] uint64_t              Address( const PoolRange& range ) const noexcept
            {
                return m_Address + range.Offset;
            }
            [[nodiscard]] uint64_t Epoch() const noexcept
            {
                return m_Epoch;
            }
            [[nodiscard]] RDG::BufferRef Ref() const noexcept
            {
                return m_Ref;
            }
            // CPU-GRASS-POOL-5: the committed buffer, for a consumer that binds the whole pool (a descriptor, or
            // a device address it adds absolute ids to); null before the first Commit made one.
            [[nodiscard]] const std::shared_ptr<ShaderResources::StorageBuffer>& Buffer() const noexcept
            {
                return m_Buffer;
            }

        private:
            const char*                                     m_Name;
            uint32_t                                        m_Binding;
            uint64_t                                        m_Alignment;
            PoolMemory                                      m_Memory;
            std::shared_ptr<ShaderResources::StorageBuffer> m_Buffer;
            uint64_t                                        m_Address = 0; // m_Buffer's, taken when it is made
            uint64_t                                        m_Room    = 0; // m_Buffer's bytes
            uint64_t                                        m_End     = 0; // the bytes the ranges span
            uint64_t                                        m_Epoch   = 0;
            // MEM-BUDGET2 D12, THE LIVE RANGES: each handed-out range with its holder (Repack moves the holder's
            // Offset), the bytes they hold, the Commits in a row that found them under 3/4 of m_Room, a Repack
            // due, and the moves a done Repack owes the next Commit (old offset, new offset, bytes).
            struct HeldRange
            {
                PoolRange* Holder = nullptr;
                PoolRange  Range;
            };
            struct RangeMove
            {
                uint64_t From  = 0;
                uint64_t To    = 0;
                uint64_t Bytes = 0;
            };
            std::vector<HeldRange>                          m_Held;
            uint64_t                                        m_LiveBytes   = 0;
            uint32_t                                        m_SlackFrames = 0;
            bool                                            m_RepackDue   = false;
            bool                                            m_PackOwed    = false; // Repack ran, Commit not yet
            bool                                            m_Repacked    = false;
            std::vector<RangeMove>                          m_Moves;
            std::vector<PoolRange>                          m_Free; // by offset, never adjacent, never at the end
            // SCAL-COVER: a released range, parked with the frame that released it. The frames in flight before
            // it may still read its bytes, so it joins m_Free only once the engine's one retire rule says no
            // frame in flight reads it (Assets::FrameRetireQueue; a free while bound would let this frame's
            // uploads overwrite what the GPU is reading).
            ::Desert::Assets::FrameRetireQueue<PoolRange> m_Retired;
            std::vector<PoolRange>                        m_Due; // ReclaimRetired's scratch
            // Moves the retired ranges no frame in flight reads any more into m_Free.
            void ReclaimRetired();
            // Gives @p range's bytes to m_Free now (merged with free neighbours; a run at the end shortens the
            // pool).
            void                                            FreeNow( const PoolRange& range );
            RDG::ExternalBuffer                             m_Import;
            RDG::BufferRef                                  m_Ref{};
            // CPU-GRASS-POOL-8 (UE FRHIResource deferred deletion): a buffer a growth replaced is parked with the
            // frame that replaced it (FrameManager::RetireAfterFrames) and dies once no frame in flight names it -
            // after this frame's graph copied from it and every graph that imported it finished (RDG checks the
            // import alive at its end), however many frames are in flight.
            RDG::ExternalBuffer                             m_PreviousImport;
        };
        struct FieldGpu
        {
            std::shared_ptr<ShaderResources::StorageBuffer> Buffer;
            uint64_t                                        Revision = 0;
            RDG::ExternalBuffer                             Import;
            RDG::BufferRef                                  Ref;
        };
        struct VarietyGpu
        {
            class Desert::Mesh*                             Mesh     = nullptr;
            // The slots one bin list gives the variety's sections this frame, and its casting ones
            // (MeshRenderer::DrawBinSlots): what AddDrawGather sizes the tables by.
            uint32_t                                        BinSlots     = 0;
            uint32_t                                        BinCastSlots = 0;
            // CPU-GRASS-POOL-5 (UE GPU Scene: one pool per kind, a primitive addresses its range): Instances is a
            // range of m_InstancesPool (rows of 64 bytes), FullIds / CameraIds / CascadeIds ranges of m_IdsPool,
            // Args / CameraArgs / PostArgs / CascadeArgs ranges of m_ArgsPool. Every list's id is ABSOLUTE - its
            // row + InstancesBase (GrassVarietyRowGpu) - and its records' firstInstance an absolute slot of the
            // ids pool, so a consumer binds the pools whole and adds only ArgsOffset (GpuInstanceRefs).
            PoolRange Instances;
            PoolRange Args;
            // The static half of the four args ranges (the records and bucket tables BuildVariety states), kept
            // so a remade args pool (Epoch: its ranges start empty) gets them anew; ArgsEpoch: the args pool's
            // Epoch they were last uploaded in (0: never - a (re)build uploads them on its first frame).
            std::vector<uint32_t> ArgsWords, CameraArgsWords, PostArgsWords, CascadeArgsWords, TraceArgsWords;
            uint64_t              ArgsEpoch = 0;
            // CPU-GRASS-POOL-8: the instances and args pools' Epochs the lists were last culled in
            // (CommitListPools, once a frame after every variety applied): a remade pool's ranges hold nothing, so
            // a new Epoch is a new generation (both pools) and a new law generation (args: a mesh level's half
            // screen size).
            uint64_t InstancesPoolEpoch = 0;
            uint64_t ArgsPoolEpoch      = 0;
            // Counts the (re)builds: a build at the same ranges is still a new pool of rows (ApplyVariety's keys).
            uint64_t                                        Builds = 0;
            // CPU-GRASS-POOL-7: Params is one record (GrassParamsGpu, kParamsWords words) of m_ParamsPool,
            // ParamsWords this frame's (ApplyVariety), uploaded into it once every variety applied
            // (CommitVarietyPools).
            PoolRange                                       Params;
            std::array<uint32_t, kParamsWords>              ParamsWords{};
            std::shared_ptr<ShaderResources::StorageBuffer> Shape; // Kind Blade: GrassBladeShapeGpu
            GrassBladeShapeGpu                              ShapeData{}; // Kind Blade: what Shape was written with
            // GRASS-VIS-MESH-1, Kind Mesh: per section (the variety's Sections order) its raster-stream rows
            // (GrassMeshVisibilityGpu); null: the section draws through the prepass pair this frame.
            std::vector<std::shared_ptr<ShaderResources::StorageBuffer>> MeshVisibility;
            // FPS-GRASS-PLAN: what PrepareVariety (on the plan task) leaves for CommitVarietyObjects (render
            // thread): a (re)build's new Shape (made there; kept true across a refused frame), and per section the
            // rows its MeshVisibility table is written with and whether it is tabled this frame.
            bool                                            ShapeRemade = false;
            std::vector<GrassMeshVisibilityGpu>             MeshVisibilityRows;
            std::vector<uint8_t>                            MeshVisibilityTabled;
            // Per section: its untabled log line was said (PrepareVariety; cleared when it is tabled again).
            std::vector<uint8_t>                            MeshUntabledSaid;
            uint32_t                                        Buckets     = 1;
            // The first bucket below kMinScreenRadiusForDepthPrepass through this frame's lens (MeshRenderer::
            // GpuInstancedRenderData::PrepassBuckets); Buckets: every bucket is prepassed.
            uint32_t              PrepassBuckets = 1;
            // GRASS-STABLE, THE GPU'S STATS (GrassCull FinalizeFull): per frame in flight, each bucket's count,
            // the drawn counts and the records dropped past RowBudget, read back FramesInFlight frames later for
            // the profiler and the log - nothing is sized or gated by them. CPU-GRASS-POOL-7: Feedback is a range
            // of m_FeedbackPool (one readback buffer for every variety), and StatsMark the mark GrassCull's
            // FinalizeFull stamps into it (the variety table's StatsMark): unique to this range's hand-out, so a
            // copy the range's previous holder wrote, or one a remade pool never had written, is told apart from
            // this variety's own counts.
            PoolRange                                       Feedback;
            uint32_t                                        StatsMark = 0;
            // GRASS-STABLE: the tiles the last walk (UpdateTiles) dropped for want of a free slot - counted, never
            // waited for (InstancesSettling).
            uint32_t TilesDropped = 0;
            // GRASS-VIS-7: the drawn counts this frame's Feedback copy held (GrassCull FinalizeFull, FramesInFlight frames
            // ago): the full list's, the camera's phase 1's, phase 2's appended; none before its first write.
            std::optional<glm::uvec3>                       Drawn;
            // GPU-COST-21: the same copy's drawn count of each cascade view's list (0: the view had none).
            std::array<uint32_t, kGrassCascadeLists>        DrawnCascades{};
            // FPS-GRASS-VIS: the camera's phase-1 triangles of the same copy (its per-bucket drawn instances x the
            // bucket's triangles, GrassRenderer.cpp BucketTriangles); 0 before its first write.
            uint64_t                                        DrawnCameraTriangles = 0u;
            GpuInstanceRefs                                 Refs;
            // GRASS-VIS, the camera's list (List not None: CameraIds / CameraArgs sized like FullIds / Args;
            // PlanesAndHzb: PostArgs too; otherwise a one-word stand-in the passes bind and never touch):
            // CameraIds / CameraArgs the instances inside the camera's planes that last frame's HZB does not hide
            // plus phase 2's, PostArgs phase 2's draw records. The hidden ones' candidates are the view's
            // (MEM-BUDGET4 D2, m_ViewCandidates): the variety's share is its rows' (SetupFirst, RowBudget), so it
            // holds no range of the candidates pool and a remade variety hands nothing out.
            CameraList                                      List = CameraList::Planes;
            PoolRange                                       CameraIds;  // of m_IdsPool
            PoolRange                                       CameraArgs; // of m_ArgsPool
            PoolRange                                       PostArgs;   // of m_ArgsPool
            GpuInstanceRefs     CameraRefs; // phase 1's draws
            GpuInstanceRefs                                 PostRefs;   // phase 2's: CameraIds through PostArgs
            // GRASS-CULL-HIER-1, THE CAMERA CULL'S CHUNKS (Common/GrassVarietyRows.glslh GrassVarietyRow::Chunks):
            // the tile cull's runs of Instances - one subgroup's slots of one bucket, one tile cluster's - with
            // their roots' box, each culled whole by one subgroup of GrassCull's camera cull, whose lanes then
            // cull its instances; room for ChunkRoom chunks (one per slot of Instances). CPU-GRASS-POOL-7: a range
            // of m_ChunksPool; ChunkInit the words a fresh pool's range starts with (header and empty chunks),
            // uploaded by CommitVarietyPools and emptied; ChunksEpoch the chunks pool's Epoch they were uploaded
            // in (0: pending) - a remade pool lost them, so the tile pool is made anew.
            PoolRange                                       Chunks;
            std::vector<uint32_t>                           ChunkInit;
            uint64_t                                        ChunksEpoch = 0;
            uint32_t                                        ChunkRoom = 0;
            // GRASS-CULL-COST-3, THE LAW'S SLOTS (Common/GrassVarietyRows.glslh THE ROWS; UE GPU Scene: an
            // instance's data is written once when it changes, the views only cull it): Instances holds the row
            // the view law made of each record before its chunk's cut, written once per law generation by
            // GrassCull's LawChunk and read by id by every frame's culls and draws (FPS-ARCH-GRASSROWS).
            // GRASS-STABLE (UE Nanite MaxVisibleClusters): RowBudget rows, the variety's FIXED share of the view's
            // row budget (VarietyPlan::RowBudget), a sub-range of the view's one range (m_ViewRows, RowBase) that
            // moves only when the Foliage tier or the plan's set of varieties changes; a record's row is its
            // tile's TileRowBase plus its rank in the tile, and a tile past it is not drawn (the far edge). A
            // remade instances pool is a new law generation (CommitListPools).
            uint32_t RowBudget = 0;
            // GRASS-MEM (UE GPU Scene / Nanite: instance data is one record an instance, in a buffer made once per
            // view): the variety's first record of the view's setup records (m_BladeSetup) - its first row of the
            // view's rows (VarietyPlan::RowBase), so law row i's record is SetupFirst + i and the records are
            // ViewRowBudget of them, never the raster-stream rows (a mesh section owns RowBudget x its rows per
            // instance of those).
            uint32_t SetupFirst = 0;
            // What the view law reads this frame (LawKey: the params with the field eye, the pool's identity, Args,
            // Instances and its room, the field's revision) and what the chunks were last lawed from (LawedKey);
            // LawGeneration counts its changes - a chunk whose law word carries another generation is lawed anew. A
            // turn, a still camera or a tile built keeps it.
            std::vector<uint32_t> LawKey;
            std::vector<uint32_t> LawedKey;
            uint64_t              LawGeneration = 0;
            // LOD-DITHER-GRASS-SIDE: the law's two LOD eyes this frame (GrassVarietyRowGpu::LodEyes, in LawKey):
            // the view's temporal LOD samples snapped to the field eye's grid, [0] older, [1] newer.
            glm::vec4 LodEyes[2]{ glm::vec4( 0.0f ), glm::vec4( 0.0f ) };
            // GRASS-CULL-HIER-1: what the cascades' lists were last culled from (GrassRenderer::WriteVarietyTable:
            // the guarded caster boxes, the wind origin, the row's buffers and rings, Generation) and whether a
            // frame culled them from it; from the next frame the lists hold (kGrassRowCascadesHeld) until it changes.
            std::vector<uint32_t> CascadeKey;
            bool                  CascadesCulled = false;
            // GPU-GRASS-CULL-1: what the camera's lists were last culled from (WriteVarietyTable: the camera's
            // side planes, the HZB they were tested against, the camera's buffers) and whether a frame culled them
            // from it; a frame whose cascades hold and whose key is unchanged holds the camera's phase-1 list and
            // its candidates too (kGrassRowCameraHeld) - phase 2 still retests the candidates against this frame's
            // HZB.
            CameraCullKey CameraKey{};
            bool          CameraCulled = false;
            // GRASS-CULL-2: what the camera cull reads of the params, through the variety table (GrassRenderer.cpp
            // GrassVarietyRowGpu): x = the bounds radius, y = the bounds centre height (local), z = the cull pad (cm),
            // and the bucket table's first word in Args.
            glm::vec4                                       CullBounds{ 0.0f };
            uint32_t                                        TableWord = 0;
            // GPU-COST-21, THE CASCADES' LISTS (UE: each shadow view culls its instances by its own volume): per
            // cascade view of CascadeMask (list k the k-th set bit) the instances inside that cascade's caster
            // box, CascadeIds list k at k x RowBudget, CascadeArgs per list (CascadeArgWords words) one copy of
            // Args' layout, its bucket firsts moved by k x RowBudget (GrassCull's), then the list's REST TWIN (GRASS-SHADOW-1): a
            // copy of the records and one rest count per bucket. A bucket's movers (the ring [inner, wind
            // distance) of the list's cascade, MeshRenderer::ShadowWindInnerOf) fill it from its first slot and
            // are what Args' records draw; its rest-pose casters fill it from its last slot and are what the
            // twin's records draw, CascadeRestShift bytes after the record they twin. No live view: one-word
            // stand-ins the passes bind.
            uint32_t                                        CascadeMask      = 0;
            uint32_t                                        CascadeArgWords  = 0;
            uint32_t                                        CascadeRestShift = 0;
            // GRASS-CULL-UNIFY-1: this frame's movers' ring of list k (x = MeshRenderer::ShadowWindInnerOf by
            // Reach, y = the wind distance, 0: no mover), the variety table's CascadeRings for GrassCull's
            // CascadeCull.
            std::array<glm::vec2, kGrassCascadeLists>       CascadeRings{};
            PoolRange                                       CascadeIds;  // of m_IdsPool
            PoolRange                                       CascadeArgs; // of m_ArgsPool
            GpuInstanceRefs                                 CascadeRefs;
            RDG::BufferRef                                  FieldRef;
            // GRASS-VIEW-LAW-1: the field's buffer this frame (the variety table's Field address) and the full list
            // (GrassCull.shader CullInstance: the records the views keep, in Args' buckets; Refs.Ids).
            std::shared_ptr<ShaderResources::StorageBuffer> FieldBuffer;
            PoolRange                                       FullIds;   // of m_IdsPool
            // GRASS-MEM, THE TRACED LIST (UE RayTracingInstanceCulling: the TLAS takes the instances inside the
            // ray-tracing cull radius, sized by the ones that pass): the full list's records within TraceSphere,
            // appended by the same cull into TraceIds through TraceArgs (Args' layout: its own counts, firsts and
            // capacities - GrassCull's FIRSTS, the prefix cut at TraceRows) and held with the full list.
            // TraceRows: the variety's share of the view's traced rows (AssignRowBudgets) - the TLAS rows
            // its levels share; TraceSphere: xyz the field eye that culled it, w the radius whose disc holds at
            // most TraceRows records (TraceRadius).
            PoolRange             TraceIds;  // of m_IdsPool
            PoolRange             TraceArgs; // of m_ArgsPool
            GpuInstanceRefs       TraceRefs;
            uint32_t              TraceRows = 0;
            // GRASS-GPU-BASES: the traced rows TraceIds was sized for (the lists' rebuild key).
            uint32_t              TraceListRows = 0;
            glm::vec4             TraceSphere{ 0.0f };
            uint32_t                                        Index = 0; // stable section key base
            // GRASS-TILE-1, THE TILE CACHE (UE LandscapeGrass.cpp: a component's grass is built once by
            // FAsyncGrassBuilder into its HISM and kept while the component is within the cull distance, the
            // builds budgeted by grass.MaxCreatePerFrame): the variety's world tiles within the cull radius of
            // the eye, each built once into a slot of the pool (GrassGenerate.shader Count / Allocate / Write)
            // and freed when it leaves the radius; the tile cull (GrassGenerate.shader Cull) is the per-view
            // rest. A tile is built for the nearest the eye stood (BuiltNear, less a hysteresis:
            // GrassTileBuiltFor): its fade draws past that view's share are not kept, so it is rebuilt when the
            // eye comes nearer, or recedes far enough to hold too many (UpdateTiles). Stale: built under another
            // lens or Foliage quality's thinning; it keeps drawing until rebuilt. GRASS-REACH-SLOTS, THE TILES
            // HAVE LEVELS (GrassTileLevels.hpp; Ghost of Tsushima's grass tiles, a geometry clipmap's rings): a
            // level-L tile covers 2^L x 2^L level-0 tiles of kGrassTileCells^2 cells in one slot, and is built
            // where the field keeps at most 4^-L of the cells. The residents are the leaves of a quadtree about
            // the eye and never overlap (UpdateTiles' walk), so the slots grow with the logarithm of the reach
            // (GrassTileLevelSlots), not with its square. CPU-GRASS-POOL-2, THE RESIDENT TILES ARE RING GRIDS (UE:
            // a component is found by its section coordinates, not searched for): a level-L tile (x, z) - in tiles
            // of its level - lives in cell (x mod TileRingSides[L], z mod TileRingSides[L]) of TileRings[L], which
            // holds its coordinates (the ring's index is the tile's level). A level's residents lie within
            // GrassTileLevelSpan tiles of the eye's, so its ring never holds two of them in one cell; the rings
            // are sized with the pool (fresh) and grow, their residents placed again, when the walk's inputs widen
            // a level's span. Seen: this walk reached the tile (kept it, rebuilds it or splits it); a resident it
            // did not reach lies in the band past the radius, or under a tile the walk merges it into.
            struct ResidentTile
            {
                int32_t  X = 0, Z = 0;
                uint32_t Slot      = 0;
                float    BuiltNear = 0.0f;
                bool     Held      = false;
                bool     Stale     = false;
                bool     Seen      = false;
            };
            std::array<std::vector<ResidentTile>, kGrassTileMaxLevel + 1u> TileRings;
            std::array<uint32_t, kGrassTileMaxLevel + 1u>                  TileRingSides{};
            std::vector<uint32_t>     FreeSlots;
            uint32_t                                   TileSlots = 0;
            uint32_t                                   TilePages = 0;
            float                                      TileSide  = 0.0f; // cm
            // What the build reads (PlacementKey: the placement's params, the cell, the field's revision; a change
            // empties the pool) and the share law's inputs (ThinKey: Start/EndCullDistance through the lens, the
            // screen-width floor; a change marks every tile stale).
            std::vector<uint32_t> PlacementKey;
            std::vector<uint32_t> ThinKey;
            // The pool's identity (TileFeedback's mark); PoolFresh: this frame initialises it
            // (kGrassTileModeInit).
            uint32_t                                        PoolGeneration = 0;
            bool                                            PoolFresh      = false;
            // CPU-GRASS-POOL-2: this frame's run of the shared tile table (GrassRenderer::m_TileTable: its header
            // entry; a frame without tile passes has none) and the variety's words of the shared tile feedback
            // (GrassRenderer::m_TileFeedback; kNoFeedbackSlot until EnsureTileFeedback hands one, never given
            // back).
            uint32_t TileTableBase = 0;
            uint32_t FeedbackSlot  = kNoFeedbackSlot;
            // GRASS-TILE-3: THE POOL IS VIDEO MEMORY (UE: the grass HISM's instance buffers are GPU resources, the
            // host only uploads). The records (TileSegments, below) and the free pages and tile headers (TileWords) are
            // written and read by the GPU alone, so they are device-local storage buffers (GRASS-VIEW-LAW-1:
            // StorageBuffer::CreateDeviceLocal, Persistence::DeviceOnly; until then graph buffers kept by
            // Builder::Extract, which have no device address) - not persistent StorageBuffers, which are
            // host-visible (MakeMappedBufferCopy: CPU_TO_GPU): ~1 GB of those filled the device-local host-visible
            // heap (256 MB without resizable BAR) and the driver placed the rest - the pool and the camera list's
            // Instances and ids made after it - in system memory, read over PCIe by the tile cull, the camera cull
            // and every grass draw. Instances, CameraIds, Candidates and CascadeIds are device-local for the same
            // reason. UpdateTiles makes the pool for a new PoolGeneration; TilePoolMade: a frame's graph has run
            // its Init pass on it (AddFrame); false until then, and a new pool is made by the next frame's.
            bool                                            TilePoolMade = false;
            // CPU-GRASS-POOL-3: TileWords is a range of m_TileWordsPool (GrassGeneratePush Base.z its first word),
            // carried with its contents when the pool grows.
            // CPU-GRASS-POOL-7: TilePool (the segment table) is a range of m_SegmentTablesPool, written from
            // TileSegments' addresses by CommitVarietyPools when TilePoolEpoch is not the pool's Epoch (0: a
            // segment was taken since the last upload).
            PoolRange TilePool;
            uint64_t  TilePoolEpoch = 0;
            PoolRange TileWords;
            // GRASS-VRAM-BUDGET-1, THE POOL'S SEGMENTS (Common/GrassVarietyRows.glslh; UE: a pooled buffer grows by
            // pages inside its pool's budget, never by a second full copy): the records live in TileSegments, device-
            // local buffers of kGrassTileSegmentPages pages appended as the pool grows; TilePool is their segment
            // table (persistent: per segment its address, written when the segment is taken). CPU-GRASS-POOL-2:
            // the segments are the renderer's (GrassRenderer::m_TileSegments, shared by every variety, imported
            // once a frame); TileSegments holds the indices of this pool's, in its pages' order. TileRoom: the
            // pages the free-page stack in TileWords has room for - every slot's tile at its most pages - and so the
            // most the pool grows to; TileGrowFrom: the first page this frame's growth adds (TilePages: none), which
            // the Free pass pushes on the stack. TilePoolCapped: the pool was held at the tile pools' ceiling
            // (TilePoolCap; logged once).
            std::vector<uint32_t>                                        TileSegments;
            uint32_t                                                     TileRoom       = 0;
            uint32_t                                                     TileGrowFrom   = 0;
            bool                                                         TilePoolCapped = false;
            // This frame's tile table (GrassGenerate.shader Tiles): the header, then TileFrees slots to free,
            // TileBuilds tiles to build, TileCulls tiles the tile cull walks (nearest first, GRASS-TILE-2).
            std::vector<glm::uvec4> TileEntries;
            uint32_t                TileFrees  = 0;
            uint32_t                TileBuilds = 0;
            uint32_t                TileCulls  = 0;
            // GRASS-CUT-SETTLE D3, THE LATCHED BUILD QUOTA (UpdateTiles): 0 while no tile draws short; otherwise
            // the most ceil(short tiles / kGrassSettleFrames) any walk since the last frame with none asked for.
            // It grows on a jump of the eye and holds until no short tile is left, so a frame builds
            // max(kGrassTileBuildsPerFrame, TileBuildQuota) tiles and the short ones are gone within
            // kGrassSettleFrames frames of the last jump (an unlatched ceil(short / kGrassSettleFrames) would
            // shrink with them and bound the settle by a logarithm of the content).
            uint32_t TileBuildQuota = 0;
            // Counts the frames whose tiles changed (built, freed): the tile cull's input (FrameKey).
            uint32_t TileVersion = 0;
            // TURN-CPU-SETUP-1, THE WALK IS KEPT WHILE ITS INPUTS ARE (UE FScene: what does not change between
            // frames is held, not rebuilt each frame): the inputs of the last walk of the tiles around the eye
            // (the eye on the ground, the cell, the cull radius, the stray, the thinning's three words:
            // TileWalkKey) and the pool bound they give (TileBound). A frame with the same inputs, after a walk
            // that neither freed nor built a tile in the same pool (TileWalkSettled - a camera that only turns),
            // walks to the same table: UpdateTiles keeps TileEntries, TileCulls and the tiles still waiting for a
            // slot (TilePending) instead of walking the levels' tiles about the eye again.
            std::array<uint32_t, 8> TileWalkKey{};
            uint32_t                TileBound       = 0;
            bool                    TileBoundKnown  = false;
            bool                    TileWalkSettled = false;
            bool                    TilePending     = false;
            // GrassGenerate's tile cull's inputs this frame (FrameKey: the params, the tiles' version, the
            // capacity, the buffers, the field's revision) and the ones Instances / Args were last culled from
            // (GenerateKey). Equal inputs keep equal instances, so a frame with the same ones dispatches nothing -
            // turning the camera changes the planes and re-culls, it builds no tile. GRASS-VIEW-LAW-1: a new
            // generation re-culls the cascades and the full list (WriteVarietyTable's CascadeKey).
            std::vector<uint32_t> FrameKey;
            std::vector<uint32_t> GenerateKey;
            // Counts the GenerateKey changes: the identity of what the field holds, which a cached cascade's static
            // layer is keyed by (MeshRenderer::GpuInstancedRenderData::Still). CSM-SCROLL-3: it holds whatever the
            // view - FrameKey carries no view volume (GRASS-CULL-UNIFY-1: the camera's planes and the cascades' boxes
            // are GrassCull's, per frame), and the field eye moves only from tile to tile - so a turn or a step
            // inside a tile keeps it and the cache scrolls.
            uint64_t Generation = 0;
            // The farthest an instance's geometry reaches from its origin, world cm: its bounding sphere's centre
            // height plus radius at the placement's largest scale, and the wind's sway (StillInstances::Reach).
            float Reach = 0.0f;
            // GRASS-VIS: this frame's first raster-stream row (GrassBladeShapeGpu::Visibility.x), Blade only.
            uint32_t VisibilityRow = 0;
            // Blade only: what each cascade picks this variety's shadow LOD and density by (GPU-COST-20).
            GpuInstanceBladeShadowLod ShadowLod{};
        };

        // RENDER-PARALLEL-SETUP: a variety's frame in three steps. PrepareVariety - serial, in variety order: the
        // VarietyGpu entry, the read-back counts, rebuilt buffers, the visibility rows - fills @p plan's inputs.
        // PlanVariety - pure (const), on a TaskGroup task: the params and the tile build's inputs into the plan,
        // and its own entry's shadow LOD and cascade rings. ApplyVariety - serial, in variety order: the params'
        // upload, UpdateTiles (the pool budget spans varieties) and the frame's keys; false: not drawn this frame.
        struct VarietyPlan; // GrassRendererDetail.hpp
        [[nodiscard]] VarietyGpu* PrepareVariety( const GrassVarietyDraw& variety, class Desert::Mesh& mesh,
                                                  const ViewFrame& frame, const ViewVolumes& volumes,
                                                  const MeshRenderer& meshes, uint64_t fieldRevision,
                                                  VarietyPlan& plan );
        void               PlanVariety( VarietyPlan& plan ) const;
        [[nodiscard]] bool ApplyVariety( VarietyPlan& plan );
        // FPS-GRASS-PLAN, render thread. The mesh a variety draws (a blade's strip, made on first use), null when
        // it is not drawable this frame (not resident, no indices, no sections).
        [[nodiscard]] class Desert::Mesh* DrawableMesh( const GrassVarietyDraw& variety );
        // True when @p keys (the frame's planned keys) already holds @p variety's key - a content fault, said once
        // per key; the repeat is dropped. Otherwise the key is added to @p keys.
        [[nodiscard]] static bool RepeatedKey( std::unordered_set<uint64_t>& keys, const GrassVarietyDraw& variety );
        // The stats the GPU wrote into @p plan's entry's feedback range FramesInFlight frames ago, into the plan
        // (PrepareVariety reads them there) - a StorageBuffer read, so never on the plan task.
        void ReadVarietyFeedback( VarietyPlan& plan ) const;
        // GRASS-STABLE: every plan's RowBudget, its share of the view's row budget (ViewRowBudget x its
        // VarietyRowWeight over the plans'), and its RowBase in m_ViewRows, handed out here once per Foliage
        // tier, with the view's candidates (m_ViewCandidates) when @p list tests the HZB. Render thread,
        // PrepareFrame, before any PrepareVariety.
        void AssignRowBudgets( std::vector<VarietyPlan>& plans, CameraList list );
        // MEM-BUDGET4 D2: @p gpu's share of the view's candidates (m_ViewCandidates) - RowBudget records from its
        // first row (SetupFirst), as its Instances are of m_ViewRows; the view's stand-in while it holds no
        // candidate rows (no HZB tested at this tier: the passes bind it and never touch it); empty while the
        // view holds no range at all.
        [[nodiscard]] PoolRange ViewCandidatesOf( const VarietyGpu& gpu ) const noexcept;
        // The GPU objects PrepareVariety decided on: a (re)build's blade shape buffer and its data, a mesh
        // variety's section visibility tables. False: the variety is not drawn this frame.
        [[nodiscard]] bool CommitVarietyObjects( const VarietyPlan& plan );
        // ApplyVariety and what follows it for one variety of @p field: the refs, the frame lists, the keys, the
        // tile lists, the texture demand and the variety's FrameSubmit.
        void ApplyPlanned( VarietyPlan& plan, const FieldGpu& fieldGpu, const GrassFieldDraw& field,
                           const ViewFrame& frame );
        // The plan PrepareFrame fills, PlanFrame completes and CommitFrame consumes (GrassRenderer.cpp); made by
        // the first PrepareFrame, kept across frames so a frame allocates nothing once grown.
        struct GrassFramePlan;
        std::unique_ptr<GrassFramePlan> m_Plan;
        // The world's SnowDepth (PrepareFrame reads it: the scene renderer is not a task's to touch).
        float m_FrameSnowDepth = 0.0f;
        // GRASS-TILE-1: @p gpu's tiles for this frame's eye - the pool (re)made when the placement or the pool's
        // room asks for it, tiles past the radius freed, the tiles that draw short (missing / stale / approached)
        // built first and nearest first, then the rest, at most max(kGrassTileBuildsPerFrame, the latched
        // VarietyGpu::TileBuildQuota): every short tile is built within kGrassSettleFrames frames of the eye's
        // last jump - and its tile table (VarietyGpu::TileEntries). @p placement / @p thin: the
        // build's inputs (VarietyGpu::PlacementKey / ThinKey); @p cell the grid cell, @p radius the cull radius,
        // @p stray how far an instance lies from its cell (cm). False when a buffer was not made.
        // GRASS-VRAM-BUDGET-1: the bytes every variety's tile pool segments hold but @p except's, and the tile
        // pools' ceiling (MEM-BUDGET2 D10): the Foliage tier's records (TilePoolCeilingRecords) in bytes, never
        // the video memory's live grant (GRASS-TAA-ZERO D9: a grant that moved between plays moved the pools, and
        // with them the picture) - the same before, during and after a load, and from one play to the next.
        [[nodiscard]] uint64_t TilePoolBytes( const VarietyGpu* except ) const;
        [[nodiscard]] uint64_t TilePoolCap() const;
        // Render thread, PrepareFrame: the tile pools' declaration to the video memory - minimum and desired both
        // the tier's ceiling (TilePoolCap: the pools hold it, the grant does not shrink it), held every segment
        // with a buffer (a parked one included) - re-declared when one of them moved.
        void DeclareTilePoolBudget();
        [[nodiscard]] bool UpdateTiles( VarietyGpu& gpu, std::vector<uint32_t> placement,
                                        std::vector<uint32_t> thin, glm::vec2 eye, float cell, float radius,
                                        float stray );
        // GRASS-CULL-2: this frame's variety table (GrassLayout.hpp GrassVarietyRowGpu): m_FrameCull's rows,
        // written into m_Table and imported into @p graph (m_TableRef).
        // Refused when a variety's buffer has no device address.
        // @p occlusion: the HZB the camera cull tests this frame (it keys the camera's held lists).
        [[nodiscard]] Common::BoolResultStr WriteVarietyTable( RDG::Builder& graph, const ViewVolumes& volumes,
                                                               const GrassOcclusion& occlusion );
        // The one binding block of a pass over the table, GrassCull's: @p hzb the texture it tests and @p dispatch
        // its access to this frame's dispatch buffer (m_FrameDispatch), @p tiles to its tiles' list (m_FrameTiles).
        void BindCull( RDG::PassBuilder& pass, RDG::TextureRef hzb, RDG::Access dispatch, RDG::Access tiles,
                       RDG::Access setup );
        // The blade strip of @p segments segments: one submesh per level, each halving the last down to one.
        [[nodiscard]] class Desert::Mesh* BladeStrip( uint32_t segments );

        std::vector<std::reference_wrapper<const GrassFieldDraw>>         m_Queue;
        GrassQuality                                                      m_Quality;
        bool                                                              m_CullAsync = true;
        glm::vec4 m_TrampleWindow{ 1.0f, 1.0f, -1.0f, -1.0f }; // SetTrampleWindow (NoTrampleWindow)
        std::unordered_map<uint64_t, FieldGpu>                            m_Fields;
        std::unordered_map<uint64_t, VarietyGpu>                          m_Varieties;
        std::unordered_map<uint32_t, std::shared_ptr<class Desert::Mesh>> m_BladeStrips;
        // CPU-GRASS-POOL-2, THE TILE POOLS' SEGMENTS (UE: one pooled allocator hands every HISM its pages): every
        // variety's segments (VarietyGpu::TileSegments, indices here). A pool made anew parks its segments
        // (m_RetiredTileSegments) until no frame in flight reads them, then they join m_FreeTileSegments, which
        // growing pools take first; what is still free once
        // the frame's tiles are updated is released (TrimTileSegments), so a free segment holds no video memory
        // past its frame. The held ones are imported and registered once a frame (Ref).
        struct TileSegment
        {
            std::shared_ptr<ShaderResources::StorageBuffer> Buffer; // null: the index is free and empty
            uint64_t                                        Address = 0;
            bool                                            Held    = false;
            RDG::ExternalBuffer                             Import;
            RDG::BufferRef                                  Ref{};
        };
        std::vector<TileSegment> m_TileSegments;
        std::vector<uint32_t>    m_FreeTileSegments;
        // SCAL-COVER: a released segment's index, parked with the frame that released it (the engine's one
        // retire rule, Assets::FrameRetireQueue): the frames in flight before it still read its buffer through
        // their segment tables, so it joins m_FreeTileSegments - where a pool may take it and TrimTileSegments
        // may drop its buffer - only once none of them can (ReclaimTileSegments).
        ::Desert::Assets::FrameRetireQueue<uint32_t> m_RetiredTileSegments;
        std::vector<uint32_t>                        m_DueTileSegments; // ReclaimTileSegments' scratch
        // Takes a segment for a pool (a free one first, else a new one); false (logged) when none could be made.
        [[nodiscard]] bool TakeTileSegment( uint32_t& index );
        // Parks @p gpu's segments in m_RetiredTileSegments; @p gpu holds none at once.
        void               ReleaseTileSegments( VarietyGpu& gpu );
        // Moves the parked segments no frame in flight reads any more into m_FreeTileSegments.
        void               ReclaimTileSegments();
        void               TrimTileSegments();
        // The held segments into @p graph, once a frame (TileSegment::Ref); false (logged): no tile pass may run.
        [[nodiscard]] bool ImportTileSegments( RDG::Builder& graph );
        // @p pass reads or writes every held segment (@p access): declared once, not once per variety.
        void DeclareTileSegments( RDG::PassBuilder& pass, RDG::Access access ) const;
        // CPU-GRASS-POOL-2, THE TILE TABLE AND FEEDBACK ARE SHARED (UE FInstanceCullingContext: one upload, each
        // primitive at its base): this frame's tile table - every tile-building variety's run of TileEntries,
        // gathered in m_TileTableImage and written and imported once (per frame in flight) - and the tile
        // feedback, kGrassTileFeedbackWords per variety at its FeedbackSlot (per frame in flight, read back).
        std::shared_ptr<ShaderResources::StorageBuffer> m_TileTable;
        uint32_t                                        m_TileTableRoom = 0; // entries
        std::vector<glm::uvec4>                         m_TileTableImage;
        RDG::ExternalBuffer                             m_TileTableImport;
        RDG::BufferRef                                  m_TileTableRef{};
        std::shared_ptr<ShaderResources::StorageBuffer> m_TileFeedback;
        uint32_t                                        m_TileFeedbackRoom  = 0; // slots
        uint32_t                                        m_TileFeedbackSlots = 0; // handed out
        RDG::ExternalBuffer                             m_TileFeedbackImport;
        RDG::BufferRef                                  m_TileFeedbackRef{};
        // Hands @p gpu its feedback slot and grows m_TileFeedback to every slot handed out; a remade buffer lost
        // the frames in flight's reports, so every variety's pool is made anew. False (logged): not made.
        [[nodiscard]] bool EnsureTileFeedback( VarietyGpu& gpu );
        // Writes m_TileTableImage into m_TileTable and imports the table, the feedback and the segments once;
        // false (logged): this frame's tile passes do not run.
        void CommitTileTable( RDG::Builder& graph );
        // CPU-GRASS-POOL-3: on a frame with tile passes, after every variety's UpdateTiles, commits the shared
        // words pool (BufferPool::Commit: a grown pool's words copied over). Words not carried (a first pool, a
        // refused copy) leave only the pools Init writes this frame: every other variety's is made anew.
        void CommitTileWords( RDG::Builder& graph );
        // UpdateTiles' scratch, kept across frames (no allocation once grown). The walk's stack (TileNode; Owner:
        // the change that splits a resident above the tile, kNoTileChange: none) and its changes
        // (GRASS-REACH-SLOTS: each one frees and builds whole on one frame or waits) - a split (a resident freed,
        // the leaves under it built), a merge (a leaf built, the residents under it freed), a new leaf, a rebuild
        // in place. Their builds (TileChangeBuilds, a change's run in one piece: the walk is depth first) and
        // frees (TileChangeFree, sorted by change; the tile's coordinates say it is still the resident the walk
        // found), the new leaves a merge can free into (TileLeafKey, sorted), the table's builds and the tiles
        // culled.
        struct TileNode
        {
            int32_t  X = 0, Z = 0; // in tiles of its level
            uint32_t Level = 0;
            int32_t  Owner = -1;
        };
        struct TileChange
        {
            float    Nearest    = 0.0f; // its nearest tile's (the changes run nearest first)
            uint32_t FirstBuild = 0, Builds = 0;
            uint32_t FirstFree = 0, Frees = 0;
            // It mends a tile that draws short of what the view keeps (missing, stale, approached, the wrong
            // level): run before the rest.
            bool Short = false;
        };
        struct TileChangeBuild
        {
            int32_t  X = 0, Z = 0;
            uint32_t Level   = 0;
            float    Nearest = 0.0f;
        };
        struct TileChangeFree
        {
            uint32_t                  Change = 0;
            VarietyGpu::ResidentTile* Tile   = nullptr;
            int32_t                   X = 0, Z = 0;
        };
        struct TileLeafKey
        {
            uint32_t Level = 0;
            int32_t  X = 0, Z = 0;
            uint32_t Change = 0;
        };
        std::vector<TileNode>                   m_TileNodes;
        std::vector<TileChange>                 m_TileChanges;
        std::vector<TileChangeBuild>            m_TileChangeBuilds;
        std::vector<TileChangeFree>             m_TileChangeFrees;
        std::vector<TileLeafKey>                m_TileLeafKeys;
        std::vector<glm::uvec4>                 m_TileBuildScratch;
        std::vector<std::pair<float, uint32_t>> m_TileCullScratch;
        std::vector<VarietyGpu*>         m_Frame; // this frame's, in dispatch order
        // GRASS-VIS-24: this frame's whose camera list is culled (an HZB-tested frame: every one with a list; by
        // the planes alone: those that generate)
        std::vector<VarietyGpu*>         m_FrameCull;
        // GRASS-TILE-1: this frame's whose pool is initialised or whose tiles are freed (the Free pass), and whose
        // tiles are built (Count / Allocate / Write).
        std::vector<VarietyGpu*>         m_FrameTileFree;
        std::vector<VarietyGpu*>         m_FrameTileBuild;
        // MEM-BUDGET2 D10: every variety's tile pools as one client of the video memory (GpuMemoryBudget), and
        // what it declared last (minimum, desired, held). It reports the pools' need; its grant never caps them
        // (GRASS-TAA-ZERO D9: minimum = desired = the Foliage tier's ceiling, TilePoolCap).
        GpuMemoryBudget::Client          m_TilePoolBudget{ "Grass tile pools", 1.0f };
        std::array<uint64_t, 3>          m_TilePoolDeclared{};
        // CPU-GRASS-VARIETY-1: every variety's TileSegments summed, kept where the segments are taken and given
        // back (TakeTileSegment / ReleaseTileSegments only), so TilePoolBytes is O(1), not a walk
        // of m_Varieties per variety (O(V^2) a frame). m_Varieties is never erased, so no variety leaves the sum.
        uint64_t                         m_TileSegmentCount = 0u;
        bool m_Settling = false; // InstancesSettling, decided by the last AddFrame's tiles
        // GRASS-STABLE, THE VIEW'S ROWS: one range of the instances pool, ViewRowBudget rows (m_ViewRowsHeld, 0
        // while none is held), handed out once per (view, Foliage tier) by AssignRowBudgets; every variety's
        // Instances is a sub-range of it. m_ViewRowsHanded: this frame handed it out - the one frame the instances
        // pool may grow (CommitListPools says any other).
        PoolRange m_ViewRows;
        uint32_t  m_ViewRowsHeld   = 0u;
        // MEM-BUDGET4 D2 (UE Nanite MaxCandidateClusters: one candidate buffer a view, never one per list): the
        // camera list's candidates (kCandidateBytes a row: a hidden instance's sphere, row and bucket), one range
        // of m_CandidatesPool, a record per row of m_ViewRows (m_ViewCandidateRows) from the first frame the view
        // tests the HZB until its Foliage tier changes (AssignRowBudgets); a view that has not tested it at this
        // tier holds a 16-byte stand-in (m_ViewCandidateRows 0). Given back on a new tier or with the view's
        // renderer. A variety's candidates are its rows' share of it (ViewCandidatesOf), so a remade variety
        // never grows the pool. m_ViewCandidatesHanded: this frame handed it out - the one frame the candidates
        // pool may grow (CommitListPools says any other).
        PoolRange m_ViewCandidates;
        uint32_t  m_ViewCandidateRows     = 0u;
        bool      m_ViewCandidatesHanded = false;
        // GRASS-MEM: the near traced discs' sum AssignRowBudgets last said passed kGrassTraceRowBudget (0: none) -
        // the cut is said once per sum, not every frame.
        uint64_t m_TraceNearRowsSaid = 0u;
        bool      m_ViewRowsHanded = false;
        // GRASS-STABLE, THE DROP STAT: the records the read-back stats dropped past RowBudget and the tiles the
        // walks dropped for want of a slot, summed over a frame's varieties; the log says them once a frame when
        // they change (PrepareFrame), never sizes anything by them.
        struct DropStat
        {
            uint64_t           Records                             = 0u;
            uint64_t           Tiles                               = 0u;
            [[nodiscard]] bool operator==( const DropStat& ) const = default;
        };
        DropStat                         m_FrameDropped;
        DropStat                         m_LoggedDropped;
        bool                             m_FrameTested = false; // the last AddFrame tested camera lists by an HZB
        RDG::TextureRef                  m_FrameNeutral{}; // the last AddFrame's GrassOcclusion::Neutral
        bool m_FrameTable = false; // the last AddFrame wrote its variety table and added its passes
        // GRASS-CULL-HIER-1: cascade list k's guard box (GrassRenderer.cpp kCascadeGuardTurn) - the caster box of
        // the view it last grew from, grown by the chord a turn of the camera carries it - and that view
        // (kNoCascadeView: none yet).
        static constexpr uint32_t kNoCascadeView = 0xFFFFFFFFu;
        struct CascadeGuard
        {
            uint32_t  View = kNoCascadeView;
            glm::vec4 Planes[6]{};
        };
        std::array<CascadeGuard, kGrassCascadeLists> m_CascadeGuards{};
        std::shared_ptr<ComputePipeline> m_Generate;
        std::shared_ptr<ComputePipeline> m_Cull; // GRASS-CULL-2: the camera cull and phase 2 (GrassCull.shader)
        mutable ShaderBindingLayoutCache m_GenerateLayout;
        // RENDER-JOB-CPU-4, THE COMPACTED BINS' GATHER (Programs/Grass/GrassDrawCompact.shader) and its phase
        // tables (GpuDrawBinFrame: 0 the camera's first phase, 1 post-occlusion, 2 the cascades' casters -
        // GRASS-SHADOW-BINS-1) with their buffers; every section hands MeshRenderer the tables
        // (GpuInstancedRenderData::DrawBins).
        struct DrawBinBuffers
        {
            std::shared_ptr<ShaderResources::StorageBuffer> Commands, Slots, Counts; // device-local, kept
            std::shared_ptr<ShaderResources::StorageBuffer> Entries, Rows;           // per frame in flight
            RDG::ExternalBuffer CommandsImport, SlotsImport, CountsImport, EntriesImport;
            RDG::BufferRef      EntriesRef;
        };
        std::array<GpuDrawBinFrame, kGpuDrawBinPhases> m_DrawBins{};
        std::array<DrawBinBuffers, kGpuDrawBinPhases>  m_DrawBinBuffers{};
        std::shared_ptr<ComputePipeline> m_DrawCompact;
        mutable ShaderBindingLayoutCache m_DrawCompactLayout;
        // Opens phase @p phase's table (its buffers grown to this frame's varieties, in the graph) and adds its
        // clear and gather passes, which run after every draw setup of the frame filled the table.
        Common::BoolResultStr AddDrawGather( RDG::Builder& graph, uint32_t phase );
        // The camera cull's flags (GPU-HZB-SPD, RenderPipeline.GrassCullAsync): Compute, plus AsyncCompute when
        // m_CullAsync - the dispatch, the cull, the finalize and the camera's and cascades' gathers form one async
        // segment the graph joins before the first grass draw; phase 1's blade setup (AddFrameBladeSetup) runs on
        // the same async pipe, joined before phase 1's raster. The post-occlusion passes stay on graphics: the
        // current HZB they test is built just before them, so their join would follow at once.
        [[nodiscard]] RDG::PassFlags CullPassFlags() const
        {
            if ( m_CullAsync )
                return RDG::PassFlags::Compute | RDG::PassFlags::AsyncCompute;
            return RDG::PassFlags::Compute;
        }
        mutable ShaderBindingLayoutCache m_CullLayout;
        // GRASS-CULL-2: the variety table (per frame in flight, WriteVarietyTable) and the last AddFrame graph's
        // refs: the table, and the cull's dispatch buffer (a graph buffer, AddFrame).
        std::shared_ptr<ShaderResources::StorageBuffer> m_Table;
        RDG::ExternalBuffer                             m_TableImport;
        // FPS-GRASS-RESOLVE-2: the blade setup program, the view's setup records (device-local; GRASS-MEM: one
        // per row of the view's rows m_ViewRows, made once per (view, Foliage tier), a variety's from
        // VarietyGpu::SetupFirst; CommitBladeSetup) and the blade varieties CommitFrame drew this frame
        // with their view wind (the raster's draw row's, PackViewInstanceWind).
        struct BladeSetupVariety
        {
            VarietyGpu*      Gpu = nullptr;
            InstanceWindPush Wind{};
            // Its sections handed to MeshRenderer this frame (keys VarietyGpu::Index * 64 + s, s below this):
            // AddFrameBladeSetup asks which of them the visibility raster draws.
            uint32_t Sections = 0u;
            // FPS-GRASS-MESH-SETUP: a mesh variety, whose tabled sections (VarietyGpu::MeshVisibilityRows) get one
            // setup row each ("Grass: Mesh Setup", GrassBladeSetup.shader SetUpMeshInstance).
            bool Mesh = false;
        };
        std::shared_ptr<ShaderResources::StorageBuffer> m_BladeSetup;
        RDG::ExternalBuffer                             m_BladeSetupImport;
        RDG::BufferRef                                  m_BladeSetupRef{};
        uint64_t                                        m_BladeSetupAddress  = 0;
        uint64_t                                        m_BladeSetupCapacity = 0; // rows
        std::vector<BladeSetupVariety>                  m_BladeSetupVarieties;
        // FPS-GRASS-SETUP-FUSE: this graph's per-row setup table (GrassCull CullSetupRows), the records bound to the
        // cull (m_BladeSetupRef, or a record nothing writes), its camera block and the view's deformation field.
        RDG::BufferRef                 m_FrameSetupRows{};
        RDG::BufferRef                 m_FrameSetupRecords{};
        RDG::BufferRef                 m_FrameCamera{};
        std::array<RDG::TextureRef, 2> m_FrameFieldHeight{};
        std::array<RDG::TextureRef, 2> m_FrameFieldDetail{};
        RDG::BufferRef                 m_FrameFieldParams{};
        bool m_FrameCameraHeld = false; // WriteVarietyTable held a row's camera list (mode 7 sets it up)
        // Writes the refs above for this graph's cull passes (CommitFrame, before the first BindCull).
        void WriteCullSetup( RDG::Builder& graph, const ViewFrame& frame, const MeshRenderer& meshes );
        // Makes (once per view and Foliage tier: one record a row of m_ViewRows) and imports the setup records;
        // m_BladeSetupAddress 0 on failure.
        [[nodiscard]] Common::BoolResultStr CommitBladeSetup( RDG::Builder& graph );
        // CPU-GRASS-POOL-1: the view's candidates or their stand-in (m_ViewCandidates), committed by
        // CommitListPools.
        BufferPool m_CandidatesPool{ "GrassCandidates", 7u };
        // CPU-GRASS-POOL-5: the rows, the id lists and the draw records of every variety (VarietyGpu::Instances,
        // FullIds / CameraIds / CascadeIds, Args / CameraArgs / PostArgs / CascadeArgs), committed by AddFrame
        // before any variety's refs are set (CommitListPools), so each is imported and registered once a frame.
        BufferPool m_InstancesPool{ "GrassInstances", 2u };
        BufferPool m_IdsPool{ "GrassIds", 5u };
        BufferPool m_ArgsPool{ "GrassArgs", 3u };
        // CPU-GRASS-POOL-8 (UE GPUScene: every pool committed and registered ONCE a frame, after every upload was
        // gathered): once a frame after the field loop (every Allocate of the frame ran), commits the five pools
        // above, queues the args words of m_Frame's varieties whose upload the args pool's Epoch asks for (a
        // (re)build, a remade pool; after the grow copy, so the graph orders the upload after it), turns a
        // remade instances / args pool into a new generation, and sets every variety's list refs.
        [[nodiscard]] Common::BoolResultStr CommitListPools( RDG::Builder& graph );
        // CPU-GRASS-POOL-8: what the field loop leaves for after CommitListPools - a variety applied this frame
        // whose sections name the list pools' buffers and refs, in m_Frame's order (kept across frames, so a
        // frame allocates nothing once grown). The varieties point into AddFrame's fields.
        struct FrameSubmit
        {
            const GrassVarietyDraw* Variety   = nullptr;
            class Desert::Mesh*     MeshAsset = nullptr;
            VarietyGpu*             Gpu       = nullptr;
        };
        std::vector<FrameSubmit> m_FrameSubmits;
        // CPU-GRASS-POOL-3: every variety's tile pool words (VarietyGpu::TileWords), imported and registered once
        // on a frame with tile passes; m_TileWordsEpoch the pool's Epoch the held words were last carried in.
        BufferPool m_TileWordsPool{ "GrassTileWords", 15u };
        uint64_t   m_TileWordsEpoch = 0;
        // CPU-GRASS-POOL-7 (UE GPU Scene: every per-primitive buffer a range of a shared pool, imported once a
        // frame; one readback buffer for every primitive's counts): the varieties' params (one GrassParamsGpu
        // record each, 16-byte aligned so the ranges are an array of records), the build's chunks, the tile
        // pools' segment tables (VarietyGpu::Params / Chunks / TilePool) and the GPU counts read back
        // (VarietyGpu::Feedback). The stats marks handed to the feedback ranges (never 0: an unwritten copy).
        BufferPool m_ParamsPool{ "GrassParams", 1u, 16u };
        BufferPool m_ChunksPool{ "GrassChunks", 8u };
        BufferPool m_SegmentTablesPool{ "GrassTileSegments", 14u, 16u };
        BufferPool m_FeedbackPool{ "GrassFeedback", 1u, 16u, PoolMemory::Readback };
        uint32_t   m_StatsMarks = 0;
        // Once a frame, after every variety's ApplyVariety (so every Allocate of these pools ran): commits the
        // four pools above and queues this frame's params, a fresh pool's chunks and a changed segment table into
        // their ranges. Chunks a remade chunks pool lost are written empty and their tile pools made anew next
        // frame. Refused: no variety is generated, culled or drawn from its ranges this frame (m_Frame emptied).
        [[nodiscard]] Common::BoolResultStr CommitVarietyPools( RDG::Builder& graph );
        std::vector<uint64_t> m_SegmentTableScratch; // CommitVarietyPools' (no allocation once grown)
        // GRASS-CULL-COST-4: the params pool's host image (word i: what the last upload wrote to word i), so the
        // frame's records go up as one span of it (CommitVarietyPools; grown, never shrunk).
        std::vector<uint32_t> m_ParamsImage;
        // CPU-GRASS-VARIETY-1: WriteVarietyTable's scratch, kept across frames so a frame allocates nothing: the
        // table's bytes (reserved to the header and every row at once) and a row's cascade key, which is swapped
        // into the variety's CascadeKey when it differs (both vectors keep their capacity).
        std::vector<uint8_t>                            m_TableImage;
        std::vector<uint32_t>                           m_CascadeKeyScratch;
        RDG::BufferRef                                  m_TableRef{};
        RDG::BufferRef                                  m_FrameDispatch{};
        // FPS-GRASS-CULL-GPU2: this frame's tiles' list (GrassCull.shader CullTiles), the camera cull's tile pass
        // writes it and its chunk pass dispatches indirect by it.
        RDG::BufferRef                   m_FrameTiles{};
        uint32_t                         m_NextIndex = 0;
        GrassBladeRayTracing             m_BladeRayTracing;
        // GRASS-VIS: the raster-stream rows handed out this frame (AddFrame resets it; PrepareVariety hands each
        // blade variety its RowBudget; GRASS-GPU-BASES: PlanFrame then adds the view's mesh range, the least of
        // kGrassVisibilityMaxRows and the tabled sections' RowBudget x level-0 rows - GrassCull's FIRSTS lays the
        // drawn instances' rows out of it and cuts the rest). A visibility word holds the row in its upper 32 -
        // kVisTriangleBits bits (VirtualGeometryLayout.hpp): past kGrassVisibilityMaxRows the ids would alias
        // (VisibilityRowsOverflow: only the blades' rows can pass it).
        static constexpr uint64_t kGrassVisibilityMaxRows = uint64_t{ 1 }
                                                            << ( 32u - VirtualGeometry::kVisTriangleBits );
        uint64_t                  m_VisibilityRows = 0;
        // FPS-GRASS-RESOLVE: the first row of every section handed rows this frame, in the order handed (so
        // ascending; each section's rows run to the next one's first) - VisibilitySectionFirstRows.
        std::vector<uint32_t> m_VisibilitySectionFirstRows;
        // GRASS-GPU-BASES, THE VIEW'S MESH RANGE (UE 5 Nanite: one MaxVisibleClusters range, the GPU's to hand
        // out): [B, E) (VisibilityMeshRows); the rows the tabled sections would take with every law row drawn
        // (PrepareVariety); the sections that reserved their kGrassMeshSectionRecords setup records after the
        // view's law-row records (CommitBladeSetup sizes the buffer by them, m_BladeSetupSections); the section
        // list (GrassMeshSectionRow, WriteVarietyTable) - per frame in flight, its address in VarietyMeshSections,
        // its read declared by the camera cull's passes - and its records (VisibilityMeshSectionRecords).
        glm::uvec2                                      m_VisibilityMeshRows{ 0u };
        uint64_t                                        m_MeshRowsWanted       = 0;
        uint32_t                                        m_MeshSectionsReserved = 0;
        uint32_t                                        m_BladeSetupSections   = 0;
        std::vector<uint32_t>                           m_VisibilityMeshSectionRecords;
        std::vector<GrassMeshSectionRowGpu>             m_MeshSectionList;
        std::shared_ptr<ShaderResources::StorageBuffer> m_MeshSections;
        RDG::ExternalBuffer                             m_MeshSectionsImport;
        RDG::BufferRef                                  m_MeshSectionsRef{};
        // GRASS-GPU-BASES, THE CUT STAT: the mesh instances FIRSTS cut past the mesh range (read-back Feedback
        // kFeedbackCutWord, summed over a frame's varieties); PrepareFrame says it once when it changes.
        uint64_t m_FrameCut  = 0;
        uint64_t m_LoggedCut = 0;
    };
} // namespace Desert::Graphic::System

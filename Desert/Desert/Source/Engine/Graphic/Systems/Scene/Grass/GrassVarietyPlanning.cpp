// GrassRenderer, one variety's frame: PrepareVariety (serial), PlanVariety (on a task), ApplyVariety, and the
// feedback read and the object commit around them (GrassRenderer.hpp, RENDER-PARALLEL-SETUP).
#include <Engine/Generated/ShaderPushConstants.gen.hpp>
#include <Engine/Graphic/Systems/Scene/Grass/GrassRenderer.hpp>

#include <Common/Core/JobSystem.hpp>
#include <Common/Core/Profiler.hpp>
#include <Engine/Core/Device.hpp>
#include <Engine/Core/EngineContext.hpp>
#include <Engine/Core/FrameManager.hpp>
#include <Engine/Core/Frustum.hpp>
#include <Engine/Geometry/Mesh.hpp>
#include <Engine/Geometry/MeshBounds.hpp>
#include <Engine/Geometry/StaticMesh.hpp>
#include <Engine/Graphic/DrawCounters.hpp>
#include <Engine/Graphic/FrameGraphRefs.hpp>
#include <Engine/Graphic/Materials/DataDrivenMaterial.hpp>
#include <Engine/Graphic/Materials/MaterialInstance.hpp>
#include <Engine/Graphic/MeshDrawArguments.hpp>
#include <Engine/Graphic/Renderer.hpp>
#include <Engine/Graphic/RDG/RDGPassBindings.hpp>
#include <Engine/Graphic/SceneRenderer.hpp>
#include <Engine/Graphic/ShaderProtocols/Camera.hpp>
#include <Engine/Graphic/Systems/Scene/Mesh/MeshRenderer.hpp>
#include <Engine/Graphic/TextureStreamingDemand.hpp>
#include <Engine/Graphic/VisibilityCulling.hpp>
#include <Engine/Graphic/View/ViewFrame.hpp>
#include <Engine/Runtime/ResourceRegistry.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <iterator>
#include <limits>
#include <optional>
#include <tuple>
#include <unordered_set>
#include <Engine/Runtime/Services/Shader/ShaderService.hpp>
#include <Engine/Graphic/Systems/Scene/Grass/GrassRendererDetail.hpp>

namespace Desert::Graphic::System
{
    using namespace GrassDetail;

    GrassRenderer::VarietyGpu* GrassRenderer::PrepareVariety( const GrassVarietyDraw& variety, Desert::Mesh& mesh,
                                                              const ViewFrame& frame, const ViewVolumes& volumes,
                                                              const MeshRenderer& meshes,
                                                              const uint64_t fieldRevision, VarietyPlan& plan )
    {
        const GrassPlacement  p    = ScaledPlacement( variety.Placement, m_Quality );
        const float           cell = CellSizeCm( p );
        // Every distance of the field is authored for a 90-degree lens and read through this view's (UE scales the
        // grass HISM's cull distances by CalculateFieldOfViewDistanceScale the same way): a zoomed scope draws the
        // field out to k times its EndCullDistance and picks the blade's levels at k times its LodDistance, so a
        // patch at 100 m through a 12-degree lens looks as it does at ~10 m through a 90-degree one.
        const Geometry::LODView lensView{ frame.CameraPosition, frame.Projection };
        const float             lens        = DrawDistanceScale( lensView );
        const bool              perspective = std::abs( frame.Projection[2][3] ) != 0.0f;
        const float             radius      = p.EndCullDistance * lens;
        // The floor of the share of cells generated (GrassGenerate LensShare): 1 / k through a zoomed lens - flat
        // ground far away, where it holds the authored lens's instances per pixel; slopes facing the camera and
        // ground under it keep more, up to every cell.
        const float             keepShare   = std::min( 1.0f, 1.0f / std::max( lens, 1.0e-6f ) );
        const auto&             submeshes   = mesh.GetSubmeshes();
        // A blade draws one level per bucket (submesh b = bucket b, by distance). A mesh draws one bucket per
        // level of its LOD chain, every instance in the coarsest level whose screen size it is still below (UE
        // grass HISM: the instance's LOD by ComputeStaticMeshLOD's screen size, Geometry::SelectLODFromBounds) -
        // the levels are the mesh asset's own, its records (level L x submesh) each draw that level's index range.
        // The sizes are the field chain (Mesh::GetFieldLODScreenSizes): a field's sparse cards coarsen by the
        // pixels they cover.
        const std::vector<float>& screenSizes = mesh.GetFieldLODScreenSizes();
        const uint32_t            levels =
             variety.Blade ? 1u
                                      : std::max( 1u, std::min( Geometry::MaxAvailableLOD( submeshes ) + 1u,
                                                                static_cast<uint32_t>( screenSizes.size() ) ) );
        const uint32_t buckets     = variety.Blade ? static_cast<uint32_t>( submeshes.size() ) : levels;
        if ( buckets > kLawBuckets )
        {
            LOG_ERROR( "[Grass] a variety draws {} buckets; GrassCull's law words hold at most {} - it is not drawn",
                       buckets, kLawBuckets );
            return nullptr;
        }
        // A blade's records come in sets, one per strip level (GpuInstances.hpp): set k
        // draws bucket s with level max(s, k) - set 0 is the camera's, a cascade draws the set its texel size asks
        // for (MeshRenderer::BladeShadowSet). A mesh has one set of records per level of its LOD chain.
        const uint32_t sets        = variety.Blade ? static_cast<uint32_t>( submeshes.size() ) : levels;
        const auto     records     = static_cast<uint32_t>( submeshes.size() ) * sets;
        const float    lodDistance = variety.Blade ? variety.Blade->LodDistance * lens : 0.0f;
        // The instance's bounding sphere in its local space: a blade's from its shape (the upright blade's
        // middle, reaching the farthest leaning tip - its own curvature draw and its root's tilt - and the wind's
        // sway), a mesh's from its bounds.
        float boundsRadius = 0.0f, boundsHeight = 0.0f;
        if ( variety.Blade )
        {
            const GrassBladeDraw& b = *variety.Blade;
            boundsHeight            = 0.5f * b.Height;
            boundsRadius            = boundsHeight * ( 1.0f + b.Curvature * ( 1.0f + b.CurvatureSpread ) ) +
                           b.Height * std::sin( glm::radians( b.Tilt ) ) + b.MaxWidth + variety.Wind.Strength;
        }
        else
        {
            const Common::Math::AABB bounds = Geometry::LocalBounds( submeshes );
            const glm::vec3          centre = ( bounds.Min + bounds.Max ) * 0.5f;
            boundsHeight                    = centre.y;
            boundsRadius                    = GrassFarLodRadius( bounds );
        }
        // THE FAR LOD (GPU-FRAME-4 blades, GPU-FRAME-6 meshes; UE grass HISM: an instance's LOD and its cull by
        // its screen size): the distance at which the variety's bounding radius at scale 1 stands at the Foliage
        // quality's LodScreenPixels render pixels through this view's lens (GrassFieldLens::PixelsPerUnit - render
        // pixels, so the LOD follows the pixels the view has). GrassGenerate reads it as p.Lod.z into
        // GrassFieldShare.glslh GrassFarLodShare - for a blade through GrassBladeLodAt (its strip level, and the
        // far-LOD share whose survivors widen), for a mesh through GrassMeshFarLod (the share, whose dropped
        // instances shrink out by GrassMeshShrink) - written into the instance's bucket and its scale, so the
        // GBuffer, the masked depth prepass and every shadow cascade draw the same. 0 = no far LOD: no quality
        // value, an orthographic lens or no render extent (PixelsPerUnit 0).
        const GrassFieldLens fieldLens      = UnpackGrassFieldLens( frame.GrassLens );
        const float          farLodDistance = boundsRadius * fieldLens.FarLodScale;
        // The nearest clump point lies within the 3x3 clump cells around the blade: at most 2 * sqrt(2) cells off;
        // scatter carries the blade up to 2 * Scatter grid cells before that.
        const double moved  = variety.Blade
                                   ? 2.0 * 1.41421356 * variety.Blade->ClumpSize * variety.Blade->ClumpPull +
                                         2.0 * variety.Blade->Scatter * cell
                                   : 0.0;
        // FPS-GRASS-PLAN: the entry is the render thread's (PrepareFrame / CommitFrame insert it): a task never
        // inserts into m_Varieties.
        VarietyGpu& gpu = *plan.Gpu;
        // The distance past which a blade's coarsest level is its small bucket (BladeStrip's BladeSmall).
        float        smallDistance = 0.0f;
        {
            const GrassPlacement& placement = variety.Placement;
            const float maxScale = std::max( { placement.ScaleX.y, placement.ScaleY.y, placement.ScaleZ.y, 1.0e-3f } );
            // A blade's sphere already holds the sway; a mesh's is its bounds.
            gpu.Reach = ( std::abs( boundsHeight ) + boundsRadius ) * maxScale +
                        ( variety.Blade ? 0.0f : WindBoundsPad( variety.Wind ) );
            // THE SMALL BUCKETS (UE r.MinScreenRadiusForDepthPrepass; GpuInstancedRenderData::PrepassBuckets): the
            // first bucket whose every instance stands below kMinScreenRadiusForDepthPrepass of the screen through
            // this lens, in GrassGenerate's measure (radius x max(P00, P11) / 2 over the distance): a mesh's level
            // b >= 1 holds the instances below its half screen size - times the Foliage quality's
            // MeshLodDistanceScale, which selects the level as if the instance stood that much farther
            // (GrassCull GrassMeshLevel) - a blade's bucket b >= 1 the ones at least b x LodDistance away. Bucket 0
            // reaches the camera, so it is never small.
            gpu.PrepassBuckets = buckets;
            const float screenMultiple =
                 std::max( 0.5f * std::abs( frame.Projection[0][0] ), 0.5f * std::abs( frame.Projection[1][1] ) );
            // A blade's last bucket is the small one (BladeStrip's BladeSmall): the coarsest level's instances
            // from the distance where the largest blade - the bounding radius at the largest scale - stands below
            // kMinScreenRadiusForDepthPrepass of the screen in the same measure (GrassCull p.Lod.w). 0: none (an
            // orthographic lens) - the bucket stays empty and in the pair. Its levels' buckets keep their rings.
            if ( variety.Blade && perspective && buckets > 1u )
            {
                smallDistance = screenMultiple * boundsRadius * maxScale / kMinScreenRadiusForDepthPrepass;
                gpu.PrepassBuckets = buckets - 1u;
            }
            const uint32_t stripLevels = variety.Blade && buckets > 1u ? buckets - 1u : buckets;
            for ( uint32_t b = 1; perspective && b < stripLevels; ++b )
            {
                float largest = 1.0f;
                if ( variety.Blade && lodDistance > 0.0f )
                    largest = screenMultiple * boundsRadius * maxScale / ( static_cast<float>( b ) * lodDistance );
                else if ( !variety.Blade && b < screenSizes.size() )
                    largest = 0.5f * screenSizes[b] * m_Quality.MeshLodDistanceScale;
                if ( largest < kMinScreenRadiusForDepthPrepass )
                {
                    gpu.PrepassBuckets = b;
                    break;
                }
            }
            // What a cascade picks a blade's shadow LOD and density by (GpuInstanceBladeShadowLod): the tallest
            // blade, the strip, where the generator's thinning starts (GrassGenerate p.Cull.x) and the world size
            // of one of this view's pixels per cm of distance (a cascade texel of size T is as fine as a pixel at
            // T / PixelSpread).
            gpu.ShadowLod = {};
            if ( variety.Blade )
            {
                const float tanHalfY = 1.0f / std::max( 1.0e-6f, std::abs( frame.Projection[1][1] ) );
                const auto  rows     = static_cast<float>( std::max( 1u, frame.Split.Render.Height ) );
                gpu.ShadowLod        = { .Height      = variety.Blade->Height * maxScale,
                                         .Segments    = variety.Blade->Segments,
                                         .Levels      = static_cast<uint32_t>( submeshes.size() ),
                                         .StartCull   = p.StartCullDistance * lens,
                                         .PixelSpread = perspective ? 2.0f * tanHalfY / rows : 0.0f };
            }
        }
        // What the GPU counted for each bucket FramesInFlight frames ago (GrassCull FinalizeFull), when this
        // frame's copy has been written since the feedback buffer was made for this bucket count. At most
        // kLawBuckets + kFeedbackTailWords words (buckets <= kLawBuckets above): the plan's array, no heap.
        // FPS-GRASS-PLAN: read by ReadVarietyFeedback on the render thread before this ran (the entry's Buckets
        // then are its Buckets now: only this function changes them).
        const std::array<uint32_t, 2u * kLawBuckets + kFeedbackTailWords>& counted = plan.Counted;
        bool                                                          fedBack = false;
        gpu.Drawn                                                             = std::nullopt;
        gpu.DrawnCascades                                                     = {};
        gpu.DrawnCameraTriangles                                              = 0u;
        // CPU-GRASS-POOL-7: the variety's range of the shared readback pool, its own counts only where they carry
        // its mark (a range handed out anew, or a remade pool, holds none of its writes yet).
        if ( plan.CountedRead && plan.CountedBuckets == buckets )
        {
            fedBack = counted[buckets] == gpu.FeedbackMark;
            if ( fedBack )
            {
                gpu.Drawn = glm::uvec3( counted[buckets + 1u], counted[buckets + 2u], counted[buckets + 3u] );
                for ( uint32_t v = 0; v < kGrassCascadeLists; ++v )
                    gpu.DrawnCascades[v] = counted[buckets + 4u + v];
                for ( uint32_t b = 0; b < buckets; ++b )
                    gpu.DrawnCameraTriangles += static_cast<uint64_t>( counted[buckets + kFeedbackCameraWord + b] ) *
                                                BucketTriangles( submeshes, b, variety.Blade.has_value() );
            }
        }
        if ( gpu.LowFrames.size() != buckets )
            gpu.LowFrames.assign( buckets, 0u );

        // Per bucket the capacity holds what the generator ACTUALLY keeps, not what it could (UE grass: a
        // component's instance buffer is sized by the instances its builder produced, never by density x area).
        // Every cell whose jittered instance can lie within the bucket's ring of the cull radius - and, through
        // a perspective lens, within what that lens can see of the ring - only BOUNDS it (`bound`, every cell
        // kept): the layer's weight, the density range, slopes and the lens share drop most of those cells, and
        // sizing for the bound held 932 MB of instances on FIELD_Barn (FIELD-MEM) for a fraction drawn. The
        // GPU's own uncapped count of last frames (GrassCull FinalizeFull) says what was kept: the capacity follows it,
        // growing at once to the count plus a quarter, shrinking only after kShrinkFrames frames in a row two
        // steps (half) above it. Until the first count comes back (FramesInFlight frames after the variety
        // appears) the capacity is zero: those frames only count, and the field appears once it is measured.
        constexpr uint32_t                    kShrinkFrames = 60;
        std::array<uint32_t, kLawBuckets> capacities{}; // [0, buckets) used
        uint32_t                              capacity = 0;
        // The first bucket whose read-back count exceeds the capacity it was drawn with (GrassGenerate dropped the
        // rest): the frames since drew a truncated field (InstancesSettling).
        std::optional<uint32_t> overflowed;
        for ( uint32_t b = 0; b < buckets; ++b )
        {
            // A blade's level is a ring of distance; a mesh level's screen size reaches anywhere in the disc (a
            // large instance keeps its detail farther than a small one), so it is bounded by the whole disc.
            // A blade's last bucket is its small one (BladeStrip's BladeSmall): the coarsest level's instances
            // from SmallDistance out (none without it); the levels before it are rings.
            const uint32_t levels = variety.Blade && buckets > 1u ? buckets - 1u : buckets;
            const bool     tail   = variety.Blade && buckets > 1u && b == levels; // the small bucket
            const bool     ring   = variety.Blade && levels > 1u && !tail;
            double         inner  = ring ? static_cast<double>( b ) * lodDistance : 0.0;
            if ( tail )
                inner = static_cast<double>( smallDistance > 0.0f ? smallDistance : radius );
            // The coarsest level also holds the far LOD's instances (GrassBladeLodAt), from where the smallest
            // blade's radius stands at its screen size.
            if ( ring && b + 1u == levels && farLodDistance > 0.0f )
            {
                const float minScale = std::min( { p.ScaleX.x, p.ScaleY.x, p.ScaleZ.x } );
                inner = std::min( inner, static_cast<double>( farLodDistance ) * std::max( minScale, 0.0f ) );
            }
            const double outer = !ring || b + 1u == levels ? static_cast<double>( radius )
                                                           : std::min<double>( radius, ( b + 1.0 ) * lodDistance );
            uint32_t       needed = inner >= radius ? 0u : RingCapacity( inner, outer, cell, moved );
            const uint32_t bound  = needed;
            const uint32_t target = fedBack ? std::min( bound, counted[b] + counted[b] / 4u + 64u ) : 0u;
            const uint32_t step = CapacityStep( target );
            const uint32_t held = gpu.BucketCapacities.size() == buckets ? gpu.BucketCapacities[b] : 0u;
            if ( fedBack && counted[b] > held && !overflowed )
                overflowed = b;
            if ( step >= held || held > CapacityStep( bound ) )
            {
                capacities[b]    = step;
                gpu.LowFrames[b] = 0u;
            }
            else if ( 2u * step <= held && ++gpu.LowFrames[b] >= kShrinkFrames )
            {
                capacities[b]    = step;
                gpu.LowFrames[b] = 0u;
            }
            else
            {
                capacities[b] = held;
                if ( 2u * step > held )
                    gpu.LowFrames[b] = 0u;
            }
            capacity += capacities[b];
        }

        // GRASS-CULL-COST-3, THE LAW'S SLOTS (UE GPU Scene: sized by the instances the law keeps, never by the pool's
        // candidates): one per record before its chunk's cut that LawChunk lawed this law generation - what the GPU
        // handed out (Feedback, uncapped) plus a quarter, grown at once, shrunk only after kShrinkFrames frames in a
        // row at half. A new Instances is a new law generation (LawKey: its address), so every chunk is lawed into it;
        // the frames the old one was short drew a truncated field (InstancesSettling, below).
        const uint32_t lawUsed     = fedBack ? counted[buckets + kFeedbackLawWord] : 0u;
        const bool     lawOverflow = fedBack && lawUsed > gpu.LawCapacity;
        {
            const uint32_t lawStep = CapacityStep( lawUsed + lawUsed / 4u + 64u );
            uint32_t       lawNext = gpu.LawCapacity;
            if ( lawStep > gpu.LawCapacity )
            {
                lawNext          = lawStep;
                gpu.LawLowFrames = 0u;
            }
            else if ( 2u * lawStep <= gpu.LawCapacity && ++gpu.LawLowFrames >= kShrinkFrames )
            {
                lawNext          = lawStep;
                gpu.LawLowFrames = 0u;
            }
            else if ( 2u * lawStep > gpu.LawCapacity )
                gpu.LawLowFrames = 0u;
            // FPS-ARCH-GRASSROWS (UE GPU Scene: an instance's data persists, the views' lists hold ids): THE ROWS
            // are the law's - one mat4 per slot, written by LawChunk once per law generation; the culled lists
            // only name them. A row's index is its offset in 64-byte rows (InstancesBase): the pool's 256-byte
            // alignment keeps every range on a whole row.
            if ( gpu.Instances.Bytes == 0u || lawNext != gpu.LawCapacity )
            {
                const uint64_t lawBytes = static_cast<uint64_t>( lawNext ) * sizeof( glm::mat4 );
                gpu.LawCapacity         = 0u;
                if ( !m_InstancesPool.Allocate( gpu.Instances, lawBytes ) )
                {
                    LOG_ERROR(
                         "[Grass] variety {:016x}: the view law's rows ({} bytes; the pool of every "
                         "variety's at most a storage buffer's 4 GB) were not handed out; asked anew next frame",
                         variety.Key, lawBytes );
                    return nullptr;
                }
                gpu.LawCapacity = lawNext;
            }
        }

        // Settling (InstancesSettling): nothing counted yet (capacity zero, the field is not drawn), or an
        // overflow read now - the frames still in flight were drawn with the old capacity too, so the variety
        // settles only after that many read-backs within capacity.
        const uint32_t settleReads = EngineContext::GetInstance().GetMaxFramesInFlight();
        if ( !fedBack )
            gpu.SettleReads = settleReads;
        else if ( overflowed )
        {
            if ( !gpu.Truncated )
                LOG_INFO( "[Grass] variety {:016x} (layer {}) truncated {}->{} in bucket {} of {}: the field drew "
                          "without the rest until the capacity grows",
                          variety.Key, variety.Layer, counted[*overflowed],
                          gpu.BucketCapacities.size() == buckets ? gpu.BucketCapacities[*overflowed] : 0u,
                          *overflowed, buckets );
            gpu.Truncated   = true;
            gpu.SettleReads = settleReads;
        }
        else if ( lawOverflow )
        {
            if ( !gpu.Truncated )
                LOG_INFO( "[Grass] variety {:016x} (layer {}) truncated: the view law handed out {} slots, past "
                          "the rows' room; the field drew without the rest until it grows",
                          variety.Key, variety.Layer, lawUsed );
            gpu.Truncated   = true;
            gpu.SettleReads = settleReads;
        }
        else if ( gpu.SettleReads > 0u && --gpu.SettleReads == 0u )
            gpu.Truncated = false;
        m_Settling = m_Settling || gpu.SettleReads > 0u;

        if ( gpu.Mesh != &mesh || gpu.Capacity != capacity || gpu.Buckets != buckets ||
             !std::ranges::equal( gpu.BucketCapacities, std::span( capacities.data(), buckets ) ) ||
             gpu.Args.Bytes == 0u || gpu.List != volumes.List ||
             gpu.CascadeMask != volumes.CascadeMask )
        {
            gpu.List             = volumes.List;
            gpu.Mesh             = &mesh;
            gpu.Capacity         = capacity;
            gpu.Buckets          = buckets;
            gpu.BucketCapacities.assign( capacities.begin(), capacities.begin() + buckets );
            if ( gpu.Index == 0 )
                gpu.Index = ++m_NextIndex;
            // GRASS-VIEW-LAW-1: the id lists below are written and read by the GPU alone, so they live in
            // device-local memory (StorageBuffer::CreateDeviceLocal), not in the host-visible device heap, and so
            // do the rows they name (Instances, REGRESS-CACHE-1: three regions of the lists' capacity, below).
            const auto submeshCount = static_cast<uint32_t>( submeshes.size() );
            const auto tableWord    = static_cast<uint32_t>( GpuInstanceArgsOffset( records ) / 4u );
            const auto argBytes     = ( tableWord + buckets * kBucketWords ) * 4u;
            // CPU-GRASS-POOL-5: the lists are ranges of the shared pools; what a failure below leaves handed out
            // is released by the next (re)build's Allocate, and Args stays empty so this block runs again.
            ++gpu.Builds;
            gpu.ArgsEpoch     = 0u;
            const auto refuse = [this, &gpu]() noexcept -> VarietyGpu*
            {
                m_ArgsPool.Release( gpu.Args );
                return nullptr;
            };
            // The records' static half: record L x submeshCount + si draws submesh si at level L (a submesh with a
            // shorter chain its coarsest level, one without a chain its base range); a blade's record k x
            // submeshCount + s draws strip level max(s, k) for bucket s (set k, the shadow LOD). instanceCount and
            // firstInstance are GrassCull's (FinalizeFull, FinalizeCamera). The bucket table: each bucket's first instance, capacity and - a
            // mesh level - half its screen size.
            std::vector<uint32_t>& args = gpu.ArgsWords;
            args.assign( argBytes / 4u, 0u );
            args[0] = buckets;
            args[1] = capacity;
            args[2] = records;
            for ( uint32_t level = 0; level < sets; ++level )
                for ( uint32_t si = 0; si < submeshCount; ++si )
                {
                    const auto& sm     = submeshes[variety.Blade ? std::max( si, level ) : si];
                    uint32_t*   record = &args[GpuInstanceArgsOffset( level * submeshCount + si ) / 4u];
                    if ( sm.LODs.empty() )
                    {
                        record[0] = sm.IndexCount;
                        record[2] = sm.IndexOffset;
                    }
                    else
                    {
                        const auto& lod = sm.LODs[std::min<size_t>( level, sm.LODs.size() - 1 )];
                        record[0]       = lod.IndexCount;
                        record[2]       = lod.IndexOffset;
                    }
                    record[3] = sm.VertexOffset;
                }
            for ( uint32_t b = 0, first = 0; b < buckets; first += capacities[b], ++b )
            {
                args[tableWord + b * kBucketWords + 1u] = first;
                args[tableWord + b * kBucketWords + 2u] = capacities[b];
                if ( !variety.Blade )
                    args[tableWord + b * kBucketWords + 3u] = std::bit_cast<uint32_t>( 0.5f * screenSizes[b] );
            }
            // CPU-GRASS-POOL-5: device-local ranges of the args pool, written by one range upload each after the
            // pool's Commit (CommitListPools), no longer host-visible buffers of their own.
            if ( !m_ArgsPool.Allocate( gpu.Args, argBytes ) )
            {
                LOG_ERROR(
                     "[Grass] variety {:016x}: its argument records ({} bytes) were not handed out (the args "
                     "pool is at a storage buffer's 4 GB)",
                     variety.Key, argBytes );
                return nullptr;
            }
            // The camera's list (GRASS-VIS): the same records and bucket table, its own counts; CameraArgs adds
            // the phase words, and only an HZB-tested list has candidates and phase 2's records (PlanesAndHzb).
            // What this frame's list does not use is a one-word stand-in (the passes bind it, Hzb.w / Mode.y keep
            // it idle).
            {
                const uint64_t idBytes = uint64_t{ std::max( capacity, 1u ) } * kGrassIdBytes;
                bool           handed  = m_IdsPool.Allocate( gpu.CameraIds, idBytes );
                // The full list (GrassCull.shader CullInstance): the records the views keep, in Args' buckets.
                handed = handed && m_IdsPool.Allocate( gpu.FullIds, idBytes );
                // The lists hold ids of the law's rows (FPS-ARCH-GRASSROWS; Instances, sized by LawCapacity).
                std::vector<uint32_t>& cameraArgs = gpu.CameraArgsWords;
                cameraArgs.assign( args.begin(), args.end() );
                cameraArgs.resize( args.size() + static_cast<size_t>( buckets ) * kPhaseWords, 0u );
                handed = handed && m_ArgsPool.Allocate( gpu.CameraArgs, cameraArgs.size() * 4u );
                if ( !handed )
                {
                    // No Args: this block runs again next frame, as a pool that was not made is (UpdateTiles).
                    LOG_ERROR( "[Grass] variety {:016x}: its id lists ({} bytes) or camera records were not "
                               "handed out (a pool is at a storage buffer's 4 GB); they are handed out anew next "
                               "frame",
                               variety.Key, idBytes );
                    return refuse();
                }
            }
            if ( volumes.List == CameraList::PlanesAndHzb )
            {
                const uint64_t candidateBytes = uint64_t{ std::max( capacity, 1u ) } * kCandidateBytes;
                if ( !m_CandidatesPool.Allocate( gpu.Candidates, candidateBytes ) )
                {
                    LOG_ERROR(
                         "[Grass] the camera list's candidates ({} bytes; the pool of every variety's at most "
                         "a storage buffer's 4 GB) were not handed out",
                         candidateBytes );
                    return refuse();
                }
                gpu.PostArgsWords.assign( args.begin(), args.end() );
            }
            else
            {
                // A one-word stand-in the passes bind and never touch.
                if ( !m_CandidatesPool.Allocate( gpu.Candidates, 16u ) )
                {
                    LOG_ERROR( "[Grass] the camera list's candidate stand-in was not handed out (the pool is at a "
                               "storage buffer's 4 GB)" );
                    return refuse();
                }
                gpu.PostArgsWords.assign( 4u, 0u );
            }
            if ( !m_ArgsPool.Allocate( gpu.PostArgs, gpu.PostArgsWords.size() * 4u ) )
            {
                LOG_ERROR( "[Grass] the camera list's phase-2 records were not handed out (the args pool is at a "
                           "storage buffer's 4 GB)" );
                return refuse();
            }
            // The cascades' lists (GPU-COST-21): per cascade view this frame draws a copy of the records and the
            // bucket table, list k's bucket firsts moved by k x capacity into CascadeIds; then its rest twin
            // (GRASS-SHADOW-1): the records once more, for the rest-pose casters at each bucket's end, and one
            // rest count per bucket (GrassGenerate.shader appends, GrassCull.shader FinalizeCascades).
            const auto recordsWord = static_cast<uint32_t>( GpuInstanceArgsOffset( 0u ) / 4u );
            gpu.CascadeMask        = volumes.CascadeMask;
            gpu.CascadeArgWords    = static_cast<uint32_t>( args.size() ) + ( tableWord - recordsWord ) + buckets;
            gpu.CascadeRestShift   = argBytes - recordsWord * 4u;
            std::vector<uint32_t>& cascadeArgs = gpu.CascadeArgsWords;
            cascadeArgs.clear();
            uint64_t cascadeIdBytes = 16u; // no live view: one-word stand-ins the passes bind
            if ( const auto lists = static_cast<uint32_t>( std::popcount( volumes.CascadeMask ) ); lists > 0u )
            {
                cascadeIdBytes = uint64_t{ std::max( lists * capacity, 1u ) } * kGrassIdBytes;
                cascadeArgs.reserve( static_cast<size_t>( gpu.CascadeArgWords ) * lists );
                for ( uint32_t k = 0; k < lists; ++k )
                {
                    const size_t at = cascadeArgs.size();
                    cascadeArgs.insert( cascadeArgs.end(), args.begin(), args.end() );
                    for ( uint32_t b = 0; b < buckets; ++b )
                        cascadeArgs[at + tableWord + b * kBucketWords + 1u] += k * capacity;
                    cascadeArgs.insert( cascadeArgs.end(), args.begin() + recordsWord, args.begin() + tableWord );
                    cascadeArgs.insert( cascadeArgs.end(), buckets, 0u );
                }
            }
            else
                cascadeArgs.assign( 4u, 0u );
            if ( !m_IdsPool.Allocate( gpu.CascadeIds, cascadeIdBytes ) ||
                 !m_ArgsPool.Allocate( gpu.CascadeArgs, cascadeArgs.size() * 4u ) )
            {
                LOG_ERROR(
                     "[Grass] variety {:016x}: the cascade lists ({} bytes of ids) were not handed out (a pool "
                     "is at a storage buffer's 4 GB)",
                     variety.Key, cascadeIdBytes );
                return refuse();
            }
            // CPU-GRASS-POOL-7: one params record of the params pool (kept over a rebuild) and the feedback's
            // range of the shared readback pool (kept when it fits), and a new mark on every (re)build: the
            // copies the frames in flight hold were written under the earlier layout.
            if ( gpu.Params.Bytes == 0u && !m_ParamsPool.Allocate( gpu.Params, sizeof( GrassParamsGpu ) ) )
            {
                LOG_ERROR( "[Grass] variety {:016x}: its params record was not handed out (the pool is at a "
                           "storage buffer's 4 GB)",
                           variety.Key );
                return refuse();
            }
            if ( const uint64_t feedbackBytes = ( 2u * buckets + kFeedbackTailWords ) * 4u;
                 ( gpu.Feedback.Bytes < feedbackBytes || gpu.Feedback.Bytes >= feedbackBytes + 16u ) &&
                 !m_FeedbackPool.Allocate( gpu.Feedback, feedbackBytes ) )
            {
                LOG_ERROR( "[Grass] variety {:016x}: its feedback ({} bytes) was not handed out (the pool is at a "
                           "storage buffer's 4 GB)",
                           variety.Key, feedbackBytes );
                return refuse();
            }
            m_FeedbackMarks  = m_FeedbackMarks + 1u == 0u ? 1u : m_FeedbackMarks + 1u;
            gpu.FeedbackMark = m_FeedbackMarks;
            // FPS-GRASS-PLAN: a new shape buffer (a blade's) or none, made by CommitVarietyObjects.
            gpu.ShapeRemade = true;
        }
        if ( variety.Blade )
        {
            const GrassBladeDraw&    b = *variety.Blade;
            const size_t             cards = std::min( b.Cards.size(), gpu.ShapeData.Blade.Cards.size() );
            gpu.ShapeData = GrassBladeShapeGpu{ .Blade = GrassBladeShapeDataGpu{
                 .Size = glm::vec4( b.Height, b.Stiffness, b.Curvature, static_cast<float>( cards ) ),
                 .Bend = glm::vec4( b.CurvatureSpread, b.BendSpread, b.TrampledLength, 0.0f ) } };
            std::copy_n( b.Cards.begin(), cards, gpu.ShapeData.Blade.Cards.begin() );
            // FPS-GRASS-HULL: the cards' cooked hulls (UE SubUV cutout), when the Foliage quality draws them.
            const size_t hullVec4s = cards * kGrassBladeHullClasses * kGrassBladeHullBands / 2u;
            if ( m_Quality.BladeCardHull && b.CardHulls.size() >= hullVec4s && b.HullTexels.x > 0.0f &&
                 b.HullTexels.y > 0.0f )
            {
                std::copy_n( b.CardHulls.begin(), hullVec4s, gpu.ShapeData.Hull.begin() );
                // FPS-GRASS-RASTER-2: the one-segment strip's fitted trapezoid per card x class.
                for ( size_t k = 0u; k < cards * kGrassBladeHullClasses; ++k )
                    gpu.ShapeData.HullLine[k] =
                         GrassBladeHullLine( &gpu.ShapeData.Hull[k * kGrassBladeHullBands / 2u] );
                gpu.ShapeData.HullTexels = glm::vec4( b.HullTexels, 1.0f, 0.0f );
            }
            // The variety's rows of this frame's raster stream (GRASS-VIS): instance i is row VisibilityRow + i
            // of the view's visibility buffer, the bucket table tells the resolve which strip level drew it.
            // Past kGrassVisibilityMaxRows the view refuses the path this frame (VisibilityRowsOverflow), so a
            // row cut to 32 bits here is never resolved.
            gpu.VisibilityRow = static_cast<uint32_t>( m_VisibilityRows );
            m_VisibilitySectionFirstRows.push_back( gpu.VisibilityRow );
            m_VisibilityRows += std::max( capacity, 1u );
            gpu.ShapeData.Blade.Visibility =
                 glm::uvec4( gpu.VisibilityRow, b.Segments, std::min( buckets, kGrassBladeVisibilityMaxBuckets ),
                             std::max( capacity, 1u ) ); // w = the rows it owns (its resolve's bound)
            // CPU-GRASS-POOL-5: the raster's instance index is a slot of the shared ids pool; less x, the variety's.
            gpu.ShapeData.Blade.Lists =
                 glm::uvec4( static_cast<uint32_t>( gpu.CameraIds.Offset / kGrassIdBytes ), 0u, 0u, 0u );
            for ( uint32_t bucket = 0, first = 0; bucket < std::min( buckets, kGrassBladeVisibilityMaxBuckets );
                  first += capacities[bucket], ++bucket )
                gpu.ShapeData.Blade.BucketFirst[bucket / 4u][bucket % 4u] = first;
            // FPS-GRASS-PLAN: written into Shape by CommitVarietyObjects (render thread).
        }

        // GRASS-VIS-MESH-1: a mesh variety's sections each take their rows of this frame's raster stream
        // (GrassMeshVisibilityGpu, Mesh/Surface/GrassMeshVisibility.glslh; UE 5 Nanite's visible clusters): slot i
        // owns RowsPerInstance rows, a level's submesh one row per 128 of its triangles. A section whose table
        // cannot be stated (rows past kGrassVisibilityMaxRows, more submeshes or ranges than the table holds, a
        // mesh without device addresses) has none and stays in the masked prepass and the EQUAL G-buffer
        // (MeshRenderer admits only a tabled section), said once.
        if ( !variety.Blade )
        {
            // FPS-GRASS-PLAN: the rows and the tabled flags here; the tables are made and written by
            // CommitVarietyObjects (render thread).
            gpu.MeshVisibilityRows.resize( variety.Sections.size() );
            gpu.MeshVisibilityTabled.assign( variety.Sections.size(), uint8_t{ 0u } );
            const auto&    geometry      = mesh.GetGeometry();
            const auto     submeshCount  = static_cast<uint32_t>( submeshes.size() );
            const uint64_t vertexAddress = geometry.Vertices ? geometry.Vertices->GetDeviceAddress() : 0u;
            const uint64_t indexAddress  = geometry.Indices ? geometry.Indices->GetDeviceAddress() : 0u;
            const uint64_t streamAddress = geometry.Streams ? geometry.Streams->GetDeviceAddress() : 0u;
            // A mesh without a stream buffer reads the default streams (MeshVertexStreams: white, UV1 0,0), as the
            // raster's binding 1 reads the shared default buffer: a zero stream address tells the resolve so
            // (GRASS-VIS-MESH-2; most grass meshes author no colours nor second UV).
            const bool addressed =
                 vertexAddress != 0u && indexAddress != 0u && ( !geometry.Streams || streamAddress != 0u );
            const bool fits = submeshCount <= kGrassMeshVisibilityMaxSubmeshes &&
                              buckets <= kGrassBladeVisibilityMaxBuckets &&
                              buckets * submeshCount <= kGrassMeshVisibilityMaxRanges;
            constexpr uint32_t kRowTriangles = 1u << VirtualGeometry::kVisTriangleBits;
            for ( size_t s = 0; s < variety.Sections.size(); ++s )
            {
                const uint64_t          hidden = variety.Sections[s].HiddenSubmeshes;
                GrassMeshVisibilityGpu& rows   = gpu.MeshVisibilityRows[s];
                rows                           = GrassMeshVisibilityGpu{};
                uint32_t perInstance           = 0;
                for ( uint32_t level = 0; fits && level < buckets; ++level )
                {
                    uint32_t offset = 0;
                    for ( uint32_t si = 0; si < submeshCount; ++si )
                    {
                        if ( ( ( hidden >> si ) & 1u ) != 0u )
                            continue;
                        const auto     indices   = SubmeshIndices( submeshes[si], level );
                        const uint32_t triangles = indices.Count / 3u;
                        rows.Ranges[level * submeshCount + si] =
                             glm::uvec4( indices.First, triangles, offset, 0u );
                        offset += ( triangles + kRowTriangles - 1u ) / kRowTriangles;
                    }
                    perInstance = std::max( perInstance, offset );
                }
                // The raster names a vertex's submesh by its vertex range among the section's drawn submeshes
                // (Vertex_Instanced.glslh GrassMeshVisibilityRow): a drawn submesh with no range, or two drawn
                // ones sharing vertices, would write one's triangles under the other's rows - such a section is
                // not tabled.
                bool distinct = true;
                for ( uint32_t si = 0; fits && distinct && si < submeshCount; ++si )
                {
                    if ( ( ( hidden >> si ) & 1u ) != 0u )
                        continue;
                    const Submesh& one = submeshes[si];
                    if ( one.VertexCount == 0u )
                        distinct = false;
                    for ( uint32_t sj = si + 1u; distinct && sj < submeshCount; ++sj )
                    {
                        const Submesh& other = submeshes[sj];
                        if ( ( ( hidden >> sj ) & 1u ) == 0u &&
                             uint64_t{ one.VertexOffset } < uint64_t{ other.VertexOffset } + other.VertexCount &&
                             uint64_t{ other.VertexOffset } < uint64_t{ one.VertexOffset } + one.VertexCount )
                            distinct = false;
                    }
                }
                const uint64_t need = uint64_t{ capacity } * perInstance;
                if ( !addressed || !fits || !distinct || perInstance == 0u ||
                     m_VisibilityRows + need > kGrassVisibilityMaxRows )
                {
                    // Untabled (MeshVisibilityTabled 0): CommitVarietyObjects drops the table. One thread at a
                    // time says it: the plan task, or the render thread's serial rest after the join.
                    static std::unordered_set<uint64_t> s_Untabled;
                    if ( s_Untabled.insert( variety.Key * 64u + s ).second )
                    {
                        LOG_INFO( "[Grass] variety {:016x} section {}: not drawn through the visibility buffer "
                                  "(device addresses {}, {} submeshes x {} levels, distinct vertex ranges {}, {} "
                                  "rows past {}); it stays in the masked depth prepass and the G-buffer.",
                                  variety.Key, s, addressed, submeshCount, buckets, distinct,
                                  m_VisibilityRows + need, kGrassVisibilityMaxRows );
                    }
                    continue;
                }
                rows.Visibility =
                     glm::uvec4( static_cast<uint32_t>( m_VisibilityRows ), perInstance, buckets, submeshCount );
                const auto cameraFirst = static_cast<uint32_t>( gpu.CameraIds.Offset / kGrassIdBytes );
                rows.Slots             = glm::uvec4( capacity, cameraFirst, 0u, 0u );
                for ( uint32_t bucket = 0, first = 0; bucket < buckets; first += capacities[bucket], ++bucket )
                    rows.BucketFirst[bucket / 4u][bucket % 4u] = first;
                const uint64_t vertexAt = vertexAddress + geometry.VertexByteOffset;
                uint64_t       streamAt = 0u; // 0: the default streams
                if ( streamAddress != 0u )
                    streamAt = streamAddress + geometry.StreamByteOffset;
                const uint64_t indexAt = indexAddress + geometry.IndexByteOffset;
                rows.Geometry[0] =
                     glm::uvec4( static_cast<uint32_t>( vertexAt ), static_cast<uint32_t>( vertexAt >> 32u ),
                                 static_cast<uint32_t>( streamAt ), static_cast<uint32_t>( streamAt >> 32u ) );
                rows.Geometry[1] =
                     glm::uvec4( static_cast<uint32_t>( indexAt ), static_cast<uint32_t>( indexAt >> 32u ),
                                 geometry.VertexStride, static_cast<uint32_t>( sizeof( MeshVertexStreams ) ) );
                for ( uint32_t si = 0; si < submeshCount; ++si )
                {
                    const uint32_t drawn = ( ( hidden >> si ) & 1u ) == 0u ? 1u : 0u;
                    rows.Submeshes[si] =
                         glm::uvec4( submeshes[si].VertexOffset, submeshes[si].VertexCount, drawn, 0u );
                }
                gpu.MeshVisibilityTabled[s] = 1u;
                m_VisibilitySectionFirstRows.push_back( static_cast<uint32_t>( m_VisibilityRows ) );
                m_VisibilityRows += need;
            }
        }

        // RENDER-PARALLEL-SETUP: the rest of the variety's frame is its plan's (PlanVariety, pure, on a task) and
        // its apply's (ApplyVariety, serial); what they read of this half travels in @p plan.
        plan.Variety        = &variety;
        plan.MeshAsset      = &mesh;
        plan.Gpu            = &gpu;
        plan.Frame          = &frame;
        plan.Volumes        = &volumes;
        plan.Meshes         = &meshes;
        plan.Placement      = p;
        plan.FieldLens      = fieldLens;
        plan.Cell           = cell;
        plan.Lens           = lens;
        plan.Radius         = radius;
        plan.KeepShare      = keepShare;
        plan.LodDistance    = lodDistance;
        plan.FarLodDistance = farLodDistance;
        plan.BoundsRadius   = boundsRadius;
        plan.SmallDistance  = smallDistance;
        plan.BoundsHeight   = boundsHeight;
        plan.Moved          = moved;
        plan.Capacity       = capacity;
        plan.Buckets        = buckets;
        plan.Records        = records;
        plan.FieldRevision  = fieldRevision;
        // The world's snow depth (PlanVariety, params.Lean.z), read by PrepareFrame: the scene renderer is not a
        // task's to touch.
        plan.SnowDepth = m_FrameSnowDepth;
        return &gpu;
    }

    void GrassRenderer::ReadVarietyFeedback( VarietyPlan& plan ) const
    {
        // Render thread (a StorageBuffer read picks the frame in flight's copy). The words of the entry's
        // current bucket count; PrepareVariety uses them only when it keeps that count.
        const VarietyGpu& gpu                                           = *plan.Gpu;
        plan.CountedRead                                                = false;
        plan.CountedBuckets                                             = gpu.Buckets;
        const std::shared_ptr<ShaderResources::StorageBuffer>& feedback = m_FeedbackPool.Buffer();
        if ( !feedback || gpu.Feedback.Bytes == 0u || gpu.Buckets > kLawBuckets )
            return;
        if ( const auto read = feedback->ReadBack( plan.Counted.data(), ( 2u * gpu.Buckets + kFeedbackTailWords ) * 4u,
                                                   static_cast<uint32_t>( gpu.Feedback.Offset ) );
             !read.IsSuccess() )
        {
            LOG_ERROR( "[Grass] the generated counts were not read back: {}", read.GetError() );
            return;
        }
        plan.CountedRead = true;
    }

    bool GrassRenderer::CommitVarietyObjects( const VarietyPlan& plan )
    {
        // Render thread, after PrepareVariety: what it decided, as GPU objects.
        const GrassVarietyDraw& variety = *plan.Variety;
        VarietyGpu&             gpu     = *plan.Gpu;
        if ( gpu.ShapeRemade )
        {
            gpu.Shape.reset();
            if ( variety.Blade )
                gpu.Shape =
                     ShaderResources::StorageBuffer::Create( "GrassBladeShape", sizeof( GrassBladeShapeGpu ), 13 );
            gpu.ShapeRemade = false;
        }
        if ( variety.Blade )
        {
            if ( !gpu.Shape )
            {
                LOG_ERROR( "[Grass] variety {:016x}: the blade shape buffer was not made", variety.Key );
                gpu.ShapeRemade = true; // made anew next frame
                return false;
            }
            // FPS-GRASS-RESOLVE-2: whether the view's blade setup records exist this frame (CommitBladeSetup),
            // which the visibility raster and "Grass: Visibility Resolve" read at Visibility.x + instance.
            // FPS-GRASS-BLADE-SETUP-BIND (UE GPUScene: a consumer binds the frame's buffer through the graph and
            // indexes it by offset): Lists.y = 1 records this frame, 0 none; Lists.z = 0. The records are read
            // through the bound GrassBladeSetupRecords block (GpuInstancedRenderData::SetupRecords, the reads
            // declared on the graph), bounded by its length - never at a device address this per-frame shape copy
            // held, which a growth of the records moved under every copy written before it.
            gpu.ShapeData.Blade.Lists.y = m_BladeSetupAddress != 0u && m_BladeSetup != nullptr ? 1u : 0u;
            gpu.ShapeData.Blade.Lists.z = 0u;
            if ( const auto wrote = gpu.Shape->SetData( &gpu.ShapeData, sizeof( gpu.ShapeData ) );
                 !wrote.IsSuccess() )
            {
                LOG_ERROR( "[Grass] the blade shape was not written: {}", wrote.GetError() );
                return false;
            }
            return true;
        }
        gpu.MeshVisibility.resize( gpu.MeshVisibilityTabled.size() );
        // FPS-GRASS-BLADE-SETUP: every section reads its instances' setup records at the setup section's rows
        // (MeshSetupSection), slot s at that address + s records; 0: no records this frame.
        // FPS-GRASS-MESH-SETUP-3: the resolve reads records [Visibility.x, Visibility.x + Slots.x) of the setup
        // section; they are handed out only when that whole span lies inside this frame's setup buffer
        // (CommitBladeSetup's m_BladeSetupCapacity rows), else none (no mesh pixel resolved, said once).
        // FPS-GRASS-MESH-SETUP-5: handed out as a ROW OFFSET into the bound setup buffer (Slots.z; Slots.w = 1:
        // records this frame), never a device address - the resolve binds this frame's buffer through the graph
        // (GpuInstancedRenderData::SetupRecords) and bounds Slots.z + slot by its length.
        const size_t setupSection = MeshSetupSection( gpu.MeshVisibilityTabled );
        uint32_t     setupOffset  = 0u;
        bool         setupHeld    = false;
        if ( m_BladeSetupAddress != 0u && m_BladeSetup != nullptr && setupSection < gpu.MeshVisibilityRows.size() )
        {
            const GrassMeshVisibilityGpu& setupRows = gpu.MeshVisibilityRows[setupSection];
            const uint64_t setupEnd = uint64_t{ setupRows.Visibility.x } + uint64_t{ setupRows.Slots.x };
            if ( setupEnd <= m_BladeSetupCapacity )
            {
                setupOffset = setupRows.Visibility.x;
                setupHeld   = true;
            }
            else
            {
                static std::unordered_set<uint64_t> s_SetupPastBuffer;
                if ( s_SetupPastBuffer.insert( variety.Key ).second )
                    LOG_ERROR( "[Grass] variety {:016x}: its mesh setup records [{}, {}) pass the {}-row setup "
                               "buffer; its mesh sections resolve no pixel",
                               variety.Key, setupRows.Visibility.x, setupEnd, m_BladeSetupCapacity );
            }
        }
        for ( std::size_t s = 0; s < gpu.MeshVisibilityTabled.size(); ++s )
        {
            std::shared_ptr<ShaderResources::StorageBuffer>& table = gpu.MeshVisibility[s];
            if ( gpu.MeshVisibilityTabled[s] == 0u )
            {
                table.reset();
                continue;
            }
            if ( !table )
                table = ShaderResources::StorageBuffer::Create( "GrassMeshVisibility",
                                                                sizeof( GrassMeshVisibilityGpu ), 13 );
            if ( !table )
            {
                LOG_ERROR( "[Grass] variety {:016x} section {}: its visibility table was not made; the section "
                           "stays in the masked depth prepass and the G-buffer this frame",
                           variety.Key, s );
                continue;
            }
            // FPS-GRASS-MESH-SETUP: where "Grass: Mesh Setup" wrote each drawn instance's record and every
            // section's mesh resolve reads it (FPS-GRASS-BLADE-SETUP: the setup section's first row).
            // FPS-GRASS-MESH-SETUP-5: z = that row as an offset into the bound setup buffer, w = 1 when the
            // records exist this frame (0: none, the resolve discards).
            gpu.MeshVisibilityRows[s].Slots.z = setupOffset;
            gpu.MeshVisibilityRows[s].Slots.w = setupHeld ? 1u : 0u;
            if ( const auto wrote = table->SetData( &gpu.MeshVisibilityRows[s], sizeof( GrassMeshVisibilityGpu ) );
                 !wrote.IsSuccess() )
            {
                LOG_ERROR( "[Grass] a mesh section's visibility rows were not written: {}", wrote.GetError() );
                table.reset();
            }
        }
        return true;
    }

    Desert::Mesh* GrassRenderer::DrawableMesh( const GrassVarietyDraw& variety )
    {
        Desert::Mesh* mesh = variety.Blade ? BladeStrip( variety.Blade->Segments ) : variety.Mesh;
        if ( mesh == nullptr || variety.Sections.empty() || !mesh->GetGeometry().IsResident() ||
             mesh->GetGeometry().IndexCount == 0 )
            return nullptr;
        return mesh;
    }

    bool GrassRenderer::RepeatedKey( std::unordered_set<uint64_t>& keys, const GrassVarietyDraw& variety )
    {
        // FPS-DEVLOST11, ONE PREPARE A FRAME (UE: a primitive's draw data is built once a frame, then only read):
        // a key names one VarietyGpu - its capacity, cascade words, pool ranges and sections. A second Prepare of
        // it in the same frame rebuilt that state after the first's applies had pushed it to the cull list and
        // the sections (two table rows over the same buffers in one cull dispatch, sections keyed alike). The key
        // (root, layer, grass type, variety) is the same variety drawn from the same buffers: the repeat is dropped.
        const bool repeated = !keys.insert( variety.Key ).second;
        if ( repeated )
        {
            // A content fault - said once per key, not once per frame (render thread only).
            static std::unordered_set<uint64_t> s_WarnedRepeatedKey;
            if ( s_WarnedRepeatedKey.insert( variety.Key ).second )
                LOG_ERROR( "[Grass] the grass queue holds variety key {:#x} more than once; the repeat is not "
                           "drawn (one variety is prepared once a frame)",
                           variety.Key );
        }
        return repeated;
    }

    void GrassRenderer::PlanVariety( VarietyPlan& plan ) const
    {
        // RENDER-PARALLEL-SETUP: on a TaskGroup task (PlanFrame, or CommitFrame's serial rest). It reads the plan,
        // the view and the mesh renderer fitted cascades (const; MeshRenderer::UpdateCascades ran first); it
        // writes the plan and its own VarietyGpu's ShadowLod and CascadeRings - a distinct entry per task
        // (PrepareFrame ends the plan, and CommitFrame starts a segment, at a repeated key).
        const GrassVarietyDraw& variety        = *plan.Variety;
        VarietyGpu&             gpu            = *plan.Gpu;
        const ViewFrame&        frame          = *plan.Frame;
        const ViewVolumes&      volumes        = *plan.Volumes;
        const MeshRenderer&     meshes         = *plan.Meshes;
        const auto&             submeshes      = plan.MeshAsset->GetSubmeshes();
        const GrassPlacement&   p              = plan.Placement;
        const GrassFieldLens&   fieldLens      = plan.FieldLens;
        const float             cell           = plan.Cell;
        const float             lens           = plan.Lens;
        const float             radius         = plan.Radius;
        const float             keepShare      = plan.KeepShare;
        const float             lodDistance    = plan.LodDistance;
        const float             farLodDistance = plan.FarLodDistance;
        const float             boundsRadius   = plan.BoundsRadius;
        const float             boundsHeight   = plan.BoundsHeight;
        const double            moved          = plan.Moved;
        const uint32_t          capacity       = plan.Capacity;
        const uint32_t          buckets        = plan.Buckets;
        const uint32_t          records        = plan.Records;
        const uint64_t          fieldRevision  = plan.FieldRevision;
        GrassParamsGpu&         params         = plan.Params;
        params                                 = GrassParamsGpu{};
        const float     tileSide = static_cast<float>( kGrassTileCells ) * cell;
        const glm::vec3 eye      = FieldEye( frame.CameraPosition, tileSide );
        params.Camera            = glm::vec4( eye, radius );
        gpu.ShadowLod.ThinOrigin = eye; // CSM-SCROLL-3: a cascade thins its blades from the field eye too
        params.Cull   = glm::vec4( p.StartCullDistance * lens, radius, cell,
                                   std::clamp( p.PlacementJitter, 0.0f, 0.99f ) * 0.5f );
        params.Range = glm::vec4( p.AllowedDensityRange.x, p.AllowedDensityRange.y, p.MaxScaleWeightAttenuation,
                                  boundsRadius );
        const uint32_t flags =
             ( p.RandomRotation ? kFlagRandomRotation : 0u ) | ( p.AlignToSurface ? kFlagAlignToSurface : 0u ) |
             ( p.WeightAttenuatesMaxScale ? kFlagWeightAttenuates : 0u ) | ( variety.Blade ? kFlagBlade : 0u );
        params.ScaleX  = glm::vec4( p.ScaleX, static_cast<float>( p.Scaling ), std::bit_cast<float>( flags ) );
        params.ScaleY  = glm::vec4( p.ScaleY, boundsHeight, 0.0f );
        params.ScaleZ  = glm::vec4( p.ScaleZ, 0.0f, keepShare );
        params.Info    = glm::uvec4( variety.Layer, capacity, static_cast<uint32_t>( submeshes.size() ),
                                     static_cast<uint32_t>( variety.Key * 0x9E3779B97F4A7C15ull >> 32 ) );
        params.Buckets = glm::uvec4( buckets, static_cast<uint32_t>( GpuInstanceArgsOffset( records ) / 4u ), 0u, 0u );
        // A blade's cards' widths (the vertex stage's: Height x du / dv x the instance's width scale) and their
        // mean, the mean blade's width at the ScaleX range's middle (GrassBladeMeanWidth - the ground's far cover
        // measures its floor by the same, LandscapeECSSystem::EmitGrass).
        static_assert( sizeof( GrassParamsGpu::CardWidths ) / sizeof( glm::vec4 ) * 4u == kGrassBladeMaxCards );
        float meanBladeWidth = 0.0f;
        if ( variety.Blade )
        {
            const GrassBladeDraw& b     = *variety.Blade;
            const size_t          cards = std::min( b.Cards.size(), kGrassBladeMaxCards );
            for ( size_t i = 0; i < cards; ++i )
            {
                const glm::vec4& card = b.Cards[i];
                params.CardWidths[i / 4u][i % 4u] =
                     b.Height * ( card.z - card.x ) / std::max( card.w - card.y, 1.0e-4f );
            }
            params.Buckets.z = static_cast<uint32_t>( cards );
            meanBladeWidth   = GrassBladeMeanWidth( b, p.ScaleX );
        }
        params.Blade = variety.Blade ? glm::vec4( lodDistance, variety.Blade->ClumpSize, variety.Blade->Clumping,
                                                  variety.Blade->ClumpPull )
                                     : glm::vec4( 0.0f );
        params.Spread = variety.Blade ? glm::vec4( 2.0f * variety.Blade->Scatter, variety.Blade->Patchiness,
                                                   variety.Blade->PatchSize, 0.0f )
                                      : glm::vec4( 0.0f, 0.0f, 1.0f, 0.0f );
        params.Lean   = variety.Blade ? glm::vec4( glm::radians( variety.Blade->Tilt ),
                                                   glm::radians( variety.Blade->FacingJitter ), 0.0f, 0.0f )
                                      : glm::vec4( 0.0f );
        // THE BLADE'S SCREEN-WIDTH FLOOR (GRASS-WIDTH): the distance at which the mean blade - the cards' mean
        // width at the ScaleX range's middle - stands MinScreenWidth render pixels wide through this lens
        // (|Projection[0][0]| x Render.Width / 2 pixels per unit of x / depth; the width axis is the blade's
        // horizontal). Past it GrassGenerate keeps (D / d)^2 of the blades (the law its distance thinning widens
        // by) and lifts each instance's own card to the floor width, so no blade triangle is narrower than the
        // floor and the pixel shader runs about once per covered pixel instead of up to four times (quad
        // overshade of sub-pixel strips; GRASS-VIS-9, GPU-COST-18). 0 - no floor: none authored, an
        // orthographic lens, no render extent.
        // GrassFloorDistance through the view's lens (ViewFrame::GrassLens, made once per view by SceneRenderer):
        // the ground's far cover reads its D by the same two (CameraUB::GrassLens).
        float floorDistance = 0.0f;
        if ( variety.Blade )
            floorDistance = GrassFloorDistance( meanBladeWidth, variety.Blade->MinScreenWidth, fieldLens );
        if ( floorDistance > 0.0f )
        {
            params.Lean.w   = variety.Blade->MinScreenWidth / fieldLens.PixelsPerUnit;
            params.Spread.w = floorDistance;
            // The generator keeps min((S / d)^2, (D / d)^2) - one thinning from min(S, D) (GrassFieldShare.glslh
            // GrassThinShare) - so a cascade thins from there too (GpuInstanceBladeShadowLod::StartCull).
            float& thinFrom = gpu.ShadowLod.StartCull;
            thinFrom        = thinFrom > 0.0f ? std::min( thinFrom, params.Spread.w ) : params.Spread.w;
        }
        {
            const uint32_t seed =
                 p.PatchGroup != 0u ? ( p.PatchGroup * 0x9E3779B1u ) ^ 0x68E31DA4u : params.Info.w ^ 0x2C1B3C6Du;
            params.Patches = glm::vec4( std::clamp( p.PatchCoverage, 0.0f, 1.0f ), std::max( p.PatchSize, 1.0f ),
                                        std::clamp( p.PatchSoftness, 0.0f, 1.0f ), std::bit_cast<float>( seed ) );
        }
        // The world's snow buries every instance's root by its depth (Common/WeatherSnow.glslh): a blade shows only
        // what stands above the snow, and one shorter than it is gone, in every pass that draws or shades it.
        params.Lean.z = plan.SnowDepth;
        // The cascades' lists are GrassCull's (per frame, CascadeCull): each list's movers' ring for this
        // variety's reach (GRASS-SHADOW-1, MeshRenderer::ShadowWindInnerOf; x = inner, y = the wind distance, 0:
        // no mover).
        const bool sways = variety.Wind.Sways();
        const auto lists = static_cast<uint32_t>( std::popcount( gpu.CascadeMask ) );
        for ( uint32_t k = 0; k < kGrassCascadeLists; ++k )
        {
            glm::vec2 ring( 0.0f );
            if ( k < lists && sways )
                ring = glm::vec2( meshes.ShadowWindInnerOf( volumes.CascadeViews[k], gpu.Reach ),
                                  volumes.CascadeWind[k].w );
            gpu.CascadeRings[k] = ring;
        }
        if ( !variety.Blade )
        {
            const Common::Math::AABB bounds   = Geometry::LocalBounds( submeshes );
            const float              multiple = std::max( 0.5f * std::abs( frame.Projection[0][0] ),
                                                          0.5f * std::abs( frame.Projection[1][1] ) );
            // FPS-GRASS-MESH-RASTER (UE foliage.LODDistanceScale): the level is selected at the true distance x
            // the Foliage quality's MeshLodDistanceScale k - GrassMeshLevel's d^2 x Lod.y, so Lod.y carries k^2.
            // Only the level: the cull, the far LOD (z) and the thinning read the true distance.
            const float lodScale = m_Quality.MeshLodDistanceScale;
            params.Lod           = glm::vec4( multiple * 0.5f * glm::length( bounds.Max - bounds.Min ),
                                              std::abs( frame.Projection[2][3] ) * lodScale * lodScale,
                                              farLodDistance, 0.0f );
        }
        else
        {
            // FPS-GRASS-RASTER-COST, THE LOD OF THE CURVE (UE / Ghost of Tsushima grass: a blade's vertex count by
            // its screen size): x = the blade's projected height at scale 1 times its distance (Height x
            // PixelsPerUnit, render pixels x cm), y = the Foliage quality's BladeSegmentPixels; Buckets.w = the
            // strip's finest segment count. GrassCull (GrassFieldShare.glslh GrassBladeCurveLevel) draws the
            // coarsest level whose segments stand at most y pixels tall and culls a blade below half a pixel.
            // 0 (no quality value, an orthographic lens, no render extent): the LodDistance rings alone.
            const bool curveLod =
                 variety.Blade && m_Quality.BladeSegmentPixels > 0.0f && fieldLens.PixelsPerUnit > 0.0f;
            params.Lod = glm::vec4( curveLod ? variety.Blade->Height * fieldLens.PixelsPerUnit : 0.0f,
                                    curveLod ? m_Quality.BladeSegmentPixels : 0.0f, farLodDistance,
                                    plan.SmallDistance ); // w: the small bucket
            params.Buckets.w = curveLod ? std::max( static_cast<uint32_t>( variety.Blade->Segments ), 1u ) : 0u;
        }
        // LOD-DITHER-GRASS-SIDE, THE LAW'S TWO LOD EYES (UE FTemporalLODState over the grass HISM's instances:
        // every instance selects its level at the view's two temporal samples and cross-fades where they differ):
        // the samples snapped to the field eye's grid, so the law (GrassCull.shader GrassViewLaw, LawChunk's fade
        // twins) stays a per-generation statement - its key changes when a snapped sample does. A blade (its strip
        // levels are the thinning's, Vertex_GrassBlade.glslh draws no fade), a one-level mesh, a mesh with a section
        // that does not clip (SectionsClipDitheredLod) and a view without samples select from the field eye alone,
        // so their law generations are what they were.
        const bool fades =
             !variety.Blade && buckets > 1u && frame.TemporalLOD.Active && SectionsClipDitheredLod( variety );
        for ( int k = 0; k < 2; ++k )
            plan.LodEyes[k] = glm::vec4( fades ? FieldEye( frame.TemporalLOD.Origins[k], tileSide ) : eye, 0.0f );
        // GRASS-TILE-1, THE VARIETY'S TILES AROUND THE EYE (UpdateTiles). The build reads the placement's params
        // alone - the grid and its jitter, the layer and its seed, the density range and the scales, a blade's
        // clump, scatter, patchiness and lean, the patches - and the field (its revision); the share its tiles
        // keep reads the thinning's distances. The view's planes, position and cascades are the tile cull's.
        // RENDER-JOB-CPU-2: its 40 words (nine vec4, the layer, the seed, the field's revision) in one allocation,
        // not the ten regrowths of 40 push_backs, per variety per frame.
        constexpr std::size_t kPlacementWords = 9u * 4u + 4u;
        std::vector<uint32_t>& placement = plan.TilePlacement;
        placement.clear();
        placement.reserve( kPlacementWords );
        for ( const glm::vec4& words :
              { params.Range, params.ScaleX, glm::vec4( glm::vec3( params.ScaleY ), 0.0f ),
                glm::vec4( glm::vec3( params.ScaleZ ), 0.0f ),
                glm::vec4( params.Cull.z, params.Cull.w, 0.0f, 0.0f ),
                glm::vec4( 0.0f, params.Blade.y, params.Blade.z, params.Blade.w ),
                glm::vec4( glm::vec3( params.Spread ), 0.0f ),
                glm::vec4( params.Lean.x, params.Lean.y, 0.0f, 0.0f ), params.Patches } )
            for ( int i = 0; i < 4; ++i )
                placement.push_back( std::bit_cast<uint32_t>( words[i] ) );
        placement.push_back( params.Info.x );
        placement.push_back( params.Info.w );
        placement.push_back( static_cast<uint32_t>( fieldRevision ) );
        placement.push_back( static_cast<uint32_t>( fieldRevision >> 32u ) );
        plan.TileThin = { std::bit_cast<uint32_t>( params.Cull.x ), std::bit_cast<uint32_t>( params.Cull.y ),
                          std::bit_cast<uint32_t>( params.Spread.w ) };
        // How far an instance can lie outside its cell: its jitter (Cull.w cells), a blade's scatter and clump
        // pull.
        const auto stray = static_cast<float>( static_cast<double>( params.Cull.w * cell ) + moved );
        plan.Stray = stray;
        plan.Eye   = eye;
    }

    bool GrassRenderer::ApplyVariety( VarietyPlan& plan )
    {
        // RENDER-PARALLEL-SETUP: serial, in variety order (AddFrame). UpdateTiles weighs this variety's pool vs
        // every other's (TilePoolBytes) and the frame's cap, so the order of the applies is the budget's.
        const GrassVarietyDraw& variety = *plan.Variety;
        VarietyGpu&             gpu     = *plan.Gpu;
        const GrassParamsGpu&   params  = plan.Params;
        // CPU-GRASS-POOL-7: uploaded into the variety's params record once every variety applied
        // (CommitVarietyPools).
        static_assert( sizeof( GrassParamsGpu ) == kParamsWords * sizeof( uint32_t ) );
        std::memcpy( gpu.ParamsWords.data(), &params, sizeof( GrassParamsGpu ) );
        const glm::vec2 eyeXZ( plan.Eye.x, plan.Eye.z );
        if ( !UpdateTiles( gpu, std::move( plan.TilePlacement ), std::move( plan.TileThin ), eyeXZ, plan.Cell,
                           plan.Radius, plan.Stray ) )
            return false;

        // GRASS-CULL-2: what GrassCull reads of these params, through the variety table (GrassVarietyRowGpu).
        const float swayPad = variety.Blade ? 0.0f : static_cast<float>( WindBoundsPad( variety.Wind ) );
        gpu.CullBounds      = glm::vec4( params.Range.w, params.ScaleY.z, swayPad, 0.0f );
        gpu.TableWord  = params.Buckets.y;
        // What this frame's tile cull would read (VarietyGpu::FrameKey); AddFrame adds the field's revision.
        static_assert( sizeof( GrassParamsGpu ) % sizeof( uint32_t ) == 0 );
        gpu.FrameKey.assign( sizeof( GrassParamsGpu ) / sizeof( uint32_t ), 0u );
        std::memcpy( gpu.FrameKey.data(), &params, sizeof( GrassParamsGpu ) );
        gpu.FrameKey.push_back( gpu.TileVersion );
        gpu.FrameKey.push_back( gpu.Capacity );
        // The pool's identity: a new pool is a new generation (UpdateTiles).
        gpu.FrameKey.push_back( gpu.PoolGeneration );
        // CPU-GRASS-POOL-5: the rows' and records' identity - the build and their ranges. CPU-GRASS-POOL-8: their
        // pools' Epochs are committed after every apply; CommitListPools makes a remade pool a new generation.
        for ( const uint64_t identity : { gpu.Builds, gpu.Instances.Offset, gpu.Args.Offset } )
        {
            gpu.FrameKey.push_back( static_cast<uint32_t>( identity ) );
            gpu.FrameKey.push_back( static_cast<uint32_t>( identity >> 32u ) );
        }
        // GRASS-CULL-COST-3: what the view law reads (VarietyGpu::LawKey) - the params (the field eye among them), the
        // pool's identity, Args (a mesh level's half screen size) and Instances; AddFrame adds the field's revision. A
        // tile built or freed is no new law generation: the build writes its chunks unlawed (law word 0).
        gpu.LawKey.assign( gpu.FrameKey.begin(),
                           gpu.FrameKey.begin() +
                                static_cast<std::ptrdiff_t>( sizeof( GrassParamsGpu ) / sizeof( uint32_t ) ) );
        gpu.LawKey.push_back( gpu.PoolGeneration );
        // LOD-DITHER-GRASS-SIDE: the law's two LOD eyes (a mesh's levels and its fade twins are selected at them).
        for ( int k = 0; k < 2; ++k )
        {
            gpu.LodEyes[k] = plan.LodEyes[k];
            for ( int i = 0; i < 3; ++i )
                gpu.LawKey.push_back( std::bit_cast<uint32_t>( gpu.LodEyes[k][i] ) );
        }
        // The rows' room too: a range handed out anew may land on the freed one's offset, and every new range
        // changes the room. CPU-GRASS-POOL-1: and its offset in the pool; a remade pool, which moves every range
        // after this key is taken, is a new generation by the pool's Epoch (WriteVarietyTable).
        gpu.LawKey.push_back( gpu.LawCapacity );
        gpu.LawKey.push_back( static_cast<uint32_t>( gpu.Instances.Offset ) );
        gpu.LawKey.push_back( static_cast<uint32_t>( gpu.Instances.Offset >> 32u ) );
        for ( const uint64_t identity : { gpu.Builds, gpu.Args.Offset } ) // the Epoch: CommitListPools
        {
            gpu.LawKey.push_back( static_cast<uint32_t>( identity ) );
            gpu.LawKey.push_back( static_cast<uint32_t>( identity >> 32u ) );
        }
        return true;
    }
} // namespace Desert::Graphic::System

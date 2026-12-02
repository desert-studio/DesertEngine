// GrassRenderer, one variety's frame past PrepareVariety (GrassRenderer.cpp): the feedback read (render thread),
// PlanVariety (on a task) and ApplyVariety (GrassRenderer.hpp, RENDER-PARALLEL-SETUP).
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
        // GRASS-MEM: the traced list's sphere stands about the field eye - the law's, so the list moves only when
        // the law's generation does and holds with the full list it is cut from (its radius: PrepareVariety).
        gpu.TraceSphere = glm::vec4( plan.Eye, gpu.TraceSphere.w );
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
        gpu.LawKey.push_back( gpu.RowBudget );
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

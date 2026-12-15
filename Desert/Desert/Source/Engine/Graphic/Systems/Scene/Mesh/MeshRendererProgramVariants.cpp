// MeshRenderer's cooked program variants (the material and override cells the frame can acquire), split from
// MeshRendererForward.cpp so the forward pass and the cook list are separate files.
// MeshRenderer's forward geometry: the static / skinned / generic queue walkers (the deferred G-buffer
// reuses the static one), the manual forward passes drawn over the deferred composite, and their pipelines.
#include "MeshRendererInternal.hpp"
#include <Engine/Graphic/ViewTargetLayouts.hpp>
#include <Engine/Graphic/View/ViewFrame.hpp>

#include <Engine/Graphic/DefaultTextures.hpp>
#include <Engine/Graphic/Materials/SurfaceBlendPipeline.hpp>
#include <Engine/Graphic/FallbackTextures.hpp>
#include <Engine/Graphic/Systems/Scene/Translucency/RayTracedTranslucency.hpp>
#include <Engine/Core/ShaderCompiler/DShader/DShaderParser.hpp>

#include <Common/Core/JobSystem.hpp>

#include <algorithm>
#include <bit>
#include <format>
#include <iterator>
#include <unordered_map>
#include <set>
#include <Engine/Runtime/Services/Image/ImageService.hpp>
#include <Engine/Runtime/Services/Material/MaterialService.hpp>
#include <Engine/Runtime/Services/Shader/ShaderService.hpp>
#include <Engine/Runtime/Services/Texture/TextureService.hpp>
#include <Engine/Graphic/PipelineCache.hpp>

namespace Desert::Graphic::System
{
    namespace
    {
        // Every ForwardShadowMaskVariant the renderer can select for @p program (each combination of the sun mask,
        // the local masks and the virtual shadow map; only the virtual shadow map when @p virtualOnly - the
        // instanced, skinned and grass blade forward cells, which ForwardVirtualCell permutes and nothing else
        // does), defaults omitted, each distinct permutation of @p programName once.
        void AppendForwardShadowMaskVariants( const Shader& program, const std::string& programName,
                                              std::set<std::pair<std::string, uint64_t>>& listed,
                                              std::vector<Core::CookedProgramVariant>&     variants,
                                              const bool                                   virtualOnly = false )
        {
            for ( uint32_t bits = virtualOnly ? 4u : 1u; bits < 8; bits += virtualOnly ? 8u : 1u )
            {
                Core::ShaderVariant permutation = MeshRenderer::ForwardShadowMaskVariant(
                     program, ( bits & 1u ) != 0, ( bits & 2u ) != 0, ( bits & 4u ) != 0 );
                if ( permutation.IsDefault() || !listed.emplace( programName, permutation.Hash() ).second )
                    continue;
                variants.push_back( { programName, std::move( permutation ) } );
            }
        }

        // THE COMPACTED BINS' CELLS of @p handle (GRASS-BINS-TAIL-1; UE: every permutation a draw can ask for is
        // in the cooked shader map): its GrassBlade cell of each pass a bin draws in
        // (MeshRenderer::kDrawRowsPasses) in SurfaceDrawRowsVariant, the G-buffer one also over the equal-depth
        // permutation (an early-Z admitted template), each over the id list's permutation when @p ids - composed
        // as InstanceDrawPermutation composes them (depth-equal, then ids, then the rows), so the cooked hash is
        // the acquired one. A template without `Usage GrassBlades` has no GrassBlade cell (CellShaderNameOf
        // refuses it): nothing is listed.
        void AppendDrawRowsVariants( const Runtime::MaterialService& materials,
                                     const Runtime::ShaderService& shaders, const ::Common::AssetHandle& handle,
                                     const MeshVertexPath path, const bool ids,
                                     std::set<std::pair<std::string, uint64_t>>& listed,
                                     std::vector<Core::CookedProgramVariant>& variants )
        {
            for ( const MeshPass pass : MeshRenderer::kDrawRowsPasses )
            {
                const auto cell = materials.CellShaderNameOf( handle, path, pass );
                if ( !cell )
                    continue;
                const auto program = shaders.GetByName( cell.GetValue() );
                if ( program == nullptr )
                    continue;
                std::vector<Core::ShaderVariant> under{ Core::ShaderVariant{} };
                if ( pass == MeshPass::GBuffer )
                {
                    const Core::Formats::SurfaceBlendMode blend = program->GetProgramMeta().Blend;
                    if ( blend == Core::Formats::SurfaceBlendMode::Masked ||
                         blend == Core::Formats::SurfaceBlendMode::Opaque )
                        under.push_back( MeshRenderer::SurfaceDepthEqualVariant() );
                }
                for ( Core::ShaderVariant& base : under )
                {
                    if ( ids )
                        base = MeshRenderer::SurfaceInstanceIdsVariant( std::move( base ) );
                    Core::ShaderVariant permutation = MeshRenderer::SurfaceDrawRowsVariant( std::move( base ) );
                    if ( listed.emplace( cell.GetValue(), permutation.Hash() ).second )
                        variants.push_back( { cell.GetValue(), std::move( permutation ) } );
                }
            }
        }
        // GRASS-COVERAGE: the grass raster's and resolve's cells of @p handle (Visibility, VisibilityResolve) at
        // every coverage sample count the frame can pick (2, 4, 8), composed as BuildGpuInstancedDraws acquires
        // them - InstanceDrawPermutation (the plain or ids one, and its compacted bins' rows twin for the raster
        // pass a bin draws), then GrassCoverageVariant - so the cooked hash is the acquired one.
        void AppendGrassCoverageVariants( const Runtime::MaterialService& materials,
                                          const Runtime::ShaderService& shaders, const ::Common::AssetHandle& handle,
                                          const MeshVertexPath path, const bool ids,
                                          std::set<std::pair<std::string, uint64_t>>& listed,
                                          std::vector<Core::CookedProgramVariant>& variants )
        {
            for ( const MeshPass pass : { MeshPass::Visibility, MeshPass::VisibilityResolve } )
            {
                const auto cell = materials.CellShaderNameOf( handle, path, pass );
                if ( !cell || shaders.GetByName( cell.GetValue() ) == nullptr )
                    continue;
                const Core::ShaderVariant base =
                     ids ? MeshRenderer::SurfaceInstanceIdsVariant() : Core::ShaderVariant{};
                std::vector<Core::ShaderVariant> under{ base };
                if ( std::ranges::find( MeshRenderer::kDrawRowsPasses, pass ) !=
                     std::ranges::end( MeshRenderer::kDrawRowsPasses ) )
                    under.push_back( MeshRenderer::SurfaceDrawRowsVariant( base ) );
                for ( const Core::ShaderVariant& permutation : under )
                    for ( const uint32_t samples : { 2u, 4u, 8u } )
                    {
                        Core::ShaderVariant coverage = MeshRenderer::GrassCoverageVariant( permutation, samples );
                        if ( listed.emplace( cell.GetValue(), coverage.Hash() ).second )
                            variants.push_back( { cell.GetValue(), std::move( coverage ) } );
                    }
            }
        }

    } // namespace

    std::vector<Core::CookedProgramVariant> MeshRenderer::MaterialProgramVariants(
         const Runtime::MaterialService& materials, const Runtime::ShaderService& shaders,
         std::span<const ::Common::AssetHandle> handles, std::span<const ::Common::AssetHandle> instanceIdHandles )
    {
        std::vector<Core::CookedProgramVariant> variants;
        std::set<std::pair<std::string, uint64_t>> listed; // materials sharing a template share its cell
        for ( const ::Common::AssetHandle& handle : handles )
        {
            // The cell MaterialService::GetVariant builds the forward sibling in (CreateSurfaceMaterial's rule):
            // the static one under every selectable permutation, the instanced, skinned and grass blade ones
            // under the virtual shadow map's (ForwardVirtualCell). A template without `Usage GrassBlades` has no
            // GrassBlade cell (CellShaderNameOf refuses it).
            for ( const MeshVertexPath path : kMeshRendererForwardPaths )
            {
                const auto cell = materials.CellShaderNameOf( handle, path, MeshPass::Forward );
                if ( !cell )
                    continue;
                const auto program = shaders.GetByName( cell.GetValue() );
                if ( program == nullptr )
                    continue; // CellShaderNameOf resolves registered cells only
                AppendForwardShadowMaskVariants( *program, cell.GetValue(), listed, variants,
                                                 path != MeshVertexPath::Static );
            }
            // The G-buffer cells of a template the deferred early-Z pass can draw (EarlyZAdmits: Masked under
            // EarlyZPass Masked, every Opaque one too under All; never a `.Parallax` one), in the equal-depth
            // permutation the G-buffer draws them in after it (DepthEqualCell, BuildGpuInstancedDraws): per object and
            // auto-batched / ISM statics, skinned meshes, GPU-instanced sections and blades.
            for ( const MeshVertexPath path : { MeshVertexPath::Static, MeshVertexPath::Instanced,
                                                MeshVertexPath::Skinned, MeshVertexPath::GrassBlade } )
            {
                const auto cell = materials.CellShaderNameOf( handle, path, MeshPass::GBuffer );
                if ( !cell )
                    continue;
                const auto program = shaders.GetByName( cell.GetValue() );
                if ( program == nullptr )
                    continue;
                const Core::Formats::SurfaceBlendMode blend = program->GetProgramMeta().Blend;
                if ( blend != Core::Formats::SurfaceBlendMode::Masked &&
                     blend != Core::Formats::SurfaceBlendMode::Opaque )
                    continue;
                Core::ShaderVariant permutation = SurfaceDepthEqualVariant();
                // The cell's `.Binned` twin too (Static, Instanced, Skinned: the binned paths), the G-buffer bins'
                // equal-depth twin after their depth twin (MeshRenderer::EarlyZBinTwinsOf). A `.Parallax` cell is
                // not admitted (EarlyZAdmitsCell), so its binned one is never asked for.
                if ( path != MeshVertexPath::GrassBlade && !IsParallaxCell( cell.GetValue() ) )
                {
                    const std::string binned = BinnedCellOf( cell.GetValue() );
                    if ( shaders.GetByName( binned ) != nullptr &&
                         listed.emplace( binned, permutation.Hash() ).second )
                        variants.push_back( { binned, permutation } );
                    // Its `.VirtualGeometry` twin (Static, Instanced), the G-buffer clusters' equal-depth twin
                    // after their `.Depth.Binned.VirtualGeometry` one (EarlyZBinTwinsOf, GRASS-VIS-12).
                    const std::string cluster = VirtualGeometryCellOf( binned );
                    if ( shaders.GetByName( cluster ) != nullptr &&
                         listed.emplace( cluster, permutation.Hash() ).second )
                        variants.push_back( { cluster, permutation } );
                }
                if ( listed.emplace( cell.GetValue(), permutation.Hash() ).second )
                    variants.push_back( { cell.GetValue(), std::move( permutation ) } );
            }
            // The water cell (`Usage WaterMesh` templates only): WaterRenderer draws it as itself or, under
            // VirtualMaps, through its DESERT_LOCAL_SHADOW_VSM permutation
            // (WaterRenderer::VirtualLocalProgramFor). Only the template file's OWN cell: one whose name another
            // file holds is refused at the draw (WaterRenderer::ProgramFor says so), so it has nothing to warm.
            if ( const auto templ = materials.ShaderHandleOf( handle ); !templ.CompileName.empty() )
            {
                const std::string waterCell =
                     std::format( "{}/{}", templ.CompileName, Core::Preprocess::kSurfaceWaterMeshCell );
                if ( const auto water = shaders.GetByNameOwnedBy( waterCell, templ.Shader ) )
                    AppendForwardShadowMaskVariants( *water.GetValue(), waterCell, listed, variants,
                                                     /*virtualOnly*/ true );
            }
            // The compacted bins' blade cells over the full list (a section or cascade without a list of ids).
            AppendDrawRowsVariants( materials, shaders, handle, MeshVertexPath::GrassBlade, /*ids*/ false, listed,
                                    variants );
            // Every GPU-instanced section's raster and resolve cells take the coverage permutation (cellOf).
            for ( const MeshVertexPath path : kDrawRowsPaths )
                AppendGrassCoverageVariants( materials, shaders, handle, path, /*ids*/ false, listed, variants );
        }
        // The cells a GPU-instanced id list is drawn through, for the materials an id list draws with only
        // (@p instanceIdHandles: the grass types' materials, LandscapeGrassTypeService::InstanceIdListMaterials).
        for ( const ::Common::AssetHandle& handle : instanceIdHandles )
        {
            // Its cells a GPU-instanced id list is drawn through (kInstanceIdsPaths x kInstanceIdsPasses: the
            // camera's list and a cascade's own one, BuildGpuInstancedDraws / BuildGpuInstancedShadowDraws), each
            // in SurfaceInstanceIdsVariant; the G-buffer one also over the equal-depth permutation (an early-Z
            // admitted template, as above), the forward one also over the virtual shadow map's
            // (ForwardVirtualCell).
            for ( const MeshVertexPath path : kInstanceIdsPaths )
                for ( const MeshPass pass : kInstanceIdsPasses )
                {
                    const auto cell = materials.CellShaderNameOf( handle, path, pass );
                    if ( !cell )
                        continue;
                    const auto program = shaders.GetByName( cell.GetValue() );
                    if ( program == nullptr )
                        continue;
                    std::vector<Core::ShaderVariant> under{ Core::ShaderVariant{} };
                    if ( pass == MeshPass::GBuffer )
                    {
                        const Core::Formats::SurfaceBlendMode blend = program->GetProgramMeta().Blend;
                        if ( blend == Core::Formats::SurfaceBlendMode::Masked ||
                             blend == Core::Formats::SurfaceBlendMode::Opaque )
                            under.push_back( SurfaceDepthEqualVariant() );
                    }
                    if ( pass == MeshPass::Forward )
                        if ( Core::ShaderVariant vsm = ForwardShadowMaskVariant( *program, false, false, true );
                             !vsm.IsDefault() )
                            under.push_back( std::move( vsm ) );
                    for ( Core::ShaderVariant& base : under )
                    {
                        Core::ShaderVariant permutation = SurfaceInstanceIdsVariant( std::move( base ) );
                        if ( listed.emplace( cell.GetValue(), permutation.Hash() ).second )
                            variants.push_back( { cell.GetValue(), std::move( permutation ) } );
                    }
                }
            // The compacted bins' cells through the list's ids (the camera's list, a cascade's own list or the
            // full list's ids): the blade's and, GRASS-GPU-DRIVEN-DRAWS, the mesh grass's (kDrawRowsPaths). A mesh
            // section bins only through ids (DrawBinsOf, BuildGpuInstancedShadowDraws), so its bin cells come from
            // the same id-list materials as its own ids cells above: a grass material has both or neither.
            for ( const MeshVertexPath path : kDrawRowsPaths )
            {
                AppendDrawRowsVariants( materials, shaders, handle, path, /*ids*/ true, listed, variants );
                AppendGrassCoverageVariants( materials, shaders, handle, path, /*ids*/ true, listed, variants );
            }
        }
        // CPU-ISM-PACK: the cells an ISM is drawn through on the CPU path by GpuScene id (BuildStaticDraws'
        // instancedCellOf): every material's Instanced Forward / G-buffer / Depth cell in
        // SurfaceSceneInstancesVariant; the G-buffer one also over the equal-depth permutation (an early-Z
        // admitted
        // template, as above), the forward one also over the virtual shadow map's (ForwardVirtualCell).
        for ( const ::Common::AssetHandle& handle : handles )
            for ( const MeshPass pass : { MeshPass::Forward, MeshPass::GBuffer, MeshPass::Depth } )
            {
                const auto cell = materials.CellShaderNameOf( handle, MeshVertexPath::Instanced, pass );
                if ( !cell )
                    continue;
                const auto program = shaders.GetByName( cell.GetValue() );
                if ( program == nullptr )
                    continue;
                std::vector<Core::ShaderVariant> under{ Core::ShaderVariant{} };
                if ( pass == MeshPass::GBuffer )
                {
                    const Core::Formats::SurfaceBlendMode blend = program->GetProgramMeta().Blend;
                    if ( blend == Core::Formats::SurfaceBlendMode::Masked ||
                         blend == Core::Formats::SurfaceBlendMode::Opaque )
                        under.push_back( SurfaceDepthEqualVariant() );
                }
                if ( pass == MeshPass::Forward )
                    if ( Core::ShaderVariant vsm = ForwardShadowMaskVariant( *program, false, false, true );
                         !vsm.IsDefault() )
                        under.push_back( std::move( vsm ) );
                for ( Core::ShaderVariant& base : under )
                {
                    Core::ShaderVariant permutation = SurfaceSceneInstancesVariant( std::move( base ) );
                    if ( listed.emplace( cell.GetValue(), permutation.Hash() ).second )
                        variants.push_back( { cell.GetValue(), std::move( permutation ) } );
                }
            }
        // The renderer-owned forward cells (MeshECSSystem's default, the stand-ins, the instanced spare: the
        // default surface's) are drawn through their VSM twin only (ForwardVsmTwin), whatever the handles are.
        for ( const MeshVertexPath path :
              { MeshVertexPath::Static, MeshVertexPath::Instanced, MeshVertexPath::Skinned } )
        {
            const auto cell = materials.DefaultSurfaceShader( path, MeshPass::Forward );
            if ( !cell )
                continue; // no Default Surface template loaded: nothing renderer-owned draws, nothing to cook
            const auto program = shaders.GetByName( cell.GetValue() );
            if ( program == nullptr )
                continue;
            AppendForwardShadowMaskVariants( *program, cell.GetValue(), listed, variants, /*virtualOnly*/ true );
        }
        // CPU-ISM-PACK 5: the shadow views' ISM casters by GpuScene id (BuildShadowCascadeDraws): the default
        // surface's shared (Instanced x ShadowDepth) caster (SetupShadowPass) and every Masked template's own
        // (MaskedCasterMaterial), each in SurfaceSceneInstancesVariant.
        if ( const auto shared =
                  materials.DefaultSurfaceShader( MeshVertexPath::Instanced, MeshPass::ShadowDepth ) )
        {
            Core::ShaderVariant permutation = SurfaceSceneInstancesVariant();
            if ( shaders.GetByName( shared.GetValue() ) != nullptr &&
                 listed.emplace( shared.GetValue(), permutation.Hash() ).second )
                variants.push_back( { shared.GetValue(), std::move( permutation ) } );
        }
        for ( const ::Common::AssetHandle& handle : handles )
        {
            const auto cell =
                 materials.CellShaderNameOf( handle, MeshVertexPath::Instanced, MeshPass::ShadowDepth );
            if ( !cell )
                continue;
            const auto program = shaders.GetByName( cell.GetValue() );
            if ( program == nullptr || program->GetProgramMeta().Blend != Core::Formats::SurfaceBlendMode::Masked )
                continue; // an opaque template casts through the shared caster above
            Core::ShaderVariant permutation = SurfaceSceneInstancesVariant();
            if ( listed.emplace( cell.GetValue(), permutation.Hash() ).second )
                variants.push_back( { cell.GetValue(), std::move( permutation ) } );
        }
        return variants;
    }

    std::vector<Core::CookedProgramVariant>
    MeshRenderer::OverrideProgramVariants( const Runtime::ShaderService& shaders,
                                           std::span<const std::string>  shaderNames )
    {
        const auto isRegistered = [&shaders]( std::string_view name )
        { return shaders.GetByName( std::string( name ) ) != nullptr; };
        std::vector<Core::CookedProgramVariant>    variants;
        std::set<std::pair<std::string, uint64_t>> listed; // an override named twice is listed once
        for ( const std::string& shaderName : shaderNames )
        {
            // BuildGenericDraws' surfaceOverride: drawn in the G-buffer through its cell, never forward.
            if ( TemplateCellShader( shaderName, MeshVertexPath::Static, MeshPass::GBuffer, isRegistered ) )
                continue;
            const auto program = shaders.GetByName( shaderName );
            if ( program == nullptr )
                continue; // the scene load names an override no loaded shader has
            AppendForwardShadowMaskVariants( *program, shaderName, listed, variants );
        }
        return variants;
    }
} // namespace Desert::Graphic::System

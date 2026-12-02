#include <Engine/Graphic/Systems/RayTracing/RayTracingGather.hpp>

#include <Engine/Geometry/Mesh.hpp>
#include <Engine/Geometry/SkinnedMesh.hpp>
#include <Engine/Geometry/StaticMesh.hpp>
#include <Engine/Graphic/InstanceCullDistance.hpp>
#include <Engine/Graphic/Materials/DataDrivenMaterial.hpp>
#include <Engine/Graphic/Systems/RayTracing/RayTracingFoliage.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <format>
#include <unordered_map>

namespace Desert::Graphic::RayTracing
{
    namespace
    {
        using System::MeshRenderer;

        // One section group of a row: the submeshes one queued record draws and the material they shade with.
        struct SectionSource
        {
            uint64_t                Visible  = 0; // bit i = submesh i drawn by this record
            const MaterialInstance* Instance = nullptr;
            const Material*         Surface  = nullptr;
            bool                    Masked   = false;
            bool                    Translucent = false;
            // A generic record's own hit group (null: Surface's); Masked when it carries an alpha test.
            const RayTracingProgramHit* ProgramHit = nullptr;
        };

        // One GPU-scene row of the static / generic queues before its BLAS is resolved.
        struct RowRecord
        {
            Mesh*                      MeshPtr = nullptr;
            glm::mat4                  World{ 1.0f };
            uint32_t                   Row         = 0;
            bool                       CastShadows = false;
            RayTracingPrimitiveKind    Kind        = RayTracingPrimitiveKind::Static;
            std::vector<SectionSource> Sections; // the row's records, in queue order
        };

        // The records of one ISM field: every section group of one entity's mesh over one transform snapshot. The
        // groups share the instances' GpuScene instances (SyncGpuScene: one per placed instance), so the field is one
        // primitive per instance whose BLAS holds every group's sections.
        struct FieldRecord
        {
            const MeshRenderer::InstancedMeshRenderData* First = nullptr; // rows, transforms, cull, shadows
            std::vector<SectionSource>                   Sections;
            bool                                         CastShadows = false;
        };

        void Count( RayTracingGatherResult& out, const RayTracingSkip reason )
        {
            ++out.Skipped[static_cast<std::size_t>( reason )];
        }

        SectionSource SourceOf( const uint64_t visible, const MeshRenderer::SectionShading& shading )
        {
            return { visible, shading.Instance, shading.Surface, shading.Masked, shading.Translucent };
        }

        // A generic record's section: its own program (a per-slot data-driven material, or a shader override with
        // no slot material), opaque unless the record carries its own hit group with an alpha test.
        SectionSource GenericSectionOf( const MeshRenderer::GenericMeshRenderData& data )
        {
            const bool program = !data.RayHit().Template.empty();
            return { .Visible    = data.VisibleSubmeshMask,
                     .Surface    = data.SlotMaterial,
                     .Masked     = program && data.RayHit().Opacity.has_value(),
                     .ProgramHit = program ? &data.RayHit() : nullptr };
        }

        // The BLAS masks of @p mesh drawn by @p sections: a submesh no section draws is hidden; one a Masked
        // section draws is non-opaque. Each submesh belongs to one section (Desert::SectionMaterialSlot).
        RayTracingSubmeshMasks MasksOf( const Mesh& mesh, std::span<const SectionSource> sections )
        {
            const std::size_t submeshes = std::min<std::size_t>( mesh.GetSubmeshes().size(), 64 );
            const uint64_t    all       = submeshes >= 64 ? ~0ull : ( ( 1ull << submeshes ) - 1ull );
            uint64_t          visible   = 0;
            uint64_t          masked    = 0;
            for ( const SectionSource& section : sections )
            {
                visible |= section.Visible;
                if ( section.Masked )
                    masked |= section.Visible;
            }
            return { .Hidden = all & ~visible, .NonOpaque = all & visible & masked };
        }

        // Is every section of the primitive a translucency-pass one (RayTracingPrimitive::Translucent)?
        bool AllTranslucent( std::span<const SectionSource> sections )
        {
            return !sections.empty() && std::ranges::all_of( sections, []( const SectionSource& section )
                                                             { return section.Translucent; } );
        }

        // Is every submesh of @p mesh hidden by @p masks (nothing left to trace)?
        bool NothingVisible( const Mesh& mesh, const RayTracingSubmeshMasks& masks )
        {
            const std::size_t submeshes = std::min<std::size_t>( mesh.GetSubmeshes().size(), 64 );
            const uint64_t    all       = submeshes >= 64 ? ~0ull : ( ( 1ull << submeshes ) - 1ull );
            return submeshes > 0 && masks.Hidden == all;
        }

        // Appends @p primitive's segment run: one record per segment of its BLAS, by the rule the BLAS was built
        // with (DescribeMeshGeometry: visible, at least one triangle, submesh order), the material the section
        // that draws the submesh shades with. A submesh past the 64th is visible in every record (the mask holds
        // 64) and takes the first section's material.
        void AppendSegmentRecords( const Mesh& mesh, std::span<const SectionSource> sections,
                                   RayTracingPrimitive& primitive, RayTracingGatherResult& out )
        {
            primitive.FirstSegmentRecord     = static_cast<uint32_t>( out.SegmentRecords.size() );
            const std::vector<Submesh>& subs = mesh.GetSubmeshes();
            for ( std::size_t index = 0; index < subs.size(); ++index )
            {
                if ( IsSubmeshHidden( primitive.Submeshes.Hidden, index ) || !HasRayTracingSegment( subs[index] ) )
                    continue;
                const auto owner =
                     std::ranges::find_if( sections, [index]( const SectionSource& section )
                                           { return index >= 64u || ( section.Visible >> index & 1ull ) != 0; } );
                RayTracingSegmentRecord& record = out.SegmentRecords.emplace_back();
                record.SubmeshIndex             = static_cast<uint32_t>( index );
                record.Opaque                   = !IsSubmeshHidden( primitive.Submeshes.NonOpaque, index );
                if ( owner != sections.end() )
                {
                    record.Instance        = owner->Instance;
                    record.SurfaceMaterial = owner->Surface;
                    record.ProgramHit      = owner->ProgramHit;
                }
            }
            primitive.SegmentRecordCount =
                 static_cast<uint32_t>( out.SegmentRecords.size() ) - primitive.FirstSegmentRecord;
        }

        // Resolves @p mesh's BLAS for @p masks; false: the row is skipped (counted, the error kept). A SCENE gather
        // (@p variants null: no TLAS is built from it) resolves nothing and keeps every row, Geometry null.
        // @p countsSkip false: the caller traces the row anyway (a coarser RT-LOD falling back to LOD 0), only the
        // error is kept.
        bool ResolveGeometry( RayTracingGeometryVariants* variants, Mesh& mesh,
                              const RayTracingSubmeshMasks& masks, RayTracingGatherResult& out,
                              const void*& geometry, const bool countsSkip = true )
        {
            geometry = nullptr;
            if ( variants == nullptr )
                return true;
            const Common::ResultStr<const RayTracingGeometryResource*> resolved = variants->Resolve( mesh, masks );
            if ( !resolved )
            {
                out.Errors.push_back( resolved.GetError() );
                if ( countsSkip )
                    Count( out, RayTracingSkip::NoGeometry );
                return false;
            }
            geometry = resolved.GetValue();
            // Every BLAS the owner answered, once (thousands of rows share a few): a kept gather asks again for
            // each. A null answer of a cooked mesh (still streaming in) is kept too - its arrival regathers; a
            // skinned or procedural mesh is never the owner's and needs no second ask.
            if ( geometry != nullptr ? out.ResolvedGeometry.insert( geometry ).second
                                     : !mesh.IsSkinned() && !mesh.IsProceduralRayTracingGeometry() )
                out.VariantUses.push_back( { .MeshPtr = &mesh, .Masks = masks, .Geometry = geometry } );
            return true;
        }
        // A procedural mesh (Mesh::IsProceduralRayTracingGeometry) whose buffers are resident: the RT scene's
        // procedural cache builds its BLAS. One still streaming in has none and stays NoGeometry.
        bool TracesProcedurally( const Mesh& mesh )
        {
            return mesh.IsProceduralRayTracingGeometry() && mesh.GetGeometry().IsResident() &&
                   mesh.GetGeometry().IndexCount > 0u;
        }
    } // namespace

    void GatherRayTracingPrimitives( const RayTracingGatherInputs& inputs, RayTracingGeometryVariants* variants,
                                     RayTracingGatherResult& out )
    {
        out.Clear();

        // Static + generic: merge the records of one row (same row AND same mesh; a row is one object's world).
        // Each record is one section group (Rules::SplitMeshSlotDraws): its submeshes and its material.
        std::vector<RowRecord>                    rows;
        std::unordered_map<uint32_t, std::size_t> rowIndex;
        const auto add = [&]( Mesh* mesh, const glm::mat4& world, const uint32_t row, const SectionSource& section,
                              const bool castShadows, const RayTracingPrimitiveKind kind )
        {
            if ( mesh == nullptr )
                return;
            if ( const auto found = rowIndex.find( row );
                 found != rowIndex.end() && rows[found->second].MeshPtr == mesh )
            {
                RowRecord& merged = rows[found->second];
                merged.Sections.push_back( section );
                merged.CastShadows = merged.CastShadows || castShadows;
                return;
            }
            rowIndex[row] = rows.size();
            rows.push_back( { mesh, world, row, castShadows, kind, { section } } );
        };
        // An impostor card (WP-FAR-12F) is a raster-only stand-in: a flat billboard in the TLAS would reflect and
        // shadow as a plane. UE excludes the impostor LOD from ray tracing the same way.
        for ( const MeshRenderer::StaticMeshRenderData& data : inputs.Static )
            if ( !data.ImpostorCard )
                add( data.Mesh, data.Transform, data.GpuInstance,
                     SourceOf( ~data.HiddenSubmeshes, MeshRenderer::ShadingOf( data ) ), data.CastShadows,
                     RayTracingPrimitiveKind::Static );
        // A generic record's material is its own program (a per-slot data-driven material, or a shader override
        // with no slot material): opaque, unless the record carries its own hit group with an alpha test (3D
        // text's glyph coverage, RayTracingProgramHit) - then its segments are non-opaque and their hits run that
        // test.
        for ( const MeshRenderer::GenericMeshRenderData& data : inputs.Generic )
            if ( data.VisibleInRayTracing )
            {
                add( data.Mesh, data.Transform, data.GpuInstance, GenericSectionOf( data ), data.CastShadows,
                     RayTracingPrimitiveKind::Generic );
            }

        for ( const RowRecord& record : rows )
        {
            const RayTracingSubmeshMasks masks = MasksOf( *record.MeshPtr, record.Sections );
            if ( NothingVisible( *record.MeshPtr, masks ) )
            {
                Count( out, RayTracingSkip::NothingVisible );
                continue;
            }
            const void* geometry = nullptr;
            if ( !ResolveGeometry( variants, *record.MeshPtr, masks, out, geometry ) )
                continue;
            RayTracingPrimitive& primitive = out.Primitives.emplace_back();
            primitive.Geometry             = geometry;
            primitive.World                = record.World;
            primitive.GpuSceneRow          = record.Row;
            primitive.SourceMesh           = record.MeshPtr;
            primitive.CastShadows          = record.CastShadows;
            primitive.Translucent          = AllTranslucent( record.Sections );
            primitive.Submeshes            = masks;
            primitive.Kind                 = record.Kind;
            if ( variants != nullptr && geometry == nullptr && TracesProcedurally( *record.MeshPtr ) )
            {
                primitive.ProceduralMesh = record.MeshPtr;
                primitive.Kind           = RayTracingPrimitiveKind::Procedural;
            }
            AppendSegmentRecords( *record.MeshPtr, record.Sections, primitive, out );
        }

        // ISM / foliage: the section groups of one field merge (FieldRecord); every instance is its own row and
        // TLAS instance, all sharing the field's BLAS and its one segment run.
        std::vector<FieldRecord> fields;
        for ( const MeshRenderer::InstancedMeshRenderData& data : inputs.Instanced )
        {
            if ( data.Mesh == nullptr || !data.Transforms )
                continue;
            const SectionSource section = SourceOf( ~data.HiddenSubmeshes, MeshRenderer::ShadingOf( data ) );
            const auto          same    = std::ranges::find_if( fields,
                                                                [&data]( const FieldRecord& field )
                                                                {
                                                        return field.First->Entity == data.Entity &&
                                                               field.First->Mesh == data.Mesh &&
                                                               field.First->Transforms == data.Transforms;
                                                    } );
            if ( same != fields.end() )
            {
                same->Sections.push_back( section );
                same->CastShadows = same->CastShadows || data.CastShadows;
                continue;
            }
            fields.push_back( { &data, { section }, data.CastShadows } );
        }
        for ( const FieldRecord& field : fields )
        {
            const MeshRenderer::InstancedMeshRenderData& data  = *field.First;
            const RayTracingSubmeshMasks                 masks = MasksOf( *data.Mesh, field.Sections );
            if ( NothingVisible( *data.Mesh, masks ) )
            {
                Count( out, RayTracingSkip::NothingVisible );
                continue;
            }
            // RT-FOLIAGE-BLAS / RT-FOLIAGE-LOD (RayTracingFoliage.hpp): each instance traces the shared BLAS of its
            // RT-LOD, resolved on the first instance at that level - LOD 0 included, so a field whose every
            // instance is past LOD 0 asks for no LOD-0 BLAS variant (UE: only the RT LOD's geometry is built). A
            // coarser level that does not resolve (its error kept) or has no BLAS falls back to LOD 0, the instance
            // still traced; LOD 0 not resolving skips the field's LOD-0 instances (counted once). A swaying instance
            // is handed to the wind refit. RT-LOD selection in a TLAS gather only.
            const std::vector<float> lodErrors =
                 variants != nullptr && inputs.FoliageLod != nullptr && inputs.FoliageLodErrorPerCm > 0.0f
                      ? RayTracingLodErrors( *data.Mesh, masks.Hidden )
                      : std::vector<float>{};
            std::array<const void*, kRayTracingMaxLod + 1u> lodGeometry{};
            std::array<bool, kRayTracingMaxLod + 1u>        lodResolved{};
            std::array<bool, kRayTracingMaxLod + 1u>        lodFailed{};
            const auto resolveLevel = [&]( const uint8_t lod ) -> bool
            {
                if ( !lodResolved[lod] )
                {
                    lodResolved[lod]                = true;
                    RayTracingSubmeshMasks lodMasks = masks;
                    lodMasks.Lod                    = lod;
                    const void* resolved            = nullptr;
                    if ( ResolveGeometry( variants, *data.Mesh, lodMasks, out, resolved, lod == 0u ) )
                        lodGeometry[lod] = resolved;
                    else
                        lodFailed[lod] = true;
                }
                return !lodFailed[lod];
            };
            const bool sways = variants != nullptr && data.Wind.Sways();
            // One segment run per RT-LOD: the records follow the segments of that level's BLAS.
            struct SegmentRun
            {
                uint32_t First = 0;
                uint32_t Count = 0;
                bool     Added = false;
            };
            std::array<SegmentRun, kRayTracingMaxLod + 1u> lodRuns{};
            const InstanceCullDistance    cull       = ScaledByLens( data.CullDistance, inputs.DrawDistanceScale );
            const std::vector<glm::mat4>& transforms = *data.Transforms;
            for ( std::size_t instance = 0; instance < transforms.size(); ++instance )
            {
                const uint32_t component = ComponentInstanceIndex( data.InstanceIds.get(), instance );
                if ( !KeepsInstanceAtDistance( cull, component, glm::vec3( transforms[instance][3] ),
                                               inputs.ViewOrigin ) )
                    continue;
                uint8_t lod = 0;
                if ( !lodErrors.empty() )
                {
                    const glm::vec3 origin( transforms[instance][3] );
                    lod = inputs.FoliageLod->Select( data.Entity, component, lodErrors,
                                                     glm::length( origin - inputs.ViewOrigin ),
                                                     RayTracingInstanceScale( transforms[instance] ),
                                                     inputs.FoliageLodErrorPerCm );
                }
                if ( lod > 0u && ( !resolveLevel( lod ) || lodGeometry[lod] == nullptr ) )
                    lod = 0u;
                if ( lod == 0u && !resolveLevel( 0u ) )
                    continue;
                RayTracingSubmeshMasks instanceMasks    = masks;
                instanceMasks.Lod                       = lod;
                const void*            instanceGeometry = lodGeometry[lod];
                RayTracingPrimitive& primitive = out.Primitives.emplace_back();
                primitive.Geometry             = instanceGeometry;
                primitive.World                = transforms[instance];
                primitive.GpuSceneRow          = data.FirstGpuInstance + static_cast<uint32_t>( instance );
                primitive.SourceMesh           = data.Mesh;
                primitive.CastShadows          = field.CastShadows;
                primitive.Translucent          = AllTranslucent( field.Sections );
                primitive.Submeshes            = instanceMasks;
                primitive.Kind                 = RayTracingPrimitiveKind::Instanced;
                if ( sways && instanceGeometry != nullptr )
                    primitive.Wind = { .MeshPtr  = data.Mesh,
                                       .Rest     = instanceGeometry,
                                       .Entity   = data.Entity,
                                       .Instance = component };
                if ( variants != nullptr && instanceGeometry == nullptr && TracesProcedurally( *data.Mesh ) )
                    primitive.ProceduralMesh = data.Mesh;
                SegmentRun& run = lodRuns[lod];
                if ( !run.Added )
                {
                    run.First = static_cast<uint32_t>( out.SegmentRecords.size() );
                    AppendSegmentRecords( *data.Mesh, field.Sections, primitive, out );
                    run.Count = primitive.SegmentRecordCount;
                    run.Added = true;
                }
                primitive.FirstSegmentRecord = run.First;
                primitive.SegmentRecordCount = run.Count;
            }
        }

        // GPU-instanced (the landscape grass): the sections of one producer (one Refs) merge, as an ISM field's
        // do. Its primitive has no GPU-scene row and no world of its own (each row's transform is the GPU's).
        std::vector<std::pair<const MeshRenderer::GpuInstancedRenderData*, std::vector<SectionSource>>> producers;
        for ( const MeshRenderer::GpuInstancedRenderData& data : inputs.GpuInstanced )
        {
            if ( data.Mesh == nullptr || data.Refs == nullptr || data.TraceRefs == nullptr )
                continue;
            const SectionSource section = SourceOf( ~data.HiddenSubmeshes, MeshRenderer::ShadingOf( data ) );
            const auto          same    = std::ranges::find_if( producers, [&data]( const auto& producer )
                                                                { return producer.first->Refs == data.Refs; } );
            if ( same != producers.end() )
            {
                same->second.push_back( section );
                continue;
            }
            producers.push_back( { &data, { section } } );
        }
        for ( const auto& producer : producers )
        {
            const MeshRenderer::GpuInstancedRenderData* data     = producer.first;
            const std::vector<SectionSource>&           sections = producer.second;
            const RayTracingSubmeshMasks                masks       = MasksOf( *data->Mesh, sections );
            const bool                                  castShadows = std::ranges::any_of(
                 inputs.GpuInstanced, [data]( const MeshRenderer::GpuInstancedRenderData& other )
                 { return other.Refs == data->Refs && other.CastShadows; } );
            if ( data->Path == MeshVertexPath::GrassBlade )
            {
                // A blade strip: one primitive per level (submesh b), its BLAS the level's shared one shaped by
                // the raster's blade code (GrassBladeRayTracing.hpp), its rows bucket b's instances (record b).
                const std::size_t levels = std::min<std::size_t>( data->Mesh->GetSubmeshes().size(), 64 );
                const uint64_t    all    = levels >= 64 ? ~0ull : ( ( 1ull << levels ) - 1ull );
                // BladeGeometry: [step * levels + b], step 0 standing, 1..K pressed (MeshRenderer.hpp) - the
                // pressed steps only while the view's field holds a press (RT-PRESS-LAZY): without them no pressed
                // primitive, segment run or row stride exists.
                const bool withPress = data->BladeGeometry.size() == levels * ( 1u + kRayTracingBladePressSteps );
                const std::size_t steps = withPress ? kRayTracingBladePressSteps : 0u;
                if ( data->BladeGeometry.size() != levels * ( 1u + steps ) ||
                     data->TraceBucketCapacities.size() != levels )
                {
                    Count( out, RayTracingSkip::NoGeometry );
                    continue;
                }
                for ( std::size_t b = 0; b < levels; ++b )
                {
                    const uint64_t level = 1ull << b;
                    if ( IsSubmeshHidden( masks.Hidden, b ) )
                        continue;
                    if ( data->BladeGeometry[b] == nullptr )
                    {
                        Count( out, RayTracingSkip::NoGeometry );
                        continue;
                    }
                    const auto           index     = static_cast<uint32_t>( out.Primitives.size() );
                    RayTracingPrimitive& primitive = out.Primitives.emplace_back();
                    primitive.Geometry             = data->BladeGeometry[b];
                    primitive.GpuSceneRow          = kNoGpuSceneRow;
                    primitive.SourceMesh           = data->Mesh;
                    primitive.CastShadows          = castShadows;
                    primitive.Submeshes            = { .Hidden    = masks.Hidden | ( all & ~level ),
                                                       .NonOpaque = masks.NonOpaque & level };
                    primitive.Kind                 = RayTracingPrimitiveKind::GpuInstanced;
                    AppendSegmentRecords( *data->Mesh, sections, primitive, out );
                    // DEFORM-RT-TRAMPLE: the level's pressed BLASes, each with its own segment run right after
                    // this one (RayTracingGpuInstanceSource::PressedPrimitive). A missing one, or none made (no
                    // press live): no row is pressed.
                    uint32_t pressed =
                         withPress ? static_cast<uint32_t>( out.Primitives.size() ) : kNoPressedPrimitive;
                    for ( std::size_t k = 1; k <= steps; ++k )
                        if ( data->BladeGeometry[k * levels + b] == nullptr )
                            pressed = kNoPressedPrimitive;
                    if ( pressed != kNoPressedPrimitive )
                        for ( std::size_t k = 1; k <= steps; ++k )
                        {
                            // Copied by value: emplace_back may move the rest primitive.
                            RayTracingPrimitive step = out.Primitives[index];
                            step.Geometry            = data->BladeGeometry[k * levels + b];
                            AppendSegmentRecords( *data->Mesh, sections, step, out );
                            out.Primitives.push_back( step );
                        }
                    out.GpuInstanced.push_back( { .Primitive        = index,
                                                  .Refs             = data->TraceRefs,
                                                  .Rows             = data->TraceRows,
                                                  .LevelRows        = data->TraceBucketCapacities[b],
                                                  .Record           = static_cast<uint32_t>( b ),
                                                  .RecordStride     = 1u,
                                                  .PressedPrimitive = pressed,
                                                  .BladeSize        = data->BladeSize,
                                                  .BladeBend        = data->BladeBend } );
                }
                continue;
            }
            if ( NothingVisible( *data->Mesh, masks ) )
            {
                Count( out, RayTracingSkip::NothingVisible );
                continue;
            }
            const void* geometry = nullptr;
            if ( !ResolveGeometry( variants, *data->Mesh, masks, out, geometry ) )
                continue;
            // One bucket per LOD level the producer sorted its instances into (MeshRenderer::GpuInstancedRenderData::
            // Levels; one without a chain): each level's instances are rows of the mesh's BLAS, its first record
            // (level x submesh count, GpuInstances.hpp) stating the bucket's count and first.
            const uint32_t levels =
                 data->TraceBucketCapacities.size() == data->Levels && data->Levels > 1u ? data->Levels : 1u;
            const auto submeshCount = static_cast<uint32_t>( data->Mesh->GetSubmeshes().size() );
            for ( uint32_t level = 0; level < levels; ++level )
            {
                const auto           index     = static_cast<uint32_t>( out.Primitives.size() );
                RayTracingPrimitive& primitive = out.Primitives.emplace_back();
                primitive.Geometry             = geometry;
                primitive.GpuSceneRow          = kNoGpuSceneRow;
                primitive.SourceMesh           = data->Mesh;
                primitive.CastShadows          = castShadows;
                primitive.Submeshes            = masks;
                primitive.Kind                 = RayTracingPrimitiveKind::GpuInstanced;
                if ( variants != nullptr && geometry == nullptr && TracesProcedurally( *data->Mesh ) )
                    primitive.ProceduralMesh = data->Mesh;
                AppendSegmentRecords( *data->Mesh, sections, primitive, out );
                out.GpuInstanced.push_back(
                     { .Primitive    = index,
                       .Refs         = data->TraceRefs,
                       .Rows         = data->TraceRows,
                       .LevelRows    = levels == 1u ? data->TraceRows : data->TraceBucketCapacities[level],
                       .Record       = level * submeshCount,
                       .RecordStride = std::max( submeshCount, 1u ) } );
            }
        }

        // Skinned: the per-frame dynamic BLAS fills Geometry (SelectDynamicGeometry); until then counted Skinned.
        // One section per material (MeshRenderer::SkinnedSection); the BLAS leaves out what no section draws and
        // builds a masked section's segments non-opaque.
        std::vector<SectionSource> skinnedSections;
        for ( const MeshRenderer::SkinnedMeshRenderData& data : inputs.Skinned )
        {
            RayTracingPrimitive& primitive = out.Primitives.emplace_back();
            primitive.World                = data.Transform;
            primitive.GpuSceneRow          = data.GpuInstance;
            primitive.Kind                 = RayTracingPrimitiveKind::Skinned;
            primitive.DeformedMesh         = data.Mesh;
            if ( data.Mesh == nullptr )
                continue;
            skinnedSections.clear();
            for ( const MeshRenderer::SkinnedSection& section : data.Sections )
                skinnedSections.push_back(
                     SourceOf( ~section.HiddenSubmeshes, MeshRenderer::ShadingOf( section ) ) );
            primitive.Submeshes   = MasksOf( *data.Mesh, skinnedSections );
            primitive.Translucent = AllTranslucent( skinnedSections );
            AppendSegmentRecords( *data.Mesh, skinnedSections, primitive, out );
        }
    }
    bool RayTracingGatherCullsByView( const RayTracingGatherInputs& inputs )
    {
        for ( const MeshRenderer::InstancedMeshRenderData& data : inputs.Instanced )
            if ( data.Mesh != nullptr && data.Transforms &&
                 ( data.CullDistance.Culls() || !RayTracingLodErrors( *data.Mesh, data.HiddenSubmeshes ).empty() ) )
                return true; // a distance cull, or an RT-LOD chosen by distance (RayTracingFoliage.hpp)
        return false;
    }

    namespace
    {
        // The words of MakeRayTracingSceneUnsyncedKey: each value the gather reads, bit-exact.
        struct KeyWriter
        {
            std::vector<uint64_t>& Words;

            void Value( const uint64_t value ) const
            {
                Words.push_back( value );
            }
            void Pointer( const void* pointer ) const
            {
                Words.push_back( static_cast<uint64_t>( reinterpret_cast<std::uintptr_t>( pointer ) ) );
            }
            void Float( const float value ) const
            {
                Words.push_back( std::bit_cast<uint32_t>( value ) );
            }
            void Section( const SectionSource& section ) const
            {
                Value( section.Visible );
                Pointer( section.Instance );
                Pointer( section.Surface );
                Value( ( section.Masked ? 1u : 0u ) | ( section.Translucent ? 2u : 0u ) );
                Pointer( section.ProgramHit );
            }
            // What the gather reads of a mesh: its submesh list (masks, segment runs) and its residency.
            void MeshOf( const Mesh* mesh ) const
            {
                Pointer( mesh );
                if ( mesh == nullptr )
                    return;
                Pointer( mesh->GetSubmeshes().data() );
                Value( mesh->GetSubmeshes().size() );
                Value( mesh->GetGeometry().IndexCount );
                Value( mesh->GetGeometry().IsResident() ? 1u : 0u );
            }
        };
    } // namespace

    void MakeRayTracingSceneUnsyncedKey( const RayTracingGatherInputs& inputs, const bool viewCulls,
                                         std::vector<uint64_t>& out )
    {
        out.clear();
        const KeyWriter key{ out };
        if ( viewCulls )
        {
            key.Float( inputs.ViewOrigin.x );
            key.Float( inputs.ViewOrigin.y );
            key.Float( inputs.ViewOrigin.z );
            key.Float( inputs.DrawDistanceScale );
        }
        key.Value( inputs.GpuInstanced.size() );
        for ( const MeshRenderer::GpuInstancedRenderData& data : inputs.GpuInstanced )
        {
            key.MeshOf( data.Mesh );
            key.Pointer( data.Refs );
            key.Pointer( data.TraceRefs );
            key.Value( static_cast<uint64_t>( data.Path ) );
            key.Section( SourceOf( ~data.HiddenSubmeshes, MeshRenderer::ShadingOf( data ) ) );
            key.Value( data.CastShadows ? 1u : 0u );
            key.Value( data.TraceRows );
            key.Value( data.BladeGeometry.size() );
            for ( const RayTracingGeometryResource* geometry : data.BladeGeometry )
                key.Pointer( geometry );
            for ( const glm::vec4& value : { data.BladeSize, data.BladeBend } )
                for ( int c = 0; c < 4; ++c )
                    key.Float( value[c] );
            key.Value( data.TraceBucketCapacities.size() );
            for ( const uint32_t capacity : data.TraceBucketCapacities )
                key.Value( capacity );
        }
    }
} // namespace Desert::Graphic::RayTracing

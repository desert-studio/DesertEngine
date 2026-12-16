// DesertAsset {"Kind":"Shader","Guid":"868d5347dacd45dd89e72288ea12bedd","Versions":{"SHDR":1},"Dependencies":[]}
// "Grass: Visibility Material Depth" (Engine/Graphic/VirtualGeometry/VisibilityBuffer.cpp; UE 5 Nanite's
// EmitMaterialDepth, read by the material pass's depth EQUAL test): after phase 2's raster, a full-screen triangle
// into the view's material depth (DEPTH32F of its own, cleared to 0, depth test ALWAYS + write). A pixel whose word
// is drawn and not behind the G-buffer depth (reversed-Z, CloserOrEqual: the test the resolve used to run, so a
// phase-2 mesh in front keeps its texel) writes the material depth of the section owning the word's row - a blade
// variety's row: the largest blade first row not past it (GrassRenderer's CPU ranges, ascending, below the view's
// mesh range); a mesh row: the section whose GPU rows hold it (GRASS-GPU-BASES: GrassCull's FIRSTS writes each tabled
// section's GrassMeshSectionRows into the view's setup records, the first rows ascending in the list's order), the
// value of its first row (the resolve's, Vertex_Instanced.glslh) - and every other pixel keeps 0, which no section's resolve tests EQUAL. The buffer is read as 32-bit
// words (VisibilityClear.shader's layout: header = words 0..3, pixel p = words 4 + 2p (payload), 4 + 2p + 1
// (depth)), so this program needs no 64-bit type.
Shader "VisibilityMaterialDepth"
{
    Vertex
    {
        #include <Common/FullscreenTriangle.glslh>

        void main()
        {
        	gl_Position = vec4(FullscreenTriangleNdc(), 0.0, 1.0);
        }
    }

    Fragment
    {
        #include <Common/VisibilityTiles.glslh>
        #include <Generated/Grass/Grass.glslh>

        Uniform(0) sampler PointClampSampler;
        Uniform(1) texture2D SceneDepthTexture;
        #define SceneDepthTexture sampler2D(SceneDepthTexture, PointClampSampler)

        ReadBuffer(2) Visibility
        {
        	uint Words[];
        };

        // GRASS-GPU-BASES (VisibilityBuffer::AddFrame, GrassVisibilitySections): x = the blade varieties, y = the
        // mesh sections, then the blades' first rows (ascending), then the mesh sections' GrassMeshSectionRows
        // record indices in SetupRecords (their first rows ascending in this order).
        ReadBuffer(3) Sections
        {
        	uvec4 SectionCounts;
        	uint  SectionWords[];
        };

        // The view's grass setup records (64 bytes = four uvec4 each), read as uint words - a row below 2^25 is a
        // denormal float's bits (GrassLayout.hpp GrassMeshSectionRowsGpu): record r's GrassMeshSectionRows.Rows is
        // word 4r + 4 (Base 0-1, FirstSlot 2-3, Rows 4). SectionCounts.y = 0: whatever VisibilityBuffer binds, never
        // read.
        ReadBuffer(11) SetupRecords
        {
        	uvec4 SetupWords[];
        };

        // VG-SW-RASTER: the virtual geometry's SW rows [VgRows.x, VgRows.x + VgRows.y) - row - VgRows.x is the main
        // cut's VisibleClusters row - and the tables that name the IndirectGroup resolving each (RasterBinning.shader
        // GroupOf's walk: cluster -> instance -> primitive -> lod-0 draw slot of the DAG submesh -> bin -> group).
        // VgRows.y = 0: no VG word this frame (the tables are then whatever VisibilityBuffer binds, never read).
        // Read as 32-bit words at the structs' offsets, so this program keeps no buffer-reference or 64-bit type:
        // VgVisibleCluster 16 B (Instance 0, Cluster 4), GpuSceneInstance 64 B (Primitive 48), VgCluster 64 B
        // (Dag 60), VgClusterDag 64 B (Submesh 44), GpuPrimitivePassDraws 16 B (FirstDrawSlot 0, SubmeshCount 4),
        // GpuDrawSlot 16 B (Bin 0), GpuDrawBin 32 B (Group 20) - Common/VirtualGeometry.glslh, Common/GpuScene.glslh.
        ReadBuffer(4) VgVisibleClusters
        {
        	uvec4 VgVisible[];
        };
        ReadBuffer(5) VgInstances
        {
        	uvec4 VgInstanceRows[]; // 4 per GpuSceneInstance
        };
        ReadBuffer(6) VgPrimitiveDraws
        {
        	uvec4 VgPrimitiveDraw[];
        };
        ReadBuffer(7) VgDrawSlots
        {
        	uvec4 VgDrawSlot[];
        };
        ReadBuffer(8) VgDrawBins
        {
        	uvec4 VgDrawBin[]; // 2 per GpuDrawBin
        };
        ReadBuffer(9) VgClusters
        {
        	uvec4 VgClusterRows[]; // 4 per VgCluster
        };
        ReadBuffer(10) VgDags
        {
        	uvec4 VgDagRows[]; // 4 per VgClusterDag
        };

        PushConstant PushConstants
        {
        	uvec4 VgRows;   // x first VG row, y VG rows (0: none), z primitive rows of the pass, w draw slot rows
        	uvec4 VgTables; // x bin rows, y group count of the pass
        };

        // The material depth of VG row @p row, 0 (no resolve's value) when the pass does not draw it.
        float VgMaterialDepth(const uint row)
        {
        	const uvec4 visible   = VgVisible[row - VgRows.x];
        	const uint  primitive = VgInstanceRows[4u * visible.x + 3u].x;
        	if (primitive >= VgRows.z)
        		return 0.0;
        	const uvec4 draws = VgPrimitiveDraw[primitive];
        	const uint  dag   = VgClusterRows[4u * visible.y + 3u].w;
        	const uint  sub   = VgDagRows[4u * dag + 2u].w;
        	if (sub >= draws.y)
        		return 0.0;
        	const uint slot = draws.x + sub; // lod 0, as the cut and the binning take it
        	if (slot >= VgRows.w)
        		return 0.0;
        	const uint bin = VgDrawSlot[slot].x;
        	if (bin >= VgTables.x)
        		return 0.0;
        	const uint group = VgDrawBin[2u * bin + 1u].y;
        	return group < VgTables.y ? DesertVisibilityVgMaterialDepth(group) : 0.0;
        }

        // Mesh section @p nth's rows this frame (GrassMeshSectionRows.Rows: x its first row, y the rows it was
        // given, z the view's mesh range end); a record pair past the bound records is none - given no row, its
        // first row past every row, so neither the blade rows below it nor the search take it.
        uvec4 MeshSectionRows(const uint nth)
        {
        	const uint record = SectionWords[SectionCounts.x + nth];
        	const uint count  = uint(SetupWords.length()) / 4u;
        	if (record >= count || count - record < GRASS_MESH_SECTION_RECORDS)
        		return uvec4(0xFFFFFFFFu, 0u, 0u, 0u);
        	return SetupWords[4u * record + 4u];
        }

        // The material depth of grass row @p row, 0 (no resolve's value) when no section was given it.
        float GrassMaterialDepth(const uint row)
        {
        	const uint blades = SectionCounts.x;
        	const uint meshes = SectionCounts.y;
        	if (meshes != 0u && row >= MeshSectionRows(0u).x)
        	{
        		// The last mesh section whose first row is not past `row` (a section given no row shares its first
        		// row with the next, which then owns it).
        		uint low  = 0u;
        		uint high = meshes - 1u;
        		while (low < high)
        		{
        			const uint middle = (low + high + 1u) >> 1u;
        			if (MeshSectionRows(middle).x <= row)
        				low = middle;
        			else
        				high = middle - 1u;
        		}
        		const uvec4 rows = MeshSectionRows(low);
        		if (row - rows.x >= rows.y || row >= rows.z)
        			return 0.0;
        		return DesertVisibilityMaterialDepth(rows.x);
        	}
        	if (blades == 0u || row < SectionWords[0])
        		return 0.0;
        	// The last blade variety whose first row is not past `row`.
        	uint low  = 0u;
        	uint high = blades - 1u;
        	while (low < high)
        	{
        		const uint middle = (low + high + 1u) >> 1u;
        		if (SectionWords[middle] <= row)
        			low = middle;
        		else
        			high = middle - 1u;
        	}
        	return DesertVisibilityMaterialDepth(SectionWords[low]);
        }

        void main()
        {
        	const ivec2 pixel = ivec2(gl_FragCoord.xy);
        	if (uint(pixel.x) >= Words[0] || uint(pixel.y) >= Words[1] || (SectionCounts.x + SectionCounts.y == 0u && VgRows.y == 0u))
        		discard;
        	const uint word      = 4u + 2u * (uint(pixel.y) * Words[0] + uint(pixel.x));
        	const uint payload   = Words[word];
        	const uint depthBits = Words[word + 1u];
        	// A word of 0 is nothing drawn (Common/VisibilityBuffer.glslh, VisibilityClassify.shader's test).
        	if (depthBits == 0u && payload == 0u)
        		discard;
        	if (uintBitsToFloat(depthBits) < texelFetch(SceneDepthTexture, pixel, 0).r)
        		discard; // a nearer surface holds the pixel
        	const uint row = payload >> 7u; // kVisTriangleBits
        	// A VG SW row resolves by its IndirectGroup's draw (VgMaterialDepth), never by a grass section.
        	if (VgRows.y != 0u && row >= VgRows.x && row - VgRows.x < VgRows.y)
        	{
        		const float vgDepth = VgMaterialDepth(row);
        		if (vgDepth == 0.0)
        			discard;
        		gl_FragDepth = vgDepth;
        		return;
        	}
        	const float grassDepth = GrassMaterialDepth(row);
        	if (grassDepth == 0.0)
        		discard;
        	gl_FragDepth = grassDepth;
        }
    }
}

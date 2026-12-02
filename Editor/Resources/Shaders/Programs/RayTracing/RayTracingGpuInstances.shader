// DesertAsset {"Kind":"Shader","Guid":"a1e8438cb2974f95ab07bf109bd52564","Versions":{"SHDR":1},"Dependencies":[]}
// THE GPU-WRITTEN TLAS ROWS (RayTracingSceneRenderer.hpp, RayTracingGpuInstanceRows; UE RayTracingInstanceBufferUtil's
// GPU instance copy): one thread per row a GPU-instanced source reserved. A row under the drawn count becomes a
// VkAccelerationStructureInstanceKHR of the instance the producer generated - its transform the very mat4 the
// raster's vertex stage reads (InstanceTransforms), its count the indexed-indirect record GrassFinalize wrote; a
// row past it is inactive (every word 0: mask 0 and no BLAS, UE does the same).
// DEFORM-RT-TRAMPLE (UE: the ray-tracing geometry takes the same WPO/deformation the raster evaluates, never a copy
// of its own): a grass blade source (PressSteps > 0) reads the view's deformation field at each row's root with the
// raster's own read (Deformation/DeformationFieldTrample.glslh), only inside the field's trampled box. A pressed row
// instances the level's pressed BLAS of the nearest step (GrassBladeRayTracing.hpp) through the affine map that
// takes that blade-space blade onto BladeCurveAt's curve of THIS instance and press (Mesh/Surface/GrassBlade.glslh):
// across = the instance's own width axis, up = its up scaled to the pressed rise, forward = the pressed tip - the
// raster's laid blade but for the curve's power, which is the step's. No BLAS is built for it: the rows move.
Shader "RayTracingGpuInstances"
{
    Compute
    {
        LocalSize(64, 1, 1);

        ReadBuffer(0) Transforms
        {
            mat4 InstanceTransforms[]; // the producer's instances, GpuInstanceRefs::Instances
        };

        ReadBuffer(1) Args
        {
            uint Arguments[]; // GpuInstances.hpp: header, 5 words per indexed-indirect record, 4 per bucket
        };

        // GRASS-VIEW-LAW-1: the producer's ids (GpuInstanceRefs::Ids: per drawn slot its row of Transforms) when
        // Levels' bit 31 is set - grass's full list, its rows of Instances (GrassCull.shader CullInstance); else Transforms
        // bound as a stand-in, never read (the slot is the row).
        ReadBuffer(3) Ids
        {
            uint InstanceIds[];
        };

        // The view's deformation field (FrameGraphRefs.hpp DeformationFieldReads; System.Black and zero levels where
        // the view has none: every read answers "untouched").
        Uniform sampler DeformationFieldSampler;
        Uniform(4) texture2D DeformHeight0;
        Uniform(5) texture2D DeformHeight1;
        Uniform(6) texture2D DeformDetail0;
        Uniform(7) texture2D DeformDetail1;
        ReadBuffer(8) DeformationParams
        {
            ivec4 FieldWindows; // Deformation::DeformationFieldParamsGpu: xy level 0's minimum cell, zw level 1's
            vec4  FieldLevels;  // x, y: texel (cm) of level 0, 1; z, w: their resolution (0: no field)
        };

        Buffer(2) TlasRows
        {
            uint TlasRowWords[]; // 16 words per VkAccelerationStructureInstanceKHR
        };

        PushConstant PushConstants
        {
            vec4  BladeSize;     // a blade source's GrassBladeShapeData Size (Height cm, Stiffness, Curvature, cards)
            vec4  BladeBend;     // its Bend (CurvatureSpread, BendSpread, TrampledLength)
            vec4  TrampleWindow; // the field's trampled box: world X, Z minimum (xy), maximum (zw); min > max: none
            uvec4 PressLo;       // pressed BLAS k + 1's device address, low words (step k + 1 of PressSteps)
            uvec4 PressHi;       // and high words
            uint RowBase;      // the producer's first row (every level of it names the same)
            uint Rows;         // the rows its levels share (its row budget: each instance is in one level only)
            uint Record;       // the record stating the drawn count (instanceCount) and first instance
            uint IndexAndMask; // customIndex:24 | mask:8
            uint SbtAndFlags;  // sbtOffset:24 | flags:8
            uint AddressLo;    // the BLAS device address
            uint AddressHi;
            uint Levels;       // bits 0-15: the producer's traced levels; 16-30: the records from one level's
                               // first to the next's; bit 31: Ids holds each slot's row of Transforms
            uint ArgsWord;     // the source's first word of Arguments (a pooled producer's range)
            uint PressSteps;   // a grass blade source's pressed BLASes (0: not one, its rows are never pressed)
            uint PressSbtStride; // pressed BLAS k + 1's segment run = SbtAndFlags + (k + 1) * PressSbtStride: its
                                 // own records, so a hit on a pressed row reads the pressed blade's normals
        };

        #include <Mesh/Surface/GrassBlade.glslh>
        #include <Deformation/DeformationFieldTrample.glslh>

        // A pressed blade row: @p world the instance's transform is replaced by the fit of the pressed BLAS @p step
        // and its address returned through @p lo, @p hi. False: the row stands (outside the box, no press, or a
        // degenerate fit) and keeps the shared BLAS and its own transform.
        bool PressedRow( inout mat4 world, out uint lo, out uint hi, out uint sbt )
        {
            lo  = 0u;
            hi  = 0u;
            sbt = SbtAndFlags;
            const vec3 root = world[3].xyz;
            if ( PressSteps == 0u || root.x < TrampleWindow.x || root.z < TrampleWindow.y ||
                 root.x > TrampleWindow.z || root.z > TrampleWindow.w )
                return false;
            const vec3 trample = DeformationFieldTrampleFrom( DeformHeight0, DeformHeight1, DeformDetail0,
                                                              DeformDetail1, DeformationFieldSampler, FieldWindows,
                                                              FieldLevels, root );
            if ( trample.z <= 0.0 )
                return false;
            const uint steps = min( PressSteps, 4u );
            // The instance's curve at its own press (no wind: the TLAS is static).
            const BladeCurve here = BladeCurveAt( BladeSize, BladeBend, world, vec4( 0.0 ), vec4( 0.0 ), vec4( 0.0 ),
                                                  vec2( 0.0 ), trample );
            // The step: the one whose curve POWER is nearest the instance's. The fit below maps the root, the rise,
            // the tip and the width exactly, so the power is the only shape left to differ - and a step picked by the
            // nearest press instead carries the median blade's power (GrassBladeRayTracingModel), off by the
            // instance's own bend draw: its laid surface sits up to centimetres above or below the raster's along
            // the blade's slope, and a shadow ray from the raster's blade starts under its own traced copy (laid
            // blades darkened by themselves). Step k's power is mix( standing median, 1, k / steps )
            // (BladeCurveAt), linear in k.
            const float median = BladeCurveAt( BladeSize, BladeBend, GrassBladeRayTracingModel(), vec4( 0.0 ),
                                               vec4( 0.0 ), vec4( 0.0 ), vec2( 0.0 ), vec3( 0.0 ) )
                                      .Bend;
            const float share  = median > 1.0 + 1e-4 ? ( median - here.Bend ) / ( median - 1.0 ) : trample.z;
            const uint  step   = clamp( uint( round( clamp( share, 0.0, 1.0 ) * float( steps ) ) ), 1u, steps );
            // The pressed BLAS's curve in blade space (BladeCurveAt of the ray tracer's identity instance, press
            // step / steps along +Z).
            const BladeCurve blas = BladeCurveAt(
                 BladeSize, BladeBend, GrassBladeRayTracingModel(), vec4( 0.0 ), vec4( 0.0 ), vec4( 0.0 ),
                 vec2( 0.0 ), vec3( 0.0, 0.0, GrassBladeRayTracingPress( step, steps ) ) );
            if ( blas.Tip.z < 1e-4 || blas.Rise < 1e-4 )
                return false;
            world[1] = vec4( here.Up * ( here.Rise / blas.Rise ), 0.0 );
            world[2] = vec4( here.Tip / blas.Tip.z, 0.0 );
            lo       = PressLo[step - 1u];
            hi       = PressHi[step - 1u];
            sbt      = SbtAndFlags + step * PressSbtStride;
            return ( lo | hi ) != 0u;
        }

        // GRASS-ROWS-TLAS (UE: the ray-tracing instances are the ones the GPU kept, never the raster's capacity):
        // the drawn count of the producer's traced level @p level (its record at level x stride).
        uint LevelDrawn( uint level, uint stride )
        {
            return Arguments[ArgsWord + 4u + level * stride * 5u + 1u];
        }

        // Row @p row of the TLAS: the instance at @p slot of the producer's list.
        void WriteInstance( uint row, uint slot )
        {
            const uint word = row * 16u;
            uint at    = ( Levels >> 31u ) != 0u ? InstanceIds[slot] : slot;
            mat4 world = InstanceTransforms[at];
            uint addressLo = AddressLo;
            uint addressHi = AddressHi;
            mat4 pressed   = world;
            uint sbt       = SbtAndFlags;
            uint pressedLo, pressedHi, pressedSbt;
            if ( PressedRow( pressed, pressedLo, pressedHi, pressedSbt ) )
            {
                world     = pressed;
                addressLo = pressedLo;
                addressHi = pressedHi;
                sbt       = pressedSbt;
            }
            for ( uint r = 0u; r < 3u; ++r )
                for ( uint c = 0u; c < 4u; ++c )
                    TlasRowWords[word + r * 4u + c] = floatBitsToUint( world[c][r] ); // row-major 3x4
            TlasRowWords[word + 12u] = IndexAndMask;
            TlasRowWords[word + 13u] = sbt;
            TlasRowWords[word + 14u] = addressLo;
            TlasRowWords[word + 15u] = addressHi;
        }

        // Thread i of a level: its i-th drawn instance, at the row after every drawn instance of the producer's
        // traced levels before it (the levels share Rows in level order). The lead - the lowest traced level - also
        // makes every row past the producer's drawn ones inactive (every word 0: mask 0, no BLAS).
        void main()
        {
            const uint i = gl_GlobalInvocationID.x;
            if ( i >= Rows )
                return;
            const uint traced = Levels & 0xFFFFu;
            const uint stride = max( ( Levels >> 16u ) & 0x7FFFu, 1u );
            const uint level  = Record / stride;
            const uint record = ArgsWord + 4u + Record * 5u;
            const bool lead   = level == uint( findLSB( traced ) );
            // A level's threads past its drawn count have no row of their own: only the lead's zero the tail.
            if ( !lead && i >= Arguments[record + 1u] )
                return;
            uint before = 0u;
            uint filled = 0u;
            for ( uint l = 0u; l < 16u; ++l )
            {
                if ( ( traced & ( 1u << l ) ) == 0u )
                    continue;
                const uint drawn = LevelDrawn( l, stride );
                if ( l < level )
                    before += drawn;
                filled += drawn;
            }
            if ( i < Arguments[record + 1u] && before + i < Rows )
                WriteInstance( RowBase + before + i, Arguments[record + 4u] + i );
            if ( lead && i >= filled )
                for ( uint w = 0u; w < 16u; ++w )
                    TlasRowWords[( RowBase + i ) * 16u + w] = 0u;
        }
    }
}

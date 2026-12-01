// DesertAsset {"Kind":"Shader","Guid":"2686eb259ebf477b9f303d564c993953","Versions":{"SHDR":1},"Dependencies":[]}
Shader "WaterFlowSplat"
{
    Compute
    {
        // THE FLOW'S GRID (WATER-SUPREME, Water/WaterFlowField.glslh; "Water: Flow", second pass): every live particle
        // adds its column - depth over the texel's area, that x its velocity, that x its turbulence - bilinearly into
        // the four nearest texel centres of each level that holds it, by integer atomics into WaterFlowGrid (cleared by
        // the graph before this pass). Level 1 is skipped where level 0 alone answers WaterFlowSample.
        LocalSize(64, 1, 1);

        #define WATER_FLOW_FIELD_NO_BINDINGS
        #define WATER_FLOW_NO_SAMPLE
        #define WATER_FLOW_SOLVER
        #include <Generated/Water/WaterFlowField.glslh>
        Uniform(0) WaterFlowWindowUB { DESERT_WaterFlowWindow_MEMBERS };
        #include <Water/WaterFlowField.glslh>

        layout( std430, binding = 1 ) readonly buffer WaterFlowParticles
        {
            WaterFlowParticle FlowParticles[];
        };
        layout( std430, binding = 4 ) buffer WaterFlowGrid
        {
            uint FlowGrid[];
        };

        // Level 1 carries a point only where WaterFlowSample still reads it: outside level 0's trusted, fully blended
        // interior, widened by the coarse level's own reach (Resolve's 3x3 tent, the bilinear read, the solver's
        // differencing: six level-1 texels).
        const float kFlowCoarseReachTexels = 6.0;

        void SplatLevel( int level, vec2 worldXZ, float volume, vec2 velocity, float turbulence )
        {
            const vec4  w      = FlowLevel( level );
            const float column = volume * w.z * w.z; // cm of depth over one texel of this level
            const vec2  t      = FlowTexelCoord( level, worldXZ ) - 0.5;
            const vec2  i      = floor( t );
            const vec2  f      = t - i;
            const int   n      = FlowSize();
            for ( int k = 0; k < 4; ++k )
            {
                const ivec2 ij = ivec2( i ) + ivec2( k & 1, k >> 1 );
                if ( any( lessThan( ij, ivec2( 0 ) ) ) || any( greaterThanEqual( ij, ivec2( n ) ) ) )
                    continue;
                const float weight = ( ( k & 1 ) != 0 ? f.x : 1.0 - f.x ) * ( ( k >> 1 ) != 0 ? f.y : 1.0 - f.y );
                const float depth  = column * weight;
                if ( depth <= 0.0 )
                    continue;
                atomicAdd( FlowGrid[FlowGridIndex( level, ij, 0 )], FlowFixed( depth ) );
                atomicAdd( FlowGrid[FlowGridIndex( level, ij, 1 )], FlowFixed( depth * velocity.x ) );
                atomicAdd( FlowGrid[FlowGridIndex( level, ij, 2 )], FlowFixed( depth * velocity.y ) );
                atomicAdd( FlowGrid[FlowGridIndex( level, ij, 3 )], FlowFixed( depth * turbulence ) );
            }
        }

        void main()
        {
            const uint index = gl_GlobalInvocationID.x;
            if ( index >= FlowCounts.y )
                return;
            const WaterFlowParticle particle = FlowParticles[index];
            const float volume = particle.PositionVolume.w;
            if ( volume <= 0.0 )
                return;
            const vec2  worldXZ    = particle.PositionVolume.xz;
            const vec2  velocity   = particle.VelocityAge.xy;
            const float turbulence = particle.VelocityAge.z;

            const float inside0 = FlowInsideTexels( 0, worldXZ );
            if ( inside0 >= -1.0 )
                SplatLevel( 0, worldXZ, volume, velocity, turbulence );
            const float coarseInset = kFlowEdgeTexels + WATER_FLOW_BLEND_TEXELS
                                    + kFlowCoarseReachTexels * FlowLevel1.w / max( FlowLevel0.w, 1.0e-3 );
            if ( inside0 < coarseInset && FlowInsideTexels( 1, worldXZ ) >= -1.0 )
                SplatLevel( 1, worldXZ, volume, velocity, turbulence );
        }
    }
}

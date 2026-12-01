// DesertAsset {"Kind":"Shader","Guid":"02b90380a78e4461ba39d34ca28bd267","Versions":{"SHDR":1},"Dependencies":[]}
Shader "WaterFlowResolve"
{
    Compute
    {
        // THE FLOW'S ATLAS (WATER-SUPREME, Water/WaterFlowField.glslh; "Water: Flow", third pass; dispatch
        // (Size / 8, Size / 8, levels)): every texel of every level turns the particles' grid into the column the world
        // reads - a 3x3 tent of the sums (the particle noise), depth, velocity = momentum / depth, the carried
        // turbulence - and adds the whitewater of a hydraulic jump: where the flow upstream shoots (Froude > 1) and here
        // it no longer does, the water breaks (rapids, the foot of a fall, the wake behind a stone). A dry texel under an
        // obstacle's footprint holds a ghost column - the depth and current just outside its nearer side face, the
        // whole footprint deep (the particles are pushed out of all of it) - so the water around a hull or a floe stays
        // one surface instead of a hole, and what floats there feels the river's current, never its own velocity echoed
        // back (the buoyancy's drag pulls a body to the flow under it: an echo would hold it still).
        LocalSize(8, 8, 1);

        #define WATER_FLOW_FIELD_NO_BINDINGS
        #define WATER_FLOW_NO_SAMPLE
        #define WATER_FLOW_SOLVER
        #include <Generated/Water/WaterFlowField.glslh>
        Uniform(0) WaterFlowWindowUB { DESERT_WaterFlowWindow_MEMBERS };
        #include <Water/WaterFlowField.glslh>

        layout( std430, binding = 4 ) readonly buffer WaterFlowGrid
        {
            uint FlowGrid[];
        };
        layout( binding = 5, rgba16f ) restrict writeonly uniform image2DArray WaterFlowAtlasTarget;
        layout( std430, binding = 6 ) readonly buffer WaterFlowObstacles
        {
            WaterFlowObstacleRow FlowObstacles[];
        };

        // The texel's sums (depth, x momentum, z momentum, depth * turbulence); 0 outside the level.
        vec4 GridSums( int level, ivec2 ij )
        {
            const int n = FlowSize();
            if ( any( lessThan( ij, ivec2( 0 ) ) ) || any( greaterThanEqual( ij, ivec2( n ) ) ) )
                return vec4( 0.0 );
            return vec4( FlowUnfixed( FlowGrid[FlowGridIndex( level, ij, 0 )] ),
                         FlowUnfixed( FlowGrid[FlowGridIndex( level, ij, 1 )] ),
                         FlowUnfixed( FlowGrid[FlowGridIndex( level, ij, 2 )] ),
                         FlowUnfixed( FlowGrid[FlowGridIndex( level, ij, 3 )] ) );
        }

        float Froude( vec2 velocity, float depth, float gravity )
        {
            return length( velocity ) / sqrt( gravity * max( depth, 1.0e-3 ) );
        }

        // Whether an obstacle's footprint (its local X/Z at its own centre height) covers worldXZ; on a hit the world
        // XZ normal out of its nearer side face and how deep inside it worldXZ lies (cm).
        bool ObstacleUnder( vec2 worldXZ, out vec2 normalXZ, out float depthCm )
        {
            normalXZ = vec2( 0.0 );
            depthCm  = 0.0;
            for ( uint o = 0u; o < FlowCounts.z; ++o )
            {
                const WaterFlowObstacleRow row = FlowObstacles[o];
                if ( FlowObstacleHit( row.Centre.xyz, row.HalfExtent.xyz, row.Rotation,
                                      vec3( worldXZ.x, row.Centre.y, worldXZ.y ), normalXZ, depthCm ) )
                {
                    return true;
                }
            }
            return false;
        }

        void main()
        {
            const ivec2 ij    = ivec2( gl_GlobalInvocationID.xy );
            const int   level = int( gl_GlobalInvocationID.z );
            const int   n     = FlowSize();
            if ( ij.x >= n || ij.y >= n || level >= WATER_FLOW_LEVELS )
                return;
            const float gravity = FlowStep.z;

            vec4 sums = vec4( 0.0 );
            for ( int dy = -1; dy <= 1; ++dy )
                for ( int dx = -1; dx <= 1; ++dx )
                    sums += float( ( 2 - abs( dx ) ) * ( 2 - abs( dy ) ) ) / 16.0 * GridSums( level, ij + ivec2( dx, dy ) );

            const float depth = sums.x;
            if ( depth >= kFlowDryCm )
            {
                const vec2  velocity = sums.yz / depth;
                const float carried  = sums.w / depth;
                // One texel against the flow: does the water arrive shooting?
                const float speed = length( velocity );
                const ivec2 up    = speed > 1.0e-3 ? ij - ivec2( round( velocity / speed ) ) : ij;
                const vec4  upSums = GridSums( level, up );
                const vec2  upVelocity = upSums.x >= kFlowDryCm ? upSums.yz / upSums.x : vec2( 0.0 );
                const float jump = clamp( Froude( upVelocity, upSums.x, gravity ) - 1.0, 0.0, 1.0 )
                                 * clamp( 1.0 - Froude( velocity, depth, gravity ), 0.0, 1.0 );
                const float turbulence = clamp( max( carried, jump ), 0.0, 1.0 );
                imageStore( WaterFlowAtlasTarget, ivec3( ij, level ), vec4( depth, velocity, turbulence ) );
                return;
            }

            const vec4 window  = FlowLevel( level );
            const vec2 worldXZ = window.xy + ( vec2( ij ) + 0.5 ) * window.w;
            vec2  faceNormal;
            float faceDepth;
            if ( FlowCounts.z > 0u && ObstacleUnder( worldXZ, faceNormal, faceDepth ) )
            {
                // The water outside the nearer side face: the 3x3 texels centred two texels beyond it (the
                // particles' push-out leaves the face's own texel dry); depth averaged, velocity = momentum / depth.
                const vec2  outside  = worldXZ + faceNormal * ( faceDepth + 2.0 * window.w );
                const ivec2 outIJ    = ivec2( floor( ( outside - window.xy ) * window.z ) );
                vec3        wetSums  = vec3( 0.0 );
                float       wetCount = 0.0;
                for ( int dy = -1; dy <= 1; ++dy )
                    for ( int dx = -1; dx <= 1; ++dx )
                    {
                        const vec4 s = GridSums( level, outIJ + ivec2( dx, dy ) );
                        if ( s.x >= kFlowDryCm )
                        {
                            wetSums += s.xyz;
                            wetCount += 1.0;
                        }
                    }
                if ( wetCount > 0.0 )
                {
                    imageStore( WaterFlowAtlasTarget, ivec3( ij, level ),
                                vec4( wetSums.x / wetCount, wetSums.yz / wetSums.x, 0.0 ) );
                    return;
                }
            }
            imageStore( WaterFlowAtlasTarget, ivec3( ij, level ), vec4( 0.0 ) );
        }
    }
}

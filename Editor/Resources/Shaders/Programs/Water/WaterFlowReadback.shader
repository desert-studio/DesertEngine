// DesertAsset {"Kind":"Shader","Guid":"7d4c19e2a85b4f0e9b316ac2f05d8e71","Versions":{"SHDR":1},"Dependencies":[]}
Shader "WaterFlowReadback"
{
    Compute
    {
        // THE FLOW'S CPU MIRROR (WATER-SUPREME, Water::WaterFlowReadback; "Water: Flow", fifth pass; dispatch
        // (side / 8, side / 8, levels)): the step's atlas boxed down to side x side per level, so buoyancy and the
        // gameplay queries read the same columns the surface draws. The side is the buffer's (the C++ sizes it, one
        // source): side = sqrt(rows / levels), each texel the box of div x div atlas texels, div = atlas side / side.
        // Depth is the box mean, the velocity the depth-weighted mean (a dry texel does not slow the box), the
        // turbulence the box mean. Row index = (level * side + z) * side + x, as WaterFlowReadback::Texels.
        LocalSize(8, 8, 1);

        #extension GL_EXT_samplerless_texture_functions : require // texelFetch / textureSize, no sampler
        #include <Water/WaterFlowContract.glslh>

        layout( set = 0, binding = 7 ) uniform texture2DArray WaterFlowTexture; // this step's atlas (Resolve)
        layout( std430, binding = 8 ) restrict buffer WaterFlowReadbackBuffer
        {
            vec4 FlowReadback[];
        };

        void main()
        {
            const uint side  = uint( sqrt( float( uint( FlowReadback.length() ) / uint( WATER_FLOW_LEVELS ) ) ) + 0.5 );
            const ivec2 ij    = ivec2( gl_GlobalInvocationID.xy );
            const int   level = int( gl_GlobalInvocationID.z );
            if ( side == 0u || ij.x >= int( side ) || ij.y >= int( side ) || level >= WATER_FLOW_LEVELS )
                return;
            const int div = max( textureSize( WaterFlowTexture, 0 ).x / int( side ), 1 );

            float depth      = 0.0;
            vec2  momentum   = vec2( 0.0 );
            float turbulence = 0.0;
            for ( int y = 0; y < div; ++y )
                for ( int x = 0; x < div; ++x )
                {
                    const vec4 texel = texelFetch( WaterFlowTexture, ivec3( ij * div + ivec2( x, y ), level ), 0 );
                    depth += texel.x;
                    momentum += texel.x * texel.yz;
                    turbulence += texel.w;
                }
            const float count    = float( div * div );
            const vec2  velocity = depth > 0.0 ? momentum / depth : vec2( 0.0 );
            FlowReadback[( uint( level ) * side + uint( ij.y ) ) * side + uint( ij.x )] =
                 vec4( depth / count, velocity, turbulence / count );
        }
    }
}

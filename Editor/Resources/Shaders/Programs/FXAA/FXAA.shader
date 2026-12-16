// DesertAsset {"Kind":"Shader","Guid":"0b8c0b888307fc59733a35328241c38c","Versions":{"SHDR":1},"Dependencies":[]}
Shader "FXAA"
{
    Fragment
    {
        // FXAA (Fast Approximate Anti-Aliasing), the classic compact luma-based variant. Runs on the pre-exposed
        // HDR scene colour at the render extent, before any upscale (GRASS-COVERAGE D9, SceneRenderer::
        // AddFrameTemporal): every tap is encoded by PostAAEncode, the result decoded by PostAADecode
        // (Programs/FXAA/PostAAEncoding.glslh). Texel size is derived from textureSize() - no UB needed. A
        // post-process-only technique (no MSAA, no motion vectors).
        #include <Programs/FXAA/PostAAEncoding.glslh>

        In(0)  vec2 v_TexCoord;
        // Shared sampler states (UE's shared samplers): the input below is a separate texture read through this
        // one, bound by the pass; clamped, so a tap past the frame's border reads the border, not the far side.
        Uniform(0) sampler LinearClampSampler;
        Uniform(2) texture2D SceneColorTexture;
        Out(0) vec4 oColor;

        #define FXAA_SPAN_MAX   8.0
        #define FXAA_REDUCE_MUL (1.0 / 8.0)
        #define FXAA_REDUCE_MIN (1.0 / 128.0)

        float luma( vec3 c )
        {
            return dot( c, vec3( 0.299, 0.587, 0.114 ) );
        }

        // One encoded tap at @p uv.
        vec3 Tap( vec2 uv )
        {
            return PostAAEncode( texture( sampler2D( SceneColorTexture, LinearClampSampler ), uv ).rgb );
        }

        void main()
        {
            vec2 inverseVP = 1.0 / vec2( textureSize( sampler2D( SceneColorTexture, LinearClampSampler ), 0 ) );

            const vec4 centre = texture( sampler2D( SceneColorTexture, LinearClampSampler ), v_TexCoord );
            vec3 rgbM  = PostAAEncode( centre.rgb );
            vec3 rgbNW = Tap( v_TexCoord + vec2( -1.0, -1.0 ) * inverseVP );
            vec3 rgbNE = Tap( v_TexCoord + vec2(  1.0, -1.0 ) * inverseVP );
            vec3 rgbSW = Tap( v_TexCoord + vec2( -1.0,  1.0 ) * inverseVP );
            vec3 rgbSE = Tap( v_TexCoord + vec2(  1.0,  1.0 ) * inverseVP );

            float lumaNW = luma( rgbNW );
            float lumaNE = luma( rgbNE );
            float lumaSW = luma( rgbSW );
            float lumaSE = luma( rgbSE );
            float lumaM  = luma( rgbM );

            float lumaMin = min( lumaM, min( min( lumaNW, lumaNE ), min( lumaSW, lumaSE ) ) );
            float lumaMax = max( lumaM, max( max( lumaNW, lumaNE ), max( lumaSW, lumaSE ) ) );

            // Edge direction.
            vec2 dir;
            dir.x = -( ( lumaNW + lumaNE ) - ( lumaSW + lumaSE ) );
            dir.y =  ( ( lumaNW + lumaSW ) - ( lumaNE + lumaSE ) );

            float dirReduce = max( ( lumaNW + lumaNE + lumaSW + lumaSE ) * ( 0.25 * FXAA_REDUCE_MUL ), FXAA_REDUCE_MIN );
            float rcpDirMin = 1.0 / ( min( abs( dir.x ), abs( dir.y ) ) + dirReduce );
            dir = clamp( dir * rcpDirMin, vec2( -FXAA_SPAN_MAX ), vec2( FXAA_SPAN_MAX ) ) * inverseVP;

            vec3 rgbA = 0.5 * ( Tap( v_TexCoord + dir * ( 1.0 / 3.0 - 0.5 ) ) +
                                Tap( v_TexCoord + dir * ( 2.0 / 3.0 - 0.5 ) ) );
            vec3 rgbB = rgbA * 0.5 + 0.25 * ( Tap( v_TexCoord + dir * -0.5 ) + Tap( v_TexCoord + dir * 0.5 ) );

            float lumaB = luma( rgbB );
            // The scene colour's alpha passes through: FXAA filters the colour only.
            if ( lumaB < lumaMin || lumaB > lumaMax )
                oColor = vec4( PostAADecode( rgbA ), centre.a );
            else
                oColor = vec4( PostAADecode( rgbB ), centre.a );
        }
    }

    Vertex
    {
        #include <Common/FullscreenTriangle.glslh>

        Out(0) vec2 v_TexCoord;

        void main()
        {
            v_TexCoord  = FullscreenTriangleUV();
            gl_Position = vec4(FullscreenTriangleNdc(), 0.0, 1.0);
        }
    }
}

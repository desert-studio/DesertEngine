// DesertAsset {"Kind":"Shader","Guid":"c9cec12e730bf5c878453552ce30f594","Versions":{"SHDR":1},"Dependencies":[]}
Shader "SMAABlend"
{
    Fragment
    {
        // SMAA pass 3: neighborhood blending. Reads the encoded scene colour (SMAAEncode) + the blend-weights
        // texture and writes the anti-aliased scene colour, decoded (Programs/FXAA/PostAAEncoding.glslh
        // PostAADecode) - the scene colour again, at the render extent, before any upscale (GRASS-COVERAGE D9).
        // The one sampler state of every input below (separate textures); Common/SMAA.glslh samples through it.
        Uniform(6) sampler LinearClampSampler;
        #include <Common/SMAA.glslh>
        #include <Programs/FXAA/PostAAEncoding.glslh>

        In(0)  vec2 v_TexCoord;
        Uniform(2) texture2D ColorTexture;
        Uniform(3) texture2D BlendTexture;
        Uniform(4) texture2D EdgesTexture; // DIAGNOSTIC only
        Uniform(5) texture2D AreaTexture;  // DIAGNOSTIC only
        Out(0) vec4 oColor;

        // DIAGNOSTIC: 1 = grayscale blend-weight magnitude (x4); 0 = normal SMAA output.
        #define SMAA_DEBUG_VIEW 0

        void main()
        {
            vec2 ts      = vec2( textureSize( sampler2D( ColorTexture, LinearClampSampler ), 0 ) );
            vec4 metrics = vec4( 1.0 / ts, ts );

        #if SMAA_DEBUG_VIEW
            vec4  w    = texture( sampler2D( BlendTexture, LinearClampSampler ), v_TexCoord );          // blend weights
            float wmag = ( w.r + w.g + w.b + w.a );
            oColor = vec4( vec3( min( wmag * 4.0, 1.0 ) ), 1.0 );
            return;
        #else
            const vec4 blended = SMAANeighborhoodBlending( ColorTexture, BlendTexture, v_TexCoord, metrics );
            oColor             = vec4( PostAADecode( blended.rgb ), blended.a );
        #endif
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

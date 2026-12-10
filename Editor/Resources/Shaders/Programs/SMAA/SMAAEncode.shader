// DesertAsset {"Kind":"Shader","Guid":"792606f027524bca97100b30c1a4b067","Versions":{"SHDR":1},"Dependencies":[]}
Shader "SMAAEncode"
{
    Fragment
    {
        // SMAA pass 0 (GRASS-COVERAGE D9): the pre-exposed HDR scene colour at the render extent, encoded by
        // PostAAEncode (Programs/FXAA/PostAAEncoding.glslh) into the [0, 1) values the edge detection's luma
        // threshold and the neighbourhood blend were written for; SMAABlend decodes its result. Alpha passes through.
        #include <Programs/FXAA/PostAAEncoding.glslh>

        Uniform(3) sampler LinearClampSampler;
        Uniform(2) texture2D SceneColorTexture;
        Out(0) vec4 oColor;

        void main()
        {
            const vec4 c = texelFetch( sampler2D( SceneColorTexture, LinearClampSampler ), ivec2( gl_FragCoord.xy ), 0 );
            oColor = vec4( PostAAEncode( c.rgb ), c.a );
        }
    }

    Vertex
    {
        #include <Common/FullscreenTriangle.glslh>

        void main()
        {
            gl_Position = vec4(FullscreenTriangleNdc(), 0.0, 1.0);
        }
    }
}

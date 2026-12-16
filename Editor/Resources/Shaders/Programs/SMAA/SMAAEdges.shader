// DesertAsset {"Kind":"Shader","Guid":"6ad853a043fe5bd0b7648f4d24d54bec","Versions":{"SHDR":1},"Dependencies":[]}
Shader "SMAAEdges"
{
    Fragment
    {
        // SMAA pass 1: luma edge detection. Reads the encoded scene colour (SMAAEncode, PostAAEncode); writes
        // 2-channel edges into .rg.
        // The one sampler state of every input below (separate textures); Common/SMAA.glslh samples through it.
        Uniform(3) sampler LinearClampSampler;
        #include <Common/SMAA.glslh>

        In(0)  vec2 v_TexCoord;
        Uniform(2) texture2D ColorTexture;
        Out(0) vec4 oColor;

        void main()
        {
            vec2 edges = SMAALumaEdgeDetection( ColorTexture, v_TexCoord );
            oColor = vec4( edges, 0.0, 0.0 );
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

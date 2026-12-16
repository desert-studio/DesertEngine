// DesertAsset {"Kind":"Shader","Guid":"6aa3a380693244929333c0c0382a26a0","Versions":{"SHDR":1},"Dependencies":[]}
// GRASS-AA-PAR - "Shadows: Sun Contact Trace" (View/SunVisibilityResolve.hpp THE PASSES).
Shader "SunContactTrace"
{
    Compute
    {
        // THE SUN'S RAW VISIBILITY PAIR, one sample set per pixel (View/SunVisibilityResolve.hpp THE TEXTURE):
        //   r  the sun's screen mask as it arrived (SunMaskTexture's r), or 1 when the sun is shadowed by cascades
        //      (m_PushConstants.SunDirection.w = 0, SunMaskTexture is then not the sun's and is never read);
        //   g  the sun's contact shadow factor, marched exactly as the deferred lighting marched it before this pass
        //      existed: the same include (Common/ContactShadow.glslh), the same view values (ShadowUB), the same
        //      jittered matrices, the same dither keyed on the same pixel centre, the same step count.
        // The march is skipped (g = 1) where the lighting's product does not read it: a pixel with no geometry, a
        // receiver that does not take the sun's shadows (the shading word's NO_SUN_SHADOWS bit), and a pixel the
        // mask already shadows fully whose model lets no light through (FPS-FOLIAGE-SHADOW; UE GetShadowTerms skips
        // the contact trace once the shadow terms are zero). Nothing here is reconstructed: "Shadows: Sun Visibility
        // Filter X / Y" (Programs/Shadows/SunVisibilityFilter.shader) is the other half of the interleaved sampling.

        LocalSize(8, 8, 1);

        // texelFetch / textureLod at texel centres only: the depth is DEPTH32F (never filtered) and the march reads
        // the depth texel it stands on (Common/ContactShadow.glslh ContactShadowTexelPosition).
        Uniform sampler PointClampSampler;
        // The G-buffer, by the deferred lighting's names and decode (Programs/Deferred/DeferredLighting.shader).
        Uniform(0) texture2D GBufferDepthTexture; // device depth, reversed-Z (0 = nothing drawn)
        #define GBufferDepthTexture sampler2D(GBufferDepthTexture, PointClampSampler)
        Uniform(1) utexture2D GBufferShadingWordTexture; // ShadingModels/ShadingModelContract.glslh, texelFetch only
        #define GBufferShadingWordTexture usampler2D(GBufferShadingWordTexture, PointClampSampler)
        Uniform(2) texture2D GBufferBTexture; // rgb = world normal (zero where nothing was drawn), a = roughness
        #define GBufferBTexture sampler2D(GBufferBTexture, PointClampSampler)
        // The sun's screen mask (VSM projection or the ray-traced sun): r = visibility, 1 = lit.
        Uniform(3) texture2D SunMaskTexture;
        #define SunMaskTexture sampler2D(SunMaskTexture, PointClampSampler)
        // "Shadows.SunVisibilityRaw": two UNORM8 channels at the render extent (the qualifier and the node's format
        // change together).
        layout(binding = 4, rg8) restrict writeonly uniform image2D SunVisibilityRaw;
        // THE VIEW BLOCK THE MARCH PROJECTS WITH: the two matrices the deferred lighting's DeferredUB carries under
        // the same names (MaterialDeferredLighting.hpp InverseJitteredViewProjection / JitteredWorldToClip).
        Uniform(5) SunContactTraceViewUB
        {
        	mat4 InverseJitteredViewProjection; // the inverse of the matrix the G-buffer depth was rasterised with
        	mat4 JitteredWorldToClip;           // the matrix itself: the march projects the depth in its space
        };
        #include <Mesh/ShadowUB.glslh> // binding 7: ContactShadowView (the march), SunContactShadow (the sun's length)

        PushConstant SunContactTracePush
        {
        	vec4 SunDirection; // xyz = the direction the sun's light travels (L = -xyz); w = 1: SunMaskTexture is the
        	                   // sun's screen mask, 0: the sun is shadowed by cascades
        }
        m_PushConstants;

        // The shading word's decode (model, payload, the sun and contact bits) - Common/ContactShadow.glslh reads
        // the hit texel's casting bit through it, so it comes first.
        #include <Generated/ShadingModels.glslh>

        // The pixel the march's dither is keyed on: a compute pass has no gl_FragCoord, so the pixel's centre is
        // named before each march - the value gl_FragCoord.xy held in the lighting, so the dither is the same.
        vec2 g_SunContactPixel = vec2(0.0);
        #define CONTACT_SHADOW_DEPTH        GBufferDepthTexture
        #define CONTACT_SHADOW_VP           JitteredWorldToClip
        #define CONTACT_SHADOW_INV_VP       InverseJitteredViewProjection
        #define CONTACT_SHADOW_SHADING_WORD GBufferShadingWordTexture
        #define CONTACT_SHADOW_PIXEL        g_SunContactPixel
        #include <Common/ContactShadow.glslh>

        // The sun's contact factor of @p pixel (1 where no march runs), given the raw mask @p mask under it.
        float SunContactAt(const ivec2 pixel, const ivec2 size, const float mask)
        {
        	// No geometry: the lighting discards the texel (its hasGeometry).
        	const vec3 normal = texelFetch(GBufferBTexture, pixel, 0).rgb;
        	if (dot(normal, normal) <= 0.001)
        		return 1.0;
        	const uvec2 word = texelFetch(GBufferShadingWordTexture, pixel, 0).rg;
        	if (!DesertReceivesSunShadows(word))
        		return 1.0;
        	// The receiver's subsurface opacity (UE IsSubsurfaceModel + CustomData.a; -1 = not subsurface): its contact
        	// shadows fade with the hit distance, and a model that lights its far side (DesertHasBackfaceDiffuse)
        	// reads the contact factor through its transmission even where the mask is 0.
        	const int           shadingModel      = DesertShadingModelIndex(word);
        	const DesertPayload payload           = DesertUnpackPayload(word);
        	const float         subsurfaceOpacity = DesertSubsurfaceOpacity(shadingModel, payload);
        	const bool          transmits         = subsurfaceOpacity >= 0.0 && DesertHasBackfaceDiffuse(shadingModel);
        	if (mask <= 0.0 && !transmits)
        		return 1.0;

        	const vec2 uv       = (vec2(pixel) + 0.5) / vec2(size);
        	const vec3 worldPos = ReconstructWorldPosition(uv, texelFetch(GBufferDepthTexture, pixel, 0).r,
        	                                               InverseJitteredViewProjection);
        	const vec3 L        = normalize(-m_PushConstants.SunDirection.xyz);
        	g_SunContactPixel   = vec2(pixel) + 0.5;
        	return ContactShadowFactor(worldPos, normalize(normal), L, SunContactShadow, subsurfaceOpacity);
        }

        void main()
        {
        	const ivec2 size  = imageSize(SunVisibilityRaw);
        	const ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
        	if (pixel.x >= size.x || pixel.y >= size.y)
        		return;

        	const bool  sunIsMask = m_PushConstants.SunDirection.w > 0.5;
        	const float mask      = sunIsMask ? texelFetch(SunMaskTexture, pixel, 0).r : 1.0;
        	imageStore(SunVisibilityRaw, pixel, vec4(mask, SunContactAt(pixel, size, mask), 0.0, 0.0));
        }
    }
}

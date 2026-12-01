// DesertAsset {"Kind":"Shader","Guid":"0590522cedcb4ee198f06ebf369b0f1b","Versions":{"SHDR":1},"Dependencies":[]}
// THE PATH TRACER (GIMethod / ReflectionMethod PathTraced; System::PathTracer). The reference image of the view:
// PathTracing.PathsPerFrame paths per pixel per frame through the view's TLAS and the SAME hit groups the hit-lit
// passes use (each surface template's `RayTracing.Hit` cell, the landscape's TerrainRayHit: the payload carries the
// hit's material, this ray generation lights it), summed into the view's accumulation image;
// PathTracerResolve.shader divides by the sample count and replaces the lit scene before post.
//
// Ported from UE 5.8 Engine/Shaders/Private/PathTracing - PathTracingCore.ush (the bounce loop: next event
// estimation with one light chosen by its estimate, the light ray and the material ray combined by the power
// heuristic, Russian roulette on the throughput), Light/PathTracingLightSampling.ush:15-115 (TraceLight /
// SampleLight / EstimateLight per light type), Light/PathTracingDirectionalLight.ush:10-60 (the sun as a cone of
// SourceAngle), Light/PathTracingSkyLight.ush (the sky, Common/PathTracingSky.glslh), MonteCarlo.ush
// MISWeightPower. Adapted: the material is the hit's shading model evaluated by the raster's own dispatch
// (Generated/ShadingModels.glslh; ClearCoat, Cloth, Anisotropic as UE's per-model BxDFs), sampled as a mixture of
// a cosine lobe, the GGX distribution of visible normals (Heitz 2018; anisotropic along the model's tangent) and
// the clear coat's own GGX lobe (PathTracingMaterialOf); point and spot lights keep their authored falloff
// (Mesh/LightSources.glslh) but are seen as UE's emitter spheres of SourceRadius (UE SampleSphereLight,
// Common/LightSourceSampling.glslh): the light sample's direction is uniform in the cone the sphere subtends and its
// light ray ends on the sphere, so a lamp whose centre sits inside its bulb's socket still shines through the rest of
// the sphere; the material rays never meet the sphere, so that sample takes the whole weight; a PCG hash sequence instead of
// UE's scrambled Sobol (FRandomSequence); a box pixel filter.
//
// THE LIGHT CHOICE (PathTracing.LightSampling, PathTracingChooseLights): 0 evaluates every light's estimate at each
// vertex (UE); 1 takes the local lights from this frame's light grid (NVIDIA RTXDI ReGIR, PathTracerLightGrid.shader)
// and resamples a few of its cell's slots at the vertex - unbiased, so both converge to the same image.
//
// THE EMISSIVE SURFACES AS LIGHTS (Common/EmissiveLights.glslh, the scene's one emissive triangle list): next event
// estimation picks a triangle by its power and a point uniformly on it, as its own strategy beside the analytic
// lights (NVIDIA RTXDI: one sample per light kind), and a material ray that meets emission takes the power-heuristic
// weight against that sampler. The light ray to the point is a material ray: its closest hit is the sampled triangle
// when nothing occludes it, and the hit group returns the material's emission there (a textured emission included).
//
// GLASS (UE PathTracingGlass.ush, the smooth case: the specular reflect/refract pair; PathTracingFresnel.ush
// FresnelDielectric): a BlendMode Translucent surface's hit group writes its transmittance colour and IOR into the
// payload (Common/RayTracingPayload.glslh, the inputs the raster's glass pass reads). There the path picks reflection
// by the exact dielectric Fresnel term and otherwise refracts by the IOR (IOR 1: a thin sheet, straight through and
// tinted at each crossing); a solid's tint is a thin absorbing layer paid where the path enters it (the hit carries
// no thickness or mean free path of its material), and the solid behind it is clear. The
// interface is a delta lobe: no light sample there. Light rays walk the translucent primitives (kMaskTranslucent) and
// are attenuated by them in a straight line instead of blocked (UE's shadow any-hit transmittance); a material ray
// that refracted keeps the MIS state of the vertex it left, so it and that vertex's attenuated light sample stay one
// weighed pair.
//
// THE MEDIA (Common/PathTracingMedia.glslh; UE PathTracingCore.ush 543-597 and 715-770): the path state carries the
// medium behind the last water surface it entered - the body's coefficients, named by the surface's scene row (the
// TLAS custom index; Common/PathTracingWater.glslh) - and every segment is a free flight through it, or through the
// air media (height fog, volumes: Common/PathTracingVolumes.glslh; the clouds: Common/PathTracingClouds.glslh) outside
// any body. A collision is a medium vertex whose material is the medium's phase function (PathTracingMediumPhase: one
// Henyey-Greenstein lobe, or the clouds' two): it samples the lights, and its phase as a surface its BSDF. Light rays are
// attenuated by the vertex's medium to its boundary and by the air past it. A vertex under water is lit by a
// directional light only through the refraction point on the water surface (MNEE, PathTracingWaterCausticSun): the
// caustics. A subsurface hit walks under its surface (PathTracingSubsurfaceWalk) and every opaque hit takes its decals
// first (Common/PathTracingSurfaceExt.glslh).
Shader "PathTracer"
{
    Pass "PathTracing"
    {
        RayGen
        {
            #include <Common/CameraUB.glslh> // the view block: the raygen's camera, and what the hit groups read of the view
            #include <Common/RayTracingSceneReads.glslh> // the world's table and rain occlusion the hits' weather reads
            #include <Common/GIFrame.glslh>
            #include <Common/SkyLook.glslh>
            #include <Common/ReconstructPosition.glslh>
            #include <Mesh/LightSources.glslh>
            #include <Common/LightSourceSampling.glslh>
            #include <Mesh/DirectLighting.glslh>
            #include <Common/RayTracingPayload.glslh>
            // The hit's shading model (the payload's ShadingWord): its BSDF is the raster's dispatch, its
            // sampler's lobes the model's own parameters (PathTracingMaterialOf).
            #include <Generated/ShadingModels.glslh>
            #include <Common/EmissiveLights.glslh>
            #include <Common/PathTracingDenoise.glslh>
            #include <Common/PathTracingRandom.glslh>
            #include <Common/PathTracingLightGrid.glslh>

            layout(binding = 1) uniform accelerationStructureEXT SceneTlas;
            // The view's running sum (rgb) of every path since the last reset; a = the paths summed.
            layout(binding = 2, rgba32f) uniform image2D AccumulationTexture;
            // The denoiser's guide sums beside it, summed over the same paths (Common/PathTracingDenoise.glslh).
            layout(binding = 24, rgba32f) uniform image2D GuideAlbedoTexture;
            layout(binding = 25, rgba32f) uniform image2D GuideNormalTexture;
            layout(binding = 26, rgba32f) uniform image2D DemodulatedDiffuseTexture;
            layout(binding = 27, rgba32f) uniform image2D GuideSpecularTexture;
            layout(binding = 28, rgba32f) uniform image2D GuideHitTexture;
            layout(binding = 29, rgba32f) uniform image2D DemodulatedSpecularTexture;
            layout(std430, binding = 3) readonly buffer GIFrameUB
            {
                GIFrame giFrame;
            };
            #define POINT_LIGHTS_UB_BINDING 4
            #include <Mesh/PointLightsUB.glslh>
            #define SPOT_LIGHTS_UB_BINDING 5
            #include <Mesh/SpotLightsUB.glslh>
            layout(binding = 6, rgba32f) readonly uniform image2D SkyRadianceTexture;
            layout(std430, binding = 7) readonly buffer PathTracingSkyPdfUB
            {
                float skyPdf[];
            };
            Uniform sampler LinearClampSampler;
            Uniform(8) textureCube EnvironmentSpecularTexture;
            #define EnvironmentSpecularTexture samplerCube(EnvironmentSpecularTexture, LinearClampSampler)

            // The media the path crosses (PathTracer.hpp FrameInputs::Media): their uniforms, with an anonymous
            // instance so the body includes read the members by name; each body include declares its own records.
            #include <Common/PathTracingMedia.glslh>
            Uniform(48) PathTracingMediaUB {
                DESERT_PT_MEDIA_UNIFORM_MEMBERS
            };
            // The subsurface profiles' atlas rows (SubsurfaceRenderer's): the random walk's diffuse mean free path.
            #include <Common/SubsurfaceProfileLayout.glslh>
            ReadBuffer(54) SubsurfaceProfileAtlasUB
            {
                vec4 profileAtlas[]; // SSSS_ATLAS_WIDTH columns per profile row
            };

            // The scene's emissive triangles (RayTracing::EmissiveLightsFrame).
            layout(std430, binding = 9) readonly buffer EmissiveSegmentsUB
            {
                EmissiveSegment emissiveSegments[];
            };
            layout(std430, binding = 10) readonly buffer EmissiveLookupUB
            {
                uint emissiveLookup[];
            };
            layout(std430, binding = 11) readonly buffer EmissiveTrianglesUB
            {
                EmissiveTriangle emissiveTriangles[];
            };
            layout(std430, binding = 12) readonly buffer EmissivePowerUB
            {
                float emissivePower[];
            };
            // Its dynamic part: the skinned primitives' emissive triangles of this frame's pose.
            layout(std430, binding = 13) readonly buffer EmissiveDynamicSegmentsUB
            {
                EmissiveSegment emissiveDynamicSegments[];
            };
            layout(std430, binding = 14) readonly buffer EmissiveDynamicTrianglesUB
            {
                EmissiveTriangle emissiveDynamicTriangles[];
            };
            layout(std430, binding = 15) readonly buffer EmissiveDynamicPowerUB
            {
                float emissiveDynamicPower[];
            };
            #include <Common/EmissiveLightsSampling.glslh>

            // The light grid of this frame (PathTracing.LightSampling 1, Common/PathTracingLightGrid.glslh): per slot
            // the local light and its W; one unread slot when LightGridSize.x = 0.
            layout(std430, binding = 18) readonly buffer PathTracingLightGridUB
            {
                uvec2 lightGrid[];
            };

            #define PATH_TRACING_SKY_RADIANCE SkyRadianceTexture
            #define PATH_TRACING_SKY_PDF      skyPdf
            #include <Common/PathTracingSky.glslh>

            layout(location = 0) rayPayloadEXT DesertRayPayload payload;

            PushConstant PushConstants
            {
                uvec4 PathCounts; // x = point lights, y = spot lights, z = paths already summed (0: overwrite), w = max bounces
                uvec4 SkyParams;    // x = sky side S (0: no sky light), y = its pyramid levels, z = frame seed, w = paths this frame (>= 1)
                vec4  SunParams;    // x = sin of half the sun's source angle (0: a delta direction), y = pixel spread angle,
                                    // z = the same as x of atmosphere light 1 (the moon), w = the path intensity
                                    // clamp in radiance (MaxPathIntensity / PreExposure; 0: no clamp)
                uvec4 EmissiveCounts;        // the static part: x = triangles, y = power tree leaves, z = its levels, w = TLAS instances of the lookup
                uvec4 EmissiveDynamicCounts; // the dynamic part: x = triangles, y = power tree leaves, z = its levels
                uvec4 CameraParams;          // x = 1: camera rays through the (jittered) pixel centre, the signal a denoising upscaler takes raw
                vec4  LightGrid;             // the light grid: xyz = its min corner (cm), w = the cell side (cm)
                uvec4 LightGridSize;         // xyz = its cells along x, y, z, w = slots per cell; x = 0: no grid (LightSampling 0)
            };

            // UE MonteCarlo.ush MISWeightPower: the power heuristic, beta = 2.
            float PathTracingMISWeightPower(float pdf, float otherPdf)
            {
                if (pdf >= otherPdf)
                    return 1.0 / (1.0 + (otherPdf / pdf) * (otherPdf / pdf));
                if (pdf > 0.0)
                    return (pdf / otherPdf) * (pdf / otherPdf) / (1.0 + (pdf / otherPdf) * (pdf / otherPdf));
                return 0.0;
            }

            mat3 PathTracingBasis(vec3 n)
            {
                const vec3 t = normalize(abs(n.y) < 0.999 ? cross(vec3(0.0, 1.0, 0.0), n) : cross(vec3(1.0, 0.0, 0.0), n));
                return mat3(t, cross(n, t), n);
            }

            // ---- The material at a hit: the hit's shading model, f * cos for one light direction. ----
            // The closest hit packs its model, payload and Specular into the payload's word
            // (Common/RayTracingPayload.glslh ShadingWord); the BSDF is that model's Evaluate through the dispatch
            // the raster calls (Generated/ShadingModels.glslh DesertEvaluateShadingModel) - one formula for the
            // raster, hit lighting and the path tracer, as UE's path tracer evaluates each shading model's BxDF
            // (PathTracingMaterialSampling.ush). The sampler is a lobe mixture over the hit's Substrate slab (the
            // slab the model's Evaluate shades, Mesh/SubstrateSlab.glslh): a cosine lobe, the base GGX lobe's
            // visible normals (isotropic, or stretched along the slab's ANISOTROPY tangent) and a third GGX lobe for
            // the slab's HAZE lobe or CLEAR_COAT layer, each chosen by its estimated albedo at this view; the FUZZ
            // layer's wide sheen lobe is sampled by the cosine lobe (UE samples the fuzz from the hemisphere). A
            // model that is no slab preset (toon, water; a subsurface hit walks, PathTracingTracePath) is sampled as the featureless slab and still
            // evaluated as itself, so the estimator stays unbiased (the light samples and the mixture cover the whole
            // upper hemisphere). TWO-SIDED FOLIAGE is the one model with a second hemisphere, as in UE's path tracer
            // (PathTracing TwoSidedFoliage): the slab reflects on the N side and a Lambert lobe of SubsurfaceColor
            // lets light through from the -N side (Transmission); sampling, evaluation and density all carry it, and
            // every light is sampled on both sides.
            struct PathTracingMaterial
            {
                vec3          Position;
                vec3          BaseColor;
                float         Metallic;
                float         Roughness;
                float         Specular;        // UE's Specular pin (DesertSpecularF0)
                int           Model;           // the shading model index (SHADING_MODEL_INDEX_<NAME>)
                DesertPayload Payload;         // its CustomData, the 8-bit values the raster reads back
                vec3          LobeProbability; // the mixture's weights: x = cosine, y = base GGX, z = haze / coat GGX
                float         CoatRoughness;   // the third lobe's roughness (z > 0: the slab's HAZE or CLEAR_COAT)
                vec2          Alphas;          // the base GGX lobe's alphas along Tangent and cross(N, Tangent)
                vec3          Tangent;         // the base lobe's tangent (any one around N for an isotropic lobe)
                vec3          Transmission;    // the transmitted albedo (two-sided foliage; 0 for any other model)
                float         TransmissionProbability; // the mixture's fourth weight: the cosine lobe around -N
                bool          Phase;           // a medium vertex: its BSDF is the phase function of Medium
                PathTracingMedium Medium;      // the scattering medium of a phase vertex (Common/PathTracingMedia.glslh)
            };

            // No medium: the path is in the air or behind a thin sheet.
            const PathTracingMedium kPathTracingNoMedium = PathTracingMedium(vec3(0.0), vec3(0.0), 0.0, 0.0, 0.0);

            // The surface and the unit light a model is evaluated with, made as the raster makes them
            // (DesertMakeSurface: unit N and V, the roughness floor); the shadow is the light ray's, already
            // applied.
            DesertSurface PathTracingSurfaceOf(PathTracingMaterial m, vec3 N, vec3 V)
            {
                return DesertMakeSurface(m.Position, N, V, m.BaseColor, m.Metallic, m.Roughness, m.Specular);
            }

            DesertLight PathTracingUnitLight(vec3 L)
            {
                DesertLight light;
                light.L                  = L;
                light.Radiance           = vec3(1.0);
                light.Shadow             = 1.0;
                light.TransmissionShadow = 1.0;
                return light;
            }

            PathTracingMaterial PathTracingMaterialOf(vec3 P, vec3 N, vec3 V)
            {
                PathTracingMaterial m;
                m.Position      = P;
                m.Phase         = false;
                m.Medium        = kPathTracingNoMedium;
                m.BaseColor     = payload.BaseColor;
                m.Metallic      = payload.Metallic;
                m.Roughness     = max(payload.Roughness, kDesertMinRoughness);
                m.Specular      = DesertShadingWordSpecular(payload.ShadingWord);
                m.Model         = DesertShadingModelIndex(payload.ShadingWord);
                m.Payload       = DesertUnpackPayload(payload.ShadingWord);
                m.CoatRoughness = kDesertMinRoughness;
                m.Alphas        = vec2(m.Roughness * m.Roughness);
                m.Tangent       = PathTracingBasis(N)[0];
                // Choose the lobes by their share of the reflected energy at this view (UE picks lobes by their
                // estimated albedo, PathTracingMaterialSampling.ush). The shares are read off the hit's SLAB - the
                // one the model's Evaluate shades (Generated/ShadingModels.glslh DesertShadingModelSlab, built by
                // the model's own `Slab` function; Mesh/SubstrateSlab.glslh) - so the sampler follows the slab's
                // features, not a list of model names: UE's path tracer samples the Substrate slab the raster
                // evaluates. A model that is no slab preset gets the featureless slab (DefaultLit's lobes).
                const DesertSurface S    = PathTracingSurfaceOf(m, N, V);
                const DesertSlab    slab = DesertShadingModelSlab(m.Model, S, m.Payload);
                const float NoV = max(dot(N, V), 0.0);
                float specular  = PathTracingLuminance(DesertSlabFresnel(slab, NoV));
                float diffuse   = PathTracingLuminance(m.BaseColor) * (1.0 - m.Metallic) * (1.0 - specular);
                float coat      = 0.0;
                if (DesertSlabHas(slab, kDesertSlabHaze))
                {
                    // HAZE: the second GGX lobe of the slab's F0/F90 takes Haziness of the specular (the slab's
                    // lobe pair); the third mixture lobe samples it at its own roughness.
                    coat            = specular * slab.Haziness;
                    specular       *= 1.0 - slab.Haziness;
                    m.CoatRoughness = slab.HazeRoughness;
                }
                if (DesertSlabHas(slab, kDesertSlabClearCoat))
                {
                    // CLEAR_COAT: the coat reflects its Fresnel share first; the slab under it sees the rest
                    // (DesertSlabLayerDirect).
                    coat            = slab.Haziness * fresnelSchlick(vec3(kDesertSlabClearCoatF0), NoV).x;
                    specular       *= 1.0 - coat;
                    diffuse        *= 1.0 - coat;
                    m.CoatRoughness = slab.HazeRoughness;
                }
                if (DesertSlabHas(slab, kDesertSlabFuzz))
                {
                    // FUZZ: the sheen layer on top takes its cover from everything beneath (DesertSlabFuzzCover) and
                    // reflects FuzzAmount x FuzzColor x its directional albedo (DesertSlabFuzzAlbedo, stored divided
                    // by pi); its wide Charlie lobe is sampled by the cosine lobe (UE samples the fuzz from the
                    // hemisphere).
                    const float cover = DesertSlabFuzzCover(S, slab);
                    specular *= 1.0 - cover;
                    diffuse  *= 1.0 - cover;
                    coat     *= 1.0 - cover;
                    diffuse  += slab.FuzzAmount * PathTracingLuminance(slab.FuzzColor) *
                               min(DesertSlabFuzzAlbedo(NoV, slab.FuzzRoughness) * PI, 1.0);
                }
                if (DesertSlabHas(slab, kDesertSlabAnisotropy))
                {
                    // ANISOTROPY: the base lobe's stretched alphas along the slab's tangent (UE
                    // GetAnisotropicRoughness).
                    m.Alphas  = DesertSlabAnisotropicAlphas(slab, m.Roughness);
                    m.Tangent = slab.Tangent;
                }
                // Every lobe the BSDF has keeps at least 5 % of the samples (the two-lobe sampler's clamp), so no
                // direction it reflects into has a vanishing density; a black surface samples its GGX lobe alone.
                // The transmitted albedo is the model's own (R + T = albedo, Common/FoliageEnergy.glslh; 0 for a
                // model that lets no light through).
                m.Transmission = DesertSubsurfaceColor(m.Model, m.Payload);
                const vec4  weights = vec4(diffuse, specular, coat, PathTracingLuminance(m.Transmission));
                const float total   = weights.x + weights.y + weights.z + weights.w;
                m.LobeProbability         = vec3(0.0, 1.0, 0.0);
                m.TransmissionProbability = 0.0;
                if (total > 0.0)
                {
                    const vec4 floored = max(weights / total, vec4(greaterThan(weights, vec4(0.0))) * 0.05);
                    const vec4 share   = floored / (floored.x + floored.y + floored.z + floored.w);
                    m.LobeProbability         = share.xyz;
                    m.TransmissionProbability = share.w;
                }
                return m;
            }

            // A white Lambert surface at @p P facing @p N: the exit of a subsurface walk (UE's diffuse exit, the walk's
            // weight carrying the colour), and the base of a medium vertex's material.
            PathTracingMaterial PathTracingLambertOf(vec3 P, vec3 N)
            {
                PathTracingMaterial m;
                m.Position                = P;
                m.BaseColor               = vec3(1.0);
                m.Metallic                = 0.0;
                m.Roughness               = 1.0;
                m.Specular                = 0.0;
                m.Model                   = SHADING_MODEL_INDEX_DEFAULT_LIT;
                m.Payload                 = DesertPayload(0.0, 0.0, 0.0, 0.0);
                m.LobeProbability         = vec3(1.0, 0.0, 0.0);
                m.CoatRoughness           = 1.0;
                m.Alphas                  = vec2(1.0);
                m.Tangent                 = PathTracingBasis(N)[0];
                m.Transmission            = vec3(0.0);
                m.TransmissionProbability = 0.0;
                m.Phase                   = false;
                m.Medium                  = kPathTracingNoMedium;
                return m;
            }

            // A medium vertex at @p P (UE PathTracingVolume: the phase function is the vertex's BSDF): V is the
            // reversed propagation direction, @p N the same (no surface).
            PathTracingMaterial PathTracingPhaseOf(vec3 P, vec3 N, PathTracingMedium medium)
            {
                PathTracingMaterial m = PathTracingLambertOf(P, N);
                m.Phase               = true;
                m.Medium              = medium;
                return m;
            }

            // UE HenyeyGreensteinPhase: the phase per steradian of the turn whose cosine is @p cosTheta (the
            // propagation direction before the collision against the one after).
            float PathTracingHenyeyGreenstein(float cosTheta, float g)
            {
                const float denom = max(1.0 + g * g - 2.0 * g * cosTheta, 1.0e-12);
                return (1.0 - g * g) / (4.0 * PI * denom * sqrt(denom));
            }

            // The contract's phase of a medium (Common/PathTracingMedia.glslh): one Henyey-Greenstein lobe of PhaseG,
            // or, with PhaseBlend > 0, the two-lobe mix of the clouds (CloudPhaseDualLobe; UE
            // PathTracingVolume DualHenyeyGreenstein): mix(HG(PhaseG), HG(PhaseG2), PhaseBlend).
            float PathTracingMediumPhase(PathTracingMedium medium, float cosTheta)
            {
                const float first = PathTracingHenyeyGreenstein(cosTheta, medium.PhaseG);
                if (medium.PhaseBlend <= 0.0)
                    return first;
                return mix(first, PathTracingHenyeyGreenstein(cosTheta, medium.PhaseG2), medium.PhaseBlend);
            }

            // UE ImportanceSampleHenyeyGreenstein: a propagation direction after a collision, about @p forward.
            vec3 PathTracingSampleHenyeyGreenstein(vec3 forward, float g, vec2 u)
            {
                float cosTheta = 1.0 - 2.0 * u.x;
                if (abs(g) >= 1.0e-3)
                {
                    const float s = (1.0 - g * g) / (1.0 - g + 2.0 * g * u.x);
                    cosTheta      = (1.0 + g * g - s * s) / (2.0 * g);
                }
                cosTheta             = clamp(cosTheta, -1.0, 1.0);
                const float sinTheta = sqrt(max(1.0 - cosTheta * cosTheta, 0.0));
                const float phi      = 2.0 * PI * u.y;
                return PathTracingBasis(forward) * vec3(sinTheta * cos(phi), sinTheta * sin(phi), cosTheta);
            }

            // A direction drawn from PathTracingMediumPhase: lobe 2 with probability PhaseBlend (u.x rescaled to stay
            // uniform), so the density is the mixed phase itself.
            vec3 PathTracingSampleMediumPhase(PathTracingMedium medium, vec3 dir, vec2 u)
            {
                if (medium.PhaseBlend > 0.0 && u.x < medium.PhaseBlend)
                    return PathTracingSampleHenyeyGreenstein(dir, medium.PhaseG2, vec2(u.x / medium.PhaseBlend, u.y));
                if (medium.PhaseBlend > 0.0)
                    u.x = (u.x - medium.PhaseBlend) / (1.0 - medium.PhaseBlend);
                return PathTracingSampleHenyeyGreenstein(dir, medium.PhaseG, u);
            }

            // The specular lobe's share of the last PathTracingBsdfCos, per channel (Common/PathTracingDenoise.glslh
            // PathTracingSplitShare): the denoiser's lobe split of the first surface's light samples and bounce.
            vec3 gPathTracingSpecularShare = vec3(0.0);

            // Does light from a direction at cosine @p NoL to the normal reach the eye through the hit's BSDF? Above
            // the horizon always; below it only through a transmission lobe.
            bool PathTracingReaches(PathTracingMaterial m, float NoL)
            {
                return m.Phase || NoL > 0.0 || (NoL < 0.0 && m.TransmissionProbability > 0.0);
            }

            // The start of a ray toward @p L: @p origin (the vertex lifted off its surface along N), or its mirror
            // under the surface for a direction that leaves through the back.
            vec3 PathTracingOriginToward(PathTracingMaterial m, vec3 origin, vec3 N, vec3 L)
            {
                return !m.Phase && dot(N, L) < 0.0 ? 2.0 * m.Position - origin : origin;
            }

            // f * cos of the hit's model toward L, transmission included: the raster's Evaluate.
            vec3 PathTracingEvaluateCos(PathTracingMaterial m, vec3 N, vec3 V, vec3 L)
            {
                if (m.Phase)
                    return vec3(PathTracingMediumPhase(m.Medium, dot(-V, L)));
                return DesertEvaluateShadingModel(m.Model, PathTracingUnitLight(L), PathTracingSurfaceOf(m, N, V),
                                                  m.Payload);
            }

            // f * cos toward L; the model's specular lobe (EvaluateSpecular) is the share.
            vec3 PathTracingBsdfCos(PathTracingMaterial m, vec3 N, vec3 V, vec3 L)
            {
                if (m.Phase)
                {
                    gPathTracingSpecularShare = vec3(0.0);
                    return PathTracingEvaluateCos(m, N, V, L);
                }
                const DesertSurface S     = PathTracingSurfaceOf(m, N, V);
                const DesertLight   light = PathTracingUnitLight(L);
                const vec3          total = PathTracingEvaluateCos(m, N, V, L);
                const vec3          lobe  = DesertEvaluateShadingModelSpecular(m.Model, light, S, m.Payload);
                gPathTracingSpecularShare = PathTracingSplitShare(lobe, total);
                return total;
            }

            // The density of L under the visible-normal GGX lobe of @p alphas along @p T and cross(N, T):
            // D(H) G1(V) / (4 NoV) (Heitz 2018 eq. 17 through the reflection's Jacobian; isotropic alphas give
            // Mesh/BRDF.glslh DistributionGGX and the Smith G1 the two-lobe sampler used).
            float PathTracingVisibleGGXPdf(vec2 alphas, vec3 T, vec3 N, vec3 V, vec3 L)
            {
                const vec3  B   = cross(N, T);
                const float NoV = max(dot(N, V), 1e-4);
                const vec3  H   = normalize(V + L);
                const vec3  h   = vec3(dot(T, H) / alphas.x, dot(B, H) / alphas.y, max(dot(N, H), 0.0));
                const float s   = dot(h, h);
                const float D   = 1.0 / max(PI * alphas.x * alphas.y * s * s, 1e-12);
                const float lv  = length(vec3(alphas.x * dot(T, V), alphas.y * dot(B, V), NoV));
                const float G1  = 2.0 * NoV / max(NoV + lv, 1e-6);
                return D * G1 / (4.0 * NoV);
            }

            // The sampler's solid-angle density of L: the mixture of the cosine lobe, the base GGX lobe and the
            // coat above the surface, the transmission's cosine lobe around -N below it.
            float PathTracingBsdfPdf(PathTracingMaterial m, vec3 N, vec3 V, vec3 L)
            {
                if (m.Phase)
                    return PathTracingMediumPhase(m.Medium, dot(-V, L));
                const float NoL = dot(N, L);
                if (NoL <= 0.0)
                    return m.TransmissionProbability * max(-NoL, 0.0) / PI;
                float pdf = m.LobeProbability.x * NoL / PI +
                            m.LobeProbability.y * PathTracingVisibleGGXPdf(m.Alphas, m.Tangent, N, V, L);
                if (m.LobeProbability.z > 0.0)
                    pdf += m.LobeProbability.z *
                           PathTracingVisibleGGXPdf(vec2(m.CoatRoughness * m.CoatRoughness), m.Tangent, N, V, L);
                return pdf;
            }

            // Heitz 2018, "Sampling the GGX Distribution of Visible Normals" (UE MonteCarlo.ush
            // ImportanceSampleVisibleGGX, its anisotropic form): a half vector in the frame (T, B, N), seen from
            // Ve, of the lobe with alphas .x along T and .y along B.
            vec3 PathTracingSampleVisibleGGX(vec3 Ve, vec2 alpha, vec2 u)
            {
                const vec3  Vh    = normalize(vec3(alpha.x * Ve.x, alpha.y * Ve.y, Ve.z));
                const float lensq = Vh.x * Vh.x + Vh.y * Vh.y;
                const vec3  T1    = lensq > 0.0 ? vec3(-Vh.y, Vh.x, 0.0) * inversesqrt(lensq) : vec3(1.0, 0.0, 0.0);
                const vec3  T2    = cross(Vh, T1);
                const float r     = sqrt(u.x);
                const float phi   = 2.0 * PI * u.y;
                const float t1    = r * cos(phi);
                const float s     = 0.5 * (1.0 + Vh.z);
                const float t2    = (1.0 - s) * sqrt(max(1.0 - t1 * t1, 0.0)) + s * r * sin(phi);
                const vec3  Nh    = t1 * T1 + t2 * T2 + sqrt(max(1.0 - t1 * t1 - t2 * t2, 0.0)) * Vh;
                return normalize(vec3(alpha.x * Nh.x, alpha.y * Nh.y, max(Nh.z, 0.0)));
            }

            vec3 PathTracingSampleBsdf(PathTracingMaterial m, vec3 N, vec3 V, inout uint rng)
            {
                const mat3  basis = mat3(m.Tangent, cross(N, m.Tangent), N);
                const vec2  u     = PathTracingRandom2(rng);
                const float pick  = PathTracingRandom(rng);
                if (m.Phase)
                    return PathTracingSampleMediumPhase(m.Medium, -V, u);
                if (pick < m.LobeProbability.y + m.LobeProbability.z)
                {
                    vec2 alphas = m.Alphas;
                    if (pick >= m.LobeProbability.y)
                        alphas = vec2(m.CoatRoughness * m.CoatRoughness);
                    const vec3 Ve = transpose(basis) * V;
                    const vec3 H  = basis * PathTracingSampleVisibleGGX(Ve, alphas, u);
                    // A reflection under the horizon is no sample (direction 0: density 0): the density below the
                    // surface is the transmission lobe's alone.
                    const vec3 L = reflect(-V, H);
                    return dot(N, L) > 0.0 ? L : vec3(0.0);
                }
                const float r   = sqrt(u.x);
                const float phi = 2.0 * PI * u.y;
                const float z   = sqrt(max(1.0 - u.x, 0.0));
                const bool  through =
                    pick < m.LobeProbability.y + m.LobeProbability.z + m.TransmissionProbability;
                return basis * vec3(r * cos(phi), r * sin(phi), through ? -z : z);
            }

            // ---- Glass: the dielectric interface of a translucent hit (Transmission > 0). ----
            // RayTracingScene.hpp kMaskShadowCaster / kMaskTranslucentShadowCaster: the light rays trace only the
            // primitives with CastShadows (UE PATHTRACER_MASK_SHADOW), as the raster's shadow maps and RT shadows
            // do. A primitive with CastShadows off - a street lamp's glass around its own point light - is still
            // met by the material rays (cull mask 0xFF), so it is seen, lit and emits; it only never occludes.
            const uint kPathTracingMaskShadowCaster            = 0x02u;
            const uint kPathTracingMaskTranslucentShadowCaster = 0x08u;
            // A light ray crosses at most this many translucent surfaces; past them it is blocked. A bound on the
            // walk's loop only: one ray never meets this many glass sheets in a scene.
            const uint kPathTracingMaxTranslucentLayers = 32u;

            // THE SER PERMUTATION (DESERT_SER=1, System::PathTracer acquires it where the device catalog lists
            // RayTracingFeature::InvocationReorder; DShaderParser enables GL_NV_shader_invocation_reorder for it).
            // The coherence hint is the hit's SBT record index in kPathTracingSerKeyBits bits (NVIDIA: as few bits
            // as name the materials; the all-ones key is the miss).
            #ifndef DESERT_SER
            #define DESERT_SER 0
            #endif
            const uint kPathTracingSerKeyBits = 16u;
            const uint kPathTracingSerKeyMask = (1u << kPathTracingSerKeyBits) - 1u;

            bool PathTracingIsTransmissive()
            {
                return any(greaterThan(payload.Transmission, vec3(0.0)));
            }

            // UE FresnelDielectric: the unpolarised reflectance of a smooth dielectric interface for the cosine
            // cosI on the incident side and eta = n(incident) / n(transmitted); 1 past the critical angle.
            float PathTracingFresnelDielectric(float cosI, float eta)
            {
                const float sin2T = eta * eta * (1.0 - cosI * cosI);
                if (sin2T >= 1.0)
                    return 1.0;
                const float cosT = sqrt(1.0 - sin2T);
                const float rs   = (eta * cosI - cosT) / (eta * cosI + cosT);
                const float rp   = (cosI - eta * cosT) / (cosI + eta * cosT);
                return 0.5 * (rs * rs + rp * rp);
            }

            // Free flight through a homogeneous medium over [0, segment) (UE SampleSpectralTransmittance, its
            // ColorChannelPdf = throughput x albedo): a channel drawn by the path's throughput times the single-
            // scattering albedo, a distance by that channel's extinction, and the one-sample spectral MIS weight -
            // sigma_s T(t) / sum_c p_c sigma_t,c T_c(t) at a collision, T(segment) / sum_c p_c T_c(segment) past it.
            // A medium that does not scatter (glass) is Beer's law alone. true: a collision at t.
            bool PathTracingSampleInteriorMedium(PathTracingMedium medium, vec3 throughput, float segment, inout uint rng,
                                                 out float t, out vec3 weight)
            {
                const vec3 sigmaT = medium.SigmaA + medium.SigmaS;
                t                 = segment;
                if (all(lessThanEqual(medium.SigmaS, vec3(0.0))))
                {
                    weight = exp(-sigmaT * segment);
                    return false;
                }
                vec3        pdf   = throughput * (medium.SigmaS / max(sigmaT, vec3(1.0e-12)));
                const float total = pdf.r + pdf.g + pdf.b;
                pdf               = total > 0.0 ? pdf / total : vec3(1.0 / 3.0);
                const float pick  = PathTracingRandom(rng);
                const float sigma = pick < pdf.r ? sigmaT.r : (pick < pdf.r + pdf.g ? sigmaT.g : sigmaT.b);
                const float u     = PathTracingRandom(rng);
                const float candidate = sigma > 0.0 ? -log(1.0 - u) / sigma : segment;
                if (candidate < segment)
                {
                    t            = candidate;
                    const vec3 T = exp(-sigmaT * t);
                    weight       = medium.SigmaS * T / max(dot(pdf, sigmaT * T), 1.0e-30);
                    return true;
                }
                const vec3 T = exp(-sigmaT * segment);
                weight       = T / max(dot(pdf, T), 1.0e-30);
                return false;
            }

            // ---- Rays. ----
            // Both rays index the hit groups per BLAS segment (sbtRecordStride 1): the table holds one record per
            // segment record, an instance's SBT offset is its first one, and a hit's geometry index picks its
            // segment's (RayTracingHitRecord.glslh, as SSRTrace.glslh). Stride 0 shaded every segment of a BLAS
            // with its FIRST segment's group and record: a tree's leaves took the trunk's template (no any-hit, no
            // mask) and the trunk's index range.
            // The material ray: the hit's surface into the payload (HitT < 0: a miss; Transmission stays 0 unless a
            // translucent hit group writes it).
            void PathTracingTraceMaterialMasked(vec3 origin, float tMin, vec3 direction, float coneWidth, float distance,
                                                uint cullMask)
            {
                payload.HitT         = -1.0;
                payload.ConeWidth    = coneWidth;
                payload.ConeSpread   = SunParams.y;
                payload.Transmission = vec3(0.0);
            #if DESERT_SER
                // SHADER EXECUTION REORDERING (RT-OMM-SER; UE PathTracing raygen NvReorderThread, NVIDIA SER
                // guide): the traversal and the shading split, and between them the threads are regrouped by the
                // hit's material - its SBT record, one per BLAS segment (RayTracingHitRecord.glslh) - so a warp
                // runs one closest-hit program over one material instead of every bounce's mix. A miss sorts as
                // its own key. The result is the plain traceRayEXT's: only the order of the shading moves.
                hitObjectNV hit;
                hitObjectTraceRayNV(hit, SceneTlas, gl_RayFlagsNoneEXT, cullMask, 0u, 1u, 0u, origin, tMin, direction,
                                    distance, 0);
                const uint materialKey = hitObjectIsHitNV(hit)
                                             ? (hitObjectGetShaderBindingTableRecordIndexNV(hit) & kPathTracingSerKeyMask)
                                             : kPathTracingSerKeyMask;
                reorderThreadNV(hit, materialKey, kPathTracingSerKeyBits);
                hitObjectExecuteShaderNV(hit, 0);
            #else
                traceRayEXT(SceneTlas, gl_RayFlagsNoneEXT, cullMask, 0u, 1u, 0u, origin, tMin, direction, distance, 0);
            #endif
            }
            void PathTracingTraceMaterialTo(vec3 origin, vec3 direction, float coneWidth, float distance)
            {
                PathTracingTraceMaterialMasked(origin, 0.0, direction, coneWidth, distance, 0xFFu);
            }
            void PathTracingTraceMaterial(vec3 origin, vec3 direction, float coneWidth)
            {
                PathTracingTraceMaterialTo(origin, direction, coneWidth, 1.0e9);
            }

            // The light ray's transmittance: 0 when an opaque shadow caster blocks it (any hit of that mask ends
            // the ray; the any-hit stages still cut masked holes, and the miss stage writes HitT < 0, so an unchanged
            // HitT means occluded); otherwise the product over the translucent shadow casters on the segment, walked
            // nearest first: a thin sheet's tint, a solid's Fresnel transmission at each interface and its tint where
            // the ray enters it (glass is a thin absorbing layer at its front face, as the path's refraction carries
            // it: PathTracingTracePath; a ray starting inside a solid paid the tint where its path entered).
            vec3 PathTracingSurfaceTransmittance(vec3 origin, vec3 direction, float distance)
            {
                payload.HitT = 1.0;
                traceRayEXT(SceneTlas, gl_RayFlagsTerminateOnFirstHitEXT | gl_RayFlagsSkipClosestHitShaderEXT,
                            kPathTracingMaskShadowCaster, 0u, 1u, 0u, origin, 0.0, direction, distance, 0);
                if (payload.HitT >= 0.0)
                    return vec3(0.0);
                vec3  transmittance = vec3(1.0);
                float start         = 0.0;
                for (uint layer = 0u; layer < kPathTracingMaxTranslucentLayers; ++layer)
                {
                    PathTracingTraceMaterialMasked(origin, start, direction, 0.0, distance,
                                                   kPathTracingMaskTranslucentShadowCaster);
                    if (payload.HitT < 0.0)
                        return transmittance;
                    // A translucent primitive with no dielectric to give (an Additive surface) blocks.
                    if (!PathTracingIsTransmissive())
                        return vec3(0.0);
                    const bool front = (payload.Flags & kDesertRayPayloadFrontFace) != 0u;
                    if (payload.Ior <= 1.0)
                        transmittance *= payload.Transmission;
                    else
                    {
                        const float cosI = abs(dot(payload.Normal, direction));
                        transmittance *= 1.0 - PathTracingFresnelDielectric(cosI, front ? 1.0 / payload.Ior : payload.Ior);
                        if (front)
                            transmittance *= payload.Transmission;
                    }
                    if (all(lessThanEqual(transmittance, vec3(0.0))))
                        return vec3(0.0);
                    start = payload.HitT + 0.05;
                }
                return vec3(0.0);
            }

            // The bodies of the media contract (Common/PathTracingMedia.glslh), after the rays they trace with.
            #include <Common/PathTracingWater.glslh>
            #include <Common/PathTracingVolumes.glslh>
            #include <Common/PathTracingClouds.glslh>
            #include <Common/PathTracingSurfaceExt.glslh>
            #include <Common/PathTracingSubsurface.glslh>

            // The medium the current vertex is in (PathTracingTracePath's path state, set before the vertex samples
            // the lights): its light rays start in it.
            bool              gPathTracingInMedium = false;
            PathTracingMedium gPathTracingMedium   = kPathTracingNoMedium;
            uint              gPathTracingWaterRow = kPathTracingNoWater;

            // The media's transmittance of a light ray from the vertex: Beer's law through the vertex's water body to
            // its surface, which the ray leaves unrefracted with the Fresnel transmission (a directional light under
            // water is PathTracingWaterCausticSun's), then the air media past it (ratio tracking). Glass's tint
            // is the translucent walk's (PathTracingSurfaceTransmittance).
            vec3 PathTracingMediaTransmittance(vec3 origin, vec3 direction, float distance, inout uint rng)
            {
                vec3  transmittance = vec3(1.0);
                float airStart      = 0.0;
                if (gPathTracingInMedium && gPathTracingWaterRow != kPathTracingNoWater)
                {
                    PathTracingTraceMaterialMasked(origin, 0.0, direction, 0.0, distance, kPathTracingMaskWater);
                    const bool  leaves = payload.HitT >= 0.0;
                    const float inside = leaves ? payload.HitT : distance;
                    transmittance      = exp(-(gPathTracingMedium.SigmaA + gPathTracingMedium.SigmaS) * inside);
                    if (!leaves)
                        return transmittance;
                    const float       cosI = abs(dot(payload.Normal, direction));
                    PathTracingMedium body;
                    float             ior;
                    PathTracingWaterMedium(gPathTracingWaterRow, body, ior);
                    transmittance *= 1.0 - PathTracingFresnelDielectric(cosI, ior);
                    airStart = inside;
                }
                return transmittance *
                       PathTracingAirTransmittance(origin + direction * airStart, direction, distance - airStart, rng);
            }

            // A light ray's transmittance from the vertex: its occluders and translucent sheets, then the media.
            vec3 PathTracingTransmittance(vec3 origin, vec3 direction, float distance, inout uint rng)
            {
                const vec3 surfaces = PathTracingSurfaceTransmittance(origin, direction, distance);
                if (all(lessThanEqual(surfaces, vec3(0.0))))
                    return vec3(0.0);
                return surfaces * PathTracingMediaTransmittance(origin, direction, distance, rng);
            }

            // ---- The lights (UE PathTracingLightSampling.ush). Index: 0 = the sun, 1 = the sky, 2 = atmosphere light 1
            // (the moon), 3.. = point lights, then spot lights. ----
            const uint kPathTracingFirstLocalLight = 3u;

            // The scene's directional lights (UE: every directional light is in the path tracer's light list):
            // d = 0 the sun, d = 1 atmosphere light 1 (the moon); light index 0 and 2.
            bool PathTracingHasDirectional(uint d)
            {
                return (d == 0u ? giFrame.sunTravel.w : giFrame.light1Travel.w) > 0.5;
            }
            vec3 PathTracingDirectionalToLight(uint d)
            {
                return -normalize(d == 0u ? giFrame.sunTravel.xyz : giFrame.light1Travel.xyz);
            }
            vec3 PathTracingDirectionalRadiance(uint d)
            {
                return d == 0u ? giFrame.sunRadiance.rgb : giFrame.light1Radiance.rgb;
            }
            float PathTracingDirectionalSinHalfAngle(uint d)
            {
                return d == 0u ? SunParams.x : SunParams.z;
            }
            // A directional light with CastShadows off is never occluded (UE: a light without
            // PATHTRACER_FLAG_CAST_SHADOW_MASK traces no visibility ray), as the deferred pass shades it: the sun's
            // flag in sunRadiance.w, light 1's in light1Radiance.w (GIFrame.glslh).
            bool PathTracingDirectionalCastsShadows(uint d)
            {
                return (d == 0u ? giFrame.sunRadiance.w : giFrame.light1Radiance.w) > 0.5;
            }
            // A sky with no light (the black cube of a view without an environment, or a black sky) is no light
            // source: its mean weight is 0, and every pdf of it would divide by that mean.
            bool PathTracingHasSky()
            {
                return SkyParams.x > 0u && PathTracingSkyMean(SkyParams.x, SkyParams.y) > 0.0;
            }

            // A directional light's cone: 1 - cos(theta max) from sin of its half angle (UE DirectionalLight_TraceLight).
            float PathTracingConeOneMinusCos(float sinHalfAngle)
            {
                const float s2 = sinHalfAngle * sinHalfAngle;
                return s2 < 0.01 ? s2 * (0.5 + 0.125 * s2) : 1.0 - sqrt(1.0 - s2);
            }

            // Defined with the area emitters below (the local light sample reaches it first).
            vec3 PathTracingSampleRectLight(PathTracingMaterial m, vec3 N, vec3 V, vec3 origin, PointLight source, vec2 u,
                                            inout uint rng);

            // UE EstimateLight: the light's share in the choice at P.
            float PathTracingEstimate(uint light, vec3 P)
            {
                if (light == 0u || light == 2u)
                {
                    const uint d = light == 0u ? 0u : 1u;
                    return PathTracingHasDirectional(d) ? PathTracingLuminance(PathTracingDirectionalRadiance(d)) : 0.0;
                }
                if (light == 1u)
                    return PathTracingHasSky() ? PathTracingSkyEstimate(SkyParams.x, SkyParams.y) : 0.0;
                const uint i = light - kPathTracingFirstLocalLight;
                if (i < PathCounts.x)
                    return PathTracingLuminance(DesertPointLightAt(pointLights[i], P).Radiance);
                return PathTracingLuminance(DesertSpotLightAt(spotLights[i - PathCounts.x], P).Radiance);
            }

            float PathTracingEstimateTotal(vec3 P)
            {
                float total = 0.0;
                const uint lights = kPathTracingFirstLocalLight + PathCounts.x + PathCounts.y;
                for (uint l = 0u; l < lights; ++l)
                    total += PathTracingEstimate(l, P);
                return total;
            }

            // ---- The choice of one light at a vertex (PathTracing.LightSampling). ----
            // 0, every light: each light's estimate is evaluated at the vertex and one is chosen in proportion to it
            // (UE EstimateLight), O(lights) per vertex.
            // 1, the light grid (NVIDIA RTXDI ReGIR, Common/PathTracingLightGrid.glslh): the sun, the sky and the moon
            // keep their estimates; the local lights are kPathTracingLightGridDraws slots drawn uniformly from the
            // vertex's cell, resampled once more here by the light's unshadowed f * cos at the vertex (RTXDI's
            // initial-sample RIS). Each drawn slot (y_i, W_i) carries an unbiased contribution weight, so
            //   L_est = (1 / K) sum_i estimate(y_i) W_i
            // is an unbiased estimate of what mode 0 sums over the local lights, and the light resampled from the K
            // carries W = (1 / target(y)) (1 / K) sum_i target(y_i) W_i. The choice between the two parts is made
            // with L_est in place of the exact sum, and both the light sample and the material ray's MIS weight read
            // the same choice: the estimator, conditioned on the slots drawn, is RIS's, and RIS is unbiased (the
            // accumulation converges to mode 0's image). A vertex outside the grid takes mode 0.
            const uint kPathTracingLightGridDraws = 8u;
            // The share every light whose emitter is not wholly below the vertex's horizon keeps in the resampling
            // target beside f * cos toward its centre: a sample of the sphere may lie above the horizon while its
            // centre is below it, and the target must not be 0 where the light sample is not.
            const float kPathTracingLightTargetFloor = 0.01;

            struct PathTracingLightChoice
            {
                float Total;       // the normaliser of the choice: the sun, sky and moon estimates + the local part
                float LocalTotal;  // the local part of Total (L_est); < 0: mode 0, every light by its estimate
                uint  Local;       // the resampled local light (kPathTracingLightGridNone: none)
                float LocalWeight; // its W
            };

            // The resampling target of local light @p local at the vertex: its estimate times the material's f * cos
            // toward its centre (+ the floor); 0 when the whole emitter sphere is below the horizon of a
            // material that lets no light through.
            float PathTracingLocalLightTarget(PathTracingMaterial m, vec3 P, vec3 N, vec3 V, uint local, float estimate)
            {
                if (estimate <= 0.0)
                    return 0.0;
                const bool  point        = local < PathCounts.x;
                const vec3  position     = point ? pointLights[local].position : spotLights[local - PathCounts.x].position;
                const float sourceRadius = point ? pointLights[local].sourceRadius
                                                 : spotLights[local - PathCounts.x].sourceRadius;
                const vec3  toLight      = position - P;
                const float dist         = length(toLight);
                if (dist <= sourceRadius)
                    return estimate * (1.0 + kPathTracingLightTargetFloor);
                const vec3 L = toLight / dist;
                if (dot(N, L) < -sourceRadius / dist && !PathTracingReaches(m, dot(N, L)))
                    return 0.0;
                const float bsdf = PathTracingLuminance(PathTracingEvaluateCos(m, N, V, L));
                return estimate * (max(bsdf, 0.0) + kPathTracingLightTargetFloor);
            }

            PathTracingLightChoice PathTracingChooseLights(PathTracingMaterial m, vec3 P, vec3 N, vec3 V, inout uint rng)
            {
                PathTracingLightChoice choice;
                choice.LocalTotal  = -1.0;
                choice.Local       = kPathTracingLightGridNone;
                choice.LocalWeight = 0.0;
                const uint cell    = PathTracingLightGridCell(P, LightGrid, LightGridSize);
                if (cell == kPathTracingLightGridNone)
                {
                    choice.Total = PathTracingEstimateTotal(P);
                    return choice;
                }
                float localTotal   = 0.0;
                float weightSum    = 0.0;
                float chosenTarget = 0.0;
                for (uint k = 0u; k < kPathTracingLightGridDraws; ++k)
                {
                    const uint  pick = min(uint(PathTracingRandom(rng) * float(LightGridSize.w)), LightGridSize.w - 1u);
                    const uvec2 slot = lightGrid[cell * LightGridSize.w + pick];
                    if (slot.x == kPathTracingLightGridNone)
                        continue;
                    const float W        = uintBitsToFloat(slot.y);
                    const float estimate = PathTracingEstimate(kPathTracingFirstLocalLight + slot.x, P);
                    localTotal += estimate * W;
                    const float target = PathTracingLocalLightTarget(m, P, N, V, slot.x, estimate);
                    const float weight = target * W;
                    if (weight <= 0.0)
                        continue;
                    weightSum += weight;
                    if (PathTracingRandom(rng) * weightSum < weight)
                    {
                        choice.Local = slot.x;
                        chosenTarget = target;
                    }
                }
                choice.LocalTotal  = localTotal / float(kPathTracingLightGridDraws);
                choice.LocalWeight = choice.Local != kPathTracingLightGridNone
                                         ? weightSum / (float(kPathTracingLightGridDraws) * chosenTarget)
                                         : 0.0;
                choice.Total = PathTracingEstimate(0u, P) + PathTracingEstimate(1u, P) + PathTracingEstimate(2u, P) +
                               choice.LocalTotal;
                return choice;
            }

            // Next event estimation at a hit: one light of @p choice, its sample weighted against the material's
            // density (area lights: the sun's cone, the sky); delta lights take the whole weight.
            vec3 PathTracingSampleLights(PathTracingMaterial m, vec3 P, vec3 N, vec3 V, vec3 origin,
                                         PathTracingLightChoice choice, inout uint rng)
            {
                if (choice.Total <= 0.0)
                    return vec3(0.0);
                const uint lights = kPathTracingFirstLocalLight + PathCounts.x + PathCounts.y;
                const bool grid   = choice.LocalTotal >= 0.0;
                float      pick   = PathTracingRandom(rng) * choice.Total;
                uint       chosen = grid ? kPathTracingLightGridNone : lights - 1u;
                float      share  = 0.0;
                for (uint l = 0u; l < (grid ? kPathTracingFirstLocalLight : lights); ++l)
                {
                    share = PathTracingEstimate(l, P);
                    if (pick < share)
                    {
                        chosen = l;
                        break;
                    }
                    pick -= share;
                }
                float pickPdf;
                if (chosen == kPathTracingLightGridNone)
                {
                    // The grid's local part, chosen with probability LocalTotal / Total; its light's density within
                    // it is 1 / W.
                    if (choice.Local == kPathTracingLightGridNone || choice.LocalTotal <= 0.0)
                        return vec3(0.0);
                    chosen  = kPathTracingFirstLocalLight + choice.Local;
                    pickPdf = choice.LocalTotal / (choice.Total * choice.LocalWeight);
                }
                else
                    pickPdf = share / choice.Total;
                if (pickPdf <= 0.0)
                    return vec3(0.0);
                const vec2 u = PathTracingRandom2(rng);
                if (chosen == 0u || chosen == 2u)
                {
                    const uint  d        = chosen == 0u ? 0u : 1u;
                    const vec3  toLight  = PathTracingDirectionalToLight(d);
                    const float sinHalf  = PathTracingDirectionalSinHalfAngle(d);
                    vec3        L        = toLight;
                    float       lightPdf = 0.0; // 0: a delta direction, no MIS
                    if (sinHalf > 0.0)
                    {
                        // UE UniformSampleConeRobust over the source angle.
                        const float oneMinusCos = PathTracingConeOneMinusCos(sinHalf);
                        const float cosTheta    = 1.0 - u.x * oneMinusCos;
                        const float sinTheta    = sqrt(max(1.0 - cosTheta * cosTheta, 0.0));
                        const float phi         = 2.0 * PI * u.y;
                        L        = PathTracingBasis(toLight) * vec3(sinTheta * cos(phi), sinTheta * sin(phi), cosTheta);
                        lightPdf = 1.0 / (2.0 * PI * oneMinusCos);
                    }
                    if (gPathTracingWaterRow != kPathTracingNoWater)
                    {
                        // Under water the light reaches the vertex only through the refracting surface: the one
                        // connection MNEE solves (a material ray from here skips the discs, PathTracingMissRadiance).
                        vec3 refracted;
                        vec3 caustic;
                        if (!PathTracingWaterCausticSun(origin, L, gPathTracingWaterRow, rng, refracted, caustic) ||
                            !PathTracingReaches(m, dot(N, refracted)))
                            return vec3(0.0);
                        return PathTracingBsdfCos(m, N, V, refracted) * PathTracingDirectionalRadiance(d) * caustic /
                               pickPdf;
                    }
                    if (!PathTracingReaches(m, dot(N, L)))
                        return vec3(0.0);
                    const vec3 start = PathTracingOriginToward(m, origin, N, L);
                    // The sun's light crosses the clouds and the fog on its way down: the air media's transmittance
                    // (Common/PathTracingVolumes.glslh), with or without the light's shadow ray.
                    const vec3 transmittance = PathTracingDirectionalCastsShadows(d)
                                                   ? PathTracingTransmittance(start, L, 1.0e9, rng)
                                                   : PathTracingMediaTransmittance(start, L, 1.0e9, rng);
                    if (all(lessThanEqual(transmittance, vec3(0.0))))
                        return vec3(0.0);
                    // radiance / pdf of the cone sample is the light's colour (the cone's radiance is normalised by
                    // its solid angle, UE DirectionalLight_SampleLight).
                    const float weight = lightPdf > 0.0
                                             ? PathTracingMISWeightPower(pickPdf * lightPdf, PathTracingBsdfPdf(m, N, V, L))
                                             : 1.0;
                    return PathTracingBsdfCos(m, N, V, L) * PathTracingDirectionalRadiance(d) * transmittance *
                           (weight / pickPdf);
                }
                if (chosen == 1u)
                {
                    const PathTracingSkySample s = PathTracingSkySampleLight(u, SkyParams.x, SkyParams.y);
                    if (s.Pdf <= 0.0 || !PathTracingReaches(m, dot(N, s.Direction)))
                        return vec3(0.0);
                    const vec3 transmittance = PathTracingTransmittance(
                        PathTracingOriginToward(m, origin, N, s.Direction), s.Direction, 1.0e9, rng);
                    if (all(lessThanEqual(transmittance, vec3(0.0))))
                        return vec3(0.0);
                    const float weight = PathTracingMISWeightPower(pickPdf * s.Pdf, PathTracingBsdfPdf(m, N, V, s.Direction));
                    return PathTracingBsdfCos(m, N, V, s.Direction) * s.Radiance * transmittance * weight /
                           (pickPdf * s.Pdf);
                }
                const uint  i = chosen - kPathTracingFirstLocalLight;
                if (i < PathCounts.x && pointLights[i].rectHalfWidth > 0.0)
                    return PathTracingSampleRectLight(m, N, V, origin, pointLights[i], u, rng) / pickPdf;
                DesertLight light;
                vec3        position;
                float       sourceRadius;
                int         shadowFlags;
                if (i < PathCounts.x)
                {
                    light        = DesertPointLightAt(pointLights[i], P);
                    position     = pointLights[i].position;
                    sourceRadius = pointLights[i].sourceRadius;
                    shadowFlags  = pointLights[i].shadowFlags;
                }
                else
                {
                    light        = DesertSpotLightAt(spotLights[i - PathCounts.x], P);
                    position     = spotLights[i - PathCounts.x].position;
                    sourceRadius = spotLights[i - PathCounts.x].sourceRadius;
                    shadowFlags  = spotLights[i - PathCounts.x].shadowFlags;
                }
                float      reach;
                const vec3 toLight = SampleLightSourceSphere(normalize(position - origin), distance(position, origin),
                                                             sourceRadius, u, reach);
                if (!PathTracingReaches(m, dot(N, toLight)))
                    return vec3(0.0);
                // A light with CastShadows off has no shadow ray (UE PATHTRACER_FLAG_CAST_SHADOW_MASK), as in the
                // raster and the GI hits.
                const vec3 transmittance =
                    DesertLightCastsShadows(shadowFlags)
                        ? PathTracingTransmittance(PathTracingOriginToward(m, origin, N, toLight), toLight, reach, rng)
                        : PathTracingMediaTransmittance(PathTracingOriginToward(m, origin, N, toLight), toLight, reach,
                                                        rng);
                return PathTracingBsdfCos(m, N, V, toLight) * light.Radiance * transmittance / pickPdf;
            }

            // ---- A rect light as an area emitter (UE PathTracing RectLight_SampleLight). ----
            // A point drawn uniformly on the part of the rect the barn doors let the vertex see (the same clip as
            // the raster's DesertRectLightAt, Mesh/LightSources.glslh), its area density turned into solid angle
            // by dist^2 / cos at the emitter. The payload's intensity is the emitted luminance, the IES profile is
            // read by the direction from the rect's centre and the attenuation radius windows it, as in the raster.
            // A rect is not in the TLAS, so no material ray meets it: the light sample carries the whole weight.
            vec3 PathTracingSampleRectLight(PathTracingMaterial m, vec3 N, vec3 V, vec3 origin, PointLight source, vec2 u,
                                            inout uint rng)
            {
                const vec3  normal    = cross(source.axisX, source.axisY);
                const vec3  fromLight = origin - source.position;
                const float depth     = dot(fromLight, normal);
                const float lateralX  = dot(fromLight, source.axisX);
                const float lateralY  = dot(fromLight, source.axisY);
                const float x1 = RectLightBarnDoorLimit(source.rectHalfWidth, lateralX, depth, source.rectBarnReach,
                                                        source.rectBarnDepth);
                const float x0 = -RectLightBarnDoorLimit(source.rectHalfWidth, -lateralX, depth, source.rectBarnReach,
                                                         source.rectBarnDepth);
                const float y1 = RectLightBarnDoorLimit(source.rectHalfHeight, lateralY, depth, source.rectBarnReach,
                                                        source.rectBarnDepth);
                const float y0 = -RectLightBarnDoorLimit(source.rectHalfHeight, -lateralY, depth, source.rectBarnReach,
                                                         source.rectBarnDepth);
                const float centreDist = length(fromLight);
                if (depth <= 0.0 || x1 <= x0 || y1 <= y0 || centreDist >= source.radius)
                    return vec3(0.0);
                const vec3  onRect  = source.position + source.axisX * mix(x0, x1, u.x) + source.axisY * mix(y0, y1, u.y);
                const vec3  toPoint = onRect - origin;
                const float dist    = length(toPoint);
                if (dist <= 0.0)
                    return vec3(0.0);
                const vec3  L         = toPoint / dist;
                const float cosEmit   = -dot(L, normal);
                if (cosEmit <= 0.0 || !PathTracingReaches(m, dot(N, L)))
                    return vec3(0.0);
                const vec3 transmittance =
                    DesertLightCastsShadows(source.shadowFlags)
                        ? PathTracingTransmittance(PathTracingOriginToward(m, origin, N, L), L, dist, rng)
                        : PathTracingMediaTransmittance(PathTracingOriginToward(m, origin, N, L), L, dist, rng);
                if (all(lessThanEqual(transmittance, vec3(0.0))))
                    return vec3(0.0);
                const float area   = (x1 - x0) * (y1 - y0);
                const float window = 1.0 - centreDist / source.radius;
                const float ies    = DesertIesProfileFactor(source.iesAtlasTexture, source.iesProfileRow,
                                                            fromLight / centreDist, normal, source.axisX);
                // UE light function: the rect's tile, by the same direction from its centre as the profile (the
                // raster's DesertRectLightAt, Mesh/LightSources.glslh); 1 without a tile.
                const vec3 lightFunction = DesertOmniLightFunction(source.lightFunctionAtlasTexture,
                                                                   source.lightFunctionTile, fromLight / centreDist,
                                                                   normal, source.axisX);
                // radiance / pdf: luminance x (area x cos at the emitter / dist^2), the sample's solid angle.
                const vec3 radiance = source.color * (source.intensity * window * ies) * lightFunction;
                return PathTracingBsdfCos(m, N, V, L) * radiance * transmittance * (area * cosEmit / (dist * dist));
            }

            // ---- The emissive triangles. ----
            bool PathTracingHasEmissive()
            {
                return EmissiveLightsTriangleCount(EmissiveCounts, EmissiveDynamicCounts) > 0u &&
                       EmissiveLightsTotal(EmissiveCounts, EmissiveDynamicCounts) > 0.0;
            }

            // The list's row of the triangle the last material ray met (kEmissiveNone: not in the list).
            uint PathTracingEmissiveTriangleOfHit()
            {
                return EmissiveLightsTriangleOfHit(payload.InstanceIndex, payload.GeometryIndex, payload.PrimitiveIndex,
                                                   EmissiveCounts);
            }

            // Next event estimation over the emissive triangles from @p origin (the vertex's offset origin, @p coneWidth
            // its ray cone): a triangle by power, a point by area, its solid-angle density weighed against the material's.
            vec3 PathTracingSampleEmissive(PathTracingMaterial m, vec3 N, vec3 V, vec3 origin, float coneWidth,
                                           inout uint rng)
            {
                const float pick = PathTracingRandom(rng);
                const vec2  u    = PathTracingRandom2(rng);
                if (!PathTracingHasEmissive())
                    return vec3(0.0);
                const uint triangle = EmissiveLightsPick(pick, EmissiveCounts, EmissiveDynamicCounts);
                if (triangle >= EmissiveLightsTriangleCount(EmissiveCounts, EmissiveDynamicCounts))
                    return vec3(0.0);
                const EmissiveTriangle t       = EmissiveLightsTriangle(triangle, EmissiveCounts);
                const vec3             point   = EmissiveLightsSamplePoint(t, u);
                const vec3             start   = PathTracingOriginToward(m, origin, N, point - m.Position);
                const vec3             toPoint = point - start;
                const float            dist    = length(toPoint);
                if (dist <= 0.0)
                    return vec3(0.0);
                const vec3 L = toPoint / dist;
                if (!PathTracingReaches(m, dot(N, L)))
                    return vec3(0.0);
                const float lightPdf = EmissiveLightsSolidAnglePdf(
                    t, EmissiveLightsPickPdf(triangle, EmissiveCounts, EmissiveDynamicCounts), dist, dot(EmissiveLightsNormal(t), L));
                if (lightPdf <= 0.0)
                    return vec3(0.0);
                // Past the point by a margin, so the closest hit can land on the sampled triangle itself; anything
                // else it meets first occludes it.
                PathTracingTraceMaterialTo(start, L, coneWidth, dist * 1.001 + 0.1);
                if (payload.HitT < 0.0 || PathTracingEmissiveTriangleOfHit() != triangle)
                    return vec3(0.0);
                const vec3  emitted = payload.Emissive;
                const float weight  = PathTracingMISWeightPower(lightPdf, PathTracingBsdfPdf(m, N, V, L));
                return PathTracingBsdfCos(m, N, V, L) * emitted * PathTracingMediaTransmittance(start, L, dist, rng) *
                       (weight / lightPdf);
            }

            // The weight of emission a material ray met (drawn with density @p bsdfPdf along @p dir; < 0: the camera
            // ray): the power heuristic against the emissive sampler's density of the same point from the vertex the
            // ray left. A surface not in the list cannot be sampled as a light, so its emission takes the whole weight.
            float PathTracingEmissiveHitWeight(vec3 dir, float bsdfPdf)
            {
                if (bsdfPdf < 0.0 || !PathTracingHasEmissive())
                    return 1.0;
                const uint triangle = PathTracingEmissiveTriangleOfHit();
                if (triangle >= EmissiveLightsTriangleCount(EmissiveCounts, EmissiveDynamicCounts))
                    return 1.0;
                const EmissiveTriangle t        = EmissiveLightsTriangle(triangle, EmissiveCounts);
                const float            lightPdf = EmissiveLightsSolidAnglePdf(
                    t, EmissiveLightsPickPdf(triangle, EmissiveCounts, EmissiveDynamicCounts), payload.HitT,
                    dot(EmissiveLightsNormal(t), dir));
                return PathTracingMISWeightPower(bsdfPdf, lightPdf);
            }

            // What a material ray that left the scene sees: the sky, and each directional light's disc when it has a
            // size. Weighted against the light sampler of the vertex it left (lightPickSky / lightPickDirectional: that
            // vertex's choice probabilities, x the sun, y light 1; bsdfPdf < 0: a camera ray, nothing to weigh). The air media
            // between, the clouds among them, are the free flight's (PathTracingSampleAirMedium): the camera's cube carries
            // no clouds in a path-traced view, so they are not counted twice. !@p directionalDiscs: the ray left a vertex
            // under water, whose directional light is MNEE's connection alone (PathTracingWaterCausticSun).
            vec3 PathTracingMissRadiance(vec3 direction, float bsdfPdf, float lightPickSky, vec2 lightPickDirectional,
                                         bool directionalDiscs)
            {
                vec3 radiance = vec3(0.0);
                if (bsdfPdf < 0.0)
                    radiance += ApplySkyGain(textureLod(EnvironmentSpecularTexture,
                                                        SkyLookDirection(direction, giFrame.skyYawCosSin.xy), 0.0).rgb,
                                             giFrame.skyGain.rgb);
                else if (PathTracingHasSky())
                {
                    const vec4 sky = PathTracingSkyEval(direction, SkyParams.x, SkyParams.y);
                    radiance += sky.rgb * PathTracingMISWeightPower(bsdfPdf, lightPickSky * sky.w);
                }
                for (uint d = 0u; directionalDiscs && d < 2u; ++d)
                {
                    const float sinHalf = PathTracingDirectionalSinHalfAngle(d);
                    if (!PathTracingHasDirectional(d) || sinHalf <= 0.0)
                        continue;
                    const float oneMinusCos = PathTracingConeOneMinusCos(sinHalf);
                    if (1.0 - dot(direction, PathTracingDirectionalToLight(d)) < oneMinusCos)
                    {
                        const float solidAngle = 2.0 * PI * oneMinusCos;
                        const float pick       = d == 0u ? lightPickDirectional.x : lightPickDirectional.y;
                        const float weight =
                            bsdfPdf < 0.0 ? 1.0 : PathTracingMISWeightPower(bsdfPdf, pick / solidAngle);
                        radiance += PathTracingDirectionalRadiance(d) * (weight / solidAngle);
                    }
                }
                return radiance;
            }

            // UE PathTracingCore.ush AccumulateRadiance (r.PathTracing.MaxPathIntensity): one contribution of a path,
            // scaled down with its hue kept so that its largest channel is at most SunParams.w, unless @p cameraRay
            // (what the camera ray itself sees is never clamped). Bounds the pixel's variance - the fireflies - at the
            // price of a bias toward darker highlights.
            void PathTracingAccumulate(inout vec3 radiance, vec3 contribution, bool cameraRay)
            {
                const float brightest = max(contribution.r, max(contribution.g, contribution.b));
                if (!cameraRay && SunParams.w > 0.0 && brightest > SunParams.w)
                    contribution *= SunParams.w / brightest;
                radiance += contribution;
            }

            // THE NEURAL RADIANCE CACHE'S SIDE OF THE TRACE (PATH_TRACING_NRC=1, the variant System::PathTracer runs
            // under PathTracing.RadianceCache Nrc; Engine/Graphic/Neural/NeuralRadianceCache.hpp "WHERE THE PATH
            // TRACER QUERIES IT" and "TRAINING PATHS" are the rules, Common/NeuralRadianceCache.glslh the records).
            // Every path slot of the frame writes its query (Weight 0: the path did not end in the cache); training
            // paths append their samples and self queries behind the counters.
            #ifndef PATH_TRACING_NRC
            #define PATH_TRACING_NRC 0
            #endif
            #if PATH_TRACING_NRC
            #include <Common/NeuralRadianceCache.glslh>

            layout(std430, binding = 30) writeonly buffer NrcQueriesUB
            {
                NrcQuery nrcQueries[];
            };
            layout(std430, binding = 31) writeonly buffer NrcTrainingSamplesUB
            {
                NrcTrainingSample nrcTrainingSamples[];
            };
            layout(std430, binding = 32) writeonly buffer NrcSelfQueriesUB
            {
                NrcVertex nrcSelfQueries[];
            };
            layout(std430, binding = 33) buffer NrcCountersUB
            {
                uint nrcCounters[];
            };
            // NeuralRadianceCache.hpp NrcTraceParams (a buffer: the push is full with the light grid's descriptor).
            // NrcParams x = the query capacity of each path's segment (> 0: the cache), y = training tile side,
            // z / w = this frame's pixel offset in the tile; NrcSpread x = spread threshold c, y = 1 training path in
            // y never stops on the spread rule, z = the throughput below which a training vertex gives no sample.
            layout(std430, binding = 34) readonly buffer NrcTraceParamsUB
            {
                DESERT_NrcTraceParams_MEMBERS
            };

            // Where the last traced path ended in the cache (PathTracingTracePath -> main, which writes the query once
            // the path's lobe sums are known): the vertex, the throughput reaching it (0: no query) and the first
            // bounce's specular share (the composite splits the cached radiance between the denoiser's lobes by it).
            // gNrcSlot: the query slot the path claimed in its segment (NRC_NO_SELF_QUERY: none).
            NrcVertex gNrcVertex;
            vec3      gNrcWeight;
            vec3      gNrcShare;
            uint      gNrcSlot;

            // The image's path @p segment (its index in this frame's paths) asks to end in the cache: the demand is
            // counted, and a slot of its segment is claimed - refused past the segment's capacity (NrcParams.x), and
            // the path then goes on as without the cache (unbiased; the next frames' capacity follows the demand).
            bool NrcClaimQuery(uint segment)
            {
                atomicAdd(nrcCounters[NRC_COUNTER_RENDER_QUERIES], 1u);
                const uint slot = atomicAdd(nrcCounters[NRC_COUNTER_SEGMENTS + segment], 1u);
                if (slot >= NrcParams.x)
                    return false;
                gNrcSlot = slot;
                return true;
            }

            NrcVertex NrcVertexAt(vec3 P, vec3 V, vec3 N, PathTracingMaterial m)
            {
                return NrcPackVertex(P, V, N, m.Roughness, MegaLightsDiffuseReflectance(m.BaseColor, m.Metallic),
                                     MegaLightsSpecularReflectance(m.BaseColor, m.Metallic, m.Roughness, N, V));
            }

            // Per channel a / b, 0 where b is 0 (a lobe without reflectance carries nothing to remodulate).
            vec3 NrcSafeDivide(vec3 a, vec3 b)
            {
                return vec3(b.x > 0.0 ? a.x / b.x : 0.0, b.y > 0.0 ? a.y / b.y : 0.0, b.z > 0.0 ? a.z / b.z : 0.0);
            }
            #endif

            // One path of the pixel: the camera ray, then up to PathCounts.w bounces. @p sampleIndex is the path's index
            // in the pixel's accumulation (paths summed before it + its place in this frame), so every path of the
            // pixel since the restart draws its own random sequence.
            // The denoiser's share of the path (Common/PathTracingDenoise.glslh), at its first opaque surface (glass
            // is looked through to the surface behind it): the guides (D_d, 1), (world normal, camera distance),
            // (D_s, roughness), (w * t, w) of the first bounce, and the two lobes of the radiance that surface
            // reflects (everything the path adds from its lighting on, clamped as the radiance is), each divided by
            // its reflectance. A path that meets no surface returns them all zero: its whole radiance is E.
            struct PathTracingDenoiseSample
            {
                vec4 Albedo;
                vec4 Normal;
                vec4 Specular;
                vec4 Hit;
                vec3 Diffuse;      // I_d
                vec3 SpecularLobe; // I_s
            };

            vec3 PathTracingTracePath(ivec2 pixel, ivec2 size, uint sampleIndex, out PathTracingDenoiseSample guide)
            {
                uint rng = PathTracingHash(uint(pixel.x) + PathTracingHash(uint(pixel.y) + PathTracingHash(sampleIndex + PathTracingHash(SkyParams.z))));

                // The camera ray through a uniformly chosen point of the pixel (a box filter) - or through its centre
                // when the upscaler denoises (CameraParams.x): the upscaler's jitter is then the sub-pixel position, as
                // for every raster signal it reconstructs.
                const vec2 subPixel = CameraParams.x != 0u ? vec2(0.5) : PathTracingRandom2(rng);
                const vec2 uv       = (vec2(pixel) + subPixel) / vec2(size);
                vec3       origin = cameraUB.CameraPos;
                vec3       dir    = normalize(ReconstructWorldPosition(uv, 0.5, cameraUB.InvJitteredViewProjection) - origin);
                guide.Albedo       = vec4(0.0);
                guide.Normal       = vec4(0.0);
                guide.Specular     = vec4(0.0);
                guide.Hit          = vec4(0.0);
                guide.Diffuse      = vec3(0.0);
                guide.SpecularLobe = vec3(0.0);
                bool guided        = false;
                vec3 unmodulated   = vec3(0.0); // E: the radiance gathered before the first opaque surface's lighting
                // The lobe split of R at the first surface: its light samples' specular part; the radiance summed
                // when its bounce left (everything after is the bounce's) and that bounce's specular share;
                // whether the first surface bounced at all, and whether the next segment is that bounce (its
                // length is the virtual image's distance).
                vec3 specularDirect = vec3(0.0);
                vec3 bounceStart    = vec3(0.0);
                vec3 bounceShare    = vec3(0.0);
                bool bounced        = false;
                bool firstBounce    = false;

                vec3  radiance     = vec3(0.0);
                vec3  throughput   = vec3(1.0);
                float bsdfPdf      = -1.0; // the density the current ray was drawn with; < 0: the camera ray
                float lightPickSky = 0.0;
                vec2  lightPickDirectional = vec2(0.0);
                float coneWidth    = 0.0;
                // The medium the path is in (UE PathTracingCore.ush 543-597): entered through the front face of a
                // glass or water interface, left through its back face; outside it the segments cross the air media.
                // pastGlass: an interface lies between the ray and the last vertex that sampled the lights - the
                // emissive light samples stop at it, so emission met past it takes the whole weight.
                // directionalDiscs: a material ray meets the directional lights' discs (not from under water, where
                // MNEE is the directional light's one connection).
                bool              pastGlass        = false;
                bool              inMedium         = false;
                PathTracingMedium medium           = kPathTracingNoMedium;
                uint              waterRow         = kPathTracingNoWater;
                bool              directionalDiscs = true;
                if (Counts.z > 0u)
                {
                    // A camera under water meets the surface above it from its back face; the surface names its
                    // body by its scene row (the TLAS custom index, PathTracingMedia.glslh).
                    PathTracingTraceMaterialMasked(origin, 0.0, vec3(0.0, 1.0, 0.0), 0.0, 1.0e9, kPathTracingMaskWater);
                    const uint row = DesertRayPayloadSceneRow(payload.Flags);
                    float      ior;
                    if (payload.HitT >= 0.0 && (payload.Flags & kDesertRayPayloadFrontFace) == 0u &&
                        PathTracingWaterMedium(row, medium, ior))
                    {
                        inMedium         = true;
                        waterRow         = row;
                        directionalDiscs = false;
                    }
                }
                // The ray is still the camera's: no material vertex scattered it yet (glass interfaces are delta
                // lobes and keep it), so what it meets is not clamped (PathTracingAccumulate).
                bool cameraRay  = true;
            #if PATH_TRACING_NRC
                // The spread (NeuralRadianceCache.hpp): a0 of the camera segment, a summed from the second opaque
                // surface on; a segment is the distance travelled since the last opaque vertex (glass crossings
                // summed: an interface neither grows the spread nor ends the path) and its density the BSDF's at
                // that vertex. The training path is the pixel's first of the frame in the tile's chosen pixel.
                const bool nrcOn       = NrcParams.x != 0u;
                const bool nrcTraining = nrcOn && sampleIndex == PathCounts.z && all(equal(uvec2(pixel) % NrcParams.y, NrcParams.zw));
                const bool nrcUnbiased = nrcTraining &&
                    PathTracingHash(uint(pixel.x) / NrcParams.y + PathTracingHash(uint(pixel.y) / NrcParams.y + PathTracingHash(SkyParams.z))) %
                            max(uint(NrcSpread.y), 1u) == 0u;
                uint  nrcSurfaces      = 0u;
                float nrcA0            = 0.0;
                float nrcSpread        = 0.0;
                float nrcSegment       = 0.0;
                float nrcPdf           = 0.0;
                bool  nrcImageEnded    = false; // the image's path ended in the cache; a training path goes on
                vec3  nrcImageRadiance = vec3(0.0);
                // A training path's vertices: features, the throughput reaching them and the radiance summed when
                // their emission was added; its end in the cache (the self query), if the suffix ended there.
                NrcVertex nrcVertices[NRC_MAX_TRAINING_VERTICES];
                vec3      nrcThroughputs[NRC_MAX_TRAINING_VERTICES];
                vec3      nrcRadiances[NRC_MAX_TRAINING_VERTICES];
                uint      nrcVertexCount   = 0u;
                bool      nrcSelf          = false;
                NrcVertex nrcEnd;
                nrcEnd.A                   = uvec4(0u);
                nrcEnd.B                   = uvec4(0u);
                vec3      nrcEndThroughput = vec3(0.0);
                gNrcWeight                 = vec3(0.0);
                gNrcShare                  = vec3(0.0);
                gNrcVertex                 = nrcEnd;
                gNrcSlot                   = NRC_NO_SELF_QUERY;
            #endif
                for (uint bounce = 0u;; ++bounce)
                {
                    PathTracingTraceMaterial(origin, dir, coneWidth);
                    if (firstBounce)
                    {
                        const float w = PathTracingDenoiseLuminance(bounceShare);
                        guide.Hit     = vec4(w * (payload.HitT < 0.0 ? kPathTracingDenoiseMissHitDistance : payload.HitT),
                                         w, 0.0, 0.0);
                        firstBounce   = false;
                    }
                    // Free flight to the hit (or out to the sky) through the medium the path is in, or the air
                    // media (UE PathTracingCore.ush 715-770): a collision before the hit is a medium vertex.
                    const float       segment = payload.HitT < 0.0 ? 1.0e9 : payload.HitT;
                    float             flight;
                    vec3              flightWeight;
                    PathTracingMedium scatterer = medium;
                    bool              scattered;
                    if (inMedium)
                        scattered = PathTracingSampleInteriorMedium(medium, throughput, segment, rng, flight, flightWeight);
                    else
                    {
                        scattered = PathTracingSampleAirMedium(origin, dir, segment, rng, flight, scatterer, flightWeight);
                        if (scattered)
                            PathTracingAccumulate(radiance, throughput * PathTracingAirEmission(origin + dir * flight),
                                                  cameraRay);
                    }
                    throughput *= flightWeight;
                    if (!scattered && payload.HitT < 0.0)
                    {
                        PathTracingAccumulate(radiance,
                                              throughput * PathTracingMissRadiance(dir, bsdfPdf, lightPickSky,
                                                                                   lightPickDirectional, directionalDiscs),
                                              cameraRay);
                        break;
                    }
            #if PATH_TRACING_NRC
                    nrcSegment += flight;
            #endif
                    vec3 P = origin + dir * flight; // a subsurface walk moves the vertex to its exit
                    vec3 N = scattered ? -dir : payload.Normal;
                    vec3 V = -dir;
                    coneWidth += SunParams.y * flight;
                    // The next rays leave the surface by an offset that grows with the distance travelled, so they do
                    // not meet the triangle they start on.
                    const float offset = 0.05 + 1.0e-5 * length(P - cameraUB.CameraPos);
                    PathTracingMaterial m;
                    // The hit's own material, point and normal: the denoiser's guide of the first surface, kept
                    // before a subsurface walk replaces the vertex by its exit (or leaves the specular lobes alone).
                    PathTracingMaterial guideMaterial;
                    vec3                guidePosition = P;
                    vec3                guideNormal   = N;
                    if (scattered)
                        m = PathTracingPhaseOf(P, N, scatterer);
                    else
                    {
                    const bool interface = PathTracingIsTransmissive();
                    if (!interface)
                    {
                        // The decals over the hit change its material before it emits or shades (UE ApplyDecal).
                        vec3  decalBaseColor = payload.BaseColor;
                        vec3  decalNormal    = payload.Normal;
                        float decalRoughness = payload.Roughness;
                        float decalMetallic  = payload.Metallic;
                        vec3  decalEmissive  = payload.Emissive;
                        PathTracingApplyDecals(P, decalBaseColor, decalNormal, decalRoughness, decalMetallic,
                                               decalEmissive);
                        payload.BaseColor = decalBaseColor;
                        payload.Normal    = decalNormal;
                        payload.Roughness = decalRoughness;
                        payload.Metallic  = decalMetallic;
                        payload.Emissive  = decalEmissive;
                        N                 = decalNormal;
                    }
                    // Emission the material ray met, weighed against the emissive light sampler.
                    if (any(greaterThan(payload.Emissive, vec3(0.0))))
                        PathTracingAccumulate(radiance,
                                              throughput * payload.Emissive *
                                                  PathTracingEmissiveHitWeight(dir, pastGlass ? -1.0 : bsdfPdf),
                                              cameraRay);
                    if (interface)
                    {
                        // A glass or water interface: reflect with the Fresnel probability, otherwise transmit; each
                        // choice's weight is its probability, so the throughput keeps only the tint. A refraction
                        // through the front face enters the medium behind it, through the back face leaves it. A
                        // water surface names its body's medium by its scene row; glass is a thin absorbing layer at
                        // its front face (its tint paid on entering, a clear medium behind it): the hit carries no
                        // thickness or mean free path of its material.
                        if (bounce >= PathCounts.w)
                            break;
                        const bool        front = (payload.Flags & kDesertRayPayloadFrontFace) != 0u;
                        const uint        row   = DesertRayPayloadSceneRow(payload.Flags);
                        PathTracingMedium behind;
                        float             ior;
                        const bool        water = PathTracingWaterMedium(row, behind, ior);
                        if (!water)
                        {
                            behind = kPathTracingNoMedium;
                            ior    = payload.Ior;
                        }
                        const bool  thin  = ior <= 1.0;
                        const float eta   = front ? 1.0 / ior : ior;
                        const float F     = thin ? 0.0 : PathTracingFresnelDielectric(max(dot(N, V), 0.0), eta);
                        pastGlass         = true;
                        if (PathTracingRandom(rng) < F)
                        {
                            // A mirror direction no light sample reaches: what it meets takes the whole weight.
                            dir     = reflect(dir, N);
                            origin  = P + N * offset;
                            bsdfPdf = -1.0;
                        }
                        else if (thin)
                        {
                            // Straight through: the direction, and so the last vertex's MIS state, is unchanged.
                            throughput *= payload.Transmission;
                            origin = P - N * offset;
                        }
                        else
                        {
                            if (front && !water)
                                throughput *= payload.Transmission;
                            dir      = refract(dir, N, eta);
                            origin   = P - N * offset;
                            inMedium = front && water;
                            medium   = behind;
                            waterRow = front && water ? row : kPathTracingNoWater;
                        }
                        continue;
                    }
                    m             = PathTracingMaterialOf(P, N, V);
                    guideMaterial = m;
                    guidePosition = P;
                    guideNormal   = N;
                    // SUBSURFACE (UE ProcessSubsurfaceRandomWalk; Common/PathTracingSubsurface.glslh): a hit with a
                    // subsurface profile, when the media turn it on, takes its diffuse lobe as a random walk inside
                    // the object - with the cosine lobe's probability p the walk replaces the vertex by its exit (a
                    // white Lambert surface, the walk's weight times the share the specular leaves, over p);
                    // otherwise the vertex shades its specular lobes alone, over 1 - p. The walk reads the payload
                    // the hit left (its front face), so it runs before any other ray.
                    const uint profile = DesertSubsurfaceProfileIndex(m.Model, m.Payload);
                    if (Counts.w == 1u && profile != 255u)
                    {
                        const uint  column = profile * SSSS_ATLAS_WIDTH;
                        const vec3  dmfp   = profileAtlas[column + SSSS_DIFFUSE_MEAN_FREE_PATH].rgb;
                        const float p      = m.LobeProbability.x;
                        if (any(greaterThan(dmfp, vec3(0.0))) && any(greaterThan(m.BaseColor, vec3(0.0))) && p > 0.0)
                        {
                            if (PathTracingRandom(rng) < p)
                            {
                                const DesertSlab slab =
                                    DesertShadingModelSlab(m.Model, PathTracingSurfaceOf(m, N, V), m.Payload);
                                const vec3 diffuseShare =
                                    (1.0 - m.Metallic) * (vec3(1.0) - DesertSlabFresnel(slab, max(dot(N, V), 0.0)));
                                const vec3 mfp = PathTracingSubsurfaceMeanFreePath(
                                    dmfp, profileAtlas[column + SSSS_SURFACE_ALBEDO].rgb, m.BaseColor);
                                vec3 exitPosition;
                                vec3 exitNormal;
                                vec3 walkWeight;
                                if (!PathTracingSubsurfaceWalk(P, N, dir, m.BaseColor, mfp,
                                                               DesertRayPayloadSceneRow(payload.Flags), rng,
                                                               exitPosition, exitNormal, walkWeight))
                                    break;
                                throughput *= diffuseShare * walkWeight / p;
                                P = exitPosition;
                                N = exitNormal;
                                V = exitNormal;
                                m = PathTracingLambertOf(P, N);
                            }
                            else
                            {
                                throughput /= 1.0 - p;
                                // The walk carries the diffuse and the light through the object; the lobes keep
                                // their densities, so the estimator stays the mixture's.
                                m.BaseColor    = vec3(0.0);
                                m.Transmission = vec3(0.0);
                            }
                        }
                    }
                    }
                    const bool firstSurface = !guided && !scattered;
                    if (firstSurface)
                    {
                        const PathTracingMaterial g = guideMaterial;
                        guide.Albedo   = vec4(MegaLightsDiffuseReflectance(g.BaseColor, g.Metallic), 1.0);
                        guide.Normal   = vec4(guideNormal, length(guidePosition - cameraUB.CameraPos));
                        guide.Specular = vec4(MegaLightsSpecularReflectance(g.BaseColor, g.Metallic, g.Roughness,
                                                                            guideNormal, -dir),
                                              g.Roughness);
                        guided         = true;
                        // Its own emission (added above) and all before it is E; the rest the path adds is R.
                        unmodulated = radiance;
                    }
            #if PATH_TRACING_NRC
                    if (nrcOn && !scattered)
                    {
                        // After the vertex's emission, before its light samples: the spread rule or the bounce limit
                        // ends the image's path here (never at the first surface), and the suffix of a training path
                        // by the same rule measured again from that vertex (the unbiased 1 in N only at the limit).
                        ++nrcSurfaces;
                        const float cosTheta = max(abs(dot(N, V)), 1.0e-4);
                        if (nrcSurfaces == 1u)
                            nrcA0 = nrcSegment * nrcSegment / (4.0 * PI * cosTheta);
                        else
                            nrcSpread += sqrt(nrcSegment * nrcSegment / max(nrcPdf * cosTheta, 1.0e-20));
                        nrcSegment             = 0.0;
                        const NrcVertex vertex = NrcVertexAt(P, V, N, m);
                        const bool      limit  = bounce >= PathCounts.w;
                        const bool      spread = nrcSpread * nrcSpread > NrcSpread.x * nrcA0;
                        if (!nrcImageEnded && nrcSurfaces >= 2u && (spread || limit) && NrcClaimQuery(sampleIndex - PathCounts.z))
                        {
                            gNrcVertex       = vertex;
                            gNrcWeight       = throughput;
                            nrcImageEnded    = true;
                            nrcImageRadiance = radiance;
                            if (!nrcTraining)
                                break;
                            nrcSpread = 0.0;
                            if (limit)
                            {
                                nrcSelf          = true;
                                nrcEnd           = vertex;
                                nrcEndThroughput = throughput;
                                break;
                            }
                        }
                        else if (nrcImageEnded && (limit || (spread && !nrcUnbiased)))
                        {
                            nrcSelf          = true;
                            nrcEnd           = vertex;
                            nrcEndThroughput = throughput;
                            break;
                        }
                        if (nrcTraining && nrcVertexCount < NRC_MAX_TRAINING_VERTICES)
                        {
                            nrcVertices[nrcVertexCount]    = vertex;
                            nrcThroughputs[nrcVertexCount] = throughput;
                            nrcRadiances[nrcVertexCount]   = radiance;
                            ++nrcVertexCount;
                        }
                    }
            #endif
                    const vec3  next  = scattered ? P : P + N * offset;
                    gPathTracingInMedium      = inMedium;
                    gPathTracingMedium        = medium;
                    gPathTracingWaterRow      = waterRow;
                    const PathTracingLightChoice choice = PathTracingChooseLights(m, P, N, V, rng);
                    // Each light sample is shared between the lobes by its own direction's f * cos (a sampler that
                    // returns before evaluating the BSDF returns nothing, so the reset share is never used).
                    vec3 before               = radiance;
                    gPathTracingSpecularShare = vec3(0.0);
                    PathTracingAccumulate(radiance, throughput * PathTracingSampleLights(m, P, N, V, next, choice, rng),
                                          false);
                    if (firstSurface)
                        specularDirect += (radiance - before) * gPathTracingSpecularShare;
                    before                    = radiance;
                    gPathTracingSpecularShare = vec3(0.0);
                    PathTracingAccumulate(radiance,
                                          throughput * PathTracingSampleEmissive(m, N, V, next, coneWidth, rng),
                                          false);
                    if (firstSurface)
                        specularDirect += (radiance - before) * gPathTracingSpecularShare;
                    if (bounce >= PathCounts.w)
                        break;
                    cameraRay = false;

                    // The probabilities the vertex's light sampler chose the sky and the directional lights with
                    // (the same choice its light sample was drawn from).
                    const float total = choice.Total;
                    lightPickSky = total > 0.0 ? PathTracingEstimate(1u, P) / total : 0.0;
                    lightPickDirectional = total > 0.0 ? vec2(PathTracingEstimate(0u, P), PathTracingEstimate(2u, P)) / total
                                                       : vec2(0.0);
                    const vec3 L = PathTracingSampleBsdf(m, N, V, rng);
                    bsdfPdf      = PathTracingBsdfPdf(m, N, V, L);
                    pastGlass        = false;
                    directionalDiscs = waterRow == kPathTracingNoWater;
            #if PATH_TRACING_NRC
                    nrcPdf = bsdfPdf;
            #endif
                    if (bsdfPdf <= 0.0)
                        break;
                    throughput *= PathTracingBsdfCos(m, N, V, L) / bsdfPdf;
                    if (firstSurface)
                    {
                        // Everything the path adds from here on is this bounce's, shared by its direction's f * cos.
                        bounceStart = radiance;
                        bounceShare = gPathTracingSpecularShare;
                        bounced     = true;
                        firstBounce = true;
                    }
                    // Russian roulette after the third bounce, on the throughput's largest channel (UE
                    // PathTracingCore.ush: continue with probability min(1, max(throughput))).
                    if (bounce >= 3u)
                    {
                        const float survive = min(max(throughput.r, max(throughput.g, throughput.b)), 1.0);
                        if (PathTracingRandom(rng) >= survive)
                            break;
                        throughput /= survive;
                    }
                    origin = PathTracingOriginToward(m, next, N, L);
                    dir    = L;
                }
            #if PATH_TRACING_NRC
                if (nrcTraining)
                {
                    // The training path's samples: vertex i learns L_i = (R_end - R_i) / T_i + (T_end / T_i) *
                    // cache(x_end), the second term through its self query (none past the capacity: the sample
                    // then learns the first term alone). A non-finite path gives none.
                    atomicAdd(nrcCounters[NRC_COUNTER_TRAINING_PATHS], 1u);
                    if (!any(isnan(radiance)) && !any(isinf(radiance)))
                    {
                        uint selfIndex = NRC_NO_SELF_QUERY;
                        if (nrcSelf)
                        {
                            const uint q = atomicAdd(nrcCounters[NRC_COUNTER_SELF_QUERIES], 1u);
                            if (q < NRC_MAX_TRAINING_PATHS)
                            {
                                nrcSelfQueries[q] = nrcEnd;
                                selfIndex         = q;
                            }
                        }
                        uint samples = 0u;
                        for (uint i = 0u; i < nrcVertexCount; ++i)
                            if (all(greaterThanEqual(nrcThroughputs[i], vec3(NrcSpread.z))))
                                ++samples;
                        uint slot = samples > 0u ? atomicAdd(nrcCounters[NRC_COUNTER_TRAINING_SAMPLES], samples) : 0u;
                        for (uint i = 0u; i < nrcVertexCount && slot < NRC_TRAINING_SAMPLES; ++i)
                        {
                            const vec3 t = nrcThroughputs[i];
                            if (!all(greaterThanEqual(t, vec3(NrcSpread.z))))
                                continue;
                            NrcTrainingSample trainingSample;
                            trainingSample.Vertex     = nrcVertices[i];
                            trainingSample.Radiance   = vec4((radiance - nrcRadiances[i]) / t, uintBitsToFloat(selfIndex));
                            trainingSample.Throughput = vec4(selfIndex != NRC_NO_SELF_QUERY ? nrcEndThroughput / t : vec3(0.0), 0.0);
                            nrcTrainingSamples[slot]  = trainingSample;
                            ++slot;
                        }
                    }
                }
                // The image keeps what its path gathered up to the cache vertex; the composite adds the cache there.
                if (nrcImageEnded)
                    radiance = nrcImageRadiance;
                if (any(isnan(gNrcWeight)) || any(isinf(gNrcWeight)))
                    gNrcWeight = vec3(0.0);
                gNrcShare = bounceShare;
            #endif
                // A NaN or infinite path would poison every later sample of the pixel: it is dropped (counted as
                // black), as UE's accumulation does.
                if (any(isnan(radiance)) || any(isinf(radiance)))
                {
                    radiance       = vec3(0.0);
                    unmodulated    = vec3(0.0);
                    specularDirect = vec3(0.0);
                    bounced        = false;
            #if PATH_TRACING_NRC
                    gNrcWeight = vec3(0.0);
            #endif
                }
                if (guided)
                {
                    // R_s = the light samples' specular part + the bounce's specular share of all after it; R_d the
                    // rest (R_d + R_s = R exactly, so remodulation returns the path's radiance).
                    const vec3 reflected  = max(radiance - unmodulated, vec3(0.0));
                    const vec3 afterward  = bounced ? max(radiance - bounceStart, vec3(0.0)) : vec3(0.0);
                    const vec3 specular   = min(specularDirect + afterward * bounceShare, reflected);
                    guide.Diffuse         = (reflected - specular) / guide.Albedo.rgb;
                    guide.SpecularLobe    = specular / guide.Specular.rgb;
                }
                return radiance;
            }

            // This frame's SkyParams.w paths of the pixel (PathTracing.PathsPerFrame, cut to what the total
            // PathTracing.SamplesPerPixel leaves), added to the running sum in one read and one write.
            void main()
            {
                const ivec2 pixel = ivec2(gl_LaunchIDEXT.xy);
                const ivec2 size  = imageSize(AccumulationTexture);
                if (pixel.x >= size.x || pixel.y >= size.y)
                    return;
                vec3 sum         = vec3(0.0);
                vec4 albedoSum   = vec4(0.0); // rgb D_d, a surface paths
                vec4 normalSum   = vec4(0.0); // xyz normal, w camera distance
                vec4 specularSum = vec4(0.0); // rgb D_s, a roughness
                vec4 hitSum      = vec4(0.0); // x w * t, y w
                vec4 diffuseSum  = vec4(0.0); // rgb I_d, a lum(I_d)^2
                vec4 lobeSum     = vec4(0.0); // rgb I_s, a lum(I_s)^2
                for (uint s = 0u; s < SkyParams.w; ++s)
                {
                    PathTracingDenoiseSample guide;
                    const vec3  radiance = PathTracingTracePath(pixel, size, PathCounts.z + s, guide);
                    const float d        = PathTracingDenoiseLuminance(guide.Diffuse);
                    const float l        = PathTracingDenoiseLuminance(guide.SpecularLobe);
                    sum += radiance;
                    albedoSum += guide.Albedo;
                    normalSum += guide.Normal;
                    specularSum += guide.Specular;
                    hitSum += guide.Hit;
                    diffuseSum += vec4(guide.Diffuse, d * d);
                    lobeSum += vec4(guide.SpecularLobe, l * l);
            #if PATH_TRACING_NRC
                    if (NrcParams.x != 0u)
                    {
                        // A claimed slot is always written: Throughput 0 (a path dropped as NaN after its claim)
                        // tells the composite to add nothing. The lobe weights carry the first bounce's share over
                        // that surface's reflectance and the path's lobe luminance before the cache (the composite
                        // completes lum^2).
                        if (gNrcSlot != NRC_NO_SELF_QUERY)
                        {
                            const bool   cached = any(greaterThan(gNrcWeight, vec3(0.0)));
                            NrcQueryData data;
                            data.Throughput     = cached ? gNrcWeight : vec3(0.0);
                            data.DiffuseWeight  = vec4(cached ? NrcSafeDivide(gNrcWeight * (1.0 - gNrcShare), guide.Albedo.rgb) : vec3(0.0), d);
                            data.SpecularWeight = vec4(cached ? NrcSafeDivide(gNrcWeight * gNrcShare, guide.Specular.rgb) : vec3(0.0), l);
                            data.Pixel          = uint(pixel.y) * uint(size.x) + uint(pixel.x);
                            NrcQuery query;
                            query.Vertex = gNrcVertex;
                            NrcPackQuery(data, query.Lobes, query.Weight);
                            nrcQueries[s * NrcParams.x + gNrcSlot] = query;
                        }
                    }
            #endif
                }
                const bool overwrite = PathCounts.z == 0u;
                const vec4 previous  = overwrite ? vec4(0.0) : imageLoad(AccumulationTexture, pixel);
                imageStore(AccumulationTexture, pixel, vec4(previous.rgb + sum, previous.a + float(SkyParams.w)));
                imageStore(GuideAlbedoTexture, pixel, albedoSum + (overwrite ? vec4(0.0) : imageLoad(GuideAlbedoTexture, pixel)));
                imageStore(GuideNormalTexture, pixel, normalSum + (overwrite ? vec4(0.0) : imageLoad(GuideNormalTexture, pixel)));
                imageStore(GuideSpecularTexture, pixel, specularSum + (overwrite ? vec4(0.0) : imageLoad(GuideSpecularTexture, pixel)));
                imageStore(GuideHitTexture, pixel, hitSum + (overwrite ? vec4(0.0) : imageLoad(GuideHitTexture, pixel)));
                imageStore(DemodulatedDiffuseTexture, pixel, diffuseSum + (overwrite ? vec4(0.0) : imageLoad(DemodulatedDiffuseTexture, pixel)));
                imageStore(DemodulatedSpecularTexture, pixel, lobeSum + (overwrite ? vec4(0.0) : imageLoad(DemodulatedSpecularTexture, pixel)));
            }
        }

        Miss
        {
            #include <Common/RayTracingPayload.glslh>

            layout(location = 0) rayPayloadInEXT DesertRayPayload payload;

            void main()
            {
                payload.HitT = -1.0;
            }
        }
    }
}

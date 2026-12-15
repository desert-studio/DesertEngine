#pragma once

#include <Common/Content/AssetEnvelope.hpp>
#include <Common/Core/ResultStr.hpp>
#include <Editor/Import/ImportResult.hpp>
#include <Engine/Core/PostProcessSettings.hpp>
#include <Engine/Assets/Serialization/Mesh.hpp>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <glm/glm.hpp>

// A WHOLE SOURCE SCENE AS THE EDITOR IMPORTS IT (UE: a Datasmith / USD stage import, not a mesh import).
//
// IAssetImporter turns one source file into ONE mesh asset. A scene source (a .blend with geometry-node scatter,
// collection instances, a world and lights) is a different thing: unique meshes, each placed many times, plus the
// light and the view. This header is the one description of that, and the only thing the halves of the import
// share:
//
//   reader  (one per source format; Import/Blend/BlendSceneReader.cpp)   source file  -> SourceScene
//   builder (format-blind;          Import/Scene/SceneBuilder.cpp)       SourceScene  -> assets + a .desce
//
// EVERYTHING HERE IS ALREADY THE ENGINE'S: centimetres, Y up, right-handed, -Z forward (a Blender point (x, y, z)
// in metres is (100 x, 100 z, -100 y)); matrices are world matrices; illuminance is lux; angles are degrees. The
// builder converts nothing.
//
// NOTHING IS REALIZED. A mesh is stored once, whatever the number of its placements; the reader refuses a source
// it would have to realize to read.
namespace Desert::Editor
{
    /// The dictionary keys a Blender material is read into (SourceMaterial, MaterialImportContract.hpp). They are
    /// the wire between the reader and the shader templates' `Import { }` blocks; a key the reader would emit that
    /// is not listed here is a refusal of the reader, not a new key.
    namespace BlenderMaterialKey
    {
        inline constexpr const char* kBaseColor        = "blender.BaseColor";        ///< value rgba and/or texture
        inline constexpr const char* kMetallic         = "blender.Metallic";         ///< value and/or one-channel texture
        inline constexpr const char* kRoughness        = "blender.Roughness";        ///< value and/or one-channel texture
        inline constexpr const char* kNormal           = "blender.Normal";           ///< tangent-space normal texture
        inline constexpr const char* kNormalStrength   = "blender.NormalStrength";   ///< value
        inline constexpr const char* kEmission         = "blender.Emission";         ///< value rgb and/or texture
        inline constexpr const char* kEmissionStrength = "blender.EmissionStrength"; ///< value
        inline constexpr const char* kAlphaCutoff      = "blender.alphaCutoff";      ///< value; 0.5 for a hashed material
        inline constexpr const char* kAlphaMask        = "blender.alphaMask";        ///< the texture and channel alpha is read from
        inline constexpr const char* kHeight           = "blender.Height";           ///< the Displacement node's height texture
        inline constexpr const char* kHeightScaleCm    = "blender.HeightScaleCm";    ///< its Scale, metres -> cm
        inline constexpr const char* kHeightCenter     = "blender.HeightCenter";     ///< its Midlevel
        inline constexpr const char* kSubsurfaceColor  = "blender.SubsurfaceColor";  ///< the Translucent BSDF's colour
        inline constexpr const char* kUVScale          = "blender.uvScale";          ///< the Mapping node's scale
        inline constexpr const char* kUVOffset         = "blender.uvOffset";         ///< the Mapping node's location
        /// 1 when the material does not cull back faces (MaterialData::TwoSided, FillFromTemplate reads
        /// `<format>.doubleSided`).
        inline constexpr const char* kDoubleSided = "blender.doubleSided";

        /// The SECOND layer of a Mix Shader of two Principled BSDFs (SourceMaterialKey::kLayered): the same reading
        /// as the keys above, under "blender.layer."; LayeredSurface.shader's Import rows take them.
        inline constexpr const char* kLayerBaseColor      = "blender.layer.BaseColor";
        inline constexpr const char* kLayerMetallic       = "blender.layer.Metallic";
        inline constexpr const char* kLayerRoughness      = "blender.layer.Roughness";
        inline constexpr const char* kLayerNormal         = "blender.layer.Normal";
        inline constexpr const char* kLayerNormalStrength = "blender.layer.NormalStrength";
        inline constexpr const char* kLayerUVScale        = "blender.layer.uvScale";
        inline constexpr const char* kLayerUVOffset       = "blender.layer.uvOffset";
        /// The mix factor baked by Blender into the mesh's render UV layer: the second layer's weight in R.
        inline constexpr const char* kLayerMask = "blender.layerMask";
    } // namespace BlenderMaterialKey

    /// Format-neutral facts every adapter states the same way (as "source.alphaMask" already is,
    /// StandardSurfaceMasked.shader). FoliageSurface requires kFoliage and kTwoSided; the Assimp adapter emits both
    /// where it emitted "fbx.doubleSided" together with "fbx.alphaMask", the Blender reader for a material whose
    /// surface holds a Translucent BSDF; LayeredSurface requires kLayered, which the Blender reader states for a Mix
    /// Shader of two Principled BSDFs blended by a linked factor.
    ///
    /// The "source." space holds SELECTOR FACTS only: a key there carries no data a template copies into a property,
    /// it only says which template fits (the template's `Requires`). The data itself travels under the format's own
    /// keys (the alpha mask's texture and channel under "blender.alphaMask"), so a selector fact no template row reads
    /// is not an unimported value (FillFromTemplate's census skips it).
    namespace SourceMaterialKey
    {
        inline constexpr std::string_view kSelectorPrefix = "source.";

        inline constexpr const char* kAlphaMask = "source.alphaMask";
        inline constexpr const char* kFoliage   = "source.foliage";
        inline constexpr const char* kTwoSided  = "source.twoSided";
        inline constexpr const char* kLayered   = "source.layered";

        /// True for a key of the selector-fact space: consumed by a template's `Requires`, never by an Import row.
        [[nodiscard]] constexpr bool IsSelectorFact( std::string_view key ) noexcept
        {
            return key.starts_with( kSelectorPrefix );
        }
    } // namespace SourceMaterialKey

    /// One unique mesh of the source and every place it stands.
    struct SourceSceneMesh
    {
        /// The source's own name of the mesh data; unique within the scene (the reader disambiguates).
        std::string Name;

        /// Static geometry, already in cm and engine axes, tangents filled. Submesh i names its material through
        /// SubmeshData::MaterialGuid, which is the Guid of one entry of SourceScene::Materials.
        Assets::Serialization::MeshAssetData Mesh;

        /// World matrices, one per placement: scatter instances and single objects alike. Never empty.
        std::vector<glm::mat4> Placements;

        /// False for a mesh the source hides from shadow rays (Blender: object ray visibility `shadow`).
        bool CastShadows = true;
    };

    /// A directional light.
    struct SourceSceneSun
    {
        std::string Name;
        glm::vec3   Direction{ 0.0f, -1.0f, 0.0f }; ///< unit, the way the light travels
        glm::vec3   Color{ 1.0f };                  ///< linear, the largest channel is 1
        float       IlluminanceLux         = 0.0f;  ///< on a surface facing the light
        float       AngularDiameterDegrees = 0.0f;
    };

    /// The environment: one equirectangular HDR file that both lights the scene and is seen behind it
    /// (ECS::SkyboxComponent has one SkyboxHandle for both).
    struct SourceSceneSky
    {
        /// A .hdr the reader wrote: the panorama the camera sees, every sun lobe clipped out of it, radiance in
        /// cd/m2 (the source's W/m2/sr times 683).
        std::filesystem::path Panorama;
        float                 RotationDegrees = 0.0f; ///< about world up, SkyboxComponent::Rotation
        /// SkyboxComponent::Intensity: the visible panorama as the source shows it (1 for a Blender scene).
        float Intensity = 1.0f;
        /// SkyboxComponent::LightingScale: the factor that makes Panorama's upward irradiance equal the upward
        /// irradiance of the source's LIGHTING environment without the lobes moved into SourceScene::Suns.
        float LightingScale = 1.0f;
    };

    /// How the source shows its picture: the display transform as the engine's operator and the scene
    /// luminance its exposure maps to 1.0 before the curve (Blender: LumensPerWatt * 2^-Exposure / Film Exposure cd/m2).
    struct SourceSceneView
    {
        ::Desert::Core::TonemapOperator Tonemapper          = ::Desert::Core::TonemapOperator::Filmic;
        float                           DisplayOneLuminance = 0.0f; ///< cd/m2, > 0 once read
    };

    struct SourceSceneCamera
    {
        std::string Name;
        glm::vec3   Position{ 0.0f };
        glm::vec3   Forward{ 0.0f, 0.0f, -1.0f }; ///< unit
        glm::vec3   Up{ 0.0f, 1.0f, 0.0f };       ///< unit
        float       VerticalFovDegrees = 60.0f;
        float       NearCm             = 10.0f;
        float       FarCm              = 100000.0f;
    };

    /// What the reader left out or simplified, each with its reason, for the import report. Nothing is dropped
    /// without a row here (an empty mesh gets its row from SourceScene::EmptyMeshes when the report is built).
    struct SourceSceneNote
    {
        std::string Subject; ///< an object, view layer, material or node of the source, by its name there
        std::string Reason;
    };

    /// A mesh of the source with no triangles (UE FBX/USD scene import: a mesh node with no polygons is skipped
    /// with a warning naming it, its actors not spawned, the rest of the scene imported). It is not in
    /// SourceScene::Meshes and none of its placements is written; the import report names it under Excluded.
    struct SourceSceneEmptyMesh
    {
        std::string Name;           ///< the source's name of the mesh data
        uint64_t    Placements = 0; ///< how many placements the source gives it, all left out
    };

    /// What the source itself counts, taken from the same pass the meshes were read in. The builder writes
    /// exactly this many placements or refuses.
    struct SourceSceneCensus
    {
        uint64_t Instances    = 0; ///< placements the source generates (Blender: depsgraph instances)
        uint64_t Objects      = 0; ///< placements that are objects of their own
        uint64_t UniqueMeshes = 0;
        uint64_t Triangles    = 0; ///< of the unique meshes, once each
    };

    struct SourceScene
    {
        std::string                    Name; ///< the source file's stem
        std::vector<SourceSceneMesh>   Meshes;
        std::vector<ImportedMaterial>  Materials; ///< Guid minted by the reader; Source holds the keys above
        std::vector<SourceSceneSun>    Suns;
        std::optional<SourceSceneSky>  Sky;
        SourceSceneView                View;
        std::vector<SourceSceneCamera> Cameras; ///< the source's active camera first
        /// Where a player stands: on the ground under the first camera (the reader ray-casts the source's own
        /// geometry downwards from it), facing along it. Engine space, cm.
        glm::vec3                    PlayerStart{ 0.0f };
        float                        PlayerStartYawDegrees = 0.0f;
        SourceSceneCensus            Census;
        std::vector<SourceSceneNote> Excluded;     ///< present in the source, absent from the scene
        std::vector<SourceSceneNote> Approximated; ///< present, but simpler than the source
        /// Meshes left out because they hold no triangle; Census still counts them and their placements.
        std::vector<SourceSceneEmptyMesh> EmptyMeshes;
    };

    /// The file extensions ReadSourceScene reads, lower case with the dot (".blend").
    [[nodiscard]] std::vector<std::string> SourceSceneExtensions();

    /// Reads @p source through the reader of its extension. Blocking; runs the source's tool headless (Blender:
    /// `--background --factory-startup --disable-autoexec`: the file is data and none of its scripts run) and
    /// keeps the intermediate files in the DDC bucket "SourceScene" under the source's content hash, so an
    /// unchanged source is read from the bucket without the tool.
    /// Refused, naming the cause: an extension no reader takes, the tool not installed, a texture a material
    /// names that is not on disk, a material whose surface has neither a Principled BSDF nor an Emission, a
    /// placement with a negative determinant, a mesh with no UV layer that a textured material draws. A mesh with
    /// no triangles is not refused: it goes to SourceScene::EmptyMeshes with one warning naming it.
    [[nodiscard]] Common::ResultStr<SourceScene> ReadSourceScene( const std::filesystem::path& source );

    /// How BuildSourceScene turns placements into entities. Numbers, not names: no rule here reads a mesh name.
    struct SourceSceneBuildOptions
    {
        /// A mesh collides (a static mesh collider, or FoliageCollision of its type) when every material it draws
        /// is Opaque and its bounds diagonal times its largest placement scale is at least this, cm.
        float MinCollidingSizeCm = 50.0f;
        /// The prefab Play spawns at the PlayerStart (SceneSettings::DefaultPawn), by its key under the assets
        /// root; empty = the scene is written without one.
        std::string DefaultPawn;
        /// The .demat files (MaterialAdoption::MaterialAssetPath) this import writes over: the scene importer
        /// wrote them and nobody edited them since (SourceSceneImport). Every other existing .demat is kept.
        std::vector<std::filesystem::path> ReplaceableMaterials;
    };

    /// The numbers of one import, also written as JSON beside the scene (<scene stem>.import.json).
    struct SourceSceneReport
    {
        SourceSceneCensus            Source;                   ///< SourceScene::Census
        uint64_t                     InstancesWritten = 0;     ///< instance transforms in foliage fields
        uint64_t                     ObjectsWritten   = 0;     ///< static mesh entities
        uint64_t                     MeshesWritten    = 0;
        uint64_t                     MaterialsWritten = 0;
        uint64_t                     TexturesWritten  = 0;
        uint64_t                     FoliageFields    = 0;
        uint64_t                     CollidingMeshes  = 0;
        bool                         UpToDate         = false; ///< the stored report of an unchanged source
        std::vector<SourceSceneNote> Excluded;
        std::vector<SourceSceneNote> Approximated;
    };

    /// The source file a scene was read from and its content hash (Assets::HashMeshSourceFile), computed once by
    /// ImportSourceScene (UE UAssetImportData): every asset of the scene that records its source names these.
    struct SourceSceneOrigin
    {
        std::filesystem::path File; ///< absolute
        uint64_t              Hash = 0;
    };

    class ImportManager;

    /// Writes the assets of @p scene under the open project (Meshes/<Name>/, Materials/<Name>/, Textures/<Name>/,
    /// Foliage/<Name>/, Environments/<Name>/) and the scene @p sceneKey (a key under the assets root,
    /// "Scenes/X.desce"): a mesh with two or more placements becomes one foliage field (an entity with an
    /// InstancedStaticMeshComponent holding every placement and a FoliageComponent naming the mesh's .defoliage
    /// type), a mesh with one placement one static mesh entity; every mesh is stored with Virtual Geometry asked
    /// for and judged by GateVirtualGeometry and names @p origin as its source; then the suns, the skybox, one
    /// camera entity per camera, a PlayerStart and SceneSettings::DefaultPawn. The scene is built in a Core::Scene
    /// of its own and saved through Core::SceneSerializer; the editor's open scene is not touched. Refused, with
    /// no scene file left under @p sceneKey: InstancesWritten + ObjectsWritten differing from Census.Instances +
    /// Census.Objects less the placements of SourceScene::EmptyMeshes, a material no import template takes
    /// (ChooseImportTemplate), a texture that does not import, an asset that does not serialize,
    /// @p options.DefaultPawn naming no prefab.
    [[nodiscard]] Common::ResultStr<SourceSceneReport>
    BuildSourceScene( const SourceScene& scene, const SourceSceneOrigin& origin, ImportManager& manager,
                      const std::string& sceneKey, const SourceSceneBuildOptions& options );

    /// The whole import, the one entry the control channel's `import-scene` calls: ReadSourceScene, then
    /// BuildSourceScene, then one log line
    /// "[SceneImport] source=... instances=I objects=O meshes=M materials=N textures=T fields=F excluded=E approximated=A".
    /// @p source is absolute or relative to the open project's folder. An unchanged source (the content hash of
    /// the file and of every texture it names, kept in the report) whose scene is on disk answers the stored
    /// report with UpToDate set and writes nothing.
    [[nodiscard]] Common::ResultStr<SourceSceneReport> ImportSourceScene( const std::filesystem::path&   source,
                                                                         const std::string&             sceneKey,
                                                                         const SourceSceneBuildOptions& options );
} // namespace Desert::Editor

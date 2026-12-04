#pragma once

#include <Engine/Graphic/RDG/RDGResources.hpp>
#include <Engine/Graphic/FrameGraphRefs.hpp>
#include <Engine/Graphic/ShaderBindingLayoutCache.hpp>
#include <Engine/Graphic/Systems/Scene/Terrain/LandscapeVirtualPageSet.hpp>
#include <Engine/Core/Formats/MaterialParamRow.hpp>
#include <Common/Core/ResultStr.hpp>

#include <glm/glm.hpp>

#include <array>
#include <climits>
#include <cstdint>
#include <memory>
#include <span>
#include <unordered_map>
#include <vector>

namespace Desert::Graphic
{
    struct ViewFrame;
    class FrameTextures;
    class ComputePipeline;
    namespace RDG
    {
        class Builder;
    }
} // namespace Desert::Graphic

namespace Desert::Graphic::System
{
    // Textures.LandscapeVirtualTexture* (Scalability.hpp; UE r.VT.* under sg.TextureQuality), handed by
    // SceneRenderer::OnUpdate through TerrainRenderer::SetVirtualTextureQuality.
    struct LandscapeVirtualTextureQuality
    {
        uint32_t SizeLog2        = 16; // mip0 side of the virtual square, log2 texels (12..17)
        uint32_t PoolPages       = 32; // the atlases' side in pages (8..64)
        uint32_t UpdatesPerFrame = 64; // guard-band pages prefetched per frame (8..256); the visible set is never budgeted

        bool operator==( const LandscapeVirtualTextureQuality& ) const = default;
    };

    // One queued tile as the page render reads it: its rectangle on the ground (cm), its hit-group row
    // (RayTracing::LandscapeRayHitRow, the per-frame view fields zeroed; Weightmap.w = the heightmap's bindless
    // slot), the world heights its samples can span (cm), and the key whose change re-renders the resident pages
    // over the rectangle (a paint stroke: Weights.Revision; a sculpt stroke: the heightmap's generation; a
    // material or layer edit: the row).
    struct LandscapeVirtualTextureTile
    {
        glm::vec2                       Origin{ 0.0f }; // x, z (cm) of the tile's corner
        float                           Side = 0.0f;    // cm
        Core::Formats::MaterialParamRow Row;
        float                           HeightMin = 0.0f; // cm: the lowest sample (0) and the highest (65535)
        float                           HeightMax = 0.0f;
        uint64_t                        Key       = 0u;
    };

    // What the G-buffer binds (TerrainGBuffer.shader, Common/LandscapeVirtualTexture.glslh). Valid only in the
    // graph AddPasses declared them in. A disabled view binds a zero header (the shader then blends per pixel).
    // One statement of the five refs: the frame graph's (FrameTransients::LandscapeVirtualTexture), published by
    // TerrainRenderer::AddVirtualTexturePasses and bound by name by BindSceneViewInputs.
    using LandscapeVirtualTextureBindings = LandscapeVirtualTextureRefs;

    // THE LANDSCAPE'S RUNTIME VIRTUAL TEXTURE (LANDSCAPE-RVT; UE Runtime Virtual Texture for landscape): the
    // layer blend (Common/LandscapeSurface.glslh EvaluateLandscapeLayers: albedo, tangent-space normal,
    // roughness, occlusion - a function of the ground's xz alone - and the ground's world height, UE's WorldHeight
    // RVT, which a sculpt stroke re-renders through the tile's key) rendered once into 128-texel pages (+4 border)
    // of a virtual square over the queued tiles, kept in four persistent atlases and sampled through one page
    // table by the G-buffer and by every mesh that blends into the ground
    // (Mesh/Surface/SurfaceLandscapeBlend.glslh). The resident set is a function of the view alone
    // (SelectLandscapeVirtualPages, LandscapeVirtualPageSet.hpp): every page the frame's pixels read is rendered
    // before the G-buffer, and a reader reads exactly the level of its view - no feedback, no history. The CPU keeps
    // the mirror, the eviction order and the invalidation. Owned by TerrainRenderer, one per view.
    class LandscapeVirtualTexture
    {
    public:
        static constexpr uint32_t kPageTexels  = 128u;
        static constexpr uint32_t kPageBorder  = 4u;
        static constexpr uint32_t kPageStride  = kPageTexels + 2u * kPageBorder; // 136
        static constexpr uint32_t kHeaderWords = 32u;
        static constexpr uint32_t kMaxMips     = 16u;

        LandscapeVirtualTexture();
        ~LandscapeVirtualTexture();
        LandscapeVirtualTexture( const LandscapeVirtualTexture& )            = delete;
        LandscapeVirtualTexture& operator=( const LandscapeVirtualTexture& ) = delete;

        // A change drops every page and the atlases (they are remade at the new size next frame).
        void SetQuality( const LandscapeVirtualTextureQuality& quality ) noexcept;

        // THE WORLD WAS TORN DOWN (TerrainRenderer::ReleaseWorldCaches; UE: the RVT volume belongs to UWorld): the
        // grow-only square, the tile keys and the resident pages describe the old world's ground.
        // The layout goes invalid, so the new world's first frame lays out its own square over its own tiles;
        // the atlases and the page table are kept (their size is the quality's, not the world's).
        void ReleaseWorld() noexcept;

        // Before the G-buffer pass is declared: places the virtual square over @p tiles, invalidates, selects the
        // view's page set, evicts outside it, uploads the changed page table words and renders every visible page
        // not resident plus up to UpdatesPerFrame guard pages ("Landscape: Virtual Texture Pages"). @p enabled false
        // (forward path, scene capture, no tile) declares the disabled bindings. On an error the bindings are the
        // disabled ones and the G-buffer blends per pixel.
        [[nodiscard]] Common::BoolResultStr AddPasses( RDG::Builder& graph, FrameTextures& textures,
                                                       const ViewFrame&                             frame,
                                                       std::span<const LandscapeVirtualTextureTile> tiles,
                                                       bool                                         enabled );

        [[nodiscard]] const LandscapeVirtualTextureBindings& GetBindings() const noexcept
        {
            return m_Bindings;
        }

    private:
        struct Slot
        {
            int64_t  Virtual  = -1; // the virtual page (mip's first word + y x side + x), -1 = free
            uint64_t LastUsed = 0u; // the last frame its page was selected: the eviction order, oldest first
            bool     Dirty    = false;
        };

    void                                DeclareDisabled( RDG::Builder& graph, FrameTextures& textures );
    void                                ResetLayout( glm::vec2 origin, float extent ) noexcept;
    [[nodiscard]] uint32_t              MipOf( uint32_t entry ) const noexcept;
    [[nodiscard]] glm::vec4             PageRect( uint32_t entry ) const noexcept; // x0, z0, x1, z1 (cm)
    [[nodiscard]] uint32_t              EntryOf( const LandscapeVirtualPageId& page ) const noexcept;
    void                                InvalidateRect( glm::vec4 rect ) noexcept;
    void                                SetEntry( uint32_t entry, uint32_t value ) noexcept;
    [[nodiscard]] Common::BoolResultStr EnsurePipeline();

    LandscapeVirtualTextureQuality  m_Quality;
    LandscapeVirtualTextureBindings m_Bindings;

    // The layout of the virtual square. Generation counts layouts (the log names it).
    bool                           m_LayoutValid = false;
    uint64_t                       m_Generation  = 0u;
    glm::vec2                      m_Origin{ 0.0f };
    float                          m_Extent      = 0.0f;
    uint32_t                       m_Mips        = 0u;
    uint32_t                       m_Mip0Pages   = 0u;
    uint32_t                       m_PoolPages   = 0u;
    int32_t                        m_DistanceKey = INT32_MIN;
    std::array<uint32_t, kMaxMips> m_MipFirst{};
    std::vector<uint32_t>          m_Entries; // the CPU mirror of the page table's entries (slot + 1, 0 = none)
    std::vector<uint32_t>          m_ChangedEntries;
    bool                           m_UploadAll = true;
    std::vector<Slot>              m_Slots;
    std::unordered_map<uint64_t, uint64_t> m_TileKeys; // last frame's tiles (TileId) and their keys

    // The view's selection and its scratch, reused across frames (SelectLandscapeVirtualPages).
    LandscapeVirtualPageSet                 m_Set;
    std::vector<LandscapeVirtualPageGround> m_Ground;
    std::vector<uint8_t>                    m_Selected; // per entry: 0 none, 1 Visible, 2 Guard
    std::vector<glm::uvec4>                 m_Jobs;     // the frame's page renders: x, y, mip, slot
    std::vector<uint32_t>                   m_Victims;  // the slots a missing page may take, in eviction order
    float                                   m_LoggedBias = -1.0f;

    // Persistent resources (UE: the RVT's physical space and page table, pooled across frames).
    bool                      m_ResourcesValid = false;
    RDG::ExternalBuffer       m_PageTable;
    RDG::ExternalTexture      m_Color;
    RDG::ExternalTexture      m_Normal;
    RDG::ExternalTexture      m_Occlusion;
    RDG::ExternalTexture      m_Height;
    glm::vec2                 m_HeightRange{ 0.0f }; // cm: the height atlas' 0 and 1 (header words 28, 29)

    std::shared_ptr<ComputePipeline> m_PagePipeline;
    ShaderBindingLayoutCache         m_PageLayout;
};
} // namespace Desert::Graphic::System

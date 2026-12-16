#pragma once

#include <Common/Core/AssetHandle.hpp>
#include <Common/Core/Math/AABB.hpp>
#include <Engine/Geometry/LODSelection.hpp>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Desert::Graphic
{
    class Material;
    struct TextureDemandBuffer;
    struct InstanceFieldBounds;

    /// ONE TAKE OF THE DEMAND (TextureStreamingDemand::TakeFrame). @p Pixels: the largest screen size in pixels
    /// per texture asset, every thread's notes merged once; the map is the demand object's own and reused, it
    /// holds until the next take. @p ViewDrew: at least one view opened a frame in the taken epoch (a NoteWarmups
    /// call marked it, also one with no warmup ask to append). A take with ViewDrew false is not "nothing was
    /// asked": no view rendered, so the streamer's clock, counted in view frames, stands.
    struct TextureDemandFrame
    {
        const std::unordered_map<Common::AssetHandle, float>& Pixels;
        bool                                                  ViewDrew = false;
    };

    /**
     * WHAT THE FRAME ASKED OF THE TEXTURES (TEX-STREAMING). UE FRenderAssetStreamingManager reads, per texture,
     * the largest screen size any primitive drawing it covers (FRenderAssetInstanceView: bounds + texel factor)
     * and streams the mip that size needs. Here the renderer notes every submitted draw: its material and the
     * screen size of its bounds, measured the way UE measures it -- the projection's focal scale over the
     * distance from the view to the bounds, so a narrow field of view asks for more (the LOD rule, WP-FAR-2).
     * Submission happens before the frustum cull, so a texture behind the camera keeps its mips (UE's static
     * instances are distance-only too): turning around never meets a soft wall.
     *
     * Any thread, with no lock on the note (CPU-STREAM-DEMAND): the submit path notes on the render job's
     * workers (OVERLAP-ON-7) into its own thread's buffer, and Runtime::TextureService::UpdateStreaming merges
     * every buffer once, on the main thread, into one reused map. A take that lands while a frame is still
     * noting hands over what that frame noted so far; the rest goes into the next take. A material's texture
     * list is the material's own (MaterialExecutor::GetStreamedTextureAssets, resolved per slot write), and an
     * instanced field is measured through its cached bounds tree (FieldScreenPixels), not instance by instance.
     */
    class TextureStreamingDemand
    {
    public:
        static TextureStreamingDemand& Get();

        /// The screen diameter, in pixels, of a world-space sphere seen through @p view on a target
        /// @p viewHeight pixels tall. The distance is to the sphere's SURFACE: a camera inside it asks for all.
        [[nodiscard]] static float ScreenPixels( const glm::vec3& center, float radius,
                                                 const Geometry::LODView& view, uint32_t viewHeight );
        /// What a draw of @p screenPixels asks for when its textures are sampled @p mipBias mips coarser (the
        /// quality's Textures.MipBias, which ViewFrame::MaterialMipBias samples at): pixels x 2^-bias, so the
        /// pool holds the mips the samplers read and no finer ones.
        [[nodiscard]] static float BiasedPixels( float screenPixels, float mipBias );
        /// A draw's world bounding sphere (the LOD rule's: box centre, half-diagonal x largest scale) of
        /// @p local through @p transform.
        [[nodiscard]] static std::pair<glm::vec3, float> WorldSphere( const Common::Math::AABB& local,
                                                                      const glm::mat4&          transform );

        /// THE NEAREST INSTANCE OF A FIELD (UE UInstancedStaticMeshComponent::GetStreamingRenderAssetInfo reports
        /// the cluster tree's bounds, not one entry per instance): the largest ScreenPixels of
        /// WorldSphere(@p local, t) over every t in @p transforms -- the same value, bit for bit, as measuring
        /// every instance. The field's bounds tree is built once per snapshot (a new instance revision is a new
        /// vector) and walked branch-and-bound, nearest cluster first: a cluster whose bound cannot beat the best
        /// so far is not opened. The answer for one view is kept, so the sections and views of a frame measure
        /// the field once.
        [[nodiscard]] float FieldScreenPixels( const std::shared_ptr<const std::vector<glm::mat4>>& transforms,
                                               const Common::Math::AABB& local, const Geometry::LODView& view,
                                               uint32_t viewHeight );

        /// One draw of @p material covering @p screenPixels: every 2D texture the material binds that an asset
        /// owns (Image::GetOwningAsset) is asked for at least that size this frame.
        void Note( const Material* material, float screenPixels );
        /// One draw covering @p screenPixels that samples texture asset @p asset directly (a per-draw texture
        /// override -- MaterialOverrides::Textures -- or a landscape layer). 0 = no asset: nothing.
        void NoteAsset( const Common::AssetHandle& asset, float screenPixels );

        /// THE WARMUP'S STANDING ASK (WP-HLOD-WARMUP; UE UWorldPartitionHLODRuntimeSubsystem::OnBeginRenderViews):
        /// bounds nothing draws yet that the world is about to show - a cell about to activate, an HLOD about to
        /// stand in for its cell - with the texture assets they will sample. Every view measures each one as it
        /// measures a draw (ScreenPixels at its lens) and notes its textures at that size, so the mips the first
        /// frame after the swap samples are streamed before it.
        struct WarmupAsk
        {
            glm::vec3                        Center{ 0.0f };
            float                            Radius = 0.0f;
            std::vector<Common::AssetHandle> Textures;
            /// The largest size, in pixels, any view measured since the ask was made; 0 before the first view.
            std::atomic<float> Pixels{ 0.0f };
        };
        /// Replaces every ask @p owner (one world streamer) made about world @p world (the scene it streams); an
        /// empty list withdraws them.
        void SetWarmups( const void* owner, const void* world, std::vector<std::shared_ptr<WarmupAsk>> asks );
        /// One view of world @p world (the renderer, per view): OPENS THE VIEW'S FRAME FOR THE TAKE -- called once
        /// per view frame (SceneRenderer::BeginScene, game thread), it marks the current epoch as one a view drew
        /// in (TextureDemandFrame::ViewDrew), on every call, also with no standing ask. Then it measures every
        /// standing ask about that world and notes its textures, @p mipBias mips coarser (BiasedPixels). A view of
        /// another world (an asset preview, a second scene) measures none of them, and still opens its frame.
        void NoteWarmups( const void* world, const Geometry::LODView& view, uint32_t viewHeight,
                          float mipBias );

        /// The frame's demand per texture asset (largest screen size in pixels), every thread's notes merged
        /// once, and whether a view opened a frame in the taken epoch (ViewDrew: some NoteWarmups call marked it).
        /// The map is this object's own and reused; it holds until the next TakeFrame. One taker (the texture
        /// service's frame loop).
        [[nodiscard]] TextureDemandFrame TakeFrame();

        TextureStreamingDemand();
        ~TextureStreamingDemand();
        TextureStreamingDemand( const TextureStreamingDemand& )            = delete;
        TextureStreamingDemand& operator=( const TextureStreamingDemand& ) = delete;

    private:
        /// This thread's buffer, claimed from m_Buffers on its first note (a buffer of an exited thread is
        /// reused by the next new one).
        TextureDemandBuffer& LocalBuffer();
        /// Appends (asset, @p screenPixels) per non-zero asset to this thread's buffer of the current epoch.
        void Append( std::span<const Common::AssetHandle> assets, float screenPixels );
        /// THE ONE PUBLISHED-EPOCH SCOPE: runs @p write( buffer, half ) on this thread's buffer with the current
        /// epoch published in its Writing, @p half the epoch's parity, then marks the buffer idle. Append's notes
        /// and NoteWarmups' view mark are both written through it. Defined and instantiated in the .cpp only.
        template <typename Write> void WriteEpoch( Write&& write );

        // THE NOTE/TAKE HAND-OVER. A note publishes the epoch it writes into its buffer's Writing and re-reads
        // m_Epoch; TakeFrame advances m_Epoch, then waits per buffer until no note still writes the taken epoch,
        // and merges that epoch's half: its notes and its view mark (ViewOpened, set by NoteWarmups through the
        // same scope), ORed into TextureDemandFrame::ViewDrew and cleared. A note never waits and never takes a
        // lock.
        std::atomic<uint64_t>                             m_Epoch{ 0 };
        std::mutex                                        m_BuffersLock; // guards m_Buffers' list; the take
        std::vector<std::unique_ptr<TextureDemandBuffer>> m_Buffers;
        std::unordered_map<Common::AssetHandle, float>    m_Demand; // TakeFrame's, reused (cleared, not dropped)

        /// The instanced fields' bounds trees, by snapshot (weakly held: a dead snapshot's tree is swept on the
        /// next insert). Looked up shared; built once per snapshot.
        std::shared_mutex                                                     m_FieldsLock;
        std::unordered_map<const void*, std::shared_ptr<InstanceFieldBounds>> m_Fields;
        /// The standing warmup asks, by owner (SetWarmups); read by NoteWarmups.
        struct OwnedWarmups
        {
            const void*                             World = nullptr;
            std::vector<std::shared_ptr<WarmupAsk>> Asks;
        };
        std::mutex                                    m_WarmupsLock;
        std::unordered_map<const void*, OwnedWarmups> m_Warmups;
    };
} // namespace Desert::Graphic

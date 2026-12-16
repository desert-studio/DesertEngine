#pragma once

#include <Engine/Graphic/GlobalIllumination/SurfaceCache.hpp>

#include <glm/glm.hpp>

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

// THE LUMEN SCENE, CPU side (GI-SURFACE-CACHE-2). Port of UE LumenSceneData.cpp (FLumenSceneData: the mesh cards
// of every primitive instance, their cards, the page table) and LumenSurfaceCacheAllocator.cpp
// (FLumenSurfaceCacheAllocator: physical pages + bins of sub-allocated elements), with the card resolution of
// LumenSceneData.cpp GetCardMaxResolution (texel density over the viewer's distance).
//
// The scene is fed every frame with the frame's mesh instances (MeshRenderer::GatherSurfaceCacheInstances): an
// instance it has not seen is ADDED (its cards enter the scene), one it no longer gets is REMOVED (its pages
// return to the allocator), one whose world changed MOVES (its cards follow; the captured texels stay valid,
// they are card space - only a change of the card's world SIZE asks for a new resolution). Then every card gets
// the resolution its distance asks for. Every card holds a LOW mip of the smallest card side, always (UE: the
// locked low-resolution allocation of each card, LumenSurfaceCacheSampling.ush MIN_CARD_RESOLUTION), so a ray hit
// always finds a surface, coarse or not; the atlas left over is spent on HIGH mips nearest first, and a card that
// does not fit takes the pages of the farthest high mips (UE: the high-resolution pages are the budget, the
// farthest pay). A low mip outranks every high mip: it evicts high mips, never another low mip.
// Finally the cards still to be captured are chosen, nearest first, and packed into the frame's capture atlas
// (UE LumenSceneCardCapture: a capture atlas of the frame's captures, copied into the surface cache).
namespace Desert::Graphic::SurfaceCache
{
    // A rectangle of the surface-cache atlas, texels.
    struct AtlasRect
    {
        uint32_t X      = 0;
        uint32_t Y      = 0;
        uint32_t Width  = 0;
        uint32_t Height = 0;
    };

    // UE FLumenSurfaceCacheAllocator. The atlas is cut into kPhysicalPageSize² physical pages; an element of a
    // full page takes one page, a smaller element (each side a power of two, kMinCardResolution..page) lives in a
    // BIN: a page cut into equal elements of that size, shared by every card wanting it. A thin card's 128 x 8
    // pages thus fill a page sixteen to one instead of wasting fifteen sixteenths of it.
    class SurfaceCacheAllocator
    {
    public:
        void Reset( uint32_t atlasSize );
        // @p width, @p height: powers of two in [kMinCardResolution, kPhysicalPageSize].
        [[nodiscard]] std::optional<AtlasRect> Allocate( uint32_t width, uint32_t height );
        void                                   Free( const AtlasRect& rect );
        [[nodiscard]] uint32_t                 FreePages() const
        {
            return static_cast<uint32_t>( m_FreePages.size() );
        }
        [[nodiscard]] uint32_t TotalPages() const
        {
            return m_PagesPerSide * m_PagesPerSide;
        }

    private:
        struct Bin
        {
            uint32_t              Page = 0;
            std::vector<uint32_t> FreeElements; // element indices, row-major within the page
        };
        uint32_t                                                  m_PagesPerSide = 0;
        std::vector<uint32_t>                                     m_FreePages; // a stack, lowest page on top
        std::map<std::pair<uint32_t, uint32_t>, std::vector<Bin>> m_Bins;      // by element size
    };

    // One mesh instance of the frame (MeshRenderer::GatherSurfaceCacheInstances). @p Key is stable while the
    // instance lives (entity + part for a static mesh, the batch and index for an instanced one); @p Source names
    // the instance in the gatherer's own list of the frame, so a capture can find its material.
    struct SceneInstance
    {
        uint64_t    Key  = 0;
        const void* Mesh = nullptr; // identity of the mesh, for the key check
        std::shared_ptr<const Assets::MeshCardsBuildData> Cards;
        glm::mat4                                         World{ 1.0f };
        uint32_t                                          Source = 0;
        // The surface's identity (its runtime materials): another value recaptures every card of the instance -
        // a material swap, or a material rebuilt because its texture landed (UE: a primitive's material change
        // invalidates its cards). CaptureReady: its material can draw this frame; a card of an instance that
        // cannot waits uncaptured instead of keeping a stand-in surface.
        uint64_t SurfaceKey   = 0;
        bool     CaptureReady = true;
    };

    // A PRIMITIVE GROUP of the gatherer (SCENE-CACHE-5; UE FLumenSceneData's primitive groups and their
    // add / update / remove lists): its instances are added, moved and removed only in a frame whose
    // @p Revision differs from the one the scene last took them at - an unchanged group costs nothing, never a
    // look-up and a matrix compare per instance. @p Id names the group across frames (every instance key lives
    // in one group); a group the frame no longer has gives every instance it held back. SceneInstance::Source
    // of its instances counts within the group; CardCapture::Group names the group by its index in the frame.
    struct SceneGroup
    {
        uint64_t                       Id       = 0;
        uint64_t                       Revision = 0;
        std::span<const SceneInstance> Instances;
    };

    // One card capture of the frame: the instance's mesh drawn through the card's orthographic camera into
    // @p CaptureRect of the frame's capture atlas, then each of the card's pages copied out of it.
    struct CardCapture
    {
        uint32_t  Group  = 0;         // the instance's group, by its index in the frame's groups
        uint32_t  Source = 0;         // SceneInstance::Source of the instance, within its group
        glm::mat4 World{ 1.0f };      // the instance's world
        glm::mat4 View{ 1.0f };       // the card camera: on the card plane, looking against the card direction
        glm::mat4 Projection{ 1.0f }; // reversed-Z orthographic box of the card (1 = card plane, 0 = far side)
        glm::vec3 Eye{ 0.0f };
        AtlasRect CaptureRect; // texels of the capture atlas
    };

    // One page copy out of the capture atlas into the surface cache: two of SurfaceCacheCardCopy.shader's
    // `uvec4 Copies[]` (it reads words, not a struct). 32 bytes.
    struct CardPageCopy
    {
        glm::uvec4 Capture{ 0u };  // xy = the card's capture rectangle origin, zw = the card's resolution
        glm::uvec4 Physical{ 0u }; // xy = the page's atlas origin, z = its size (x | y << 16), w = card texel
                                   // offset of the page (x | y << 16)
    };
    static_assert( sizeof( CardPageCopy ) == 32 );

    // The scene's GPU records (compact), shared by every frame they hold for: made again only in a frame where
    // one of them changed (SurfaceCacheScene::Update, THE GPU RECORDS), otherwise the last frame's are handed on
    // as they are - not rebuilt, not copied.
    struct SceneRecords
    {
        std::vector<CardPayload>      Cards;
        std::vector<CardPagePayload>  Pages;
        std::vector<MeshCardsPayload> MeshCards;
        // The instance table (contract B3, SurfaceCache.hpp): one row per live instance, by its stable row.
        std::vector<InstanceRowPayload> InstanceRows;
        uint32_t                        ResidentCards = 0;
        uint32_t                        CapturedCards = 0;
        uint32_t                        HighResCards  = 0; // cards showing their high mip
    };

    // What the frame hands the GPU: the scene's records and this frame's captures.
    struct SceneFrame
    {
        // Never null once Update ran with an atlas; the same object over frames while nothing in it changed.
        std::shared_ptr<const SceneRecords> Records;
        std::vector<CardCapture>            Captures;
        std::vector<CardPageCopy>           Copies;
        // Indices into Pages relit this frame (the direct-lighting budget; every page captured this frame).
        std::vector<uint32_t> LightingPages;
        // The scene frame these records belong to (ConfirmCapturesExecuted takes it back).
        uint64_t Frame = 0;
        // Cards the atlas could not give even their low mip (every high mip already evicted): the quality's
        // GlobalIllumination.SurfaceCacheAtlasSize is too small for the scene; their hits are lit in place.
        uint32_t MissingMinimumCards = 0;
    };

    class SurfaceCacheScene
    {
    public:
        // The resolution policy: the budget's density and bounds, the capture atlas side and the per-frame
        // capture cap. Changing the atlas side drops every allocation (and so every capture).
        void Configure( const SurfaceCacheBudget& budget, uint32_t captureAtlasSize,
                        uint32_t maxCapturesPerFrame );

        // One frame: add / remove / move instances, choose resolutions, allocate, pick captures. @p viewers: the
        // origins of every view of the scene this frame (UE: the Lumen scene update's ViewOrigins, up to
        // MAX_LUMEN_VIEW_ORIGINS): a card's distance - its resolution and its capture priority - is the nearest
        // viewer's, so the cards in front of a second viewport are captured as those of the first. Never empty.
        // @p schedulePhase: the view's NoiseIndex (ViewFrame, periodic over the temporal cycle and 0 at a history
        // reset) - the direct lighting budget's rotation follows it, so the pages relit in a frame repeat with the
        // jitter and the frame noise and a replay from one pose relights in the same order. m_Frame stays the
        // clock of the instances' SeenFrame and the captures' ages.
        [[nodiscard]] SceneFrame Update( std::span<const SceneGroup> groups, std::span<const glm::vec3> viewers,
                                         uint32_t schedulePhase );
        // The lit layers no longer hold the scene's light (a significant change of the directional lights,
        // GlobalIllumination::InvalidatesLightingHistory): the next Update relights every visible page in its
        // frame instead of one in DirectLightingUpdateFactor (UE: the scene lighting's full relight).
        void InvalidateLighting()
        {
            m_RelightAll = true;
        }
        // The lit layers no longer hold the light inside @p regions (world spheres, xyz centre and w radius in cm:
        // the regions of the local lights that changed significantly, GlobalIllumination::
        // UpdateLocalLightingHistory): the next Update relights, besides its budget's pages, every visible page
        // of a card whose bounds reach one of them (UE: the cards a changed light touches are relit). Empty: the
        // budget alone. Replaces the last call's regions; Update consumes them.
        void InvalidateLightingIn( std::span<const glm::vec4> regions )
        {
            m_RelightRegions.assign( regions.begin(), regions.end() );
        }

        // From the exec of the graph that copies frame @p frame's captures into the atlas (any thread): those
        // captures landed, their cards are the surface from the next Update on.
        void ConfirmCapturesExecuted( uint64_t frame );

        [[nodiscard]] uint32_t InstanceCount() const
        {
            return static_cast<uint32_t>( m_Instances.size() );
        }
        // The instance table row of the instance @p key (SceneInstance::Key), kNoInstance when the scene does not
        // hold it (no cards built): what the hardware tracer's TLAS writes as the instance custom index.
        [[nodiscard]] uint32_t RowOf( uint64_t key ) const
        {
            const auto it = m_Instances.find( key );
            return it != m_Instances.end() ? it->second.Row : kNoInstance;
        }

        // The rows by placement: PlacementKey( mesh, world ) of every instance the scene holds -> its row. What
        // the global distance field's objects (a mesh and its world, no entity) are listed under in its object
        // grid.
        [[nodiscard]] std::unordered_map<uint64_t, uint32_t> RowsByPlacement() const;
        // Bumped whenever RowsByPlacement would answer differently: an instance added (a row handed out), moved
        // (its placement key) or removed (its row freed). A reader that keeps the rows by placement (the global
        // distance field's object set, SceneRenderer::AddFrameGlobalDistanceField) re-reads them only then
        // (UE: FLumenSceneData's primitive add / update / remove operations, not a per-frame rescan).
        [[nodiscard]] uint64_t GetPlacementRevision() const
        {
            return m_PlacementRevision;
        }
        // A mesh instance's placement: the mesh's identity and its world transform's bits.
        [[nodiscard]] static uint64_t PlacementKey( const void* mesh, const glm::mat4& world );

    private:
        // One resolution of a card: its pages in the atlas and whether they hold a capture.
        struct CardMip
        {
            uint32_t               ResX = 0, ResY = 0; // allocated resolution; 0 = not resident
            uint32_t               PagesX = 0, PagesY = 0;
            std::vector<AtlasRect> Pages; // PagesX * PagesY, row-major
            bool                   Captured = false;
            uint64_t CaptureFrame           = 0; // the frame whose graph captures it, until that graph executes
        };
        enum class ShownMip : uint8_t
        {
            None,
            Low,
            High
        };
        struct Card
        {
            Assets::CardBuildData Build;
            // World frame of the card (rotation rows X, Y, Z; Z = the direction the card faces), its world centre
            // and half size along those axes.
            glm::mat3 Axes{ 1.0f };
            glm::vec3 Center{ 0.0f };
            glm::vec3 Extent{ 0.0f };
            // The guaranteed minimum (the smallest card side on both sides) and the distance-driven resolution
            // above it. The GPU record shows the high mip once it holds a capture, the low mip otherwise.
            CardMip  Low;
            CardMip  High;
            ShownMip Shown    = ShownMip::None; // the mip the last frame's record showed lit
            bool     Ready    = true;           // the owning instance's CaptureReady this frame
            float    Distance = 0.0f;
            uint32_t WantX = 0, WantY = 0;
            // The high resolution asked at the last allocation: a card the full atlas placed smaller than it asked
            // keeps its pages until it asks for more than that, instead of being freed and recaptured every frame.
            uint32_t AskedX = 0, AskedY = 0;
        };
        struct Instance
        {
            const void*                                       Mesh = nullptr;
            std::shared_ptr<const Assets::MeshCardsBuildData> Build;
            glm::mat4                                         World{ 1.0f };
            std::vector<Card>                                 Cards;
            uint64_t                                          Group      = 0; // SceneGroup::Id
            uint32_t                                          Source     = 0; // within the group
            uint64_t                                          SeenFrame  = 0; // the last frame its group was taken
            uint64_t                                          SurfaceKey = 0;
            uint32_t                                          Row        = kNoInstance; // the B3 table row
        };
        // A group as the scene last took it: its revision, the keys of its instances and its index in the frame.
        struct HeldGroup
        {
            uint64_t              Revision  = 0;
            bool                  Taken     = false;
            uint32_t              Index     = 0;
            uint64_t              SeenFrame = 0;
            std::vector<uint64_t> Keys;
        };
        // ADD / MOVE / REMOVE of one group whose revision the frame changed (Update).
        void TakeGroup( const SceneGroup& group, HeldGroup& held );
        void RemoveInstance( std::unordered_map<uint64_t, Instance>::iterator it );
        // THE GPU RECORDS of the scene as it stands (Update): every card, page and mesh-cards record, compact, the
        // page copies of this frame's captures and the visible pages by physical page for the lighting budget:
        // a page is relit when its physical page % @p lightingFactor == @p lightingPhase.
        void BuildRecords( const std::map<const CardMip*, uint32_t>& captured, uint64_t lightingFactor,
                           uint64_t lightingPhase, SceneFrame& frame );

        void                   PlaceCards( Instance& instance ) const;
        void                   FreeMip( CardMip& mip );
        void                   FreeCard( Card& card );
        [[nodiscard]] bool     AllocateMip( CardMip& mip, uint32_t resX, uint32_t resY );
        // RESOLUTIONS AND ALLOCATION: every card's distance to the nearest of @p viewers and its wanted mips,
        // nearest first (m_SortedCards), then the low and high mips placed in the atlas. Run by Update only when
        // what it reads moved (the settle check there).
        void AllocateCards( std::span<const glm::vec3> viewers );
        [[nodiscard]] uint32_t WantedLongSide( const Card& card ) const;
        [[nodiscard]] uint32_t AllocateRow();
        void                   FreeRow( uint32_t row );
        // The frame's instance table (SceneFrame::InstanceRows), after the records.
        void BuildInstanceTable( SceneRecords&                                     records,
                                 const std::vector<std::pair<uint32_t, uint32_t>>& rowRecords ) const;

        SurfaceCacheBudget                     m_Budget;
        uint32_t                               m_CaptureAtlasSize    = 0;
        uint32_t                               m_MaxCapturesPerFrame = 0;
        SurfaceCacheAllocator                  m_Allocator;
        std::unordered_map<uint64_t, Instance>  m_Instances;
        std::unordered_map<uint64_t, HeldGroup> m_Groups; // by SceneGroup::Id
        uint64_t                               m_Frame = 0;
        bool                                   m_RelightAll = false; // InvalidateLighting, consumed by Update
        std::vector<glm::vec4>                  m_RelightRegions;     // InvalidateLightingIn, consumed by Update
        uint64_t                               m_PlacementRevision = 0; // GetPlacementRevision
        // THE SETTLED ALLOCATION (SCENE-CACHE-4, Update): moved by every mip allocated or freed and every atlas
        // reset; what the last AllocateCards measured with (placement revision, budget, capture atlas, viewers),
        // whether it changed nothing (settled: the same inputs make nothing new), its cards nearest first
        // (pointers into m_Instances' cards, valid while m_PlacementRevision holds: only an add, move or remove
        // re-makes or frees a card list) and the cards it could not give their low mip.
        uint64_t               m_AtlasSerial = 0;
        bool                   m_Settled     = false;
        uint64_t               m_SettledPlacement = 0;
        SurfaceCacheBudget     m_SettledBudget{};
        uint32_t               m_SettledCaptureAtlas = 0;
        std::vector<glm::vec3> m_SettledViewers;
        std::vector<Card*>     m_SortedCards;
        uint32_t               m_SettledMissing = 0;
        // THE KEPT RECORDS (SCENE-CACHE-5; UE: only dirty card / page / mesh-cards records are re-uploaded):
        // m_RecordSerial moves with every event that changes a record besides an add, move or remove
        // (m_PlacementRevision) and a mip allocated or freed (m_AtlasSerial): a surface swap, a capture picked,
        // confirmed or given up. The records are made again when one of the three moved since m_Records was
        // made, or when m_Records holds a frame-only state (a page relit as first shown, a mip shown because
        // that frame captured it): the next frame's differ. Otherwise m_Records is handed on, and the lighting
        // budget's pages are read from m_VisiblePages (each visible page and its physical page), never by
        // walking every card.
        uint64_t                                   m_RecordSerial     = 0;
        uint64_t                                   m_RecordsSerial    = 0;
        uint64_t                                   m_RecordsAtlas     = 0;
        uint64_t                                   m_RecordsPlacement = 0;
        bool                                       m_RecordsTransient = true;
        std::shared_ptr<const SceneRecords>        m_Records;
        // A visible page of the kept records: its index, its physical page and its card's world bounds (xyz
        // centre, w radius), which InvalidateLightingIn's regions are measured against.
        struct VisiblePage
        {
            uint32_t  Page         = 0;
            uint32_t  PhysicalPage = 0;
            glm::vec4 CardBounds{ 0.0f };
        };
        // True when a card bounded by @p bounds reaches one of m_RelightRegions.
        [[nodiscard]] bool       InRelightRegion( const glm::vec4& bounds ) const;
        std::vector<VisiblePage> m_VisiblePages; // ascending page index
        // A mip may wait for a capture (allocated, uncaptured, nothing in flight, its instance ready): the capture
        // pick walks the cards only while the last walk left one waiting or an event moved m_RecordSerial,
        // m_AtlasSerial or m_PlacementRevision since it (a ready flag only changes with a group taken, which
        // moves m_RecordSerial).
        uint64_t m_PickSerial    = 0;
        uint64_t m_PickAtlas     = 0;
        uint64_t m_PickPlacement = 0;
        bool     m_PickWaiting   = true;
        // Frames whose captures are in flight (picked, not yet confirmed or given up): the confirm walk over the
        // cards runs only while one is.
        std::vector<uint64_t> m_InFlightCaptureFrames;
        // The B3 table's rows: the count ever handed out and the freed ones, reused lowest first.
        uint32_t              m_RowCount = 0;
        std::vector<uint32_t> m_FreeRows;
        // Frames whose capture copy executed, not yet folded into the cards (ConfirmCapturesExecuted).
        static constexpr uint64_t kCaptureConfirmFrames = 4;
        std::mutex                m_ExecutedMutex;
        std::vector<uint64_t>     m_ExecutedCaptureFrames;
    };

    // PURE. The world frame of @p card of a mesh placed by @p world (UE FLumenCard::SetTransform): Z = the card's
    // direction, X and Y the other two mesh axes (right-handed), each normalised; @p extent = the card's half
    // size along them in world centimetres.
    void CardWorldFrame( const Assets::CardBuildData& card, const glm::mat4& world, glm::mat3& axes,
                         glm::vec3& center, glm::vec3& extent );
} // namespace Desert::Graphic::SurfaceCache

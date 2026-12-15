#pragma once

#include <Engine/Graphic/GpuBatch.hpp>
#include <Engine/Graphic/GpuMemoryBudget.hpp>

#include <Engine/Assets/AssetBase.hpp>
#include <Engine/Assets/AssetRef.hpp>
#include <Engine/Assets/AsyncAssetLoader.hpp>
#include <Engine/Assets/FrameRetireQueue.hpp>
#include <Engine/Assets/TextureAsset.hpp>
#include <Engine/Graphic/Texture.hpp>
#include <Engine/Runtime/Services/Texture/TextureUploadQueue.hpp>
#include <Engine/Runtime/Services/Texture/TextureWaiters.hpp>

#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Desert::Assets
{
    class AssetManager; // AssetManager.hpp: the .cpp that resolves through the registry includes it
} // namespace Desert::Assets

namespace Desert::Runtime
{
    /// How much texture data one frame may copy to the GPU (AM2). A code default like WorldPartition's
    /// ResidencySettings, read by `TextureService::PumpUploads` every frame.
    struct TextureUploadSettings
    {
        /// 8 MiB: one 1k RGBA8 texture with its mips (5.6 MB) or one 2k BC7 (5.6 MB) per frame, or a dozen
        /// 512 BC textures. A frame always uploads at least one waiting texture, whatever its size.
        uint64_t BytesPerFrame = 8ull * 1024ull * 1024ull;
        /// Cooks that may hold decoded pixels at once, from the worker to the upload (CookAdmission). 8 x 22 MB
        /// (a 2k RGBA8 with mips) bounds that memory at ~180 MB however many textures a scene asks for.
        std::size_t CooksInFlight = 8;
    };

    /// MIP STREAMING (TEX-STREAMING), the code defaults of UE's r.Streaming.* that are not a quality choice. The
    /// pool's budget is one (r.Streaming.PoolSize): it is the Scalability row Textures.StreamingPoolMiB.
    struct TextureStreamingSettings
    {
        /// The mip tail: what a texture holds before any frame asked for it (UE's non-streamed mips), the first
        /// level no larger than this on its longer side. A texture this small or smaller is never streamed.
        uint32_t TailSize = 128;
        /// Texels a texture needs across the screen pixels its draw covers. Bounds are not UVs: one texture
        /// repeat across the object is assumed, and 2 keeps a texture tiled twice across its mesh sharp (UE reads
        /// the mesh's own UV density, FStreamingTextureBuildInfo::TexelFactor -- not carried by our meshes yet).
        float TexelsPerPixel = 2.0f;
        /// View frames a texture may go without any draw asking for it before it falls back to its tail. A view
        /// frame is a take of the demand in which a view opened a frame (TextureDemandFrame::ViewDrew); a loop
        /// iteration no view rendered in does not count, so an idle editor ages nothing (UE ages a texture from
        /// the last time a view rendered it, FStreamingRenderAsset::LastRenderTime).
        uint32_t UnseenFrames = 120;
        /// View frames (as above) the largest screen size a texture was asked for is held before a smaller ask
        /// replaces it (UE FStreamingRenderAsset keeps the max over its update window). A take can land while the
        /// render task still notes the frame before (OVERLAP-ON-1), so one take may carry only that frame's far
        /// draws; the held peak keeps such a take from dropping the mips the next take asks for again.
        uint32_t HoldFrames = 60;
        /// View frames (as above) between two pool lines in the log (only when the pool changed).
        uint32_t LogEveryFrames = 120;
    };

    /// What a cook worker hands the frame loop: the decoded texture, or why there is none.
    struct TextureCookOutcome
    {
        /// The worker made the image and staged its levels (Texture2D::PrepareCooked); copies not recorded yet.
        std::optional<Graphic::Texture2D::PreparedTexture2D> Prepared;
        std::string                             Error;
    };

    using TextureUploads = TextureUploadQueue<Assets::AssetHandle, TextureCookOutcome>;

    /**
     * Textures ON DEMAND (AL1-4). Nothing registers every texture at boot any more: a handle nobody
     * announced is discovered from its content-registry row the first time it is asked for, its `.detex`
     * metadata is read through `AsyncAssetLoader`, and the GPU texture is built in the completion, on the
     * main thread. Until then the answer is Pending, and a material that bound a slot's default meanwhile
     * is rebuilt when the texture lands (`RebuildWhenReady`).
     *
     * THE COOK AND THE UPLOAD ARE NOT ON THE READ'S COMPLETION (AM2). The completion hands the platform-data
     * read -- a DDC hit, or on a miss the cook that fills the DDC (1.2 s for a 1k noise texture in Debug) --
     * to a JobSystem worker. The worker's decoded result waits in `TextureUploads`, and `PumpUploads` creates
     * GPU images from it once per frame within `TextureUploadSettings::BytesPerFrame`. The texture stays
     * Pending, drawing the slot default, until its upload runs.
     *
     * THE TABLE HAS ITS OWN READER-WRITER LOCK (CPU-ONE-SYNC R15; UE FRWLock per table). Render workers ask it
     * while the frame loop settles it: `Require`'s hit, `Get`, `AwaitedBy`, the counters and the streaming scan
     * take it SHARED; a miss (re-checked), `RebuildWhenReady`, a read's completion, an upload's commit, the
     * streaming commit of the rows that move (re-checked; none on a frame with nothing to move) and `Clear` take
     * it EXCLUSIVE. One order: the material service's lock, then `m_DiscoverLock`, then `m_TableLock`, then
     * only leaf locks (the loader's, the job queue's, the log's). Nothing runs under the table lock that reads a
     * file, creates or frees a GPU image, asks the AssetManager, or reaches RenderTask (an AfterJoin may run at
     * once or Join, and a join waits for workers that wait for this lock) or the material service.
     */
    /// WHETHER A TEXTURE IS DRAWN AS IT IS ABOUT TO BE ASKED FOR (WP-HLOD-WARMUP): TextureService::WarmthFor.
    enum class TextureWarmth : uint8_t
    {
        Arriving, ///< not built, a read or a mip raise in flight, or short of the mips the size needs
        Resident, ///< built, at the mips the size needs, or at what the pool fit grants an ask that large
        Absent,   ///< nothing will arrive: failed, or not in the project (the draw binds the slot default)
    };

    class TextureService
    {
    public:
        /// The manager discovery creates shells in. Bound by ResourceRegistry::BindOnDemandAssets.
        void BindAssetManager( const std::weak_ptr<Assets::AssetManager>& assets );

        /// The handle of the .detex at @p path (relative to the project's Content, or absolute), registering its
        /// shell when nothing has yet: how a world parameter collection's Texture row names its texture.
        Common::ResultStr<Assets::AssetHandle> HandleForPath( const std::filesystem::path& path );

        // Eager: build the GPU texture now, for an asset the caller has just made (import, UI render target).
        void Register( const std::shared_ptr<Assets::TextureAsset>& texture );

        // Seed a shell the caller already holds (a freshly imported texture that is not in the registry yet).
        void RegisterAsset( const std::shared_ptr<Assets::TextureAsset>& texture );

        /// Ready, Pending (announced or discovered and being read) or Null (not in the project, or failed).
        /// Starts the read on the first ask; never blocks on the file.
        Assets::AssetRef<Graphic::Texture2D> Require( const Assets::AssetHandle& handle ) const;

        /// `Require` reduced to a pointer: null while Pending as well as when absent.
        Graphic::Texture2D* Get( const Assets::AssetHandle& handle ) const;

        /// ONE ROW OF A CLOSURE (AL1-8b): `Require`'s read start, with the loader handle to wait on appended
        /// to @p awaited while the read is in flight. Never reads on this thread.
        void StartRead( const Assets::AssetHandle& handle, std::vector<Assets::AssetHandle>& awaited ) const;

        /// A material that bound a slot default because @p texture was Pending; it is invalidated (rebuilt
        /// on its next draw) when the texture lands.
        void RebuildWhenReady( const Assets::AssetHandle& texture, const Assets::AssetHandle& material ) const;

        /// @p material still binds a slot default for a texture that has not settled (Ready or Failed). Asked per
        /// draw by render workers: no lock once nothing waits, the shared lock while something does.
        bool AwaitedBy( const Assets::AssetHandle& material ) const;

        /// Some material waits for a texture (AwaitedBy can answer true). No lock: false = AwaitedBy is false
        /// for every material, so a per-draw asker skips its own lookup of the material first.
        [[nodiscard]] bool AnyAwaited() const noexcept
        {
            return m_AnyWaiting.load( std::memory_order_acquire );
        }

        // Original source file of a texture (e.g. ".../foo.gif"), empty when the handle is unknown. The one
        // synchronous door: an unread shell is finished NOW through AsyncAssetLoader::FlushOne, which the
        // SyncLoadLedger counts.
        std::string GetSourcePath( const Assets::AssetHandle& handle ) const;

        /// Eviction (WP14b): forget the GPU texture built for @p handle, keeping the shell, so the next `Require`
        /// reads the file and builds it again. False when nothing is built for it. The image is not freed here:
        /// frames recorded before the sweep may still sample it, so it is parked (Assets::FrameRetireQueue).
        bool EvictBuilt( const Assets::AssetHandle& handle );

        /// Free the parked textures no frame in flight can still sample. Every frame, from the frame loop.
        std::size_t RetireEvicted();

        /// Create the GPU textures whose cook finished, within the per-frame upload budget. Every frame, from
        /// the frame loop, main thread. Returns how many results were taken (built, failed or stale).
        std::size_t PumpUploads();

        /// THE STREAMING STEP (TEX-STREAMING; UE FRenderAssetStreamingManager::UpdateResourceStreaming). Every
        /// frame, main thread, after PumpUploads: takes the frame's screen demand
        /// (Graphic::TextureStreamingDemand), turns it into the first mip each texture wants, fits the wanted set
        /// into the pool budget by dropping the least asked-for mips first, and starts the reads that move a
        /// texture to its wanted mips. The new levels go into the same texture when their upload runs
        /// (Texture2D::ReplaceLevels): no material is rebuilt. Decided under the SHARED table lock into a list of
        /// changes; one EXCLUSIVE section then commits only the rows that move, each re-checked against what the
        /// scan saw: a render worker's Require hit, Get and AwaitedBy run beside the scan and wait only for that
        /// short commit (a miss or a RebuildWhenReady also waits for the scan), and a frame with nothing to move
        /// takes no exclusive lock.
        void UpdateStreaming();

        /// DETERMINISTIC STREAMING (GRASS-FLICKER-CYCLE D6/D7; UE IStreamingManager::BlockTillAllRequestsFinished,
        /// which a movie render calls on every frame). While on, UpdateStreaming returns only when every move it
        /// listed is settled: it starts the reads, waits for their cooks (TextureUploadQueue) and for the upload
        /// batches (Graphic::GpuBatch::Wait), pumps them itself (PumpUploads, with no per-frame byte budget) and
        /// scans again, until a scan lists no move and InFlight() == 0. The hand-offs it queued (AdoptAtHandOff,
        /// StreamOutAtHandOff) run before this frame's views are drawn, as any streamed move's do. The frame then
        /// samples exactly the mips the fit granted to the demand UpdateStreaming took - a function of the frames
        /// played, never of the wall clock. A read that fails settles as it does unblocked (FinishCook) and ends
        /// the wait: no time-out, no retry. Off (the default) nothing waits. Main thread; the caller that owns a
        /// run of deterministic frames (the editor's frame burst) turns it on for that run and off after it.
        void SetStreamingBlocking( bool blocking );
        [[nodiscard]] bool StreamingBlocking() const;

        /// THE WARMUP'S QUESTION (WP-HLOD-WARMUP; UE's HLOD warmup asks the streamer before a swap): is @p handle
        /// drawn right now at the mips a draw @p screenPixels across needs - or, when the last streaming step's
        /// pool fit granted an ask that large less, at what it granted (waiting would bring no more)? Starts
        /// nothing: the caller asks `Require` and notes its demand (TextureStreamingDemand::SetWarmups). Main
        /// thread: it reads the frame loop's streaming fields, as UpdateStreaming does.
        [[nodiscard]] TextureWarmth WarmthFor( const Assets::AssetHandle& handle, float screenPixels ) const;

        /// Cooked results still waiting for their upload (tests, diagnostics).
        std::size_t PendingUploads() const;

        /// TEXTURES ASKED FOR AND NOT YET SETTLED: a read in flight, a cook on a worker, or a cooked result
        /// waiting for its upload — every entry that `Require` answers Pending. The one source of truth for
        /// "the pictures the scene asked for are still arriving" (UE
        /// IStreamingManager::BlockTillAllRequestsFinished before a HighResShot): the loader's Outstanding sees
        /// only the read, not the cook or the upload, so a gate on it alone opened while two thirds of Bistro's
        /// textures still drew the white slot default.
        std::size_t InFlight() const;

        /// THE STREAMER'S PART OF "THE WORLD IS RESIDENT" (LOAD-POPIN D6; UE
        /// IStreamingManager::BlockTillAllRequestsFinished before the movie player's LoadingIsDone): InFlight()
        /// plus the raises the last UpdateStreaming scan listed under the pool's fit (WantedFirstMip above
        /// ResidentFirstMip) and did not commit (a row the commit found moved, left for the next scan). A raise
        /// committed is a cook, so it is in InFlight() until its levels are resident. Main thread: the count is
        /// the frame loop's own, written by UpdateStreaming.
        [[nodiscard]] std::size_t PendingMoves() const;

        /// Monotonic: every raise UpdateStreaming began ("[TextureStreaming] '...' reads mip a -> b from its
        /// asset"). ContentWork's Started and the boot report's mip-raises-after-reveal count it. Main thread.
        [[nodiscard]] uint64_t RaisesBegun() const;

        void Clear();

    private:
        struct Entry
        {
            std::shared_ptr<Assets::TextureAsset> Source;
            std::shared_ptr<Graphic::Texture2D>   Built;
            Assets::LoadRequest                   Request;
            /// The read was asked for and neither of its delegates has run yet. Not `Request.IsValid()`: the
            /// loader takes a landed read out of its live set BEFORE the completion runs (Pump, then the delegate
            /// with its lock released), and in that window a worker saw no read and no cook - a second cook
            /// started, and a RebuildWhenReady was dropped with nothing left to settle it (CPU-ONE-SYNC step 11).
            bool Reading = false;
            /// Which cook the entry waits for; a result carrying another ticket is stale and dropped.
            uint64_t CookTicket = 0;
            /// The platform data is being read or cooked on a worker, or waits for its upload.
            bool Cooking = false;
            /// Latched so a corrupt file is not re-read every frame.
            bool Failed = false;
            /// Settled (built or failed) with its waiters' settle still queued behind the render work in flight:
            /// a material whose Require saw Pending before the upload still registers, and that settle takes it.
            bool SettleQueued = false;
            /// Streaming: the asset's level 0 size and every level's bytes (known after the first read), the
            /// level the built image starts at, the level the running read will start at, and the last view frame
            /// (m_StreamingFrame) a draw asked for the texture with how many screen pixels. The last two belong to
            /// the frame loop: UpdateStreaming alone reads and writes them, under the SHARED lock (no worker
            /// touches them), so a frame's screen demand takes no exclusive lock.
            uint32_t              FullWidth = 0, FullHeight = 0;
            std::vector<uint64_t> LevelBytes;
            uint32_t              ResidentFirstMip  = 0;
            uint32_t              RequestedFirstMip = Graphic::Texture2D::kStreamingTail;
            uint64_t              LastAskedFrame    = 0;
            uint64_t              HeldFrame         = 0;    // the frame AskedPixels was last raised or refreshed
            float                 AskedPixels       = 0.0f; // the largest ask held over HoldFrames
            /// The last streaming step's decision: the first level the held ask wants, and the first level the
            /// pool fit left it (larger = the pool took levels back). The frame loop's, as the two above.
            uint32_t WantedFirstMip = Graphic::Texture2D::kStreamingTail;
            uint32_t FitFirstMip    = Graphic::Texture2D::kStreamingTail;
            /// The finest level this source can be made resident at (NAMAQ-PROJECT D8): a raise to level N that
            /// failed (a level larger than the upload ring, a read the cook refused) sets it to N + 1, so no later
            /// step asks for N again - a refusal is final, as a failed first read is (Failed). It only rises; a
            /// new source (Register) starts it at 0 again. Written by FinishCook's exclusive commit, read by
            /// FirstMipFor.
            uint32_t ReachableFirstMip = 0;
        };

        /// The first level a draw @p asked pixels across needs (UE FStreamingRenderAsset::GetWantedMips): the
        /// smallest that still gives the screen the texels it covers; the tail for 0; never finer than the row's
        /// ReachableFirstMip. The one rule UpdateStreaming and WarmthFor both apply, so a warmup never waits for a
        /// level the streamer will not ask for again.
        static uint32_t FirstMipFor( const Entry& entry, float asked, const TextureStreamingSettings& settings );
        /// The tail: the first level no larger than TailSize on its longer side.
        static uint32_t TailMipOf( const Entry& entry, const TextureStreamingSettings& settings );

        /// What `Require` answers without starting anything: Ready, Null (failed, or no shell) or Pending (a read
        /// or a cook in flight). Empty for a row never asked for, whose read the caller starts. Lock held.
        static std::optional<Assets::AssetRef<Graphic::Texture2D>> Answer( const Assets::AssetHandle& handle,
                                                                           const Entry&               entry );
        /// A handle with no row yet gets its shell from the content registry: one discovery at a time under
        /// `m_DiscoverLock`, the AssetManager and the disk asked with the table unlocked. False when it has none.
        bool Discover( const Assets::AssetHandle& handle ) const;
        /// The waiters of a settled texture are settled, and their materials invalidated, at the hand-off. Called
        /// with the table lock released (AfterJoin may run it at once).
        void SettleAtHandOff( const Assets::AssetHandle& texture ) const;
        // THE LIVE-IMAGE CHANGES AT THE HAND-OFF (OVERLAP-ON-7): a streamed raise's swap and a stream-out move
        // the Image2D a recording view may read, so they run behind the render work in flight
        // (RenderTask::AfterJoin); a new texture nothing references yet is still built at once (FinishCook).
        static void AdoptAtHandOff( const std::shared_ptr<Graphic::Texture2D>& texture,
                                    Graphic::Texture2D::StagedLevels           staged );
        static void StreamOutAtHandOff( const std::shared_ptr<Graphic::Texture2D>& texture,
                                        uint32_t                                   droppedLevels );
        // These four run with the table lock held EXCLUSIVE by their caller.
        void BeginRead( const Assets::AssetHandle& handle, Entry& entry ) const;
        void BeginCook( const Assets::AssetHandle& handle, Entry& entry ) const;
        void SubmitCook( const Assets::AssetHandle& handle, const Entry& entry ) const;
        void StartAdmittedCooks();
        /// One upload result: checked shared, the GPU image staged or created unlocked, committed exclusive.
        /// @p recordMs: the main-thread time the upload's copies took to record (RecordUploads), in its log line.
        /// Called with the table lock released; it does not give the cook's admission back (its caller does).
        void FinishCook( const Assets::AssetHandle& handle, uint64_t ticket, TextureCookOutcome outcome,
                         double recordMs );

        /// A prepared texture whose copies PumpUploads records, a few levels a frame (CPU-STREAM-UPLOAD-RING). It
        /// holds its cook's admission (CookAdmission) until it leaves m_Recording: on the full path its decoded
        /// pixels are still in CPU memory, which is what CooksInFlight bounds. Frame loop only, outside the table
        /// lock: no worker reaches m_Recording; its rows name their entry by handle and ticket, never by address.
        struct RecordingUpload
        {
            Assets::AssetHandle                   Handle;
            uint64_t                              Ticket    = 0;
            uint64_t                              Remaining = 0;
            double                                RecordMs  = 0.0;
            Graphic::Texture2D::PreparedTexture2D Prepared;
            /// Its last step found no room in the upload ring: it waits for slices to retire and is not owed.
            bool Starved = false;
            /// A step of it is in the batch this pump records (failed with that batch if it is not submitted).
            bool InThisBatch = false;
            /// RecordUploads' shared check found its entry cleared or re-cooked: dropped with the table unlocked.
            bool Stale = false;
        };
        /// PumpUploads' second half: one batch for the copies of m_Recording within the frame's budget. Checks
        /// the rows SHARED, records the copies and settles the finished ones (FinishCook) with the table
        /// unlocked. Answers how many recordings left m_Recording: each owes its cook's admission back.
        std::size_t RecordUploads();
        /// Settles @p recording as failed with @p error (FinishCook: dropped there when stale). Its admission is
        /// its caller's to give back.
        void FailRecording( const RecordingUpload& recording, const std::string& error );

        /// Guards m_Entries, m_ReportedMissing, m_Waiters, m_CookAdmission and m_NextCookTicket.
        mutable std::shared_mutex m_TableLock;
        /// Serializes TEXTURE discovery only (`Discover` against itself): two workers missing one handle make one
        /// shell, and no two texture discoveries enter the AssetManager together. It is NOT the AssetManager's
        /// lock: mesh and material discovery and `HandleForPath` (FindByPath/CreateAsset, game thread) still reach
        /// AssetManager::CreateAsset beside it (CPU-ONE-SYNC R19). Taken before m_TableLock, never under.
        mutable std::mutex m_DiscoverLock;
        /// m_Waiters is not empty: written under the exclusive lock, read by AwaitedBy before any lock.
        mutable std::atomic<bool> m_AnyWaiting{ false };
        // Mutable: `Get` is const for its 25 callers and discovery on a miss is a cache fill, not a change
        // of what the service answers.
        mutable std::unordered_map<Assets::AssetHandle, Entry> m_Entries;
        mutable std::unordered_set<Assets::AssetHandle>        m_ReportedMissing;
        std::weak_ptr<Assets::AssetManager>                    m_Assets;
        /// Materials that drew a slot default while a texture was Pending.
        mutable TextureWaiters m_Waiters;
        /// Textures eviction dropped, alive until the frames that could sample them have retired. Frame loop
        /// only (EvictBuilt, RetireEvicted, Clear): no worker reaches it, so it is outside the table lock.
        Assets::FrameRetireQueue<std::shared_ptr<Graphic::Texture2D>> m_Retiring;
        /// Shared with the cook jobs, which may still finish after this service is cleared or destroyed.
        std::shared_ptr<TextureUploads> m_Uploads        = std::make_shared<TextureUploads>();
        mutable uint64_t                m_NextCookTicket = 0;
        TextureUploadSettings           m_UploadSettings;
        TextureStreamingSettings        m_StreamingSettings;
        // SetStreamingBlocking: UpdateStreaming settles every move it lists before it returns. Main thread only.
        bool                            m_StreamingBlocking = false;
        /// The streaming clock, in view frames: the takes of the demand in which a view opened a frame
        /// (TextureDemandFrame::ViewDrew). UpdateStreaming steps it, and every window above is measured on it.
        uint64_t m_StreamingFrame = 0;
        /// PendingMoves' second part: the raises the last scan listed and its commit did not begin. Main thread.
        std::size_t m_RaisesUncommitted = 0;
        /// RaisesBegun: every raise a commit began, never lowered (Clear keeps it: a counter, not a table row).
        uint64_t m_RaisesBegun = 0;
        // The pool's share of the video memory. Weighs twice a view's shadow histories: a texture below its size
        // blurs the whole picture, a light past its history reads its shadow map.
        Graphic::GpuMemoryBudget::Client m_PoolBudget{ "Texture streaming", 2.0f };
        uint64_t m_LoggedResident = 0, m_LoggedWanted = 0;
        /// Main thread: which asked-for cooks may run now; the rest wait as keys (SHOT-SETTLE-c).
        mutable CookAdmission<Assets::AssetHandle> m_CookAdmission{ m_UploadSettings.CooksInFlight };
        /// Main thread: the prepared textures being recorded, in the order their reads finished. At most
        /// CooksInFlight (each holds an admission): both are reserved to it once, so no pump allocates them.
        std::vector<RecordingUpload> m_Recording;
        /// Main thread, RecordUploads only: the recordings whose last level the batch being recorded holds.
        std::vector<RecordingUpload> m_Finished;
        /// The pumps' upload batches until the GPU has finished them: dropping one retires its upload-ring slices.
        std::vector<std::unique_ptr<Graphic::GpuBatch>> m_UploadBatches;
    };
} // namespace Desert::Runtime

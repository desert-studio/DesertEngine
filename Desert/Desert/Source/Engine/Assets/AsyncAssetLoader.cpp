#include "AsyncAssetLoader.hpp"

#include <Common/Core/JobSystem.hpp>
#include <Common/Core/Logger.hpp>
#include <Common/Core/Memory/HostMemoryTag.hpp>
#include <Common/Core/PathText.hpp>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Desert::Assets
{

    /// See the header: the loader owns this, rather than a free function owning it and the loader
    /// being a namespace in a class's clothing.
    struct AsyncAssetLoader::State
    {
        /// One request, from `Request()` to the delegate call that ends it.
        ///
        /// HELD BY `shared_ptr` AND NOT BY VALUE IN THE MAP, because a worker needs to keep writing into
        /// it after `Release()` has taken it out of the live set: releasing must not make a running read
        /// write through a dangling reference, and it must not make the read *wait* either.
        struct Record
        {
            uint64_t         Id = 0;
            AssetHandle      Handle{ 0 };
            Asset<AssetBase> Payload; ///< THE KEEP-ALIVE. The request owning this record is why the asset
                                      ///< stays in memory; there is no second reference count to forget.
            AsyncAssetLoader::OnReady  Ready;
            AsyncAssetLoader::OnCancel Cancel;

            bool        CancelRequested = false;
            bool        Settled         = false;
            LoadOutcome Outcome         = LoadOutcome::Failed;
            std::string Error;

            /// Set only by `Await`: the non-blocking question polled each `Pump()` until it says yes.
            std::function<bool()> Poll;
        };

        mutable std::mutex                                    Lock;
        std::unordered_map<uint64_t, std::shared_ptr<Record>> Live;

        /// Ids whose read has landed and whose completion delegate is owed a `Pump()`.
        std::vector<uint64_t> Done;
        /// Ids whose `Cancel()` is owed a `Pump()`. Kept apart from `Done` so that a cancel arriving
        /// after a completion still wins — see `Pump()`.
        std::vector<uint64_t> Cancelled;

        /// WHICH HANDLES HAVE A WORKER ON THEM, and who is waiting for it.
        ///
        /// Without this, two requests for one asset submit two jobs that both call `Load()` on the
        /// same object at the same time — a data race inside every `LoadFromFile` in the engine, none
        /// of which was written to be reentrant. The second and later requests for a handle get no
        /// job at all; they settle together with the first when it lands, with its outcome. That is
        /// also the honest answer: they asked for the same file and the same read served them.
        std::unordered_map<AssetHandle, std::vector<uint64_t>> Waiting;

        /// A READ THAT LANDED AND WHOSE COMPLETIONS ARE STILL OWED, by handle, with its outcome. An asset is
        /// ready only once its completion finished it (a material's surface template is resolved there), so
        /// between the landing and the delivery a shell reads "not ready"; a request made in that window joins
        /// this read instead of submitting a second `Load()` that would race the completion on the same object.
        /// Swept once nothing owed for the handle is left in `Done` (SweepDeliveredLocked).
        struct Landed
        {
            LoadOutcome Outcome = LoadOutcome::Failed;
            std::string Error;
        };
        std::unordered_map<AssetHandle, Landed> Delivering;

        /// THE JOB THAT OWNS THE READ of a waiting handle, by the id of the request that submitted it.
        /// `FlushOne` takes the read by erasing the ticket; a job whose ticket is gone (or belongs to a
        /// later read of the same handle) skips without reading or settling. Without it a job queued behind
        /// a flush read the file a second time after the flush had settled it.
        std::unordered_map<AssetHandle, uint64_t> Tickets;
        /// Handles a worker is inside `Load()` for; a flush of one of these waits instead of reading.
        std::unordered_set<AssetHandle> WorkerReading;

        uint64_t              NextId = 1;
        std::atomic<uint64_t> Started{ 0 };
        std::atomic<uint64_t> Cancels{ 0 };
        /// Jobs SUBMITTED and not yet returned: counted at `Submit`, not when a worker picks the job up.
        /// `ShutdownAndDrain` waits on it, so no job of a drained generation survives the drain. One still
        /// queued would otherwise start later, meet the ticket of a NEW request that reused its id after
        /// `ResetForTest`, read the OLD asset and settle the new request as loaded with its asset never
        /// read (FIX7: MeshServiceResidency failed about 4 % of Release runs exactly this way).
        std::atomic<int> InFlight{ 0 };
        /// Submitted jobs that have returned, counted under `Lock` BEFORE the job settles its waiters, so a
        /// host that sees `Outstanding() == 0` never sees this short of `Started` (LoadProgress).
        uint64_t Finished = 0;
        /// The read a worker began most recently, under `Lock`: the loading screen's current item.
        std::string CurrentPath;
        AssetTypeID CurrentType = AssetTypeID::Unknown;
    };

    namespace
    {
        /// The host census row an asset type's `Load()` is charged to (Common/Core/Memory/HostMemoryTag.hpp): the
        /// scope is opened on the thread that runs the load, a loader worker or the flushing caller.
        Common::Memory::HostMemoryTag HostTagOf( const AssetTypeID type ) noexcept
        {
            switch ( type )
            {
                case AssetTypeID::Shader:
                    return Common::Memory::HostMemoryTag::Shaders;
                case AssetTypeID::Mesh:
                    return Common::Memory::HostMemoryTag::MeshAssets;
                case AssetTypeID::Texture2D:
                case AssetTypeID::Skybox:
                    return Common::Memory::HostMemoryTag::TextureAssets;
                case AssetTypeID::Material:
                    return Common::Memory::HostMemoryTag::Materials;
                default:
                    return Common::Memory::HostMemoryTag::OtherAssets;
            }
        }

        /// Settle @p handle's whole waiting list with one outcome, under the caller's lock.
        void SettleWaitingLocked( AsyncAssetLoader::State& state, const AssetHandle& handle,
                                  const LoadOutcome outcome, const std::string& error )
        {
            const auto waiting = state.Waiting.find( handle );
            if ( waiting == state.Waiting.end() )
                return;

            bool owed = false;
            for ( const uint64_t id : waiting->second )
            {
                const auto live = state.Live.find( id );
                if ( live == state.Live.end() )
                    continue; // released while the read was running; nothing is owed to nobody

                live->second->Settled = true;
                live->second->Outcome = outcome;
                live->second->Error   = error;
                state.Done.push_back( id );
                owed = true;
            }
            state.Waiting.erase( waiting );
            if ( owed )
                state.Delivering[handle] = { .Outcome = outcome, .Error = error };
        }

        /// Forget every landed read none of whose completions is still owed, under the caller's lock.
        void SweepDeliveredLocked( AsyncAssetLoader::State& state )
        {
            std::erase_if( state.Delivering,
                           [&state]( const auto& entry )
                           {
                               return std::ranges::none_of( state.Done,
                                                            [&]( const uint64_t id )
                                                            {
                                                                const auto live = state.Live.find( id );
                                                                return live != state.Live.end() &&
                                                                       live->second->Handle == entry.first;
                                                            } );
                           } );
        }
    } // namespace

    LoadRequest::~LoadRequest()
    {
        Release();
    }

    LoadRequest::LoadRequest( LoadRequest&& other ) noexcept : m_Id( other.m_Id ), m_Handle( other.m_Handle )
    {
        other.m_Id = 0;
    }

    LoadRequest& LoadRequest::operator=( LoadRequest&& other ) noexcept
    {
        if ( this == &other )
            return *this;

        // THE OLD REQUEST IS RELEASED, NOT CANCELLED. Overwriting a handle is the caller saying "this
        // slot is about the new thing now"; it is not the caller asking to be told about the old one.
        Release();
        m_Id       = other.m_Id;
        m_Handle   = other.m_Handle;
        other.m_Id = 0;
        return *this;
    }

    bool LoadRequest::IsValid() const noexcept
    {
        return m_Id != 0 && AsyncAssetLoader::Get().IsLive( m_Id );
    }

    void LoadRequest::Cancel()
    {
        if ( m_Id == 0 )
            return;
        AsyncAssetLoader::Get().CancelById( m_Id );
        // ZEROED HERE, so the destructor that follows cannot turn this cancel into a release and swallow
        // the delegate the caller just asked for.
        m_Id = 0;
    }

    void LoadRequest::Release()
    {
        if ( m_Id == 0 )
            return;
        AsyncAssetLoader::Get().ReleaseById( m_Id );
        m_Id = 0;
    }

    AsyncAssetLoader::AsyncAssetLoader() : m_State( std::make_unique<State>() )
    {
    }

    // OUT OF LINE, AND IT HAS TO BE: `State` is incomplete in the header, so a destructor the compiler
    // wrote at each use site could not destroy the `unique_ptr`.
    AsyncAssetLoader::~AsyncAssetLoader() = default;

    AsyncAssetLoader& AsyncAssetLoader::Get()
    {
        static AsyncAssetLoader loader;
        return loader;
    }

    LoadRequest AsyncAssetLoader::Request( const Asset<AssetBase>& asset, OnReady onReady, OnCancel onCancel )
    {
        // THREE REFUSALS, ALL LOGGED, NONE OF THEM SILENT. A request with no completion delegate loads a
        // file nobody will hear about; a request with no cancel delegate is T2.3's named wedge; a request
        // with no asset has nothing to read. Each returns an invalid handle, which the caller can see.
        if ( !asset )
        {
            LOG_ERROR( "[AsyncLoad] a request was made with no asset; nothing was queued." );
            return {};
        }
        if ( !onReady )
        {
            LOG_ERROR( "[AsyncLoad] '{}' was requested with no completion delegate; nothing was queued.",
                       asset->GetMetadata().Filepath.string() );
            return {};
        }
        if ( !onCancel )
        {
            LOG_ERROR( "[AsyncLoad] '{}' was requested with no CANCEL delegate. Binding only a completion "
                       "is the wedge GAP_ANALYSIS T2.3 makes the cancel delegate mandatory to prevent: a "
                       "cancelled request would leave the caller waiting for a call that never comes. "
                       "Nothing was queued.",
                       asset->GetMetadata().Filepath.string() );
            return {};
        }

        State& state = *m_State;

        auto record     = std::make_shared<State::Record>();
        record->Handle  = asset->GetMetadata().Handle;
        record->Payload = asset;
        record->Ready   = std::move( onReady );
        record->Cancel  = std::move( onCancel );

        bool submit = false;
        {
            const std::lock_guard<std::mutex> guard( state.Lock );
            record->Id             = state.NextId++;
            state.Live[record->Id] = record;

            if ( asset->IsReadyForUse() )
            {
                // ALREADY RESIDENT, AND STILL DEFERRED. See the header: the one case that could have been
                // answered inside this call is exactly the case that would let a delegate run before the
                // caller has stored the handle this function is about to return.
                record->Settled = true;
                record->Outcome = LoadOutcome::Loaded;
                state.Done.push_back( record->Id );
            }
            else if ( const auto landed = state.Delivering.find( record->Handle );
                      landed != state.Delivering.end() )
            {
                // READ, NOT YET FINISHED: settled with the landed read's outcome and delivered after the
                // completions owed before it, so it sees the asset those completions finished.
                record->Settled = true;
                record->Outcome = landed->second.Outcome;
                record->Error   = landed->second.Error;
                state.Done.push_back( record->Id );
            }
            else if ( const auto waiting = state.Waiting.find( record->Handle ); waiting != state.Waiting.end() )
            {
                waiting->second.push_back( record->Id );
            }
            else
            {
                state.Waiting[record->Handle] = { record->Id };
                state.Tickets[record->Handle] = record->Id;
                submit                        = true;
            }
        }

        if ( submit )
        {
            state.Started.fetch_add( 1, std::memory_order_relaxed );
            const AssetHandle handle = record->Handle;
            const uint64_t    ticket = record->Id;
            // THE STATE IS CAPTURED BY POINTER, and its lifetime is the process's: the loader is a
            // function-local static, so the only way a worker could outlive it is a job still running at
            // exit -- which `ShutdownAndDrain` is there to make impossible.
            State* inner = m_State.get();
            inner->InFlight.fetch_add( 1, std::memory_order_relaxed );
            Common::JobSystem::Get().Submit(
                 [record, handle, ticket, inner]() noexcept
                 {
                     LoadOutcome outcome = LoadOutcome::Loaded;
                     std::string error;

                     bool        skip = false;
                     AssetTypeID type = AssetTypeID::Unknown;
                     {
                         const std::lock_guard<std::mutex> guard( inner->Lock );
                         // CANCELLED BEFORE A WORKER PICKED IT UP — so the read never happens at all.
                         // This is the half of `Cancel()` that actually saves work, and it is why a scene
                         // that was closed while loading does not sit through its own content.
                         skip = record->CancelRequested;
                         if ( const auto owner = inner->Tickets.find( handle );
                              owner == inner->Tickets.end() || owner->second != ticket )
                         {
                             // FlushOne took this read onto the caller's thread and settled it there.
                             ++inner->Finished;
                             inner->InFlight.fetch_sub( 1, std::memory_order_release );
                             return;
                         }
                         inner->WorkerReading.insert( handle );
                         if ( !skip )
                         {
                             const AssetMetadata& metadata = record->Payload->GetMetadata();
                             inner->CurrentPath            = Common::PathUtf8( metadata.Filepath.filename() );
                             inner->CurrentType            = metadata.AssetType;
                             type                          = metadata.AssetType;
                         }
                     }

                     if ( !skip )
                     {
                         // `Load()` AND NOT `EnsureLoaded()`, because `EnsureLoaded` needs the
                         // `AssetManager` to resolve dependencies and the manager is not thread-safe.
                         // The only asset type in this tree that resolves anything is `CloudTypeAsset`,
                         // which stays eagerly loaded; a future type that needs resolving does it in its
                         // completion delegate, back on the main thread.
                         const AsyncLoadMarker                 marker;
                         const Common::Memory::HostMemoryScope hostTag( HostTagOf( type ) );
                         if ( const auto loaded = record->Payload->Load(); !loaded )
                         {
                             outcome = LoadOutcome::Failed;
                             error   = loaded.GetError();
                         }
                     }

                     {
                         const std::lock_guard<std::mutex> guard( inner->Lock );
                         inner->WorkerReading.erase( handle );
                         inner->Tickets.erase( handle );
                         ++inner->Finished;
                         SettleWaitingLocked( *inner, handle, outcome, error );
                     }

                     inner->InFlight.fetch_sub( 1, std::memory_order_release );
                 } );
        }

        return { record->Id, record->Handle };
    }

    void AsyncAssetLoader::Pump()
    {
        State& state = *m_State;

        // GPU WAITS FIRST, OUTSIDE THE LOCK: a poll asks the device, and a record that settles here joins
        // `Done` below in this same tick, exactly like a read that landed.
        std::vector<std::shared_ptr<State::Record>> polled;
        {
            const std::lock_guard<std::mutex> guard( state.Lock );
            for ( const auto& [id, record] : state.Live )
                if ( record->Poll && !record->Settled && !record->CancelRequested )
                    polled.push_back( record );
        }
        for ( const auto& record : polled )
        {
            if ( !record->Poll() )
                continue;
            const std::lock_guard<std::mutex> guard( state.Lock );
            if ( !state.Live.contains( record->Id ) || record->Settled )
                continue;
            record->Settled = true;
            record->Outcome = LoadOutcome::Loaded;
            state.Done.push_back( record->Id );
        }

        std::vector<std::shared_ptr<State::Record>> cancelled;
        std::vector<std::shared_ptr<State::Record>> completed;
        {
            const std::lock_guard<std::mutex> guard( state.Lock );

            // CANCELS FIRST, AND THAT ORDER IS THE CONTRACT. A request whose read landed in the same
            // tick it was cancelled has an id in BOTH lists; taking it out of the live set here is what
            // makes the completion loop below skip it. One request, one delegate, chosen by the caller.
            for ( const uint64_t id : state.Cancelled )
            {
                const auto live = state.Live.find( id );
                if ( live == state.Live.end() )
                    continue;
                cancelled.push_back( live->second );
                state.Live.erase( live );
            }
            state.Cancelled.clear();

            for ( const uint64_t id : state.Done )
            {
                const auto live = state.Live.find( id );
                if ( live == state.Live.end() )
                    continue;
                completed.push_back( live->second );
                state.Live.erase( live );
            }
            state.Done.clear();
        }

        // OUTSIDE THE LOCK. A delegate is allowed to issue the next request — a cloud type's completion
        // asking for the volume it names is the shape this whole tier is built for — and doing that under
        // our own mutex would deadlock on the first one.
        for ( const auto& record : cancelled )
            record->Cancel();

        for ( const auto& record : completed )
            record->Ready( record->Payload, record->Outcome, record->Error );

        const std::lock_guard<std::mutex> guard( state.Lock );
        SweepDeliveredLocked( state );
    }

    bool AsyncAssetLoader::FlushOne( const AssetHandle& handle )
    {
        State& state = *m_State;

        std::shared_ptr<State::Record> reader;
        bool                           mustWait = false;
        {
            const std::lock_guard<std::mutex> guard( state.Lock );
            if ( const auto waiting = state.Waiting.find( handle ); waiting != state.Waiting.end() )
            {
                if ( state.WorkerReading.contains( handle ) )
                    mustWait = true; // a worker is inside Load() already; the file is not read twice
                else
                {
                    for ( const uint64_t id : waiting->second )
                        if ( const auto live = state.Live.find( id ); live != state.Live.end() )
                        {
                            reader = live->second;
                            break;
                        }
                    if ( reader )
                        state.Tickets.erase( handle ); // the queued job now skips
                }
            }
        }

        if ( reader )
        {
            // ON THIS THREAD AND WITHOUT AN AsyncLoadMarker, deliberately: a flush is a synchronous load the
            // caller asked for, and SyncLoadLedger has to count it as one (as in-frame, inside a frame).
            LoadOutcome outcome = LoadOutcome::Loaded;
            std::string error;
            {
                const Common::Memory::HostMemoryScope hostTag( HostTagOf( reader->Payload->GetMetadata().AssetType ) );
                if ( const auto loaded = reader->Payload->Load(); !loaded )
                {
                    outcome = LoadOutcome::Failed;
                    error   = loaded.GetError();
                }
            }
            const std::lock_guard<std::mutex> guard( state.Lock );
            SettleWaitingLocked( state, handle, outcome, error );
        }
        else if ( mustWait )
        {
            for ( ;; )
            {
                {
                    const std::lock_guard<std::mutex> guard( state.Lock );
                    if ( state.Waiting.find( handle ) == state.Waiting.end() )
                        break;
                }
                std::this_thread::yield();
            }
        }

        // Deliver only THIS handle's settled requests; every other completion keeps its place for Pump.
        return DeliverCompleted( handle );
    }

    bool AsyncAssetLoader::AwaitOne( const AssetHandle& handle )
    {
        State& state = *m_State;
        for ( ;; )
        {
            LoadProgress now;
            {
                const std::lock_guard<std::mutex> guard( state.Lock );
                if ( state.Waiting.find( handle ) == state.Waiting.end() )
                    break;
                if ( m_WaitFeedback )
                    now = { state.Started.load( std::memory_order_relaxed ), state.Finished, state.CurrentPath,
                            state.CurrentType };
            }
            // EACH READ THAT LANDS WHILE THIS THREAD WAITS IS REPORTED (LOAD-SHOW-c), outside the lock: the
            // feedback may draw a whole frame of the loading window (EditorLayer's slow-task frame).
            ReportWaitProgress( now );
            // The queued job is a worker's to run; this thread only waits for it to settle.
            std::this_thread::yield();
        }
        const bool delivered = DeliverCompleted( handle );
        if ( m_WaitFeedback )
            ReportWaitProgress( Progress() ); // the reads that landed since the last poll, this one included
        return delivered;
    }

    void AsyncAssetLoader::ReportWaitProgress( LoadProgress now )
    {
        // ONE CALL PER READ THAT RETURNED, IN ORDER — UE's `EnterProgressFrame` once per unit of work. Two reads
        // that land between two polls are two calls (`Finished` one apart), never one call that skips a number,
        // so a host counting calls counts reads.
        if ( !m_WaitFeedback )
            return;
        const uint64_t landed = now.Finished;
        while ( m_WaitReported < landed )
        {
            now.Finished = ++m_WaitReported;
            m_WaitFeedback( now );
        }
    }

    bool AsyncAssetLoader::DeliverCompleted( const AssetHandle& handle )
    {
        State&                                      state = *m_State;
        std::vector<std::shared_ptr<State::Record>> completed;
        {
            const std::lock_guard<std::mutex> guard( state.Lock );
            std::erase_if( state.Done,
                           [&]( const uint64_t id )
                           {
                               const auto live = state.Live.find( id );
                               if ( live == state.Live.end() || live->second->Handle != handle )
                                   return false;
                               completed.push_back( live->second );
                               state.Live.erase( live );
                               return true;
                           } );
        }
        for ( const auto& record : completed )
            record->Ready( record->Payload, record->Outcome, record->Error );
        {
            const std::lock_guard<std::mutex> guard( state.Lock );
            SweepDeliveredLocked( state );
        }
        return !completed.empty();
    }

    LoadRequest AsyncAssetLoader::Await( const AssetHandle& handle, std::function<bool()> isDone,
                                         std::function<void()> onDone, OnCancel onCancel )
    {
        if ( !isDone || !onDone || !onCancel )
        {
            LOG_ERROR( "[AsyncLoad] an await for handle {} was refused: {} delegate is null, and every one "
                       "of the three is required.",
                       static_cast<uint64_t>( handle ),
                       !isDone ? "the poll" : ( !onDone ? "the done" : "the cancel" ) );
            return {};
        }

        State& state   = *m_State;
        auto   record  = std::make_shared<State::Record>();
        record->Handle = handle;
        record->Poll   = std::move( isDone );
        record->Ready  = [done = std::move( onDone )]( const Asset<AssetBase>&, LoadOutcome, const std::string& )
        { done(); };
        record->Cancel = std::move( onCancel );

        const std::lock_guard<std::mutex> guard( state.Lock );
        record->Id             = state.NextId++;
        state.Live[record->Id] = record;
        return { record->Id, handle };
    }

    size_t AsyncAssetLoader::Outstanding() const
    {
        const State&                      state = *m_State;
        const std::lock_guard<std::mutex> guard( state.Lock );
        return state.Live.size();
    }

    uint64_t AsyncAssetLoader::StartedCount() const
    {
        return m_State->Started.load( std::memory_order_relaxed );
    }

    LoadProgress AsyncAssetLoader::Progress() const
    {
        const State&                      state = *m_State;
        const std::lock_guard<std::mutex> guard( state.Lock );
        return { state.Started.load( std::memory_order_relaxed ), state.Finished, state.CurrentPath,
                 state.CurrentType };
    }

    AsyncAssetLoader::WaitFeedback AsyncAssetLoader::SetWaitFeedback( WaitFeedback feedback )
    {
        // Reads that returned before this feedback was installed are not its to report.
        m_WaitReported = Progress().Finished;
        return std::exchange( m_WaitFeedback, std::move( feedback ) );
    }

    uint64_t AsyncAssetLoader::CancelledCount() const
    {
        return m_State->Cancels.load( std::memory_order_relaxed );
    }

    bool AsyncAssetLoader::IsRequested( const AssetHandle& handle ) const
    {
        const State&                      state = *m_State;
        const std::lock_guard<std::mutex> guard( state.Lock );
        return std::ranges::any_of( state.Live,
                                    [&handle]( const auto& entry ) { return entry.second->Handle == handle; } );
    }

    void AsyncAssetLoader::CancelById( const uint64_t id )
    {
        State&                            state = *m_State;
        const std::lock_guard<std::mutex> guard( state.Lock );

        const auto live = state.Live.find( id );
        if ( live == state.Live.end() || live->second->CancelRequested )
            return;

        live->second->CancelRequested = true;
        state.Cancelled.push_back( id );
        state.Cancels.fetch_add( 1, std::memory_order_relaxed );
    }

    void AsyncAssetLoader::ReleaseById( const uint64_t id )
    {
        State&                            state = *m_State;
        const std::lock_guard<std::mutex> guard( state.Lock );
        // The worker, if there is one, keeps its own `shared_ptr<Record>` and finishes the read it
        // started; `SettleWaitingLocked` will find no live entry for this id and owe nothing.
        state.Live.erase( id );
    }

    bool AsyncAssetLoader::IsLive( const uint64_t id ) const
    {
        const State&                      state = *m_State;
        const std::lock_guard<std::mutex> guard( state.Lock );
        return state.Live.find( id ) != state.Live.end();
    }

    void AsyncAssetLoader::ShutdownAndDrain()
    {
        State& state = *m_State;
        {
            const std::lock_guard<std::mutex> guard( state.Lock );
            state.Live.clear();
            state.Done.clear();
            state.Cancelled.clear();
            state.Waiting.clear();
            state.Delivering.clear();
            state.Tickets.clear();
            state.WorkerReading.clear();
        }

        // SPIN RATHER THAN CONDITION-VARIABLE, and it is a deliberate trade for a path that runs twice in
        // a process. It waits for QUEUED jobs as well as running ones: a queued job of this generation
        // that started after the drain would act on the next generation's tickets (see `InFlight`), and
        // nobody may be inside `LoadFromFile` when the allocator goes away.
        while ( state.InFlight.load( std::memory_order_acquire ) > 0 )
            std::this_thread::yield();
    }

    void AsyncAssetLoader::ResetForTest()
    {
        ShutdownAndDrain();
        State&                            state = *m_State;
        const std::lock_guard<std::mutex> guard( state.Lock );
        state.NextId = 1;
        state.Started.store( 0, std::memory_order_relaxed );
        state.Cancels.store( 0, std::memory_order_relaxed );
        state.Finished    = 0;
        state.CurrentPath = {};
        state.CurrentType = AssetTypeID::Unknown;
        m_WaitReported    = 0;
    }
} // namespace Desert::Assets

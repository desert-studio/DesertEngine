// WHAT MAKES LAZINESS SAFE, ASSERTED ONE RULE AT A TIME.
//
// `Docs/World/GAP_ANALYSIS.md` §3.1 states the trap this suite guards, and it is written in our own
// tree at `AssetPreloader.cpp`: the cloud volumes load eagerly because "deferring would buy a stall
// exactly where the sky first appears". That sentence is true, and it is the reason T2.2 and T2.3 are
// one unit -- laziness without asynchrony and without an expressible "not here yet" does not remove a
// cost, it moves it into a frame. So the properties below are not conveniences of an API. Each one is
// a defect class that a lazy loader without it reintroduces:
//
//   * completion deferred ALWAYS -> no delegate runs before the caller has stored its own handle;
//   * the request handle IS the keep-alive -> "who wants this" and "what keeps it" cannot disagree;
//   * `Cancel()` != `Release()`, cancel delegate MANDATORY -> a cancelled caller is never left waiting
//     for a call that is not coming (`05` §2.3, and T2.3's one bolded word);
//   * one read per asset however many callers ask -> `LoadFromFile` is not reentrant anywhere in this
//     engine, and two jobs on one asset is a data race in every implementation of it;
//   * a worker read is counted ASYNC and never IN-FRAME -> otherwise the instrument that measures this
//     whole tier reports the fix as the disease.

#include <Common/Core/JobSystem.hpp>
#include <Engine/Assets/AsyncAssetLoader.hpp>
#include <Engine/Assets/ContentWork.hpp>
#include <Engine/Assets/SyncLoadLedger.hpp>
#include <Engine/Runtime/Services/Texture/TextureWaiters.hpp>

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <format>
#include <string>
#include <thread>
#include <vector>
#include "../../TestSupport/engine_dir.hpp"
#include "../../TestSupport/project_scope.hpp"
#include "../../TestSupport/runner.hpp"

using Desert::Assets::AssetBase;
using Desert::Assets::AssetTypeID;
using Desert::Assets::AsyncAssetLoader;
using Desert::Assets::LoadOutcome;
using Desert::Assets::LoadProgress;
using Desert::Assets::LoadRequest;
using Desert::Assets::ScopedWaitFeedback;
using Desert::Assets::SyncLoadLedger;

namespace
{
    /// An asset whose "file" is a member: the read is a sleep and a flag, so a test can hold a worker
    /// inside `LoadFromFile` for as long as it needs without touching a disk. Reading a real file
    /// would make every timing here a property of this machine's page cache.
    class ProbeAsset final : public AssetBase
    {
    public:
        explicit ProbeAsset( const std::string& name, const bool succeeds = true )
             : AssetBase( Common::Filepath( name ), AssetTypeID::Unknown ), m_Succeeds( succeeds )
        {
        }

        Common::BoolResultStr Unload() override
        {
            m_Ready = false;
            return BOOLSUCCESS;
        }

        bool IsReadyForUse() const override
        {
            return m_Ready;
        }

        static AssetTypeID GetTypeID()
        {
            return AssetTypeID::Unknown;
        }

        /// How many times a worker actually ran the read. The number two callers must never produce.
        std::atomic<int> Reads{ 0 };
        /// Held high to keep a worker inside the read, so a test can cancel or release mid-flight.
        std::atomic<bool> HoldInsideRead{ false };
        /// Raised by the worker the moment it is inside the read; lets a test wait for that instead of
        /// sleeping a guessed interval.
        std::atomic<bool> InsideRead{ false };

    protected:
        Common::BoolResultStr LoadFromFile() override
        {
            Reads.fetch_add( 1, std::memory_order_relaxed );
            InsideRead.store( true, std::memory_order_release );
            while ( HoldInsideRead.load( std::memory_order_acquire ) )
                std::this_thread::yield();
            InsideRead.store( false, std::memory_order_release );

            if ( !m_Succeeds )
                return Common::MakeFormattedError<bool>( "the probe was told to fail" );

            m_Ready = true;
            return BOOLSUCCESS;
        }

    private:
        bool m_Ready    = false;
        bool m_Succeeds = true;
    };

    class AsyncAssetLoad : public ::testing::Test
    {
    protected:
        void SetUp() override
        {
            AsyncAssetLoader::Get().ResetForTest();
            SyncLoadLedger::ResetForTest();
        }

        void TearDown() override
        {
            AsyncAssetLoader::Get().ShutdownAndDrain();
        }

        /// Pump until the loader is quiet or the deadline passes. THE DEADLINE IS THE POINT: a test
        /// that spun forever on a wedged request would report as a hang rather than as a failure, and
        /// a hang in CI is indistinguishable from a machine that went away.
        static bool PumpUntilQuiet( const int milliseconds = 5000 )
        {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds( milliseconds );
            while ( std::chrono::steady_clock::now() < deadline )
            {
                AsyncAssetLoader::Get().Pump();
                if ( AsyncAssetLoader::Get().Outstanding() == 0 )
                    return true;
                std::this_thread::yield();
            }
            return false;
        }

        static void WaitUntilInsideRead( const ProbeAsset& asset )
        {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds( 5 );
            while ( !asset.InsideRead.load( std::memory_order_acquire ) &&
                    std::chrono::steady_clock::now() < deadline )
                std::this_thread::yield();
        }
    };
} // namespace

// ── ALWAYS DEFERRED ──────────────────────────────────────────────────────────────────────────────

TEST_F( AsyncAssetLoad, CompletionNeverRunsInsideRequestEvenWhenTheAssetIsAlreadyResident )
{
    auto asset = std::make_shared<ProbeAsset>( "resident.probe" );
    ASSERT_TRUE( asset->Load().IsSuccess() );
    ASSERT_TRUE( asset->IsReadyForUse() );

    bool ready   = false;
    auto request = AsyncAssetLoader::Get().Request(
         asset, [&ready]( const auto&, LoadOutcome, const std::string& ) { ready = true; }, [] {} );

    // THE ONE CASE THAT COULD HAVE BEEN ANSWERED IMMEDIATELY, and it is the case that would let a
    // delegate run before `request` above exists. Every caller that stores its handle in the same
    // statement -- which is every caller -- would then be re-entered mid-construction.
    EXPECT_FALSE( ready ) << "a resident asset completed inside Request(). The caller's handle did not "
                             "exist yet when its own delegate ran.";
    EXPECT_TRUE( request.IsValid() );
    EXPECT_EQ( AsyncAssetLoader::Get().Outstanding(), 1u );

    AsyncAssetLoader::Get().Pump();
    EXPECT_TRUE( ready );
    EXPECT_EQ( AsyncAssetLoader::Get().Outstanding(), 0u );

    // AND NO READ HAPPENED. A resident asset is not re-read to satisfy the deferral rule.
    EXPECT_EQ( asset->Reads.load(), 1 ) << "the resident short-circuit re-read the file.";
    EXPECT_EQ( AsyncAssetLoader::Get().StartedCount(), 0u );
}

TEST_F( AsyncAssetLoad, CompletionNeverRunsInsideRequestWhenAReadHasToHappen )
{
    auto asset = std::make_shared<ProbeAsset>( "cold.probe" );

    std::atomic<bool> ready{ false };
    auto              request = AsyncAssetLoader::Get().Request(
         asset, [&ready]( const auto&, LoadOutcome, const std::string& ) { ready.store( true ); }, [] {} );

    EXPECT_FALSE( ready.load() );
    ASSERT_TRUE( PumpUntilQuiet() );
    EXPECT_TRUE( ready.load() );
    EXPECT_TRUE( asset->IsReadyForUse() );
    EXPECT_EQ( asset->Reads.load(), 1 );
}

// ── THE HANDLE IS THE KEEP-ALIVE ─────────────────────────────────────────────────────────────────

TEST_F( AsyncAssetLoad, TheLiveRequestIsWhatKeepsTheAssetInMemory )
{
    std::weak_ptr<ProbeAsset> observer;
    {
        auto asset = std::make_shared<ProbeAsset>( "keepalive.probe" );
        observer   = asset;

        auto request = AsyncAssetLoader::Get().Request(
             asset, []( const auto&, LoadOutcome, const std::string& ) {}, [] {} );
        ASSERT_TRUE( request.IsValid() );

        // The caller drops its own reference. The request is the only thing left holding the asset,
        // and that is the design: "who wants this loaded" and "what keeps it resident" are one fact.
        asset.reset();
        EXPECT_FALSE( observer.expired() ) << "the asset died while a request for it was still live.";

        ASSERT_TRUE( PumpUntilQuiet() );
    }
    EXPECT_TRUE( observer.expired() );
}

// ── CANCEL IS NOT RELEASE ────────────────────────────────────────────────────────────────────────

TEST_F( AsyncAssetLoad, CancelFiresTheCancelDelegateAndNeverTheCompletion )
{
    auto asset = std::make_shared<ProbeAsset>( "cancelled.probe" );
    asset->HoldInsideRead.store( true );

    int  completions = 0;
    int  cancels     = 0;
    auto request     = AsyncAssetLoader::Get().Request(
         asset, [&completions]( const auto&, LoadOutcome, const std::string& ) { ++completions; },
         [&cancels] { ++cancels; } );

    WaitUntilInsideRead( *asset );
    request.Cancel();

    // DEFERRED LIKE EVERYTHING ELSE. A cancel that ran inside `Cancel()` would re-enter the caller
    // from the middle of its own teardown, which is the reentrancy the deferral rule removes.
    EXPECT_EQ( cancels, 0 );

    asset->HoldInsideRead.store( false );
    ASSERT_TRUE( PumpUntilQuiet() );

    EXPECT_EQ( cancels, 1 );
    EXPECT_EQ( completions, 0 ) << "a cancelled request also completed. One request owes exactly one "
                                   "delegate call, and which one is the caller's decision.";
    EXPECT_FALSE( request.IsValid() );
    EXPECT_EQ( AsyncAssetLoader::Get().CancelledCount(), 1u );
}

TEST_F( AsyncAssetLoad, CancelAfterTheReadLandedStillWinsOverTheQueuedCompletion )
{
    auto asset = std::make_shared<ProbeAsset>( "late-cancel.probe" );

    int  completions = 0;
    int  cancels     = 0;
    auto request     = AsyncAssetLoader::Get().Request(
         asset, [&completions]( const auto&, LoadOutcome, const std::string& ) { ++completions; },
         [&cancels] { ++cancels; } );

    // Let the worker finish, but do not pump: the completion is now queued and owed.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds( 5 );
    while ( !asset->IsReadyForUse() && std::chrono::steady_clock::now() < deadline )
        std::this_thread::yield();
    ASSERT_TRUE( asset->IsReadyForUse() );

    request.Cancel();
    ASSERT_TRUE( PumpUntilQuiet() );

    EXPECT_EQ( cancels, 1 );
    EXPECT_EQ( completions, 0 ) << "the queued completion beat a cancel that had already been asked "
                                   "for. Which delegate fires must be decided by the caller, not by "
                                   "whether a tick happened to have run.";
}

TEST_F( AsyncAssetLoad, ReleaseFiresNothingAtAll )
{
    auto asset = std::make_shared<ProbeAsset>( "released.probe" );

    int completions = 0;
    int cancels     = 0;
    {
        auto request = AsyncAssetLoader::Get().Request(
             asset, [&completions]( const auto&, LoadOutcome, const std::string& ) { ++completions; },
             [&cancels] { ++cancels; } );
        // The destructor releases. The caller stopped caring; it does not need to be told what it did.
    }

    ASSERT_TRUE( PumpUntilQuiet() );
    EXPECT_EQ( completions, 0 );
    EXPECT_EQ( cancels, 0 ) << "a released request fired the cancel delegate. `Release` and `Cancel` "
                               "are different answers to different questions; a caller that destroyed "
                               "its handle mid-teardown would be re-entered by its own cancel path.";
    EXPECT_EQ( AsyncAssetLoader::Get().CancelledCount(), 0u );
}

TEST_F( AsyncAssetLoad, CancelBeforeAWorkerReachesItSkipsTheReadEntirely )
{
    // THE HALF OF CANCEL THAT SAVES WORK. A scene closed while its content is queued must not sit
    // through the reads it no longer needs -- that is T2.3's "a scene that was closed should not wait
    // for its loads", and it is only true if the job checks before reading rather than after.
    //
    // "BEFORE A WORKER REACHES IT" IS A CONDITION THE TEST BUILDS, NOT ONE IT HOPES FOR. The pool runs
    // jobs on any worker in any order (JobSystem.hpp), so a victim queued behind blockers that do not
    // hold is free to be picked up the instant it is submitted -- and was, about once in a few hundred
    // ASan runs. Every worker is therefore parked inside a held read FIRST, each one confirmed inside
    // before the victim exists; only then is the victim requested and cancelled, and only then are the
    // workers let go. No worker can reach the victim before `Cancel()` because none is free to.
    const size_t workers = Common::JobSystem::Get().WorkerCount();
    ASSERT_GE( workers, 1u );

    std::vector<std::shared_ptr<ProbeAsset>> blockerAssets;
    std::vector<LoadRequest>                 blockers;
    for ( size_t i = 0; i < workers; ++i )
    {
        auto blocker = std::make_shared<ProbeAsset>( "blocker" + std::to_string( i ) + ".probe" );
        blocker->HoldInsideRead.store( true );
        blockers.push_back( AsyncAssetLoader::Get().Request(
             blocker, []( const auto&, LoadOutcome, const std::string& ) {}, [] {} ) );
        blockerAssets.push_back( std::move( blocker ) );
    }
    // A failed ASSERT below returns with every worker still spinning in a held read, and TearDown's
    // drain would then hang instead of reporting. The holds are dropped on EVERY way out of this test.
    struct LetGo
    {
        std::vector<std::shared_ptr<ProbeAsset>> Assets;
        ~LetGo()
        {
            for ( const auto& held : Assets )
                held->HoldInsideRead.store( false );
        }
    } letGo{ blockerAssets };
    for ( const auto& blocker : blockerAssets )
    {
        WaitUntilInsideRead( *blocker );
        ASSERT_TRUE( blocker->InsideRead.load( std::memory_order_acquire ) )
             << "a blocker never reached its read, so not every worker is held and the victim below "
                "could be picked up before it is cancelled.";
    }

    auto victim = std::make_shared<ProbeAsset>( "victim.probe" );
    auto request =
         AsyncAssetLoader::Get().Request( victim, []( const auto&, LoadOutcome, const std::string& ) {}, [] {} );
    request.Cancel();

    for ( const auto& blocker : blockerAssets )
        blocker->HoldInsideRead.store( false );
    for ( auto& held : blockers )
        held.Release();
    blockers.clear();

    ASSERT_TRUE( PumpUntilQuiet() );
    EXPECT_EQ( victim->Reads.load(), 0 ) << "a request cancelled before a worker reached it was read "
                                            "anyway.";
}

// ── THE MANDATORY CANCEL DELEGATE ────────────────────────────────────────────────────────────────

TEST_F( AsyncAssetLoad, ARequestWithNoCancelDelegateIsRefusedAndQueuesNothing )
{
    auto asset = std::make_shared<ProbeAsset>( "no-cancel.probe" );

    bool ready   = false;
    auto request = AsyncAssetLoader::Get().Request(
         asset, [&ready]( const auto&, LoadOutcome, const std::string& ) { ready = true; },
         AsyncAssetLoader::OnCancel{} );

    EXPECT_FALSE( request.IsValid() );
    EXPECT_EQ( AsyncAssetLoader::Get().Outstanding(), 0u );

    ASSERT_TRUE( PumpUntilQuiet() );
    EXPECT_FALSE( ready );
    EXPECT_EQ( asset->Reads.load(), 0 ) << "a refused request read the file anyway, so the refusal was "
                                           "an empty successful answer wearing a log line.";
}

TEST_F( AsyncAssetLoad, ARequestWithNoCompletionDelegateIsRefusedAndQueuesNothing )
{
    auto asset   = std::make_shared<ProbeAsset>( "no-ready.probe" );
    auto request = AsyncAssetLoader::Get().Request( asset, AsyncAssetLoader::OnReady{}, [] {} );

    EXPECT_FALSE( request.IsValid() );
    EXPECT_EQ( AsyncAssetLoader::Get().Outstanding(), 0u );
    ASSERT_TRUE( PumpUntilQuiet() );
    EXPECT_EQ( asset->Reads.load(), 0 );
}

TEST_F( AsyncAssetLoad, ARequestWithNoAssetIsRefused )
{
    auto request =
         AsyncAssetLoader::Get().Request( nullptr, []( const auto&, LoadOutcome, const std::string& ) {}, [] {} );
    EXPECT_FALSE( request.IsValid() );
    EXPECT_EQ( AsyncAssetLoader::Get().Outstanding(), 0u );
}

// ── ONE READ PER ASSET, HOWEVER MANY CALLERS ─────────────────────────────────────────────────────

TEST_F( AsyncAssetLoad, TwoRequestsForOneAssetProduceOneReadAndTwoCompletions )
{
    auto asset = std::make_shared<ProbeAsset>( "shared.probe" );
    asset->HoldInsideRead.store( true );

    int  first  = 0;
    int  second = 0;
    auto a      = AsyncAssetLoader::Get().Request(
         asset, [&first]( const auto&, LoadOutcome, const std::string& ) { ++first; }, [] {} );
    WaitUntilInsideRead( *asset );
    auto b = AsyncAssetLoader::Get().Request(
         asset, [&second]( const auto&, LoadOutcome, const std::string& ) { ++second; }, [] {} );

    asset->HoldInsideRead.store( false );
    ASSERT_TRUE( PumpUntilQuiet() );

    EXPECT_EQ( asset->Reads.load(), 1 ) << "two requests for one asset ran two reads. `LoadFromFile` is "
                                           "not reentrant in any implementation in this engine, so that "
                                           "is a data race and not merely wasted work.";
    EXPECT_EQ( first, 1 );
    EXPECT_EQ( second, 1 ) << "the second caller for an asset already being read was never told it "
                              "arrived.";
    EXPECT_EQ( AsyncAssetLoader::Get().StartedCount(), 1u );
}

// ── FAILURE REACHES THE CALLER AS A FAILURE ──────────────────────────────────────────────────────

TEST_F( AsyncAssetLoad, AFailedReadCompletesWithFailedAndCarriesTheReason )
{
    auto asset = std::make_shared<ProbeAsset>( "broken.probe", /*succeeds=*/false );

    LoadOutcome outcome = LoadOutcome::Loaded;
    std::string reason;
    auto        request = AsyncAssetLoader::Get().Request(
         asset,
         [&outcome, &reason]( const auto&, const LoadOutcome result, const std::string& error )
         {
             outcome = result;
             reason  = error;
         },
         [] {} );

    ASSERT_TRUE( PumpUntilQuiet() );
    EXPECT_EQ( outcome, LoadOutcome::Failed );
    EXPECT_FALSE( reason.empty() ) << "a failed read reported failure with no reason, which is the "
                                      "empty answer the caller cannot log.";
}

// ── THE LEDGER TELLS THE FIX APART FROM THE DISEASE ──────────────────────────────────────────────

TEST_F( AsyncAssetLoad, AWorkerReadIsCountedAsyncAndNeverAsAnInFrameHitch )
{
    // The boot is over: every synchronous load from here on is a hitch by the ledger's definition.
    SyncLoadLedger::NoteBootFinished();
    ASSERT_EQ( SyncLoadLedger::InFrameLoads(), 0u );

    auto asset = std::make_shared<ProbeAsset>( "worker.probe" );
    auto request =
         AsyncAssetLoader::Get().Request( asset, []( const auto&, LoadOutcome, const std::string& ) {}, [] {} );
    ASSERT_TRUE( PumpUntilQuiet() );

    EXPECT_EQ( SyncLoadLedger::AsyncLoads(), 1u );
    EXPECT_EQ( SyncLoadLedger::InFrameLoads(), 0u )
         << "a read on a JobSystem worker was counted as a frame that stopped to read a file. That is "
            "the one number this whole tier is judged by, and counting async work into it would make "
            "moving fifteen cloud files off the boot look exactly like introducing fifteen hitches.";
    EXPECT_EQ( SyncLoadLedger::Loads(), 1u ) << "an async read left the total. `Loads()` is how many "
                                                "files were read; the thread does not change that.";

    // NEGATIVE CONTROL, and without it the assertion above proves only that the counter exists: the
    // SAME read on the main thread must still be counted as the hitch it is.
    auto onMainThread = std::make_shared<ProbeAsset>( "main-thread.probe" );
    ASSERT_TRUE( onMainThread->Load().IsSuccess() );
    EXPECT_EQ( SyncLoadLedger::InFrameLoads(), 1u )
         << "a blocking load on the main thread after boot was NOT counted in-frame, so the async "
            "exemption above is exempting everything.";
    EXPECT_EQ( SyncLoadLedger::AsyncLoads(), 1u );
}

// ── FlushOne: THE ONE SYNCHRONOUS DOOR (AL1-4, plan §2.4(c)) ─────────────────────────────────────

namespace
{
    // Every worker parked inside a held read, so a request queued after them is certainly not started.
    struct ParkedWorkers
    {
        std::vector<std::shared_ptr<ProbeAsset>> Assets;
        std::vector<LoadRequest>                 Requests;

        ParkedWorkers()
        {
            for ( size_t i = 0; i < 64; ++i )
            {
                auto asset = std::make_shared<ProbeAsset>( "parked" + std::to_string( i ) + ".probe" );
                asset->HoldInsideRead.store( true );
                Requests.push_back( AsyncAssetLoader::Get().Request(
                     asset, []( const auto&, LoadOutcome, const std::string& ) {}, [] {} ) );
                Assets.push_back( std::move( asset ) );
            }
        }

        void Free()
        {
            for ( auto& asset : Assets )
                asset->HoldInsideRead.store( false );
            for ( auto& request : Requests )
                request.Release();
        }
    };
} // namespace

TEST_F( AsyncAssetLoad, FlushOneReadsOnTheCallingThreadAndTheLedgerCountsItAsSynchronous )
{
    SyncLoadLedger::NoteBootFinished();
    ParkedWorkers parked;

    auto victim    = std::make_shared<ProbeAsset>( "flushed.probe" );
    int  completed = 0;
    auto request   = AsyncAssetLoader::Get().Request(
         victim, [&completed]( const auto&, LoadOutcome outcome, const std::string& )
         { completed += outcome == LoadOutcome::Loaded ? 1 : 100; }, [] {} );

    const uint64_t inFrameBefore = SyncLoadLedger::InFrameLoads();
    EXPECT_TRUE( AsyncAssetLoader::Get().FlushOne( victim->GetMetadata().Handle ) );

    EXPECT_TRUE( victim->IsReadyForUse() ) << "FlushOne returned before the asset was read";
    EXPECT_EQ( completed, 1 ) << "FlushOne must fire the completion itself, once, before it returns";
    EXPECT_EQ( SyncLoadLedger::InFrameLoads(), inFrameBefore + 1 )
         << "a flush is a synchronous load the caller asked for; the ledger has to see it as one, or "
            "moving a read onto FlushOne hides a hitch instead of naming it";

    parked.Free();
    ASSERT_TRUE( PumpUntilQuiet() );
    EXPECT_EQ( victim->Reads.load(), 1 ) << "the worker read the file again after FlushOne had read it";
    EXPECT_EQ( completed, 1 ) << "Pump delivered a completion FlushOne had already delivered";
}

// AwaitOne is the scene-open door (AL1-5, plan §2.4(b)): the caller blocks, the WORKER reads, and the
// ledger must see an asynchronous load, not an in-frame one.
TEST_F( AsyncAssetLoad, AwaitOneBlocksUntilTheWorkerReadAndTheLedgerCountsNoInFrameLoad )
{
    SyncLoadLedger::NoteBootFinished();

    auto victim    = std::make_shared<ProbeAsset>( "awaited.probe" );
    int  completed = 0;
    // Snapshot the ledger BEFORE Request: the worker may read the asset the moment it is queued (Windows
    // Release did, and the counter had already moved when it was read after Request).
    const uint64_t inFrameBefore = SyncLoadLedger::InFrameLoads();
    const uint64_t asyncBefore   = SyncLoadLedger::AsyncLoads();
    auto request   = AsyncAssetLoader::Get().Request(
         victim, [&completed]( const auto&, LoadOutcome outcome, const std::string& )
         { completed += outcome == LoadOutcome::Loaded ? 1 : 100; }, [] {} );

    EXPECT_TRUE( AsyncAssetLoader::Get().AwaitOne( victim->GetMetadata().Handle ) );

    EXPECT_TRUE( victim->IsReadyForUse() ) << "AwaitOne returned before the worker had read the asset";
    EXPECT_EQ( completed, 1 ) << "AwaitOne must fire the completion itself, once, before it returns";
    EXPECT_EQ( SyncLoadLedger::InFrameLoads(), inFrameBefore )
         << "AwaitOne read on the calling thread: a scene open through it would count as an in-frame hitch";
    EXPECT_EQ( SyncLoadLedger::AsyncLoads(), asyncBefore + 1 );

    ASSERT_TRUE( PumpUntilQuiet() );
    EXPECT_EQ( victim->Reads.load(), 1 );
    EXPECT_EQ( completed, 1 ) << "Pump delivered a completion AwaitOne had already delivered";
}

TEST_F( AsyncAssetLoad, FlushOneDeliversOnlyItsOwnHandleAndLeavesTheRestForPump )
{
    auto mine       = std::make_shared<ProbeAsset>( "mine.probe" );
    auto theirs     = std::make_shared<ProbeAsset>( "theirs.probe" );
    int  mineDone   = 0;
    int  theirsDone = 0;
    auto a          = AsyncAssetLoader::Get().Request(
         mine, [&mineDone]( const auto&, LoadOutcome, const std::string& ) { ++mineDone; }, [] {} );
    auto b = AsyncAssetLoader::Get().Request(
         theirs, [&theirsDone]( const auto&, LoadOutcome, const std::string& ) { ++theirsDone; }, [] {} );

    // Let theirs land (settled, not pumped) so FlushOne has a foreign completion to leave alone.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds( 5 );
    while ( !theirs->IsReadyForUse() && std::chrono::steady_clock::now() < deadline )
        std::this_thread::yield();

    EXPECT_TRUE( AsyncAssetLoader::Get().FlushOne( mine->GetMetadata().Handle ) );
    EXPECT_EQ( mineDone, 1 );
    EXPECT_EQ( theirsDone, 0 ) << "FlushOne fired another handle's completion; that one belongs to Pump";

    ASSERT_TRUE( PumpUntilQuiet() );
    EXPECT_EQ( theirsDone, 1 );
    EXPECT_EQ( mineDone, 1 );
}

TEST_F( AsyncAssetLoad, FlushOneWaitsForAWorkerAlreadyInsideTheReadInsteadOfReadingTwice )
{
    auto asset = std::make_shared<ProbeAsset>( "busy.probe" );
    asset->HoldInsideRead.store( true );
    int  completed = 0;
    auto request   = AsyncAssetLoader::Get().Request(
         asset, [&completed]( const auto&, LoadOutcome, const std::string& ) { ++completed; }, [] {} );
    WaitUntilInsideRead( *asset );
    ASSERT_TRUE( asset->InsideRead.load() );

    std::thread release(
         [&asset]
         {
             std::this_thread::sleep_for( std::chrono::milliseconds( 20 ) );
             asset->HoldInsideRead.store( false );
         } );
    EXPECT_TRUE( AsyncAssetLoader::Get().FlushOne( asset->GetMetadata().Handle ) );
    release.join();

    EXPECT_EQ( asset->Reads.load(), 1 ) << "FlushOne read a file a worker was already reading";
    EXPECT_EQ( completed, 1 );
}

TEST_F( AsyncAssetLoad, FlushOneWithNothingRequestedDoesNothing )
{
    EXPECT_FALSE( AsyncAssetLoader::Get().FlushOne( Desert::Assets::AssetHandle{ 12345 } ) );
}

// ── PENDING -> READY: a material that drew a default is rebuilt when its texture lands ───────────

TEST( TextureWaiters, ATextureLandingInvalidatesEveryMaterialThatWaitedOnItExactlyOnce )
{
    Desert::Runtime::TextureWaiters   waiters;
    const Desert::Assets::AssetHandle texture{ 1 };
    const Desert::Assets::AssetHandle other{ 2 };
    const Desert::Assets::AssetHandle matA{ 10 };
    const Desert::Assets::AssetHandle matB{ 11 };

    // matA binds the texture in two slots (albedo + normal): still ONE rebuild.
    waiters.Add( texture, matA );
    waiters.Add( texture, matA );
    waiters.Add( texture, matB );
    waiters.Add( other, matB );

    uint32_t                                 generation = 0; // MaterialService::Invalidate's ++version
    std::vector<Desert::Assets::AssetHandle> rebuilt;
    const auto                               invalidate = [&]( const Desert::Assets::AssetHandle& material )
    {
        rebuilt.push_back( material );
        ++generation;
    };

    waiters.Settle( texture, invalidate );
    EXPECT_EQ( generation, 2u ) << "each material waiting on the texture is invalidated once";
    EXPECT_EQ( rebuilt, ( std::vector<Desert::Assets::AssetHandle>{ matA, matB } ) );

    waiters.Settle( texture, invalidate );
    EXPECT_EQ( generation, 2u ) << "a second settle of the same texture rebuilt materials again";

    waiters.Settle( other, invalidate );
    EXPECT_EQ( generation, 3u ) << "the other texture's waiter was lost when the first one settled";
}

// ── AWAIT: A GPU TAIL IS OUTSTANDING UNTIL ITS POLL SAYS YES (AL1-3c) ─────────────────────────────────
//
// A skybox whose cache missed is usable only at its convolution batch's fence. ContentGate reads
// `Outstanding()`, so an await that is not counted would let a load screen open on an unconvolved sky.

TEST_F( AsyncAssetLoad, AnAwaitIsOutstandingUntilItsPollSaysDoneAndThenCompletesOnce )
{
    bool gpuDone = false;
    int  polls   = 0;
    int  done    = 0;
    int  cancels = 0;
    auto awaited = AsyncAssetLoader::Get().Await(
         Desert::Assets::AssetHandle{ 42 },
         [&]
         {
             ++polls;
             return gpuDone;
         },
         [&done] { ++done; }, [&cancels] { ++cancels; } );
    ASSERT_TRUE( awaited.IsValid() );
    EXPECT_EQ( polls, 0 ) << "the poll ran inside Await(); every delegate belongs to Pump().";

    AsyncAssetLoader::Get().Pump();
    AsyncAssetLoader::Get().Pump();
    EXPECT_EQ( polls, 2 );
    EXPECT_EQ( done, 0 );
    EXPECT_EQ( AsyncAssetLoader::Get().Outstanding(), 1u ) << "a GPU tail still running is not counted";
    EXPECT_TRUE( AsyncAssetLoader::Get().IsRequested( Desert::Assets::AssetHandle{ 42 } ) );

    gpuDone = true;
    AsyncAssetLoader::Get().Pump();
    EXPECT_EQ( done, 1 );
    EXPECT_EQ( cancels, 0 );
    EXPECT_EQ( AsyncAssetLoader::Get().Outstanding(), 0u );
    EXPECT_FALSE( awaited.IsValid() );

    AsyncAssetLoader::Get().Pump();
    EXPECT_EQ( done, 1 ) << "an await completed twice";
    EXPECT_EQ( polls, 3 ) << "a settled await was polled again";
}

TEST_F( AsyncAssetLoad, ACancelledAwaitFiresItsCancelAndNeverPollsAgain )
{
    int  polls   = 0;
    int  done    = 0;
    int  cancels = 0;
    auto awaited = AsyncAssetLoader::Get().Await(
         Desert::Assets::AssetHandle{ 43 },
         [&polls]
         {
             ++polls;
             return false;
         },
         [&done] { ++done; }, [&cancels] { ++cancels; } );
    awaited.Cancel();
    AsyncAssetLoader::Get().Pump();
    AsyncAssetLoader::Get().Pump();
    EXPECT_EQ( cancels, 1 );
    EXPECT_EQ( done, 0 );
    EXPECT_EQ( polls, 0 );
    EXPECT_EQ( AsyncAssetLoader::Get().Outstanding(), 0u );
}

TEST_F( AsyncAssetLoad, AnAwaitWithANullDelegateIsRefused )
{
    auto awaited =
         AsyncAssetLoader::Get().Await( Desert::Assets::AssetHandle{ 44 }, [] { return true; }, [] {}, nullptr );
    EXPECT_FALSE( awaited.IsValid() );
    EXPECT_EQ( AsyncAssetLoader::Get().Outstanding(), 0u );
}

// ── THE LOADING SCREEN'S COUNT IS THE LOADER'S (LOAD-SHOW) ──────────────────────────────────────

TEST_F( AsyncAssetLoad, TheLoadingCountClimbsToItsTotalAndEqualsTheReadsThatRan )
{
    // Reads that returned before the load began are in neither number.
    auto earlier = std::make_shared<ProbeAsset>( "earlier.probe" );
    auto first =
         AsyncAssetLoader::Get().Request( earlier, []( const auto&, LoadOutcome, const std::string& ) {}, [] {} );
    ASSERT_TRUE( PumpUntilQuiet() );
    const uint64_t before = AsyncAssetLoader::Get().Progress().Finished;
    EXPECT_EQ( before, 1u );

    constexpr int                            kAssets = 6;
    std::vector<std::shared_ptr<ProbeAsset>> assets;
    std::vector<LoadRequest>                 requests;
    for ( int i = 0; i < kAssets; ++i )
    {
        assets.push_back( std::make_shared<ProbeAsset>( std::format( "probe_{}.probe", i ) ) );
        if ( i == 0 )
            assets.back()->HoldInsideRead.store( true );
        requests.push_back( AsyncAssetLoader::Get().Request(
             assets.back(), []( const auto&, LoadOutcome, const std::string& ) {}, [] {} ) );
    }

    // One read is held inside the worker: the count cannot have reached its total, and the line names a read.
    WaitUntilInsideRead( *assets[0] );
    auto held = Desert::Assets::ContentProgressSince( AsyncAssetLoader::Get().Progress(), before, {} );
    EXPECT_EQ( held.Total, static_cast<size_t>( kAssets ) );
    EXPECT_LT( held.Done, held.Total ) << "the count reached its total while a read was still inside a worker";
    EXPECT_FALSE( held.Item.empty() ) << "a read is running and the loading line names nothing";

    assets[0]->HoldInsideRead.store( false );
    size_t     shown    = held.Done;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds( 5 );
    while ( AsyncAssetLoader::Get().Outstanding() > 0 && std::chrono::steady_clock::now() < deadline )
    {
        AsyncAssetLoader::Get().Pump();
        const auto line = Desert::Assets::ContentProgressSince( AsyncAssetLoader::Get().Progress(), before, {} );
        EXPECT_GE( line.Done, shown ) << "the loading count went backwards";
        EXPECT_LE( line.Done, line.Total );
        shown = line.Done;
        std::this_thread::yield();
    }
    ASSERT_EQ( AsyncAssetLoader::Get().Outstanding(), 0u );

    const auto done  = Desert::Assets::ContentProgressSince( AsyncAssetLoader::Get().Progress(), before, {} );
    int        reads = 0;
    for ( const auto& asset : assets )
        reads += asset->Reads.load();
    EXPECT_EQ( done.Done, done.Total ) << "every read returned and the count stopped short of its total";
    EXPECT_EQ( done.Done, static_cast<size_t>( reads ) )
         << "the loading count is not the number of reads that ran";
    EXPECT_EQ( AsyncAssetLoader::Get().Progress().Finished, AsyncAssetLoader::Get().Progress().Started );
}

// A blocking scene open draws its loading window from the wait's feedback (LOAD-SHOW-c, UE's FScopedSlowTask): the
// feedback is the only voice the window has while the main thread is held, so it hears every read that lands,
// exactly once, and its last word is the total — reads that landed before it was installed are not its own.
TEST_F( AsyncAssetLoad, AWaitReportsEveryReadThatLandsExactlyOnceAndEndsAtTheTotal )
{
    auto earlier = std::make_shared<ProbeAsset>( "earlier.probe" );
    auto first =
         AsyncAssetLoader::Get().Request( earlier, []( const auto&, LoadOutcome, const std::string& ) {}, [] {} );
    ASSERT_TRUE( PumpUntilQuiet() );
    const uint64_t before = AsyncAssetLoader::Get().Progress().Finished;

    constexpr int         kAssets = 6;
    std::vector<uint64_t> heard;
    {
        const ScopedWaitFeedback                 feedback( [&heard]( const LoadProgress& now )
                                           { heard.push_back( now.Finished ); } );
        std::vector<std::shared_ptr<ProbeAsset>> assets;
        std::vector<LoadRequest>                 requests;
        for ( int i = 0; i < kAssets; ++i )
        {
            assets.push_back( std::make_shared<ProbeAsset>( std::format( "waited_{}.probe", i ) ) );
            requests.push_back( AsyncAssetLoader::Get().Request(
                 assets.back(), []( const auto&, LoadOutcome, const std::string& ) {}, [] {} ) );
        }
        for ( const auto& asset : assets )
            EXPECT_TRUE( AsyncAssetLoader::Get().AwaitOne( asset->GetMetadata().Handle ) );
    }

    ASSERT_EQ( heard.size(), static_cast<size_t>( kAssets ) )
         << "the wait's feedback did not hear each read that landed exactly once";
    for ( size_t i = 0; i < heard.size(); ++i )
        EXPECT_EQ( heard[i], before + i + 1 ) << "call " << i << " skipped or repeated a read";
    EXPECT_EQ( heard.back() - before, static_cast<uint64_t>( kAssets ) ) << "the last call is not the total";

    // Out of the scope nothing hears a wait: the previous (empty) feedback is back.
    auto later = std::make_shared<ProbeAsset>( "later.probe" );
    auto last =
         AsyncAssetLoader::Get().Request( later, []( const auto&, LoadOutcome, const std::string& ) {}, [] {} );
    EXPECT_TRUE( AsyncAssetLoader::Get().AwaitOne( later->GetMetadata().Handle ) );
    EXPECT_EQ( heard.size(), static_cast<size_t>( kAssets ) ) << "a feedback outlived its scope";
}

TEST_F( AsyncAssetLoad, TheLoadingLineNamesTheWorkLeftOnceTheReadsAreDoneAndIsEmptyAtZero )
{
    const auto none = Desert::Assets::ContentProgressSince( AsyncAssetLoader::Get().Progress(), 0, {} );
    EXPECT_EQ( none.Done, 0u );
    EXPECT_EQ( none.Total, 0u );
    EXPECT_TRUE( none.Item.empty() ) << "nothing was read and the loading line names something";

    Desert::Assets::ContentWork engine;
    engine.EnginePipelines = 3;
    const auto pipelines   = Desert::Assets::ContentProgressSince( AsyncAssetLoader::Get().Progress(), 0, engine );
    EXPECT_NE( pipelines.Item.find( '3' ), std::string::npos ) << pipelines.Item;

    // LOAD-POPIN D6/D7: the parts the reveal now waits for are named too, not a frozen last file.
    Desert::Assets::ContentWork textures;
    textures.TextureMoves = 48;
    const auto mips       = Desert::Assets::ContentProgressSince( AsyncAssetLoader::Get().Progress(), 0, textures );
    EXPECT_NE( mips.Item.find( "48" ), std::string::npos ) << mips.Item;

    Desert::Assets::ContentWork materials;
    materials.MaterialPipelines = 12;
    const auto shaders = Desert::Assets::ContentProgressSince( AsyncAssetLoader::Get().Progress(), 0, materials );
    EXPECT_NE( shaders.Item.find( "12" ), std::string::npos ) << shaders.Item;
}

namespace
{
    // The host steps this suite's process takes before gtest starts (TestSupport/runner.hpp).
    const Desert::TestSupport::SuiteHost kHostSteps{ { .EngineDir = true, .Project = true } };
} // namespace

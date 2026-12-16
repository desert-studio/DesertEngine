#pragma once

#include <Engine/Assets/Shader/ShaderAsset.hpp>
#include <Engine/Core/ShaderCompiler/ShaderMapBuild.hpp>
#include <Engine/Graphic/Shader.hpp>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Desert::Runtime
{
    /**
     * THE CPU HALF OF ONE SHADER FILE'S REGISTRATION, built before Register and on any thread (RUNTIME-BOOT-SHOW
     * D7). Register used to build it itself - reading every map back out of the shader map cache on the main
     * thread (4 765 ms / 2 512 calls at the Runtime's start, after the workers had just built the same maps). Now
     * the caller builds it (ShaderBoot on the job system for the whole registry, BuildShaderFile for one file) and
     * Register only creates the device objects from it and publishes them.
     */
    struct ShaderFileBuild
    {
        /// The default program's map, or why it did not build. Unset for a file that is source rather than a
        /// program (a Volume medium, a DeformStamp, a Particle fragment: ShaderService::IsProgramSource false).
        std::optional<Core::ShaderMapOutcome> Program;
        /// Every named pass that is a program of its own (ShaderService::PassRequestsOf), by pass name.
        std::vector<std::pair<std::string, Core::ShaderMapOutcome>> Passes;
    };

    /**
     * ONE SHADER FILE MADE READY TO PUBLISH (LOADING-SCREEN D6): what ShaderService::Prepare builds on any thread
     * from the file's ShaderFileBuild - the device objects of every program of the file (modules, reflection, set
     * layouts), or the text of a file that is source rather than a program - and ShaderService::Adopt publishes on
     * the owning thread with no device call. The registry-wide start prepares on the job system and adopts by
     * deadline (Assets::ShaderBoot); Register is the two in a row.
     */
    struct PreparedShader
    {
        enum class Kind : std::uint8_t
        {
            Program,          ///< Program and Passes are set
            ParticleFragment, ///< registered by name, never built (VFX-04)
            Stamp,            ///< Source is the DeformStamp body
            Medium            ///< Source is the Volume medium body, Properties its schema
        };
        std::shared_ptr<Assets::ShaderAsset> Asset;
        Assets::AssetHandle                  Handle;
        std::filesystem::path                File;
        std::string                          Stem; ///< the program name the file claims
        Kind                                 Role = Kind::Program;
        std::shared_ptr<Graphic::Shader>     Program;
        /// Every "<Shader>/<Pass>" name of the file with its program (the default pass names Program itself).
        std::vector<std::pair<std::string, std::shared_ptr<Graphic::Shader>>> Passes;
        std::string                                                    Source;
        std::shared_ptr<const std::vector<Core::Formats::ShaderParam>> Properties;
        /// Prepared before the device existed: Program is set, no pass is, and Adopt answers that error after it
        /// published the name.
        bool DeviceMissing = false;
    };

    /**
     * THREADS (CPU-IMAGE-RACE-2; UE: FShaderCompilingManager's maps under one FCriticalSection). The service is
     * asked from the game thread (registration, hot reload, MaterialService under its own lock, the VFX presets),
     * from MeshECSSystem's worker (through MaterialService) and from every render worker that records a view
     * (GetByName, AcquireVariant: MeshRenderer, SSR, TAA, the surface cache, the screen probes). One shared_mutex
     * guards every map below: a lookup takes it shared, a write exclusive. No compile, no GPU object's
     * destruction and no log line runs under it - the programs are built before the lock, the ones a write
     * replaces are released after it, and a variant compiles between BeginVariant and FinishVariant unlocked.
     * The lock is a leaf: nothing under it calls another service. (One exception, named: BeginVariant re-reads
     * a shader asset the eviction sweep emptied - a file read under the exclusive lock, rare by construction.)
     */
    class ShaderService
    {
    public:
        // ONE FILE PER PROGRAM NAME, ENGINE FIRST (UE: /Engine is fixed). Programs are found by stem (GetByName,
        // a material's CompileName), so the rule of who holds a stem is ClaimNameLocked's, whatever the order of
        // registration: a file under SHADERDIR_PATH takes its name from a project file (which is evicted and
        // logged), and any other second file of a held stem is refused with an error naming both files. The
        // name is claimed again inside the exclusive hold that writes it.
        // @p built is the file's CPU half (BuildShaderFile, or ShaderBoot's batch of it); Register builds no map
        // and reads none. Register is Adopt( Prepare( ... ) ) on the calling thread - the one implementation.
        Common::BoolResultStr Register( const std::shared_ptr<Assets::ShaderAsset>& shaderAsset,
                                        const ShaderFileBuild&                      built );
        // THE DEVICE HALF, ANY THREAD (as FinishVariant's): the stem's claim asked once (shared lock, a cheap
        // refusal), the file classified (program, particle fragment, stamp, medium) and every program of it created
        // from @p built - modules, reflection, set layouts. Writes nothing of the service. A program file whose
        // @p built carries no program map, or lacks a pass its program declares, is refused by name.
        [[nodiscard]] Common::ResultStr<PreparedShader>
        Prepare( const std::shared_ptr<Assets::ShaderAsset>& shaderAsset, const ShaderFileBuild& built ) const;
        // THE PUBLICATION, the owning thread: the stem claimed again under the exclusive hold (a file adopted since
        // Prepare may hold it now: refused, its programs released unused), the maps written, the programs a write
        // replaces released after the hold. No device call, no compile.
        Common::BoolResultStr Adopt( PreparedShader prepared );

        // THE ONE RULE OF WHICH FILE IS A PROGRAM: false for a Volume medium, a DeformStamp and a Particle
        // fragment, which are source compiled into other programs and get no map of their own. Device-free, any
        // thread.
        [[nodiscard]] static bool IsProgramSource( const std::string& source );
        // The named passes of @p program that are programs of their own (every one but the pass the default
        // program IS), as requests of the same file, given its built map. Device-free, any thread.
        [[nodiscard]] static std::vector<Core::ShaderMapRequest>
        PassRequestsOf( const Core::ShaderMapRequest& program, const Core::ShaderMap& built );
        // The CPU half of ONE file, sequentially, on the calling thread (any thread): the program map and its
        // passes' maps. The registry-wide start builds the same on the job system (Assets::ShaderBoot).
        [[nodiscard]] static ShaderFileBuild BuildShaderFile( const Assets::ShaderAsset& shaderAsset );
        std::shared_ptr<Graphic::Shader> Get( const Assets::AssetHandle& handle ) const;
        std::shared_ptr<Graphic::Shader> GetByName( const std::string& name ) const;
        // The program @p name ("<Stem>" or "<Stem>/<Pass>") only when its stem is held by @p owner, the template
        // a material names; otherwise an error naming the file that holds it. Every path from a material's
        // template to a program asks this (MaterialService's cells validate the template by it before their
        // GetByName), so a material of a refused or evicted file refuses instead of drawing another file's
        // program.
        Common::ResultStr<std::shared_ptr<Graphic::Shader>>
        GetByNameOwnedBy( const std::string& name, const Assets::AssetHandle& owner ) const;
        void                             Clear();

        /**
         * @brief The program @p name compiled under @p variant — a SECOND object for the same file,
         *        differing only in the bytes substituted for one of its includes.
         *
         * THE CALLER OWNS IT, and that is the design and not an accident. A material authoring a cloud
         * medium produces a new variant on every edit of its graph, and each variant owns VkShaderModules
         * and descriptor set layouts; a service-owned cache would grow by one program per edit for the
         * life of the session and never release one. So the service keeps only a WEAK reference: two
         * layers whose medium is the same text share one program, and the last holder dropping it is what
         * frees the modules. Hand it back by simply releasing the shared_ptr.
         *
         * The default variant is refused rather than served: that is what GetByName is for, and answering
         * it here would build a second, unregistered copy of a program that already exists.
         *
         * @return the program, or an ERROR naming why not: the name is unknown, @p variant is default, the
         *         asset behind the name has expired, or the substituted source DID NOT COMPILE OR REFLECT (the
         *         compiler's / SPIRV-Cross's own text). The service does not log the refusal: the caller owns
         *         the consequence (fall back, mark a path refused, fail its own Result) and logs or
         *         propagates the reason with it, so a refusal reads once, in the caller's terms.
         *
         * The last of those was added by О1-G and is the one worth reading twice: a program with no
         * compiled stages used to be returned, on the stated ground that the caller would decide. Neither
         * caller did, and an uncompiled program reaches VulkanPipelineCompute::Invalidate, which indexes
         * element 0 of the stage list a failed compile leaves empty. An answer a caller cannot use is a
         * refusal; returning it as a success is the "empty successful answer" the contract forbids.
         */
        Common::ResultStr<std::shared_ptr<Graphic::Shader>>
        AcquireVariant( const std::string& name, const Graphic::ShaderVariant& variant );

        /**
         * THE SAME QUESTION IN THREE STEPS, for a caller that must not stall a frame on a compile
         * (VFX-PRESETS2-4; UE FShaderCompilingManager: the job compiles, the game thread adopts the result).
         *
         *  1. BeginVariant (any thread): every refusal AcquireVariant gives, then either the program
         *     (Ready: cached and alive) or a ticket (Compile) carrying a COPY of everything the compile reads.
         *  2. Core::BuildShaderMap( ticket.Request ) on any thread: it reads the ticket alone, never this service,
         *     its maps or the asset (ShaderMapBuild.hpp: device-free, safe on a worker).
         *  3. FinishVariant (any thread): the device half, the cache entry and the refusal record,
         *     exactly as AcquireVariant makes them. A ticket the service moved past while it was compiled (a
         *     ForgetRefusalsOf / ForgetRefusalsOfProgram / Clear since BeginVariant: the source may be another)
         *     is not adopted: the answer is BeginVariant's again, i.e. a fresh ticket or the program.
         *
         * AcquireVariant is these three steps, so the two paths cannot disagree. Any thread may take either path:
         * steps 1 and 3 lock the service, step 2 runs with it unlocked.
         */
        struct VariantCompile
        {
            std::string            Key;        ///< "<name>#<hash>", as m_Variants is keyed
            std::string            Name;       ///< the name asked for (a program or "<Shader>/<Pass>")
            std::string            Program;    ///< the registered program the name resolved to
            Assets::AssetHandle    Handle;     ///< that program's asset
            Core::ShaderMapRequest Request;    ///< the compile's whole input, copied
            std::uint64_t          Generation; ///< m_RecompileGeneration when the ticket was written
        };
        struct VariantLookup
        {
            std::shared_ptr<Graphic::Shader> Ready;   ///< set: the program, nothing to compile
            std::optional<VariantCompile>    Compile; ///< set: build Compile->Request, then FinishVariant
        };
        Common::ResultStr<VariantLookup> BeginVariant( const std::string& name, const Graphic::ShaderVariant& variant );
        Common::ResultStr<VariantLookup> FinishVariant( const VariantCompile&                       ticket,
                                                        const Common::ResultStr<Core::ShaderMap>& built );

        /**
         * @brief Whether the caller holding AcquireVariant's refusal of (@p name, @p variant) is the one to
         *        report it: true exactly once per refusal REASON, false for every later frame that is refused
         *        for the same reason. The one mechanism behind "a refused shader is said once, not every
         *        frame" - the callers keep logging in their own terms, they only ask this first.
         *
         * The service remembers the last refusal of each (name, variant) AcquireVariant made. A different
         * reason (the source was edited and fails elsewhere) is a new refusal and answers true again; a
         * success, a recompile of the shader's file (Recompile: hot reload, the shader graph)
         * and a re-Register of the name forget
         * it, so a fixed shader that is broken again is reported again.
         *
         * Asked about a pair with no standing refusal it answers true: whoever asks has a refusal in hand,
         * and suppressing one the service does not know of would be the silent failure this exists to avoid.
         */
        [[nodiscard]] bool ClaimRefusalReport( const std::string& name, const Graphic::ShaderVariant& variant );

        /// Forget every standing refusal of the variants built from @p handle - the hot-reload poll calls it when
        /// it re-read that file, so the next AcquireVariant compiles the new source and a refusal that remains is
        /// reported again with its new reason (and one that is gone draws, and says nothing).
        void ForgetRefusalsOf( const Assets::AssetHandle& handle );

        /// Every (name, variant) AcquireVariant was asked for with ShippedByCook this session, once each - the census
        /// the package cook (PackageCook CookShaderVariants) checks its cooked set against: a recorded request the
        /// cook does not ship is a permutation a package would refuse by name, so the cook fails on it instead.
        [[nodiscard]] std::vector<Core::CookedProgramVariant> ShippedByCookRequests() const;

        /**
         * @brief The authored body of a Volume `Medium { ... }` shader, by asset handle — the bytes a
         *        cloud material substitutes into the four programs that sample the cloud field.
         *
         * Read from the asset's CURRENT content on every call rather than cached, deliberately: hot
         * reload re-reads the asset in place, and a cached copy here would be the one thing between an
         * edited graph and a changed picture. It is a few kilobytes of text asked for once per frame at
         * most, against a shader compile if it has changed.
         *
         * @return empty when the handle names nothing or names a shader that is not a medium — logged
         *         once per handle, because "the material points at something that is not a medium" is an
         *         authoring mistake and must not read as "no medium was set". Not const: it latches
         *         that warning, and this is asked every frame.
         */
        std::string MediumSourceOf( const Assets::AssetHandle& handle );

        /**
         * @brief The authored `Stamp { ... }` body of the DeformStamp shader named @p name (its file stem), the
         *        bytes the deformation field substitutes for Deformation/DeformStampBody.glslh in DeformStampApply
         *        (Graphic/Deformation/DeformationFieldRenderer). Empty when no such stamp is registered.
         */
        [[nodiscard]] std::string StampSourceOf( const std::string& name ) const;
        /// The source of every registered Volume medium (what MediumSourceOf answers for each), for the package
        /// cook (PackageCook CookShaderVariants: CloudMediumProgramVariants of each).
        [[nodiscard]] std::vector<std::string> MediumSources() const;

        /**
         * @brief The medium's own Properties, in declaration order — the schema its authored values are
         *        resolved against (Engine/Graphic/Clouds/CloudMediumValues.hpp).
         *
         * IT IS SERVED FROM HERE AND NOT FROM A Shader, because a medium HAS no Shader: it declares no
         * stages, so Register deliberately builds no program object for it. The Properties block is
         * therefore the only part of that file anything can ask about, and asking would otherwise mean
         * re-parsing a `.shader` once per frame.
         *
         * ORDER IS LOAD-BEARING and is the file's own: index i of the numeric properties is field i of the
         * medium's std430 block, and the i-th Texture2D is Core::kCloudMediumTextureFirst + i. Sorting or
         * de-duplicating here would silently rebind every slot after the first change.
         *
         * @return nullptr when @p handle is not a registered medium — the same refusal MediumSourceOf
         *         makes, and distinguishable from a medium that exposes nothing, which answers an EMPTY
         *         vector. The caller needs both: one means "the shipped medium", the other means "this
         *         medium, which has no parameters".
         */
        /// CO-OWNED, NOT BORROWED: the cloud renderer asks from a render worker while the hot-reload poll may
        /// replace the entry (RefreshMediumSource) - the schema a reader holds outlives that replacement.
        std::shared_ptr<const std::vector<Core::Formats::ShaderParam>>
        MediumSchemaOf( const Assets::AssetHandle& handle ) const;

        /// Re-read a medium's body after its file changed on disk. Called by the hot-reload poll, which
        /// is the only thing that knows a shader asset was re-read.
        /// @return true when @p content IS a medium, i.e. when the poll has nothing else to do for it.
        bool RefreshMediumSource( const Assets::AssetHandle& handle, const std::string& content );

        /// Recompile every LIVE variant built from @p handle. The hot-reload poll reloads the program it
        /// registered; without this the variants of that same file would keep the code they were built
        /// with, which reads as "editing the shader stopped working once I authored a medium".
        /// @return how many variants were reloaded.
        int ReloadVariantsOf( const Assets::AssetHandle& handle );

        /**
         * @brief THE ONE RECOMPILE of a registered program from its asset's current text: every standing
         *        refusal of its variants is forgotten (ForgetRefusalsOf), the program reloads, and so does
         *        every live variant of the same file (ReloadVariantsOf). The hot-reload poll and every editor
         *        action that recompiles a shader go through here, so a fixed shader draws on the next frame
         *        and a refusal that remains is reported again, once, with its new reason - whoever asked.
         *
         * Waits for the pipeline builds in flight first: a compile on a worker reads the stage infos Reload
         * replaces. The pipelines built from the old code follow on the next hot-reload poll
         * (Graphic::AnyPipelineBehindItsShader), whichever caller recompiled.
         *
         * @return how many variants recompiled with it, or why the program did not: the handle names no
         *         registered program (a medium or particle fragment has none), or the compiler's own text.
         *         The refusals are forgotten either way - the bytes changed, so the old answer is stale.
         */
        Common::ResultStr<int> Recompile( const Assets::AssetHandle& handle );

        /// A counter that moves every time the service forgets refusals because a program's bytes may have
        /// changed (Recompile, a re-Register, Clear). A renderer that stopped drawing a method because one of
        /// its programs did not build (SceneRenderer::RefuseProgramMethods) retries that method once this has
        /// moved past the value it refused under - polled, not subscribed, so no renderer has to outlive or
        /// unregister from the service.
        [[nodiscard]] std::uint64_t RecompileGeneration() const
        {
            return m_RecompileGeneration.load( std::memory_order_acquire );
        }

        /**
         * @brief RecompileGeneration as it stood when @p name's own program last forgot its refusals - moved by
         *        a Recompile or re-Register of THAT program's file (or Clear), and by nothing else, so a holder
         *        of state built by one program (trained weights, a held refusal) keys on it and an unrelated
         *        shader's hot reload leaves it be.
         *
         * @p name is a registered program ("NeuralFusedMlp") or one of its passes ("NeuralRadianceCache/Encode");
         * a pass is its file's program - every pass and every variant of a file recompile together (Recompile).
         * A name not registered (yet) answers the stamp of that name (ForgetRefusalsOfProgram: its Register
         * moves it) or of the last Clear, whichever is later. Values are RecompileGeneration's, so they only grow.
         */
        [[nodiscard]] std::uint64_t ProgramGeneration( const std::string& name ) const;

        // All registered shader program names (for the editor's material shader picker).
        //
        // A NAME IN HERE DOES NOT PROMISE THAT GetByName RESOLVES IT. A Volume medium owns its name —
        // it must, or a later shader could claim the same one and the two would fight over it — but it
        // has no Shader object at all, because it is a program fragment. The picker's own loop already
        // skips a name that does not resolve (a shader may also fail to compile), which is what makes
        // this safe; a new caller has to do the same.
        std::vector<std::string> GetAllNames() const;

    private:
        // The lock-held halves of the public calls of the same name (the caller holds m_Lock as stated).
        std::shared_ptr<Graphic::Shader> GetLocked( const Assets::AssetHandle& handle ) const; // shared or more
        void ForgetRefusalsOfLocked( const Assets::AssetHandle& handle );                     // exclusive
        // The file a registered program name belongs to, for the stem-collision answers (shared or more).
        std::string DescribeOwnerLocked( const Assets::AssetHandle& owner ) const;
        // Register's one rule for a stem (shared or more): null when @p handle may take it (free, or its own),
        // the holder's handle when @p file is an engine file taking it from a project file, an error otherwise.
        Common::ResultStr<Assets::AssetHandle> ClaimNameLocked( const std::string&           stem,
                                                                const Assets::AssetHandle&   handle,
                                                                const std::filesystem::path& file ) const;
        // Removes every entry of the project file @p owner that held @p stem; its programs go to @p released
        // (freed after the hold). Returns that file's description for the log line. Exclusive.
        std::string EvictLocked( const Assets::AssetHandle& owner, const std::string& stem,
                                 std::vector<std::shared_ptr<Graphic::Shader>>& released );
        // The steady frame's answer under the SHARED lock: a live variant or a standing compile refusal, or
        // nullopt when only BeginVariantLocked (exclusive) can answer.
        std::optional<Common::ResultStr<VariantLookup>>
        SettledVariantLocked( const Graphic::ShaderVariant& variant, const std::string& key ) const;
        Common::ResultStr<VariantLookup> BeginVariantLocked( const std::string&           name,
                                                             const Graphic::ShaderVariant& variant,
                                                             const std::string&           key ); // exclusive

        mutable std::shared_mutex m_Lock; // every member below (THREADS above)

        std::unordered_map<Assets::AssetHandle, std::shared_ptr<Graphic::Shader>> m_Shaders;
        std::unordered_map<std::string, Assets::AssetHandle>                      m_NameToHandleMap;
        // The file of every handle holding a name (ClaimNameLocked's engine-root test, DescribeOwnerLocked). The
        // path, not the asset: a medium keeps no asset, and the eviction sweep may unload a program's.
        std::unordered_map<Assets::AssetHandle, std::filesystem::path> m_ProgramFiles;
        // Named passes of multi-pass shaders, keyed "<Shader>/<Pass>". Kept separate from
        // m_Shaders because several programs share one asset handle.
        std::unordered_map<std::string, std::shared_ptr<Graphic::Shader>> m_PassShaders;

        // The assets the registered programs were built from, so a variant can be compiled from the same
        // source later. WEAK because the asset manager owns them; an expired one is a named refusal.
        std::unordered_map<Assets::AssetHandle, std::weak_ptr<Assets::ShaderAsset>> m_ShaderAssets;

        struct VariantEntry
        {
            Assets::AssetHandle            Handle;
            std::weak_ptr<Graphic::Shader> Program;
        };
        // Keyed "<name>#<16 hex digits of the variant hash>". Weak, for the reason in AcquireVariant.
        std::unordered_map<std::string, VariantEntry> m_Variants;

        /// The standing refusal of one (name, variant), keyed as m_Variants is. A COMPILE refusal is also an
        /// answer: the same bytes under the same variant fail the same way, so AcquireVariant returns it without
        /// recompiling (UE: a failed shader map is not recompiled until its source changes) - otherwise every
        /// frame that asks would pay a glslang compile to learn what it was told the frame before. The other
        /// refusals (expired asset, unreadable source, unknown name) are re-asked, they can change by themselves.
        struct Refusal
        {
            Assets::AssetHandle Handle;  ///< null when the name itself was unknown
            std::string         Program; ///< the registered program the name resolved to (or the name)
            std::string         Reason;
            bool                Compile  = false;
            bool                Reported = false; ///< ClaimRefusalReport answered true for this Reason
        };
        std::unordered_map<std::string, Refusal> m_Refusals;
        /// RecompileGeneration: bumped by ForgetRefusalsOf, ForgetRefusalsOfProgram and Clear.
        /// Atomic: RecompileGeneration is read unlocked, every frame; it is written under the exclusive lock.
        std::atomic<std::uint64_t> m_RecompileGeneration{ 0 };
        /// ProgramGeneration: the RecompileGeneration each file's ForgetRefusalsOf, each program name's
        /// ForgetRefusalsOfProgram and the last Clear stamped.
        std::unordered_map<Assets::AssetHandle, std::uint64_t> m_FileGenerations;
        std::unordered_map<std::string, std::uint64_t>         m_ProgramNameGenerations;
        std::uint64_t                                          m_ClearGeneration = 0;
        /// Record (or keep) the refusal of @p key and return it as AcquireVariant's error. Exclusive lock held.
        Common::ResultStr<std::shared_ptr<Graphic::Shader>> Refuse( const std::string& key, Refusal refusal );
        /// Forget the refusals of names that resolve to @p program (Register of that name). Exclusive lock held.
        void ForgetRefusalsOfProgram( const std::string& program );
        // The ShippedByCook census (ShippedByCookRequests), keyed as m_Variants is. Never pruned: a request is a
        // fact about what the runtime selects, not about what is live.
        std::unordered_map<std::string, Core::CookedProgramVariant> m_ShippedByCookRequests;

        // EVERY REGISTERED Volume MEDIUM, held as TEXT AND SCHEMA rather than as the asset it came from.
        // A medium's source is needed continuously — the cloud renderer asks for it every frame — and the
        // asset eviction sweep unloads a shader asset nothing holds strongly, which emptied it three
        // seconds into a scene the first time this was written the other way. A few kilobytes per medium
        // is the whole cost, and it makes the answer independent of when the sweep last ran.
        //
        // THE SCHEMA IS KEPT BESIDE THE BODY AND NOT DERIVED FROM IT ON DEMAND, for the same reason and one
        // more: the two come out of ONE parse of one file, so they cannot describe different revisions of
        // it. Re-parsing for the schema every frame would also be the third instance of the crash the body
        // is cached to avoid.
        struct MediumEntry
        {
            std::string                             Source;
            // Shared and immutable: MediumSchemaOf hands it out, a refresh publishes a new one.
            std::shared_ptr<const std::vector<Core::Formats::ShaderParam>> Properties;
        };
        std::unordered_map<Assets::AssetHandle, MediumEntry> m_Media;

        /// The authored body of every registered DeformStamp fragment, by stamp NAME (the file's stem): copied at
        /// registration for the reason the medium's text is (the eviction sweep).
        std::unordered_map<std::string, std::string> m_Stamps;

        /// Handles already reported as naming something that is not a medium, so the refusal is said once
        /// per handle rather than once per frame.
        std::unordered_set<uint64_t> m_WarnedNotAMedium;
    };
} // namespace Desert::Runtime
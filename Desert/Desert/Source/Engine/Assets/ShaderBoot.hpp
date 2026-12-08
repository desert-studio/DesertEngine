#pragma once

// THE SHADER BOOT AS A SLICED STEP (RUNTIME-BOOT-SHOW D7, LOADING-SCREEN D6). The shader maps are built on workers
// and kept; the device half of every file (modules, reflection, set layouts: ShaderService::Prepare) runs on workers
// too, and the main thread only adopts the prepared files (ShaderService::Adopt: claim the name, insert) until the
// deadline. CompileShaders stays for the editor and tools and is
// `ShaderBoot boot(...); while (Advance(far future) == More) {}` - one implementation.

#include <Common/Core/ResultStr.hpp>
#include <Engine/Core/BootSequence.hpp>

#include <chrono>
#include <memory>
#include <string>
#include <vector>

namespace Desert::Core
{
    class StartupProgress;
}

namespace Desert::Assets
{
    class AssetManager;

    class ShaderBoot
    {
    public:
        /// @p progress non-owning, may be null. Reports the phases shaders.load / shaders.maps / shaders.passes /
        /// shaders.register with item counts (the WorkSink BeginStep / Expect / FinishItem).
        /// @p firstPrograms the program names (file stems) the host presents with: their device half is prepared
        /// and adopted before every other file's, so the host can show its screen while the rest still builds.
        ShaderBoot( std::shared_ptr<AssetManager> assets, Core::StartupProgress* progress,
                    std::vector<std::string> firstPrograms = {} );
        ~ShaderBoot();

        ShaderBoot( const ShaderBoot& )            = delete;
        ShaderBoot& operator=( const ShaderBoot& ) = delete;

        /// The first call starts the map build on the JobSystem and returns More; later calls return More while
        /// workers run, then adopt the files the workers prepared (ShaderService::Adopt) until @p deadline or the
        /// next file still in a worker, then Done. A program that did not build is registered and said by name.
        [[nodiscard]] Common::ResultStr<Core::StepState> Advance( std::chrono::steady_clock::time_point deadline );

    private:
        struct Impl;
        std::unique_ptr<Impl> m_Impl;
    };
} // namespace Desert::Assets

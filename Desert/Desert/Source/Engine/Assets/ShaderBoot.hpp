#pragma once

// RUNTIME-BOOT-SHOW contract. Committed before any package starts; edited by none.
//
// THE SHADER BOOT AS A SLICED STEP. Assets::CompileShaders (BootContent.cpp) ran 13 575 ms in one call on the main
// thread (runtime-1207.log:67): the shader maps were built on workers in 990 ms, then Register read every map AGAIN
// on the main thread (4 765 ms, 2 512 calls) and reflected every module there (5 049 ms, 3 526 calls).
// ShaderBoot keeps the worker-built maps and the worker-side reflection and hands them to Register, which then only
// publishes; Advance publishes programs until the deadline. CompileShaders stays for the editor and tools and is
// `ShaderBoot boot(...); while (Advance(far future) == More) {}` - one implementation.

#include <Common/Core/ResultStr.hpp>
#include <Engine/Core/BootSequence.hpp>

#include <chrono>
#include <memory>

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
        ShaderBoot( std::shared_ptr<AssetManager> assets, Core::StartupProgress* progress );
        ~ShaderBoot();

        ShaderBoot( const ShaderBoot& )            = delete;
        ShaderBoot& operator=( const ShaderBoot& ) = delete;

        /// The first call starts the map build and the reflection on the JobSystem and returns More; later calls
        /// return More while workers run, then publish programs (ShaderService::Register of the built map) until
        /// @p deadline, then Done. An error of any program ends the boot as CompileShaders' did.
        [[nodiscard]] Common::ResultStr<Core::StepState> Advance( std::chrono::steady_clock::time_point deadline );

    private:
        struct Impl;
        std::unique_ptr<Impl> m_Impl;
    };
} // namespace Desert::Assets

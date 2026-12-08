#pragma once

#include <Common/Core/ResultStr.hpp>

#include <memory>
#include <mutex>
#include <string>

namespace Desert::Graphic
{
    class ComputePipeline;

    // One compute program's pipeline, made on the first record and kept for the owner's life (a function-local
    // static would outlive the device). The view's compute nodes (SpatialUpscale, Sharpen, SunVisibilityResolve)
    // each hold one per program; one definition, because two copies in one MSVC unity translation unit are a
    // redefinition.
    class LazyComputePipeline
    {
    public:
        // @p shaderName is the program's registered name; @p shaderFile is the file it is expected in, what the
        // error of an unregistered program names.
        LazyComputePipeline( std::string shaderName, std::string shaderFile );

        // The pipeline, made now if it is not yet. Safe from the graph's record threads. An error names the
        // program and why it did not load.
        [[nodiscard]] Common::ResultStr<std::shared_ptr<ComputePipeline>> Get();

    private:
        const std::string                m_ShaderName;
        const std::string                m_ShaderFile;
        std::mutex                       m_Mutex;
        std::shared_ptr<ComputePipeline> m_Pipeline;
    };
} // namespace Desert::Graphic

#include "LazyComputePipeline.hpp"

#include <Engine/Graphic/Pipeline.hpp>
#include <Engine/Runtime/ResourceRegistry.hpp>
#include <Engine/Runtime/Services/Shader/ShaderService.hpp>

#include <format>
#include <utility>

namespace Desert::Graphic
{
    LazyComputePipeline::LazyComputePipeline( std::string shaderName, std::string shaderFile )
         : m_ShaderName( std::move( shaderName ) ), m_ShaderFile( std::move( shaderFile ) )
    {
    }

    Common::ResultStr<std::shared_ptr<ComputePipeline>> LazyComputePipeline::Get()
    {
        using Value = std::shared_ptr<ComputePipeline>;
        const std::lock_guard lock( m_Mutex );
        if ( m_Pipeline )
            return Common::MakeSuccess( m_Pipeline );
        Runtime::ShaderService*       service = Runtime::ResourceRegistry::GetShaderService();
        const std::shared_ptr<Shader> shader  = service ? service->GetByName( m_ShaderName ) : nullptr;
        if ( !shader )
            return Common::MakeError<Value>(
                 std::format( "the shader '{}' is not registered - expected {}", m_ShaderName, m_ShaderFile ) );
        const auto built = ComputePipeline::Create( { .Shader = shader, .DebugName = m_ShaderName } );
        if ( !built )
            return Common::MakeError<Value>( std::format( "{}: {}", m_ShaderName, built.GetError() ) );
        m_Pipeline = built.GetValue();
        return Common::MakeSuccess( m_Pipeline );
    }
} // namespace Desert::Graphic

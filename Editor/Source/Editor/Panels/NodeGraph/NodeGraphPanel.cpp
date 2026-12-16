#include "NodeGraphPanel.hpp"

#include <Editor/Core/SubjectOpenRequest.hpp>
#include <Editor/Panels/NodeGraph/ShaderGraphDocumentOpen.hpp>
#include <Editor/Panels/MaterialEditor/MaterialShaderRebuild.hpp>

#include <Engine/Assets/AssetManager.hpp>
#include <Engine/Assets/MaterialFormat.hpp>
#include <Engine/Assets/ShaderGraphAsset.hpp>
#include <Engine/Assets/Mesh/SurfaceMaterialAsset.hpp>
#include <Engine/Assets/Shader/ShaderAsset.hpp>
#include <Engine/Assets/TextAssetHeaderIdentity.hpp>
#include <Engine/Runtime/ResourceRegistry.hpp>

#include <Common/Core/Constants.hpp>
#include <Common/Core/Logger.hpp>
#include <Common/Utilities/FileSystem.hpp>

#include <imgui-node-editor/imgui_node_editor.h>


#include <algorithm>
#include <cstring>
#include <filesystem>
#include <format>
#include <Engine/Runtime/Services/Material/MaterialService.hpp>
#include <Engine/Runtime/Services/Shader/ShaderService.hpp>

namespace ed = ax::NodeEditor;

namespace Desert::Editor
{
    // Inside Desert::* the unqualified name ImGui resolves to the engine's Desert::ImGui wrapper —
    // alias the real Dear ImGui back in (same trick the other panels use).
    namespace ImGui = ::ImGui;

    namespace
    {
        namespace SG = ShaderGraph;

        // One colour per pin type, kept as a TABLE — the four rows are meant to be read side by side, and
        // clang-format 18 splits each of them into two lines the moment one is touched. Fenced for the
        // same reason the node catalogue in ShaderGraph.cpp is.
        // clang-format off
        ImU32 PinColor( int type )
        {
            switch ( static_cast<SG::ValueType>( type ) )
            {
                case SG::ValueType::Float: return IM_COL32( 145, 210, 130, 255 );
                case SG::ValueType::Vec2:  return IM_COL32( 240, 200, 90, 255 );
                case SG::ValueType::Color: return IM_COL32( 235, 120, 120, 255 );
                // Distinct from Color on purpose: a vec3 and a vec4 do not link to each other, so two pins
                // an artist cannot join must not be the same colour on the canvas.
                case SG::ValueType::Vec3:  return IM_COL32( 150, 170, 240, 255 );
            }
            return IM_COL32_WHITE;
        }
        // clang-format on

        // THE CENSUS ROW, not a second spelling. This used to be `ASSETS_PATH / "ShaderGraphs"` written
        // here, which is a content directory the scan, the packager and the path census all knew nothing
        // about — the exact shape Constants::ContentDir exists to end.
        const std::filesystem::path& GraphsDirectory()
        {
            return Common::Constants::Path::SHADER_GRAPH_PATH;
        }

        std::filesystem::path CompiledShaderPath( const std::string& name )
        {
            return Common::Constants::Path::SHADERDIR_PATH / "Programs" / "Graph" / ( name + ".shader" );
        }

        // The scratch material a graph's shader is previewed on. One per graph, next to the graph itself,
        // so it is an ordinary project asset the artist can also drop onto a mesh.
        std::filesystem::path PreviewMaterialPath( const std::string& name )
        {
            return Common::Constants::Path::MATERIAL_PATH / ( name + "_Preview.demat" );
        }

        // Fills @p doc with a minimal, compiles-as-is starter graph for the domain: Surface gets
        // BaseColor -> Surface Output; PostProcess gets Scene Color -> Post Process Output (a
        // passthrough). Shared by the "New" button and the File Explorer's create action.
        void PopulateStarter( SG::Document& doc, SG::Domain domain )
        {
            if ( domain == SG::Domain::SurfaceLayer )
            {
                // THE INPUT AND AN OUTPUT WITH NOTHING WIRED: an unwired Weight lays nothing, so a new layer
                // named by a world changes no pixel until the artist wires where it lies.
                auto input  = SG::MakeNode( doc, "SurfaceLayerInput" );
                input.X     = 0.0f;
                input.Y     = 60.0f;
                auto output = SG::MakeNode( doc, "SurfaceLayerOutput" );
                output.X    = 360.0f;
                output.Y    = 60.0f;
                doc.Nodes.push_back( std::move( input ) );
                doc.Nodes.push_back( std::move( output ) );
                return;
            }
            if ( domain == SG::Domain::Volume )
            {
                // A CLOUD SAMPLE AND AN OUTPUT WITH NOTHING WIRED — which compiles to the SHIPPED medium
                // exactly, because every unconnected pin emits the engine's own default. So a brand new
                // Volume graph, assigned to a layer, changes not one pixel of the sky; the artist then
                // wires what they want to change. A starter that emitted a plausible-looking formula
                // would put a different sky on screen the moment the material was assigned and leave
                // them guessing which half of it was theirs.
                auto sample = SG::MakeNode( doc, "CloudSample" );
                sample.X    = 0.0f;
                sample.Y    = 60.0f;

                auto output = SG::MakeNode( doc, "VolumeOutput" );
                output.X    = 360.0f;
                output.Y    = 60.0f;

                doc.Nodes.push_back( std::move( sample ) );
                doc.Nodes.push_back( std::move( output ) );
                return;
            }

            if ( domain == SG::Domain::PostProcess )
            {
                auto scene = SG::MakeNode( doc, "SceneColor" );
                scene.X    = 0.0f;
                scene.Y    = 60.0f;

                auto output = SG::MakeNode( doc, "PostProcessOutput" );
                output.X    = 320.0f;
                output.Y    = 60.0f;

                doc.Links.push_back( { doc.NextId++, scene.Outputs[0].Id, output.Inputs[0].Id } );
                doc.Nodes.push_back( std::move( scene ) );
                doc.Nodes.push_back( std::move( output ) );
                return;
            }

            auto param      = SG::MakeNode( doc, "ColorParam" );
            param.ParamName = "BaseColor";
            param.Value     = { 0.8f, 0.4f, 0.1f, 1.0f };
            param.X         = 0.0f;
            param.Y         = 60.0f;

            auto output = SG::MakeNode( doc, "SurfaceOutput" );
            output.X    = 320.0f;
            output.Y    = 40.0f;

            doc.Links.push_back( { doc.NextId++, param.Outputs[0].Id, output.Inputs[0].Id } );
            doc.Nodes.push_back( std::move( param ) );
            doc.Nodes.push_back( std::move( output ) );
        }
    } // namespace

    NodeGraphPanel::NodeGraphPanel( const Assets::AssetHandle& graph, const std::string& displayName,
                                    const std::shared_ptr<Assets::AssetManager>& assetManager )
         : ISubjectDocument( displayName,
                             AssetSubject( graph, static_cast<uint32_t>( Assets::AssetTypeID::ShaderGraph ) ) ),
           m_AssetManager( assetManager )
    {
        ed::Config config;
        config.SettingsFile = nullptr; // node positions live in the .dgraph, not a stray json
        m_Context           = ed::CreateEditor( &config );

        // THE DOCUMENT READS ITS SUBJECT ONCE, HERE. The asset has already parsed the file (the path
        // opener refuses to queue a subject whose asset would not load), so this cannot be the place a
        // malformed graph is discovered — which is why there is no error branch: an unresolvable subject
        // never becomes a window.
        if ( const auto asset = ResolveAsset() )
        {
            m_Path = asset->GetMetadata().Filepath;
            m_Doc  = asset->GetData();

            // The asset is the bytes; its pins are rebuilt against the editor's node catalogue on every
            // open, as UE reconstructs a graph's nodes on load. Nothing is written back.
            SG::ReconstructNodes( m_Doc );
        }

        // A graph that was just opened has not been EDITED, so it must not look dirty to the auto-compile.
        // Seeding the fingerprint here is what makes the debounce fire on a change rather than on merely
        // opening the window — which cost a ~370 ms rebuild for nothing, and was visible as a
        // GraphShader.shader written the moment the window appeared.
        m_LastFingerprint = StructuralFingerprint( m_Doc );
        m_DirtySince      = {};
    }

    NodeGraphPanel::~NodeGraphPanel()
    {
        if ( m_Context )
            ed::DestroyEditor( m_Context );
    }

    Assets::Asset<Assets::ShaderGraphAsset> NodeGraphPanel::ResolveAsset() const
    {
        if ( !m_AssetManager )
            return nullptr;
        return m_AssetManager->FindByHandle<Assets::ShaderGraphAsset>( Assets::AssetHandle( Subject().Owner ) );
    }

    bool NodeGraphPanel::IsSubjectAlive() const
    {
        // THE METADATA, not the loaded asset. A graph whose record the manager still holds is a graph this
        // window is still about, even if an eviction sweep has since unloaded its payload — the document
        // holds its own copy of the document and saves through the path, so an unloaded asset costs
        // nothing. What closes the window is the record going away.
        return m_AssetManager &&
               m_AssetManager->FindMetadataByHandle( Assets::AssetHandle( Subject().Owner ) ) != nullptr;
    }

    void NodeGraphPanel::ChangeDomain( SG::Domain domain )
    {
        if ( m_Doc.DomainEnum() == domain )
            return;
        m_Doc.Domain = static_cast<int>( domain );

        auto ownsPin = []( const SG::Node& n, uint64_t pin )
        {
            for ( const auto& p : n.Inputs )
                if ( p.Id == pin )
                    return true;
            for ( const auto& p : n.Outputs )
                if ( p.Id == pin )
                    return true;
            return false;
        };

        // Drop nodes that don't belong to the new domain (the old output, Scene Color, Tile UV, ...)
        // and any links touching their pins; the shared core (math / Time / params) stays.
        std::erase_if( m_Doc.Nodes,
                       [&]( const SG::Node& n )
                       {
                           const SG::NodeSpec* spec = SG::FindSpec( n.Kind );
                           const bool          drop = spec && !SG::SpecInDomain( *spec, domain );
                           if ( drop )
                               std::erase_if( m_Doc.Links, [&]( const SG::Link& l )
                                              { return ownsPin( n, l.From ) || ownsPin( n, l.To ); } );
                           return drop;
                       } );

        // Guarantee the graph still terminates in the new domain.
        const char* outKind = SG::OutputKind( domain );
        const bool  hasOut  = std::any_of( m_Doc.Nodes.begin(), m_Doc.Nodes.end(),
                                           [&]( const SG::Node& n ) { return n.Kind == outKind; } );
        if ( !hasOut )
        {
            auto output = SG::MakeNode( m_Doc, outKind );
            output.X    = 320.0f;
            output.Y    = 60.0f;
            m_Doc.Nodes.push_back( std::move( output ) );
        }

        // Changing domain prunes and adds nodes, so what is on screen is a different graph: frame it.
        // Positions need no whole-document reset any more — a node that survived the prune keeps the one
        // the canvas has, and a node that was just added is fresh to the ledger and gets its own.
        m_FrameAll.Request();
        m_Status.clear();
    }

    const SG::Pin* NodeGraphPanel::FindPin( uint64_t id ) const
    {
        for ( const auto& node : m_Doc.Nodes )
        {
            for ( const auto& pin : node.Inputs )
                if ( pin.Id == id )
                    return &pin;
            for ( const auto& pin : node.Outputs )
                if ( pin.Id == id )
                    return &pin;
        }
        return nullptr;
    }

    bool NodeGraphPanel::IsInputPin( uint64_t id ) const
    {
        for ( const auto& node : m_Doc.Nodes )
            for ( const auto& pin : node.Inputs )
                if ( pin.Id == id )
                    return true;
        return false;
    }

    void NodeGraphPanel::SaveGraph()
    {
        // NO POSITION PULL HERE ANY MORE. `DrawCanvas` reads every node's position back into the document
        // on the frame it draws it (Graph::PullNodePosition), which is the SAME rule the anim graph runs,
        // so Save writes what is on screen without a second way of finding out what that is.

        // THE SUBJECT'S OWN FILE. The path used to be composed from `m_Doc.Name`, so renaming a graph in
        // the field above silently wrote a DIFFERENT file and left this window claiming to be the first
        // one. A document saves where it was opened; `Name` is the compiled shader's name and nothing
        // else.
        if ( const auto written = Assets::ShaderGraphAsset::Save( m_Path, m_Doc ); !written )
        {
            m_Status        = "NOT saved: " + written.GetError();
            m_StatusIsError = true;
            return;
        }

        // The asset holds the parsed file; leaving it on the previous contents would make the NEXT window
        // opened on this graph show what was on disk before this Save.
        if ( const auto asset = ResolveAsset() )
        {
            if ( const auto reloaded = asset->Load(); !reloaded )
            {
                m_Status        = "saved, but the asset would not re-read it: " + reloaded.GetError();
                m_StatusIsError = true;
                return;
            }
        }

        m_Status        = "Saved " + m_Path.filename().string();
        m_StatusIsError = false;
    }

    std::string NodeGraphPanel::CreateNewGraphFile( const std::string& directory, SG::Domain domain )
    {
        // Unique name: NewShaderGraph, NewShaderGraph1, ... (also used as the shader name, so it
        // must stay a valid identifier).
        std::string           name = "NewShaderGraph";
        std::filesystem::path path;
        for ( int i = 0; i < 256; ++i )
        {
            const std::string candidate = i == 0 ? name : std::format( "{}{}", name, i );
            path = std::filesystem::path( directory ) / ( candidate + std::string( SG::kExtension ) );
            if ( !std::filesystem::exists( path ) )
            {
                name = candidate;
                break;
            }
        }

        SG::Document doc;
        doc.Name   = name;
        doc.Domain = static_cast<int>( domain );
        PopulateStarter( doc, domain );

        // The returned path IS the proof the file exists — the caller opens it. An unwritten graph came
        // back as a path all the same, and the panel then opened nothing and said nothing.
        if ( const auto written = Assets::ShaderGraphAsset::Save( path, doc ); !written )
        {
            LOG_ERROR( "[ShaderGraph] '{}' was not created: {}", path.string(), written.GetError() );
            return {};
        }
        return path.string();
    }

    std::vector<ISubjectDocument::DocumentAction> NodeGraphPanel::Actions()
    {
        // The SAME functions the toolbar buttons call. A second code path here would be a second
        // behaviour to keep in step, and the whole point of these entries is that what a client drives is
        // what a person presses.
        return {
             { "Save", [this] { SaveGraph(); } },
             { "Compile", [this] { Compile(); } },
             { "Frame All", [this] { Graph::FrameAll( m_Context ); } },
             { "Frame Selection", [this] { Graph::FrameSelection( m_Context ); } },
        };
    }

    void NodeGraphPanel::OnPreUpdate()
    {
        AutoCompileIfSettled();
    }

    uint64_t NodeGraphPanel::StructuralFingerprint( const ShaderGraph::Document& doc )
    {
        uint64_t   h   = 1469598103934665603ull; // FNV-1a
        const auto mix = [&h]( uint64_t v )
        {
            h ^= v;
            h *= 1099511628211ull;
        };
        const auto mixStr = [&mix]( const std::string& s )
        {
            for ( const char c : s )
                mix( static_cast<uint64_t>( static_cast<unsigned char>( c ) ) );
        };

        mixStr( doc.Name );
        mix( static_cast<uint64_t>( doc.DomainEnum() ) );
        for ( const auto& n : doc.Nodes )
        {
            mix( n.Id );
            mixStr( n.Kind );
            mixStr( n.ParamName );
            for ( const float v : n.Value )
                mix( static_cast<uint64_t>( static_cast<int64_t>( v * 100000.0f ) ) );
            // n.X / n.Y deliberately absent — see the note above.
        }
        for ( const auto& l : doc.Links )
        {
            mix( l.From );
            mix( l.To );
        }
        return h;
    }

    // Recompile once the artist has STOPPED editing, not on every touch.
    //
    // The constant comes from a measurement rather than a guess. A cold editor start costs ~15.1 s more
    // than a warm one and writes 123 SPIR-V modules, so a module is ~123 ms here, and a Surface graph emits
    // three (vertex + fragment, plus the depth pass) -- call it ~370 ms per rebuild. The SPIR-V cache does
    // not help: its key is the compiled text, and a preview recompile happens precisely BECAUSE that text
    // just changed, so every one is a miss. Compiling on each keystroke would therefore queue rebuilds
    // faster than they complete and the editor would never catch up.
    //
    // The delay is set at the cost of one rebuild, so a settled graph is on screen in about the time a
    // rebuild takes and a dragged slider produces exactly one compile at the end instead of a dozen.
    // PARAMETER values are not in this path at all -- they are uniform-buffer fields, edited live in the
    // preview window with no recompile whatsoever.
    void NodeGraphPanel::AutoCompileIfSettled()
    {
        if ( !m_AutoCompile )
            return;

        const uint64_t fingerprint = StructuralFingerprint( m_Doc );
        const auto     now         = std::chrono::steady_clock::now();

        if ( fingerprint != m_LastFingerprint )
        {
            m_LastFingerprint = fingerprint;
            m_DirtySince      = now; // the clock restarts on every edit: this is a debounce, not a timer
            return;
        }

        if ( m_DirtySince == std::chrono::steady_clock::time_point{} )
            return; // nothing pending

        if ( now - m_DirtySince < kAutoCompileDelay )
            return;

        m_DirtySince = {};
        Compile();
    }

    Common::BoolResultStr NodeGraphPanel::RegenerateSurfaceLayers( const SG::Document* editing )
    {
        std::vector<SG::Document> layers;
        std::error_code           ec;
        // A project with no ShaderGraphs folder authors no graphs, so it has no surface layers: the same answer as
        // an empty folder (UE: a project without material layer assets), not an unreadable directory.
        const auto graphsStatus       = std::filesystem::status( GraphsDirectory(), ec );
        const bool hasGraphsDirectory = graphsStatus.type() != std::filesystem::file_type::not_found;
        if ( !hasGraphsDirectory )
            ec.clear();
        else if ( ec )
            return Common::MakeFormattedError<bool>( "surface layers: {}: {}", GraphsDirectory().string(),
                                                     ec.message() );
        for ( const auto& entry : hasGraphsDirectory ? std::filesystem::directory_iterator( GraphsDirectory(), ec )
                                                     : std::filesystem::directory_iterator() )
        {
            if ( entry.path().extension() != ".dgraph" )
                continue;
            const auto text = Common::Utils::FileSystem::ReadFileContent( entry.path() );
            if ( !text )
                return Common::MakeFormattedError<bool>( "surface layers: {}", text.GetError() );
            auto doc = ::Desert::Assets::Serialization::ShaderGraph::ParseShaderGraph( text.GetValue() );
            if ( !doc )
                return Common::MakeFormattedError<bool>( "surface layers: {}: {}", entry.path().string(),
                                                         doc.GetError() );
            if ( doc.GetValue().DomainEnum() != SG::Domain::SurfaceLayer )
                continue;
            if ( editing != nullptr && doc.GetValue().Name == editing->Name )
                continue; // the open document stands for its file
            layers.push_back( doc.ExtractValue() );
        }
        if ( ec )
            return Common::MakeFormattedError<bool>( "surface layers: {}: {}", GraphsDirectory().string(),
                                                     ec.message() );
        if ( editing != nullptr && editing->DomainEnum() == SG::Domain::SurfaceLayer )
            layers.push_back( *editing );

        const auto source = SG::CompileSurfaceLayers( std::move( layers ) );
        if ( !source )
            return Common::MakeFormattedError<bool>( "{}", source.GetError() );

        const std::filesystem::path path =
             Common::Constants::Path::SHADERDIR_PATH / "Generated" / "SurfaceLayers.glslh";
        if ( const auto current = Common::Utils::FileSystem::ReadFileContent( path );
             current && current.GetValue() == source.GetValue() )
            return BOOLSUCCESS;
        if ( const auto written = Common::Utils::FileSystem::WriteContentToFileAtomic( path, source.GetValue() );
             !written )
            return Common::MakeFormattedError<bool>( "surface layers: {}", written.GetError() );
        LOG_INFO( "[SurfaceLayer] wrote {}", path.string() );
        return BOOLSUCCESS;
    }

    void NodeGraphPanel::Compile()
    {
        // A surface layer is no program of its own: it is regenerated into the one include every surface program
        // and the landscape compile against, and the shader hot reload rebuilds them in the background.
        if ( m_Doc.DomainEnum() == SG::Domain::SurfaceLayer )
        {
            const auto regenerated = RegenerateSurfaceLayers( &m_Doc );
            m_Status = regenerated ? m_Doc.Name + " compiled into Generated/SurfaceLayers.glslh — name it in a "
                                                  "world parameter collection's SurfaceLayer row"
                                   : "Compile error: " + regenerated.GetError();
            m_StatusIsError = !regenerated;
            return;
        }

        const auto source = SG::CompileToDShader( m_Doc );
        if ( !source )
        {
            m_Status        = "Compile error: " + source.GetError();
            m_StatusIsError = true;
            return;
        }

        const auto path = CompiledShaderPath( m_Doc.Name );
        std::error_code ec;
        std::filesystem::create_directories( path.parent_path(), ec );
        // A compile that produced correct source and could not store it is still a failed compile: the
        // status line below promises "hot reload applies it", and hot reload reads this file. The file states
        // the GUID it already had, so a recompile keeps the shader's handle (ShaderSourceKeepingFileGuid).
        if ( const auto written = Common::Utils::FileSystem::WriteContentToFileAtomic(
                  path, Assets::ShaderSourceKeepingFileGuid( path, source.GetValue() ) );
             !written )
        {
            m_Status        = "Compiled, but NOT written: " + written.GetError();
            m_StatusIsError = true;
            return;
        }

        const auto shaderService = Runtime::ResourceRegistry::GetShaderService();
        if ( shaderService->GetByName( m_Doc.Name ) )
        {
            // Already registered: the overwrite is picked up by the shader hot-reload poll.
            m_Status        = m_Doc.Name + ".shader recompiled — hot reload applies it";
            m_StatusIsError = false;
            PublishToPreview();
            return;
        }

        // First compile: register the new shader so it shows up in the material picker right away.
        const auto asset = m_AssetManager->CreateAsset<Assets::ShaderAsset>( path );
        if ( !asset || !asset->IsReadyForUse() )
        {
            m_Status        = "wrote " + path.string() + " but shader failed to load (see log)";
            m_StatusIsError = true;
            return;
        }
        if ( const auto registered = shaderService->Register( asset, Runtime::ShaderService::BuildShaderFile( *asset ) ); !registered )
        {
            m_Status        = registered.GetError();
            m_StatusIsError = true;
            return;
        }
        m_Status        = m_Doc.DomainEnum() == SG::Domain::Volume
                               ? m_Doc.Name + " compiled + registered — drop it on a cloud material's Medium slot"
                               : m_Doc.Name + " compiled + registered — pick it in Material \\ Shader";
        m_StatusIsError = false;
        PublishToPreview();
    }

    Assets::AssetHandle NodeGraphPanel::EnsurePreviewMaterial()
    {
        if ( static_cast<uint64_t>( m_PreviewMaterial ) != 0 )
            return m_PreviewMaterial;
        if ( !m_AssetManager )
            return Assets::AssetHandle( static_cast<uint64_t>( 0 ) );

        const auto path = PreviewMaterialPath( m_Doc.Name );

        std::error_code ec;
        std::filesystem::create_directories( path.parent_path(), ec );

        // Reuse the file if a previous compile already made one for this graph, so recompiling does not
        // keep minting scratch materials. CreateAsset loads an existing .demat and produces an empty one
        // otherwise; either way the asset itself is what writes the file, through the material canon,
        // rather than this panel hand-rolling .demat JSON.
        auto asset = m_AssetManager->CreateAsset<Assets::SurfaceMaterialAsset>( path );
        if ( !asset )
        {
            LOG_ERROR( "[NodeGraph] preview material '{}' could not be created", path.string() );
            return Assets::AssetHandle( static_cast<uint64_t>( 0 ) );
        }

        // Shader is the ONLY thing that makes this material the graph's; a material left over from an
        // earlier compile keeps whatever shader it had, so state it every time (by GUID, MATL 4).
        // The graph compiles to a shader under its own name, so the asset it made is found by that compile
        // key; the material then states it by handle.
        const auto graphShader = Assets::FindShaderHandleByCompileName( *m_AssetManager, m_Doc.Name );
        if ( !graphShader )
        {
            LOG_ERROR( "[NodeGraph] preview material '{}': no loaded shader is compiled from graph '{}'",
                       path.string(), m_Doc.Name );
            return {};
        }
        if ( const auto stated =
                  Assets::SurfaceMaterialAsset::StateShader( asset->Data(), *m_AssetManager, *graphShader );
             !stated )
        {
            LOG_ERROR( "[NodeGraph] preview material '{}': {}", path.string(), stated.GetError() );
            return {};
        }
        asset->ResolveDependencies( *m_AssetManager );
        // Stamped in memory, so the GUID a first write mints is the one every later write states.
        asset->Data() = Assets::StampMaterialHeader( std::move( asset->Data() ) );
        // Logged, and then carried on with deliberately: the preview material lives in memory for this
        // session and the registration below is what makes the preview render. The file only matters to
        // the NEXT session, so a failed write costs a stale preview material next launch — worth saying,
        // not worth refusing a preview for.
        const auto serialized = asset->Save();
        if ( !serialized )
        {
            LOG_ERROR( "[NodeGraph] the preview material '{}' was not written: {}", path.string(),
                       serialized.GetError() );
        }
        else if ( const auto written =
                       Common::Utils::FileSystem::WriteContentToFileAtomic( path, serialized.GetValue() );
                  !written )
        {
            LOG_ERROR( "[NodeGraph] the preview material '{}' was not written: {} — the preview works "
                       "this session, but the file will be stale on the next one.",
                       path.string(), written.GetError() );
        }

        if ( auto* materialService = Runtime::ResourceRegistry::GetMaterialService() )
            materialService->Register( asset );

        m_PreviewMaterial = asset->GetMetadata().Handle;
        return m_PreviewMaterial;
    }

    void NodeGraphPanel::PublishToPreview()
    {
        // Tell every Material Editor window on this shader to drop the pipelines it built from the OLD
        // modules. The shader object reloads itself, but pipelines are cached per SceneRenderer and the
        // hot-reload path only invalidates the main scene's cache — so without this a window would keep
        // drawing the previous compile while the viewport drew the new one.
        MaterialShaderRebuild::Publish( m_Doc.Name );

        // NO SCRATCH MATERIAL FOR A CLOUD MEDIUM, and this is a refusal rather than an omission. The
        // preview material below is a SurfaceMaterialAsset whose ShaderName is this graph — which is
        // exactly what a medium is not: it declares no stages, nothing draws it, and a `.demat` naming it
        // would be a material the mesh path refuses by name (ShaderProgramMeta::DrawnByMeshPath). A
        // medium is seen by assigning it to the Medium slot of a cloud material and looking at the sky,
        // which is the whole viewport rather than a preview sphere; O1_DESIGN §9 п.3 kept the volume
        // preview as its own stage for exactly that reason.
        if ( m_Doc.DomainEnum() == SG::Domain::Volume )
            return;

        // Open-or-focus the document for this graph's scratch material. One window per material now, so a
        // recompile brings the SAME window forward rather than re-pointing a shared one.
        if ( const auto material = EnsurePreviewMaterial(); static_cast<uint64_t>( material ) != 0 )
            Core::SubjectOpenRequests::Request(
                 AssetSubject( material, static_cast<uint32_t>( Assets::AssetTypeID::Material ) ) );
    }

    void NodeGraphPanel::DrawToolbar()
    {
        char nameBuf[64];
        std::snprintf( nameBuf, sizeof( nameBuf ), "%s", m_Doc.Name.c_str() );
        ImGui::SetNextItemWidth( 160.0f );
        if ( ImGui::InputText( "##graphName", nameBuf, sizeof( nameBuf ) ) )
            m_Doc.Name = nameBuf;

        ImGui::SameLine();
        if ( ImGui::Button( "New" ) )
        {
            // A SECOND WINDOW, not this one re-pointed. `New` used to replace `m_Doc` in place, which is
            // obstacle #3 of U7-2's refusal — unsaved work gone with no prompt. It now writes a starter
            // graph beside this one and asks the registry to open it, so the graph on screen is still on
            // screen afterwards.
            if ( const std::string created = CreateNewGraphFile( GraphsDirectory().string(), m_Doc.DomainEnum() );
                 !created.empty() )
            {
                if ( RequestShaderGraphDocument( m_AssetManager.get(), created ) !=
                     ShaderGraphDocumentRequest::Requested )
                {
                    m_Status        = "created " + created + " but it would not open (see log)";
                    m_StatusIsError = true;
                }
            }
            else
            {
                m_Status        = "a new graph could not be written (see log)";
                m_StatusIsError = true;
            }
        }
        ImGui::SameLine();
        if ( ImGui::Button( "Save" ) )
            SaveGraph();

        // Domain picks the output node, the vertex contract and the palette (Material Domain / Mode).
        ImGui::SameLine();
        ImGui::SetNextItemWidth( 130.0f );
        // SIZED FROM THE ARRAY, and it used to be a literal 2 sitting beside a live enum — so adding the
        // Volume domain would have compiled, offered two of three, and told nobody.
        const char* kDomains[] = { "Surface", "Post Process", "Cloud Medium", "Surface Layer" };
        int         domainIdx  = m_Doc.Domain;
        if ( ImGui::Combo( "##domain", &domainIdx, kDomains, static_cast<int>( std::size( kDomains ) ) ) )
            ChangeDomain( static_cast<SG::Domain>( domainIdx ) );

        // The scene's shading model — Surface only. The tooltip used to carry a third paragraph naming
        // what ticking this box did NOT give ("cascaded shadows from scene geometry"), because ticking
        // it produced a Lambert of the graph compiler's own and an artist could only learn the gap from
        // the picture. Д20 made ShadowFactor one shared text and the gap closed, so the paragraph is
        // gone rather than left to describe a difference that no longer exists.
        if ( m_Doc.DomainEnum() == SG::Domain::Surface )
        {
            ImGui::SameLine();
            ImGui::Checkbox( "Lit", &m_Doc.Lit );
            if ( ImGui::IsItemHovered() )
                ImGui::SetTooltip( "Shade this surface with the engine's standard model: the baked sky "
                                   "(image-based ambient), the sun and every point/spot light through "
                                   "the same BRDF a lit material uses, and both occluders of the sun — "
                                   "cascaded shadows from scene geometry and the cloud layer.\n\n"
                                   "Feed Metallic / Roughness / Occlusion on the Surface Output node; "
                                   "unwired they default to a standard material's 0 / 0.5 / 1." );

            ImGui::SameLine();
            ImGui::Checkbox( "Used with Particle Sprites", &m_Doc.UsedWithParticleSprites );
            if ( ImGui::IsItemHovered() )
                ImGui::SetTooltip( "Compile this material for particle sprites too (Usage ParticleSprites), so an "
                                   "emitter can draw with it. The Particles nodes (Particle Color, SubImage, "
                                   "Random, Relative Time) read the sprite's particle and need this ticked." );
        }

        ImGui::SameLine();
        if ( ImGui::Button( "Compile" ) )
            Compile();

        ImGui::SameLine();
        Graph::DrawViewButtons( m_Context );

        Graph::DrawStatusLine( m_Status, m_StatusIsError );
    }

    void NodeGraphPanel::DrawCanvas()
    {
        // EVERY ID ON THIS CANVAS, AND WHICH OF THEM THE CANVAS HAS NEVER SEEN — decided by the shared
        // layer, in a unit with no ImGui in it, so both graph documents answer it the same way.
        m_Plan = Graph::PlanShaderGraph( m_Doc, m_Ledger );

        // Resolved rather than left as (0,0): the node editor would take the available region anyway,
        // and `DeferredFrameAll` has to be told what size the canvas came out at.
        const ImVec2 canvasSize = ImGui::GetContentRegionAvail();

        ed::SetCurrentEditor( m_Context );
        ed::Begin( "##shaderGraph", canvasSize );

        // --- Nodes ---
        for ( size_t index = 0; index < m_Doc.Nodes.size(); ++index )
        {
            auto&                     node    = m_Doc.Nodes[index];
            const Graph::PlannedNode& planned = m_Plan.Nodes[index];
            const SG::NodeSpec*       spec    = SG::FindSpec( node.Kind );

            Graph::PushNodePosition( planned );

            ed::BeginNode( ed::NodeId( node.Id ) );

            const ImU32 header = spec ? spec->HeaderColor : IM_COL32_WHITE;
            ImGui::TextColored( ImGui::ColorConvertU32ToFloat4( header ), "%s",
                                spec ? spec->Title : node.Kind.c_str() );
            ImGui::Dummy( ImVec2( 0.0f, 2.0f ) );

            // Editable payload (param name / value) — inline, no popups (canvas-safe).
            if ( spec && spec->HasParamName )
            {
                char buf[48];
                std::snprintf( buf, sizeof( buf ), "%s", node.ParamName.c_str() );
                ImGui::SetNextItemWidth( 140.0f );
                if ( ImGui::InputText( std::format( "##pn{}", node.Id ).c_str(), buf, sizeof( buf ) ) )
                    node.ParamName = buf;
            }
            // A Layer Texture holds its texture (content-relative .detex), as UE's Texture Sample does.
            if ( node.Kind == "LayerTexture" )
            {
                char buf[256];
                std::snprintf( buf, sizeof( buf ), "%s", node.Asset.c_str() );
                ImGui::SetNextItemWidth( 260.0f );
                if ( ImGui::InputText( std::format( "##as{}", node.Id ).c_str(), buf, sizeof( buf ) ) )
                    node.Asset = buf;
            }
            if ( spec && spec->HasColorValue )
            {
                ImGui::SetNextItemWidth( 200.0f );
                ImGui::DragFloat4( std::format( "##cv{}", node.Id ).c_str(), node.Value.data(), 0.01f, 0.0f, 4.0f,
                                   "%.2f" );
            }
            if ( spec && spec->HasFloatValue )
            {
                ImGui::SetNextItemWidth( 100.0f );
                ImGui::DragFloat( std::format( "##fv{}", node.Id ).c_str(), node.Value.data(), 0.01f, -64.0f,
                                  64.0f, "%.2f" );
            }

            ImGui::BeginGroup(); // inputs
            for ( const auto& pin : node.Inputs )
            {
                ed::BeginPin( ed::PinId( pin.Id ), ed::PinKind::Input );
                ImGui::TextColored( ImGui::ColorConvertU32ToFloat4( PinColor( pin.Type ) ), "-> %s",
                                    pin.Name.c_str() );
                ed::EndPin();
            }
            if ( node.Inputs.empty() )
                ImGui::Dummy( ImVec2( 1.0f, 1.0f ) );
            ImGui::EndGroup();

            ImGui::SameLine( 0.0f, 40.0f );

            ImGui::BeginGroup(); // outputs
            for ( const auto& pin : node.Outputs )
            {
                ed::BeginPin( ed::PinId( pin.Id ), ed::PinKind::Output );
                ImGui::TextColored( ImGui::ColorConvertU32ToFloat4( PinColor( pin.Type ) ), "%s ->",
                                    pin.Name.c_str() );
                ed::EndPin();
            }
            if ( node.Outputs.empty() )
                ImGui::Dummy( ImVec2( 1.0f, 1.0f ) );
            ImGui::EndGroup();

            ed::EndNode();

            // The canvas is where a node IS while the window is open; the document is where it is
            // stored. One read per frame keeps them the same thing and removes Save's private copy of
            // this loop.
            (void)Graph::PullNodePosition( planned, node.X, node.Y );
        }

        // --- Links (coloured by the source pin's type) ---
        for ( const auto& link : m_Doc.Links )
        {
            const SG::Pin* from = FindPin( link.From );
            const ImU32    col  = from ? PinColor( from->Type ) : IM_COL32( 200, 200, 200, 255 );
            ed::Link( ed::LinkId( link.Id ), ed::PinId( link.From ), ed::PinId( link.To ),
                      ImGui::ColorConvertU32ToFloat4( col ), 2.0f );
        }

        // --- Link creation with type checking ---
        if ( ed::BeginCreate() )
        {
            ed::PinId a, b;
            if ( ed::QueryNewLink( &a, &b ) && a && b )
            {
                uint64_t from = a.Get(), to = b.Get();
                if ( IsInputPin( from ) )
                    std::swap( from, to );

                const SG::Pin* fromPin = FindPin( from );
                const SG::Pin* toPin   = FindPin( to );

                const bool kindsOk = fromPin && toPin && !IsInputPin( from ) && IsInputPin( to );
                const bool typesOk = kindsOk && fromPin->Type == toPin->Type;
                const bool freeOk =
                     typesOk && std::none_of( m_Doc.Links.begin(), m_Doc.Links.end(),
                                              [&]( const SG::Link& l ) { return l.To == to; } );

                if ( !kindsOk )
                    ed::RejectNewItem( ImVec4( 1.0f, 0.3f, 0.3f, 1.0f ), 2.0f );
                else if ( !typesOk || !freeOk )
                    ed::RejectNewItem( ImVec4( 1.0f, 0.5f, 0.2f, 1.0f ), 2.0f );
                else if ( ed::AcceptNewItem( ImVec4( 0.5f, 1.0f, 0.5f, 1.0f ), 3.0f ) )
                    m_Doc.Links.push_back( { m_Doc.NextId++, from, to } );
            }
        }
        ed::EndCreate();

        // --- Deletion ---
        if ( ed::BeginDelete() )
        {
            ed::LinkId deletedLink;
            while ( ed::QueryDeletedLink( &deletedLink ) )
            {
                if ( ed::AcceptDeletedItem() )
                    std::erase_if( m_Doc.Links,
                                   [&]( const SG::Link& l ) { return l.Id == deletedLink.Get(); } );
            }

            ed::NodeId deletedNode;
            while ( ed::QueryDeletedNode( &deletedNode ) )
            {
                if ( ed::AcceptDeletedItem() )
                {
                    const uint64_t id = deletedNode.Get();
                    if ( auto it = std::find_if( m_Doc.Nodes.begin(), m_Doc.Nodes.end(),
                                                 [&]( const SG::Node& n ) { return n.Id == id; } );
                         it != m_Doc.Nodes.end() )
                    {
                        std::erase_if( m_Doc.Links,
                                       [&]( const SG::Link& l )
                                       {
                                           auto owns = [&]( uint64_t pin )
                                           {
                                               for ( const auto& p : it->Inputs )
                                                   if ( p.Id == pin )
                                                       return true;
                                               for ( const auto& p : it->Outputs )
                                                   if ( p.Id == pin )
                                                       return true;
                                               return false;
                                           };
                                           return owns( l.From ) || owns( l.To );
                                       } );
                        m_Doc.Nodes.erase( it );
                    }
                }
            }
        }
        ed::EndDelete();

        // --- Right-click palette ---
        const ImVec2 popupCanvasPos = ImGui::GetMousePos();
        ed::Suspend();
        if ( ed::ShowBackgroundContextMenu() )
            ImGui::OpenPopup( "##nodePalette" );

        if ( ImGui::BeginPopup( "##nodePalette" ) )
        {
            ImGui::TextDisabled( "Add node" );
            ImGui::Separator();

            const SG::Domain domain  = m_Doc.DomainEnum();
            const char*      outKind = SG::OutputKind( domain );
            const bool       hasOutput =
                 std::any_of( m_Doc.Nodes.begin(), m_Doc.Nodes.end(),
                              [&]( const SG::Node& n ) { return n.Kind == outKind; } );

            // Top-level nodes first, then one submenu per category (UE's palette categories), each in
            // catalogue order. A category with no node in this domain shows no submenu.
            std::vector<const char*> categories;
            for ( const auto& spec : SG::Specs() )
                if ( spec.Category && SG::SpecInDomain( spec, domain ) &&
                     std::none_of( categories.begin(), categories.end(),
                                   [&]( const char* c ) { return std::string_view( c ) == spec.Category; } ) )
                    categories.push_back( spec.Category );

            const auto addItem = [&]( const SG::NodeSpec& spec )
            {
                if ( ImGui::MenuItem( spec.Title ) )
                {
                    // ONE PLACE THAT DECIDES WHERE A NEW NODE IS: its X/Y. The `ed::SetNodePosition`
                    // that stood beside this existed only because `m_ApplyPositions` had already been
                    // spent, and it was a second answer to the same question. The node is fresh to the
                    // ledger next frame, so the shared rule pushes exactly these coordinates in.
                    auto node = SG::MakeNode( m_Doc, spec.Kind );
                    node.X    = popupCanvasPos.x;
                    node.Y    = popupCanvasPos.y;
                    m_Doc.Nodes.push_back( std::move( node ) );
                }
            };
            const auto offered = [&]( const SG::NodeSpec& spec )
            {
                if ( !SG::SpecInDomain( spec, domain ) )
                    return false;                                             // only nodes valid in this domain
                return !( spec.Kind == std::string( outKind ) && hasOutput ); // exactly one output per graph
            };

            for ( const auto& spec : SG::Specs() )
                if ( !spec.Category && offered( spec ) )
                    addItem( spec );
            for ( const char* category : categories )
            {
                if ( !ImGui::BeginMenu( category ) )
                    continue;
                for ( const auto& spec : SG::Specs() )
                    if ( spec.Category && std::string_view( spec.Category ) == category && offered( spec ) )
                        addItem( spec );
                ImGui::EndMenu();
            }
            ImGui::EndPopup();
        }
        ed::Resume();

        ed::End();
        ed::SetCurrentEditor( nullptr );

        if ( m_FrameAll.Tick( canvasSize.x, canvasSize.y ) )
            Graph::FrameAll( m_Context );
    }

    void NodeGraphPanel::OnUIRender()
    {
        DrawToolbar();

        // The canvas gets the whole panel now. The 128 px thumbnail that used to sit beside it is gone,
        // and not merely moved: it was rendered by AssetThumbnailRenderer through
        // MaterialComponent::ShaderName — the shader-OVERRIDE route — which is a different path in
        // MeshRenderer from the one a scene mesh takes. It therefore showed a correct material at times
        // when the scene showed something else (Docs/MaterialEditor/STAGE1_END_TO_END.md). Compile now
        // opens a Material Editor window on this graph's material ASSET, which draws it through the same
        // per-slot route the game uses.
        DrawCanvas();
    }
} // namespace Desert::Editor

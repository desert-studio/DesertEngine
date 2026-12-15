#include "AnimGraphPanel.hpp"
#include <Editor/Widgets/PreviewEnvironmentUI.hpp>
#include <Editor/Widgets/PreviewInput.hpp>
#include <Editor/Widgets/PreviewViewport.hpp>
#include <Editor/Widgets/UIHelper/ImGuiUI.hpp>
#include <Common/Content/ContentKinds.hpp>
#include <Engine/Assets/ContentRegistry.hpp>
#include <Engine/Assets/Mesh/SkinnedMeshAsset.hpp>

#include <format>

#include <Engine/Assets/AnimGraphAsset.hpp>
#include <Engine/Assets/AssetManager.hpp>
#include <Editor/Core/AssetOpen.hpp>

#include <Editor/Core/GraphCanvas/GraphCanvasView.hpp>
#include <Editor/Core/IconsMaterialDesignIcons.hpp>
#include <Editor/Core/ImGuiUtilities.hpp>
#include <Editor/Panels/Animation/BlendSpaceEdit.hpp>
#include <Editor/Panels/Animation/AnimGraphCanvasPlan.hpp>

#include <Common/Core/Logger.hpp>
#include <Common/Core/NumberText.hpp>

#include <Engine/Animation/AnimationLibrary.hpp>
#include <Engine/Animation/Graph/AnimGraph.hpp>
#include <Engine/Animation/Graph/AnimGraphValidation.hpp>

#include <ImGuizmo.h>
#include <imgui-node-editor/imgui_node_editor.h>

#include <algorithm>
#include <filesystem>
#include <cmath>
#include <functional>
#include <cstdint>
#include <memory>
#include <Engine/Animation/Animator.hpp>
#include <Engine/ECS/AnimationComponent.hpp>

namespace ed = ax::NodeEditor;

namespace Desert::Editor
{
    namespace ImGui = ::ImGui;
    namespace G     = Animation::Graph;

    namespace
    {
        const char* kTypeNames[] = { "Bool", "Int", "Float" };

        // THE COMBO IS AS WIDE AS ITS WIDEST LABEL, AND THAT IS A DERIVATION RATHER THAN A NUMBER.
        // It was 55 px flat: the arrow button alone is a frame height, so the text got roughly 28 px and
        // "Bool" only just fitted while "Float" was cut — reported from the editor, not from a test,
        // because nothing here asserts that a label is legible. A hard number also cannot survive the
        // next entry in kTypeNames: whoever adds "Trigger" would have to remember this line, and the
        // failure would again be silent and visual. Asking ImGui for the widest label cannot drift.
        float TypeComboWidth()
        {
            float widest = 0.0F;
            for ( const char* name : kTypeNames )
            {
                // Plain comparison rather than ImMax: that one lives in imgui_internal.h, which this
                // file does not include, and reaching for it is how IM_PI broke the launcher build.
                const float width = ImGui::CalcTextSize( name ).x;
                if ( width > widest )
                {
                    widest = width;
                }
            }
            // text + both frame paddings + the arrow button, which is square and a frame tall
            return widest + ( ImGui::GetStyle().FramePadding.x * 2.0F ) + ImGui::GetFrameHeight();
        }
        const char* kOpNames[] = { ">", "<", ">=", "<=", "==", "!=", "is true", "is false" };

        /// One float, drawn as whatever the graph DECLARED it to be. Used by the `def` control; the
        /// live control (Details ▸ Animation) cannot share it, because each of its three arms calls a
        /// different, refusable setter on the evaluator rather than writing a float.
        ///
        /// The store is a float for both — that is the evaluator's uniform store and not a claim about
        /// the type — so a Bool default is 0/1 and an Int default is a whole number, exactly as
        /// `Parameter::Default` documents.
        bool DrawTypedValue( const char* id, Animation::Graph::ParamType type, float& value )
        {
            if ( type == Animation::Graph::ParamType::Bool )
            {
                bool flag = value != 0.0f;
                if ( !ImGui::Checkbox( id, &flag ) )
                {
                    return false;
                }
                value = flag ? 1.0f : 0.0f;
                return true;
            }
            if ( type == Animation::Graph::ParamType::Int )
            {
                auto whole = static_cast<int>( std::lround( value ) );
                if ( !ImGui::DragInt( id, &whole, 1.0f ) )
                {
                    return false;
                }
                value = static_cast<float>( whole );
                return true;
            }
            return ImGui::DragFloat( id, &value, 0.05f );
        }
    } // namespace

    AnimGraphPanel::AnimGraphPanel( const SubjectId& subject, const std::string& displayName,
                                    Animation::AnimationLibrary* library, Assets::AssetManager* assetManager )
         : ISubjectDocument( displayName, subject ), m_Instance( std::make_unique<ECS::AnimationComponent>() ),
           m_Library( library ), m_AssetManager( assetManager )
    {
        ed::Config config;
        config.SettingsFile = nullptr; // node positions live in the graph (State.X/Y), not a stray json
        m_Context           = ed::CreateEditor( &config );
        m_PoseContext       = ed::CreateEditor( &config ); // pose node positions live in PoseNode.X/Y
    }

    AnimGraphPanel::~AnimGraphPanel()
    {
        if ( m_Context != nullptr )
            ed::DestroyEditor( m_Context );
        if ( m_PoseContext != nullptr )
            ed::DestroyEditor( m_PoseContext );
    }

    // THE STATIC RequestOpen INBOX IS GONE, and its absence is half the point of U7. It was a file-static
    // bool that meant "reveal the one Anim Graph window", which is all a singleton can be asked. A document
    // is asked for BY SUBJECT — Core::SubjectOpenRequests::Request( AnimGraphPanel::SubjectFor( entity ) ) —
    // and the Details button beside the Animation component sends exactly that.

    bool AnimGraphPanel::IsSubjectAlive() const
    {
        return m_AssetManager != nullptr &&
               m_AssetManager->FindMetadataByHandle( Assets::AssetHandle( Subject().Owner ) ) != nullptr;
    }

    ECS::AnimationComponent* AnimGraphPanel::ResolveComponent() const
    {
        const auto asset = ResolveAsset();
        if ( !asset || !asset->GetGraph() )
            return nullptr; // the file is gone, or not loaded (yet)

        // The preview character's component when the pane exists (the one the AnimationECSSystem evaluates, so
        // the Live/Active line and the clip list are the running instance's); the document's own otherwise.
        ECS::AnimationComponent* instance = m_Instance.get();
        if ( m_Preview )
            if ( auto* previewed = m_Preview->GetAnimationComponent() )
                instance = previewed;
        instance->GraphAsset = asset->GetMetadata().Handle;
        if ( instance->Graph != asset->GetGraph() )
        {
            instance->Graph = asset->GetGraph();
            instance->GraphEvaluator.reset();
        }
        return instance;
    }

    Assets::AssetHandle AnimGraphPanel::ResolveMeshHandle() const
    {
        return m_PreviewMesh;
    }

    void AnimGraphPanel::EnsurePreview()
    {
        if ( m_Preview || m_AssetManager == nullptr )
            return;
        CollectPreviewMeshes();

        m_Preview  = std::make_unique<PreviewViewport>();
        m_UIHelper = std::make_unique<UI::UIHelper>();
        m_UIHelper->Init();
        m_Preview->RunAnimationGraphs( { m_AssetManager, m_Library } );
        if ( m_PendingOrbitDegrees )
        {
            m_Preview->SetOrbit( glm::radians( m_PendingOrbitDegrees->x ),
                                 glm::radians( m_PendingOrbitDegrees->y ) );
            m_PendingOrbitDegrees.reset();
        }
        SetPreviewMesh( m_MeshIndex );
    }

    void AnimGraphPanel::CollectPreviewMeshes()
    {
        // THE PREVIEW MESH COMES FROM THE GRAPH'S SKELETON (UE: the Animation Blueprint editor previews on its
        // TargetSkeleton's preview mesh, and offers only meshes of that skeleton). Candidates are the skinned
        // mesh rows whose Rig tag is the graph's TargetSkeleton GUID, by path - so the first is the same pick
        // as ContentRegistry::PreviewMeshRow. None is a message in the pane naming the skeleton, never a
        // mesh of another body.
        m_MeshCandidates.clear();
        m_MeshIndex = 0;
        m_NoPreviewMesh.clear();
        const auto asset = ResolveAsset();
        if ( !asset || !asset->GetGraph() )
        {
            m_NoPreviewMesh = "the graph is not loaded, so its skeleton is unknown";
            return;
        }
        const Assets::AssetGuidRef& target = asset->GetGraph()->TargetSkeleton;
        const auto                  guid   = Common::Content::AssetGuidFromText( target.Guid );
        if ( !guid || guid.GetValue().IsNull() )
        {
            m_NoPreviewMesh = std::format( "the graph names no well-formed TargetSkeleton ('{}')", target.Guid );
            return;
        }
        for ( const auto& row : Assets::ContentRegistry::Rows( Common::Content::ContentKind::SkinnedMesh ) )
        {
            if ( row.Skeleton == guid.GetValue() )
                m_MeshCandidates.push_back( row.Path );
        }
        std::ranges::sort( m_MeshCandidates );
        if ( m_MeshCandidates.empty() )
            m_NoPreviewMesh = std::format( "no skeletal mesh uses the skeleton '{}'", target.Path );
    }

    void AnimGraphPanel::SetPreviewMesh( const size_t candidate )
    {
        if ( !m_Preview )
            return;
        const Assets::AssetHandle graph( Subject().Owner );
        m_PreviewMesh = Assets::AssetHandle( static_cast<uint64_t>( 0 ) );
        std::vector<Assets::AssetHandle> slots;
        if ( candidate < m_MeshCandidates.size() )
        {
            const auto& path = m_MeshCandidates[candidate];
            auto        mesh = m_AssetManager->CreateAsset<Assets::SkinnedMeshAsset>( path, false );
            if ( !mesh )
            {
                m_Status = std::format( "skeletal mesh '{}' could not be registered", path.generic_string() );
                m_StatusIsError = true;
            }
            else if ( const auto loaded = mesh->EnsureLoaded( *m_AssetManager ); !loaded )
            {
                m_Status        = std::format( "skeletal mesh '{}' would not load: {}", path.generic_string(),
                                               loaded.GetError() );
                m_StatusIsError = true;
            }
            else
            {
                m_MeshIndex       = candidate;
                m_PreviewMesh     = mesh->GetMetadata().Handle;
                const auto& owned = mesh->GetMaterialHandles();
                slots.assign( owned.begin(), owned.end() );
            }
        }
        m_Preview->SetGraphCharacter( m_PreviewMesh, slots, graph );
    }

    void AnimGraphPanel::TogglePreview()
    {
        EnsurePreview();
        if ( m_Preview )
            m_Preview->SetGraphPlaying( !m_Preview->IsGraphPlaying() );
    }

    void AnimGraphPanel::ReleaseView()
    {
        m_Preview.reset();
        m_UIHelper.reset();
        m_PreviewMesh = Assets::AssetHandle( static_cast<uint64_t>( 0 ) );
    }

    void AnimGraphPanel::SetPreviewViewpoint( const PreviewViewpoint& viewpoint )
    {
        if ( !m_Preview )
        {
            m_PendingOrbitDegrees = glm::vec2( viewpoint.YawDegrees, viewpoint.PitchDegrees );
            return;
        }
        m_Preview->SetOrbit( glm::radians( viewpoint.YawDegrees ), glm::radians( viewpoint.PitchDegrees ) );
    }

    void AnimGraphPanel::OnPreUpdate()
    {
        if ( !m_DrewThisFrame )
            return;
        m_DrewThisFrame = false;
        EnsurePreview();
        if ( !m_Preview || m_RenderSize.x == 0u || m_RenderSize.y == 0u )
            return;
        (void)ResolveComponent(); // the character's component follows a reload of the file before the tick
        PreviewEnvironment::ApplyTo( *m_Preview, m_AssetManager );
        m_Preview->Update( m_RenderSize.x, m_RenderSize.y );
    }

    void AnimGraphPanel::DrawPreviewPane( const float width, const float height )
    {
        m_DrewThisFrame         = true;
        const std::string shown = m_MeshIndex < m_MeshCandidates.size()
                                       ? m_MeshCandidates[m_MeshIndex].filename().string()
                                       : std::string( "(no preview mesh)" );
        ImGui::SetNextItemWidth( width );
        if ( ImGui::BeginCombo( "##agPreviewMesh", shown.c_str() ) )
        {
            for ( size_t i = 0; i < m_MeshCandidates.size(); ++i )
                if ( ImGui::Selectable( m_MeshCandidates[i].filename().string().c_str(), i == m_MeshIndex ) )
                    SetPreviewMesh( i );
            ImGui::EndCombo();
        }
        Utils::ImGuiUtilities::Tooltip(
             "Preview mesh: a skeletal mesh of this graph's TargetSkeleton, the character it plays on below" );
        const ImVec2 size( width, std::max( 64.0f, height - ImGui::GetFrameHeightWithSpacing() ) );
        m_RenderSize = glm::uvec2( static_cast<uint32_t>( size.x ), static_cast<uint32_t>( size.y ) );
        if ( !m_NoPreviewMesh.empty() )
        {
            // No body of this skeleton: the pane says why instead of drawing an empty stage.
            ImGui::PushTextWrapPos( ImGui::GetCursorPosX() + size.x );
            ImGui::TextColored( ImVec4( 0.95f, 0.65f, 0.25f, 1.0f ), "No preview: %s", m_NoPreviewMesh.c_str() );
            ImGui::PopTextWrapPos();
            ImGui::Dummy( ImVec2( size.x, std::max( 0.0f, size.y - ImGui::GetTextLineHeightWithSpacing() ) ) );
            return;
        }
        if ( !m_Preview || !m_UIHelper )
        {
            ImGui::Dummy( size );
            return;
        }
        // The selected Two Bone IK / Look At node's goal is dragged in the pane (ANIM-FIX10b): the gizmo draws
        // over the image, and while it is hovered or held the orbit leaves the mouse to it.
        const ImVec2 origin   = ImGui::GetCursorScreenPos();
        ImDrawList*  drawList = ImGui::GetWindowDrawList();
        drawList->ChannelsSplit( 2 );
        drawList->ChannelsSetCurrent( 1 );
        m_GizmoHovered = false;
        DrawGoalGizmo( glm::vec2( origin.x, origin.y ), glm::vec2( size.x, size.y ) );
        drawList->ChannelsSetCurrent( 0 );
        (void)m_Preview->Draw(
             *m_UIHelper, size,
             PreviewInteractionUnderTool( m_GizmoHovered, ImGuizmo::IsUsing(), ImGui::IsAnyItemActive() ) );
        drawList->ChannelsMerge();
    }

    Assets::Asset<Assets::AnimGraphAsset> AnimGraphPanel::ResolveAsset() const
    {
        if ( m_AssetManager == nullptr )
            return nullptr;
        return m_AssetManager->FindByHandle<Assets::AnimGraphAsset>( Assets::AssetHandle( Subject().Owner ) );
    }

    void AnimGraphPanel::MarkEdited()
    {
        if ( const auto asset = ResolveAsset() )
        {
            asset->MarkEdited();
            m_SeenRevision = asset->GetRevision();
            return;
        }
        // NOT SILENT. An edit that reaches no asset is an edit no evaluator will ever be told about: the
        // canvas would show the new shape while every character on this graph went on playing the old one,
        // which is the exact class of defect — a comment or a control promising something the tree does
        // not do — that this project keeps paying for.
        m_Status        = "this graph has no asset behind it; the edit will not reach the running character";
        m_StatusIsError = true;
    }

    AnimGraphOwner AnimGraphPanel::GraphOwner() const
    {
        const ECS::AnimationComponent* anim  = ResolveComponent();
        const auto                     asset = ResolveAsset();
        AnimGraphOwner                 owner;
        if ( anim == nullptr || !asset )
            return owner; // resolves to nothing: a transaction refuses it
        owner.Asset                   = anim->GraphAsset;
        owner.Name                    = asset->GetDisplayName();
        owner.Volatile                = false;
        Assets::AssetManager* manager = m_AssetManager;
        const auto            handle  = anim->GraphAsset;
        owner.Resolve                 = [manager, handle]() -> G::AnimGraph*
        {
            const auto found = manager->FindByHandle<Assets::AnimGraphAsset>( handle );
            return found && found->GetGraph() ? found->GetGraph().get() : nullptr;
        };
        owner.AfterRestore = [manager, handle]
        {
            if ( const auto found = manager->FindByHandle<Assets::AnimGraphAsset>( handle ) )
                found->MarkEdited();
        };
        return owner;
    }

    void AnimGraphPanel::SaveGraph()
    {
        const auto asset = ResolveAsset();
        if ( !asset )
        {
            m_Status        = "nothing to save: this window's entity names no loaded anim graph";
            m_StatusIsError = true;
            return;
        }

        const auto graph = asset->GetGraph();
        if ( !graph )
        {
            m_Status        = "nothing to save: the asset holds no graph";
            m_StatusIsError = true;
            return;
        }

        // THE SUBJECT'S OWN FILE, on the shader graph's terms: a path composed from the graph's Name would
        // be a silent Save As the first time somebody renamed one.
        if ( const auto written = Assets::AnimGraphAsset::Save( asset->GetMetadata().Filepath, *graph ); !written )
        {
            m_Status        = "NOT saved: " + written.GetError();
            m_StatusIsError = true;
            return;
        }
        m_Status        = "Saved " + asset->GetMetadata().Filepath.filename().string();
        m_StatusIsError = false;
        // What is on disk is now what is in memory. The dot goes out here and nowhere else.
        m_SavedRevision = asset->GetRevision();
    }

    void AnimGraphPanel::AddState()
    {
        const AnimGraphEditTransaction::Scope transaction( m_GraphEdit, GraphOwner() );
        ECS::AnimationComponent* anim = ResolveComponent();
        G::StateMachine* machine = anim != nullptr && anim->Graph ? ResolveMachine( *anim->Graph ) : nullptr;
        if ( machine == nullptr )
        {
            m_Status        = "no state machine open to add a state to";
            m_StatusIsError = true;
            return;
        }

        G::State ns;
        // UNIQUE BY CONSTRUCTION. "State_" + size() collides the moment a state is deleted and another
        // added, and two states sharing a name is not cosmetic: `Entry`, `Transition::To` and
        // `Evaluator::FindState` all resolve by string and all take the FIRST match, so the second one is
        // unreachable and plays the first one's clip with nothing said.
        ns.Name =
             Graph::MakeUniqueStateName( machine->States, std::format( "State_{}", machine->States.size() ), -1 );
        // AND NOT (0, 0), which is where every new state used to land: the second one covered the first
        // exactly, and a node under another node cannot be clicked, renamed, given a clip or deleted. The
        // rule is in `AnimGraphCanvasPlan` because that unit has no ImGui in it and can therefore be
        // measured; `AnimGraphValidation` compiles it and asserts the separation.
        const Graph::StatePosition where = Graph::NextStatePosition( machine->States );
        ns.X                             = where.X;
        ns.Y                             = where.Y;
        machine->States.push_back( ns );
        MarkEdited();
    }

    void AnimGraphPanel::AddParameter()
    {
        const AnimGraphEditTransaction::Scope transaction( m_GraphEdit, GraphOwner() );
        ECS::AnimationComponent* anim = ResolveComponent();
        if ( anim == nullptr || !anim->Graph )
        {
            m_Status        = "no graph to add a parameter to";
            m_StatusIsError = true;
            return;
        }

        // UNIQUE BY CONSTRUCTION, for the reason `+ State` is: this pushed the literal "Param" every
        // time, so two presses left two parameters that no condition can tell apart — the second one's
        // declared type is never consulted, because `Evaluator::FindParameter` takes the first match,
        // while its default still overwrites the first one's in `Evaluator::Reset`.
        anim->Graph->Parameters.push_back( { Graph::MakeUniqueParameterName( *anim->Graph, "Param", -1 ),
                                             static_cast<int>( G::ParamType::Float ), 0.0f } );
        MarkEdited();
    }

    std::vector<std::string> AnimGraphPanel::ResolveClipNames( const ECS::AnimationComponent& anim ) const
    {
        std::vector<std::string> names;
        if ( anim.Animator == nullptr || m_Library == nullptr )
        {
            return names; // no skeleton to ask about yet; NOT the same fact as "this skeleton has none"
        }
        // The SAME rule AnimationECSSystem resolves the chosen name with: the mesh's skeleton reference under
        // ClipPlaysOnMesh (SkeletonReference.hpp).
        for ( const auto& asset : m_Library->GetForMesh( m_Library->IdentifyMeshHandle( ResolveMeshHandle() ) ) )
        {
            names.push_back( asset->GetClip().AnimationName );
        }
        return names;
    }

    std::vector<ISubjectDocument::DocumentAction> AnimGraphPanel::Actions()
    {
        // The SAME function the toolbar button calls. A second code path here would be a second behaviour
        // to keep in step, and the point of the entry is that what a client drives is what a person
        // presses.
        // `Frame All` is here for the reason `Save` is: this machine refuses synthetic input, so a view
        // control that exists only as a toolbar button is a view control no test and no script can reach.
        std::vector<DocumentAction> actions{
             { "Save", [this] { SaveGraph(); } },
             { "Frame All", [this] { Graph::FrameAll( ShownCanvas() ); } },
             { "Frame Selection", [this] { Graph::FrameSelection( ShownCanvas() ); } },
             // AND `+ State`, FOR THE SAME REASON `Save` IS HERE. It is the one authoring action of this
             // window that creates something, and a toolbar button is unreachable to every client and
             // every check on this machine -- which is exactly why "a new state lands on top of its
             // neighbour" survived: nothing but a person with a mouse could produce one.
             { "Add State", [this] { AddState(); } },
             // AND `+ Parameter`, on the same terms. It is the other authoring action of this window
             // that creates something, and until it was one there was no way for a check or a client to
             // press it — which is why "two presses make two parameters nothing can tell apart" had
             // survived as long as the state one had.
             { "Add Parameter", [this] { AddParameter(); } },
             { "Preview", [this] { TogglePreview(); } },
        };

        // ── ONE ENTRY PER FINDING, AND IT IS THE SAME CALL THE STRIP'S CLICK MAKES ────────────────────
        //
        // `Save`, `+ State` and `+ Parameter` are here because a toolbar button is unreachable to every
        // client and every check on this machine — synthetic input is closed — and a control nothing can
        // drive is a control nothing can photograph. A line in the ⚠ strip is exactly such a control, and
        // it is also the one that is HARDEST to reach by hand: the reader has to find the line first.
        //
        // The label carries the finding's own sentence rather than an ordinal, because the ordinal moves
        // the moment the graph does, and the palette matches labels exactly. Findings are recomputed here
        // rather than cached from the last frame: a document action can be run while the window is docked
        // behind another one and has not drawn this frame.
        ECS::AnimationComponent* anim = ResolveComponent();
        if ( anim == nullptr || !anim->Graph )
        {
            return actions;
        }
        AppendPoseActions( *anim, actions );

        const std::vector<std::string> clipNames = ResolveClipNames( *anim );
        const G::ClipSet               clips{ anim->Animator != nullptr && m_Library != nullptr, clipNames };
        for ( const auto& warning : G::Validate( *anim->Graph, clips ) )
        {
            // NOT A LAMBDA, and that is a finding rather than a style: `bugprone-exception-escape` fires
            // on a parameter-less lambda in this tree, and `DocumentAction::Run` takes no parameters, so
            // there is no lambda here the check accepts. `EditorLayer::RunDocumentAction` records the
            // same one at the other end of this very wire. `bind_front` binds the member directly.
            actions.push_back(
                 { "Reveal: " + warning.Text, std::bind_front( &AnimGraphPanel::RevealFinding, this, warning ) } );
        }

        return actions;
    }

    void AnimGraphPanel::OnUIRender()
    {
        // NO "SELECT AN ENTITY" EMPTY STATE: this window is about one `.danimgraph` for its whole life. A
        // null here is a file that has just died (the editor closes the document for it on the same frame,
        // EditorLayer::CloseDocumentsWhoseSubjectIsGone) or one whose load has not finished.
        ECS::AnimationComponent* anim = ResolveComponent();
        if ( !anim )
        {
            ImGui::TextDisabled( "This anim graph's file is gone or not loaded." );
            return;
        }

        // THE UNDO BOUNDARY, once per frame: what last frame's canvas and side panel did is closed into one
        // entry when nothing is held any more. A revision this window did not make re-issues the canvas ids.
        if ( const auto asset = ResolveAsset() )
        {
            const uint32_t revision = asset->GetRevision();
            const bool     held     = ImGui::IsAnyItemActive() || ImGui::IsMouseDown( ImGuiMouseButton_Left );
            (void)m_GraphEdit.Observe( GraphOwner(), revision, held );
            if ( m_SeenRevision != revision )
            {
                m_Ids          = Graph::ElementIdMap{};
                m_CommentIds     = Graph::ElementIdMap{};
                m_PoseIds      = Graph::ElementIdMap{};
                m_PoseCommentIds = Graph::ElementIdMap{};
                m_SeenRevision = revision;
            }
        }

        if ( m_EditingMachine && ResolveMachine( *anim->Graph ) == nullptr )
        {
            if ( ImGui::Button( ICON_MDI_ARROW_LEFT "  AnimGraph" ) )
                ShowPoseGraph( std::nullopt );
            // The loader refuses a graph that does not plan, so this is a graph whose Output Pose is a
            // node of another kind: this panel edits the state machine at the output, and there is none.
            ImGui::TextWrapped( "%s", std::format( "Anim graph '{}' has no state machine wired into Output Pose; "
                                                   "this panel edits that machine.",
                                                   anim->Graph->Name )
                                           .c_str() );
            return;
        }

        // Clip names available for this skeleton (for the clip picker) — from the (lazily built) Animator.
        const std::vector<std::string> clipNames = ResolveClipNames( *anim );

        // THE ● OF THE §8.2 HEADER. The first frame records what is on disk rather than claiming the
        // document is already dirty; every bump of the asset's revision after that is an edit nobody has
        // written yet.
        const auto asset = ResolveAsset();
        if ( asset && !m_SavedRevision )
        {
            m_SavedRevision = asset->GetRevision();
        }
        const bool unsaved = asset && m_SavedRevision && asset->GetRevision() != *m_SavedRevision;

        // Toolbar.
        if ( ImGui::Button( ICON_MDI_CONTENT_SAVE "  Save" ) )
            SaveGraph();
        Utils::ImGuiUtilities::Tooltip( "Write this graph back to its .danimgraph" );
        ImGui::SameLine();
        const bool previewing = m_Preview && m_Preview->IsGraphPlaying();
        if ( ImGui::Button( previewing ? ICON_MDI_PAUSE "  Preview" : ICON_MDI_PLAY "  Preview" ) )
            TogglePreview();
        Utils::ImGuiUtilities::Tooltip(
             "Play this graph on the preview character (the editor clock advances it)" );
        if ( unsaved )
        {
            // NOT A COSMETIC DOT. Dragging a state is an edit to the FILE (§7.2: the drag authors
            // State.X/Y and they travel to the graph file), and until this appeared the only signal that
            // a layout would be lost on close was that it was lost. There is no close prompt on these
            // documents; this is what stands in for one, and its absence is what made "dragged it,
            // closed it, lost it" silent.
            ImGui::SameLine();
            ImGui::TextColored( ImVec4( 1.0f, 0.78f, 0.25f, 1.0f ), ICON_MDI_CIRCLE_MEDIUM );
            Utils::ImGuiUtilities::Tooltip( "This graph has edits that are not on disk yet" );
        }
        // THE BREADCRUMB OF UE's GRAPH TABS: the AnimGraph, and the Output Pose's machine inside it.
        ImGui::SameLine();
        if ( ImGui::RadioButton( "AnimGraph", !m_EditingMachine ) )
            m_EditingMachine = false;
        ImGui::SameLine();
        if ( ImGui::RadioButton( "State Machine", m_EditingMachine ) )
            m_EditingMachine = true;
        // Which graph the tabs are inside: a layer function graph, and which machine node is open.
        if ( m_LayerGraph )
        {
            ImGui::SameLine();
            ImGui::TextDisabled( "%s",
                                 std::format( "Layer {}.{}", m_LayerGraph->first, m_LayerGraph->second ).c_str() );
            ImGui::SameLine();
            if ( ImGui::SmallButton( ICON_MDI_ARROW_LEFT " Host AnimGraph" ) )
                ShowPoseGraph( std::nullopt );
        }
        if ( m_EditingMachine && !m_MachineNode.empty() )
        {
            ImGui::SameLine();
            ImGui::TextDisabled( "%s", std::format( "Machine '{}'", m_MachineNode ).c_str() );
        }
        if ( m_EditingMachine )
        {
            ImGui::SameLine();
            if ( ImGui::Button( "+ State" ) )
            {
                AddState();
            }
        }
        ImGui::SameLine();
        Graph::DrawViewButtons( ShownCanvas() );
        if ( const auto* cur = anim->GraphEvaluator ? anim->GraphEvaluator->CurrentState() : nullptr )
        {
            ImGui::SameLine();

            // ЖИВОЙ ПЕРЕХОД, а не только его исход — строка макета §8.2. Пока кроссфейд идёт, состояние
            // на экране («Run») не описывает того, что видит аниматор: поза в этот момент есть смесь
            // двух, и без второго имени и доли заголовок утверждает больше, чем знает.
            //
            // Три источника, и каждый знает ровно свою часть: откуда пришли — вычислитель графа (он
            // запоминает это там, где переход срабатывает); куда — он же; НАСКОЛЬКО — только Animator,
            // потому что длительность объявлена в графе, а прогресс ведут часы проигрывания.
            const float alpha = anim->Animator ? anim->Animator->BlendAlpha() : 0.0F;
            const auto* prev  = anim->GraphEvaluator->PreviousState();
            if ( alpha > 0.0F && prev != nullptr )
            {
                ImGui::TextDisabled( "| Live: %s " ICON_MDI_ARROW_RIGHT " %s  %.0f%%", prev->Name.c_str(),
                                     cur->Name.c_str(), alpha * 100.0F );
            }
            else
            {
                ImGui::TextDisabled( "| Active: %s", cur->Name.c_str() );
            }
        }

        // The window's ONE error channel — a save that failed, or an edit that reached no asset. It has to
        // be on screen, because the alternative is a log line nobody authoring a graph is reading.
        Graph::DrawStatusLine( m_Status, m_StatusIsError );

        // THE CANVAS IS NOT WRAPPED IN A CHILD WINDOW, and that is the fix to "a docked Anim Graph drew an
        // empty rectangle". See `Graph::DeferredFrameAll` for the measurement: a child sized exactly to
        // the canvas gives `imgui-node-editor`'s lazy first-frame init nowhere to put its throwaway dummy
        // widget, and the canvas is refused for that frame. The shader graph never had a child here and
        // survived by four pixels. It gets an explicit WIDTH instead, which is the only thing the child
        // was really doing.
        constexpr float kSideW = 300.0f;
        // The preview pane takes the left two fifths of what the side panel leaves (UE Persona's viewport
        // beside the graph); the canvas the rest.
        const float graphW   = std::max( 320.0f, ImGui::GetContentRegionAvail().x - kSideW );
        const float canvasW  = std::max( 160.0f, graphW );

        // WHAT IS WRONG WITH THIS GRAPH, DECIDED BY A UNIT WITH NO IMGUI IN IT. The clip list is handed
        // over as "Known" only when there was an Animator to ask: an entity whose skeleton has not been
        // resolved yet would otherwise have every one of its states reported as naming a missing clip,
        // for the frames before it is true.
        const G::ClipSet                   clips{ anim->Animator != nullptr && m_Library != nullptr, clipNames };
        const std::vector<G::GraphWarning> warnings = G::Validate( *anim->Graph, clips );

        const float stripH  = WarningStripHeight( warnings.size() );
        const float canvasH = std::max( 80.0f, ImGui::GetContentRegionAvail().y - stripH );
        if ( m_EditingMachine )
            DrawCanvas( *anim, canvasW, canvasH );
        else
            DrawPoseCanvas( *anim, canvasW, canvasH );

        ImGui::SameLine();
        ImGui::BeginGroup();
        constexpr float kPreviewH = 240.0f;
        DrawPreviewPane( 290.0f, kPreviewH );
        const float sideH = std::max( 80.0f, canvasH - kPreviewH - ImGui::GetStyle().ItemSpacing.y );
        // THE SAME HEIGHT THE CANVAS GOT (less the preview pane above it), and not `0` meaning "the rest of the
        // window". A height-0 child here reaches the bottom of the document, so it swallowed the space reserved
        // for the warning strip and the strip was laid out BELOW the visible area: computed every frame, drawn
        // nowhere. Found in the editor, on the frame that was supposed to photograph the strip -- which is the
        // whole argument for taking the frame.
        if ( m_EditingMachine )
            DrawSidePanel( *anim, clipNames, sideH );
        else
            DrawPoseSidePanel( *anim, clipNames, sideH );
        ImGui::EndGroup();

        DrawWarningStrip( *anim->Graph, warnings );
    }

    float AnimGraphPanel::WarningStripHeight( size_t count )
    {
        if ( count == 0 )
        {
            return 0.0f;
        }
        // Every finding is reachable — the strip SCROLLS rather than truncating. A strip that showed
        // "and 7 more" would be a control that hides a defect, which is the one thing a validator may
        // not do; a strip that grew to thirty lines would eat the canvas it is about.
        constexpr size_t kMaxVisibleLines = 3;
        const auto       lines            = static_cast<float>( std::min( count, kMaxVisibleLines ) );
        return ImGui::GetTextLineHeightWithSpacing() * lines + ImGui::GetStyle().ItemSpacing.y * 2.0f;
    }

    void AnimGraphPanel::DrawWarningStrip( const G::AnimGraph&                 graph,
                                           const std::vector<G::GraphWarning>& warnings )
    {
        if ( warnings.empty() )
        {
            return; // a graph with nothing wrong with it gets no strip at all, not an empty one
        }

        ImGui::Separator();
        ImGui::BeginChild( "##agWarnings", ImVec2( 0.0f, WarningStripHeight( warnings.size() ) ), false );
        ImGui::PushStyleColor( ImGuiCol_Text, ImVec4( 1.0f, 0.78f, 0.25f, 1.0f ) );
        for ( int i = 0; i < static_cast<int>( warnings.size() ); ++i )
        {
            const auto& warning = warnings[static_cast<size_t>( i )];
            ImGui::PushID( i );

            // ── THE LINE IS A CONTROL, AND UNTIL IT WAS, HALF OF EVERY FINDING WAS UNREADABLE ──────────
            //
            // `GraphWarning` has carried `State` and `Transition` since the validator landed and NOTHING
            // read them: the strip drew `Text` and stopped. So a reader told that «Run» names no clip
            // still had to find `Run` by eye on a canvas the whole of §8 exists to make readable at
            // thirty states -- which is the same as not being told, and it is the shape no frame can
            // show is missing, because what is missing is a reader for a field.
            //
            // Clicking selects the element on the canvas and moves the view to it, which ALSO puts it in
            // the side panel's inspector on the same frame: the state's clip picker, or the transition's
            // conditions. The distance from "what is wrong" to "the control that fixes it" is one click
            // rather than a search.
            // THE LINE IS COMPOSED ONCE AND MEASURED AS WHAT IS DRAWN. Measuring `warning.Text` while
            // drawing the icon plus two spaces in front of it is how a hit box ends up one line shorter
            // than its sentence: the icon is what pushes a borderline sentence onto a second line, and
            // the bottom line would then not be clickable while looking exactly as if it were.
            const std::string line     = std::string( ICON_MDI_ALERT "  " ) + warning.Text;
            const float       avail    = ImGui::GetContentRegionAvail().x;
            const ImVec2      textSize = ImGui::CalcTextSize( line.c_str(), nullptr, false, avail );
            const ImVec2      before   = ImGui::GetCursorPos();

            // SELECTABLE UNDER THE TEXT RATHER THAN AROUND IT, because `Selectable` does not wrap and
            // `TextWrapped` is not a control. Un-wrapped the sentence ran off the document's right edge
            // and the half that names the clip or the parameter -- the only actionable half -- was cut,
            // which is a warning that reports a problem without saying which one. Measured from the
            // editor: the first frame ever taken of this strip showed exactly that. So the hit box is
            // sized to the WRAPPED text and the text is drawn back over it.
            const bool clicked =
                 ImGui::Selectable( "##agw", false, ImGuiSelectableFlags_None, ImVec2( 0.0f, textSize.y ) );
            Utils::ImGuiUtilities::Tooltip( "Select this on the canvas" );

            const ImVec2 after = ImGui::GetCursorPos();
            ImGui::SetCursorPos( before );
            ImGui::TextWrapped( "%s", line.c_str() );
            // Back to where the Selectable left it, so a sentence that wrapped to two lines and a hit box
            // that was sized for two lines cannot advance the cursor by different amounts.
            ImGui::SetCursorPos( after );

            if ( clicked )
            {
                RevealWarning( graph, warning );
            }
            ImGui::PopID();
        }
        ImGui::PopStyleColor();
        ImGui::EndChild();
    }

    void AnimGraphPanel::RevealFinding( const G::GraphWarning& warning )
    {
        // RE-RESOLVED, not captured: the component can be gone by the time an entry built for the palette
        // is run, and a graph captured by reference would then be a dangling one.
        ECS::AnimationComponent* now = ResolveComponent();
        if ( now != nullptr && now->Graph )
        {
            // A finding about a state is revealed on the state machine's canvas; one about the pose graph
            // (no state) on the AnimGraph's.
            ShowPoseGraph( std::nullopt ); // findings are about the host graph and its Output Pose machine
            m_EditingMachine = !warning.State.empty();
            RevealWarning( *now->Graph, warning );
        }
    }

    void AnimGraphPanel::RevealWarning( const G::AnimGraph& graph, const G::GraphWarning& warning )
    {
        // WHICH ELEMENT, ASKED OF THE PLAN — the same seam every other "which thing is this" question in
        // this window goes through, and for the same reason: the nth transition of a state is not the nth
        // link out of it, because a transition to a name no state carries is drawn as no link at all.
        const Graph::WarningTarget target = Graph::WarningTargetOf( m_Canvas, graph, warning );
        if ( !target.Valid() )
        {
            return;
        }

        ed::SetCurrentEditor( m_Context );
        ed::ClearSelection();
        if ( target.Link != Graph::ElementId::Invalid )
        {
            ed::SelectLink( ed::LinkId( Graph::Raw( target.Link ) ) );
        }
        else
        {
            ed::SelectNode( ed::NodeId( Graph::Raw( target.Node ) ) );
        }
        ed::SetCurrentEditor( nullptr );

        // The SAME navigation the `Frame Sel` button runs, and not a second spelling of it: two ways to
        // move this view would be two behaviours to keep in step, and the button's own rule (an empty
        // selection frames everything) is the right one here too -- a selection this function failed to
        // make must not leave the reader staring at an empty rectangle.
        Graph::FrameSelection( m_Context );
    }

    bool AnimGraphPanel::DrawCommentLayer( std::vector<G::GraphComment>& comments, Graph::ElementIdMap& ids,
                                           const char* renamePopup )
    {
        bool changed = false;

        // `C`: a box around the selection (UE), or a default one at the mouse; drawn from the next frame on.
        if ( Graph::CommentKeyPressed() )
        {
            const Graph::CanvasRect box = Graph::NewCommentRect();
            (void)G::AddComment( comments, "Comment", box.X, box.Y, box.Width, box.Height );
            changed = true;
        }

        ids.BeginFrame();
        for ( G::GraphComment& comment : comments )
        {
            const Graph::Resolved id = ids.Resolve( Graph::ElementKind::Comment, std::to_string( comment.Id ) );
            changed |= Graph::DrawCommentBox( id.Id, id.Fresh, comment.Text, comment.X, comment.Y, comment.Width,
                                              comment.Height );
        }
        ids.EndFrame();

        // A double-click on a box's title renames it, in place (UE: the comment's title is edited on the node).
        bool openRename = false;
        if ( const ed::NodeId clicked = ed::GetDoubleClickedNode();
             clicked &&
             Graph::KindOf( static_cast<Graph::ElementId>( clicked.Get() ) ) == Graph::ElementKind::Comment )
            if ( const std::string* key = ids.KeyOf( static_cast<Graph::ElementId>( clicked.Get() ) ) )
            {
                // A comment's key is std::to_string of its id (the Resolve above), so it reads back.
                if ( const std::optional<uint32_t> id = Common::WholeIntegerFromText<uint32_t>( *key ) )
                {
                    m_RenamingComment = *id;
                    openRename        = true;
                }
            }

        ed::Suspend();
        if ( openRename )
            ImGui::OpenPopup( renamePopup );
        for ( G::GraphComment& comment : comments )
            if ( comment.Id == m_RenamingComment )
                changed |= Graph::CommentTextPopup( renamePopup, comment.Text );
        ed::Resume();
        return changed;
    }

    bool AnimGraphPanel::RemoveDeletedComment( std::vector<G::GraphComment>& comments,
                                               const Graph::ElementIdMap& ids, uint64_t deletedNode )
    {
        const std::string* key = ids.KeyOf( static_cast<Graph::ElementId>( deletedNode ) );
        if ( key == nullptr )
            return false;
        const std::optional<uint32_t> id = Common::WholeIntegerFromText<uint32_t>( *key );
        if ( !id )
            return false;
        return std::erase_if( comments, [value = *id]( const G::GraphComment& c ) { return c.Id == value; } ) > 0;
    }

    void AnimGraphPanel::DrawFind( Graph::FindPopup& find, const Graph::CanvasPlan& plan )
    {
        if ( Graph::FindKeyPressed() )
            find.Open();
        std::vector<std::string> names;
        names.reserve( plan.Nodes.size() );
        for ( const Graph::PlannedNode& node : plan.Nodes )
            names.push_back( node.Key );
        if ( const std::optional<size_t> picked = find.Draw( names ) )
            Graph::FocusNode( plan.Nodes[*picked].Id );
    }

    void AnimGraphPanel::DrawCanvas( ECS::AnimationComponent& anim, float width, float height )
    {
        auto&            graph   = *anim.Graph;
        G::StateMachine& machine = *ResolveMachine( graph ); // OnUIRender refused a graph without one
        bool  dirty = false;

        // EVERY ID ON THIS CANVAS, AND WHAT IT NAMES — decided before a single ImGui call, by a unit with
        // no ImGui in it. `NodeId( i ) = i + 1` used to live here.
        m_Canvas = Graph::PlanStateMachine( machine.States, m_Ids );

        // The size the canvas is actually drawn at, which is also what `DeferredFrameAll` waits to see
        // stop changing. Height 0 means "the rest of the window" to the node editor, so it is resolved
        // here rather than guessed at.
        const ImVec2 canvasSize( width, height );

        ed::SetCurrentEditor( m_Context );
        ed::Begin( "##animGraph", canvasSize );

        dirty |= DrawCommentLayer( machine.Comments, m_CommentIds, "##renameStateComment" );

        int activeIndex = -1;
        // The live evaluator runs the Output Pose's machine: another machine's state of the same name is not it.
        if ( &machine == G::OutputMachine( graph ) && anim.GraphEvaluator &&
             anim.GraphEvaluator->CurrentState() != nullptr )
        {
            const std::string& activeName = anim.GraphEvaluator->CurrentState()->Name;
            for ( int i = 0; i < static_cast<int>( machine.States.size() ); ++i )
                if ( machine.States[i].Name == activeName )
                {
                    activeIndex = i;
                    break;
                }
        }

        // --- State nodes ---
        for ( int i = 0; i < static_cast<int>( machine.States.size() ); ++i )
        {
            auto&                     s       = machine.States[i];
            const Graph::PlannedNode& planned = m_Canvas.Plan.Nodes[static_cast<size_t>( i )];

            Graph::PushNodePosition( planned );

            ed::BeginNode( ed::NodeId( Graph::Raw( planned.Id ) ) );

            const bool   isEntry  = ( machine.Entry == s.Name );
            const bool   isActive = ( i == activeIndex );
            const ImVec4 titleCol = isActive  ? ImVec4( 1.0f, 0.65f, 0.2f, 1.0f )
                                    : isEntry ? ImVec4( 0.4f, 0.85f, 1.0f, 1.0f )
                                              : ImVec4( 0.9f, 0.9f, 0.95f, 1.0f );
            ImGui::TextColored( titleCol, "%s%s", s.Name.c_str(), isEntry ? "  (entry)" : "" );
            ImGui::TextDisabled( "%s", s.Clip.empty() ? "<no clip>" : s.Clip.c_str() );

            ImGui::BeginGroup();
            ed::BeginPin( ed::PinId( Graph::Raw( m_Canvas.StateInPins[static_cast<size_t>( i )] ) ),
                          ed::PinKind::Input );
            ImGui::TextUnformatted( "-> in" );
            ed::EndPin();
            ImGui::EndGroup();

            ImGui::SameLine( 0.0f, 30.0f );

            ImGui::BeginGroup();
            ed::BeginPin( ed::PinId( Graph::Raw( m_Canvas.StateOutPins[static_cast<size_t>( i )] ) ),
                          ed::PinKind::Output );
            ImGui::TextUnformatted( "out ->" );
            ed::EndPin();
            ImGui::EndGroup();

            ed::EndNode();

            // Persist user drags back into the model, by ELEMENT and not by index. The canvas used to be
            // asked for `NodeId( i )` after a deletion had shifted every later state down one, so it
            // handed back the neighbour's position and this line wrote it into the wrong state.
            //
            // A DRAG IS AN EDIT TO THE FILE, and the `(void)` that used to stand here said otherwise.
            // `State.X/Y` are serialized into the .danimgraph (§7.2 names the drag as authoring them),
            // so a layout the user arranged and never saved is a layout that dies with the window, with
            // nothing on screen to say so. The fear behind the `(void)` — "merely looking at a graph
            // would ask to be saved" — is answered by the return value rather than by dropping it:
            // `PullNodePosition` is false unless the position actually MOVED, so an untouched graph
            // never dirties. Measured in the editor, not assumed: see the report's frame.
            dirty |= Graph::PullNodePosition( planned, s.X, s.Y );
        }

        // --- Transition links ---
        for ( const auto& link : m_Canvas.Plan.Links )
        {
            ed::Link( ed::LinkId( Graph::Raw( link.Id ) ), ed::PinId( link.FromPin ), ed::PinId( link.ToPin ),
                      ImVec4( 0.6f, 0.8f, 0.6f, 1.0f ), 2.0f );
        }

        // --- Create transitions by dragging out -> in ---
        if ( ed::BeginCreate() )
        {
            ed::PinId a, b;
            if ( ed::QueryNewLink( &a, &b ) && a && b )
            {
                const uint64_t pa  = a.Get();
                const uint64_t pb  = b.Get();
                int            src = Graph::StateOfOutPin( m_Canvas, pa );
                int            dst = Graph::StateOfInPin( m_Canvas, pb );
                if ( src < 0 && dst < 0 ) // dragged the other direction
                {
                    src = Graph::StateOfOutPin( m_Canvas, pb );
                    dst = Graph::StateOfInPin( m_Canvas, pa );
                }

                const bool valid = src >= 0 && dst >= 0 && src != dst;
                const bool dup =
                     valid &&
                     std::any_of( machine.States[src].Transitions.begin(), machine.States[src].Transitions.end(),
                                  [&]( const G::Transition& tr ) { return tr.To == machine.States[dst].Name; } );
                if ( !valid || dup )
                    ed::RejectNewItem( ImVec4( 1.0f, 0.4f, 0.4f, 1.0f ), 2.0f );
                else if ( ed::AcceptNewItem( ImVec4( 0.5f, 1.0f, 0.5f, 1.0f ), 3.0f ) )
                {
                    G::Transition tr;
                    tr.To = machine.States[dst].Name;
                    machine.States[src].Transitions.push_back( tr );
                    dirty = true;
                }
            }
        }
        ed::EndCreate();

        // --- Deletion ---
        if ( ed::BeginDelete() )
        {
            ed::LinkId dl;
            while ( ed::QueryDeletedLink( &dl ) )
            {
                if ( ed::AcceptDeletedItem() )
                {
                    // WHICH TRANSITION, ASKED OF THE PLAN. `( id - kLink ) / 4096` was an index pair
                    // decoded out of an id, so deleting one transition renumbered the rest and the next
                    // deletion took a different one than the user had selected.
                    const Graph::TransitionRef ref =
                         Graph::TransitionOfLink( m_Canvas, static_cast<Graph::ElementId>( dl.Get() ) );
                    if ( ref.Valid() )
                    {
                        auto& transitions = machine.States[ref.State].Transitions;
                        transitions.erase( transitions.begin() + ref.Index );
                        dirty = true;
                    }
                }
            }
            ed::NodeId dn;
            while ( ed::QueryDeletedNode( &dn ) )
            {
                if ( Graph::KindOf( static_cast<Graph::ElementId>( dn.Get() ) ) == Graph::ElementKind::Comment )
                {
                    if ( ed::AcceptDeletedItem() )
                        dirty |= RemoveDeletedComment( machine.Comments, m_CommentIds, dn.Get() );
                    continue;
                }
                if ( ed::AcceptDeletedItem() )
                {
                    const int ni = Graph::StateOfNode( m_Canvas, static_cast<Graph::ElementId>( dn.Get() ) );
                    if ( ni >= 0 )
                    {
                        const std::string gone = machine.States[ni].Name;
                        machine.States.erase( machine.States.begin() + ni );
                        for ( auto& st : machine.States )
                            std::erase_if( st.Transitions,
                                           [&]( const G::Transition& tr ) { return tr.To == gone; } );
                        if ( machine.Entry == gone )
                            machine.Entry = machine.States.empty() ? "" : machine.States.front().Name;
                        dirty = true;
                    }
                }
            }
        }
        ed::EndDelete();

        ed::Suspend();
        DrawFind( m_Find, m_Canvas.Plan );
        ed::Resume();

        ed::End();
        ed::SetCurrentEditor( nullptr );

        if ( m_FrameAll.Tick( canvasSize.x, canvasSize.y ) )
            Graph::FrameAll( m_Context );

        if ( dirty )
            MarkEdited();
    }

    void AnimGraphPanel::DrawSidePanel( ECS::AnimationComponent& anim, const std::vector<std::string>& clipNames,
                                        float height )
    {
        auto&            graph   = *anim.Graph;
        G::StateMachine& machine = *ResolveMachine( graph ); // OnUIRender refused a graph without one
        bool             dirty   = false;

        ImGui::BeginChild( "##agSide", ImVec2( 290.0f, height ), true );

        // ---- Parameters (authored: name, type, default) ----
        // THE LIVE VALUES ARE NOT HERE (07 §14.1). A graph instance's parameters belong to the component
        // that owns the evaluator, so they are drawn once, in Details ▸ Animation (AnimationComponentWidget),
        // as UE draws an Anim Instance's variables in the actor's Details and not in the graph window.
        ImGui::TextUnformatted( "Parameters" );
        for ( int i = 0; i < static_cast<int>( graph.Parameters.size() ); ++i )
        {
            auto&      p            = graph.Parameters[i];
            const auto declaredType = static_cast<G::ParamType>( p.Type );
            ImGui::PushID( i );
            ImGui::SetNextItemWidth( 90 );
            // InputText, NOT Property. `Property` is the two-COLUMN row helper: it prints the name with
            // TextUnformatted and calls NextColumn twice, so "##pn" — ImGui's "hide this label" spelling —
            // was drawn on screen as the literal text `##pn`, the NextColumn calls ran outside any columns
            // block, and its own PushItemWidth( -1 ) overrode the SetNextItemWidth( 90 ) one line above.
            // Three symptoms, one misuse. `InputText` takes the id AS the ImGui label, so `##` hides it the
            // way it is meant to. Reported from the editor by the owner; nothing here asserts that a row is
            // legible, which is why it survived.
            // EDITED THROUGH A COPY, AND COMMITTED BY `RenameParameter`. Writing straight into `p.Name`
            // is what made 07 §17.4: the name moved and every `Condition` naming it stayed behind, reading
            // 0.0 through the deliberately tolerant `Evaluator::GetFloat` and comparing against that — so
            // `Speed > 3` went permanently false and `Speed < 3` permanently TRUE, with nothing logged
            // either way. The state rename thirty lines below has carried its new name into `Entry` and
            // every `Transition::To` all along; this is the same job on the other half of the graph, and
            // it lives in `AnimGraphCanvasPlan` so a suite with no ImGui in it can mutate it.
            std::string typed = p.Name;
            if ( Utils::ImGuiUtilities::InputText( typed, "##pn" ) )
            {
                Graph::RenameParameter( graph, i, typed );
                dirty = true;
            }
            ImGui::SameLine();
            ImGui::SetNextItemWidth( TypeComboWidth() );
            dirty |= ImGui::Combo( "##pt", &p.Type, kTypeNames, IM_ARRAYSIZE( kTypeNames ) );
            ImGui::SameLine();
            if ( ImGui::SmallButton( "x" ) )
            {
                graph.Parameters.erase( graph.Parameters.begin() + i );
                dirty = true;
                ImGui::PopID();
                break;
            }

            // ── def, ON THE ROW BELOW ───────────────────────────────────────────────────────────────────
            //
            // `def` is AUTHORED: it is `Parameter::Default`, it travels into the .danimgraph, and
            // `Evaluator::Reset` / `SyncGraph` seed the live value from it.
            //
            // THE `def` CONTROL IS NEW, AND ITS ABSENCE WAS NOT COSMETIC (07 §3.1, §17.3). The field has
            // existed in the model and in the file format all along with nothing anywhere able to set
            // it, so every parameter of every shipped graph started at 0. For a `Speed > 3` condition
            // that means a built game's state machine cannot leave its entry state by any route except
            // exit-time — the one row in §8.3 marked "currently unreachable".
            ImGui::TextDisabled( "def" );
            ImGui::SameLine();
            ImGui::SetNextItemWidth( 70 );
            dirty |= DrawTypedValue( "##pd", declaredType, p.Default );
            ImGui::PopID();
        }
        if ( ImGui::SmallButton( "+ Parameter" ) )
            AddParameter();

        ImGui::Separator();

        // ---- Selected node / link editor ----
        ed::SetCurrentEditor( m_Context );
        ed::NodeId selNode;
        ed::LinkId selLink;
        const bool haveNode = ed::GetSelectedNodes( &selNode, 1 ) > 0;
        const bool haveLink = ed::GetSelectedLinks( &selLink, 1 ) > 0;
        ed::SetCurrentEditor( nullptr );

        if ( haveNode )
        {
            // WHICH STATE, ASKED OF THE PLAN. `selNode.Get() - 1` decoded an index out of an id, so after
            // a deletion the inspector edited the state next to the one that was highlighted.
            const int si = Graph::StateOfNode( m_Canvas, static_cast<Graph::ElementId>( selNode.Get() ) );
            if ( si >= 0 )
            {
                auto& s = machine.States[si];
                ImGui::TextUnformatted( "State" );
                const std::string oldName = s.Name;
                if ( Utils::ImGuiUtilities::Property( "Name", s.Name ) )
                {
                    // A RENAME THAT COLLIDES IS A STATE THAT DISAPPEARS: every reference in this graph
                    // resolves by name and takes the first match. Renaming to an occupied name is
                    // therefore answered with a free one rather than accepted silently.
                    s.Name = Graph::MakeUniqueStateName( machine.States, s.Name, si );
                    if ( machine.Entry == oldName )
                        machine.Entry = s.Name;
                    for ( auto& st : machine.States )
                        for ( auto& tr : st.Transitions )
                            if ( tr.To == oldName )
                                tr.To = s.Name;
                    dirty = true;
                }
                // A state plays ONE clip or ONE blend space of 1 or 2 axes (State::BlendSpace, Clip then empty):
                // switching carries the clip over as every sample's clip and back, so nothing authored is dropped.
                const char* kPlays[] = { "Clip", "Blend Space 1D", "Blend Space 2D" };
                int         plays    = s.BlendSpace ? static_cast<int>( s.BlendSpace->AxisParameters.size() ) : 0;
                ImGui::SetNextItemWidth( -1.0f );
                if ( ImGui::Combo( "##plays", &plays, kPlays, IM_ARRAYSIZE( kPlays ) ) )
                {
                    const std::string clip = s.BlendSpace ? ( s.BlendSpace->Space.Samples.empty()
                                                                   ? std::string()
                                                                   : s.BlendSpace->Space.Samples.front().Clip )
                                                          : s.Clip;
                    if ( plays == 0 )
                    {
                        s.Clip = clip;
                        s.BlendSpace.reset();
                    }
                    else
                    {
                        G::StateBlendSpace space;
                        space.Space = Graph::NewBlendSpaceSetup( static_cast<size_t>( plays ), clip );
                        // Each axis reads the next declared Float (none declared: named empty, the plan says so).
                        for ( const G::Parameter& p : graph.Parameters )
                            if ( static_cast<G::ParamType>( p.Type ) == G::ParamType::Float &&
                                 space.AxisParameters.size() < static_cast<size_t>( plays ) )
                                space.AxisParameters.push_back( p.Name );
                        space.AxisParameters.resize( static_cast<size_t>( plays ) );
                        s.BlendSpace = std::move( space );
                        s.Clip.clear();
                    }
                    dirty = true;
                }
                if ( s.BlendSpace )
                {
                    // The axes are named, not pins: a state has none. Only declared Floats are offered; the plan
                    // (PlanPoseGraph) states what is wrong with the setup, e.g. a sample outside its axis range.
                    ImGui::PushID( "stateBlendSpace" );
                    const char* kAxisLabels[] = { "X Axis", "Y Axis" };
                    for ( size_t a = 0; a < s.BlendSpace->AxisParameters.size() && a < 2; ++a )
                    {
                        std::string& axis = s.BlendSpace->AxisParameters[a];
                        if ( ImGui::BeginCombo( kAxisLabels[a], axis.empty() ? "<no parameter>" : axis.c_str() ) )
                        {
                            for ( const auto& p : graph.Parameters )
                                if ( static_cast<G::ParamType>( p.Type ) == G::ParamType::Float &&
                                     ImGui::Selectable( p.Name.c_str(), p.Name == axis ) )
                                {
                                    axis  = p.Name;
                                    dirty = true;
                                }
                            ImGui::EndCombo();
                        }
                    }
                    dirty |= Graph::DrawBlendSpaceSetup( s.BlendSpace->Space, clipNames ).Changed;
                    // The live run is the playing state's only (the animator's base stage).
                    const G::State* live = anim.GraphEvaluator ? anim.GraphEvaluator->CurrentState() : nullptr;
                    const Animation::Animator::BlendSpaceRun* run =
                         anim.Animator && live != nullptr && live->Name == s.Name
                              ? anim.Animator->GetStateBlendSpace()
                              : nullptr;
                    Graph::DrawBlendSpacePlot( s.BlendSpace->Space, run );
                    ImGui::PopID();
                }
                const char* preview = s.Clip.empty() ? "Select Clip" : s.Clip.c_str();
                if ( !s.BlendSpace && ImGui::BeginCombo( "Clip", preview ) )
                {
                    for ( const auto& name : clipNames )
                        if ( ImGui::Selectable( name.c_str(), s.Clip == name ) )
                        {
                            s.Clip = name;
                            dirty  = true;
                        }
                    ImGui::EndCombo();
                }
                dirty |= ImGui::Checkbox( "Loop", &s.Loop );
                ImGui::SameLine();
                ImGui::SetNextItemWidth( 80 );
                dirty |= ImGui::DragFloat( "Speed", &s.Speed, 0.01f, 0.0f, 5.0f );
                if ( machine.Entry != s.Name && ImGui::SmallButton( "Set as Entry" ) )
                {
                    machine.Entry = s.Name;
                    dirty       = true;
                }
            }
        }
        else if ( haveLink )
        {
            // Same question, same answer: the plan knows which transition this link is.
            const Graph::TransitionRef ref =
                 Graph::TransitionOfLink( m_Canvas, static_cast<Graph::ElementId>( selLink.Get() ) );
            if ( ref.Valid() )
            {
                const int si = ref.State;
                auto&     tr = machine.States[si].Transitions[ref.Index];
                ImGui::Text( "Transition %s -> %s", machine.States[si].Name.c_str(), tr.To.c_str() );
                ImGui::SetNextItemWidth( 90 );
                dirty |= ImGui::DragFloat( "Blend", &tr.Blend, 0.01f, 0.0f, 2.0f );
                ImGui::SetNextItemWidth( 140 );
                if ( ImGui::BeginCombo(
                          "Curve", ::Desert::Animation::AlphaBlendName(
                                        static_cast<::Desert::Animation::AlphaBlendOption>( tr.BlendCurve ) ) ) )
                {
                    for ( int option = 0; option < ::Desert::Animation::kAlphaBlendOptionCount; ++option )
                        if ( ImGui::Selectable(
                                  ::Desert::Animation::AlphaBlendName(
                                       static_cast<::Desert::Animation::AlphaBlendOption>( option ) ),
                                  option == tr.BlendCurve ) )
                        {
                            tr.BlendCurve = option;
                            dirty         = true;
                        }
                    ImGui::EndCombo();
                }
                dirty |= ImGui::Checkbox( "Can interrupt", &tr.CanInterrupt );
                dirty |= ImGui::Checkbox( "Exit time", &tr.HasExitTime );
                if ( tr.HasExitTime )
                {
                    ImGui::SameLine();
                    ImGui::SetNextItemWidth( 80 );
                    dirty |= ImGui::DragFloat( "##exit", &tr.ExitTime, 0.01f, 0.0f, 1.0f );
                }
                ImGui::TextDisabled( "Conditions (all must hold)" );
                for ( int ci = 0; ci < static_cast<int>( tr.Conditions.size() ); ++ci )
                {
                    auto& c = tr.Conditions[ci];
                    ImGui::PushID( ci );
                    ImGui::SetNextItemWidth( 85 );
                    const char* cp = c.Parameter.empty() ? "param" : c.Parameter.c_str();
                    if ( ImGui::BeginCombo( "##cp", cp ) )
                    {
                        for ( const auto& p : graph.Parameters )
                            if ( ImGui::Selectable( p.Name.c_str(), c.Parameter == p.Name ) )
                            {
                                c.Parameter = p.Name;
                                dirty       = true;
                            }
                        ImGui::EndCombo();
                    }
                    ImGui::SameLine();
                    ImGui::SetNextItemWidth( 60 );
                    dirty |= ImGui::Combo( "##co", &c.Op, kOpNames, IM_ARRAYSIZE( kOpNames ) );
                    const auto op = static_cast<G::CompareOp>( c.Op );
                    if ( op != G::CompareOp::IsTrue && op != G::CompareOp::IsFalse )
                    {
                        ImGui::SameLine();
                        ImGui::SetNextItemWidth( 55 );
                        dirty |= ImGui::DragFloat( "##cv", &c.Value, 0.05f );
                    }
                    ImGui::SameLine();
                    if ( ImGui::SmallButton( "x" ) )
                    {
                        tr.Conditions.erase( tr.Conditions.begin() + ci );
                        dirty = true;
                        ImGui::PopID();
                        break;
                    }
                    ImGui::PopID();
                }
                if ( ImGui::SmallButton( "+ Condition" ) )
                {
                    tr.Conditions.push_back( {} );
                    dirty = true;
                }
            }
        }
        else
        {
            ImGui::TextDisabled( "Select a state or transition to edit it.\nDrag out -> in to connect." );
        }

        ImGui::EndChild();

        if ( dirty )
            MarkEdited();
    }

    SubjectEditorRegistry::PathOpenOutcome RequestAnimGraphDocument( Assets::AssetManager*        assets,
                                                                     const std::string&           path,
                                                                     const SubjectEditorRegistry& editors )
    {
        using Outcome = SubjectEditorRegistry::PathOpenOutcome;
        std::error_code ec;
        if ( assets == nullptr || std::filesystem::path( path ).extension() != Assets::kAnimGraphExtension ||
             !std::filesystem::exists( path, ec ) )
            return Outcome::NotMine;

        auto asset = assets->FindByPath<Assets::AnimGraphAsset>( path );
        if ( !asset )
            asset = assets->CreateAsset<Assets::AnimGraphAsset>( path );
        if ( !asset )
        {
            LOG_ERROR( "[Assets] '{}' could not be registered as an anim graph — no Anim Graph window was opened.",
                       path );
            return Outcome::Failed;
        }
        if ( const auto loaded = asset->EnsureLoaded( *assets ); !loaded )
        {
            LOG_ERROR( "[Assets] '{}' would not load as an anim graph — no Anim Graph window was opened: {}", path,
                       loaded.GetError() );
            return Outcome::Failed;
        }
        const auto handle = asset->GetMetadata().Handle;
        if ( const auto opened = Core::RequestOpenAsset( assets->FindMetadataByHandle( handle ), handle, editors );
             !opened.IsSuccess() )
        {
            LOG_ERROR( "[Assets] '{}': {}", path, opened.GetError() );
            return Outcome::Failed;
        }
        return Outcome::Requested;
    }
} // namespace Desert::Editor

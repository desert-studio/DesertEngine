#include "TransformComponentWidget.hpp"
#include <Editor/Core/ImGuiUtilities.hpp>
#include <Editor/Core/Commands/SceneCommands.hpp>
#include <Editor/Panels/PropertyEditor/ComponentWidgetRegistry.hpp>
#include <Editor/Panels/PropertyEditor/PropertyEditorBuilder.hpp>

#include <Engine/ECS/TransformComponent.hpp>
#include <Engine/ECS/UUIDComponent.hpp>

#include <iterator>
#include <string_view>

namespace Desert::Editor
{
    namespace ImGui = ::ImGui;

    TransformComponentWidget::TransformComponentWidget() : IComponentWidget( "Transform" )
    {
    }

    namespace
    {
        // The pin key's owner for the three rows ("TransformComponent.Rotation"), like a reflected field's
        // "<Type>.<Field>"; the row names are the ones the panel shows.
        constexpr std::string_view kPinOwner = "TransformComponent";

        using Row = TransformComponentWidget::Row;
        constexpr Row kRows[] = { Row::Location, Row::Rotation, Row::Scale };

        // The row's shown name, which is also its pin key's row name: stated once for both.
        constexpr const char* RowName( Row row )
        {
            return row == Row::Location ? "Location" : row == Row::Rotation ? "Rotation" : "Scale";
        }

        // ONE Transform row: label, the shared [Reset][Pin] slots, the axis-coloured vector field. Drawn by
        // the component and by the pinned section alike, so a pinned copy is the row itself. ImGui edits a
        // COPY; the component is written once, through the one writer, only on a frame the row changed — an
        // idle panel never dirties the entity's render state.
        void DrawTransformRow( ECS::Entity& entity, TransformComponentWidget::Row row )
        {
            ECS::LocalTransform       transform = entity.GetComponent<ECS::TransformComponent>().GetLocal();
            const ECS::LocalTransform defaults{};

            const char* name    = RowName( row );
            const char* tooltip = "World position in centimetres";
            glm::vec3*  value   = &transform.Translation;
            glm::vec3   dflt    = defaults.Translation;
            if ( row == Row::Rotation )
            {
                tooltip = "Euler angles in degrees";
                value   = &transform.Rotation;
                dflt    = defaults.Rotation;
            }
            else if ( row == Row::Scale )
            {
                tooltip = "Multiplier per axis (1 = the mesh's own size)";
                value   = &transform.Scale;
                dflt    = defaults.Scale;
            }

            const bool differs = *value != dflt;
            ImGui::PushID( name );
            Utils::ImGuiUtilities::BeginPropertyRowLabel( name, tooltip, 0.0f, differs );
            const bool reset = PropertyEditorBuilder::DrawRowSlots( kPinOwner, name, name, differs );
            Utils::ImGuiUtilities::BeginPropertyRowValue();

            bool changed = false;
            if ( row == Row::Rotation )
            {
                // Stored in RADIANS (TransformComponent feeds glm::quat directly) but shown in degrees with
                // the degree sign, like UE and like the Sequencer's key editor — nobody authors radians.
                glm::vec3 degrees = glm::degrees( transform.Rotation );
                if ( Utils::ImGuiUtilities::VectorField( "rot", &degrees.x, 3, 0.5f, "%.1f\xc2\xb0" ) )
                {
                    transform.Rotation = glm::radians( degrees );
                    changed            = true;
                }
            }
            else if ( row == Row::Location )
                changed = Utils::ImGuiUtilities::VectorField( "loc", &transform.Translation.x, 3, 0.5f, "%.1f" );
            else
                changed = Utils::ImGuiUtilities::VectorField( "scale", &transform.Scale.x, 3, 0.01f, "%.3f" );
            Utils::ImGuiUtilities::EndPropertyRow();
            ImGui::PopID();

            if ( reset )
            {
                // The reset is an edit like a drag: written through the entity's one writer and recorded as
                // the same transform undo step the gizmo records.
                const ECS::LocalTransform old      = entity.GetComponent<ECS::TransformComponent>().GetLocal();
                ECS::LocalTransform       restored = old;
                ( row == Row::Location   ? restored.Translation
                  : row == Row::Rotation ? restored.Rotation
                                         : restored.Scale ) = dflt;
                entity.SetLocalTransform( restored );
                Commands::RecordTransformEdit( entity.GetComponent<ECS::UUIDComponent>().UUID, old.Translation,
                                               old.Rotation, old.Scale );
            }
            else if ( changed )
                entity.SetLocalTransform( transform );
        }
    } // namespace

    void TransformComponentWidget::Render( ECS::Entity& entity, ::Desert::Core::Scene* /*scene*/ )
    {
        // UE's three rows, on the panel's shared grid and with its own names: Location / Rotation /
        // Scale. The label column is the panel's, so the transform lines up with every other component
        // instead of owning a 100px column of its own, and its buttons sit in the same slots.
        Utils::ImGuiUtilities::ResetPropertyRows();
        for ( const Row row : kRows )
            DrawTransformRow( entity, row );
    }

    std::vector<ComponentEditorEntry::PinnableRow> TransformComponentWidget::PinnableRows()
    {
        std::vector<ComponentEditorEntry::PinnableRow> rows;
        rows.reserve( std::size( kRows ) );
        for ( const Row row : kRows )
            rows.push_back( { PropertyEditorBuilder::FieldKey( kPinOwner, RowName( row ) ),
                              [row]( ECS::Entity& entity ) { DrawTransformRow( entity, row ); } } );
        return rows;
    }

    namespace
    {
        // Registered by hand rather than through DESERT_REGISTER_CUSTOM_COMPONENT: the entry also carries the
        // rows the pinned section can repeat.
        const int s_TransformRegistration = ComponentWidgetRegistry::Get().Register(
             []
             {
                 ComponentEditorEntry entry = MakeCustomComponentEntry<ECS::TransformComponent>(
                      "Transform",
                      []( ECS::Entity& e, ::Desert::Core::Scene* s, const ComponentEditContext& )
                      { TransformComponentWidget().Render( e, s ); },
                      /*canRemove*/ false );
                 entry.PinnableRows = TransformComponentWidget::PinnableRows();
                 return entry;
             }() );
    } // namespace
} // namespace Desert::Editor
#pragma once

#include "IComponentWidget.hpp"
#include <Editor/Panels/PropertyEditor/ComponentWidgetRegistry.hpp>

#include <vector>

namespace Desert::Editor
{
    class TransformComponentWidget final : public IComponentWidget
    {
    public:
        // The three Details rows; each is pinnable on its own.
        enum class Row
        {
            Location,
            Rotation,
            Scale,
        };

        TransformComponentWidget();

        // The rows the pinned section can repeat, each drawn by the same function the component draws it with.
        static std::vector<ComponentEditorEntry::PinnableRow> PinnableRows();

        bool CanRemove() const override
        {
            return false;
        }

        void Render( ECS::Entity& entity, ::Desert::Core::Scene* scene = nullptr ) override;
    };
} // namespace Desert::Editor
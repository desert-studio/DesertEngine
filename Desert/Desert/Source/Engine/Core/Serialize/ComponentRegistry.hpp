#pragma once

#include <Engine/ECS/Entity.hpp>
#include <Engine/Reflection/ReflectionSerializer.hpp>

#include <Common/Json/Document.hpp>

#include <functional>
#include <string>
#include <vector>
#include <Engine/Assets/AssetManager.hpp>

namespace Desert::Assets
{
    class AssetManager;
}

namespace Desert::Core::Serialize
{
    // One registered component (de)serializer. The unifying mechanism behind entity serialization:
    // every serializable component contributes one of these instead of a hand-written branch in
    // EntitySerializer. Reflected components (light/camera data blocks) get an auto-generated handler
    // driven by the reflection registry; asset-bearing components (mesh/skybox) provide a custom handler
    // because they map asset handles <-> file paths, which reflection cannot know about.
    struct ComponentSerializer
    {
        std::string Key; // JSON key under the entity's "Components" object
        // The members this block's writer states whenever it has a value (its serialized struct's member
        // list, Common::Json::MemberNames). A save drops an old file's value under one of them that the
        // writer omitted (cleared to its default) instead of carrying it back as another build's key.
        // Empty = the block claims nothing, every unwritten member is carried.
        std::vector<std::string> DeclaredMembers;

        std::function<bool( ECS::Entity )>                                                   Has;
        std::function<Common::Json::Value( ECS::Entity, const Assets::AssetManager& )>       Serialize;
        // `block` carries its place in the scene ("Entities[id=4127].Light"); a wrong-typed value is appended to
        // `issues` with its full path and the caller reports the entity's issues in one line.
        std::function<void( ECS::Entity, const Common::Json::Node& block, const Assets::AssetManager&,
                            Common::Json::Issues& issues )>
             Deserialize;
    };

    // Process-wide table of component serializers, built once. Adding a new serializable component means
    // registering it here (see ComponentRegistry.cpp) — not editing EntitySerializer.
    class ComponentRegistry
    {
    public:
        static const ComponentRegistry& Get();

        // Registration order: the order a record's blocks are READ in (a block may rely on one registered
        // before it, e.g. a landscape tile on its root).
        const std::vector<ComponentSerializer>& All() const
        {
            return m_Serializers;
        }

        // The order a record's blocks are WRITTEN in: sorted by key, so the file does not depend on where a
        // serializer happens to be registered (or on the order the header tool generated a row in).
        [[nodiscard]] const std::vector<const ComponentSerializer*>& InFileOrder() const
        {
            return m_InFileOrder;
        }

    private:
        ComponentRegistry();

        void Register( ComponentSerializer serializer );
        void RegisterBuiltins();

        std::vector<ComponentSerializer>        m_Serializers;
        std::vector<const ComponentSerializer*> m_InFileOrder;
    };

    // The one place an AssetResolver is built (the invariant is stated on AssetResolver itself). Exposed
    // because SceneSettings is reflected like a component but is NOT one, so it is serialized straight
    // from SceneSerializer — and until this was exposed that call had no resolver, which meant the
    // scene's own asset handles (then the splash sprite, now DefaultPawn and its siblings) were the last
    // fields in the engine still written as a raw 64-bit number.
    Reflection::AssetResolver MakeAssetResolver( const Assets::AssetManager& mgr );

    // SaveMaterialComponentToJson / LoadMaterialComponentFromJson USED TO BE DECLARED HERE and are gone.
    // They were the "MVP" `.demat` writer from before a material became an ASSET: their own comment still
    // promised "full asset-system integration is a later milestone", and that milestone arrived —
    // Assets::MaterialData is the on-disk canon, SurfaceMaterialAsset reads it and MaterialService owns
    // it. Nothing had called either function for as long as that has been true.
    //
    // They are deleted rather than fixed because they were a SECOND, unreachable copy of the component
    // serializer twenty lines above — including its Path+Guid double write, which is what this change came
    // to remove. Repairing an unreachable copy leaves two paths, one of which no test can execute (§4.1).
} // namespace Desert::Core::Serialize

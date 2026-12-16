#include <Engine/Assets/AssetRootPin.hpp>
#include <Engine/Core/SceneAssetRoots.hpp>

#include <Engine/Core/Scene.hpp>
#include <Engine/Core/TextTemplate.hpp>

#include <Common/Core/Logger.hpp>
#include <Engine/Animation/AnimationLibrary.hpp>
#include <Engine/ECS/AnimationComponent.hpp>
#include <Engine/ECS/AudioSourceComponent.hpp>
#include <Engine/ECS/ControlRigComponent.hpp>
#include <Engine/Core/ModuleHooks.hpp>
#include <Engine/ECS/InstancedStaticMeshComponent.hpp>
#include <Engine/ECS/LevelSequenceComponent.hpp>
#include <Engine/ECS/MaterialComponent.hpp>
#include <Engine/ECS/PrefabComponent.hpp>
#include <Engine/ECS/RetargetComponent.hpp>
#include <Engine/ECS/SkinnedMeshComponent.hpp>
#include <Engine/ECS/SkyboxComponent.hpp>
#include <Engine/ECS/StaticMeshComponent.hpp>
#include <Engine/ECS/TextComponent.hpp>
#include <Engine/ECS/VolumetricCloudComponent.hpp>
#include <Engine/Input/EnhancedInputPlayerComponent.hpp>
#include <Engine/UI/Ecs/UIButtonComponent.hpp>
#include <Engine/UI/Ecs/UICanvasComponent.hpp>
#include <Engine/UI/Ecs/UIIconComponent.hpp>
#include <Engine/UI/Ecs/UIImageComponent.hpp>
#include <Engine/UI/Ecs/UIPanelComponent.hpp>
#include <Engine/UI/Ecs/UITextComponent2D.hpp>
#include <Engine/World/Foliage/FoliageComponent.hpp>
#include <Engine/Core/SceneSettings.hpp>
#include <Common/Json/Document.hpp>
#include <Common/Content/AssetEnvelope.hpp>
#include <Common/Content/AssetGuid.hpp>

namespace Desert::Core
{
    namespace
    {
        // The reason string a root carries. Built once per component kind rather than per entity: the set
        // holds the FIRST reason for a handle and a popular asset is named by hundreds of entities, so a
        // per-entity string would be hundreds of allocations to keep one of them.
        void MarkSlots( Assets::AssetRootSet& roots, const std::vector<Assets::AssetHandle>& slots,
                        const char* why )
        {
            for ( const Assets::AssetHandle& slot : slots )
                roots.Mark( slot, why );
        }
    } // namespace

    void CollectAssetRoots( Scene& scene, Assets::AssetRootSet& roots )
    {
        // A NON-const registry and plainly-spelled component types. The Scene is taken by reference for
        // that reason alone — nothing here writes. This engine's vendored entt does not accept `const T`
        // as a view argument (it asserts `is_same_v<const T, T>`), and its const-registry views require
        // exactly that spelling, so a read-only pass has to be written this way; every other read-only
        // walk in the engine is.
        auto& registry = scene.GetRegistry();

        // ── THE SCENE'S OWN SETTINGS ──────────────────────────────────────────────────────────────────
        // The loading screen's art, when this scene states its own: a travel INTO this scene shows it, and the
        // sweep after the load must not release what the next travel back paints. Named by {Guid, Path}; the root
        // is the GUID's handle (the one fold, Common::Content::HandleForGuid). An unset or unparsable GUID marks
        // nothing: the slot is empty, and a damaged GUID is the loader's to name, not the sweep's.
        if ( const Project::LoadingScreenOverride& loading = scene.GetSettings().LoadingScreen; loading.Override )
        {
            const auto markArt = [&roots]( const Project::LoadingArtRef& art, const char* why )
            {
                if ( art.Guid.empty() )
                    return;
                const auto guid = Common::Content::AssetGuidFromText( art.Guid );
                if ( guid.IsSuccess() )
                    roots.Mark( Common::AssetHandle( static_cast<uint64_t>(
                                     Common::Content::HandleForGuid( guid.GetValue() ) ) ),
                                why );
            };
            markArt( loading.Screen.Background, "the scene's loading-screen background" );
            markArt( loading.Screen.Logo, "the scene's loading-screen logo" );
        }
        // Play instantiates it when the button is pressed (Core::SpawnDefaultPawn), long after the scene-load
        // sweep: unrooted, the sweep released it and Play found a prefab with no entities.
        roots.Mark( scene.GetSettings().DefaultPawn, "the scene's Default Pawn" );
        // The same for the controller Play spawns once before the pawn (Core::SpawnPlayerController).
        roots.Mark( scene.GetSettings().PlayerController, "the scene's Player Controller" );

        // ── GEOMETRY ──────────────────────────────────────────────────────────────────────────────────
        //
        // The mesh AND its per-entity material slots. The slots are marked directly rather than reached
        // through the mesh's own default material list, because an entity may override them — and because
        // a mesh that is registered but not yet parsed cannot report its defaults at all (the evictor's
        // Expand deliberately reads no unloaded asset).
        for ( const auto entity : registry.view<ECS::StaticMeshComponent>() )
        {
            const auto& mesh = registry.get<ECS::StaticMeshComponent>( entity );
            roots.Mark( mesh.GetMeshHandle(), "a StaticMeshComponent draws it" );
            MarkSlots( roots, mesh.GetMaterialSlots(), "a StaticMeshComponent draws with it" );
        }

        for ( const auto entity : registry.view<ECS::SkinnedMeshComponent>() )
        {
            const auto& mesh = registry.get<ECS::SkinnedMeshComponent>( entity );
            roots.Mark( mesh.GetMeshHandle(), "a SkinnedMeshComponent draws it" );
            MarkSlots( roots, mesh.GetMaterialSlots(), "a SkinnedMeshComponent draws with it" );
        }

        for ( const auto entity : registry.view<ECS::InstancedStaticMeshComponent>() )
        {
            const auto& mesh = registry.get<ECS::InstancedStaticMeshComponent>( entity );
            roots.Mark( mesh.GetMeshHandle(), "an InstancedStaticMeshComponent draws it" );
            MarkSlots( roots, mesh.GetMaterialSlots(), "an InstancedStaticMeshComponent draws with it" );
        }

        // A cloud layer's material is read by VolumetricCloudRenderer every frame (ResolveOverrides); left out of
        // the roots it was released by the next sweep and parsed again INSIDE a frame — the thumbnail dome's
        // five `*_Clouds.demat` per Starter start (AL1-8b).
        for ( const auto entity : registry.view<ECS::VolumetricCloudComponent>() )
            roots.Mark( registry.get<ECS::VolumetricCloudComponent>( entity ).Data.Material,
                        "a VolumetricCloudComponent marches its medium with it" );

        // A generic shader material's texture overrides. `uint64_t` rather than AssetHandle in the
        // component, which is why this loop cannot be folded into the others.
        for ( const auto entity : registry.view<ECS::MaterialComponent>() )
        {
            for ( const auto& texture : registry.get<ECS::MaterialComponent>( entity ).GetTextures() )
                roots.Mark( Assets::AssetHandle( texture.TextureHandle ),
                            "a MaterialComponent overrides a texture slot with it" );
        }

        // ── THE WORLD ─────────────────────────────────────────────────────────────────────────────────
        for ( const auto entity : registry.view<ECS::SkyboxComponent>() )
            roots.Mark( registry.get<ECS::SkyboxComponent>( entity ).SkyboxHandle,
                        "a SkyboxComponent is the scene's environment" );

        for ( const auto entity : registry.view<ECS::PrefabComponent>() )
            roots.Mark( registry.get<ECS::PrefabComponent>( entity ).Prefab,
                        "a PrefabComponent was instantiated from it" );

        for ( const auto entity : registry.view<ECS::TextComponent>() )
            roots.Mark( registry.get<ECS::TextComponent>( entity ).Font,
                        "a world-space TextComponent is set in it" );

        // THE RIG IS A ROOT LIKE ANY OTHER SLOT. Nothing else names a `.derig` — a rig is named only by
        // an entity's ControlRigComponent — so without this row the first eviction sweep after a scene
        // load drops it, AnimationECSSystem finds a handle the manager has never heard of, and the
        // character silently poses from its clip alone. That is the shape the UI theme hit (Ю13) and the
        // one the string tables hit; it is cheaper to write the row than to debug the symptom.
        for ( const auto entity : registry.view<ECS::ControlRigComponent>() )
        {
            roots.Mark( registry.get<ECS::ControlRigComponent>( entity ).Data.Rig, "an entity is posed by it" );
        }

        // THE RETARGET IS A ROOT FOR THE RIG'S REASON AND BY THE SAME MECHANISM. Nothing else names a
        // `.retarget`. It is also the row that keeps the SOURCE rig alive: the source `SkeletonAsset` is
        // reachable only through `RetargetAsset`'s own dependency, exactly as a `.skeleton` is reachable
        // only through the `.skmesh` that names it, so dropping the retarget drops the rig behind it and
        // nothing can bring either back.
        // The feature modules' components name assets of their own (a destructible's `.dfrac`): each module marks
        // them (ModuleHooks.hpp, AssetRootWalker).
        for ( const Core::AssetRootWalker walk : Core::ModuleHooks().AssetRoots )
            walk( registry, roots );
        // A foliage entity names its type; the paint brush reads the numbers from it.
        for ( const auto entity : registry.view<ECS::FoliageComponent>() )
            roots.Mark( registry.get<ECS::FoliageComponent>( entity ).FoliageType,
                        "a foliage field is painted with it" );
        // The local player adds its mapping contexts when Play begins (UE: AddMappingContext at BeginPlay).
        for ( const auto entity : registry.view<ECS::EnhancedInputPlayerComponent>() )
            for ( const Assets::AssetHandle context :
                  registry.get<ECS::EnhancedInputPlayerComponent>( entity ).Data.Contexts )
                roots.Mark( context, "the local player maps its keys with it" );
        // A level sequence actor plays its `.dseq` (UE: ALevelSequenceActor::LevelSequenceAsset).
        for ( const auto entity : registry.view<ECS::LevelSequenceComponent>() )
            roots.Mark( registry.get<ECS::LevelSequenceComponent>( entity ).Sequence,
                        "a level sequence actor plays it" );

        for ( const auto entity : registry.view<ECS::RetargetComponent>() )
        {
            roots.Mark( registry.get<ECS::RetargetComponent>( entity ).Data.Retarget,
                        "an entity plays a foreign clip through it" );
        }

        // THE ANIM GRAPH IS A ROOT FOR THE RIG'S REASON AND BY THE SAME MECHANISM. Nothing else names a
        // `.danimgraph` — a graph is named only by an entity's AnimationComponent — so without this row the
        // first eviction sweep after a scene load drops it, AnimationECSSystem finds a handle the manager
        // has never heard of, and the character silently plays its single `CurrentClip` while the file says
        // it has a state machine. That is the shape the UI theme hit (Ю13), the string tables hit, and the
        // rig would have hit; it is cheaper to write the row than to debug the symptom a fourth time.
        for ( const auto entity : registry.view<ECS::AnimationComponent>() )
        {
            const auto& anim = registry.get<ECS::AnimationComponent>( entity );
            roots.Mark( anim.GraphAsset, "an entity is animated by it" );
            for ( const Assets::AssetHandle linked : anim.LinkedLayerGraphs )
                roots.Mark( linked, "its layers are linked on an animated entity" );
            // THE GRAPH'S CLIPS (UE: an AnimBP's hard references to its sequences). A graph names its clips by
            // name, so no asset edge reaches them: unmarked, every sweep released them, the state they belonged
            // to sampled nothing until the re-read landed, and the character stood in its bind pose
            // (PAWN-MANNEQUIN, netgm_local_sprint).
            if ( anim.ClipBindings )
                anim.ClipBindings->ForEachHeldClip(
                     [&roots]( const Common::UUID& clip )
                     { roots.Mark( clip, "an animated entity's graph plays it" ); } );
        }

        // ── THE INTERFACE ─────────────────────────────────────────────────────────────────────────────
        //
        // Every UI element that names an asset. They are separate components rather than one, so this is
        // one loop each; the census in Desert/Tests/Engine/AssetRoots is what keeps the list complete when
        // the eighth element type is added.
        for ( const auto entity : registry.view<ECS::UICanvasComponent>() )
        {
            const auto& canvas = registry.get<ECS::UICanvasComponent>( entity ).Data;
            roots.Mark( canvas.Sprite, "a UI canvas draws it as its background" );
            // THE THEME IS A ROOT LIKE ANY OTHER SLOT (Ю13). Without this row the evictor would drop a
            // theme that no OTHER asset names — nothing does; a theme is named only by a canvas — and the
            // whole interface would silently fall back to the elements' own colours mid-session, which
            // looks exactly like a theme system that stopped working.
            roots.Mark( canvas.Theme, "a UI canvas is themed by it" );
        }

        for ( const auto entity : registry.view<ECS::UIPanelComponent>() )
        {
            const auto& panel = registry.get<ECS::UIPanelComponent>( entity ).Data;
            roots.Mark( panel.Sprite, "a UI panel draws it" );
            roots.Mark( panel.Video, "a UI panel plays it" );
        }

        for ( const auto entity : registry.view<ECS::UIIconComponent>() )
            roots.Mark( registry.get<ECS::UIIconComponent>( entity ).Data.Icon, "a UI icon draws it" );

        for ( const auto entity : registry.view<ECS::UIImageComponent>() )
            roots.Mark( registry.get<ECS::UIImageComponent>( entity ).Data.Sprite, "a UI image draws it" );

        for ( const auto entity : registry.view<ECS::UITextComponent2D>() )
            roots.Mark( registry.get<ECS::UITextComponent2D>( entity ).Data.Font, "a UI label is set in it" );

        for ( const auto entity : registry.view<ECS::UIButtonComponent>() )
        {
            const auto& button = registry.get<ECS::UIButtonComponent>( entity ).Data;
            roots.Mark( button.Sprite, "a UI button draws it" );
            roots.Mark( button.HoverSprite, "a UI button draws it on hover" );
            roots.Mark( button.PressedSprite, "a UI button draws it while pressed" );
        }

        for ( const auto entity : registry.view<ECS::AudioSourceComponent>() )
            roots.Mark( registry.get<ECS::AudioSourceComponent>( entity ).Data.Sound, "an audio source plays it" );
    }

    Assets::AssetRootSet CollectAssetRootsFromLiveScenes()
    {
        Assets::AssetRootSet roots;

        // WHICH WORLDS ANSWERED, AND WITH HOW MUCH. Called only when a sweep is due, so this is one line
        // per eviction rather than one per frame — and it is the line that separates the two ways a small
        // root set happens: a genuinely small scene, and a walk that visited the wrong worlds. Without it
        // "17 roots, then 5 roots, same scene name" is unreadable, which is exactly the state the first
        // measured session left this in.
        // Open asset editors' subjects first: no scene names them (AssetRootPin).
        Assets::AssetRootPin::MarkAll( roots );

        static const TextTemplate kCensus(
             "AssetRootsCensus",
             "{% for s in scenes %}{% if not loop.first %}, {% endif %}'{{ s.name }}' (+{{ s.roots }}){% endfor %}"
             "{% if not scenes %}no live scene{% endif %}" );
        Common::Json::Value::Array census;
        for ( Scene* scene : Scene::LiveScenes() )
        {
            if ( scene == nullptr )
                continue;

            const std::size_t before = roots.Size();
            CollectAssetRoots( *scene, roots );

            census.emplace_back( Common::Json::ObjectBuilder()
                                      .Set( "name", scene->GetSceneName() )
                                      .Set( "roots", roots.Size() - before )
                                      .Build() );
        }

        LOG_INFO( "[Assets] roots: {} live scene(s) named {} asset(s) -- {}", Scene::LiveScenes().size(),
                  roots.Size(),
                  kCensus.RenderOrLog(
                       Common::Json::Value( Common::Json::ObjectBuilder()
                                                 .Set( "scenes", Common::Json::Value( std::move( census ) ) )
                                                 .Build() ) ) );

        return roots;
    }

} // namespace Desert::Core

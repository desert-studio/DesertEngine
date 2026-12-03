#pragma once

// THE LOADERS THE EDITOR HAD, PER WORLD (WP19-REST, WP-LOADER-ADAPTERS) - UE's
// UWorldPartitionEditorPerProjectUserSettings (EditorLoadedRegions, EditorLoadedLocationVolumes, kept per user and
// per map in Saved/Config, and loaded again when the map opens): rectangles, Location Volumes, entity lists, pins.
//
// The user's state, not the world's: it lives in <Project>/Saved/Config/WorldPartitionEditor.json, beside the
// editor layout, and never in the scene files (two people editing one world hold different regions). A world is
// keyed by its scene path relative to the project folder, so a project moved as a whole keeps its regions.
//
// Written by the World Partition panel after every region change that succeeded, and into another project by a
// migrate that copied the world (CarryTo); read by the editor's open (SceneFiles::OpenScene →
// EditorRegions::ReadForOpen).

#include <Engine/Core/Serialize/EditorRegions.hpp>

#include <Common/Core/ResultStr.hpp>

#include <filesystem>

namespace Desert::Editor::EditorLoadedRegions
{
    // What the editor held of the world at @p scene when its regions last changed. A world never changed (or no
    // file yet) holds nothing besides its always-loaded part. Refused, naming the file, when the file exists and
    // cannot be read or parsed.
    [[nodiscard]] Common::ResultStr<::Desert::Core::EditorRegions::HeldRegions>
    Remembered( const std::filesystem::path& scene );

    // Records @p held as what the editor holds of the world at @p scene. Refused, naming the file, when it
    // cannot be read or written; the file on disk is then as it was.
    [[nodiscard]] Common::BoolResultStr Remember( const std::filesystem::path&                      scene,
                                                  const ::Desert::Core::EditorRegions::HeldRegions& held );

    // A MIGRATED WORLD ARRIVES WITH THIS USER'S LOADERS OF IT (ASSET-MIGRATE): the same user, who saw the world
    // at @p scene (in the open project) with these regions, opens its copy at @p targetScene in the project at
    // @p targetProjectDir with them, not with its always-loaded part alone (the world's entity files travel; the
    // loaders are what selects which of them the editor reads). The entry is copied, rekeyed to the target's
    // folder, only when the target's file states nothing for that world: the user's own state there wins. True
    // when an entry was written; false when this project holds none for @p scene or the target already does.
    // Refused, naming the file, when either file cannot be read or the target's cannot be written.
    [[nodiscard]] Common::ResultStr<bool> CarryTo( const std::filesystem::path& scene,
                                                   const std::filesystem::path& targetScene,
                                                   const std::filesystem::path& targetProjectDir );
} // namespace Desert::Editor::EditorLoadedRegions

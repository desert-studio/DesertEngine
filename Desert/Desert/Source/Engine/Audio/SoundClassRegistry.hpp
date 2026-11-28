#pragma once

#include <Engine/Assets/AssetManager.hpp>
#include <Engine/Assets/DataAsset.hpp>

#include <Audio/AudioMix.hpp>
#include <Common/Core/ResultStr.hpp>
#include <Common/Core/Subsystems/SubsystemCollection.hpp>

#include <cstdint>
#include <vector>

namespace Desert::Audio
{
    // THE PROJECT'S SOUND CLASS SET: every `.dasset` of Type SoundClassDef, handed to AudioMix as one class
    // set. Engine tier: one per process, constructed with the engine (it registers the payload type then, so
    // the first parse of a class asset finds it). Load runs once per host right after the content registry
    // is read (Assets::LoadSoundClasses); Refresh reruns it only when a class asset reloaded.
    class SoundClassRegistry
    {
        DESERT_SUBSYSTEM( Engine )

    public:
        SoundClassRegistry();
        SoundClassRegistry( const SoundClassRegistry& )            = delete;
        SoundClassRegistry& operator=( const SoundClassRegistry& ) = delete;
        SoundClassRegistry( SoundClassRegistry&& )                 = delete;
        SoundClassRegistry& operator=( SoundClassRegistry&& )      = delete;

        // Loads every DataAsset row of the content registry, keeps the SoundClassDef ones and replaces the
        // mix's class set with them. Refused, naming the file or GUID: a Parent that is no class asset of the
        // set, a set AudioMix refuses, and an AudioSettings.json whose DefaultClass / MediaClass is not in it.
        [[nodiscard]] Common::BoolResultStr Load( Assets::AssetManager& manager );

        // Load again when any class asset of the last set reloaded (its Revision moved); otherwise nothing.
        [[nodiscard]] Common::BoolResultStr Refresh( Assets::AssetManager& manager );

        // The table's classes as of the last accepted Load; null GUIDs before it.
        [[nodiscard]] const SoundClassId& DefaultClass() const
        {
            return m_DefaultClass;
        }
        [[nodiscard]] const SoundClassId& MediaClass() const
        {
            return m_MediaClass;
        }

    private:
        struct LoadedClass
        {
            Assets::Asset<Assets::DataAsset> Asset;
            uint64_t                         Revision = 0;
        };

        std::vector<LoadedClass> m_Loaded;
        SoundClassId             m_DefaultClass;
        SoundClassId             m_MediaClass;
    };
} // namespace Desert::Audio

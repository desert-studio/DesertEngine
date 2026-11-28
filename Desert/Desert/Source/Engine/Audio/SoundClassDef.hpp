#pragma once

#include <Engine/Assets/Common.hpp>

#include <CoreReflection/ReflectionMacros.hpp>

namespace Desert::Audio
{
    // THE PAYLOAD OF A SOUND CLASS ASSET (UE USoundClass): a `.dasset` of Type `SoundClassDef`. The class's
    // identity is the asset's GUID; SoundClassRegistry turns every such asset of the project into one
    // AudioMix::SoundClassDesc. Volume and Pitch multiply down the Parent chain.
    struct SoundClassDef
    {
        REFLECT()

        // Another SoundClassDef asset; unset = a root class.
        PROPERTY( DisplayName( "Parent" ), Asset<DataAsset> )
        Assets::AssetHandle Parent;

        PROPERTY( DisplayName( "Volume" ), Range( 0.0f, 4.0f ) )
        float Volume = 1.0f;

        PROPERTY( DisplayName( "Pitch" ), Range( 0.1f, 4.0f ) )
        float Pitch = 1.0f;
    };
} // namespace Desert::Audio

#pragma once

// A WATER BODY (UE: AWaterBodyOcean / UWaterBodyOceanComponent). The entity's world position is the ocean's
// plane height and its WaveOrigin; its `.dwaves` wave set gives the shared Gerstner waves. Physics gathers
// every body each step into Water::WaterSubsystem (ECS/System/WaterBodyGather.hpp), which answers the
// water queries buoyancy, swimming and scripts ask (UE QueryWaterInfoClosestToWorldLocation).

#include <Engine/Assets/Common.hpp>
#include <CoreReflection/ReflectionMacros.hpp>

#include <Water/Public/WaterIce.hpp>
#include <Water/Public/WaterRiver.hpp>
#include <Water/Public/WaterShoreField.hpp> // kRiverDefaultDepthCm

#include <glm/vec2.hpp>

#include <span>
#include <vector>

namespace Desert::ECS
{
    struct WaterBodyData
    {
        REFLECT()

        // An ocean's only (UE IsWaveSupported: a river has no waves of its own; at its mouth it carries the waves of
        // the ocean it enters, Water::RiverMouth).
        PROPERTY( DisplayName( "Water Waves" ), Category( "Wave" ), Summary, Asset<WaterWavesAsset>,
                  EditCondition( "Type == Ocean" ),
                  Tooltip( "The wave set of this body (UE WaterWaves) — drag a .dwaves from the Content "
                           "Browser. An empty slot is a flat ocean; a set that cannot be read is refused at "
                           "Play by name." ) )
        Assets::AssetHandle WaterWaves;

        PROPERTY( DisplayName( "Ocean Extents" ), Category( "Water" ), Length, EditCondition( "Type == Ocean" ),
                  Tooltip( "The footprint of the ocean around the entity, X by Z (UE OceanExtents). A point "
                           "outside it is not in this body." ) )
        glm::vec2 OceanExtents{ 51200.0f, 51200.0f };

        PROPERTY( DisplayName( "Water Material" ), Category( "Rendering" ), Summary, Asset<MaterialAsset>,
                  Role( WaterMaterial ),
                  Tooltip( "The look of this body (UE UWaterBodyComponent::WaterMaterial): a .demat of a "
                           "SingleLayerWater-domain shader - its scattering, absorption, phase and ripple "
                           "maps. Empty draws no water; a material of another domain is refused by name." ) )
        Assets::AssetHandle WaterMaterial;

        // WATER-RIVERS-FFT R4: added with defaults (a body without them is the ocean it always was), no migration.
        PROPERTY( DisplayName( "Body Type" ), Category( "Water" ), Summary,
                  Tooltip( "Ocean: the footprint Ocean Extents around the entity. River: a ribbon River Width wide "
                           "along River Spline, flowing from its first point to its last (UE AWaterBodyRiver); "
                           "where a river overlaps an ocean the river's surface is drawn." ) )
        Water::WaterBodyType Type = Water::WaterBodyType::Ocean;

        // x, y, z per point, flat: the reflection serializes a vector of scalars (a std::vector<glm::vec3> field
        // is not a container to it - VolumeComponent::HullPoints). Relative to the entity's location.
        PROPERTY( DisplayName( "River Spline" ), Category( "River" ), Advanced, Length,
                  EditCondition( "Type == River" ),
                  Tooltip( "The river's centre line, x y z per point relative to the entity, cm; the water flows "
                           "from the first point to the last. Fewer than two points draw no river." ) )
        std::vector<float> RiverSpline;

        PROPERTY( DisplayName( "River Width" ), Category( "River" ), Length, Range( 1.0f, 1000000.0f ),
                  EditCondition( "Type == River" ),
                  Tooltip( "The river's width across its spline, cm (UE the spline's RiverWidth)." ) )
        float RiverWidth = 800.0f;

        // WATER-RIVER-CHANNEL (v5): the river owns its channel (UE WaterSplineMetadata Depth). The shore field's bake
        // (Water::BakeWaterShoreField) lowers the ground under the ribbon to the surface - this depth and raises a
        // bank beside it where no landscape stands, so the flow solve has a bed and shores under every river.
        PROPERTY( DisplayName( "River Depth" ), Category( "River" ), Length, Range( 1.0f, 10000.0f ),
                  EditCondition( "Type == River" ),
                  Tooltip( "The depth of the river's channel on its centre line, cm (UE the spline's Depth); the bed "
                           "rises to the surface at the banks." ) )
        float RiverDepth = Water::kRiverDefaultDepthCm;

        PROPERTY( DisplayName( "River Flow Speed" ), Category( "River" ), Range( 0.0f, 10000.0f ),
                  EditCondition( "Type == River" ),
                  Tooltip( "The surface speed on the centre line, cm/s (UE WaterVelocity); it eases to still "
                           "water at the banks." ) )
        float RiverFlowSpeed = 150.0f;

        PROPERTY( DisplayName( "River Flow Period" ), Category( "River" ), Range( 0.05f, 60.0f ),
                  EditCondition( "Type == River" ),
                  Tooltip( "The two-phase flow's period, s: how long one ripple texture is advected before it "
                           "cross-fades to the other phase. Shorter stretches less, longer pulses less." ) )
        float RiverFlowPeriod = 1.0f;

        // The effects of each of the river's falls, played by the code as transient entities
        // (Water/WaterFallEffects) where the fall lands (Water::FallPlunge): as wide as the fall and its boil
        // (User.Extent), as dense and loud as the water lands fast. Empty = none. The boil's foam is the water's
        // own foam field (WaterFoamUpdate), not an effect.
        PROPERTY( DisplayName( "Fall Spray" ), Category( "River" ), Asset<VFXSystemAsset>,
                  EditCondition( "Type == River" ), Tooltip( "The .dfx of the drops a fall throws up" ) )
        Assets::AssetHandle FallSpray;
        PROPERTY( DisplayName( "Fall Mist" ), Category( "River" ), Asset<VFXSystemAsset>,
                  EditCondition( "Type == River" ), Tooltip( "The .dfx of the mist off a fall" ) )
        Assets::AssetHandle FallMist;
        PROPERTY( DisplayName( "Fall Sound" ), Category( "River" ), Asset<SoundAsset>,
                  EditCondition( "Type == River" ),
                  Tooltip( "The looping sound of each of the river's falls, played at the point of the sheet nearest "
                           "the listener, as loud as the water lands fast. Empty = silent." ) )
        Assets::AssetHandle FallSound;

        // WATER-NEXTGEN (v4): the liquid this body is, read by every BuoyancyComponent's pontoons in it and by
        // the surface (its viscosity damps the ripples). A preset asset (Water::WaterLiquid), resolved once per
        // world by ECS::LiquidOfBody - the one source of the density and drag a body floats by.
        PROPERTY( DisplayName( "Liquid" ), Category( "Fluid" ), Summary, Asset<WaterLiquidAsset>,
                  Tooltip( "The liquid of this body - drag a .deliquid from the Content Browser (Water, Oil, "
                           "Honey...): its density floats the bodies in it, its drag pulls them along, its "
                           "viscosity damps the ripples. An empty slot is fresh water (1000 kg/m^3, 1 mPa*s); a "
                           "liquid that cannot be read is refused by name and the body is left out." ) )
        Assets::AssetHandle Liquid;

        // WATER-NEXTGEN (v4): the ice over this body (Water::WaterIceAt is the one mask rule; Coverage 0 = none).
        PROPERTY( DisplayName( "Ice" ), Category( "Ice" ),
                  Tooltip( "Ice over this body: grows from the shore with Coverage and breaks into floes." ) )
        Water::WaterIceData Ice;
    };

    /// @p data's RiverSpline as points (a view of the flat floats; a trailing partial triple is ignored).
    [[nodiscard]] inline std::span<const glm::vec3> RiverPointsOf( const WaterBodyData& data ) noexcept
    {
        static_assert( sizeof( glm::vec3 ) == 3 * sizeof( float ) );
        return { reinterpret_cast<const glm::vec3*>( data.RiverSpline.data() ), data.RiverSpline.size() / 3 };
    }

    struct WaterBodyComponent
    {
        COMPONENT( Key( "WaterBody" ), Block( Data ), Run( SkyAndAtmosphere ), Version( 5 ) )
        WaterBodyData Data;
    };
} // namespace Desert::ECS

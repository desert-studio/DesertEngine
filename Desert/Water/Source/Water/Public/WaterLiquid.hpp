#pragma once
// CONTRACT (WATER-NEXTGEN, shared with FLUID-NEXTGEN): what a liquid IS. One value type; a body (WaterBodyData), a
// fluid volume (FluidSim) and the buoyancy step all read it, nobody copies its fields. The preset is the asset
// (WaterLiquidAsset, package A); this header names one asset by handle (EntrySplash) and carries no registry and
// no renderer type.
#include <Common/Core/AssetHandle.hpp>

#include <cstdint>

namespace Desert::Water
{
    struct WaterLiquid
    {
        float DensityKgM3    = 1000.0f; // buoyancy: displaced mass = DensityKgM3 * submerged volume
        float ViscosityMPaS  = 1.0f;    // dynamic viscosity, water at 20 C = 1; oil ~ 80, honey ~ 10000
        float DragPerSecond  = 1.5f;    // -Drag * displaced mass * relative velocity (the old WaterBodyData::Drag)
        float FreezeCelsius  = 0.0f;    // the liquid freezes at or below it
        float IceDensityKgM3 = 917.0f;  // of its ice: a floe's draft share = IceDensityKgM3 / DensityKgM3
        // The VFX system (`.dfx`, Loop false) a body throws as a crown when it enters this liquid (WaterImpactEffects);
        // null = no crown. Written in the file as the system's handle; its GUID is the file's one Dependency.
        Common::AssetHandle EntrySplash;
    };

    // The decay per second of a surface wave of wavenumber k (1/cm) in this liquid: 2 * nu * k^2, nu in cm^2/s.
    // Rings and FFT ripples are multiplied by exp(-rate * seconds); swell is untouched (its k is tiny).
    [[nodiscard]] constexpr float ViscousDecayPerSecond( const WaterLiquid& liquid, const float waveNumberPerCm ) noexcept
    {
        const float nuCm2PerS = ( liquid.ViscosityMPaS * 0.001f ) / liquid.DensityKgM3 * 1.0e4f;
        return 2.0f * nuCm2PerS * waveNumberPerCm * waveNumberPerCm;
    }
} // namespace Desert::Water

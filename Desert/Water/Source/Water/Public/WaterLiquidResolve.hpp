#pragma once
// CONTRACT (WATER-NEXTGEN): the ONE resolution of a body's liquid slot to its value. Physics (WaterBodyGather,
// package A) and the render collector (WaterZoneECSSystem, package B) both call it; nobody loads a .deliquid itself.
// Implemented by package A in Private/WaterLiquidAsset.cpp over the per-world cache it keeps in the registry context
// (refreshed serially in the module's Prepares step), so the call touches no asset manager and is safe from a
// parallel collector.
#include <Water/Public/WaterLiquid.hpp>

#include <Engine/Assets/Common.hpp>

#include <Common/Core/Entt.hpp>

#include <optional>

namespace Desert::ECS
{
    // @p liquid is WaterBodyData::Liquid. An empty slot is fresh water (WaterLiquid{}). A slot whose asset was
    // refused (missing, unreadable, no asset manager in this world) is nullopt: the refusal was logged once by name
    // where it happened, and the caller leaves the body out (no buoyancy in it, not drawn) - never a default liquid.
    [[nodiscard]] std::optional<Water::WaterLiquid> LiquidOfBody( const entt::registry& world,
                                                                  const Assets::AssetHandle& liquid );
} // namespace Desert::ECS

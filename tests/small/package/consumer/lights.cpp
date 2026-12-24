#include <type_traits>
#include <utility>

#include <GraphicsEngine/ecs/world.h>
#include <GraphicsEngine/lib/common/schema_codec.h>
#include <GraphicsEngine/lib/common/type_registry.h>
#include <GraphicsEngine/renderer/light_components.h>

static_assert(!std::is_aggregate_v<NRenderer::DirectionalLightComponent>);
static_assert(!std::is_aggregate_v<NRenderer::PointLightComponent>);
static_assert(!std::is_aggregate_v<NRenderer::SpotLightComponent>);
static_assert(!std::is_aggregate_v<NRenderer::AreaLightComponent>);
static_assert(std::is_default_constructible_v<NRenderer::DirectionalLightComponent>);
static_assert(std::is_default_constructible_v<NRenderer::PointLightComponent>);
static_assert(std::is_default_constructible_v<NRenderer::SpotLightComponent>);
static_assert(std::is_default_constructible_v<NRenderer::AreaLightComponent>);
static_assert(std::is_nothrow_copy_constructible_v<NRenderer::DirectionalLightComponent>);
static_assert(std::is_nothrow_copy_constructible_v<NRenderer::PointLightComponent>);
static_assert(std::is_nothrow_copy_constructible_v<NRenderer::SpotLightComponent>);
static_assert(std::is_nothrow_copy_constructible_v<NRenderer::AreaLightComponent>);
static_assert(std::is_nothrow_move_constructible_v<NRenderer::DirectionalLightComponent>);
static_assert(std::is_nothrow_move_constructible_v<NRenderer::PointLightComponent>);
static_assert(std::is_nothrow_move_constructible_v<NRenderer::SpotLightComponent>);
static_assert(std::is_nothrow_move_constructible_v<NRenderer::AreaLightComponent>);

int main() {
    NCommon::TypeRegistry metadata;
    NRenderer::RegisterLightComponents(metadata);
    metadata.Freeze();
    const auto catalog = NCommon::CodecCatalog::Create(metadata, NRenderer::MakeLightCodecSchemas());
    if (!catalog) {
        return 1;
    }

    NRenderer::DirectionalLightComponent directional;
    NRenderer::PointLightComponent point;
    NRenderer::SpotLightComponent spot;
    NRenderer::AreaLightComponent area;
    if (!NRenderer::DirectionalLightComponent::Create({}) ||
        !NRenderer::PointLightComponent::Create({}) ||
        !NRenderer::SpotLightComponent::Create({}) ||
        !NRenderer::AreaLightComponent::Create({})) {
        return 2;
    }
    NRenderer::DirectionalLightComponent directionalMoved{std::move(directional)};
    NRenderer::PointLightComponent pointMoved{std::move(point)};
    NRenderer::AreaLightComponent areaMoved{std::move(area)};
    (void)directionalMoved;
    (void)pointMoved;
    (void)areaMoved;
    if (!spot.TrySetAngles(0.6F, 0.8F)) {
        return 2;
    }
    const NRenderer::SpotLightSettings before = spot.GetSettings();
    if (spot.TrySetAngles(0.9F, 0.7F) || spot.GetSettings().InnerAngleRadians != before.InnerAngleRadians ||
        spot.GetSettings().OuterAngleRadians != before.OuterAngleRadians) {
        return 3;
    }
    NRenderer::SpotLightComponent copied{spot};
    NRenderer::SpotLightComponent moved{std::move(copied)};
    NEcs::World world;
    const NEcs::Entity entity = world.CreateEntity();
    NRenderer::SpotLightComponent& stored = world.AddComponent<NRenderer::SpotLightComponent>(entity, moved);
    return stored.GetSettings().OuterAngleRadians == 0.8F ? 0 : 4;
}

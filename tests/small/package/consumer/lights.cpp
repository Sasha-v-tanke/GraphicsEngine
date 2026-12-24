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
static_assert(std::is_nothrow_move_assignable_v<NRenderer::DirectionalLightComponent>);
static_assert(std::is_nothrow_move_assignable_v<NRenderer::PointLightComponent>);
static_assert(std::is_nothrow_move_assignable_v<NRenderer::SpotLightComponent>);
static_assert(std::is_nothrow_move_assignable_v<NRenderer::AreaLightComponent>);
static_assert(std::is_trivially_copyable_v<NRenderer::DirectionalLightComponent>);
static_assert(std::is_trivially_copyable_v<NRenderer::PointLightComponent>);
static_assert(std::is_trivially_copyable_v<NRenderer::SpotLightComponent>);
static_assert(std::is_trivially_copyable_v<NRenderer::AreaLightComponent>);

int main() {
    NCommon::TypeRegistry metadata;
    NRenderer::RegisterLightComponents(metadata);
    metadata.Freeze();
    const auto catalog = NCommon::CodecCatalog::Create(metadata, NRenderer::MakeLightCodecSchemas());
    if (!catalog) {
        return 1;
    }

    NRenderer::DirectionalLightSettings directionalSettings;
    directionalSettings.IlluminanceLux = 125.0F;
    directionalSettings.Common.LinearColor = {0.2F, 0.4F, 0.6F};
    NRenderer::PointLightSettings pointSettings;
    pointSettings.LuminousIntensityCandela = 75.0F;
    pointSettings.RangeMeters = 45.0F;
    NRenderer::SpotLightSettings spotSettings;
    spotSettings.LuminousIntensityCandela = 90.0F;
    spotSettings.RangeMeters = 60.0F;
    spotSettings.InnerAngleRadians = 0.25F;
    spotSettings.OuterAngleRadians = 0.5F;
    NRenderer::AreaLightSettings areaSettings;
    areaSettings.LuminanceNits = 150.0F;
    areaSettings.Shape = NRenderer::EAreaLightShape::DISK;
    areaSettings.WidthMeters = 4.0F;
    areaSettings.HeightMeters = 4.0F;

    auto directionalCreated = NRenderer::DirectionalLightComponent::Create(directionalSettings);
    auto pointCreated = NRenderer::PointLightComponent::Create(pointSettings);
    auto spotCreated = NRenderer::SpotLightComponent::Create(spotSettings);
    auto areaCreated = NRenderer::AreaLightComponent::Create(areaSettings);
    if (!directionalCreated || !pointCreated || !spotCreated || !areaCreated) {
        return 2;
    }

    NRenderer::DirectionalLightComponent directionalMoveSource{*directionalCreated};
    NRenderer::PointLightComponent pointMoveSource{*pointCreated};
    NRenderer::SpotLightComponent spotMoveSource{*spotCreated};
    NRenderer::AreaLightComponent areaMoveSource{*areaCreated};
    NRenderer::DirectionalLightComponent directionalMoved{
            std::exchange(directionalMoveSource, NRenderer::DirectionalLightComponent{})};
    NRenderer::PointLightComponent pointMoved{
            std::exchange(pointMoveSource, NRenderer::PointLightComponent{})};
    NRenderer::SpotLightComponent spotMoved{std::exchange(spotMoveSource, NRenderer::SpotLightComponent{})};
    NRenderer::AreaLightComponent areaMoved{std::exchange(areaMoveSource, NRenderer::AreaLightComponent{})};
    if (directionalMoved.GetSettings().IlluminanceLux != 125.0F ||
        pointMoved.GetSettings().RangeMeters != 45.0F ||
        spotMoved.GetSettings().OuterAngleRadians != 0.5F ||
        areaMoved.GetSettings().LuminanceNits != 150.0F ||
        directionalMoveSource.GetSettings().IlluminanceLux != 1.0F ||
        pointMoveSource.GetSettings().RangeMeters != 10.0F ||
        spotMoveSource.GetSettings().OuterAngleRadians != NRenderer::SpotLightSettings{}.OuterAngleRadians ||
        areaMoveSource.GetSettings().Shape != NRenderer::EAreaLightShape::RECTANGLE) {
        return 3;
    }

    NRenderer::DirectionalLightComponent directionalAssigned;
    NRenderer::PointLightComponent pointAssigned;
    NRenderer::SpotLightComponent spotAssigned;
    NRenderer::AreaLightComponent areaAssigned;
    NRenderer::DirectionalLightComponent directionalAssignSource{*directionalCreated};
    NRenderer::PointLightComponent pointAssignSource{*pointCreated};
    NRenderer::SpotLightComponent spotAssignSource{*spotCreated};
    NRenderer::AreaLightComponent areaAssignSource{*areaCreated};
    directionalAssigned = std::exchange(directionalAssignSource, NRenderer::DirectionalLightComponent{});
    pointAssigned = std::exchange(pointAssignSource, NRenderer::PointLightComponent{});
    spotAssigned = std::exchange(spotAssignSource, NRenderer::SpotLightComponent{});
    areaAssigned = std::exchange(areaAssignSource, NRenderer::AreaLightComponent{});
    if (directionalAssigned.GetSettings().IlluminanceLux != 125.0F ||
        pointAssigned.GetSettings().RangeMeters != 45.0F ||
        spotAssigned.GetSettings().OuterAngleRadians != 0.5F ||
        areaAssigned.GetSettings().LuminanceNits != 150.0F) {
        return 4;
    }

    NEcs::World world;
    const NEcs::Entity entity = world.CreateEntity();
    NRenderer::SpotLightComponent& stored = world.AddComponent<NRenderer::SpotLightComponent>(entity, spotAssigned);
    return stored.GetSettings().OuterAngleRadians == 0.5F ? 0 : 5;
}

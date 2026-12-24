#include <cstdint>
#include <limits>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

#include <GraphicsEngine/ecs/entity_ref.h>
#include <GraphicsEngine/ecs/world.h>
#include <GraphicsEngine/lib/common/schema_codec.h>
#include <GraphicsEngine/lib/common/type_registry.h>
#include <GraphicsEngine/renderer/light_components.h>
#include <ecs/internal/scoped_batch.h>
#include <gtest/gtest.h>

namespace {

using NRenderer::AreaLightComponent;
using NRenderer::AreaLightSettings;
using NRenderer::DirectionalLightComponent;
using NRenderer::DirectionalLightSettings;
using NRenderer::EAreaLightShape;
using NRenderer::ELightParameter;
using NRenderer::ELightValidationCode;
using NRenderer::PointLightComponent;
using NRenderer::PointLightSettings;
using NRenderer::SpotLightComponent;
using NRenderer::SpotLightSettings;

static_assert(!std::is_aggregate_v<DirectionalLightComponent>);
static_assert(!std::is_aggregate_v<PointLightComponent>);
static_assert(!std::is_aggregate_v<SpotLightComponent>);
static_assert(!std::is_aggregate_v<AreaLightComponent>);
static_assert(std::is_trivially_copyable_v<DirectionalLightComponent>);
static_assert(std::is_trivially_copyable_v<PointLightComponent>);
static_assert(std::is_trivially_copyable_v<SpotLightComponent>);
static_assert(std::is_trivially_copyable_v<AreaLightComponent>);
static_assert(std::is_trivially_move_constructible_v<DirectionalLightComponent>);
static_assert(std::is_trivially_move_constructible_v<PointLightComponent>);
static_assert(std::is_trivially_move_constructible_v<SpotLightComponent>);
static_assert(std::is_trivially_move_constructible_v<AreaLightComponent>);
static_assert(std::is_trivially_copy_constructible_v<DirectionalLightComponent>);
static_assert(std::is_trivially_copy_constructible_v<PointLightComponent>);
static_assert(std::is_trivially_copy_constructible_v<SpotLightComponent>);
static_assert(std::is_trivially_copy_constructible_v<AreaLightComponent>);
static_assert(std::is_trivially_copy_assignable_v<DirectionalLightComponent>);
static_assert(std::is_trivially_copy_assignable_v<PointLightComponent>);
static_assert(std::is_trivially_copy_assignable_v<SpotLightComponent>);
static_assert(std::is_trivially_copy_assignable_v<AreaLightComponent>);
static_assert(std::is_trivially_move_assignable_v<DirectionalLightComponent>);
static_assert(std::is_trivially_move_assignable_v<PointLightComponent>);
static_assert(std::is_trivially_move_assignable_v<SpotLightComponent>);
static_assert(std::is_trivially_move_assignable_v<AreaLightComponent>);

template<typename T>
concept HasWritablePrivateIntensity = requires(T value) {
    value.m_illuminanceLux = 0.0F;
    value.m_luminousIntensityCandela = 0.0F;
    value.m_luminanceNits = 0.0F;
};

static_assert(!HasWritablePrivateIntensity<DirectionalLightComponent>);
static_assert(!HasWritablePrivateIntensity<PointLightComponent>);
static_assert(!HasWritablePrivateIntensity<SpotLightComponent>);
static_assert(!HasWritablePrivateIntensity<AreaLightComponent>);

TEST(LightComponents, DefaultsFactoriesAndTrivialSpecialMembersPreserveValidity) {
    const DirectionalLightComponent directionalDefault;
    const PointLightComponent pointDefault;
    const SpotLightComponent spotDefault;
    const AreaLightComponent areaDefault;
    EXPECT_TRUE(directionalDefault.GetSettings().Common.Enabled);
    EXPECT_TRUE(pointDefault.GetSettings().Common.Enabled);
    EXPECT_TRUE(spotDefault.GetSettings().Common.Enabled);
    EXPECT_TRUE(areaDefault.GetSettings().Common.Enabled);
    ASSERT_TRUE(DirectionalLightComponent::Create({}));
    ASSERT_TRUE(PointLightComponent::Create({}));
    ASSERT_TRUE(SpotLightComponent::Create({}));
    ASSERT_TRUE(AreaLightComponent::Create({}));

    DirectionalLightSettings directionalSettings;
    directionalSettings.Common.LinearColor = {0.2F, 0.4F, 0.6F};
    directionalSettings.IlluminanceLux = 125.0F;
    const auto directionalCreated = DirectionalLightComponent::Create(directionalSettings);
    ASSERT_TRUE(directionalCreated);

    PointLightSettings pointSettings;
    pointSettings.Common.LinearColor = {0.3F, 0.5F, 0.7F};
    pointSettings.LuminousIntensityCandela = 75.0F;
    pointSettings.RangeMeters = 45.0F;
    const auto pointCreated = PointLightComponent::Create(pointSettings);
    ASSERT_TRUE(pointCreated);

    SpotLightSettings spotSettings;
    spotSettings.Common.LinearColor = {0.4F, 0.6F, 0.8F};
    spotSettings.LuminousIntensityCandela = 90.0F;
    spotSettings.RangeMeters = 60.0F;
    spotSettings.InnerAngleRadians = 0.25F;
    spotSettings.OuterAngleRadians = 0.5F;
    const auto spotCreated = SpotLightComponent::Create(spotSettings);
    ASSERT_TRUE(spotCreated);

    AreaLightSettings areaSettings;
    areaSettings.Common.LinearColor = {0.5F, 0.7F, 0.9F};
    areaSettings.LuminanceNits = 150.0F;
    areaSettings.Shape = EAreaLightShape::DISK;
    areaSettings.WidthMeters = 4.0F;
    areaSettings.HeightMeters = 4.0F;
    const auto areaCreated = AreaLightComponent::Create(areaSettings);
    ASSERT_TRUE(areaCreated);

    const DirectionalLightComponent directionalCopy{*directionalCreated};
    const PointLightComponent pointCopy{*pointCreated};
    const SpotLightComponent spotCopy{*spotCreated};
    const AreaLightComponent areaCopy{*areaCreated};

    EXPECT_FLOAT_EQ(directionalCopy.GetSettings().IlluminanceLux, 125.0F);
    EXPECT_FLOAT_EQ(directionalCopy.GetSettings().Common.LinearColor.Y, 0.4F);
    EXPECT_FLOAT_EQ(pointCopy.GetSettings().LuminousIntensityCandela, 75.0F);
    EXPECT_FLOAT_EQ(pointCopy.GetSettings().RangeMeters, 45.0F);
    EXPECT_FLOAT_EQ(spotCopy.GetSettings().InnerAngleRadians, 0.25F);
    EXPECT_FLOAT_EQ(spotCopy.GetSettings().OuterAngleRadians, 0.5F);
    EXPECT_FLOAT_EQ(areaCopy.GetSettings().LuminanceNits, 150.0F);
    EXPECT_EQ(areaCopy.GetSettings().Shape, EAreaLightShape::DISK);
    EXPECT_FLOAT_EQ(areaCopy.GetSettings().WidthMeters, areaCopy.GetSettings().HeightMeters);

    DirectionalLightComponent directionalAssigned;
    PointLightComponent pointAssigned;
    SpotLightComponent spotAssigned;
    AreaLightComponent areaAssigned;
    directionalAssigned = directionalCopy;
    pointAssigned = pointCopy;
    spotAssigned = spotCopy;
    areaAssigned = areaCopy;

    EXPECT_FLOAT_EQ(directionalAssigned.GetSettings().IlluminanceLux, 125.0F);
    EXPECT_FLOAT_EQ(directionalAssigned.GetSettings().Common.LinearColor.Z, 0.6F);
    EXPECT_FLOAT_EQ(pointAssigned.GetSettings().LuminousIntensityCandela, 75.0F);
    EXPECT_FLOAT_EQ(pointAssigned.GetSettings().RangeMeters, 45.0F);
    EXPECT_FLOAT_EQ(spotAssigned.GetSettings().InnerAngleRadians, 0.25F);
    EXPECT_FLOAT_EQ(spotAssigned.GetSettings().OuterAngleRadians, 0.5F);
    EXPECT_FLOAT_EQ(areaAssigned.GetSettings().LuminanceNits, 150.0F);
    EXPECT_EQ(areaAssigned.GetSettings().Shape, EAreaLightShape::DISK);
    EXPECT_FLOAT_EQ(areaAssigned.GetSettings().WidthMeters, 4.0F);
    EXPECT_FLOAT_EQ(areaAssigned.GetSettings().HeightMeters, 4.0F);
}
TEST(LightComponents, FactoriesRejectNonFiniteAndOutOfRangeCandidates) {
    DirectionalLightSettings directional;
    directional.IlluminanceLux = -1.0F;
    const auto invalidDirectional = DirectionalLightComponent::Create(directional);
    ASSERT_FALSE(invalidDirectional);
    EXPECT_EQ(invalidDirectional.error().Code, ELightValidationCode::OUT_OF_RANGE);
    EXPECT_EQ(invalidDirectional.error().Parameter, ELightParameter::INTENSITY);

    PointLightSettings point;
    point.RangeMeters = std::numeric_limits<float>::infinity();
    const auto invalidPoint = PointLightComponent::Create(point);
    ASSERT_FALSE(invalidPoint);
    EXPECT_EQ(invalidPoint.error().Code, ELightValidationCode::NON_FINITE);
    EXPECT_EQ(invalidPoint.error().Parameter, ELightParameter::RANGE_METERS);

    SpotLightSettings spot;
    spot.Common.ColorTemperatureKelvin = 500.0F;
    const auto invalidSpot = SpotLightComponent::Create(spot);
    ASSERT_FALSE(invalidSpot);
    EXPECT_EQ(invalidSpot.error().Parameter, ELightParameter::COLOR_TEMPERATURE_KELVIN);

    AreaLightSettings area;
    area.Shape = EAreaLightShape::DISK;
    area.WidthMeters = 2.0F;
    area.HeightMeters = 1.0F;
    const auto invalidArea = AreaLightComponent::Create(area);
    ASSERT_FALSE(invalidArea);
    EXPECT_EQ(invalidArea.error().Code, ELightValidationCode::INVALID_RELATION);
}

TEST(LightComponents, FailedUpdatesPreservePriorDirectionalPointAndAreaValues) {
    DirectionalLightComponent directional;
    DirectionalLightSettings directionalSettings = directional.GetSettings();
    directionalSettings.IlluminanceLux = 42.0F;
    ASSERT_TRUE(directional.TrySet(directionalSettings));
    directionalSettings.IlluminanceLux = -1.0F;
    EXPECT_FALSE(directional.TrySet(directionalSettings));
    EXPECT_FLOAT_EQ(directional.GetSettings().IlluminanceLux, 42.0F);

    PointLightComponent point;
    PointLightSettings pointSettings = point.GetSettings();
    pointSettings.RangeMeters = 35.0F;
    ASSERT_TRUE(point.TrySet(pointSettings));
    pointSettings.RangeMeters = -1.0F;
    EXPECT_FALSE(point.TrySet(pointSettings));
    EXPECT_FLOAT_EQ(point.GetSettings().RangeMeters, 35.0F);

    AreaLightComponent area;
    AreaLightSettings areaSettings = area.GetSettings();
    areaSettings.WidthMeters = 2.0F;
    areaSettings.HeightMeters = 3.0F;
    ASSERT_TRUE(area.TrySet(areaSettings));
    areaSettings.Shape = EAreaLightShape::DISK;
    EXPECT_FALSE(area.TrySet(areaSettings));
    EXPECT_EQ(area.GetSettings().Shape, EAreaLightShape::RECTANGLE);
    EXPECT_FLOAT_EQ(area.GetSettings().WidthMeters, 2.0F);
    EXPECT_FLOAT_EQ(area.GetSettings().HeightMeters, 3.0F);
}

TEST(LightComponents, SpotAnglePairIsValidatedAndPublishedAsOneCandidate) {
    SpotLightComponent spot;
    ASSERT_TRUE(spot.TrySetAngles(0.2F, 0.4F));
    const SpotLightSettings before = spot.GetSettings();

    const auto invalid = spot.TrySetAngles(0.8F, 0.5F);
    ASSERT_FALSE(invalid);
    EXPECT_EQ(invalid.error().Code, ELightValidationCode::INVALID_RELATION);
    EXPECT_EQ(spot.GetSettings().InnerAngleRadians, before.InnerAngleRadians);
    EXPECT_EQ(spot.GetSettings().OuterAngleRadians, before.OuterAngleRadians);

    // Updating inner alone would violate the old pair; the final pair is valid as a whole.
    ASSERT_TRUE(spot.TrySetAngles(0.6F, 0.8F));
    EXPECT_FLOAT_EQ(spot.GetSettings().InnerAngleRadians, 0.6F);
    EXPECT_FLOAT_EQ(spot.GetSettings().OuterAngleRadians, 0.8F);
}

TEST(LightComponents, TypeRegistryMetadataIsDeclarationOnly) {
    NCommon::TypeRegistry registry;
    NRenderer::RegisterLightComponents(registry);
    registry.Freeze();
    for (const NCommon::TypeId id: {NCommon::TypeId{0x4C49540000002371ULL},
                                    NCommon::TypeId{0x4C49540000002372ULL},
                                    NCommon::TypeId{0x4C49540000002373ULL},
                                    NCommon::TypeId{0x4C49540000002374ULL}}) {
        const auto type = registry.Get(id);
        EXPECT_EQ(type->GetKind(), NCommon::ETypeKind::COMPONENT);
        ASSERT_FALSE(type->GetFields().empty());
        for (const NCommon::FieldMetadata& field: type->GetFields()) {
            const NCommon::PropertyDescriptor* property = type->FindProperty(field.Id);
            ASSERT_NE(property, nullptr);
            EXPECT_EQ(property->Binding, nullptr);
        }
    }
    EXPECT_EQ(registry.Get<SpotLightComponent>()->GetFields().size(), 12U);
}

NCommon::CodecValue BoolValue(bool value) {
    return {.Data = value};
}

NCommon::CodecValue FloatValue(float value) {
    return {.Data = static_cast<double>(value)};
}

NCommon::CodecValue UnsignedValue(std::uint64_t value) {
    return {.Data = value};
}

NCommon::CodecRecord MakeSpotRecord(const SpotLightSettings& settings) {
    return {
            {{1}, BoolValue(settings.Common.Enabled)},
            {{2}, FloatValue(settings.Common.LinearColor.X)},
            {{3}, FloatValue(settings.Common.LinearColor.Y)},
            {{4}, FloatValue(settings.Common.LinearColor.Z)},
            {{5}, BoolValue(settings.Common.ColorTemperatureKelvin.has_value())},
            {{6}, FloatValue(settings.Common.ColorTemperatureKelvin.value_or(6500.0F))},
            {{7}, FloatValue(settings.LuminousIntensityCandela)},
            {{8}, UnsignedValue(settings.Common.LightLayerMask)},
            {{9}, BoolValue(settings.Common.CastsShadows)},
            {{10}, FloatValue(settings.RangeMeters)},
            {{11}, FloatValue(settings.InnerAngleRadians)},
            {{12}, FloatValue(settings.OuterAngleRadians)},
    };
}

const NCommon::CodecValue& FindCodecValue(const NCommon::CodecRecord& record, std::uint64_t id) {
    for (const NCommon::CodecRecord::value_type& field: record) {
        if (field.Id.Value == id) {
            return field.Value;
        }
    }
    throw std::runtime_error{"Missing light codec field"};
}

SpotLightSettings MakeSpotSettings(const NCommon::CodecRecord& record) {
    SpotLightSettings settings;
    settings.Common.Enabled = std::get<bool>(FindCodecValue(record, 1).Data);
    settings.Common.LinearColor = {
            static_cast<float>(std::get<double>(FindCodecValue(record, 2).Data)),
            static_cast<float>(std::get<double>(FindCodecValue(record, 3).Data)),
            static_cast<float>(std::get<double>(FindCodecValue(record, 4).Data)),
    };
    if (std::get<bool>(FindCodecValue(record, 5).Data)) {
        settings.Common.ColorTemperatureKelvin = static_cast<float>(std::get<double>(FindCodecValue(record, 6).Data));
    }
    settings.LuminousIntensityCandela = static_cast<float>(std::get<double>(FindCodecValue(record, 7).Data));
    settings.Common.LightLayerMask = std::get<std::uint64_t>(FindCodecValue(record, 8).Data);
    settings.Common.CastsShadows = std::get<bool>(FindCodecValue(record, 9).Data);
    settings.RangeMeters = static_cast<float>(std::get<double>(FindCodecValue(record, 10).Data));
    settings.InnerAngleRadians = static_cast<float>(std::get<double>(FindCodecValue(record, 11).Data));
    settings.OuterAngleRadians = static_cast<float>(std::get<double>(FindCodecValue(record, 12).Data));
    return settings;
}

NCommon::CodecResult<void> InvalidSpotMigration(NCommon::CodecMigration& migration) {
    for (const NCommon::CodecRecord::value_type& field: migration.GetInput()) {
        if (field.Id.Value != 11 && field.Id.Value != 12) {
            if (const auto result = migration.Set(field.Id, field.Value); !result) {
                return result;
            }
        }
    }
    if (const auto result = migration.Set({11}, FloatValue(0.8F)); !result) {
        return result;
    }
    return migration.Set({12}, FloatValue(0.5F));
}

TEST(LightComponents, CodecRoundTripAndInvalidDecodeOrMigrationDoNotPublishInvalidValues) {
    NCommon::TypeRegistry metadata;
    NRenderer::RegisterLightComponents(metadata);
    metadata.Freeze();
    std::vector<NCommon::CodecSchema> schemas = NRenderer::MakeLightCodecSchemas();
    const NCommon::CodecSchemaKey writerKey{{0x4C49540000002373ULL}, 1};
    NCommon::CodecSchema targetSchema = schemas[2];
    targetSchema.Key.Version = 2;
    schemas.push_back(targetSchema);
    const NCommon::CodecSchemaKey targetKey{writerKey.Type, 2};
    const NCommon::CodecMigrationStep migration{writerKey, targetKey, &InvalidSpotMigration};
    const auto catalogResult = NCommon::CodecCatalog::Create(metadata, std::move(schemas), {}, {migration});
    ASSERT_TRUE(catalogResult);
    const NCommon::CodecCatalog& catalog = *catalogResult;
    const auto writer = catalog.FindIdentity(writerKey);
    const auto target = catalog.FindIdentity(targetKey);
    ASSERT_TRUE(writer);
    ASSERT_TRUE(target);

    SpotLightSettings validSettings;
    validSettings.Common.LinearColor = {0.25F, 0.5F, 0.75F};
    validSettings.InnerAngleRadians = 0.2F;
    validSettings.OuterAngleRadians = 0.6F;
    const auto validValue = SpotLightComponent::Create(validSettings);
    ASSERT_TRUE(validValue);
    const auto encoded = catalog.Encode(*writer, MakeSpotRecord(validValue->GetSettings()));
    ASSERT_TRUE(encoded);
    const auto decoded = catalog.Decode(*writer, *encoded);
    ASSERT_TRUE(decoded);
    const auto roundTripped = SpotLightComponent::Create(MakeSpotSettings(*decoded));
    ASSERT_TRUE(roundTripped);
    EXPECT_FLOAT_EQ(roundTripped->GetSettings().Common.LinearColor.Y, 0.5F);
    EXPECT_FLOAT_EQ(roundTripped->GetSettings().OuterAngleRadians, 0.6F);

    SpotLightSettings invalidSettings = validSettings;
    invalidSettings.InnerAngleRadians = 0.9F;
    invalidSettings.OuterAngleRadians = 0.7F;
    const auto invalidEncoded = catalog.Encode(*writer, MakeSpotRecord(invalidSettings));
    ASSERT_TRUE(invalidEncoded);
    const auto invalidDecoded = catalog.Decode(*writer, *invalidEncoded);
    ASSERT_TRUE(invalidDecoded);
    EXPECT_FALSE(SpotLightComponent::Create(MakeSpotSettings(*invalidDecoded)));

    const auto migrated = catalog.Migrate(*writer, *target, *encoded);
    ASSERT_TRUE(migrated);
    SpotLightComponent published = *roundTripped;
    const SpotLightSettings before = published.GetSettings();
    const auto invalidCandidate = SpotLightComponent::Create(MakeSpotSettings(*migrated));
    ASSERT_FALSE(invalidCandidate);
    EXPECT_EQ(invalidCandidate.error().Code, ELightValidationCode::INVALID_RELATION);
    EXPECT_EQ(published.GetSettings().InnerAngleRadians, before.InnerAngleRadians);
    EXPECT_EQ(published.GetSettings().OuterAngleRadians, before.OuterAngleRadians);
}

TEST(LightComponents, DirectDeferredAndScopedWritePathsUseTheValidatedValueApi) {
    NEcs::World world;
    const NEcs::Entity directEntity = world.CreateEntity();
    DirectionalLightComponent& directDirectional = world.AddComponent<DirectionalLightComponent>(directEntity);
    PointLightComponent& directPoint = world.AddComponent<PointLightComponent>(directEntity);
    SpotLightComponent& directSpot = world.AddComponent<SpotLightComponent>(directEntity);
    AreaLightComponent& directArea = world.AddComponent<AreaLightComponent>(directEntity);

    DirectionalLightSettings directionalBefore = directDirectional.GetSettings();
    directionalBefore.IlluminanceLux = 12.0F;
    ASSERT_TRUE(directDirectional.TrySet(directionalBefore));
    directionalBefore.IlluminanceLux = -1.0F;
    EXPECT_FALSE(directDirectional.TrySet(directionalBefore));
    EXPECT_FLOAT_EQ(directDirectional.GetSettings().IlluminanceLux, 12.0F);

    PointLightSettings pointBefore = directPoint.GetSettings();
    pointBefore.RangeMeters = 20.0F;
    ASSERT_TRUE(directPoint.TrySet(pointBefore));
    pointBefore.RangeMeters = -1.0F;
    EXPECT_FALSE(directPoint.TrySet(pointBefore));
    EXPECT_FLOAT_EQ(directPoint.GetSettings().RangeMeters, 20.0F);

    ASSERT_TRUE(directSpot.TrySetAngles(0.2F, 0.4F));
    const SpotLightSettings spotBefore = directSpot.GetSettings();
    EXPECT_FALSE(directSpot.TrySetAngles(0.9F, 0.7F));
    EXPECT_EQ(directSpot.GetSettings().InnerAngleRadians, spotBefore.InnerAngleRadians);
    EXPECT_EQ(directSpot.GetSettings().OuterAngleRadians, spotBefore.OuterAngleRadians);

    AreaLightSettings areaBefore = directArea.GetSettings();
    areaBefore.WidthMeters = 2.0F;
    areaBefore.HeightMeters = 3.0F;
    ASSERT_TRUE(directArea.TrySet(areaBefore));
    areaBefore.Shape = NRenderer::EAreaLightShape::DISK;
    EXPECT_FALSE(directArea.TrySet(areaBefore));
    EXPECT_EQ(directArea.GetSettings().Shape, NRenderer::EAreaLightShape::RECTANGLE);

    const NEcs::EntityReference deferredEntity = world.QueueCreateEntity();
    const auto directional = DirectionalLightComponent::Create(DirectionalLightSettings{});
    const auto point = PointLightComponent::Create(PointLightSettings{});
    const auto spot = SpotLightComponent::Create(SpotLightSettings{});
    const auto area = AreaLightComponent::Create(AreaLightSettings{});
    ASSERT_TRUE(directional);
    ASSERT_TRUE(point);
    ASSERT_TRUE(spot);
    ASSERT_TRUE(area);
    world.QueueAddComponent<DirectionalLightComponent>(deferredEntity, *directional);
    world.QueueAddComponent<PointLightComponent>(deferredEntity, *point);
    world.QueueAddComponent<SpotLightComponent>(deferredEntity, *spot);
    world.QueueAddComponent<AreaLightComponent>(deferredEntity, *area);
    world.CommitPending();
    EXPECT_TRUE(world.HasComponent<DirectionalLightComponent>(deferredEntity.Identity));
    EXPECT_TRUE(world.HasComponent<PointLightComponent>(deferredEntity.Identity));
    EXPECT_TRUE(world.HasComponent<SpotLightComponent>(deferredEntity.Identity));
    EXPECT_TRUE(world.HasComponent<AreaLightComponent>(deferredEntity.Identity));

    const NEcs::EntityReference scopedIdentity = world.GetEntityReference(directEntity);
    NEcs::NInternal::ScopedWorldAccess::Register(
            world,
            {NEcs::NInternal::ScopedWrite<DirectionalLightComponent>(
                     NEcs::NInternal::BatchScope::Entity(scopedIdentity)),
             NEcs::NInternal::ScopedWrite<PointLightComponent>(NEcs::NInternal::BatchScope::Entity(scopedIdentity)),
             NEcs::NInternal::ScopedWrite<SpotLightComponent>(NEcs::NInternal::BatchScope::Entity(scopedIdentity)),
             NEcs::NInternal::ScopedWrite<AreaLightComponent>(NEcs::NInternal::BatchScope::Entity(scopedIdentity))},
            [scopedIdentity](NEcs::NInternal::ScopedBatchContext& context) {
                auto& directionalValue = context.Write<DirectionalLightComponent>().Get(scopedIdentity);
                auto directionalCandidate = directionalValue.GetSettings();
                directionalCandidate.IlluminanceLux = 25.0F;
                EXPECT_TRUE(directionalValue.TrySet(directionalCandidate));

                auto& pointValue = context.Write<PointLightComponent>().Get(scopedIdentity);
                auto pointCandidate = pointValue.GetSettings();
                pointCandidate.RangeMeters = 30.0F;
                EXPECT_TRUE(pointValue.TrySet(pointCandidate));

                auto& spotValue = context.Write<SpotLightComponent>().Get(scopedIdentity);
                EXPECT_FALSE(spotValue.TrySetAngles(0.95F, 0.8F));
                EXPECT_TRUE(spotValue.TrySetAngles(0.5F, 0.75F));

                auto& areaValue = context.Write<AreaLightComponent>().Get(scopedIdentity);
                auto areaCandidate = areaValue.GetSettings();
                areaCandidate.Shape = NRenderer::EAreaLightShape::DISK;
                areaCandidate.WidthMeters = 2.0F;
                areaCandidate.HeightMeters = 2.0F;
                EXPECT_TRUE(areaValue.TrySet(areaCandidate));
            },
            NEcs::SystemSchedule{.Id = 1});
    world.RunSystems();
    EXPECT_FLOAT_EQ(directDirectional.GetSettings().IlluminanceLux, 25.0F);
    EXPECT_FLOAT_EQ(directPoint.GetSettings().RangeMeters, 30.0F);
    EXPECT_FLOAT_EQ(directSpot.GetSettings().OuterAngleRadians, 0.75F);
    EXPECT_EQ(directArea.GetSettings().Shape, NRenderer::EAreaLightShape::DISK);

    const NEcs::EntityReference rejectedEntity = world.QueueCreateEntity();
    SpotLightSettings invalidCandidateSettings;
    invalidCandidateSettings.InnerAngleRadians = 0.9F;
    invalidCandidateSettings.OuterAngleRadians = 0.7F;
    const auto rejectedValue = SpotLightComponent::Create(invalidCandidateSettings);
    EXPECT_FALSE(rejectedValue);
    if (rejectedValue) {
        world.QueueAddComponent<SpotLightComponent>(rejectedEntity, *rejectedValue);
    }
    world.CommitPending();
    EXPECT_FALSE(world.HasComponent<SpotLightComponent>(rejectedEntity.Identity));

    const NEcs::EntityReference pendingEntity = world.QueueCreateEntity();
    NEcs::EntityRef pendingRef = world.GetEntityRef(pendingEntity);
    pendingRef.AddComponent<DirectionalLightComponent>();
    pendingRef.AddComponent<PointLightComponent>();
    pendingRef.AddComponent<SpotLightComponent>();
    pendingRef.AddComponent<AreaLightComponent>();
    world.CommitPending();
    EXPECT_TRUE(pendingRef.HasComponent<DirectionalLightComponent>());
    EXPECT_TRUE(pendingRef.HasComponent<PointLightComponent>());
    EXPECT_TRUE(pendingRef.HasComponent<SpotLightComponent>());
    EXPECT_TRUE(pendingRef.HasComponent<AreaLightComponent>());
}

} // namespace

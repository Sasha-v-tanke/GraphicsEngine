#include <array>
#include <cstdint>
#include <initializer_list>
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

    DirectionalLightComponent directionalMoveSource{*directionalCreated};
    PointLightComponent pointMoveSource{*pointCreated};
    SpotLightComponent spotMoveSource{*spotCreated};
    AreaLightComponent areaMoveSource{*areaCreated};
    const DirectionalLightComponent directionalMoved{std::exchange(directionalMoveSource, DirectionalLightComponent{})};
    const PointLightComponent pointMoved{std::exchange(pointMoveSource, PointLightComponent{})};
    const SpotLightComponent spotMoved{std::exchange(spotMoveSource, SpotLightComponent{})};
    const AreaLightComponent areaMoved{std::exchange(areaMoveSource, AreaLightComponent{})};

    EXPECT_FLOAT_EQ(directionalMoved.GetSettings().IlluminanceLux, 125.0F);
    EXPECT_FLOAT_EQ(pointMoved.GetSettings().RangeMeters, 45.0F);
    EXPECT_FLOAT_EQ(spotMoved.GetSettings().OuterAngleRadians, 0.5F);
    EXPECT_FLOAT_EQ(areaMoved.GetSettings().LuminanceNits, 150.0F);
    EXPECT_TRUE(directionalMoveSource.GetSettings().Common.Enabled);
    EXPECT_TRUE(pointMoveSource.GetSettings().Common.Enabled);
    EXPECT_TRUE(spotMoveSource.GetSettings().Common.Enabled);
    EXPECT_TRUE(areaMoveSource.GetSettings().Common.Enabled);
    EXPECT_FLOAT_EQ(directionalMoveSource.GetSettings().IlluminanceLux, 1.0F);
    EXPECT_FLOAT_EQ(pointMoveSource.GetSettings().RangeMeters, 10.0F);
    EXPECT_FLOAT_EQ(spotMoveSource.GetSettings().OuterAngleRadians, SpotLightSettings{}.OuterAngleRadians);
    EXPECT_EQ(areaMoveSource.GetSettings().Shape, EAreaLightShape::RECTANGLE);

    DirectionalLightComponent directionalMoveAssigned;
    PointLightComponent pointMoveAssigned;
    SpotLightComponent spotMoveAssigned;
    AreaLightComponent areaMoveAssigned;
    DirectionalLightComponent directionalMovedSource{*directionalCreated};
    PointLightComponent pointMovedSource{*pointCreated};
    SpotLightComponent spotMovedSource{*spotCreated};
    AreaLightComponent areaMovedSource{*areaCreated};
    directionalMoveAssigned = std::exchange(directionalMovedSource, DirectionalLightComponent{});
    pointMoveAssigned = std::exchange(pointMovedSource, PointLightComponent{});
    spotMoveAssigned = std::exchange(spotMovedSource, SpotLightComponent{});
    areaMoveAssigned = std::exchange(areaMovedSource, AreaLightComponent{});
    EXPECT_FLOAT_EQ(directionalMovedSource.GetSettings().IlluminanceLux, 1.0F);
    EXPECT_FLOAT_EQ(pointMovedSource.GetSettings().RangeMeters, 10.0F);
    EXPECT_FLOAT_EQ(spotMovedSource.GetSettings().OuterAngleRadians, SpotLightSettings{}.OuterAngleRadians);
    EXPECT_EQ(areaMovedSource.GetSettings().Shape, EAreaLightShape::RECTANGLE);

    EXPECT_FLOAT_EQ(directionalMoveAssigned.GetSettings().IlluminanceLux, 125.0F);
    EXPECT_FLOAT_EQ(pointMoveAssigned.GetSettings().RangeMeters, 45.0F);
    EXPECT_FLOAT_EQ(spotMoveAssigned.GetSettings().OuterAngleRadians, 0.5F);
    EXPECT_FLOAT_EQ(areaMoveAssigned.GetSettings().LuminanceNits, 150.0F);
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

NCommon::CodecRecord MakeCommonRecord(const NRenderer::LightCommonSettings& common,
                                      float intensity,
                                      std::initializer_list<NCommon::CodecRecord::value_type> specificFields) {
    NCommon::CodecRecord record{
            {{1}, BoolValue(common.Enabled)},
            {{2}, FloatValue(common.LinearColor.X)},
            {{3}, FloatValue(common.LinearColor.Y)},
            {{4}, FloatValue(common.LinearColor.Z)},
            {{5}, BoolValue(common.ColorTemperatureKelvin.has_value())},
            {{6}, FloatValue(common.ColorTemperatureKelvin.value_or(6500.0F))},
            {{7}, FloatValue(intensity)},
            {{8}, UnsignedValue(common.LightLayerMask)},
            {{9}, BoolValue(common.CastsShadows)},
    };
    for (const NCommon::CodecRecord::value_type& field: specificFields) {
        record.push_back(field);
    }
    return record;
}

NCommon::CodecRecord MakeDirectionalRecord(const DirectionalLightSettings& settings) {
    return MakeCommonRecord(settings.Common, settings.IlluminanceLux, {});
}

NCommon::CodecRecord MakePointRecord(const PointLightSettings& settings) {
    return MakeCommonRecord(settings.Common,
                            settings.LuminousIntensityCandela,
                            {{{10}, FloatValue(settings.RangeMeters)}});
}

NCommon::CodecRecord MakeSpotRecord(const SpotLightSettings& settings) {
    return MakeCommonRecord(settings.Common,
                            settings.LuminousIntensityCandela,
                            {{{10}, FloatValue(settings.RangeMeters)},
                             {{11}, FloatValue(settings.InnerAngleRadians)},
                             {{12}, FloatValue(settings.OuterAngleRadians)}});
}

NCommon::CodecRecord MakeAreaRecord(const AreaLightSettings& settings) {
    return MakeCommonRecord(settings.Common,
                            settings.LuminanceNits,
                            {{{10}, BoolValue(settings.Shape == EAreaLightShape::DISK)},
                             {{11}, FloatValue(settings.WidthMeters)},
                             {{12}, FloatValue(settings.HeightMeters)}});
}

const NCommon::CodecValue& FindCodecValue(const NCommon::CodecRecord& record, std::uint64_t id) {
    for (const NCommon::CodecRecord::value_type& field: record) {
        if (field.Id.Value == id) {
            return field.Value;
        }
    }
    throw std::runtime_error{"Missing light codec field"};
}

NRenderer::LightCommonSettings MakeCommonSettings(const NCommon::CodecRecord& record) {
    NRenderer::LightCommonSettings settings;
    settings.Enabled = std::get<bool>(FindCodecValue(record, 1).Data);
    settings.LinearColor = {
            static_cast<float>(std::get<double>(FindCodecValue(record, 2).Data)),
            static_cast<float>(std::get<double>(FindCodecValue(record, 3).Data)),
            static_cast<float>(std::get<double>(FindCodecValue(record, 4).Data)),
    };
    if (std::get<bool>(FindCodecValue(record, 5).Data)) {
        settings.ColorTemperatureKelvin = static_cast<float>(std::get<double>(FindCodecValue(record, 6).Data));
    }
    settings.LightLayerMask = std::get<std::uint64_t>(FindCodecValue(record, 8).Data);
    settings.CastsShadows = std::get<bool>(FindCodecValue(record, 9).Data);
    return settings;
}

DirectionalLightSettings MakeDirectionalSettings(const NCommon::CodecRecord& record) {
    return {
            .Common = MakeCommonSettings(record),
            .IlluminanceLux = static_cast<float>(std::get<double>(FindCodecValue(record, 7).Data)),
    };
}

PointLightSettings MakePointSettings(const NCommon::CodecRecord& record) {
    return {
            .Common = MakeCommonSettings(record),
            .LuminousIntensityCandela = static_cast<float>(std::get<double>(FindCodecValue(record, 7).Data)),
            .RangeMeters = static_cast<float>(std::get<double>(FindCodecValue(record, 10).Data)),
    };
}

SpotLightSettings MakeSpotSettings(const NCommon::CodecRecord& record) {
    return {
            .Common = MakeCommonSettings(record),
            .LuminousIntensityCandela = static_cast<float>(std::get<double>(FindCodecValue(record, 7).Data)),
            .RangeMeters = static_cast<float>(std::get<double>(FindCodecValue(record, 10).Data)),
            .InnerAngleRadians = static_cast<float>(std::get<double>(FindCodecValue(record, 11).Data)),
            .OuterAngleRadians = static_cast<float>(std::get<double>(FindCodecValue(record, 12).Data)),
    };
}

AreaLightSettings MakeAreaSettings(const NCommon::CodecRecord& record) {
    return {
            .Common = MakeCommonSettings(record),
            .LuminanceNits = static_cast<float>(std::get<double>(FindCodecValue(record, 7).Data)),
            .Shape = std::get<bool>(FindCodecValue(record, 10).Data) ? EAreaLightShape::DISK
                                                                     : EAreaLightShape::RECTANGLE,
            .WidthMeters = static_cast<float>(std::get<double>(FindCodecValue(record, 11).Data)),
            .HeightMeters = static_cast<float>(std::get<double>(FindCodecValue(record, 12).Data)),
    };
}

NCommon::CodecResult<void> OverrideMigrationField(NCommon::CodecMigration& migration,
                                                  std::uint64_t fieldId,
                                                  const NCommon::CodecValue& replacement) {
    for (const NCommon::CodecRecord::value_type& field: migration.GetInput()) {
        if (const auto result = migration.Set(field.Id, field.Id.Value == fieldId ? replacement : field.Value);
            !result) {
            return result;
        }
    }
    return {};
}

NCommon::CodecResult<void> InvalidDirectionalMigration(NCommon::CodecMigration& migration) {
    return OverrideMigrationField(migration, 7, FloatValue(-1.0F));
}

NCommon::CodecResult<void> InvalidPointMigration(NCommon::CodecMigration& migration) {
    return OverrideMigrationField(migration, 10, FloatValue(-1.0F));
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

NCommon::CodecResult<void> InvalidAreaMigration(NCommon::CodecMigration& migration) {
    return OverrideMigrationField(migration, 10, BoolValue(true));
}

template<typename Component, typename Settings, typename MakeRecord, typename MakeSettings, typename EqualSettings>
void VerifyLightCodecValidation(const NCommon::CodecCatalog& catalog,
                                const NCommon::CodecIdentity& writer,
                                const NCommon::CodecIdentity& target,
                                const Settings& validSettings,
                                const Settings& invalidSettings,
                                NRenderer::ELightValidationCode expectedError,
                                MakeRecord makeRecord,
                                MakeSettings makeSettings,
                                EqualSettings equalSettings) {
    const auto validValue = Component::Create(validSettings);
    ASSERT_TRUE(validValue);

    const auto encoded = catalog.Encode(writer, makeRecord(validValue->GetSettings()));
    ASSERT_TRUE(encoded);
    const auto decoded = catalog.Decode(writer, *encoded);
    ASSERT_TRUE(decoded);

    const auto roundTripped = Component::Create(makeSettings(*decoded));
    ASSERT_TRUE(roundTripped);
    EXPECT_TRUE(equalSettings(roundTripped->GetSettings(), validSettings));

    const auto invalidEncoded = catalog.Encode(writer, makeRecord(invalidSettings));
    ASSERT_TRUE(invalidEncoded);
    const auto invalidDecoded = catalog.Decode(writer, *invalidEncoded);
    ASSERT_TRUE(invalidDecoded);
    const Settings invalidDecodedSettings = makeSettings(*invalidDecoded);
    EXPECT_FALSE(Component::Create(invalidDecodedSettings));

    Component published = *roundTripped;
    const Settings before = published.GetSettings();
    const auto invalidDecodeUpdate = published.TrySet(invalidDecodedSettings);
    ASSERT_FALSE(invalidDecodeUpdate);
    EXPECT_EQ(invalidDecodeUpdate.error().Code, expectedError);
    EXPECT_TRUE(equalSettings(published.GetSettings(), before));

    const auto migrated = catalog.Migrate(writer, target, *encoded);
    ASSERT_TRUE(migrated);
    const Settings invalidMigratedSettings = makeSettings(*migrated);
    EXPECT_FALSE(Component::Create(invalidMigratedSettings));

    const auto invalidMigrationUpdate = published.TrySet(invalidMigratedSettings);
    ASSERT_FALSE(invalidMigrationUpdate);
    EXPECT_EQ(invalidMigrationUpdate.error().Code, expectedError);
    EXPECT_TRUE(equalSettings(published.GetSettings(), before));
}

TEST(LightComponents, CodecRoundTripAndInvalidDecodeOrMigrationDoNotPublishInvalidValues) {
    NCommon::TypeRegistry metadata;
    NRenderer::RegisterLightComponents(metadata);
    metadata.Freeze();

    std::vector<NCommon::CodecSchema> schemas = NRenderer::MakeLightCodecSchemas();
    std::vector<NCommon::CodecMigrationStep> migrations;
    const std::array<std::uint64_t, 4> typeIds{
            0x4C49540000002371ULL,
            0x4C49540000002372ULL,
            0x4C49540000002373ULL,
            0x4C49540000002374ULL,
    };
    for (std::size_t index = 0; index < typeIds.size(); ++index) {
        NCommon::CodecSchema targetSchema = schemas[index];
        targetSchema.Key.Version = 2;
        schemas.push_back(targetSchema);
    }

    const std::array<NCommon::CodecSchemaKey, 4> writerKeys{
            NCommon::CodecSchemaKey{{typeIds[0]}, 1},
            NCommon::CodecSchemaKey{{typeIds[1]}, 1},
            NCommon::CodecSchemaKey{{typeIds[2]}, 1},
            NCommon::CodecSchemaKey{{typeIds[3]}, 1},
    };
    const std::array<NCommon::CodecSchemaKey, 4> targetKeys{
            NCommon::CodecSchemaKey{{typeIds[0]}, 2},
            NCommon::CodecSchemaKey{{typeIds[1]}, 2},
            NCommon::CodecSchemaKey{{typeIds[2]}, 2},
            NCommon::CodecSchemaKey{{typeIds[3]}, 2},
    };
    migrations = {
            {writerKeys[0], targetKeys[0], &InvalidDirectionalMigration},
            {writerKeys[1], targetKeys[1], &InvalidPointMigration},
            {writerKeys[2], targetKeys[2], &InvalidSpotMigration},
            {writerKeys[3], targetKeys[3], &InvalidAreaMigration},
    };
    const auto catalogResult = NCommon::CodecCatalog::Create(metadata, std::move(schemas), {}, std::move(migrations));
    ASSERT_TRUE(catalogResult);
    const NCommon::CodecCatalog& catalog = *catalogResult;

    std::array<NCommon::CodecIdentity, 4> writers;
    std::array<NCommon::CodecIdentity, 4> targets;
    for (std::size_t index = 0; index < typeIds.size(); ++index) {
        const auto writer = catalog.FindIdentity(writerKeys[index]);
        const auto target = catalog.FindIdentity(targetKeys[index]);
        ASSERT_TRUE(writer);
        ASSERT_TRUE(target);
        writers[index] = *writer;
        targets[index] = *target;
    }

    DirectionalLightSettings directionalValid;
    directionalValid.Common.LinearColor = {0.25F, 0.5F, 0.75F};
    directionalValid.Common.ColorTemperatureKelvin = 4200.0F;
    directionalValid.Common.LightLayerMask = 0x15U;
    directionalValid.Common.CastsShadows = true;
    directionalValid.IlluminanceLux = 125.0F;
    DirectionalLightSettings directionalInvalid = directionalValid;
    directionalInvalid.IlluminanceLux = -1.0F;
    VerifyLightCodecValidation<DirectionalLightComponent>(
            catalog,
            writers[0],
            targets[0],
            directionalValid,
            directionalInvalid,
            ELightValidationCode::OUT_OF_RANGE,
            MakeDirectionalRecord,
            MakeDirectionalSettings,
            [](const DirectionalLightSettings& lhs, const DirectionalLightSettings& rhs) {
                return lhs.Common.Enabled == rhs.Common.Enabled &&
                       lhs.Common.LinearColor.X == rhs.Common.LinearColor.X &&
                       lhs.Common.LinearColor.Y == rhs.Common.LinearColor.Y &&
                       lhs.Common.LinearColor.Z == rhs.Common.LinearColor.Z &&
                       lhs.Common.ColorTemperatureKelvin == rhs.Common.ColorTemperatureKelvin &&
                       lhs.Common.LightLayerMask == rhs.Common.LightLayerMask &&
                       lhs.Common.CastsShadows == rhs.Common.CastsShadows && lhs.IlluminanceLux == rhs.IlluminanceLux;
            });

    PointLightSettings pointValid;
    pointValid.Common.LinearColor = {0.35F, 0.55F, 0.75F};
    pointValid.Common.LightLayerMask = 0x2AU;
    pointValid.Common.CastsShadows = true;
    pointValid.LuminousIntensityCandela = 85.0F;
    pointValid.RangeMeters = 35.0F;
    PointLightSettings pointInvalid = pointValid;
    pointInvalid.RangeMeters = -1.0F;
    VerifyLightCodecValidation<PointLightComponent>(
            catalog,
            writers[1],
            targets[1],
            pointValid,
            pointInvalid,
            ELightValidationCode::OUT_OF_RANGE,
            MakePointRecord,
            MakePointSettings,
            [](const PointLightSettings& lhs, const PointLightSettings& rhs) {
                return lhs.Common.Enabled == rhs.Common.Enabled &&
                       lhs.Common.LinearColor.X == rhs.Common.LinearColor.X &&
                       lhs.Common.LinearColor.Y == rhs.Common.LinearColor.Y &&
                       lhs.Common.LinearColor.Z == rhs.Common.LinearColor.Z &&
                       lhs.Common.ColorTemperatureKelvin == rhs.Common.ColorTemperatureKelvin &&
                       lhs.Common.LightLayerMask == rhs.Common.LightLayerMask &&
                       lhs.Common.CastsShadows == rhs.Common.CastsShadows &&
                       lhs.LuminousIntensityCandela == rhs.LuminousIntensityCandela &&
                       lhs.RangeMeters == rhs.RangeMeters;
            });

    SpotLightSettings spotValid;
    spotValid.Common.LinearColor = {0.45F, 0.65F, 0.85F};
    spotValid.Common.ColorTemperatureKelvin = 5000.0F;
    spotValid.Common.LightLayerMask = 0x3FU;
    spotValid.Common.CastsShadows = true;
    spotValid.LuminousIntensityCandela = 95.0F;
    spotValid.RangeMeters = 55.0F;
    spotValid.InnerAngleRadians = 0.2F;
    spotValid.OuterAngleRadians = 0.6F;
    SpotLightSettings spotInvalid = spotValid;
    spotInvalid.InnerAngleRadians = 0.9F;
    spotInvalid.OuterAngleRadians = 0.7F;
    VerifyLightCodecValidation<SpotLightComponent>(
            catalog,
            writers[2],
            targets[2],
            spotValid,
            spotInvalid,
            ELightValidationCode::INVALID_RELATION,
            MakeSpotRecord,
            MakeSpotSettings,
            [](const SpotLightSettings& lhs, const SpotLightSettings& rhs) {
                return lhs.Common.Enabled == rhs.Common.Enabled &&
                       lhs.Common.LinearColor.X == rhs.Common.LinearColor.X &&
                       lhs.Common.LinearColor.Y == rhs.Common.LinearColor.Y &&
                       lhs.Common.LinearColor.Z == rhs.Common.LinearColor.Z &&
                       lhs.Common.ColorTemperatureKelvin == rhs.Common.ColorTemperatureKelvin &&
                       lhs.Common.LightLayerMask == rhs.Common.LightLayerMask &&
                       lhs.Common.CastsShadows == rhs.Common.CastsShadows &&
                       lhs.LuminousIntensityCandela == rhs.LuminousIntensityCandela &&
                       lhs.RangeMeters == rhs.RangeMeters && lhs.InnerAngleRadians == rhs.InnerAngleRadians &&
                       lhs.OuterAngleRadians == rhs.OuterAngleRadians;
            });

    AreaLightSettings areaValid;
    areaValid.Common.LinearColor = {0.55F, 0.75F, 0.95F};
    areaValid.Common.LightLayerMask = 0x55U;
    areaValid.Common.CastsShadows = true;
    areaValid.LuminanceNits = 175.0F;
    areaValid.Shape = EAreaLightShape::RECTANGLE;
    areaValid.WidthMeters = 2.0F;
    areaValid.HeightMeters = 1.0F;
    AreaLightSettings areaInvalid = areaValid;
    areaInvalid.Shape = EAreaLightShape::DISK;
    VerifyLightCodecValidation<AreaLightComponent>(
            catalog,
            writers[3],
            targets[3],
            areaValid,
            areaInvalid,
            ELightValidationCode::INVALID_RELATION,
            MakeAreaRecord,
            MakeAreaSettings,
            [](const AreaLightSettings& lhs, const AreaLightSettings& rhs) {
                return lhs.Common.Enabled == rhs.Common.Enabled &&
                       lhs.Common.LinearColor.X == rhs.Common.LinearColor.X &&
                       lhs.Common.LinearColor.Y == rhs.Common.LinearColor.Y &&
                       lhs.Common.LinearColor.Z == rhs.Common.LinearColor.Z &&
                       lhs.Common.ColorTemperatureKelvin == rhs.Common.ColorTemperatureKelvin &&
                       lhs.Common.LightLayerMask == rhs.Common.LightLayerMask &&
                       lhs.Common.CastsShadows == rhs.Common.CastsShadows && lhs.LuminanceNits == rhs.LuminanceNits &&
                       lhs.Shape == rhs.Shape && lhs.WidthMeters == rhs.WidthMeters &&
                       lhs.HeightMeters == rhs.HeightMeters;
            });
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

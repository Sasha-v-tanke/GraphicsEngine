#include "light_components.h"

#include <cmath>
#include <cstdint>
#include <utility>
#include <vector>

#include <GraphicsEngine/lib/common/metadata.h>
#include <GraphicsEngine/lib/common/schema_codec.h>
#include <GraphicsEngine/lib/common/type_registry.h>

namespace NRenderer {

namespace {

constexpr float MAX_COLOR_CHANNEL = 1.0e6F;
constexpr float MIN_COLOR_TEMPERATURE = 1000.0F;
constexpr float MAX_COLOR_TEMPERATURE = 40000.0F;
constexpr float MAX_INTENSITY = 1.0e9F;
constexpr float MAX_RANGE_METERS = 1.0e9F;
constexpr float MIN_AREA_SIZE_METERS = 1.0e-4F;
constexpr float MAX_AREA_SIZE_METERS = 1.0e6F;
constexpr float MAX_SPOT_ANGLE_RADIANS = 1.57079632679F;

std::optional<LightValidationError> ValidateNumber(float value,
                                                   ELightParameter parameter,
                                                   float minimum,
                                                   float maximum) noexcept {
    if (!std::isfinite(value)) {
        return LightValidationError{
                .Code = ELightValidationCode::NON_FINITE,
                .Parameter = parameter,
                .Value = value,
                .Minimum = minimum,
                .Maximum = maximum,
        };
    }
    if (value < minimum || value > maximum) {
        return LightValidationError{
                .Code = ELightValidationCode::OUT_OF_RANGE,
                .Parameter = parameter,
                .Value = value,
                .Minimum = minimum,
                .Maximum = maximum,
        };
    }
    return {};
}

std::optional<LightValidationError> ValidateCommon(const LightCommonSettings& common, float intensity) noexcept {
    if (const auto error =
                ValidateNumber(common.LinearColor.X, ELightParameter::COLOR_RED, 0.0F, MAX_COLOR_CHANNEL)) {
        return error;
    }
    if (const auto error =
                ValidateNumber(common.LinearColor.Y, ELightParameter::COLOR_GREEN, 0.0F, MAX_COLOR_CHANNEL)) {
        return error;
    }
    if (const auto error =
                ValidateNumber(common.LinearColor.Z, ELightParameter::COLOR_BLUE, 0.0F, MAX_COLOR_CHANNEL)) {
        return error;
    }
    if (common.ColorTemperatureKelvin) {
        if (const auto error = ValidateNumber(*common.ColorTemperatureKelvin,
                                              ELightParameter::COLOR_TEMPERATURE_KELVIN,
                                              MIN_COLOR_TEMPERATURE,
                                              MAX_COLOR_TEMPERATURE)) {
            return error;
        }
    }
    return ValidateNumber(intensity, ELightParameter::INTENSITY, 0.0F, MAX_INTENSITY);
}

NCommon::CodecField MakeCodecField(std::uint64_t id, NCommon::ECodecKind kind, std::uint8_t bits = 0) {
    return {
            .Id = {id},
            .Shape = {.Kind = kind, .Bits = bits},
            .Presence = NCommon::ECodecPresence::REQUIRED,
    };
}

NCommon::CodecSchema MakeSchema(NCommon::TypeId type, std::vector<NCommon::CodecField> fields) {
    return {
            .Key = {.Type = type, .Version = 1},
            .Fields = std::move(fields),
    };
}

std::vector<NCommon::CodecField> CommonFields() {
    return {
            MakeCodecField(1, NCommon::ECodecKind::BOOLEAN),
            MakeCodecField(2, NCommon::ECodecKind::FLOAT, 32),
            MakeCodecField(3, NCommon::ECodecKind::FLOAT, 32),
            MakeCodecField(4, NCommon::ECodecKind::FLOAT, 32),
            MakeCodecField(5, NCommon::ECodecKind::BOOLEAN),
            MakeCodecField(6, NCommon::ECodecKind::FLOAT, 32),
            MakeCodecField(7, NCommon::ECodecKind::FLOAT, 32),
            MakeCodecField(8, NCommon::ECodecKind::UNSIGNED_INTEGER, 64),
            MakeCodecField(9, NCommon::ECodecKind::BOOLEAN),
    };
}

} // namespace

LightResult<DirectionalLightComponent> DirectionalLightComponent::Create(const DirectionalLightSettings& settings) {
    DirectionalLightComponent result;
    if (const LightResult<void> applied = result.TrySet(settings); !applied) {
        return std::unexpected(applied.error());
    }
    return result;
}

LightResult<void> DirectionalLightComponent::TrySet(const DirectionalLightSettings& settings) noexcept {
    if (const auto error = ValidateCommon(settings.Common, settings.IlluminanceLux)) {
        return std::unexpected(*error);
    }
    m_enabled = settings.Common.Enabled;
    m_colorRed = settings.Common.LinearColor.X;
    m_colorGreen = settings.Common.LinearColor.Y;
    m_colorBlue = settings.Common.LinearColor.Z;
    m_hasColorTemperature = settings.Common.ColorTemperatureKelvin.has_value();
    m_colorTemperatureKelvin = settings.Common.ColorTemperatureKelvin.value_or(6500.0F);
    m_illuminanceLux = settings.IlluminanceLux;
    m_lightLayerMask = settings.Common.LightLayerMask;
    m_castsShadows = settings.Common.CastsShadows;
    return {};
}

DirectionalLightSettings DirectionalLightComponent::GetSettings() const noexcept {
    return {
            .Common = {
                    .Enabled = m_enabled,
                    .LinearColor = {m_colorRed, m_colorGreen, m_colorBlue},
                    .ColorTemperatureKelvin = m_hasColorTemperature ? std::optional{m_colorTemperatureKelvin}
                                                                    : std::nullopt,
                    .LightLayerMask = m_lightLayerMask,
                    .CastsShadows = m_castsShadows,
            },
            .IlluminanceLux = m_illuminanceLux,
    };
}

LightResult<PointLightComponent> PointLightComponent::Create(const PointLightSettings& settings) {
    PointLightComponent result;
    if (const LightResult<void> applied = result.TrySet(settings); !applied) {
        return std::unexpected(applied.error());
    }
    return result;
}

LightResult<void> PointLightComponent::TrySet(const PointLightSettings& settings) noexcept {
    if (const auto error = ValidateCommon(settings.Common, settings.LuminousIntensityCandela)) {
        return std::unexpected(*error);
    }
    if (const auto error =
                ValidateNumber(settings.RangeMeters, ELightParameter::RANGE_METERS, 0.0F, MAX_RANGE_METERS)) {
        return std::unexpected(*error);
    }
    m_enabled = settings.Common.Enabled;
    m_colorRed = settings.Common.LinearColor.X;
    m_colorGreen = settings.Common.LinearColor.Y;
    m_colorBlue = settings.Common.LinearColor.Z;
    m_hasColorTemperature = settings.Common.ColorTemperatureKelvin.has_value();
    m_colorTemperatureKelvin = settings.Common.ColorTemperatureKelvin.value_or(6500.0F);
    m_luminousIntensityCandela = settings.LuminousIntensityCandela;
    m_lightLayerMask = settings.Common.LightLayerMask;
    m_castsShadows = settings.Common.CastsShadows;
    m_rangeMeters = settings.RangeMeters;
    return {};
}

PointLightSettings PointLightComponent::GetSettings() const noexcept {
    return {
            .Common = {
                    .Enabled = m_enabled,
                    .LinearColor = {m_colorRed, m_colorGreen, m_colorBlue},
                    .ColorTemperatureKelvin = m_hasColorTemperature ? std::optional{m_colorTemperatureKelvin}
                                                                    : std::nullopt,
                    .LightLayerMask = m_lightLayerMask,
                    .CastsShadows = m_castsShadows,
            },
            .LuminousIntensityCandela = m_luminousIntensityCandela,
            .RangeMeters = m_rangeMeters,
    };
}

LightResult<SpotLightComponent> SpotLightComponent::Create(const SpotLightSettings& settings) {
    SpotLightComponent result;
    if (const LightResult<void> applied = result.TrySet(settings); !applied) {
        return std::unexpected(applied.error());
    }
    return result;
}

LightResult<void> SpotLightComponent::TrySet(const SpotLightSettings& settings) noexcept {
    if (const auto error = ValidateCommon(settings.Common, settings.LuminousIntensityCandela)) {
        return std::unexpected(*error);
    }
    if (const auto error =
                ValidateNumber(settings.RangeMeters, ELightParameter::RANGE_METERS, 0.0F, MAX_RANGE_METERS)) {
        return std::unexpected(*error);
    }
    if (const auto error = ValidateNumber(settings.InnerAngleRadians,
                                          ELightParameter::INNER_ANGLE_RADIANS,
                                          0.0F,
                                          MAX_SPOT_ANGLE_RADIANS)) {
        return std::unexpected(*error);
    }
    if (const auto error = ValidateNumber(settings.OuterAngleRadians,
                                          ELightParameter::OUTER_ANGLE_RADIANS,
                                          0.0F,
                                          MAX_SPOT_ANGLE_RADIANS)) {
        return std::unexpected(*error);
    }
    if (settings.InnerAngleRadians > settings.OuterAngleRadians) {
        return std::unexpected(LightValidationError{
                .Code = ELightValidationCode::INVALID_RELATION,
                .Parameter = ELightParameter::INNER_ANGLE_RADIANS,
                .Value = settings.InnerAngleRadians,
                .Minimum = 0.0F,
                .Maximum = settings.OuterAngleRadians,
        });
    }
    m_enabled = settings.Common.Enabled;
    m_colorRed = settings.Common.LinearColor.X;
    m_colorGreen = settings.Common.LinearColor.Y;
    m_colorBlue = settings.Common.LinearColor.Z;
    m_hasColorTemperature = settings.Common.ColorTemperatureKelvin.has_value();
    m_colorTemperatureKelvin = settings.Common.ColorTemperatureKelvin.value_or(6500.0F);
    m_luminousIntensityCandela = settings.LuminousIntensityCandela;
    m_lightLayerMask = settings.Common.LightLayerMask;
    m_castsShadows = settings.Common.CastsShadows;
    m_rangeMeters = settings.RangeMeters;
    m_innerAngleRadians = settings.InnerAngleRadians;
    m_outerAngleRadians = settings.OuterAngleRadians;
    return {};
}

LightResult<void> SpotLightComponent::TrySetAngles(float innerAngleRadians, float outerAngleRadians) noexcept {
    SpotLightSettings candidate = GetSettings();
    candidate.InnerAngleRadians = innerAngleRadians;
    candidate.OuterAngleRadians = outerAngleRadians;
    return TrySet(candidate);
}

SpotLightSettings SpotLightComponent::GetSettings() const noexcept {
    return {
            .Common = {
                    .Enabled = m_enabled,
                    .LinearColor = {m_colorRed, m_colorGreen, m_colorBlue},
                    .ColorTemperatureKelvin = m_hasColorTemperature ? std::optional{m_colorTemperatureKelvin}
                                                                    : std::nullopt,
                    .LightLayerMask = m_lightLayerMask,
                    .CastsShadows = m_castsShadows,
            },
            .LuminousIntensityCandela = m_luminousIntensityCandela,
            .RangeMeters = m_rangeMeters,
            .InnerAngleRadians = m_innerAngleRadians,
            .OuterAngleRadians = m_outerAngleRadians,
    };
}

LightResult<AreaLightComponent> AreaLightComponent::Create(const AreaLightSettings& settings) {
    AreaLightComponent result;
    if (const LightResult<void> applied = result.TrySet(settings); !applied) {
        return std::unexpected(applied.error());
    }
    return result;
}

LightResult<void> AreaLightComponent::TrySet(const AreaLightSettings& settings) noexcept {
    if (const auto error = ValidateCommon(settings.Common, settings.LuminanceNits)) {
        return std::unexpected(*error);
    }
    if (settings.Shape != EAreaLightShape::RECTANGLE && settings.Shape != EAreaLightShape::DISK) {
        return std::unexpected(LightValidationError{
                .Code = ELightValidationCode::OUT_OF_RANGE,
                .Parameter = ELightParameter::SHAPE,
        });
    }
    if (const auto error = ValidateNumber(settings.WidthMeters,
                                          ELightParameter::WIDTH_METERS,
                                          MIN_AREA_SIZE_METERS,
                                          MAX_AREA_SIZE_METERS)) {
        return std::unexpected(*error);
    }
    if (const auto error = ValidateNumber(settings.HeightMeters,
                                          ELightParameter::HEIGHT_METERS,
                                          MIN_AREA_SIZE_METERS,
                                          MAX_AREA_SIZE_METERS)) {
        return std::unexpected(*error);
    }
    if (settings.Shape == EAreaLightShape::DISK && settings.WidthMeters != settings.HeightMeters) {
        return std::unexpected(LightValidationError{
                .Code = ELightValidationCode::INVALID_RELATION,
                .Parameter = ELightParameter::SHAPE,
                .Value = settings.WidthMeters,
                .Minimum = settings.HeightMeters,
                .Maximum = settings.HeightMeters,
        });
    }
    m_enabled = settings.Common.Enabled;
    m_colorRed = settings.Common.LinearColor.X;
    m_colorGreen = settings.Common.LinearColor.Y;
    m_colorBlue = settings.Common.LinearColor.Z;
    m_hasColorTemperature = settings.Common.ColorTemperatureKelvin.has_value();
    m_colorTemperatureKelvin = settings.Common.ColorTemperatureKelvin.value_or(6500.0F);
    m_luminanceNits = settings.LuminanceNits;
    m_lightLayerMask = settings.Common.LightLayerMask;
    m_castsShadows = settings.Common.CastsShadows;
    m_isDisk = settings.Shape == EAreaLightShape::DISK;
    m_widthMeters = settings.WidthMeters;
    m_heightMeters = settings.HeightMeters;
    return {};
}

AreaLightSettings AreaLightComponent::GetSettings() const noexcept {
    return {
            .Common = {
                    .Enabled = m_enabled,
                    .LinearColor = {m_colorRed, m_colorGreen, m_colorBlue},
                    .ColorTemperatureKelvin = m_hasColorTemperature ? std::optional{m_colorTemperatureKelvin}
                                                                    : std::nullopt,
                    .LightLayerMask = m_lightLayerMask,
                    .CastsShadows = m_castsShadows,
            },
            .LuminanceNits = m_luminanceNits,
            .Shape = m_isDisk ? EAreaLightShape::DISK : EAreaLightShape::RECTANGLE,
            .WidthMeters = m_widthMeters,
            .HeightMeters = m_heightMeters,
    };
}

void RegisterLightComponents(NCommon::TypeRegistry& registry) {
    registry.Register<DirectionalLightComponent>(
            {0x4C49540000002371ULL},
            "Renderer.DirectionalLightComponent",
            1,
            NCommon::ETypeKind::COMPONENT,
            {GRAPHICS_ENGINE_METADATA_FIELD(DirectionalLightComponent, m_enabled, 1, "Enabled"),
             GRAPHICS_ENGINE_METADATA_FIELD(DirectionalLightComponent, m_colorRed, 2, "ColorR"),
             GRAPHICS_ENGINE_METADATA_FIELD(DirectionalLightComponent, m_colorGreen, 3, "ColorG"),
             GRAPHICS_ENGINE_METADATA_FIELD(DirectionalLightComponent, m_colorBlue, 4, "ColorB"),
             GRAPHICS_ENGINE_METADATA_FIELD(DirectionalLightComponent, m_hasColorTemperature, 5, "HasColorTemperature"),
             GRAPHICS_ENGINE_METADATA_FIELD(DirectionalLightComponent,
                                            m_colorTemperatureKelvin,
                                            6,
                                            "ColorTemperatureKelvin"),
             GRAPHICS_ENGINE_METADATA_FIELD(DirectionalLightComponent, m_illuminanceLux, 7, "IlluminanceLux"),
             GRAPHICS_ENGINE_METADATA_FIELD(DirectionalLightComponent, m_lightLayerMask, 8, "LightLayerMask"),
             GRAPHICS_ENGINE_METADATA_FIELD(DirectionalLightComponent, m_castsShadows, 9, "CastsShadows")});
    registry.Register<PointLightComponent>(
            {0x4C49540000002372ULL},
            "Renderer.PointLightComponent",
            1,
            NCommon::ETypeKind::COMPONENT,
            {GRAPHICS_ENGINE_METADATA_FIELD(PointLightComponent, m_enabled, 1, "Enabled"),
             GRAPHICS_ENGINE_METADATA_FIELD(PointLightComponent, m_colorRed, 2, "ColorR"),
             GRAPHICS_ENGINE_METADATA_FIELD(PointLightComponent, m_colorGreen, 3, "ColorG"),
             GRAPHICS_ENGINE_METADATA_FIELD(PointLightComponent, m_colorBlue, 4, "ColorB"),
             GRAPHICS_ENGINE_METADATA_FIELD(PointLightComponent, m_hasColorTemperature, 5, "HasColorTemperature"),
             GRAPHICS_ENGINE_METADATA_FIELD(PointLightComponent,
                                            m_colorTemperatureKelvin,
                                            6,
                                            "ColorTemperatureKelvin"),
             GRAPHICS_ENGINE_METADATA_FIELD(PointLightComponent,
                                            m_luminousIntensityCandela,
                                            7,
                                            "LuminousIntensityCandela"),
             GRAPHICS_ENGINE_METADATA_FIELD(PointLightComponent, m_lightLayerMask, 8, "LightLayerMask"),
             GRAPHICS_ENGINE_METADATA_FIELD(PointLightComponent, m_castsShadows, 9, "CastsShadows"),
             GRAPHICS_ENGINE_METADATA_FIELD(PointLightComponent, m_rangeMeters, 10, "RangeMeters")});
    registry.Register<SpotLightComponent>(
            {0x4C49540000002373ULL},
            "Renderer.SpotLightComponent",
            1,
            NCommon::ETypeKind::COMPONENT,
            {GRAPHICS_ENGINE_METADATA_FIELD(SpotLightComponent, m_enabled, 1, "Enabled"),
             GRAPHICS_ENGINE_METADATA_FIELD(SpotLightComponent, m_colorRed, 2, "ColorR"),
             GRAPHICS_ENGINE_METADATA_FIELD(SpotLightComponent, m_colorGreen, 3, "ColorG"),
             GRAPHICS_ENGINE_METADATA_FIELD(SpotLightComponent, m_colorBlue, 4, "ColorB"),
             GRAPHICS_ENGINE_METADATA_FIELD(SpotLightComponent, m_hasColorTemperature, 5, "HasColorTemperature"),
             GRAPHICS_ENGINE_METADATA_FIELD(SpotLightComponent,
                                            m_colorTemperatureKelvin,
                                            6,
                                            "ColorTemperatureKelvin"),
             GRAPHICS_ENGINE_METADATA_FIELD(SpotLightComponent,
                                            m_luminousIntensityCandela,
                                            7,
                                            "LuminousIntensityCandela"),
             GRAPHICS_ENGINE_METADATA_FIELD(SpotLightComponent, m_lightLayerMask, 8, "LightLayerMask"),
             GRAPHICS_ENGINE_METADATA_FIELD(SpotLightComponent, m_castsShadows, 9, "CastsShadows"),
             GRAPHICS_ENGINE_METADATA_FIELD(SpotLightComponent, m_rangeMeters, 10, "RangeMeters"),
             GRAPHICS_ENGINE_METADATA_FIELD(SpotLightComponent, m_innerAngleRadians, 11, "InnerAngleRadians"),
             GRAPHICS_ENGINE_METADATA_FIELD(SpotLightComponent, m_outerAngleRadians, 12, "OuterAngleRadians")});
    registry.Register<AreaLightComponent>(
            {0x4C49540000002374ULL},
            "Renderer.AreaLightComponent",
            1,
            NCommon::ETypeKind::COMPONENT,
            {GRAPHICS_ENGINE_METADATA_FIELD(AreaLightComponent, m_enabled, 1, "Enabled"),
             GRAPHICS_ENGINE_METADATA_FIELD(AreaLightComponent, m_colorRed, 2, "ColorR"),
             GRAPHICS_ENGINE_METADATA_FIELD(AreaLightComponent, m_colorGreen, 3, "ColorG"),
             GRAPHICS_ENGINE_METADATA_FIELD(AreaLightComponent, m_colorBlue, 4, "ColorB"),
             GRAPHICS_ENGINE_METADATA_FIELD(AreaLightComponent, m_hasColorTemperature, 5, "HasColorTemperature"),
             GRAPHICS_ENGINE_METADATA_FIELD(AreaLightComponent,
                                            m_colorTemperatureKelvin,
                                            6,
                                            "ColorTemperatureKelvin"),
             GRAPHICS_ENGINE_METADATA_FIELD(AreaLightComponent, m_luminanceNits, 7, "LuminanceNits"),
             GRAPHICS_ENGINE_METADATA_FIELD(AreaLightComponent, m_lightLayerMask, 8, "LightLayerMask"),
             GRAPHICS_ENGINE_METADATA_FIELD(AreaLightComponent, m_castsShadows, 9, "CastsShadows"),
             GRAPHICS_ENGINE_METADATA_FIELD(AreaLightComponent, m_isDisk, 10, "IsDisk"),
             GRAPHICS_ENGINE_METADATA_FIELD(AreaLightComponent, m_widthMeters, 11, "WidthMeters"),
             GRAPHICS_ENGINE_METADATA_FIELD(AreaLightComponent, m_heightMeters, 12, "HeightMeters")});
}

std::vector<NCommon::CodecSchema> MakeLightCodecSchemas() {
    std::vector<NCommon::CodecSchema> schemas;
    schemas.push_back(MakeSchema({0x4C49540000002371ULL}, CommonFields()));

    std::vector<NCommon::CodecField> point = CommonFields();
    point.push_back(MakeCodecField(10, NCommon::ECodecKind::FLOAT, 32));
    schemas.push_back(MakeSchema({0x4C49540000002372ULL}, std::move(point)));

    std::vector<NCommon::CodecField> spot = CommonFields();
    spot.push_back(MakeCodecField(10, NCommon::ECodecKind::FLOAT, 32));
    spot.push_back(MakeCodecField(11, NCommon::ECodecKind::FLOAT, 32));
    spot.push_back(MakeCodecField(12, NCommon::ECodecKind::FLOAT, 32));
    schemas.push_back(MakeSchema({0x4C49540000002373ULL}, std::move(spot)));

    std::vector<NCommon::CodecField> area = CommonFields();
    area.push_back(MakeCodecField(10, NCommon::ECodecKind::BOOLEAN));
    area.push_back(MakeCodecField(11, NCommon::ECodecKind::FLOAT, 32));
    area.push_back(MakeCodecField(12, NCommon::ECodecKind::FLOAT, 32));
    schemas.push_back(MakeSchema({0x4C49540000002374ULL}, std::move(area)));
    return schemas;
}

} // namespace NRenderer

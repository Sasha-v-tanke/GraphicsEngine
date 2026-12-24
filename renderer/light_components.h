#pragma once

#include <cstdint>
#include <expected>
#include <optional>
#include <vector>

#include <GraphicsEngine/math/vector.h>

namespace NCommon {
class TypeRegistry;
struct CodecSchema;
} // namespace NCommon

namespace NRenderer {

enum class ELightValidationCode {
    NON_FINITE,
    OUT_OF_RANGE,
    INVALID_RELATION,
};

enum class ELightParameter {
    COLOR_RED,
    COLOR_GREEN,
    COLOR_BLUE,
    COLOR_TEMPERATURE_KELVIN,
    INTENSITY,
    RANGE_METERS,
    INNER_ANGLE_RADIANS,
    OUTER_ANGLE_RADIANS,
    WIDTH_METERS,
    HEIGHT_METERS,
    SHAPE,
};

struct LightValidationError {
    ELightValidationCode Code = ELightValidationCode::OUT_OF_RANGE;
    ELightParameter Parameter = ELightParameter::INTENSITY;
    float Value = 0.0F;
    float Minimum = 0.0F;
    float Maximum = 0.0F;
};

template<typename T>
using LightResult = std::expected<T, LightValidationError>;

struct LightCommonSettings {
    bool Enabled = true;
    NMath::Vec3 LinearColor{1.0F, 1.0F, 1.0F};
    std::optional<float> ColorTemperatureKelvin;
    std::uint64_t LightLayerMask = ~std::uint64_t{0};
    bool CastsShadows = false;
};

struct DirectionalLightSettings {
    LightCommonSettings Common;
    float IlluminanceLux = 1.0F;
};

struct PointLightSettings {
    LightCommonSettings Common;
    float LuminousIntensityCandela = 1.0F;
    float RangeMeters = 10.0F;
};

struct SpotLightSettings {
    LightCommonSettings Common;
    float LuminousIntensityCandela = 1.0F;
    float RangeMeters = 10.0F;
    float InnerAngleRadians = 0.34906584F;
    float OuterAngleRadians = 0.52359879F;
};

enum class EAreaLightShape {
    RECTANGLE,
    DISK,
};

struct AreaLightSettings {
    LightCommonSettings Common;
    float LuminanceNits = 1.0F;
    EAreaLightShape Shape = EAreaLightShape::RECTANGLE;
    float WidthMeters = 1.0F;
    float HeightMeters = 1.0F;
};

void RegisterLightComponents(NCommon::TypeRegistry& registry);
[[nodiscard]] std::vector<NCommon::CodecSchema> MakeLightCodecSchemas();

class DirectionalLightComponent final {
public:
    DirectionalLightComponent() = default;
    DirectionalLightComponent(const DirectionalLightComponent&) = default;
    DirectionalLightComponent& operator=(const DirectionalLightComponent&) = default;
    DirectionalLightComponent(DirectionalLightComponent&&) noexcept = default;
    DirectionalLightComponent& operator=(DirectionalLightComponent&&) noexcept = default;

    [[nodiscard]] static LightResult<DirectionalLightComponent> Create(const DirectionalLightSettings& settings);
    [[nodiscard]] LightResult<void> TrySet(const DirectionalLightSettings& settings) noexcept;
    [[nodiscard]] DirectionalLightSettings GetSettings() const noexcept;

private:
    bool m_enabled = true;
    float m_colorRed = 1.0F;
    float m_colorGreen = 1.0F;
    float m_colorBlue = 1.0F;
    bool m_hasColorTemperature = false;
    float m_colorTemperatureKelvin = 6500.0F;
    float m_illuminanceLux = 1.0F;
    std::uint64_t m_lightLayerMask = ~std::uint64_t{0};
    bool m_castsShadows = false;

    friend void RegisterLightComponents(NCommon::TypeRegistry& registry);
};

class PointLightComponent final {
public:
    PointLightComponent() = default;
    PointLightComponent(const PointLightComponent&) = default;
    PointLightComponent& operator=(const PointLightComponent&) = default;
    PointLightComponent(PointLightComponent&&) noexcept = default;
    PointLightComponent& operator=(PointLightComponent&&) noexcept = default;

    [[nodiscard]] static LightResult<PointLightComponent> Create(const PointLightSettings& settings);
    [[nodiscard]] LightResult<void> TrySet(const PointLightSettings& settings) noexcept;
    [[nodiscard]] PointLightSettings GetSettings() const noexcept;

private:
    bool m_enabled = true;
    float m_colorRed = 1.0F;
    float m_colorGreen = 1.0F;
    float m_colorBlue = 1.0F;
    bool m_hasColorTemperature = false;
    float m_colorTemperatureKelvin = 6500.0F;
    float m_luminousIntensityCandela = 1.0F;
    std::uint64_t m_lightLayerMask = ~std::uint64_t{0};
    bool m_castsShadows = false;
    float m_rangeMeters = 10.0F;

    friend void RegisterLightComponents(NCommon::TypeRegistry& registry);
};

class SpotLightComponent final {
public:
    SpotLightComponent() = default;
    SpotLightComponent(const SpotLightComponent&) = default;
    SpotLightComponent& operator=(const SpotLightComponent&) = default;
    SpotLightComponent(SpotLightComponent&&) noexcept = default;
    SpotLightComponent& operator=(SpotLightComponent&&) noexcept = default;

    [[nodiscard]] static LightResult<SpotLightComponent> Create(const SpotLightSettings& settings);
    [[nodiscard]] LightResult<void> TrySet(const SpotLightSettings& settings) noexcept;
    [[nodiscard]] LightResult<void> TrySetAngles(float innerAngleRadians, float outerAngleRadians) noexcept;
    [[nodiscard]] SpotLightSettings GetSettings() const noexcept;

private:
    bool m_enabled = true;
    float m_colorRed = 1.0F;
    float m_colorGreen = 1.0F;
    float m_colorBlue = 1.0F;
    bool m_hasColorTemperature = false;
    float m_colorTemperatureKelvin = 6500.0F;
    float m_luminousIntensityCandela = 1.0F;
    std::uint64_t m_lightLayerMask = ~std::uint64_t{0};
    bool m_castsShadows = false;
    float m_rangeMeters = 10.0F;
    float m_innerAngleRadians = 0.34906584F;
    float m_outerAngleRadians = 0.52359879F;

    friend void RegisterLightComponents(NCommon::TypeRegistry& registry);
};

class AreaLightComponent final {
public:
    AreaLightComponent() = default;
    AreaLightComponent(const AreaLightComponent&) = default;
    AreaLightComponent& operator=(const AreaLightComponent&) = default;
    AreaLightComponent(AreaLightComponent&&) noexcept = default;
    AreaLightComponent& operator=(AreaLightComponent&&) noexcept = default;

    [[nodiscard]] static LightResult<AreaLightComponent> Create(const AreaLightSettings& settings);
    [[nodiscard]] LightResult<void> TrySet(const AreaLightSettings& settings) noexcept;
    [[nodiscard]] AreaLightSettings GetSettings() const noexcept;

private:
    bool m_enabled = true;
    float m_colorRed = 1.0F;
    float m_colorGreen = 1.0F;
    float m_colorBlue = 1.0F;
    bool m_hasColorTemperature = false;
    float m_colorTemperatureKelvin = 6500.0F;
    float m_luminanceNits = 1.0F;
    std::uint64_t m_lightLayerMask = ~std::uint64_t{0};
    bool m_castsShadows = false;
    bool m_isDisk = false;
    float m_widthMeters = 1.0F;
    float m_heightMeters = 1.0F;

    friend void RegisterLightComponents(NCommon::TypeRegistry& registry);
};

} // namespace NRenderer

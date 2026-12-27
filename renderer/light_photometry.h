#pragma once

#include <expected>

namespace NRenderer {

struct LuminousFluxLumen {
    float Value = 0.0F;
};

struct SolidAngleSteradians {
    float Value = 0.0F;
};

struct LuminousIntensityCandela {
    float Value = 0.0F;
};

struct DistanceMeters {
    float Value = 0.0F;
};

struct IncidenceCosine {
    float Value = 1.0F;
};

struct IlluminanceLux {
    float Value = 0.0F;
};

enum class EPhotometryErrorCode {
    NON_FINITE,
    OUT_OF_RANGE,
    INVALID_RELATION,
    ZERO_SOLID_ANGLE,
    ZERO_DISTANCE,
    RESULT_NOT_REPRESENTABLE,
};

enum class EPhotometryParameter {
    LUMINOUS_FLUX,
    SOLID_ANGLE,
    LUMINOUS_INTENSITY,
    DISTANCE,
    INCIDENCE_COSINE,
    ILLUMINANCE,
    ATTENUATION,
    MINIMUM_DISTANCE,
    RANGE,
    FADE_START_DISTANCE,
    ANGLE_FROM_FORWARD,
    INNER_HALF_ANGLE,
    OUTER_HALF_ANGLE,
    COLOR_TEMPERATURE_KELVIN,
};

struct PhotometryError {
    EPhotometryErrorCode Code = EPhotometryErrorCode::OUT_OF_RANGE;
    EPhotometryParameter Parameter = EPhotometryParameter::LUMINOUS_FLUX;
    float Value = 0.0F;
    float Minimum = 0.0F;
    float Maximum = 0.0F;
};

template<typename T>
using PhotometryResult = std::expected<T, PhotometryError>;

// Returns average candela for a uniform distribution over the explicitly supplied solid angle.
[[nodiscard]] PhotometryResult<LuminousIntensityCandela>
LuminousFluxToAverageCandela(LuminousFluxLumen luminousFlux, SolidAngleSteradians solidAngle) noexcept;

// Applies E = I * max(cosine, 0) / distance^2 for a point source and a front-facing surface.
[[nodiscard]] PhotometryResult<IlluminanceLux> CandelaToIlluminance(LuminousIntensityCandela intensity,
                                                                    DistanceMeters distance,
                                                                    IncidenceCosine incidenceCosine) noexcept;

} // namespace NRenderer

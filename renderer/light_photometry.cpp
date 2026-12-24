#include "light_photometry.h"
#include "light_photometry_internal.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>

namespace NRenderer {

namespace {

constexpr double MAX_SOLID_ANGLE_STERADIANS = 12.56637061435917295385;
constexpr double MAX_FLOAT_VALUE = static_cast<double>(std::numeric_limits<float>::max());

PhotometryError MakeError(EPhotometryErrorCode code,
                          EPhotometryParameter parameter,
                          float value,
                          float minimum,
                          float maximum) noexcept {
    return {
            .Code = code,
            .Parameter = parameter,
            .Value = value,
            .Minimum = minimum,
            .Maximum = maximum,
    };
}

PhotometryResult<void> ValidateNonNegativeFinite(float value, EPhotometryParameter parameter) noexcept {
    if (!std::isfinite(value)) {
        return std::unexpected(
                MakeError(EPhotometryErrorCode::NON_FINITE, parameter, value, 0.0F, std::numeric_limits<float>::max()));
    }
    if (value < 0.0F) {
        return std::unexpected(MakeError(EPhotometryErrorCode::OUT_OF_RANGE,
                                         parameter,
                                         value,
                                         0.0F,
                                         std::numeric_limits<float>::max()));
    }
    return {};
}

PhotometryResult<float> ToFloat(double value, EPhotometryParameter parameter) noexcept {
    if (!std::isfinite(value) || value > MAX_FLOAT_VALUE || value < 0.0) {
        return std::unexpected(MakeError(EPhotometryErrorCode::RESULT_NOT_REPRESENTABLE,
                                         parameter,
                                         static_cast<float>(value),
                                         0.0F,
                                         std::numeric_limits<float>::max()));
    }
    const float converted = static_cast<float>(value);
    if (value > 0.0 && converted == 0.0F) {
        return std::unexpected(MakeError(EPhotometryErrorCode::RESULT_NOT_REPRESENTABLE,
                                         parameter,
                                         0.0F,
                                         std::numeric_limits<float>::denorm_min(),
                                         std::numeric_limits<float>::max()));
    }
    return converted;
}

} // namespace

PhotometryResult<LuminousIntensityCandela> LuminousFluxToAverageCandela(LuminousFluxLumen luminousFlux,
                                                                        SolidAngleSteradians solidAngle) noexcept {
    if (const PhotometryResult<void> valid =
                ValidateNonNegativeFinite(luminousFlux.Value, EPhotometryParameter::LUMINOUS_FLUX);
        !valid) {
        return std::unexpected(valid.error());
    }
    if (!std::isfinite(solidAngle.Value)) {
        return std::unexpected(MakeError(EPhotometryErrorCode::NON_FINITE,
                                         EPhotometryParameter::SOLID_ANGLE,
                                         solidAngle.Value,
                                         0.0F,
                                         static_cast<float>(MAX_SOLID_ANGLE_STERADIANS)));
    }
    if (solidAngle.Value <= 0.0F || solidAngle.Value > static_cast<float>(MAX_SOLID_ANGLE_STERADIANS)) {
        const EPhotometryErrorCode code =
                solidAngle.Value == 0.0F ? EPhotometryErrorCode::ZERO_SOLID_ANGLE : EPhotometryErrorCode::OUT_OF_RANGE;
        return std::unexpected(MakeError(code,
                                         EPhotometryParameter::SOLID_ANGLE,
                                         solidAngle.Value,
                                         std::numeric_limits<float>::denorm_min(),
                                         static_cast<float>(MAX_SOLID_ANGLE_STERADIANS)));
    }
    const PhotometryResult<float> intensity =
            ToFloat(static_cast<double>(luminousFlux.Value) / static_cast<double>(solidAngle.Value),
                    EPhotometryParameter::LUMINOUS_INTENSITY);
    if (!intensity) {
        return std::unexpected(intensity.error());
    }
    return LuminousIntensityCandela{.Value = *intensity};
}

PhotometryResult<IlluminanceLux> CandelaToIlluminance(LuminousIntensityCandela intensity,
                                                      DistanceMeters distance,
                                                      IncidenceCosine incidenceCosine) noexcept {
    if (const PhotometryResult<void> valid =
                ValidateNonNegativeFinite(intensity.Value, EPhotometryParameter::LUMINOUS_INTENSITY);
        !valid) {
        return std::unexpected(valid.error());
    }
    if (!std::isfinite(distance.Value)) {
        return std::unexpected(MakeError(EPhotometryErrorCode::NON_FINITE,
                                         EPhotometryParameter::DISTANCE,
                                         distance.Value,
                                         0.0F,
                                         std::numeric_limits<float>::max()));
    }
    if (distance.Value <= 0.0F) {
        return std::unexpected(MakeError(EPhotometryErrorCode::ZERO_DISTANCE,
                                         EPhotometryParameter::DISTANCE,
                                         distance.Value,
                                         std::numeric_limits<float>::denorm_min(),
                                         std::numeric_limits<float>::max()));
    }
    if (!std::isfinite(incidenceCosine.Value)) {
        return std::unexpected(MakeError(EPhotometryErrorCode::NON_FINITE,
                                         EPhotometryParameter::INCIDENCE_COSINE,
                                         incidenceCosine.Value,
                                         -1.0F,
                                         1.0F));
    }
    if (incidenceCosine.Value < -1.0F || incidenceCosine.Value > 1.0F) {
        return std::unexpected(MakeError(EPhotometryErrorCode::OUT_OF_RANGE,
                                         EPhotometryParameter::INCIDENCE_COSINE,
                                         incidenceCosine.Value,
                                         -1.0F,
                                         1.0F));
    }
    if (intensity.Value == 0.0F || incidenceCosine.Value <= 0.0F) {
        return IlluminanceLux{};
    }
    const double distanceSquared = static_cast<double>(distance.Value) * static_cast<double>(distance.Value);
    const double illuminance =
            static_cast<double>(intensity.Value) * static_cast<double>(incidenceCosine.Value) / distanceSquared;
    const PhotometryResult<float> value = ToFloat(illuminance, EPhotometryParameter::ILLUMINANCE);
    if (!value) {
        return std::unexpected(value.error());
    }
    return IlluminanceLux{.Value = *value};
}

namespace NInternal {

namespace {

constexpr double PI = 3.1415926535897932384626433832795;
constexpr double MAX_SPOT_HALF_ANGLE = PI / 2.0;
constexpr double MIN_COLOR_TEMPERATURE_KELVIN = 1000.0;
constexpr double MAX_COLOR_TEMPERATURE_KELVIN = 40000.0;
constexpr double PLANCK_SECOND_RADIATION_CONSTANT_ITS90 = 1.4388e-2;

PhotometryResult<void> ValidateNonNegative(float value, EPhotometryParameter parameter) noexcept {
    if (!std::isfinite(value)) {
        return std::unexpected(
                MakeError(EPhotometryErrorCode::NON_FINITE, parameter, value, 0.0F, std::numeric_limits<float>::max()));
    }
    if (value < 0.0F) {
        return std::unexpected(MakeError(EPhotometryErrorCode::OUT_OF_RANGE,
                                         parameter,
                                         value,
                                         0.0F,
                                         std::numeric_limits<float>::max()));
    }
    return {};
}

double Smoothstep(double value) noexcept {
    const double t = std::clamp(value, 0.0, 1.0);
    return t * t * (3.0 - 2.0 * t);
}

struct CieXyz {
    double X = 0.0;
    double Y = 0.0;
    double Z = 0.0;
};

double GaussianLobe(double amplitude,
                    double center,
                    double leftScale,
                    double rightScale,
                    double wavelengthNanometers) noexcept {
    const double scale = wavelengthNanometers < center ? leftScale : rightScale;
    const double offset = (wavelengthNanometers - center) * scale;
    return amplitude * std::exp(-0.5 * offset * offset);
}

CieXyz Cie1931TwoDegreeObserver(double wavelengthNanometers) noexcept {
    // Wyman, Sloan and Shirley, JCGT 2(2), 2013, Eq. (4), Table 1.
    return {
            .X = GaussianLobe(0.362, 442.0, 0.0624, 0.0374, wavelengthNanometers) +
                 GaussianLobe(1.056, 599.8, 0.0264, 0.0323, wavelengthNanometers) +
                 GaussianLobe(-0.065, 501.1, 0.0490, 0.0382, wavelengthNanometers),
            .Y = GaussianLobe(0.821, 568.8, 0.0213, 0.0247, wavelengthNanometers) +
                 GaussianLobe(0.286, 530.9, 0.0613, 0.0322, wavelengthNanometers),
            .Z = GaussianLobe(1.217, 437.0, 0.0845, 0.0278, wavelengthNanometers) +
                 GaussianLobe(0.681, 459.0, 0.0385, 0.0725, wavelengthNanometers),
    };
}

} // namespace

PhotometryResult<float> CalculateInverseSquareAttenuation(DistanceMeters distance,
                                                          DistanceMeters minimumDistance) noexcept {
    if (const PhotometryResult<void> valid = ValidateNonNegative(distance.Value, EPhotometryParameter::DISTANCE);
        !valid) {
        return std::unexpected(valid.error());
    }
    if (!std::isfinite(minimumDistance.Value)) {
        return std::unexpected(MakeError(EPhotometryErrorCode::NON_FINITE,
                                         EPhotometryParameter::MINIMUM_DISTANCE,
                                         minimumDistance.Value,
                                         std::numeric_limits<float>::denorm_min(),
                                         std::numeric_limits<float>::max()));
    }
    if (minimumDistance.Value <= 0.0F) {
        return std::unexpected(MakeError(EPhotometryErrorCode::OUT_OF_RANGE,
                                         EPhotometryParameter::MINIMUM_DISTANCE,
                                         minimumDistance.Value,
                                         std::numeric_limits<float>::denorm_min(),
                                         std::numeric_limits<float>::max()));
    }
    const double effectiveDistance =
            std::max(static_cast<double>(distance.Value), static_cast<double>(minimumDistance.Value));
    const double attenuation = 1.0 / (effectiveDistance * effectiveDistance);
    return ToFloat(attenuation, EPhotometryParameter::ATTENUATION);
}

PhotometryResult<float>
CalculateBoundedRangeFalloff(DistanceMeters distance, DistanceMeters range, DistanceMeters fadeStartDistance) noexcept {
    if (const PhotometryResult<void> valid = ValidateNonNegative(distance.Value, EPhotometryParameter::DISTANCE);
        !valid) {
        return std::unexpected(valid.error());
    }
    if (const PhotometryResult<void> valid = ValidateNonNegative(range.Value, EPhotometryParameter::RANGE); !valid) {
        return std::unexpected(valid.error());
    }
    if (const PhotometryResult<void> valid =
                ValidateNonNegative(fadeStartDistance.Value, EPhotometryParameter::FADE_START_DISTANCE);
        !valid) {
        return std::unexpected(valid.error());
    }
    if (fadeStartDistance.Value > range.Value) {
        return std::unexpected(MakeError(EPhotometryErrorCode::INVALID_RELATION,
                                         EPhotometryParameter::FADE_START_DISTANCE,
                                         fadeStartDistance.Value,
                                         0.0F,
                                         range.Value));
    }
    if (range.Value == 0.0F || distance.Value >= range.Value) {
        return 0.0F;
    }
    if (distance.Value <= fadeStartDistance.Value) {
        return 1.0F;
    }
    if (fadeStartDistance.Value == range.Value) {
        return 1.0F;
    }
    const double fadeStart = static_cast<double>(fadeStartDistance.Value);
    const double fadeRange = static_cast<double>(range.Value);
    const double normalizedDistance = (static_cast<double>(distance.Value) - fadeStart) / (fadeRange - fadeStart);
    return static_cast<float>(1.0 - Smoothstep(normalizedDistance));
}

PhotometryResult<float> CalculateSpotAngularFalloff(AngleRadians angleFromForward,
                                                    AngleRadians innerHalfAngle,
                                                    AngleRadians outerHalfAngle) noexcept {
    const float values[] = {angleFromForward.Value, innerHalfAngle.Value, outerHalfAngle.Value};
    const EPhotometryParameter parameters[] = {EPhotometryParameter::ANGLE_FROM_FORWARD,
                                               EPhotometryParameter::INNER_HALF_ANGLE,
                                               EPhotometryParameter::OUTER_HALF_ANGLE};
    for (std::size_t index = 0; index < 3; ++index) {
        if (!std::isfinite(values[index])) {
            return std::unexpected(MakeError(EPhotometryErrorCode::NON_FINITE,
                                             parameters[index],
                                             values[index],
                                             0.0F,
                                             static_cast<float>(PI)));
        }
    }
    if (angleFromForward.Value < 0.0F || angleFromForward.Value > static_cast<float>(PI)) {
        return std::unexpected(MakeError(EPhotometryErrorCode::OUT_OF_RANGE,
                                         EPhotometryParameter::ANGLE_FROM_FORWARD,
                                         angleFromForward.Value,
                                         0.0F,
                                         static_cast<float>(PI)));
    }
    if (innerHalfAngle.Value < 0.0F || innerHalfAngle.Value > static_cast<float>(MAX_SPOT_HALF_ANGLE)) {
        return std::unexpected(MakeError(EPhotometryErrorCode::OUT_OF_RANGE,
                                         EPhotometryParameter::INNER_HALF_ANGLE,
                                         innerHalfAngle.Value,
                                         0.0F,
                                         static_cast<float>(MAX_SPOT_HALF_ANGLE)));
    }
    if (outerHalfAngle.Value < 0.0F || outerHalfAngle.Value > static_cast<float>(MAX_SPOT_HALF_ANGLE)) {
        return std::unexpected(MakeError(EPhotometryErrorCode::OUT_OF_RANGE,
                                         EPhotometryParameter::OUTER_HALF_ANGLE,
                                         outerHalfAngle.Value,
                                         0.0F,
                                         static_cast<float>(MAX_SPOT_HALF_ANGLE)));
    }
    if (innerHalfAngle.Value > outerHalfAngle.Value) {
        return std::unexpected(MakeError(EPhotometryErrorCode::INVALID_RELATION,
                                         EPhotometryParameter::INNER_HALF_ANGLE,
                                         innerHalfAngle.Value,
                                         0.0F,
                                         outerHalfAngle.Value));
    }
    if (innerHalfAngle.Value == outerHalfAngle.Value) {
        return angleFromForward.Value <= innerHalfAngle.Value ? 1.0F : 0.0F;
    }
    if (angleFromForward.Value <= innerHalfAngle.Value) {
        return 1.0F;
    }
    if (angleFromForward.Value >= outerHalfAngle.Value) {
        return 0.0F;
    }

    const double angle = static_cast<double>(angleFromForward.Value);
    const double inner = static_cast<double>(innerHalfAngle.Value);
    const double outer = static_cast<double>(outerHalfAngle.Value);
    // Half-angle identities avoid subtracting nearly equal cosines for narrow cones.
    const double numerator = std::sin((outer + angle) * 0.5) * std::sin((outer - angle) * 0.5);
    const double denominator = std::sin((outer + inner) * 0.5) * std::sin((outer - inner) * 0.5);
    const double cosineBlend = numerator / denominator;
    return static_cast<float>(Smoothstep(cosineBlend));
}

PhotometryResult<NMath::Vec3> ColorTemperatureToLinearRgbTint(float temperatureKelvin) noexcept {
    if (!std::isfinite(temperatureKelvin)) {
        return std::unexpected(MakeError(EPhotometryErrorCode::NON_FINITE,
                                         EPhotometryParameter::COLOR_TEMPERATURE_KELVIN,
                                         temperatureKelvin,
                                         static_cast<float>(MIN_COLOR_TEMPERATURE_KELVIN),
                                         static_cast<float>(MAX_COLOR_TEMPERATURE_KELVIN)));
    }
    if (temperatureKelvin < MIN_COLOR_TEMPERATURE_KELVIN || temperatureKelvin > MAX_COLOR_TEMPERATURE_KELVIN) {
        return std::unexpected(MakeError(EPhotometryErrorCode::OUT_OF_RANGE,
                                         EPhotometryParameter::COLOR_TEMPERATURE_KELVIN,
                                         temperatureKelvin,
                                         static_cast<float>(MIN_COLOR_TEMPERATURE_KELVIN),
                                         static_cast<float>(MAX_COLOR_TEMPERATURE_KELVIN)));
    }

    // Planckian blackbody spectrum uses the ITS-90 second radiation constant specified by CIE TN 013:2022.
    // The 1 nm Simpson integration uses the Wyman et al. CIE 1931 2-degree observer fit over 360..830 nm.
    CieXyz xyz;
    for (int sample = 0; sample <= 470; ++sample) {
        const double wavelengthNanometers = 360.0 + static_cast<double>(sample);
        const double wavelengthMeters = wavelengthNanometers * 1.0e-9;
        const double exponent =
                PLANCK_SECOND_RADIATION_CONSTANT_ITS90 / (wavelengthMeters * static_cast<double>(temperatureKelvin));
        const double spectralRadiance = 1.0 / (std::pow(wavelengthMeters, 5.0) * std::expm1(exponent));
        const double weight = sample == 0 || sample == 470 ? 1.0 : (sample % 2 == 0 ? 2.0 : 4.0);
        const CieXyz matching = Cie1931TwoDegreeObserver(wavelengthNanometers);
        xyz.X += weight * spectralRadiance * matching.X;
        xyz.Y += weight * spectralRadiance * matching.Y;
        xyz.Z += weight * spectralRadiance * matching.Z;
    }
    xyz.X /= 3.0;
    xyz.Y /= 3.0;
    xyz.Z /= 3.0;

    // IEC 61966-2-1 linear sRGB primaries; no sRGB transfer curve is applied here.
    double red = 3.2409699419 * xyz.X - 1.5373831776 * xyz.Y - 0.4986107603 * xyz.Z;
    double green = -0.9692436363 * xyz.X + 1.8759675015 * xyz.Y + 0.0415550574 * xyz.Z;
    double blue = 0.0556300797 * xyz.X - 0.2039769589 * xyz.Y + 1.0569715142 * xyz.Z;

    // Gamut policy: clip negative linear-sRGB channels, then normalize the largest channel to one.
    red = std::max(red, 0.0);
    green = std::max(green, 0.0);
    blue = std::max(blue, 0.0);
    const double maximumChannel = std::max({red, green, blue});
    if (!std::isfinite(maximumChannel) || maximumChannel <= 0.0) {
        return std::unexpected(MakeError(EPhotometryErrorCode::RESULT_NOT_REPRESENTABLE,
                                         EPhotometryParameter::COLOR_TEMPERATURE_KELVIN,
                                         temperatureKelvin,
                                         0.0F,
                                         1.0F));
    }
    return NMath::Vec3{
            .X = static_cast<float>(red / maximumChannel),
            .Y = static_cast<float>(green / maximumChannel),
            .Z = static_cast<float>(blue / maximumChannel),
    };
}

} // namespace NInternal

} // namespace NRenderer

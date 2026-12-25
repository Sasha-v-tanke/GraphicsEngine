#pragma once

#include "light_photometry.h"

#include <GraphicsEngine/math/vector.h>

namespace NRenderer::NInternal {

struct AngleRadians {
    float Value = 0.0F;
};

[[nodiscard]] PhotometryResult<float> CalculateInverseSquareAttenuation(DistanceMeters distance,
                                                                        DistanceMeters minimumDistance) noexcept;

[[nodiscard]] PhotometryResult<float>
CalculateBoundedRangeFalloff(DistanceMeters distance, DistanceMeters range, DistanceMeters fadeStartDistance) noexcept;

[[nodiscard]] PhotometryResult<float> CalculateSpotAngularFalloff(AngleRadians angleFromForward,
                                                                  AngleRadians innerHalfAngle,
                                                                  AngleRadians outerHalfAngle) noexcept;

// Returns a max-channel-normalized linear-sRGB tint using Krystek's rational Planckian-locus
// approximation in CIE 1960 UCS (1000..40000 K). The published approximation's stated range is
// 1000..15000 K; higher accepted temperatures are a measured extrapolation. The independent
// implementation converts UCS to XYZ and then IEC 61966-2-1 D65 linear sRGB. Negative channels
// are clipped before max-channel normalization; no sRGB transfer curve is applied.
// Reference: M. Krystek, "An algorithm to calculate correlated colour temperature",
// Color Research & Application 10(1), 38–40 (1985), https://doi.org/10.1002/col.5080100109.
// Coefficient exposition: Google Filament,
// https://google.github.io/filament/Filament.html#lighting/physicalbasedlights/colortemperature.
[[nodiscard]] PhotometryResult<NMath::Vec3> ColorTemperatureToLinearRgbTint(float temperatureKelvin) noexcept;

} // namespace NRenderer::NInternal

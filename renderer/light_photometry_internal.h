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

// Returns a max-channel-normalized linear-sRGB tint for an ideal Planckian blackbody in [1000, 40000] K.
// Integrates Planck's law against the Wyman et al. CIE 1931 2-degree multi-lobe fit (JCGT 2(2), 2013,
// Eq. (4), Table 1; https://jcgt.org/published/0002/02/01/) from 360 to 830 nm with 1 nm Simpson sampling.
// The ITS-90 second radiation constant 1.4388e-2 m K follows CIE TN 013:2022
// (https://doi.org/10.25039/TN.013.2022). Negative linear-sRGB channels are clipped to zero, then the largest
// remaining channel is normalized to one. The output is already linear; no sRGB transfer function is applied.
// This models a blackbody spectrum, not arbitrary lamps or a universal correlated-color-temperature estimator.
// The checked-in golden values are regression fixtures for this approximation, not a universal accuracy claim.
[[nodiscard]] PhotometryResult<NMath::Vec3> ColorTemperatureToLinearRgbTint(float temperatureKelvin) noexcept;

} // namespace NRenderer::NInternal

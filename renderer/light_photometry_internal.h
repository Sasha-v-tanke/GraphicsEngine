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
// Integrates Planck's law against CIE_xyz_1931_2deg.csv: CIE 2019, DOI 10.25039/CIE.DS.xvudnb9b,
// source CIE 018:2019 Table 6, 2-degree observer, 360..830 nm at 1 nm steps, SHA-256
// fa663e3535a7e0763a745993a1f0a192eb0275ac46ad2d1befd7626841e713c1. Composite Simpson integration uses
// Planck constants c1 = 1.1910429723971884e-16 W m^2 sr^-1 (2hc^2), c2 = 1.4388e-2 m K,
// and a 1e-9 m wavelength step. XYZ is converted with the IEC 61966-2-1
// D65 (x=0.3127, y=0.3290) XYZ-to-linear-sRGB matrix:
// R=3.2409699419X-1.5373831776Y-0.4986107603Z; G=-0.9692436363X+1.8759675015Y+0.0415550574Z;
// B=0.0556300797X-0.2039769589Y+1.0569715142Z. Negative linear-sRGB channels are clipped to zero,
// then the largest remaining channel is normalized to one. The output is already linear; no sRGB transfer is applied.
// This models a blackbody spectrum, not arbitrary lamps or a universal correlated-color-temperature estimator.
// Golden values are regression fixtures, not a universal accuracy claim. The tabulated CIE data is CC BY-SA 4.0.
[[nodiscard]] PhotometryResult<NMath::Vec3> ColorTemperatureToLinearRgbTint(float temperatureKelvin) noexcept;

} // namespace NRenderer::NInternal

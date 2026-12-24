#include "../cie_1931_2deg_data.h"
#include "../light_photometry_internal.h"

#include <algorithm>
#include <cmath>
#include <limits>

#include <gtest/gtest.h>

namespace {

using NRenderer::CandelaToIlluminance;
using NRenderer::DistanceMeters;
using NRenderer::EPhotometryErrorCode;
using NRenderer::IlluminanceLux;
using NRenderer::IncidenceCosine;
using NRenderer::LuminousFluxLumen;
using NRenderer::LuminousFluxToAverageCandela;
using NRenderer::LuminousIntensityCandela;
using NRenderer::SolidAngleSteradians;
using NRenderer::NInternal::AngleRadians;
using NRenderer::NInternal::CalculateBoundedRangeFalloff;
using NRenderer::NInternal::CalculateInverseSquareAttenuation;
using NRenderer::NInternal::CalculateSpotAngularFalloff;
using NRenderer::NInternal::ColorTemperatureToLinearRgbTint;

TEST(LightPhotometry, LumenToCandelaUsesExplicitUniformSolidAngle) {
    const auto fullSphere = LuminousFluxToAverageCandela({1000.0F}, {12.566370614359172F});
    ASSERT_TRUE(fullSphere);
    EXPECT_NEAR(fullSphere->Value, 79.57747F, 0.0001F);

    const auto hemisphere = LuminousFluxToAverageCandela({1000.0F}, {6.283185307179586F});
    ASSERT_TRUE(hemisphere);
    EXPECT_NEAR(hemisphere->Value, 159.15494F, 0.0001F);

    const auto zeroFlux = LuminousFluxToAverageCandela({0.0F}, {1.0F});
    ASSERT_TRUE(zeroFlux);
    EXPECT_FLOAT_EQ(zeroFlux->Value, 0.0F);
}

TEST(LightPhotometry, LumenToCandelaRejectsInvalidInputsAndUnrepresentableResults) {
    const auto zeroAngle = LuminousFluxToAverageCandela({1.0F}, {0.0F});
    ASSERT_FALSE(zeroAngle);
    EXPECT_EQ(zeroAngle.error().Code, EPhotometryErrorCode::ZERO_SOLID_ANGLE);

    EXPECT_FALSE(LuminousFluxToAverageCandela({-1.0F}, {1.0F}));
    EXPECT_FALSE(LuminousFluxToAverageCandela({1.0F}, {-1.0F}));
    EXPECT_FALSE(LuminousFluxToAverageCandela({1.0F}, {12.6F}));
    EXPECT_FALSE(LuminousFluxToAverageCandela({std::numeric_limits<float>::quiet_NaN()}, {1.0F}));
    EXPECT_FALSE(LuminousFluxToAverageCandela({std::numeric_limits<float>::infinity()}, {1.0F}));
    EXPECT_FALSE(LuminousFluxToAverageCandela({1.0F}, {std::numeric_limits<float>::infinity()}));

    const auto tinyAngle = LuminousFluxToAverageCandela({std::numeric_limits<float>::max()},
                                                        {std::numeric_limits<float>::denorm_min()});
    ASSERT_FALSE(tinyAngle);
    EXPECT_EQ(tinyAngle.error().Code, EPhotometryErrorCode::RESULT_NOT_REPRESENTABLE);
}

TEST(LightPhotometry, CandelaToLuxUsesInverseSquareAndIncidenceCosine) {
    const auto result = CandelaToIlluminance({80.0F}, {2.0F}, {0.5F});
    ASSERT_TRUE(result);
    EXPECT_FLOAT_EQ(result->Value, 10.0F);

    const auto backFace = CandelaToIlluminance({80.0F}, {2.0F}, {-1.0F});
    ASSERT_TRUE(backFace);
    EXPECT_FLOAT_EQ(backFace->Value, 0.0F);

    const auto zeroIntensity = CandelaToIlluminance({0.0F}, {2.0F}, {1.0F});
    ASSERT_TRUE(zeroIntensity);
    EXPECT_FLOAT_EQ(zeroIntensity->Value, 0.0F);
}

TEST(LightPhotometry, CandelaToLuxValidatesAllInputsBeforeZeroContribution) {
    const auto zeroDistance = CandelaToIlluminance({0.0F}, {0.0F}, {-1.0F});
    ASSERT_FALSE(zeroDistance);
    EXPECT_EQ(zeroDistance.error().Code, EPhotometryErrorCode::ZERO_DISTANCE);

    EXPECT_FALSE(CandelaToIlluminance({-1.0F}, {1.0F}, {1.0F}));
    EXPECT_FALSE(CandelaToIlluminance({1.0F}, {-1.0F}, {1.0F}));
    EXPECT_FALSE(CandelaToIlluminance({1.0F}, {1.0F}, {1.01F}));
    EXPECT_FALSE(CandelaToIlluminance({1.0F}, {1.0F}, {std::numeric_limits<float>::quiet_NaN()}));
    EXPECT_FALSE(CandelaToIlluminance({1.0F}, {std::numeric_limits<float>::infinity()}, {1.0F}));

    const auto tinyDistance = CandelaToIlluminance({1.0F}, {1.0e-30F}, {1.0F});
    ASSERT_FALSE(tinyDistance);
    EXPECT_EQ(tinyDistance.error().Code, EPhotometryErrorCode::RESULT_NOT_REPRESENTABLE);
}

TEST(LightPhotometry, InverseSquareUsesExplicitMinimumDistance) {
    const auto atOrigin = CalculateInverseSquareAttenuation({0.0F}, {0.25F});
    ASSERT_TRUE(atOrigin);
    EXPECT_FLOAT_EQ(*atOrigin, 16.0F);

    const auto atTwoMeters = CalculateInverseSquareAttenuation({2.0F}, {0.25F});
    ASSERT_TRUE(atTwoMeters);
    EXPECT_FLOAT_EQ(*atTwoMeters, 0.25F);

    const auto farther = CalculateInverseSquareAttenuation({4.0F}, {0.25F});
    ASSERT_TRUE(farther);
    EXPECT_LT(*farther, *atTwoMeters);

    EXPECT_FALSE(CalculateInverseSquareAttenuation({1.0F}, {0.0F}));
    EXPECT_FALSE(CalculateInverseSquareAttenuation({-1.0F}, {0.1F}));
    EXPECT_FALSE(CalculateInverseSquareAttenuation({std::numeric_limits<float>::quiet_NaN()}, {0.1F}));
    const auto overflow = CalculateInverseSquareAttenuation({0.0F}, {1.0e-30F});
    ASSERT_FALSE(overflow);
    EXPECT_EQ(overflow.error().Code, EPhotometryErrorCode::RESULT_NOT_REPRESENTABLE);
}

TEST(LightPhotometry, BoundedRangeHasIndependentFadeAndHardCutoff) {
    EXPECT_FLOAT_EQ(*CalculateBoundedRangeFalloff({0.0F}, {10.0F}, {5.0F}), 1.0F);
    EXPECT_FLOAT_EQ(*CalculateBoundedRangeFalloff({5.0F}, {10.0F}, {5.0F}), 1.0F);
    EXPECT_NEAR(*CalculateBoundedRangeFalloff({7.5F}, {10.0F}, {5.0F}), 0.5F, 0.000001F);
    EXPECT_FLOAT_EQ(*CalculateBoundedRangeFalloff({10.0F}, {10.0F}, {5.0F}), 0.0F);
    EXPECT_FLOAT_EQ(*CalculateBoundedRangeFalloff({11.0F}, {10.0F}, {5.0F}), 0.0F);

    EXPECT_FLOAT_EQ(*CalculateBoundedRangeFalloff({0.0F}, {0.0F}, {0.0F}), 0.0F);
    EXPECT_FLOAT_EQ(*CalculateBoundedRangeFalloff({9.0F}, {10.0F}, {10.0F}), 1.0F);
    EXPECT_FLOAT_EQ(*CalculateBoundedRangeFalloff({10.0F}, {10.0F}, {10.0F}), 0.0F);
    EXPECT_FLOAT_EQ(*CalculateBoundedRangeFalloff({1.0e30F}, {1.0e31F}, {5.0e30F}), 1.0F);

    EXPECT_FALSE(CalculateBoundedRangeFalloff({0.0F}, {0.0F}, {1.0F}));
    EXPECT_FALSE(CalculateBoundedRangeFalloff({std::numeric_limits<float>::quiet_NaN()}, {0.0F}, {0.0F}));
    const auto invalidFade = CalculateBoundedRangeFalloff({1.0F}, {10.0F}, {11.0F});
    ASSERT_FALSE(invalidFade);
    EXPECT_EQ(invalidFade.error().Code, EPhotometryErrorCode::INVALID_RELATION);
    EXPECT_FALSE(CalculateBoundedRangeFalloff({1.0F}, {std::numeric_limits<float>::infinity()}, {0.0F}));
}

TEST(LightPhotometry, SpotFalloffUsesCosineSpaceAndIncludesHardBoundary) {
    const auto inner = CalculateSpotAngularFalloff({0.2F}, {0.2F}, {0.6F});
    const auto middle = CalculateSpotAngularFalloff({0.4F}, {0.2F}, {0.6F});
    const auto outer = CalculateSpotAngularFalloff({0.6F}, {0.2F}, {0.6F});
    ASSERT_TRUE(inner);
    ASSERT_TRUE(middle);
    ASSERT_TRUE(outer);
    EXPECT_FLOAT_EQ(*inner, 1.0F);
    EXPECT_GT(*middle, 0.0F);
    EXPECT_LT(*middle, 1.0F);
    EXPECT_FLOAT_EQ(*outer, 0.0F);

    const auto equalBoundary = CalculateSpotAngularFalloff({0.4F}, {0.4F}, {0.4F});
    const auto equalOutside = CalculateSpotAngularFalloff({0.400001F}, {0.4F}, {0.4F});
    ASSERT_TRUE(equalBoundary);
    ASSERT_TRUE(equalOutside);
    EXPECT_FLOAT_EQ(*equalBoundary, 1.0F);
    EXPECT_FLOAT_EQ(*equalOutside, 0.0F);

    float previousFalloff = 1.0F;
    for (int step = 0; step <= 24; ++step) {
        const float angle = static_cast<float>(step) * 0.025F;
        const auto falloff = CalculateSpotAngularFalloff({angle}, {0.2F}, {0.6F});
        ASSERT_TRUE(falloff);
        EXPECT_LE(*falloff, previousFalloff + 0.000001F);
        previousFalloff = *falloff;
    }

    const auto narrowCone = CalculateSpotAngularFalloff({0.50005F}, {0.5F}, {0.5001F});
    ASSERT_TRUE(narrowCone);
    EXPECT_TRUE(std::isfinite(*narrowCone));
    EXPECT_GE(*narrowCone, 0.0F);
    EXPECT_LE(*narrowCone, 1.0F);

    const auto invalidRelation = CalculateSpotAngularFalloff({0.0F}, {0.5F}, {0.4F});
    ASSERT_FALSE(invalidRelation);
    EXPECT_EQ(invalidRelation.error().Code, EPhotometryErrorCode::INVALID_RELATION);
    EXPECT_FALSE(CalculateSpotAngularFalloff({0.0F}, {0.0F}, {1.5709F}));
    EXPECT_FALSE(CalculateSpotAngularFalloff({std::numeric_limits<float>::infinity()}, {0.0F}, {1.0F}));
}

TEST(LightPhotometry, Cie1931ReferenceDatasetMatchesPublishedSamplesAndColumnSums) {
    ASSERT_EQ(NRenderer::NInternal::CIE_1931_2_DEGREE_CMF.size(), 471U);
    EXPECT_NEAR(NRenderer::NInternal::CIE_1931_2_DEGREE_CMF.front().X, 0.0001299, 1.0e-15);
    EXPECT_NEAR(NRenderer::NInternal::CIE_1931_2_DEGREE_CMF.back().X, 0.000001251141, 1.0e-15);
    const NRenderer::NInternal::CieColorMatchingFunction& sample =
            NRenderer::NInternal::CIE_1931_2_DEGREE_CMF[479U - 360U];
    EXPECT_NEAR(sample.X, 0.1042979, 1.0e-12);
    EXPECT_NEAR(sample.Y, 0.1334528, 1.0e-12);
    EXPECT_NEAR(sample.Z, 0.8566193, 1.0e-12);

    double sumX = 0.0;
    double sumY = 0.0;
    double sumZ = 0.0;
    for (const NRenderer::NInternal::CieColorMatchingFunction& value: NRenderer::NInternal::CIE_1931_2_DEGREE_CMF) {
        sumX += value.X;
        sumY += value.Y;
        sumZ += value.Z;
    }
    EXPECT_NEAR(sumX, 106.865469489595, 1.0e-9);
    EXPECT_NEAR(sumY, 106.8569171011719, 1.0e-9);
    EXPECT_NEAR(sumZ, 106.892251278636, 1.0e-9);
}

TEST(LightPhotometry, PlanckianTintGoldenValuesAndGamutPolicy) {
    // Regression values from an independent double-precision integration of the official CIE table.
    // 1e-4 allows float/libm variation; it is not a universal chromaticity-accuracy claim.
    struct Golden {
        float TemperatureKelvin = 0.0F;
        NMath::Vec3 LinearRgb{};
    };
    const Golden goldens[] = {
            {1000.0F, {1.0F, 0.008604323F, 0.0F}},
            {2856.0F, {1.0F, 0.447712704F, 0.126481785F}},
            {6500.0F, {1.0F, 0.942666081F, 0.991913171F}},
            {10000.0F, {0.609486572F, 0.695203891F, 1.0F}},
            {40000.0F, {0.342647709F, 0.480382138F, 1.0F}},
    };
    for (const Golden& golden: goldens) {
        const auto tint = ColorTemperatureToLinearRgbTint(golden.TemperatureKelvin);
        ASSERT_TRUE(tint) << golden.TemperatureKelvin;
        EXPECT_NEAR(tint->X, golden.LinearRgb.X, 0.0001F);
        EXPECT_NEAR(tint->Y, golden.LinearRgb.Y, 0.0001F);
        EXPECT_NEAR(tint->Z, golden.LinearRgb.Z, 0.0001F);
        EXPECT_FLOAT_EQ(std::max({tint->X, tint->Y, tint->Z}), 1.0F);
        EXPECT_GE(tint->X, 0.0F);
        EXPECT_GE(tint->Y, 0.0F);
        EXPECT_GE(tint->Z, 0.0F);
    }
}

TEST(LightPhotometry, PlanckianTintIsMonotonicAndRejectsInvalidTemperature) {
    float previousRed = 1.0F;
    float previousBlue = 0.0F;
    for (int step = 0; step <= 156; ++step) {
        const float temperature = 1000.0F + static_cast<float>(step) * 250.0F;
        const auto tint = ColorTemperatureToLinearRgbTint(temperature);
        ASSERT_TRUE(tint);
        EXPECT_LE(tint->X, previousRed + 0.00001F);
        EXPECT_GE(tint->Z + 0.00001F, previousBlue);
        previousRed = tint->X;
        previousBlue = tint->Z;
    }
    EXPECT_FALSE(ColorTemperatureToLinearRgbTint(999.0F));
    EXPECT_FALSE(ColorTemperatureToLinearRgbTint(40001.0F));
    EXPECT_FALSE(ColorTemperatureToLinearRgbTint(std::numeric_limits<float>::quiet_NaN()));
    EXPECT_FALSE(ColorTemperatureToLinearRgbTint(std::numeric_limits<float>::infinity()));
}

} // namespace

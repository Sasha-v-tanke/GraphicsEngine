#include <cmath>
#include <limits>

#include <GraphicsEngine/renderer/light_photometry.h>

int main() {
    const NRenderer::PhotometryResult<NRenderer::LuminousIntensityCandela> intensity =
            NRenderer::LuminousFluxToAverageCandela({1000.0F}, {12.566370614359172F});
    if (!intensity || std::abs(intensity->Value - 79.57747F) >= 0.0001F) {
        return 1;
    }

    const NRenderer::PhotometryResult<NRenderer::IlluminanceLux> illuminance =
            NRenderer::CandelaToIlluminance(*intensity, {2.0F}, {0.5F});
    if (!illuminance || std::abs(illuminance->Value - 9.947184F) >= 0.0001F) {
        return 2;
    }

    const NRenderer::PhotometryResult<NRenderer::LuminousIntensityCandela> invalid =
            NRenderer::LuminousFluxToAverageCandela({1.0F}, {0.0F});
    if (invalid || invalid.error().Code != NRenderer::EPhotometryErrorCode::ZERO_SOLID_ANGLE) {
        return 3;
    }

    const NRenderer::PhotometryResult<NRenderer::IlluminanceLux> zeroDistance =
            NRenderer::CandelaToIlluminance({0.0F}, {0.0F}, {-1.0F});
    if (zeroDistance || zeroDistance.error().Code != NRenderer::EPhotometryErrorCode::ZERO_DISTANCE) {
        return 4;
    }

    const NRenderer::PhotometryResult<NRenderer::IlluminanceLux> invalidCosine =
            NRenderer::CandelaToIlluminance({1.0F}, {1.0F}, {std::numeric_limits<float>::infinity()});
    if (invalidCosine || invalidCosine.error().Code != NRenderer::EPhotometryErrorCode::NON_FINITE) {
        return 5;
    }
    return 0;
}

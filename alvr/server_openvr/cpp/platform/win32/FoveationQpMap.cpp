#include "FoveationQpMap.h"

#include <algorithm>
#include <cmath>

namespace {

double CompressAxis(double uv, double size, double shift, double ratio) {
    const double c0 = (1.0 - size) / 2.0;
    const double c1 = (ratio - 1.0) * c0 * (shift + 1.0) / ratio;
    const double c2 = (ratio - 1.0) * size + 1.0;
    const double lo = c0 * (shift + 1.0) / c2;
    const double hi = c0 * (shift - 1.0) / c2 + 1.0;
    const double center = uv * c2 / ratio + c1;
    if (uv < lo) {
        const double g = uv / std::max(lo, 1e-6);
        return g * center + (1.0 - g) * (uv * c2);
    }
    if (uv > hi) {
        const double g = (1.0 - uv) / std::max(1.0 - hi, 1e-6);
        return g * center + (1.0 - g) * ((uv - 1.0) * c2 + 1.0);
    }
    return center;
}

double AxisDistance(const FfiFoveatedEncodingParams& params, int eye, int axis, double pixel) {
    const double length = params.encodedViewResolution[axis];
    const double uv = std::clamp(pixel / (length * params.viewRatio[axis]), 0.0, 1.0);
    const double size = params.centerSize[axis];
    const double shift = params.centerShifts[eye][axis];
    const double p = CompressAxis(uv, size, shift, params.edgeRatio[axis]);
    // The source resolution cancels when normalizing by the half-width of the center.
    const double lo = (1.0 - size) * (shift + 1.0) * 0.5;
    return (p - (lo + size * 0.5)) / (size * 0.5);
}

}

std::vector<int8_t>
BuildFoveationQpMap(const FfiFoveatedEncodingParams& params, unsigned int bias) {
    const auto eyeWidth = params.encodedViewResolution[0];
    const auto columns = (2 * eyeWidth + 15) / 16;
    const auto rows = (params.encodedViewResolution[1] + 15) / 16;
    const double strength = bias;
    std::vector<int8_t> map(columns * rows);
    if (!bias) {
        return map;
    }
    if (params.centerSize[0] <= 0 || params.centerSize[1] <= 0) {
        std::fill(map.begin(), map.end(), static_cast<int8_t>(bias));
        return map;
    }

    std::vector<double> dx(columns);
    for (unsigned int x = 0; x < columns; ++x) {
        const double pixel = x * 16.0 + 8.0;
        const bool right = pixel >= eyeWidth;
        dx[x] = AxisDistance(params, right, 0, right ? 2 * eyeWidth - pixel : pixel);
    }
    for (unsigned int y = 0; y < rows; ++y) {
        const double pixel = y * 16.0 + 8.0;
        const double dy[]
            = { AxisDistance(params, 0, 1, pixel), AxisDistance(params, 1, 1, pixel) };
        for (unsigned int x = 0; x < columns; ++x) {
            const double r = std::hypot(dx[x], dy[x * 16 + 8 >= eyeWidth]);
            const double q = std::round(-strength + 2.0 * strength * (r - 0.6) / 0.75);
            map[y * columns + x] = static_cast<int8_t>(std::clamp(q, -strength, strength));
        }
    }
    return map;
}

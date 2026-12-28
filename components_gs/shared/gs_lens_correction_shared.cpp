#include "gs_lens_correction_shared.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>

#include "gs_camera_calibration_shared.h"

namespace gs::lens
{
constexpr double kLensCorrectionFixedPointScale = 1000000.0;

//===================================================================================
//===================================================================================
// Expands the air-owned fixed-point configuration into the GS preview/render state.
void applyConfigToState(const LensCorrectionConfig& config, LensCorrectionState& state)
{
    state.enabled = config.enabled != 0;
    state.image_width = 1;
    state.image_height = 1;
    state.fx = static_cast<double>(config.fx_norm_u6) / kLensCorrectionFixedPointScale;
    state.fy = static_cast<double>(config.fy_norm_u6) / kLensCorrectionFixedPointScale;
    state.cx = static_cast<double>(config.cx_norm_u6) / kLensCorrectionFixedPointScale;
    state.cy = static_cast<double>(config.cy_norm_u6) / kLensCorrectionFixedPointScale;
    state.k1 = static_cast<double>(config.k1_u6) / kLensCorrectionFixedPointScale;
    state.k2 = static_cast<double>(config.k2_u6) / kLensCorrectionFixedPointScale;
    state.k3 = static_cast<double>(config.k3_u6) / kLensCorrectionFixedPointScale;
    state.p1 = static_cast<double>(config.p1_u6) / kLensCorrectionFixedPointScale;
    state.p2 = static_cast<double>(config.p2_u6) / kLensCorrectionFixedPointScale;
}

//===================================================================================
//===================================================================================
// Collapses the GS preview state into the fixed-point configuration sent to air.
LensCorrectionConfig makeConfigFromState(const LensCorrectionState& state)
{
    const auto to_fixed = [](double value)
    {
        const double scaled = std::round(value * kLensCorrectionFixedPointScale);
        return static_cast<int32_t>(std::clamp(
            scaled,
            static_cast<double>(std::numeric_limits<int32_t>::min()),
            static_cast<double>(std::numeric_limits<int32_t>::max())));
    };

    const double image_width = static_cast<double>(std::max(state.image_width, 1));
    const double image_height = static_cast<double>(std::max(state.image_height, 1));

    LensCorrectionConfig config;
    config.enabled = state.enabled ? 1 : 0;
    config.fx_norm_u6 = to_fixed(state.fx / image_width);
    config.fy_norm_u6 = to_fixed(state.fy / image_height);
    config.cx_norm_u6 = to_fixed(state.cx / image_width);
    config.cy_norm_u6 = to_fixed(state.cy / image_height);
    config.k1_u6 = to_fixed(state.k1);
    config.k2_u6 = to_fixed(state.k2);
    config.k3_u6 = to_fixed(state.k3);
    config.p1_u6 = to_fixed(state.p1);
    config.p2_u6 = to_fixed(state.p2);
    return config;
}
}

namespace gs::render
{
//===================================================================================
//===================================================================================
// Converts the air-synchronized double-precision lens state to render-time parameters.
LensCorrectionParams buildLensCorrectionParams(const LensCorrectionState& state)
{
    LensCorrectionParams params;
    params.enabled = state.enabled && !gs::calibration::wantsLensCorrectionDisabled();
    params.has_camera_matrix = state.image_width > 0 &&
                               state.image_height > 0 &&
                               state.fx > 0.0 &&
                               state.fy > 0.0;
    if (params.has_camera_matrix)
    {
        params.fx_norm = static_cast<float>(state.fx / static_cast<double>(state.image_width));
        params.fy_norm = static_cast<float>(state.fy / static_cast<double>(state.image_height));
        params.cx_norm = static_cast<float>(state.cx / static_cast<double>(state.image_width));
        params.cy_norm = static_cast<float>(state.cy / static_cast<double>(state.image_height));
    }
    params.k1 = static_cast<float>(state.k1);
    params.k2 = static_cast<float>(state.k2);
    params.k3 = static_cast<float>(state.k3);
    params.p1 = static_cast<float>(state.p1);
    params.p2 = static_cast<float>(state.p2);
    return params;
}

//===================================================================================
//===================================================================================
// Writes the matrix that calculateLensCorrectedSampleCoord() and the shader assume without one. A calibrated matrix is a
// share of the width and of the height and does not depend on the shape of the pixels.
void setShownAspect(LensCorrectionParams& params, float aspect)
{
    if (params.has_camera_matrix || aspect <= 0.0f)
    {
        return;
    }
    params.has_camera_matrix = true;
    params.fx_norm = 0.5f / aspect;
    params.fy_norm = 0.5f;
    params.cx_norm = 0.5f;
    params.cy_norm = 0.5f;
}

//===================================================================================
//===================================================================================
// Returns true when lens correction has visible work to do.
bool isLensCorrectionEnabled(const LensCorrectionParams& params)
{
    return params.enabled &&
           (params.k1 != 0.0f ||
            params.k2 != 0.0f ||
            params.k3 != 0.0f ||
            params.p1 != 0.0f ||
            params.p2 != 0.0f);
}

//===================================================================================
//===================================================================================
// Calculates the source sample coordinate using OpenCV normalized camera coordinates.
Vec2 calculateLensCorrectedSampleCoord(Vec2 normalized_coord,
                                       float aspect,
                                       const LensCorrectionParams& params)
{
    if (!isLensCorrectionEnabled(params))
    {
        return normalized_coord;
    }

    aspect = std::max(aspect, 0.0001f);

    // OpenCV coefficients must be applied through the same normalized camera
    // matrix used during calibration. The fallback preserves older manually
    // entered coefficients that assumed a centered camera and square pixels.
    const float fx_norm = params.has_camera_matrix ? std::max(params.fx_norm, 0.0001f) : 0.5f / aspect;
    const float fy_norm = params.has_camera_matrix ? std::max(params.fy_norm, 0.0001f) : 0.5f;
    const float cx_norm = params.has_camera_matrix ? params.cx_norm : 0.5f;
    const float cy_norm = params.has_camera_matrix ? params.cy_norm : 0.5f;
    const float x = (normalized_coord.x - cx_norm) / fx_norm;
    const float y = (normalized_coord.y - cy_norm) / fy_norm;
    const float r2 = x * x + y * y;
    const float r4 = r2 * r2;
    const float r6 = r4 * r2;
    const float radial = 1.0f + params.k1 * r2 + params.k2 * r4 + params.k3 * r6;
    const float xy2 = 2.0f * x * y;
    const float sample_x = x * radial + params.p1 * xy2 + params.p2 * (r2 + 2.0f * x * x);
    const float sample_y = y * radial + params.p1 * (r2 + 2.0f * y * y) + params.p2 * xy2;

    return {
        sample_x * fx_norm + cx_norm,
        sample_y * fy_norm + cy_norm
    };
}

//===================================================================================
//===================================================================================
// Whether two sets of parameters give the same picture.
bool sameLensCorrection(const LensCorrectionParams& a, const LensCorrectionParams& b)
{
    return a.enabled == b.enabled && a.has_camera_matrix == b.has_camera_matrix &&
        a.fx_norm == b.fx_norm && a.fy_norm == b.fy_norm && a.cx_norm == b.cx_norm && a.cy_norm == b.cy_norm &&
        a.k1 == b.k1 && a.k2 == b.k2 && a.k3 == b.k3 && a.p1 == b.p1 && a.p2 == b.p2;
}

//===================================================================================
//===================================================================================
// calculateLensCorrectedSampleCoord() for the centres of the first "count" pixels of an output row that is "width" pixels
// wide; there can be more of them, and they go on behind it. That one is too slow to call for each pixel of a picture.
void calculateLensCorrectedRow(float normalized_y,
                               float aspect,
                               const LensCorrectionParams& params,
                               int width,
                               int count,
                               float* sample_x,
                               float* sample_y)
{
    // A copy: as far as the compiler knows, writing the results could change the parameters.
    const LensCorrectionParams lens = params;
    const float fx = lens.has_camera_matrix ? std::max(lens.fx_norm, 0.0001f) : 0.5f / aspect;
    const float fy = lens.has_camera_matrix ? std::max(lens.fy_norm, 0.0001f) : 0.5f;
    const float cx = lens.has_camera_matrix ? lens.cx_norm : 0.5f;
    const float cy = lens.has_camera_matrix ? lens.cy_norm : 0.5f;
    const float y = (normalized_y - cy) / fy;
    const float pixels = static_cast<float>(width);
    // Without a branch or a conversion the compiler makes vector code of it.
    for (int column = 0; column < count; column++)
    {
        const float x = ((static_cast<float>(column) + 0.5f) / pixels - cx) / fx;
        const float r2 = x * x + y * y;
        const float radial = 1.0f + r2 * (lens.k1 + r2 * (lens.k2 + r2 * lens.k3));
        const float xy2 = 2.0f * x * y;
        sample_x[column] = (x * radial + lens.p1 * xy2 + lens.p2 * (r2 + 2.0f * x * x)) * fx + cx;
        sample_y[column] = (y * radial + lens.p1 * (r2 + 2.0f * y * y) + lens.p2 * xy2) * fy + cy;
    }
}
}

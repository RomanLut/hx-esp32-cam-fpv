#include "gs_video_shader_renderer.h"

#include <GLES2/gl2.h>

#ifndef GL_TEXTURE_EXTERNAL_OES
#define GL_TEXTURE_EXTERNAL_OES 0x8D65
#endif

#include "Log.h"
#include "gs_analog_radio.h"
#include "gs_shared_state.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>

namespace
{
constexpr char kVideoVertexShader[] = R"glsl(
attribute vec2 aPosition;
attribute vec2 aTexCoord;
varying vec2 vTexCoord;

void main()
{
    vTexCoord = aTexCoord;
    gl_Position = vec4(aPosition, 0.0, 1.0);
}
)glsl";

enum ShaderFeature : uint8_t
{
    kShaderFeatureLens = 1u << 0,
    kShaderFeatureStabilization = 1u << 1,
    kShaderFeatureDeblocking = 1u << 2,
    kShaderFeatureDithering = 1u << 4,
    kShaderFeaturePicture = 1u << 5,
    kShaderFeatureSharpness = 1u << 6,
};

constexpr uint8_t kArtifactShaderFeatureMasks[] = {
    0,
    kShaderFeatureDeblocking,
    kShaderFeatureDithering,
    kShaderFeatureDeblocking | kShaderFeatureDithering,
};
constexpr uint8_t kDisplayShaderFeatureMasks[] = {
    0,
    kShaderFeatureLens,
    kShaderFeatureStabilization,
    kShaderFeatureLens | kShaderFeatureStabilization,
};
constexpr uint8_t kPictureShaderFeatureMasks[] = {
    kShaderFeaturePicture,
    kShaderFeaturePicture | kShaderFeatureLens,
    kShaderFeaturePicture | kShaderFeatureStabilization,
    kShaderFeaturePicture | kShaderFeatureLens | kShaderFeatureStabilization,
};

constexpr char kComposedFragmentShader[] = R"glsl(
// Precision: texture coordinates, pixel positions, lens/stabilization math and the dither
// hash need more than fp16 at camera resolution (GS_HP). Colour math runs at mediump:
// fp16 doubles ALU throughput on Mali, where the artifact pass is ALU bound.
#ifdef GL_FRAGMENT_PRECISION_HIGH
#define GS_HP highp
#else
#define GS_HP mediump
#endif
precision mediump float;

#if GS_EXTERNAL_TEXTURE
// A decoder buffer imported through EGL: sampling returns RGB, converted from YUV by
// the GPU with the colour matrix and range given at import.
uniform samplerExternalOES uTexture;
#else
uniform sampler2D uTexture;
#endif
uniform GS_HP vec2 uUv0;
uniform GS_HP vec2 uUv1;
uniform float uImageBrightness;
#if GS_NEEDS_FRAME_SIZE
uniform GS_HP vec2 uFrameSize;
#endif
#if GS_FEATURE_LENS
uniform GS_HP vec3 uRadial;
uniform GS_HP vec2 uTangential;
uniform GS_HP vec2 uFocalNorm;
uniform GS_HP vec2 uPrincipalNorm;
#endif
#if GS_FEATURE_STABILIZATION
uniform GS_HP vec3 uStabilizationInv0;
uniform GS_HP vec3 uStabilizationInv1;
#endif
#if GS_FEATURE_DEBLOCKING
uniform vec4 uDeblockParams;
#endif
#if GS_FEATURE_DITHERING
uniform vec2 uDitherParams;
#endif
#if GS_FEATURE_PICTURE
// Whether to follow edges (1 or 0), sharpness, noise.
uniform vec3 uPictureDetail;
// Saturation, contrast, brightness.
uniform vec3 uPictureColour;
#endif
varying GS_HP vec2 vTexCoord;

#if GS_FEATURE_LENS || GS_FEATURE_STABILIZATION
GS_HP vec2 normalizedVideoCoord()
{
    GS_HP vec2 range = uUv1 - uUv0;
    range.x = abs(range.x) < 0.0001 ? 0.0001 : range.x;
    range.y = abs(range.y) < 0.0001 ? 0.0001 : range.y;
    return (vTexCoord - uUv0) / range;
}

bool inVideoFrame(GS_HP vec2 coord)
{
    return coord.x >= 0.0 && coord.x <= 1.0 && coord.y >= 0.0 && coord.y <= 1.0;
}
#endif

#if GS_FEATURE_LENS
GS_HP vec2 applyLensCorrection(GS_HP vec2 normalized_coord)
{
    GS_HP vec2 focal = max(uFocalNorm, vec2(0.0001, 0.0001));
    GS_HP vec2 p = (normalized_coord - uPrincipalNorm) / focal;
    GS_HP float r2 = dot(p, p);
    GS_HP float r4 = r2 * r2;
    GS_HP float r6 = r4 * r2;
    GS_HP float radial = 1.0 + uRadial.x * r2 + uRadial.y * r4 + uRadial.z * r6;
    GS_HP float xy2 = 2.0 * p.x * p.y;
    GS_HP vec2 corrected = vec2(
        p.x * radial + uTangential.x * xy2 + uTangential.y * (r2 + 2.0 * p.x * p.x),
        p.y * radial + uTangential.x * (r2 + 2.0 * p.y * p.y) + uTangential.y * xy2);
    return corrected * focal + uPrincipalNorm;
}
#endif

#if GS_FEATURE_STABILIZATION
GS_HP vec2 applyStabilization(GS_HP vec2 sample_coord)
{
    GS_HP vec2 pixel_coord = sample_coord * uFrameSize;
    return vec2(
        dot(uStabilizationInv0, vec3(pixel_coord, 1.0)) / uFrameSize.x,
        dot(uStabilizationInv1, vec3(pixel_coord, 1.0)) / uFrameSize.y);
}
#endif

#if GS_FEATURE_DEBLOCKING || GS_FEATURE_DITHERING || GS_FEATURE_PICTURE
float luma(vec3 c)
{
    return dot(c, vec3(0.299, 0.587, 0.114));
}
#endif

#if GS_FEATURE_DITHERING
GS_HP float hashNoise(GS_HP vec2 p)
{
    return fract(sin(dot(p, vec2(127.1, 311.7))) * 43758.5453123);
}
#endif

#if GS_FEATURE_PICTURE
float pixelBrightness(GS_HP vec2 texel)
{
    return luma(texture2D(uTexture, texel / uFrameSize).rgb);
}

// Accumulate the edge interpolation and, only for nonzero sharpness, the local mean using the same samples.
void addPixel(float value, vec2 distance, float inv_spread, inout vec2 edges, inout vec2 even)
{
    float square = dot(distance, distance);
    // A Lanczos curve, narrower for pixels that differ more from the mean.
    float x = square * 0.55 + clamp(abs(value) * inv_spread, 0.0, 1.0);
    float a = x - 4.0;
    float weight = (x - 1.0) * a * a * a;
    edges += vec2(weight, weight * value);
#if GS_FEATURE_SHARPNESS
    float window = max(1.0 - 0.5 * square, 0.0);
    window *= window;
    even += vec2(window, window * value);
#endif
}

// The picture at a place, enlarged along its edges, sharpened and with the wanted colours.
//
// Follows Snapdragon Game Super Resolution 1 (https://github.com/SnapdragonGameStudios/snapdragon-gsr),
// Copyright (c) 2025, Qualcomm Innovation Center, Inc. All rights reserved.
// SPDX-License-Identifier: BSD-3-Clause, see THIRD_PARTY_LICENSES.md.
// Changed here: single fetches, because GLES 2 has no textureGather; brightness instead of green; the
// limit for edges follows the noise and fades in, or noise would switch it for single pixels in every
// picture; sharpening of its own, which leaves out what is not larger than the noise.
vec3 adjustedPicture(GS_HP vec2 uv)
{
    vec3 color = texture2D(uTexture, uv).rgb;
    float brightness = luma(color);
    float wanted = brightness;
#if !GS_FEATURE_SHARPNESS
    if (uPictureDetail.x > 0.0)
#endif
    {
        GS_HP vec2 place = uv * uFrameSize - 0.5;
        GS_HP vec2 first = floor(place);
        vec2 f = vec2(place - first);
        // Centre of the nearest pixel to the upper left.
        GS_HP vec2 t = first + 0.5;
        float p00 = pixelBrightness(t);
        float p10 = pixelBrightness(t + vec2(1.0, 0.0));
        float p01 = pixelBrightness(t + vec2(0.0, 1.0));
        float p11 = pixelBrightness(t + vec2(1.0, 1.0));
        float lowest = min(min(p00, p10), min(p01, p11));
        float highest = max(max(p00, p10), max(p01, p11));
        float limit = 0.03 + 2.0 * uPictureDetail.z;
        float edge = uPictureDetail.x * clamp((highest - lowest) / limit - 0.5, 0.0, 1.0);
#if !GS_FEATURE_SHARPNESS
        if (edge > 0.0)
#endif
        {
            float mean = 0.25 * (p00 + p10 + p01 + p11);
            p00 -= mean;
            p10 -= mean;
            p01 -= mean;
            p11 -= mean;
            // Two pixels beyond each side of the square of the four nearest ones.
            vec2 above = vec2(pixelBrightness(t + vec2(0.0, -1.0)), pixelBrightness(t + vec2(1.0, -1.0))) - mean;
            vec2 left = vec2(pixelBrightness(t + vec2(-1.0, 0.0)), pixelBrightness(t + vec2(-1.0, 1.0))) - mean;
            vec2 right = vec2(pixelBrightness(t + vec2(2.0, 0.0)), pixelBrightness(t + vec2(2.0, 1.0))) - mean;
            vec2 below = vec2(pixelBrightness(t + vec2(0.0, 2.0)), pixelBrightness(t + vec2(1.0, 2.0))) - mean;
            float spread = abs(p00) + abs(p10) + abs(p01) + abs(p11) +
                           dot(abs(above) + abs(left) + abs(right) + abs(below), vec2(1.0));
            // Not less than half a step of the picture for each, for 16 bit numbers.
            float inv_spread = 2.181818 / max(spread, 0.024);
            vec2 edges = vec2(0.0);
            vec2 even = vec2(0.0);
            addPixel(p00, f, inv_spread, edges, even);
            addPixel(p10, f - vec2(1.0, 0.0), inv_spread, edges, even);
            addPixel(p01, f - vec2(0.0, 1.0), inv_spread, edges, even);
            addPixel(p11, f - vec2(1.0, 1.0), inv_spread, edges, even);
            addPixel(above.x, f - vec2(0.0, -1.0), inv_spread, edges, even);
            addPixel(above.y, f - vec2(1.0, -1.0), inv_spread, edges, even);
            addPixel(left.x, f - vec2(-1.0, 0.0), inv_spread, edges, even);
            addPixel(left.y, f - vec2(-1.0, 1.0), inv_spread, edges, even);
            addPixel(right.x, f - vec2(2.0, 0.0), inv_spread, edges, even);
            addPixel(right.y, f - vec2(2.0, 1.0), inv_spread, edges, even);
            addPixel(below.x, f - vec2(0.0, 2.0), inv_spread, edges, even);
            addPixel(below.y, f - vec2(1.0, 2.0), inv_spread, edges, even);

            float sharp = clamp(mean + 2.0 * edges.y / edges.x, lowest, highest);
            wanted += edge * clamp(sharp - brightness, -0.09, 0.09);

#if GS_FEATURE_SHARPNESS
            float detail = wanted - (mean + even.y / even.x);
            if (uPictureDetail.y > 0.0)
            {
                float square = detail * detail;
                float noise = 1.5 * uPictureDetail.z;
                detail *= square / (square + noise * noise + 0.0001);
            }
            wanted += uPictureDetail.y * detail;
#endif
        }
    }
    color = vec3(wanted) + (color - vec3(brightness)) * uPictureColour.x;
    return clamp((color - 0.5) * uPictureColour.y + 0.5 + uPictureColour.z, 0.0, 1.0);
}
#endif

#if GS_FEATURE_DEBLOCKING
// smoothstep(edge0, edge0 + 1 / inv_range, x) with a multiply instead of a divide.
float smoothstepFast(float edge0, float inv_range, float x)
{
    float t = clamp((x - edge0) * inv_range, 0.0, 1.0);
    return t * t * (3.0 - 2.0 * t);
}

// One axis of the JPEG deblocking filter for the pixel at `index` (source pixel grid);
// returns `result` blended toward the filtered value when the pixel borders an 8x8 block
// edge. The pixel is q0 (first of a block) or p0 (last of a block); the filter reads
// p1 p0 | q0 q1 across the edge, i.e. offsets (-2,-1,+1) or (-1,+1,+2), and applies only
// when p1 and q1 lie inside the frame. The blend weight falls to exactly 0 as the edge
// step reaches alpha or the flatness reaches beta.
// Written for few ALU operations: on the Radxa ZERO 3 (Mali-G52 2EE at 400 MHz) this
// pass is ALU bound and nearly every warp holds an edge pixel, so every pixel pays for
// the edge path; this form cut the 1280x720 frame from 24.3 to 18.9 ms of GPU time.
vec3 deblockAxis(GS_HP vec2 tc,
                 GS_HP vec2 uv_step,
                 GS_HP float index,
                 GS_HP float size,
                 vec3 color,
                 float color_luma,
                 vec3 result)
{
    GS_HP float block = index - 8.0 * floor(index * 0.125);
    bool q_side = block < 0.5;
    if (!q_side && block < 6.5)
    {
        return result;
    }
    GS_HP float across_offset = q_side ? -1.0 : 1.0;
    GS_HP float p1_offset = across_offset * 0.5 - 1.5;
    GS_HP float q1_offset = across_offset * 0.5 + 1.5;
    if (index + p1_offset < 0.0 || index + q1_offset > size - 1.0)
    {
        return result;
    }
    vec3 p1c = texture2D(uTexture, tc + uv_step * p1_offset).rgb;
    vec3 across_c = texture2D(uTexture, tc + uv_step * across_offset).rgb;
    vec3 q1c = texture2D(uTexture, tc + uv_step * q1_offset).rgb;
    float across_luma = luma(across_c);
    float p0 = q_side ? across_luma : color_luma;
    float q0 = q_side ? color_luma : across_luma;
    float edge = abs(q0 - p0);
    float flatness = max(abs(p0 - luma(p1c)), abs(luma(q1c) - q0));
    float weight = uDeblockParams.x *
                   (1.0 - smoothstepFast(uDeblockParams.y * 0.35, 1.0 / (uDeblockParams.y * 0.65), edge)) *
                   (1.0 - smoothstepFast(uDeblockParams.z * 0.35, 1.0 / (uDeblockParams.z * 0.65), flatness));
    // mix(across, (p1 + p0 + q0 + q1) / 4, 0.35) folded into one weighted sum.
    vec3 target = across_c * 0.7375 + (p1c + color + q1c) * 0.0875;
    return mix(result, target, clamp(weight, 0.0, uDeblockParams.w));
}
#endif

#if GS_FEATURE_DITHERING
// Adds hash noise in flat areas. image_pixel is the integer source pixel; the noise is
// seeded with the high-precision luma so the pattern does not depend on fp16 rounding.
vec3 applyDithering(GS_HP vec2 image_pixel, GS_HP vec2 uv_step, vec3 color)
{
    GS_HP float color_luma = dot(color, vec3(0.299, 0.587, 0.114));
#if GS_HAS_STANDARD_DERIVATIVES
    // The artifact pass always rasterizes one fragment per source pixel. Screen
    // derivatives therefore measure image-space gradients without two texture reads.
    float g = max(abs(dFdx(color_luma)), abs(dFdy(color_luma)));
#else
    // GLES 2 drivers without GL_OES_standard_derivatives cannot compile dFdx/dFdy.
    // Sample adjacent source pixels instead (CLAMP_TO_EDGE repeats the frame edge).
    float right_luma = luma(texture2D(uTexture, vTexCoord + vec2(uv_step.x, 0.0)).rgb);
    float down_luma = luma(texture2D(uTexture, vTexCoord + vec2(0.0, uv_step.y)).rgb);
    float g = max(abs(right_luma - color_luma), abs(down_luma - color_luma));
#endif
    float flat_area = 1.0 - smoothstep(uDitherParams.y * 0.5, uDitherParams.y, g);
    float n = hashNoise(image_pixel + vec2(color_luma * 31.0, color_luma * 17.0)) - 0.5;
    return clamp(color + vec3(n * uDitherParams.x * flat_area), 0.0, 1.0);
}
#endif

void main()
{
#if GS_FEATURE_LENS || GS_FEATURE_STABILIZATION
    GS_HP vec2 sample_coord = normalizedVideoCoord();
#if GS_FEATURE_LENS
    sample_coord = applyLensCorrection(sample_coord);
#endif
#if GS_FEATURE_STABILIZATION
    sample_coord = applyStabilization(sample_coord);
#endif
    if (!inVideoFrame(sample_coord))
    {
        gl_FragColor = vec4(0.0, 0.0, 0.0, 1.0);
        return;
    }
#if GS_FEATURE_PICTURE
    vec3 color = adjustedPicture(mix(uUv0, uUv1, sample_coord));
#else
    vec3 color = texture2D(uTexture, mix(uUv0, uUv1, sample_coord)).rgb;
#endif
    gl_FragColor = vec4(color * uImageBrightness, 1.0);
#else
    // Without coordinate remapping the quad spans exactly the source frame (uUv0..uUv1),
    // so every fragment samples inside it and vTexCoord is its texture coordinate.
#if GS_FEATURE_PICTURE
    vec3 color = adjustedPicture(vTexCoord);
#else
    vec3 color = texture2D(uTexture, vTexCoord).rgb;
#endif
#if GS_FEATURE_DEBLOCKING || GS_FEATURE_DITHERING
    GS_HP vec2 range = uUv1 - uUv0;
    range.x = abs(range.x) < 0.0001 ? 0.0001 : range.x;
    range.y = abs(range.y) < 0.0001 ? 0.0001 : range.y;
    GS_HP vec2 pixel = floor((vTexCoord - uUv0) / range * uFrameSize);
    GS_HP vec2 uv_step = range / uFrameSize;
#endif
#if GS_FEATURE_DEBLOCKING
    float color_luma = luma(color);
    vec3 deblocked = deblockAxis(vTexCoord, vec2(uv_step.x, 0.0), pixel.x, uFrameSize.x, color, color_luma, color);
    color = deblockAxis(vTexCoord, vec2(0.0, uv_step.y), pixel.y, uFrameSize.y, color, color_luma, deblocked);
#endif
#if GS_FEATURE_DITHERING
    color = applyDithering(pixel, uv_step, color);
#endif
    gl_FragColor = vec4(color * uImageBrightness, 1.0);
#endif
}
)glsl";

//===================================================================================
//===================================================================================
// Checks one exact extension name in the space-delimited GLES extension list.
bool hasGlExtension(const char* extensions, const char* required_extension)
{
    if (extensions == nullptr || required_extension == nullptr || required_extension[0] == '\0')
    {
        return false;
    }

    const std::string extension_list(extensions);
    const std::string required(required_extension);
    size_t position = 0;
    while ((position = extension_list.find(required, position)) != std::string::npos)
    {
        const bool starts_token = position == 0 || extension_list[position - 1] == ' ';
        const size_t end = position + required.size();
        const bool ends_token = end == extension_list.size() || extension_list[end] == ' ';
        if (starts_token && ends_token)
        {
            return true;
        }
        position = end;
    }
    return false;
}

//===================================================================================
//===================================================================================
// Builds a fragment shader with a derivative implementation supported by the active GLES
// driver, sampling a 2D texture or an external (EGL image) texture.
std::string buildFragmentShader(uint8_t features, bool has_standard_derivatives, bool external_texture)
{
    const bool needs_frame_size = (features & (kShaderFeatureStabilization |
                                               kShaderFeatureDeblocking |
                                               kShaderFeatureDithering |
                                               kShaderFeaturePicture)) != 0;
    std::string source;
    source.reserve(12000);
    if (has_standard_derivatives)
    {
        source += "#extension GL_OES_standard_derivatives : enable\n";
    }
    if (external_texture)
    {
        source += "#extension GL_OES_EGL_image_external : require\n";
    }
    source += "#define GS_EXTERNAL_TEXTURE ";
    source += external_texture ? "1\n" : "0\n";
    source += "#define GS_HAS_STANDARD_DERIVATIVES ";
    source += has_standard_derivatives ? "1\n" : "0\n";
    source += "#define GS_FEATURE_LENS ";
    source += (features & kShaderFeatureLens) != 0 ? "1\n" : "0\n";
    source += "#define GS_FEATURE_STABILIZATION ";
    source += (features & kShaderFeatureStabilization) != 0 ? "1\n" : "0\n";
    source += "#define GS_FEATURE_DEBLOCKING ";
    source += (features & kShaderFeatureDeblocking) != 0 ? "1\n" : "0\n";
    source += "#define GS_FEATURE_DITHERING ";
    source += (features & kShaderFeatureDithering) != 0 ? "1\n" : "0\n";
    source += "#define GS_FEATURE_PICTURE ";
    source += (features & kShaderFeaturePicture) != 0 ? "1\n" : "0\n";
    source += "#define GS_FEATURE_SHARPNESS ";
    source += (features & kShaderFeatureSharpness) != 0 ? "1\n" : "0\n";
    source += "#define GS_NEEDS_FRAME_SIZE ";
    source += needs_frame_size ? "1\n" : "0\n";
    source += kComposedFragmentShader;
    return source;
}

//===================================================================================
//===================================================================================
// Compiles one GLES shader and logs driver errors.
GLuint compileShader(GLenum type, const char* source)
{
    const GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);

    GLint compiled = GL_FALSE;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
    if (compiled != GL_TRUE)
    {
        char log[512] = {};
        glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
        LOGE("Video shader compile failed: {}", log);
        glDeleteShader(shader);
        return 0;
    }

    return shader;
}

//===================================================================================
//===================================================================================
// Links a GLES program from static vertex and fragment shader sources.
GLuint createProgram(const char* fragment_source)
{
    const GLuint vertex_shader = compileShader(GL_VERTEX_SHADER, kVideoVertexShader);
    const GLuint fragment_shader = compileShader(GL_FRAGMENT_SHADER, fragment_source);
    if (vertex_shader == 0 || fragment_shader == 0)
    {
        glDeleteShader(vertex_shader);
        glDeleteShader(fragment_shader);
        return 0;
    }

    const GLuint program = glCreateProgram();
    glAttachShader(program, vertex_shader);
    glAttachShader(program, fragment_shader);
    glBindAttribLocation(program, 0, "aPosition");
    glBindAttribLocation(program, 1, "aTexCoord");
    glLinkProgram(program);
    glDeleteShader(vertex_shader);
    glDeleteShader(fragment_shader);

    GLint linked = GL_FALSE;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if (linked != GL_TRUE)
    {
        char log[512] = {};
        glGetProgramInfoLog(program, sizeof(log), nullptr, log);
        LOGE("Video shader link failed: {}", log);
        glDeleteProgram(program);
        return 0;
    }

    return program;
}

//===================================================================================
//===================================================================================
// Compiles one shader table from the feature masks used by that render pass.
bool compileShaderPrograms(GLuint* programs,
                           const uint8_t* feature_masks,
                           uint8_t program_count,
                           const char* pass_name,
                           bool has_standard_derivatives,
                           bool external_texture)
{
    for (uint8_t features = 0; features < program_count; ++features)
    {
        const std::string fragment_shader =
            buildFragmentShader(feature_masks[features], has_standard_derivatives, external_texture);
        programs[features] = createProgram(fragment_shader.c_str());
        if (programs[features] == 0)
        {
            LOGE("Video {} shader program failed index={} mask={}",
                 pass_name,
                 static_cast<int>(features),
                 static_cast<int>(feature_masks[features]));
            for (uint8_t index = 0; index < features; ++index)
            {
                if (programs[index] != 0)
                {
                    glDeleteProgram(programs[index]);
                    programs[index] = 0;
                }
            }
            return false;
        }
    }
    LOGI("Video {} shader compiled {} feature combinations", pass_name, static_cast<int>(program_count));
    return true;
}

//===================================================================================
//===================================================================================
// Converts a screen coordinate into OpenGL normalized device coordinates.
float screenToNdcX(float value, float surface_width)
{
    return value / surface_width * 2.0f - 1.0f;
}

//===================================================================================
//===================================================================================
// Converts a screen coordinate into OpenGL normalized device coordinates.
float screenToNdcY(float value, float surface_height)
{
    return 1.0f - value / surface_height * 2.0f;
}
}

namespace gs::render
{

//===================================================================================
//===================================================================================
// Converts an OFF/LOW/MED/HIGH postprocessing level into a coefficient multiplier.
float postprocessingLevelScale(uint8_t level)
{
    switch (level)
    {
    case 1: return 0.5f;
    case 2: return 1.0f;
    case 3: return 2.0f;
    default: return 0.0f;
    }
}

//===================================================================================
//===================================================================================
// Whether the adjustment needs neighbouring pixels.
bool PictureAdjustment::changesDetail() const
{
    return follow_edges || sharpness != 0.0f;
}

//===================================================================================
//===================================================================================
// Whether the picture has to go through the shader for it.
bool PictureAdjustment::changesPicture() const
{
    return changesDetail() || brightness != 0.0f || contrast != 1.0f || saturation != 1.0f;
}

//===================================================================================
//===================================================================================
// Turns the steps of the menu into what the shader needs.
PictureAdjustment buildAnalogPictureAdjustment()
{
    const gs::analog::PictureSettings settings = gs::analog::pictureSettings();
    PictureAdjustment result;
    // When High cannot negotiate USB 3 the receiver delivers Normal frames.
    result.follow_edges = gs::analog::detail() != gs::analog::Detail::Smooth &&
                          gs::analog::highDetailState() != gs::analog::HighDetailState::On;
    result.sharpness = settings.sharpnessGain();
    const gs::analog::PictureColours colours = gs::analog::pictureColours(settings);
    result.brightness = colours.brightness;
    result.contrast = colours.contrast;
    result.saturation = colours.saturation;
    result.noise = gs::analog::pictureNoise();
    return result;
}

//===================================================================================
//===================================================================================
// Builds bounded postprocessing strengths from GS controls and current OV JPEG quality.
VideoPostprocessingParams buildVideoPostprocessingParams(uint8_t current_quality)
{
    VideoPostprocessingParams params = {};
    const float deblocking_scale = s_postprocessingState.jpeg_deblocking_enabled ? 1.0f : 0.0f;
    const float dithering_scale = postprocessingLevelScale(s_postprocessingState.adaptive_dithering_level);

    // A zero current_quality means no air stats have reached GS yet, not maximum
    // camera quality. Use a visible middle fallback until real stats arrive.
    const uint8_t effective_quality = current_quality != 0 ? current_quality : kJpegQualityUnknownFallback;
    const float artifact = std::clamp((static_cast<float>(effective_quality) - kJpegQualityBest) /
                                      (kJpegQualityWorst - kJpegQualityBest),
                                      0.0f,
                                      1.0f);

    if (deblocking_scale > 0.0f)
    {
        // OV sensors use larger quality numbers for stronger JPEG quantization, so the
        // shader uses wider alpha/beta/tc thresholds at lower quality while still
        // keeping smoothing focused on likely JPEG block boundaries.
        params.deblocking_strength = (0.50f + 0.30f * artifact) * deblocking_scale;
        params.deblocking_alpha = (28.0f + 40.0f * artifact) / 255.0f;
        params.deblocking_beta = (22.0f + 32.0f * artifact) / 255.0f;
        params.deblocking_tc = std::min((0.50f + 0.30f * artifact) * deblocking_scale, 1.0f);
    }

    if (dithering_scale > 0.0f)
    {
        params.dithering_strength = ((6.0f + 7.0f * artifact) * dithering_scale) / 255.0f;
        params.dithering_flat_threshold = 0.020f + 0.022f * artifact;
    }

    return params;
}

//===================================================================================
//===================================================================================
// Releases GLES resources owned by VideoShaderRenderer.
VideoShaderRenderer::~VideoShaderRenderer()
{
    release();
}

//===================================================================================
//===================================================================================
// Deletes startup-compiled shader programs.
void VideoShaderRenderer::release()
{
    for (unsigned int& program : m_artifact_programs)
    {
        if (program != 0)
        {
            glDeleteProgram(program);
            program = 0;
        }
    }
    for (unsigned int& program : m_display_programs)
    {
        if (program != 0)
        {
            glDeleteProgram(program);
            program = 0;
        }
    }
    for (auto& variant : m_picture_programs)
    {
        for (unsigned int& program : variant)
        {
            if (program != 0)
            {
                glDeleteProgram(program);
                program = 0;
            }
        }
    }
    for (unsigned int& program : m_external_display_programs)
    {
        if (program != 0)
        {
            glDeleteProgram(program);
            program = 0;
        }
    }
    m_programs_ready = false;
    for (int i = 0; i < 2; i++)
    {
        m_picture_programs_checked[i] = false;
        m_picture_programs_ready[i] = false;
    }
    m_external_programs_checked = false;
    m_external_programs_ready = false;
    releaseArtifactTarget();
}

//===================================================================================
//===================================================================================
// Deletes the source-resolution artifact pass framebuffer and texture.
void VideoShaderRenderer::releaseArtifactTarget()
{
    if (m_artifact_framebuffer != 0)
    {
        glDeleteFramebuffers(1, &m_artifact_framebuffer);
        m_artifact_framebuffer = 0;
    }
    if (m_artifact_texture != 0)
    {
        glDeleteTextures(1, &m_artifact_texture);
        m_artifact_texture = 0;
    }
    m_artifact_width = 0;
    m_artifact_height = 0;
}

//===================================================================================
//===================================================================================
// Creates or resizes the camera-resolution texture used by the artifact pass.
bool VideoShaderRenderer::ensureArtifactTarget(int frame_width, int frame_height)
{
    const int target_width = std::max(frame_width, 1);
    const int target_height = std::max(frame_height, 1);
    if (m_artifact_texture != 0 &&
        m_artifact_framebuffer != 0 &&
        m_artifact_width == target_width &&
        m_artifact_height == target_height)
    {
        return true;
    }

    releaseArtifactTarget();
    glGenTextures(1, &m_artifact_texture);
    glBindTexture(GL_TEXTURE_2D, m_artifact_texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D,
                 0,
                 GL_RGBA,
                 target_width,
                 target_height,
                 0,
                 GL_RGBA,
                 GL_UNSIGNED_BYTE,
                 nullptr);
    glGenFramebuffers(1, &m_artifact_framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, m_artifact_framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_artifact_texture, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
    {
        LOGE("Video artifact framebuffer incomplete {}x{}", target_width, target_height);
        releaseArtifactTarget();
        return false;
    }
    m_artifact_width = target_width;
    m_artifact_height = target_height;
    return true;
}

//===================================================================================
//===================================================================================
// Draws one 2D video texture through optional artifact and display shader stages.
bool VideoShaderRenderer::draw(unsigned int texture,
                               const VideoQuad& quad,
                               float clip_x,
                               float clip_y,
                               float clip_width,
                               float clip_height,
                               float surface_width,
                               float surface_height,
                               int frame_width,
                               int frame_height,
                               const LensCorrectionParams& lens_params,
                               const gs::stabilization::StabilizationTransform& stabilization_transform,
                               const VideoPostprocessingParams& postprocessing_params,
                               float image_brightness)
{
    return drawTexture(texture, false, quad, clip_x, clip_y, clip_width, clip_height, surface_width,
                       surface_height, frame_width, frame_height, lens_params, stabilization_transform,
                       postprocessing_params, image_brightness);
}

//===================================================================================
//===================================================================================
// Draws one external (EGL image) video texture with the display stage only: decoder
// video needs no JPEG artifact pass, so lens correction and stabilization are all.
bool VideoShaderRenderer::drawExternal(unsigned int texture,
                                       const VideoQuad& quad,
                                       float clip_x,
                                       float clip_y,
                                       float clip_width,
                                       float clip_height,
                                       float surface_width,
                                       float surface_height,
                                       int frame_width,
                                       int frame_height,
                                       const LensCorrectionParams& lens_params,
                                       const gs::stabilization::StabilizationTransform& stabilization_transform,
                                       float image_brightness)
{
    return drawTexture(texture, true, quad, clip_x, clip_y, clip_width, clip_height, surface_width,
                       surface_height, frame_width, frame_height, lens_params, stabilization_transform,
                       VideoPostprocessingParams{}, image_brightness);
}

//===================================================================================
//===================================================================================
// Draws one textured video quad through optional artifact and display shader stages.
// An external texture is drawn by the display stage alone, with its own programs.
bool VideoShaderRenderer::drawTexture(unsigned int texture,
                                      bool external_texture,
                                      const VideoQuad& quad,
                                      float clip_x,
                                      float clip_y,
                                      float clip_width,
                                      float clip_height,
                                      float surface_width,
                                      float surface_height,
                                      int frame_width,
                                      int frame_height,
                                      const LensCorrectionParams& lens_params,
                                      const gs::stabilization::StabilizationTransform& stabilization_transform,
                                      const VideoPostprocessingParams& postprocessing_params,
                                      float image_brightness)
{
    if (texture == 0 ||
        quad.width <= 0.0f ||
        quad.height <= 0.0f ||
        clip_width <= 0.0f ||
        clip_height <= 0.0f ||
        surface_width <= 0.0f ||
        surface_height <= 0.0f)
    {
        return false;
    }

    if (!m_programs_ready)
    {
        const char* gl_extensions = reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS));
        const bool has_standard_derivatives = hasGlExtension(gl_extensions, "GL_OES_standard_derivatives");
        const char* gl_version = reinterpret_cast<const char*>(glGetString(GL_VERSION));
        LOGI("Video shader GLES version={} standard_derivatives={}",
             gl_version != nullptr ? gl_version : "unknown",
             has_standard_derivatives ? "supported" : "fallback");
        if (!compileShaderPrograms(m_artifact_programs,
                                   kArtifactShaderFeatureMasks,
                                   kArtifactShaderProgramCount,
                                   "artifact",
                                   has_standard_derivatives,
                                   false) ||
            !compileShaderPrograms(m_display_programs,
                                   kDisplayShaderFeatureMasks,
                                   kDisplayShaderProgramCount,
                                   "display",
                                   has_standard_derivatives,
                                   false))
        {
            return false;
        }
        m_programs_ready = true;
    }
    const PictureAdjustment& picture = postprocessing_params.picture;
    const bool picture_wanted = !external_texture && picture.changesPicture();
    const int variant = picture.sharpness != 0.0f ? 1 : 0;
    if (picture_wanted && !m_picture_programs_checked[variant])
    {
        uint8_t masks[kDisplayShaderProgramCount];
        for (unsigned int i = 0; i < kDisplayShaderProgramCount; i++)
        {
            masks[i] = kPictureShaderFeatureMasks[i] | (variant ? kShaderFeatureSharpness : 0);
        }
        m_picture_programs_checked[variant] = true;
        m_picture_programs_ready[variant] = compileShaderPrograms(m_picture_programs[variant], masks,
                                                                 kDisplayShaderProgramCount, "picture", false, false);
    }
    // The unchanged picture is better than none.
    const bool picture_enabled = picture_wanted && m_picture_programs_ready[variant];
    if (external_texture && !m_external_programs_checked)
    {
        // Compiled only when a platform draws decoder buffers, so drivers without
        // GL_OES_EGL_image_external never see the extension directive.
        m_external_programs_checked = true;
        const char* gl_extensions = reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS));
        m_external_programs_ready = hasGlExtension(gl_extensions, "GL_OES_EGL_image_external") &&
                                    compileShaderPrograms(m_external_display_programs,
                                                          kDisplayShaderFeatureMasks,
                                                          kDisplayShaderProgramCount,
                                                          "external display",
                                                          hasGlExtension(gl_extensions, "GL_OES_standard_derivatives"),
                                                          true);
    }
    if (external_texture && !m_external_programs_ready)
    {
        return false;
    }

    float inv00 = 1.0f;
    float inv01 = 0.0f;
    float inv02 = 0.0f;
    float inv10 = 0.0f;
    float inv11 = 1.0f;
    float inv12 = 0.0f;
    bool stabilization_enabled = false;
    if (stabilization_transform.enabled &&
             stabilization_transform.width == frame_width &&
             stabilization_transform.height == frame_height)
    {
        const float det = stabilization_transform.m00 * stabilization_transform.m11 -
                          stabilization_transform.m01 * stabilization_transform.m10;
        if (std::abs(det) > 0.000001f)
        {
            // OpenCV warp matrices used by the stabilizer already map output pixel -> source sample.
            // Feed the same mapping to the shader (do not invert), otherwise compensation direction flips.
            inv00 = stabilization_transform.m00;
            inv01 = stabilization_transform.m01;
            inv10 = stabilization_transform.m10;
            inv11 = stabilization_transform.m11;
            inv02 = stabilization_transform.m02;
            inv12 = stabilization_transform.m12;
            stabilization_enabled = true;
        }
    }

    const bool lens_enabled = isLensCorrectionEnabled(lens_params);
    const float final_image_brightness = std::clamp(image_brightness, 0.0f, 1.0f);
    const bool deblocking_enabled = !external_texture && postprocessing_params.deblocking_strength > 0.0f;
    const bool dithering_enabled = !external_texture && postprocessing_params.dithering_strength > 0.0f;
    // Artifact correction is defined on the source JPEG pixel grid on every platform.
    // This keeps JPEG block boundaries and the dither pattern stable under display scaling.
    // GPU cost measured on the Radxa ZERO 3 (Mali-G52 2EE, devfreq max 400 MHz, 1280x720
    // camera on a 1280x720 KMS mode, direct pass): whole frame 18.9 ms with deblocking +
    // dithering (24.3 ms before the shader rewrite) vs ~5.8 ms without. The pass is ALU
    // bound: neighbour fetches, constant folding, an RGBA source texture and a higher DDR
    // clock changed little. A per-edge precompute pass was estimated at only ~2 ms more,
    // because branches and lookups in the main pass cost as much as the work they replace.
    const bool dither_in_artifact_pass = dithering_enabled;
    const bool artifact_pass_enabled = deblocking_enabled || dither_in_artifact_pass;
    const bool full_frame_uv = std::abs(std::abs(quad.u1 - quad.u0) - 1.0f) < 0.0001f &&
                               std::abs(std::abs(quad.v1 - quad.v0) - 1.0f) < 0.0001f;
    // The direct path is valid only for a one-to-one source-to-target draw. Otherwise it
    // shades the target pixel grid instead of the camera pixel grid, which changes artifact
    // processing semantics and can miss KMS page-flip deadlines on scaled Mali output.
    const bool source_matches_target = frame_width == static_cast<int>(std::round(clip_width)) &&
                                       frame_height == static_cast<int>(std::round(clip_height));
    const bool direct_artifact_pass = artifact_pass_enabled &&
                                      source_matches_target &&
                                      !lens_enabled &&
                                      !stabilization_enabled &&
                                      !picture_enabled &&
                                      full_frame_uv;
    const uint8_t artifact_program_index = (deblocking_enabled ? 1u : 0u) |
                                           (dither_in_artifact_pass ? 2u : 0u);
    const uint8_t display_program_index = (lens_enabled ? 1u : 0u) |
                                          (stabilization_enabled ? 2u : 0u);
    const GLuint artifact_program = m_artifact_programs[artifact_program_index];
    const GLuint display_program = picture_enabled ? m_picture_programs[variant][display_program_index]
                                                    : external_texture ? m_external_display_programs[display_program_index]
                                                    : m_display_programs[display_program_index];
    const GLenum display_target = external_texture ? GL_TEXTURE_EXTERNAL_OES : GL_TEXTURE_2D;
    if ((artifact_pass_enabled && artifact_program == 0) ||
        (!direct_artifact_pass && display_program == 0))
    {
        return false;
    }

    // (x1, y1) is where the picture's own top left corner goes. For a rotated picture that
    // is the bottom right corner of the quad.
    float x1 = quad.x;
    float y1 = quad.y;
    float x2 = quad.x + quad.width;
    float y2 = quad.y + quad.height;
    if (quad.rotated_180)
    {
        std::swap(x1, x2);
        std::swap(y1, y2);
    }
    const GLfloat vertices[] = {
        screenToNdcX(x1, surface_width), screenToNdcY(y1, surface_height), quad.u0, quad.v0,
        screenToNdcX(x2, surface_width), screenToNdcY(y1, surface_height), quad.u1, quad.v0,
        screenToNdcX(x1, surface_width), screenToNdcY(y2, surface_height), quad.u0, quad.v1,
        screenToNdcX(x2, surface_width), screenToNdcY(y2, surface_height), quad.u1, quad.v1,
    };

    GLint previous_program = 0;
    GLint previous_texture = 0;
    GLint previous_active_texture = 0;
    GLint previous_framebuffer = 0;
    GLint previous_viewport[4] = {};
    GLint previous_scissor_box[4] = {};
    GLboolean scissor_was_enabled = glIsEnabled(GL_SCISSOR_TEST);
    glGetIntegerv(GL_CURRENT_PROGRAM, &previous_program);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &previous_active_texture);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous_texture);
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &previous_framebuffer);
    glGetIntegerv(GL_VIEWPORT, previous_viewport);
    glGetIntegerv(GL_SCISSOR_BOX, previous_scissor_box);

    const GLint scissor_x = static_cast<GLint>(std::round(clip_x));
    const GLint scissor_y = static_cast<GLint>(std::round(surface_height - clip_y - clip_height));
    const GLsizei scissor_w = static_cast<GLsizei>(std::round(clip_width));
    const GLsizei scissor_h = static_cast<GLsizei>(std::round(clip_height));

    GLuint display_texture = texture;
    if (artifact_pass_enabled)
    {
        if (direct_artifact_pass && m_artifact_framebuffer != 0)
        {
            releaseArtifactTarget();
        }
        if (!direct_artifact_pass && !ensureArtifactTarget(frame_width, frame_height))
        {
            glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(previous_framebuffer));
            glViewport(previous_viewport[0], previous_viewport[1], previous_viewport[2], previous_viewport[3]);
            glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(previous_texture));
            glUseProgram(static_cast<GLuint>(previous_program));
            glActiveTexture(static_cast<GLenum>(previous_active_texture));
            return false;
        }

        static bool s_logged_artifact_pass_active = false;
        if (!s_logged_artifact_pass_active)
        {
            s_logged_artifact_pass_active = true;
            LOGI("Video artifact shader active target={} deblock=({:.3f},{:.3f},{:.3f},{:.3f}) dither=({:.4f},{:.3f})",
                 direct_artifact_pass ? "final" : "intermediate",
                 postprocessing_params.deblocking_strength,
                 postprocessing_params.deblocking_alpha,
                 postprocessing_params.deblocking_beta,
                 postprocessing_params.deblocking_tc,
                 postprocessing_params.dithering_strength,
                 postprocessing_params.dithering_flat_threshold);
        }

        const GLfloat artifact_vertices[] = {
            -1.0f,  1.0f, 0.0f, 1.0f,
             1.0f,  1.0f, 1.0f, 1.0f,
            -1.0f, -1.0f, 0.0f, 0.0f,
             1.0f, -1.0f, 1.0f, 0.0f,
        };
        const GLfloat* artifact_draw_vertices = direct_artifact_pass ? vertices : artifact_vertices;
        if (direct_artifact_pass)
        {
            glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(previous_framebuffer));
            glViewport(previous_viewport[0], previous_viewport[1], previous_viewport[2], previous_viewport[3]);
            glEnable(GL_SCISSOR_TEST);
            glScissor(scissor_x, scissor_y, scissor_w, scissor_h);
        }
        else
        {
            glBindFramebuffer(GL_FRAMEBUFFER, m_artifact_framebuffer);
            glViewport(0, 0, m_artifact_width, m_artifact_height);
            glDisable(GL_SCISSOR_TEST);
        }
        glUseProgram(artifact_program);
        glBindTexture(GL_TEXTURE_2D, texture);
        glUniform1i(glGetUniformLocation(artifact_program, "uTexture"), 0);
        // An intermediate artifact texture stays at full brightness. Apply menu
        // dimming only in the stage that writes the final display target.
        glUniform1f(glGetUniformLocation(artifact_program, "uImageBrightness"),
                    direct_artifact_pass ? final_image_brightness : 1.0f);
        glUniform2f(glGetUniformLocation(artifact_program, "uUv0"),
                    direct_artifact_pass ? quad.u0 : 0.0f,
                    direct_artifact_pass ? quad.v0 : 1.0f);
        glUniform2f(glGetUniformLocation(artifact_program, "uUv1"),
                    direct_artifact_pass ? quad.u1 : 1.0f,
                    direct_artifact_pass ? quad.v1 : 0.0f);
        glUniform2f(glGetUniformLocation(artifact_program, "uFrameSize"),
                    static_cast<float>(std::max(frame_width, 1)),
                    static_cast<float>(std::max(frame_height, 1)));
        if (deblocking_enabled)
        {
            glUniform4f(glGetUniformLocation(artifact_program, "uDeblockParams"),
                        postprocessing_params.deblocking_strength,
                        postprocessing_params.deblocking_alpha,
                        postprocessing_params.deblocking_beta,
                        postprocessing_params.deblocking_tc);
        }
        if (dither_in_artifact_pass)
        {
            glUniform2f(glGetUniformLocation(artifact_program, "uDitherParams"),
                        postprocessing_params.dithering_strength,
                        postprocessing_params.dithering_flat_threshold);
        }
        glEnableVertexAttribArray(0);
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), artifact_draw_vertices);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), artifact_draw_vertices + 2);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glDisableVertexAttribArray(0);
        glDisableVertexAttribArray(1);
        if (!direct_artifact_pass)
        {
            display_texture = m_artifact_texture;
        }
    }

    if (!direct_artifact_pass)
    {
        glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(previous_framebuffer));
        glViewport(previous_viewport[0], previous_viewport[1], previous_viewport[2], previous_viewport[3]);
        glUseProgram(display_program);
        glBindTexture(display_target, display_texture);
        glUniform1i(glGetUniformLocation(display_program, "uTexture"), 0);
        glUniform1f(glGetUniformLocation(display_program, "uImageBrightness"), final_image_brightness);
        glUniform2f(glGetUniformLocation(display_program, "uUv0"), quad.u0, quad.v0);
        glUniform2f(glGetUniformLocation(display_program, "uUv1"), quad.u1, quad.v1);
        if (stabilization_enabled || picture_enabled)
        {
            glUniform2f(glGetUniformLocation(display_program, "uFrameSize"),
                        static_cast<float>(std::max(frame_width, 1)),
                        static_cast<float>(std::max(frame_height, 1)));
        }
        if (picture_enabled)
        {
            glUniform3f(glGetUniformLocation(display_program, "uPictureDetail"),
                        picture.follow_edges ? 1.0f : 0.0f, picture.sharpness, picture.noise);
            glUniform3f(glGetUniformLocation(display_program, "uPictureColour"),
                        picture.saturation, picture.contrast, picture.brightness);
        }
        if (stabilization_enabled)
        {
            glUniform3f(glGetUniformLocation(display_program, "uStabilizationInv0"), inv00, inv01, inv02);
            glUniform3f(glGetUniformLocation(display_program, "uStabilizationInv1"), inv10, inv11, inv12);
        }
        if (lens_enabled)
        {
            const float aspect = frame_height > 0
                ? static_cast<float>(std::max(frame_width, 1)) / static_cast<float>(frame_height)
                : 1.0f;
            glUniform3f(glGetUniformLocation(display_program, "uRadial"), lens_params.k1, lens_params.k2, lens_params.k3);
            glUniform2f(glGetUniformLocation(display_program, "uTangential"), lens_params.p1, lens_params.p2);
            const float focal_x = lens_params.has_camera_matrix ? lens_params.fx_norm : 0.5f / std::max(aspect, 0.0001f);
            const float focal_y = lens_params.has_camera_matrix ? lens_params.fy_norm : 0.5f;
            const float principal_x = lens_params.has_camera_matrix ? lens_params.cx_norm : 0.5f;
            const float principal_y = lens_params.has_camera_matrix ? lens_params.cy_norm : 0.5f;
            glUniform2f(glGetUniformLocation(display_program, "uFocalNorm"), focal_x, focal_y);
            glUniform2f(glGetUniformLocation(display_program, "uPrincipalNorm"), principal_x, principal_y);
        }

        glEnable(GL_SCISSOR_TEST);
        glScissor(scissor_x, scissor_y, scissor_w, scissor_h);
        glEnableVertexAttribArray(0);
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), vertices);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), vertices + 2);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glDisableVertexAttribArray(0);
        glDisableVertexAttribArray(1);
        if (external_texture)
        {
            glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);
        }
    }

    if (scissor_was_enabled)
    {
        glScissor(previous_scissor_box[0],
                  previous_scissor_box[1],
                  previous_scissor_box[2],
                  previous_scissor_box[3]);
    }
    else
    {
        glDisable(GL_SCISSOR_TEST);
    }
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(previous_texture));
    glUseProgram(static_cast<GLuint>(previous_program));
    glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(previous_framebuffer));
    glViewport(previous_viewport[0], previous_viewport[1], previous_viewport[2], previous_viewport[3]);
    glActiveTexture(static_cast<GLenum>(previous_active_texture));
    return true;
}
}

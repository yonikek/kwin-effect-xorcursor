// SPDX-License-Identifier: GPL-2.0-or-later
//
// GLSL for the adaptive outline. Kept apart from the effect so that the tests can
// compile and render the very same sources without KWin.
#pragma once

#include <QByteArray>

namespace XorCursorDetail
{

// ---- Adaptive outline shaders (compiled only when the option is enabled) ----
// Shared by both stages: how to invert a background pixel and how bright it looks.
// Mode 0: the buffer holds a gamma-like encoding (sRGB, gamma 2.2, BT.1886), so the
// complement is taken in the encoded domain. Mode 1: the buffer is linear light
// (HDR compositing), so the complement is taken perceptually, around the white level.
inline constexpr const char *kAdaptiveHelpers = R"GLSL(
uniform vec3 whiteLevel;
uniform float encodingMode;

float srgbOetf(float x)
{
    return x <= 0.0031308 ? 12.92 * x : 1.055 * pow(x, 1.0 / 2.4) - 0.055;
}

float srgbEotf(float x)
{
    return x <= 0.04045 ? x / 12.92 : pow((x + 0.055) / 1.055, 2.4);
}

vec3 normalizedBackground(vec3 c)
{
    return clamp(c / max(whiteLevel, vec3(1e-6)), 0.0, 1.0);
}

float perceptualLuma(vec3 c)
{
    // Brightness as it looks, relative to the white level: on linear (HDR) buffers the
    // raw value is neither relative to white nor perceptual, so a 0.5 decision on it
    // would pick the wrong outline colour.
    vec3 n = normalizedBackground(c);
    if (encodingMode > 0.5) {
n = vec3(srgbOetf(n.r), srgbOetf(n.g), srgbOetf(n.b));
    }
    return dot(n, vec3(0.2126, 0.7152, 0.0722));
}

vec3 invertBackground(vec3 c)
{
    vec3 n = normalizedBackground(c);
    if (encodingMode <= 0.5) {
// Gamma-like encoding: the complement in the encoded domain.
return (1.0 - n) * whiteLevel;
    }
    // Linear light: complement perceptually, around the white level.
    vec3 s = vec3(srgbOetf(n.r), srgbOetf(n.g), srgbOetf(n.b));
    vec3 i = 1.0 - s;
    return vec3(srgbEotf(i.r), srgbEotf(i.g), srgbEotf(i.b)) * whiteLevel;
}
)GLSL";

// The quad is a static unit square; its place on screen comes from uniforms, so no
// vertex data is uploaded per frame. Background brightness is sampled per-pixel in
// the fragment shader so the outline color tracks local background brightness,
// avoiding abrupt black-to-white transitions across gradients.
inline constexpr const char *kAdaptiveVertex = R"GLSL(
in vec2 position;
in vec2 texcoord;

uniform mat4 modelViewProjectionMatrix;
uniform vec2 quadOrigin;
uniform vec2 quadSize;
uniform vec2 cursorOrigin;
uniform vec2 cursorSize;
uniform vec2 backgroundOrigin;
uniform vec2 backgroundSize;
uniform mat4 backgroundTextureMatrix;

out vec2 cursorUv;
out vec2 backgroundUv;

void main()
{
    vec2 device = quadOrigin + position * quadSize;
    gl_Position = modelViewProjectionMatrix * vec4(device, 0.0, 1.0);
    cursorUv = (device - cursorOrigin) / cursorSize;
    vec2 rawBackground = (device - backgroundOrigin) / backgroundSize;
    backgroundUv = (backgroundTextureMatrix * vec4(rawBackground, 0.0, 1.0)).xy;
}
)GLSL";

inline constexpr const char *kAdaptiveFragment = R"GLSL(
in vec2 cursorUv;
in vec2 backgroundUv;

out vec4 fragColor;

uniform sampler2D cursorSampler;
uniform sampler2D backgroundSampler;
uniform mat4 cursorTextureMatrix;
uniform vec2 cursorSize;
uniform vec2 cursorTexelSize;
uniform float alphaThreshold;
uniform float outlineRadius;
uniform float outlineInside;

// Black on light backgrounds, white on dark ones.
vec3 outlineColour(float luma)
{
    return luma > 0.5 ? vec3(0.0) : whiteLevel;
}

const vec2 DIRS[8] = vec2[8](
    vec2(1.0, 0.0), vec2(-1.0, 0.0), vec2(0.0, 1.0), vec2(0.0, -1.0),
    vec2(0.7071, 0.7071), vec2(-0.7071, 0.7071), vec2(0.7071, -0.7071), vec2(-0.7071, -0.7071));

const float fragmentAlphaCutoff = 0.002;
const float coreAlphaCutoff = 0.035;
const float outlineSeedCutoff = 0.12;

bool outsideCursor(vec2 uv)
{
    return any(lessThan(uv, vec2(0.0))) || any(greaterThan(uv, vec2(1.0)));
}

float rawCursorAlpha(vec2 uv)
{
    // Padding belongs to the output quad, not to the native cursor image.
    // Clamping here would smear an opaque edge texel through that padding.
    if (outsideCursor(uv)) {
return 0.0;
    }
    return texture(cursorSampler, (cursorTextureMatrix * vec4(uv, 0.0, 1.0)).xy).a;
}

float coreAlphaAt(vec2 uv)
{
    float alpha = rawCursorAlpha(uv);
    return alpha >= coreAlphaCutoff ? alpha : 0.0;
}

float outlineSeedAlphaAt(vec2 uv)
{
    float alpha = rawCursorAlpha(uv);
    return alpha >= outlineSeedCutoff ? alpha : 0.0;
}

float dilatedAlpha(vec2 uv, float radius)
{
    radius = clamp(radius, 0.0, 8.0);
    if (radius <= 0.001) {
return 0.0;
    }

    float result = outlineSeedAlphaAt(uv);
    // Integer offsets up to the radius fill a continuous disk (the loop only visits
    // the square that can contain it). The exact-radius directional samples preserve useful
    // subpixel coverage for fractional widths such as 0.25 and 1.5.
    int reach = int(ceil(radius));
    for (int y = -reach; y <= reach; ++y) {
for (int x = -reach; x <= reach; ++x) {
            vec2 logicalOffset = vec2(float(x), float(y));
            float distanceFromCore = length(logicalOffset);
            if (distanceFromCore > 0.0 && distanceFromCore <= radius + 0.001) {
                result = max(result,
                             outlineSeedAlphaAt(uv + logicalOffset * cursorTexelSize));
            }
}
    }
    for (int i = 0; i < 8; ++i) {
result = max(result,
                     outlineSeedAlphaAt(uv + DIRS[i] * cursorTexelSize * radius));
    }
    return result;
}

vec4 sourceOver(vec4 top, vec4 bottom)
{
    return top + bottom * (1.0 - top.a);
}

// Inward variant: the outline replaces the outermost pixels of the cursor itself, so
// nothing outside the cursor's silhouette is touched.
bool nearCursorEdge(vec2 uv, float radius)
{
    int reach = int(ceil(radius));
    for (int y = -reach; y <= reach; ++y) {
for (int x = -reach; x <= reach; ++x) {
            vec2 offset = vec2(float(x), float(y));
            float distanceFromPixel = length(offset);
            if (distanceFromPixel > 0.0 && distanceFromPixel <= radius + 0.001
                && rawCursorAlpha(uv + offset * cursorTexelSize) < alphaThreshold) {
                return true;
            }
}
    }
    for (int i = 0; i < 8; ++i) {
if (rawCursorAlpha(uv + DIRS[i] * cursorTexelSize * radius) < alphaThreshold) {
            return true;
}
    }
    return false;
}

void drawInwardOutline()
{
    // Partly transparent pixels of at least half coverage are the anti-aliased edge;
    // fainter ones (drop shadows) are left alone.
    float alpha = rawCursorAlpha(cursorUv);
    if (alpha < min(0.5, alphaThreshold)) {
discard;
    }
    vec3 bg = texture(backgroundSampler, backgroundUv).rgb;
    vec3 colour;
    if (alpha < alphaThreshold || nearCursorEdge(cursorUv, outlineRadius)) {
colour = outlineColour(perceptualLuma(bg));
    } else {
colour = invertBackground(bg);
    }
    fragColor = vec4(colour * alpha, alpha); // premultiplied
}

void main()
{
    if (outlineInside > 0.5) {
drawInwardOutline();
return;
    }

    float coreAlpha = coreAlphaAt(cursorUv);
    bool hasOutline = outlineRadius > 0.001;
    if (!hasOutline && coreAlpha <= fragmentAlphaCutoff) {
discard;
    }

    // Sample the background once; reuse it for both inversion and outline color.
    vec3 bg = texture(backgroundSampler, backgroundUv).rgb;

    vec4 coreLayer = vec4(0.0);
    vec4 outlineLayer = vec4(0.0);

    if (coreAlpha >= alphaThreshold) {
// Inside the cursor: draw the complement of the background.
coreLayer = vec4(invertBackground(bg) * coreAlpha, coreAlpha); // premultiplied
    }

    if (hasOutline && coreAlpha < 1.0) {
float outerAlpha = dilatedAlpha(cursorUv, outlineRadius);
if (outerAlpha > 0.001) {
            // Per-pixel outline colour, see outlineColour().
            vec3 outlineColor = outlineColour(perceptualLuma(bg));
            outlineLayer = vec4(outlineColor * outerAlpha, outerAlpha);
}
    }

    // Compose the native-mask core over the outline, then KWin's
    // GL_ONE/GL_ONE_MINUS_SRC_ALPHA blend puts this premultiplied result over
    // the already painted screen.
    fragColor = sourceOver(coreLayer, outlineLayer);
    if (fragColor.a <= fragmentAlphaCutoff) {
discard;
    }
}
)GLSL";

inline QByteArray adaptiveVertexSource()
{
    return QByteArray("#version 140\n") + kAdaptiveHelpers + kAdaptiveVertex;
}

inline QByteArray adaptiveFragmentSource()
{
    return QByteArray("#version 140\n") + kAdaptiveHelpers + kAdaptiveFragment;
}

} // namespace XorCursorDetail

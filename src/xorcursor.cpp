// SPDX-License-Identifier: GPL-2.0-or-later
#include "xorcursor.h"

#include <core/colorspace.h>
#include <cursor.h>
#include <cursorsource.h>
#include <core/output.h>
#include <core/rendertarget.h>
#include <core/renderviewport.h>
#include <effect/effecthandler.h>
#include <opengl/glframebuffer.h>
#include <opengl/glshader.h>
#include <opengl/glshadermanager.h>
#include <opengl/gltexture.h>
#include <opengl/glutils.h>
#include <opengl/glvertexbuffer.h>

#include <KConfigGroup>
#include <KSharedConfig>
#include "xorcursorsettings.h"

#include <QMatrix4x4>

#include <algorithm>
#include <cmath>

namespace KWin
{

    namespace
    {

        // Saves and restores the GL blend state this effect touches.
        class BlendStateGuard
        {
        public:
            BlendStateGuard()
            {
                m_wasEnabled = glIsEnabled(GL_BLEND);
                glGetIntegerv(GL_BLEND_SRC_RGB, &m_srcRgb);
                glGetIntegerv(GL_BLEND_DST_RGB, &m_dstRgb);
                glGetIntegerv(GL_BLEND_SRC_ALPHA, &m_srcAlpha);
                glGetIntegerv(GL_BLEND_DST_ALPHA, &m_dstAlpha);
                glGetIntegerv(GL_BLEND_EQUATION_RGB, &m_eqRgb);
                glGetIntegerv(GL_BLEND_EQUATION_ALPHA, &m_eqAlpha);
            }

            ~BlendStateGuard()
            {
                glBlendEquationSeparate(m_eqRgb, m_eqAlpha);
                glBlendFuncSeparate(m_srcRgb, m_dstRgb, m_srcAlpha, m_dstAlpha);
                if (!m_wasEnabled) {
                    glDisable(GL_BLEND);
                }
            }

        private:
            GLboolean m_wasEnabled = GL_FALSE;
            GLint m_srcRgb = GL_ONE;
            GLint m_dstRgb = GL_ZERO;
            GLint m_srcAlpha = GL_ONE;
            GLint m_dstAlpha = GL_ZERO;
            GLint m_eqRgb = GL_FUNC_ADD;
            GLint m_eqAlpha = GL_FUNC_ADD;
        };

        // True when the bound framebuffer stores colours in a fixed-point format. Such a
        // buffer clamps negative blend results to 0 by itself, so the clamp pass is not
        // needed. Anything unknown (default framebuffer, failed query) returns false,
        // which keeps the clamp pass and is always correct.
        bool boundFramebufferIsFixedPoint()
        {
            GLint fbo = 0;
            glGetIntegerv(GL_FRAMEBUFFER_BINDING, &fbo);
            if (fbo == 0) {
                return false;
            }
            GLint type = 0;
            glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                                  GL_FRAMEBUFFER_ATTACHMENT_COMPONENT_TYPE, &type);
            return type == GL_UNSIGNED_NORMALIZED;
        }

        std::unique_ptr<GLTexture> makeSolidTexture(const QColor &color)
        {
            QImage image(1, 1, QImage::Format_RGBA8888_Premultiplied);
            image.fill(color);
            auto texture = GLTexture::upload(image);
            if (texture) {
                texture->setFilter(GL_NEAREST);
                texture->setWrapMode(GL_CLAMP_TO_EDGE);
            }
            return texture;
        }

        // Schedules a repaint of one rect. EffectsHandler::addRepaint() has taken different
        // rect types across KWin versions: use whichever overload exists and fall back to a
        // full repaint (correct, just slower) when none matches.
        template<typename Handler>
        auto repaintImpl(Handler *handler, const QRect &r, int) -> decltype(handler->addRepaint(Rect(r)), void())
        {
            handler->addRepaint(Rect(r));
        }

        template<typename Handler>
        auto repaintImpl(Handler *handler, const QRect &r, long) -> decltype(handler->addRepaint(r), void())
        {
            handler->addRepaint(r);
        }

        template<typename Handler>
        void repaintImpl(Handler *handler, const QRect &, ...)
        {
            handler->addRepaintFull();
        }

        void repaintRect(const QRect &r)
        {
            repaintImpl(effects, r, 0);
        }

        // ---- Adaptive outline shaders (compiled only when the option is enabled) ----
        // Shared by both stages: how to invert a background pixel and how bright it looks.
        // Mode 0: the buffer holds a gamma-like encoding (sRGB, gamma 2.2, BT.1886), so the
        // complement is taken in the encoded domain. Mode 1: the buffer is linear light
        // (HDR compositing), so the complement is taken perceptually, around the white level.
        const char *kAdaptiveHelpers = R"GLSL(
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
        const char *kAdaptiveVertex = R"GLSL(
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

        const char *kAdaptiveFragment = R"GLSL(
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
        colour = perceptualLuma(bg) > 0.5 ? vec3(0.0) : whiteLevel;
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
            // Per-pixel outline color: black on light backgrounds, white on dark ones.
            float luma = perceptualLuma(bg);
            vec3 outlineColor = luma > 0.5 ? vec3(0.0) : whiteLevel;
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

        // Retry schedule after a failure to draw the cursor.
        constexpr int kInitialRetryMs = 1000;
        constexpr int kMaxRetryMs = 32000;

    } // namespace

    // ---------------------------------------------------------------------------
    // Lifecycle and configuration
    // ---------------------------------------------------------------------------

    XorCursorEffect::XorCursorEffect()
    {
        effects->makeOpenGLContextCurrent();
        m_whiteTexture = makeSolidTexture(Qt::white);
        m_blackTexture = makeSolidTexture(Qt::black);

        // Both shakecursor and hidecursor hide the pointer and draw their own
        // cursor representation. Step aside while either is active
        // (anotherEffectHidesCursor()) so two effects never draw two different
        // cursors at once. They may not be loaded yet, so this is retried later.
        refreshCursorHidingEffects();

        // Same pattern as KWin's own effects: the settings live in KWin's config.
        XorCursorSettings::instance(effects->config());
        reconfigure(ReconfigureAll);

        if (!isActive()) {
            // Without our textures we couldn't draw a cursor, so leave the real one alone.
            return;
        }

        // Repaint only the areas the cursor leaves and enters. Events between two
        // frames accumulate, so every intermediate position is cleaned up.
        connect(effects, &EffectsHandler::mouseChanged, this, [this]() {
            scheduleRepaint(false);
        });
        // String-based so that a missing signal is a runtime warning, not a build error.
        connect(effects, SIGNAL(cursorShapeChanged()), this, SLOT(slotCursorShapeChanged()));

        // refreshCursorImage() hides the real cursor, unless a client cursor is left to KWin.
        refreshCursorImage();
        scheduleRepaint(true);
    }

    XorCursorEffect::~XorCursorEffect()
    {
        showRealCursor();
        // Remove our drawing from the screen.
        if (!m_lastRect.isEmpty()) {
            repaintRect(m_lastRect);
        }
        // The textures are released by the members' destructors; make sure the GL
        // context is current when that happens.
        effects->makeOpenGLContextCurrent();
    }

    bool XorCursorEffect::supported()
    {
        return effects->isOpenGLCompositing();
    }

    bool XorCursorEffect::isActive() const
    {
        return m_whiteTexture && m_blackTexture;
    }

    bool XorCursorEffect::blocksDirectScanout() const
    {
        // While a cursor image is being drawn, direct scanout must be blocked:
        // scanout takes the client buffer straight to the display, so every
        // compositing pass is skipped and nothing would ever draw the inverted
        // cursor - and the real cursor is hidden at the same time. Without a
        // cursor image there is nothing to draw, so scanout can be allowed.
        // While failed the real cursor is visible and we draw nothing, so scanout is fine.
        return m_hasCursor && isActive() && !m_failed;
    }

    int XorCursorEffect::requestedEffectChainPosition() const
    {
        // Late in the chain so the cursor ends up on top of everything.
        return 99;
    }

    void XorCursorEffect::reconfigure(ReconfigureFlags)
    {
        // Options live in kwinrc under [Effect-xorcursor], which is exactly what
        // the KConfigSkeleton generated from xorcursor.kcfg declares. The settings
        // page writes through its own config object, so reread the file first.
        effects->config()->reparseConfiguration();
        auto settings = XorCursorSettings::self();
        settings->read();

        const int threshold = std::clamp(settings->invertThreshold(), 1, 255);
        const bool translucent = settings->drawTranslucentParts();

        m_invertThreshold = threshold;
        m_drawTranslucent = translucent;
        m_invertClientCursors = settings->invertClientCursors();
        m_adaptiveOutline = settings->adaptiveOutline();
        m_outlineWidth = std::clamp(settings->outlineWidth(), 1, 4);
        m_outlineInside = settings->outlineInside();
        m_adaptiveBroken = false; // a changed setup deserves another attempt
        refreshCursorHidingEffects();

        // Reconfigure is rare; unconditionally rebuild the mask next time instead
        // of comparing the previous option values.
        m_imageKey = 0;
        m_image = QImage();
        if (m_failed) {
            m_retryDelayMs = 0; // new settings may fix the problem: retry on the next frame
        }
        if (isActive() && (m_cursorHidden || m_passThrough)) {
            refreshCursorImage();
            scheduleRepaint(true);
        }
    }

    void XorCursorEffect::hideRealCursor()
    {
        if (!isActive()) {
            return; // never hide a cursor we are unable to draw
        }
        // Balanced exactly once, so we never unhide a cursor somebody else hid.
        if (!m_cursorHidden) {
            effects->hideCursor();
            m_cursorHidden = true;
        }
    }

    void XorCursorEffect::showRealCursor()
    {
        if (m_cursorHidden) {
            effects->showCursor();
            m_cursorHidden = false;
        }
    }

    void XorCursorEffect::refreshCursorHidingEffects()
    {
        // Plugin ids of the built-in effects that hide the cursor and draw their own.
        static constexpr std::array<const char *, 2> ids{"shakecursor", "hidecursor"};
        for (size_t i = 0; i < ids.size(); ++i) {
            if (!m_cursorEffects[i]) {
                m_cursorEffects[i] = effects->findEffect(QString::fromLatin1(ids[i]));
            }
        }
    }

    bool XorCursorEffect::anotherEffectHidesCursor()
    {
        // Effects can load after us (or be enabled later), which would leave a pointer
        // null for good if we only looked once. Retry missing ones now and then; this
        // runs per output and frame, so don't search every time.
        constexpr int kLookupInterval = 120;
        if (++m_lookupTicks >= kLookupInterval) {
            m_lookupTicks = 0;
            refreshCursorHidingEffects();
        }

        // KWin reference-counts cursor hiding, so isCursorHidden() cannot tell us
        // whether a foreign effect has taken over the cursor: our own hideCursor()
        // call already makes it return true. Instead, ask the built-in effects that
        // render their own cursor. The real cursor stays hidden throughout (our hide
        // is never released), so there is no flash when the other effect finishes.
        for (const auto &effect : m_cursorEffects) {
            if (effect && effect->isActive()) {
                return true;
            }
        }
        return false;
    }

    // ---------------------------------------------------------------------------
    // Cursor state and damage
    // ---------------------------------------------------------------------------

    bool XorCursorEffect::refreshCursorImage()
    {
        const Cursor *currentCursor = Cursors::self() ? Cursors::self()->currentCursor() : nullptr;
        const CursorSource *source = currentCursor ? currentCursor->source() : nullptr;

        // Cursors that applications provide themselves (a VM viewer passing on the guest's
        // cursor, older GTK apps, ...) are surface cursors, as opposed to theme shapes.
        // With InvertClientCursors off they are left to KWin: the real cursor is shown
        // and we draw nothing, which is also what keeps the application's image intact.
        const bool passThrough = !m_invertClientCursors && source && !source->isBlank()
            && qobject_cast<const SurfaceCursorSource *>(source) != nullptr;
        if (passThrough != m_passThrough) {
            m_passThrough = passThrough;
        }
        if (passThrough) {
            showRealCursor();
        } else if (!m_failed) {
            hideRealCursor(); // idempotent; also takes the cursor back after a pass-through
        }

        // A client can also ask for no cursor at all (a VM viewer that draws the guest's
        // pointer itself, games, ...). KWin then has a blank or missing source and draws
        // nothing, so neither do we, and with no cursor to draw direct scanout is allowed
        // again. In both cases whatever we drew before is recomposed once.
        if (passThrough || !source || source->isBlank()) {
            if (!m_lastRect.isEmpty()) {
                repaintRect(m_lastRect);
                m_lastRect = QRect();
            }
            m_hasCursor = false;
            return false;
        }

        const PlatformCursorImage cursor = effects->cursorImage();
        const QImage image = cursor.image();
        if (image.isNull()) {
            m_hasCursor = false;
            return false;
        }

        const QPointF hotSpot = cursor.hotSpot();
        if (m_hasCursor && hotSpot == m_hotSpot) {
            if (image.cacheKey() == m_imageKey) {
                return true;
            }
            // Same pixels in a different QImage object: don't rebuild or re-upload.
            if (image.size() == m_image.size() && image == m_image) {
                m_imageKey = image.cacheKey();
                return true;
            }
        }

        m_hasCursor = true;
        m_image = image;
        m_imageKey = image.cacheKey();
        m_hotSpot = hotSpot;
        const qreal dpr = image.devicePixelRatio() > 0 ? image.devicePixelRatio() : 1.0;
        m_logicalSize = QSizeF(image.size()) / dpr;

        m_mask = XorCursorDetail::CursorMask::build(image, m_invertThreshold, m_drawTranslucent);
        m_buffersDirty = true; // cleared while painting, with GL current
        m_restDirty = true; // the texture is (re)created while painting, with GL current
        m_cursorFullDirty = true;
        return true;
    }

    int XorCursorEffect::cursorMargin() const
    {
        // 1px covers sub-pixel rounding. The adaptive outline additionally reads and
        // draws up to its width around the cursor, and all of that must be freshly
        // recomposed each frame.
        // An inward outline stays within the cursor, so it needs no extra room.
        return m_adaptiveOutline && !m_outlineInside ? m_outlineWidth + 2 : 1;
    }

    QRect XorCursorEffect::damageRect() const
    {
        if (!m_hasCursor) {
            return QRect();
        }
        const QRectF rect(effects->cursorPos() - m_hotSpot, m_logicalSize);
        // Rounded outward, plus a margin (see cursorMargin()).
        const int margin = cursorMargin();
        return rect.toAlignedRect().adjusted(-margin, -margin, margin, margin);
    }

    void XorCursorEffect::scheduleRepaint(bool force)
    {
        if (m_failed) {
            return; // the real cursor is shown and moves on its own
        }
        const QRect rect = damageRect();
        if (!force && rect == m_lastRect) {
            return;
        }
        if (!m_lastRect.isEmpty()) {
            repaintRect(m_lastRect);
        }
        if (!rect.isEmpty()) {
            repaintRect(rect);
        }
        m_lastRect = rect;
    }

    void XorCursorEffect::slotCursorShapeChanged()
    {
        refreshCursorImage();
        scheduleRepaint(true);
    }

    // ---------------------------------------------------------------------------
    // Painting
    // ---------------------------------------------------------------------------

    void XorCursorEffect::prePaintScreen(ScreenPrePaintData &data)
    {
        // The cursor is drawn by modifying what is already in the buffer, which is not
        // idempotent: a frame that doesn't recompose the area under the cursor would
        // invert the previous frame's result back. Putting the cursor rect into every
        // frame's paint region prevents that, however small the frame's own damage.
        // While failed, only a due retry needs the cursor area recomposed.
        if ((!m_failed || retryDue()) && refreshCursorImage()) {
            const QRect rect = damageRect();
            if (!rect.isEmpty()) {
                data.paint += Rect(rect);
            }
            // Also clean up where the cursor was, in case no event told us it moved.
            if (!m_lastRect.isEmpty() && m_lastRect != rect) {
                data.paint += Rect(m_lastRect);
            }
        }
        Effect::prePaintScreen(data);
    }

    bool XorCursorEffect::paintScreen(const RenderTarget &renderTarget, const RenderViewport &viewport,
                                      int mask, const Region &deviceRegion, LogicalOutput *screen)
    {
        const bool ret = effects->paintScreen(renderTarget, viewport, mask, deviceRegion, screen);
        // Step aside while shakecursor or hidecursor owns the cursor, otherwise this
        // effect would invert the cursor those effects just rendered.
        if (!anotherEffectHidesCursor()) {
            if (paintCursor(renderTarget, viewport, deviceRegion) == PaintResult::Failed) {
                enterFailedState();
            }
        }
        return ret;
    }

    GLVertexBuffer *XorCursorEffect::maskBuffer(const QSize &deviceSize)
    {
        if (m_buffersDirty) {
            m_buffers.clear();
            m_buffersDirty = false;
        }

        const quint32 key = (quint32(deviceSize.width()) << 16) | quint32(deviceSize.height() & 0xffff);
        const auto it = m_buffers.find(key);
        if (it != m_buffers.end()) {
            return it->second.get();
        }

        // Two triangles per rect, positions in device pixels relative to the cursor
        // origin. The textures used with this buffer are a single solid texel, so the
        // texture coordinate is the same everywhere.
        const QList<QRect> rects = m_mask.scaled(deviceSize);
        if (rects.isEmpty()) {
            return nullptr;
        }
        std::vector<GLVertex2D> vertices;
        vertices.reserve(size_t(rects.size()) * 6);
        const QVector2D texcoord(0.5f, 0.5f);
        for (const QRect &r : rects) {
            const float x0 = r.left();
            const float y0 = r.top();
            const float x1 = r.left() + r.width();
            const float y1 = r.top() + r.height();
            vertices.push_back({QVector2D(x0, y0), texcoord});
            vertices.push_back({QVector2D(x0, y1), texcoord});
            vertices.push_back({QVector2D(x1, y0), texcoord});
            vertices.push_back({QVector2D(x1, y0), texcoord});
            vertices.push_back({QVector2D(x0, y1), texcoord});
            vertices.push_back({QVector2D(x1, y1), texcoord});
        }

        auto buffer = std::make_unique<GLVertexBuffer>(GLVertexBuffer::Static);
        buffer->setVertices(vertices);
        return m_buffers.emplace(key, std::move(buffer)).first->second.get();
    }

    bool XorCursorEffect::retryDue() const
    {
        // An invalid (never started) timer counts as expired.
        return m_retryTimer.hasExpired(m_retryDelayMs);
    }

    void XorCursorEffect::enterFailedState()
    {
        // Give the real cursor back so the pointer never disappears, and stop touching
        // the screen. The inverted pixels we may have left behind (for instance on
        // another output) are recomposed by one repaint of the cursor area.
        m_failed = true;
        showRealCursor();
        repaintRect(damageRect());
        if (!m_lastRect.isEmpty()) {
            repaintRect(m_lastRect);
        }
        // Exponential backoff: 1s, 2s, 4s ... 32s. The timer is only consulted by
        // frames that happen anyway, so there are no wakeups while idle.
        m_retryDelayMs = m_retryTimer.isValid() ? std::min(m_retryDelayMs * 2, kMaxRetryMs) : kInitialRetryMs;
        if (m_retryDelayMs < kInitialRetryMs) {
            m_retryDelayMs = kInitialRetryMs;
        }
        m_retryTimer.restart();
    }

    void XorCursorEffect::leaveFailedState()
    {
        // Called only after everything needed to draw has been prepared, so the real
        // cursor is hidden exactly when our drawing is about to replace it. A failing
        // resource therefore never makes the cursor flicker between the two.
        m_failed = false;
        m_retryDelayMs = kInitialRetryMs;
        m_retryTimer.invalidate();
        hideRealCursor();
    }

    bool XorCursorEffect::ensureAdaptiveResources()
    {
        if (m_adaptiveShader && m_unitQuad) {
            return true;
        }
        // encodingMode is a float uniform (not int) to avoid GLSL ES per-stage default
        // precision mismatches on int uniforms, which caused shader link failures.
        QByteArray vertex = QByteArray("#version 140\n") + kAdaptiveHelpers + kAdaptiveVertex;
        QByteArray fragment = QByteArray("#version 140\n") + kAdaptiveHelpers + kAdaptiveFragment;
        auto shader = ShaderManager::instance()->loadShaderFromCode(vertex, fragment);
        if (!shader) {
            return false;
        }

        auto quad = std::make_unique<GLVertexBuffer>(GLVertexBuffer::Static);
        const std::array<GLVertex2D, 6> vertices = {
            GLVertex2D{QVector2D(0, 0), QVector2D(0, 0)},
            GLVertex2D{QVector2D(1, 0), QVector2D(1, 0)},
            GLVertex2D{QVector2D(1, 1), QVector2D(1, 1)},
            GLVertex2D{QVector2D(0, 0), QVector2D(0, 0)},
            GLVertex2D{QVector2D(1, 1), QVector2D(1, 1)},
            GLVertex2D{QVector2D(0, 1), QVector2D(0, 1)},
        };
        quad->setVertices(vertices);

        m_adaptiveShader = std::move(shader);
        m_unitQuad = std::move(quad);
        m_adaptiveResources = true;
        return true;
    }

    void XorCursorEffect::releaseAdaptiveResources()
    {
        // Called while painting (GL context current) once the option has been turned off.
        m_backgroundFramebuffer.reset();
        m_backgroundTexture.reset();
        m_cursorFullTexture.reset();
        m_unitQuad.reset();
        m_adaptiveShader.reset();
        m_backgroundTextureSize = QSize();
        m_cursorFullDirty = true;
        m_whiteFor = nullptr;
        m_adaptiveResources = false;
    }

    bool XorCursorEffect::paintAdaptive(const RenderTarget &renderTarget, const RenderViewport &viewport,
                                        const QPointF &global, const QPoint &devicePos, const QSize &deviceSize,
                                        qreal scale, const QRectF &outputLogical)
    {
        // ---- Encoding support. Linear and gamma-like buffers are handled; anything else
        // ---- (PQ, HLG) uses the plain path rather than guessing.
        const auto &description = renderTarget.colorDescription();
        if (!description) {
            return false;
        }
        int mode;
        switch (description->transferFunction().type) {
        case TransferFunction::sRGB:
        case TransferFunction::gamma22:
        case TransferFunction::BT1886:
            mode = 0;
            break;
        case TransferFunction::linear:
            mode = 1;
            break;
        default:
            return false;
        }
        if (m_whiteFor != description.get() || m_encodingMode != mode) {
            // The same transform KWin applies to colours: sRGB white in this buffer's units.
            const QVector3D white = ColorDescription::sRGB->mapTo(QVector3D(1, 1, 1), *description, RenderingIntent::Perceptual);
            if (!(white.x() > 0.0f && white.y() > 0.0f && white.z() > 0.0f)) {
                return false;
            }
            m_whiteLevel = white;
            m_whiteFor = description.get();
            m_encodingMode = mode;
        }

        // ---- Geometry, in integer logical pixels. The copied area is the cursor plus its
        // ---- outline, shifted inwards at screen edges so its size never changes there.
        const int pad = m_outlineInside ? 1 : m_outlineWidth + 1;
        const QRect output = outputLogical.toAlignedRect();
        const QRect padded = QRectF(global, m_logicalSize).toAlignedRect().adjusted(-pad, -pad, pad, pad);
        const QRect visible = padded.intersected(output);
        if (visible.isEmpty()) {
            return true; // nothing of the cursor is on this output
        }
        const QSize copySize = padded.size().boundedTo(output.size());
        const QRect copy(QPoint(std::clamp(padded.x(), output.left(), output.right() + 1 - copySize.width()),
                                std::clamp(padded.y(), output.top(), output.bottom() + 1 - copySize.height())),
                         copySize);

        const Rect copyRect(copy);
        const Rect textureRect = viewport.mapToRenderTargetTexture(copyRect);
        const QSize textureSize = textureRect.size();
        if (textureSize.isEmpty()) {
            return false;
        }

        // ---- Prepare everything before touching any GL state.
        if (!ensureAdaptiveResources()) {
            m_adaptiveBroken = true;
            return false;
        }
        if (!m_cursorFullTexture || m_cursorFullDirty) {
            m_cursorFullTexture = GLTexture::upload(m_image.convertToFormat(QImage::Format_ARGB32_Premultiplied));
            if (!m_cursorFullTexture) {
                return false;
            }
            m_cursorFullTexture->setFilter(GL_LINEAR);
            m_cursorFullTexture->setWrapMode(GL_CLAMP_TO_EDGE);
            m_cursorFullDirty = false;
        }
        // Float buffers get a half-float copy so HDR values are neither clamped nor quantised.
        const bool floatTarget = !boundFramebufferIsFixedPoint();
        if (!m_backgroundTexture || m_backgroundTextureSize != textureSize || m_backgroundFloat != floatTarget) {
            m_backgroundFramebuffer.reset();
            m_backgroundTexture = GLTexture::allocate(floatTarget ? GL_RGBA16F : GL_RGBA8, textureSize);
            if (!m_backgroundTexture) {
                m_adaptiveBroken = true;
                return false;
            }
            m_backgroundTexture->setFilter(GL_LINEAR);
            m_backgroundTexture->setWrapMode(GL_CLAMP_TO_EDGE);
            m_backgroundFramebuffer = std::make_unique<GLFramebuffer>(m_backgroundTexture.get());
            if (!m_backgroundFramebuffer->valid()) {
                m_backgroundFramebuffer.reset();
                m_backgroundTexture.reset();
                m_adaptiveBroken = true;
                return false;
            }
            m_backgroundTextureSize = textureSize;
            m_backgroundFloat = floatTarget;
        }

        // One copy of just the cursor area: this is the whole per-frame cost of reading
        // the background.
        if (!m_backgroundFramebuffer->blitFromRenderTarget(renderTarget, viewport, copyRect, Rect(QPoint(0, 0), textureSize))) {
            return false;
        }

        // Everything needed is ready: if the real cursor was given back after an earlier
        // failure, hide it again now that our drawing replaces it.
        if (m_failed) {
            leaveFailedState();
        }

        BlendStateGuard guard;
        glEnable(GL_BLEND);
        glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
        glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE);

        ShaderManager::instance()->pushShader(m_adaptiveShader.get());
        GLShader *s = m_adaptiveShader.get();
        s->setUniform(GLShader::Mat4Uniform::ModelViewProjectionMatrix, viewport.projectionMatrix());
        s->setUniform("quadOrigin", QVector2D(visible.x() * scale, visible.y() * scale));
        s->setUniform("quadSize", QVector2D(visible.width() * scale, visible.height() * scale));
        s->setUniform("cursorOrigin", QVector2D(devicePos));
        s->setUniform("cursorSize", QVector2D(deviceSize.width(), deviceSize.height()));
        s->setUniform("cursorTexelSize", QVector2D(1.0f / deviceSize.width(), 1.0f / deviceSize.height()));
        s->setUniform("backgroundOrigin", QVector2D(copy.x() * scale, copy.y() * scale));
        s->setUniform("backgroundSize", QVector2D(copy.width() * scale, copy.height() * scale));
        s->setUniform("cursorTextureMatrix", m_cursorFullTexture->matrix(NormalizedCoordinates));
        s->setUniform("backgroundTextureMatrix", m_backgroundTexture->matrix(NormalizedCoordinates));
        s->setUniform("cursorSampler", 0);
        s->setUniform("backgroundSampler", 1);
        s->setUniform("alphaThreshold", float(m_invertThreshold - 0.5) / 255.0f);
        s->setUniform("outlineInside", m_outlineInside ? 1.0f : 0.0f);
        s->setUniform("outlineRadius", float(std::max<qreal>(1.0, std::round(m_outlineWidth * scale))));
        s->setUniform("whiteLevel", m_whiteLevel);
        s->setUniform("encodingMode", float(m_encodingMode));

        glActiveTexture(GL_TEXTURE0);
        m_cursorFullTexture->bind();
        glActiveTexture(GL_TEXTURE1);
        m_backgroundTexture->bind();

        m_unitQuad->render(GL_TRIANGLES);

        m_backgroundTexture->unbind();
        glActiveTexture(GL_TEXTURE0);
        m_cursorFullTexture->unbind();

        ShaderManager::instance()->popShader();
        return true;
    }

    void XorCursorEffect::ensureRestTexture()
    {
        if (!m_restDirty) {
            return;
        }
        m_restTexture.reset();
        if (m_drawTranslucent && !m_mask.rest().isNull()) {
            m_restTexture = GLTexture::upload(m_mask.rest());
            if (!m_restTexture) {
                // Leave m_restDirty set so the upload is attempted again on the next
                // paint (or fail-closed retry) instead of being given up for good.
                return;
            }
            m_restTexture->setFilter(GL_LINEAR);
            m_restTexture->setWrapMode(GL_CLAMP_TO_EDGE);
        }
        m_restDirty = false;
    }

    XorCursorEffect::PaintResult XorCursorEffect::paintCursor(const RenderTarget &renderTarget, const RenderViewport &viewport, const Region &deviceRegion)
    {
        if (!m_hasCursor || !isActive()) {
            return PaintResult::Skipped;
        }
        if (m_failed && !retryDue()) {
            return PaintResult::Skipped;
        }

        // Everything below is per output: its scale, colour description and
        // framebuffer format can all differ from the other outputs'.
        const qreal scale = viewport.scale();
        const auto renderRect = viewport.renderRect();

        // RenderViewport::projectionMatrix() works in global logical coordinates times
        // the scale (KWin's own shake-cursor effect translates the same way), so the
        // output's origin must NOT be subtracted. Snap to the device pixel grid so the
        // mask and the image stay crisp and the damage rect stays exact at fractional
        // scales.
        const QPointF global = effects->cursorPos() - m_hotSpot;
        const QPoint devicePos(qRound(global.x() * scale), qRound(global.y() * scale));
        const QSize deviceSize(qRound(m_logicalSize.width() * scale),
                               qRound(m_logicalSize.height() * scale));
        if (deviceSize.isEmpty()) {
            return PaintResult::Skipped;
        }

        // Nothing to draw when the cursor isn't on (or overlapping) this output.
        const QRectF outputLogical(renderRect.topLeft(), QSizeF(renderRect.width(), renderRect.height()));
        if (!QRectF(global, m_logicalSize).intersects(outputLogical)) {
            return PaintResult::Skipped;
        }

        // The cursor is drawn by modifying what is already in the buffer, which is not
        // idempotent. Only pixels that were recomposed in this paint are clean; if the
        // cursor's area wasn't repainted at all, the previous frame's result is still
        // correct there and inverting again would undo it. prePaintScreen() normally
        // puts the cursor into every frame's paint region, so this is a safety net that
        // also holds if another effect narrows the region. deviceRegion is in device
        // coordinates, so map the cursor rect with the viewport's own conversion.
        const int guardPad = cursorMargin() - 1; // 0 unless the adaptive outline is on
        const Rect cursorDeviceRect = viewport.mapToDeviceCoordinatesAligned(
            Rect(QRectF(global, m_logicalSize).toAlignedRect().adjusted(-guardPad, -guardPad, guardPad, guardPad)));
        if (!deviceRegion.intersects(cursorDeviceRect)) {
            return PaintResult::Skipped;
        }

        // The adaptive outline is an opt-in extra: when it is off, the only cost is this
        // check. When it can't be used (unsupported encoding, a failed resource), the plain
        // path below draws the cursor exactly as without the option.
        if (!m_adaptiveOutline) {
            if (m_adaptiveResources) {
                releaseAdaptiveResources();
            }
        } else if (!m_adaptiveBroken && m_mask.hasInvertedPixels()
                   && paintAdaptive(renderTarget, viewport, global, devicePos, deviceSize, scale, outputLogical)) {
            return PaintResult::Drawn;
        }

        // --- Prepare everything first, before any GL state changes, so that a failure
        // --- leaves nothing to undo and the real cursor can be given back cleanly.
        ensureRestTexture();
        const bool invert = m_mask.hasInvertedPixels();
        const bool drawRest = m_restTexture != nullptr;
        if (!invert && !m_mask.hasRestPixels()) {
            return PaintResult::Skipped; // fully transparent image: nothing to show at all
        }
        if (!invert && !drawRest) {
            return PaintResult::Failed; // there is a cursor to show but nothing we can draw
        }
        GLVertexBuffer *buffer = invert ? maskBuffer(deviceSize) : nullptr;
        if (invert && !buffer) {
            return PaintResult::Failed;
        }

        // Float buffers keep negative blend results, fixed-point ones clamp by themselves.
        const bool needsClamp = invert && !boundFramebufferIsFixedPoint();

        // One shader and one set of colourspace uniforms for all passes.
        auto s = ShaderManager::instance()->pushShader(ShaderTrait::MapTexture
        | ShaderTrait::TransformColorspace);
        if (!s) {
            return PaintResult::Failed;
        }

        // Everything needed is ready: if the real cursor was given back after an
        // earlier failure, hide it again now that our drawing replaces it.
        if (m_failed) {
            leaveFailedState();
        }

        BlendStateGuard guard;
        glEnable(GL_BLEND);

        // A pure white texel is mapped to reference white in this render target's colour
        // description, which gives us W in the buffer's own units on SDR and HDR alike,
        // without assuming any particular encoding.
        s->setColorspaceUniforms(ColorDescription::sRGB,
                                 renderTarget.colorDescription(),
                                 RenderingIntent::Perceptual);
        QMatrix4x4 mvp = viewport.projectionMatrix();
        mvp.translate(devicePos.x(), devicePos.y());
        s->setUniform(GLShader::Mat4Uniform::ModelViewProjectionMatrix, mvp);

        const QSizeF size(deviceSize);

        if (invert) {
            // The whole mask is one draw call per pass. (GLTexture::render(Region, size)
            // is no help here: it only clips to the region when hardware clipping is on,
            // by issuing one scissored draw per rect.)
            auto drawMask = [buffer](GLTexture *texture) {
                texture->bind();
                buffer->render(GL_TRIANGLES);
                texture->unbind();
            };

            // Pass 1: result = W - D inside the mask. Destination alpha is untouched.
            glBlendEquationSeparate(GL_FUNC_SUBTRACT, GL_FUNC_ADD);
            glBlendFuncSeparate(GL_ONE, GL_ONE, GL_ZERO, GL_ONE);
            drawMask(m_whiteTexture.get());

            // Pass 2 (float buffers only): pixels brighter than W went negative. MAX with
            // black clamps them to 0. MIN/MAX ignore the blend factors.
            if (needsClamp) {
                glBlendEquationSeparate(GL_MAX, GL_FUNC_ADD);
                glBlendFuncSeparate(GL_ONE, GL_ONE, GL_ZERO, GL_ONE);
                drawMask(m_blackTexture.get());
            }
        }

        // Pass 3: the remaining, partly transparent pixels, drawn the way the theme made
        // them. Their texture has the inverted pixels cleared, so the passes never overlap.
        if (drawRest) {
            glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
            glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE);
            m_restTexture->render(size);
        }

        ShaderManager::instance()->popShader();
        return PaintResult::Drawn;
    }

} // namespace KWin

#include "moc_xorcursor.cpp"

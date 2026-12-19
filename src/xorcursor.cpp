// SPDX-License-Identifier: GPL-2.0-or-later
#include "xorcursor.h"

#include <core/colorspace.h>
#include <cursor.h>
#include <cursorsource.h>
#include <core/output.h>
#include <core/rendertarget.h>
#include <core/renderviewport.h>
#include <effect/effecthandler.h>
#include <opengl/glshader.h>
#include <opengl/gltexture.h>
#include <opengl/glutils.h>
#include <opengl/glvertexbuffer.h>

#include <KConfigGroup>
#include <KSharedConfig>
#include "xorcursorsettings.h"

#include <QDebug>
#include <QTextStream>
#include <QStandardPaths>
#include <QFile>
#include <QDateTime>
#include <QMatrix4x4>

#include <algorithm>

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

        // Diagnostics go to the journal AND to a file in the runtime directory (tmpfs,
        // removed at logout, nothing is left in the home directory). The file survives
        // setups where `journalctl --user` doesn't show the compositor's output.
        void traceLog(const QString &message)
        {
            qWarning().noquote() << message;
            const QString dir = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
            if (dir.isEmpty()) {
                return;
            }
            QFile file(dir + QStringLiteral("/xorcursor-trace.log"));
            if (file.open(QIODevice::Append | QIODevice::Text)) {
                QTextStream(&file) << QDateTime::currentDateTime().toString(Qt::ISODateWithMs)
                                   << ' ' << message << '\n';
            }
        }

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
        const KConfigGroup traceGroup(effects->config(), QStringLiteral("Effect-xorcursor"));
        m_trace = traceGroup.readEntry("Trace", false);
        // Written even when tracing is off, so it shows that this build is the one that
        // is loaded and what the config file actually said.
        traceLog(QStringLiteral("xorcursor: diagnostics build loaded; config=%1 Trace=%2 keyExists=%3")
                     .arg(effects->config()->name())
                     .arg(m_trace)
                     .arg(traceGroup.hasKey("Trace")));

        const int threshold = std::clamp(settings->invertThreshold(), 1, 255);
        const bool translucent = settings->drawTranslucentParts();

        m_invertThreshold = threshold;
        m_drawTranslucent = translucent;
        m_invertClientCursors = settings->invertClientCursors();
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
        if (m_trace) {
            traceCursor("refresh");
        }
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
        return true;
    }

    QRect XorCursorEffect::damageRect() const
    {
        if (!m_hasCursor) {
            return QRect();
        }
        const QRectF rect(effects->cursorPos() - m_hotSpot, m_logicalSize);
        // Rounded outward, plus a margin for sub-pixel rounding at fractional scales.
        return rect.toAlignedRect().adjusted(-1, -1, 1, 1);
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
            const PaintResult result = paintCursor(renderTarget, viewport, deviceRegion);
            if (m_trace) {
                tracePaint(result);
            }
            if (result == PaintResult::Failed) {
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

    void XorCursorEffect::traceCursor(const char *event)
    {
        const Cursor *currentCursor = Cursors::self() ? Cursors::self()->currentCursor() : nullptr;
        const CursorSource *source = currentCursor ? currentCursor->source() : nullptr;

        QString kind = QStringLiteral("none");
        QString detail;
        if (source) {
            if (const auto *shape = qobject_cast<const ShapeCursorSource *>(source)) {
                kind = QStringLiteral("shape");
                detail = QString::fromUtf8(shape->shape());
            } else if (const auto *surface = qobject_cast<const SurfaceCursorSource *>(source)) {
                kind = QStringLiteral("surface");
                detail = surface->surface() ? QStringLiteral("has-surface") : QStringLiteral("null-surface");
            } else {
                kind = QStringLiteral("other");
            }
        }

        const PlatformCursorImage cursor = effects->cursorImage();
        const QImage image = cursor.image();

        QString state;
        QDebug(&state).noquote().nospace()
            << "source=" << kind << "(" << detail << ")"
            << " blank=" << (source ? source->isBlank() : true)
            << " sourceSize=" << (source ? source->size() : QSizeF())
            << " sourceHotspot=" << (source ? source->hotspot() : QPointF())
            << " imageNull=" << image.isNull()
            << " image=" << image.size()
            << " dpr=" << image.devicePixelRatio()
            << " hotspot=" << cursor.hotSpot()
            << " cursorHiddenCounter>0=" << effects->isCursorHidden()
            << " invertClientCursors=" << m_invertClientCursors
            << " passThrough=" << m_passThrough;

        // Only log when something changed, never once per frame.
        if (state != m_traceLastState) {
            m_traceLastState = state;
            QString line;
            QDebug(&line).noquote().nospace() << "xorcursor trace [" << event << "] " << state
                                              << " pos=" << effects->cursorPos();
            traceLog(line);
        }
    }

    void XorCursorEffect::tracePaint(PaintResult result)
    {
        if (int(result) == m_traceLastResult) {
            return;
        }
        m_traceLastResult = int(result);
        const char *name = result == PaintResult::Drawn ? "Drawn" : (result == PaintResult::Failed ? "Failed" : "Skipped");
        QString line;
        QDebug(&line).noquote().nospace() << "xorcursor trace [paint] " << name
                                          << " hasCursor=" << m_hasCursor
                                          << " invertRects=" << m_mask.rects().size()
                                          << " hasRestPixels=" << m_mask.hasRestPixels()
                                          << " failedState=" << m_failed;
        traceLog(line);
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
        const Rect cursorDeviceRect = viewport.mapToDeviceCoordinatesAligned(
            Rect(QRectF(global, m_logicalSize).toAlignedRect()));
        if (!deviceRegion.intersects(cursorDeviceRect)) {
            return PaintResult::Skipped;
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

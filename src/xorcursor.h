// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "cursormask.h"

#include <effect/effect.h>
#include <effect/effectwindow.h>

#include <QHash>
#include <QImage>
#include <QList>
#include <QPointF>
#include <QRect>
#include <QSize>
#include <QSizeF>
#include <QVector3D>

#include <QPointer>

#include <QElapsedTimer>
#include <array>
#include <memory>
#include <unordered_map>

namespace KWin
{

    class ColorDescription;
    class GLFramebuffer;
    class GLShader;
    class GLTexture;
    class GLVertexBuffer;

    /**
     * Draws the mouse cursor so that its fully opaque pixels invert whatever is
     * underneath, on SDR and HDR outputs, on any number of outputs.
     */
    class XorCursorEffect : public Effect
    {
        Q_OBJECT

    public:
        XorCursorEffect();
        ~XorCursorEffect() override;

        static bool supported();

        bool isActive() const override;
        int requestedEffectChainPosition() const override;
        void reconfigure(ReconfigureFlags flags) override;
        bool blocksDirectScanout() const override;

        void prePaintScreen(ScreenPrePaintData &data) override;
        [[nodiscard]] bool paintScreen(const RenderTarget &renderTarget, const RenderViewport &viewport,
                                       int mask, const Region &deviceRegion, LogicalOutput *screen) override;

    private Q_SLOTS:
        void slotCursorShapeChanged();
        void slotWindowActivated(KWin::EffectWindow *window);

    private:
        bool refreshCursorImage();
        QRect damageRect() const;
        // Logical pixels around the cursor that are recomposed with it every frame.
        int cursorMargin() const;
        void scheduleRepaint(bool force);
        void hideRealCursor();
        void showRealCursor();
        void refreshCursorHidingEffects();
        bool anotherEffectHidesCursor();
        GLVertexBuffer *maskBuffer(const QSize &deviceSize);
        void ensureRestTexture();
        // Skipped: nothing to do for this output/frame. Drawn: the cursor was drawn.
        // Failed: there is a cursor to show but we could not draw it, so the real
        // cursor must be given back (see enterFailedState()).
        enum class PaintResult {
            Skipped,
            Drawn,
            Failed,
        };
        PaintResult paintCursor(const RenderTarget &renderTarget, const RenderViewport &viewport, const Region &deviceRegion);
        // Adaptive outline (opt-in): everything below only exists while the option is on.
        bool paintAdaptive(const RenderTarget &renderTarget, const RenderViewport &viewport,
                           const QPointF &global, const QPoint &devicePos, const QSize &deviceSize,
                           qreal scale, const QRectF &outputLogical);
        bool ensureAdaptiveResources();
        void releaseAdaptiveResources();
        void updateFullscreenState();
        bool retryDue() const;
        void enterFailedState();
        void leaveFailedState();

        // --- configuration (kwinrc, group "Effect-xorcursor") ---
        int m_invertThreshold = 255;
        bool m_drawTranslucent = true;
        bool m_invertClientCursors = false;
        bool m_adaptiveOutline = false;
        int m_outlineWidth = 1; // logical pixels
        bool m_nativeInFullscreen = false; // real cursor while a fullscreen window has focus
        bool m_outlineInside = false; // outline grows inwards from the cursor's edge

        // True while the cursor is left to KWin (a client cursor with InvertClientCursors
        // off, or a focused fullscreen window with NativeCursorInFullscreen on): the real
        // cursor is shown and we draw nothing.
        bool m_passThrough = false;
        QPointer<EffectWindow> m_activeWindow;
        bool m_fullscreenFocused = false;

        // --- cursor image state, refreshed only when the image changes ---
        bool m_hasCursor = false;
        QImage m_image;
        qint64 m_imageKey = 0;
        QPointF m_hotSpot;
        QSizeF m_logicalSize;
        XorCursorDetail::CursorMask m_mask;
        // The inverted pixels as one triangle list per device size (one entry per output
        // scale), so the whole mask is a single draw call. Created while painting, with
        // the GL context current; m_buffersDirty defers clearing to the next paint.
        std::unordered_map<quint32, std::unique_ptr<GLVertexBuffer>> m_buffers;
        bool m_buffersDirty = false;
        bool m_restDirty = true;

        // --- GL resources (created and destroyed with the GL context current) ---
        std::unique_ptr<GLTexture> m_whiteTexture;
        std::unique_ptr<GLTexture> m_blackTexture;
        std::unique_ptr<GLTexture> m_restTexture;

        // --- coordination with the built-in cursor effects ---
        // shakecursor and hidecursor hide the real cursor and draw their own, so we step
        // aside while either is active. They may be loaded after us, so a missing one is
        // looked up again from time to time. QPointer nulls itself when an effect is
        // unloaded.
        std::array<QPointer<Effect>, 2> m_cursorEffects;
        int m_lookupTicks = 0;

        // --- adaptive outline resources (all empty while the option is off) ---
        std::unique_ptr<GLShader> m_adaptiveShader;
        std::unique_ptr<GLVertexBuffer> m_unitQuad;
        std::unique_ptr<GLTexture> m_cursorFullTexture;
        std::unique_ptr<GLTexture> m_backgroundTexture;
        std::unique_ptr<GLFramebuffer> m_backgroundFramebuffer;
        QSize m_backgroundTextureSize;
        bool m_backgroundFloat = false;
        bool m_cursorFullDirty = true;
        bool m_adaptiveResources = false; // something above has been created
        bool m_adaptiveBroken = false;    // shader or allocation failed: stay on the plain path
        // White level in the render target's encoding, cached per colour description
        const ColorDescription *m_whiteFor = nullptr;
        QVector3D m_whiteLevel;
        int m_encodingMode = 0; // 0: gamma-like encoding, 1: linear

        // --- fail-closed state ---
        // When we cannot draw the cursor we give the real one back instead of leaving
        // the pointer invisible. Drawing is retried with exponential backoff, and only
        // checked from frames that happen anyway, so an idle screen is never woken.
        bool m_failed = false;
        QElapsedTimer m_retryTimer;
        int m_retryDelayMs = 1000;

        // --- bookkeeping ---
        bool m_cursorHidden = false;
        // Where the cursor was when we last scheduled a repaint (logical coordinates)
        QRect m_lastRect;
    };

} // namespace KWin

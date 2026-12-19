// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "cursormask.h"

#include <effect/effect.h>

#include <QHash>
#include <QImage>
#include <QString>
#include <QList>
#include <QPointF>
#include <QRect>
#include <QSizeF>

#include <QPointer>

#include <QElapsedTimer>
#include <array>
#include <memory>
#include <unordered_map>

namespace KWin
{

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

    private:
        bool refreshCursorImage();
        QRect damageRect() const;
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
        // Opt-in diagnostics ([Effect-xorcursor] Trace=true in kwinrc): logs what KWin
        // reports about the cursor, and what we decide, only when something changes.
        void traceCursor(const char *event);
        void tracePaint(PaintResult result);
        PaintResult paintCursor(const RenderTarget &renderTarget, const RenderViewport &viewport, const Region &deviceRegion);
        bool retryDue() const;
        void enterFailedState();
        void leaveFailedState();

        // --- configuration (kwinrc, group "Effect-xorcursor") ---
        int m_invertThreshold = 255;
        bool m_drawTranslucent = true;
        bool m_invertClientCursors = true;

        // True while a client-provided cursor is left to KWin (InvertClientCursors off):
        // the real cursor is shown and we draw nothing.
        bool m_passThrough = false;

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

        // --- fail-closed state ---
        // When we cannot draw the cursor we give the real one back instead of leaving
        // the pointer invisible. Drawing is retried with exponential backoff, and only
        // checked from frames that happen anyway, so an idle screen is never woken.
        bool m_failed = false;
        QElapsedTimer m_retryTimer;
        int m_retryDelayMs = 1000;

        // --- diagnostics ---
        bool m_trace = false;
        QString m_traceLastState;
        int m_traceLastResult = -1;

        // --- bookkeeping ---
        bool m_cursorHidden = false;
        // Where the cursor was when we last scheduled a repaint (logical coordinates)
        QRect m_lastRect;
    };

} // namespace KWin

// SPDX-License-Identifier: GPL-2.0-or-later
#include "cursormask.h"

#include <QRandomGenerator>
#include <QTest>

using XorCursorDetail::CursorMask;

namespace
{
// Alpha values chosen to sit on both sides of the thresholds used below.
QImage randomCursor(const QSize &size, quint32 seed)
{
    QRandomGenerator random(seed);
    const int alphas[] = {0, 0, 40, 128, 200, 254, 255, 255, 255};
    QImage image(size, QImage::Format_ARGB32);
    for (int y = 0; y < size.height(); ++y) {
        for (int x = 0; x < size.width(); ++x) {
            image.setPixel(x, y, qRgba(10, 20, 30, alphas[random.bounded(9)]));
        }
    }
    return image;
}

// How many rects cover each pixel.
QList<int> coverage(const QList<QRect> &rects, const QSize &size)
{
    QList<int> counts(size.width() * size.height(), 0);
    for (const QRect &r : rects) {
        for (int y = r.top(); y < r.top() + r.height(); ++y) {
            for (int x = r.left(); x < r.left() + r.width(); ++x) {
                ++counts[y * size.width() + x];
            }
        }
    }
    return counts;
}
}

class CursorMaskTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void nullImage()
    {
        const CursorMask mask = CursorMask::build(QImage(), 255, true);
        QVERIFY(!mask.hasInvertedPixels());
        QVERIFY(!mask.hasRestPixels());
        QVERIFY(mask.scaled(QSize(10, 10)).isEmpty());
    }

    void solidSquareBecomesOneRect()
    {
        QImage image(16, 16, QImage::Format_ARGB32);
        image.fill(Qt::transparent);
        for (int y = 2; y < 10; ++y) {
            for (int x = 3; x < 12; ++x) {
                image.setPixel(x, y, qRgba(255, 255, 255, 255));
            }
        }
        const CursorMask mask = CursorMask::build(image, 255, true);
        QCOMPARE(mask.rects(), QList<QRect>{QRect(3, 2, 9, 8)});
        QVERIFY(!mask.hasRestPixels());
        QVERIFY(mask.rest().isNull());
    }

    void rectsMatchThresholdExactly_data()
    {
        QTest::addColumn<int>("threshold");
        for (int threshold : {0, 1, 128, 254, 255, 999}) {
            QTest::addRow("threshold %d", threshold) << threshold;
        }
    }

    void rectsMatchThresholdExactly()
    {
        QFETCH(int, threshold);
        const int effective = qBound(1, threshold, 255);
        for (quint32 seed = 1; seed <= 20; ++seed) {
            const QImage image = randomCursor(QSize(23, 17), seed);
            const CursorMask mask = CursorMask::build(image, threshold, true);
            const QList<int> counts = coverage(mask.rects(), image.size());
            bool anyRest = false;
            for (int y = 0; y < image.height(); ++y) {
                for (int x = 0; x < image.width(); ++x) {
                    const int alpha = qAlpha(image.pixel(x, y));
                    const bool inverted = alpha >= effective;
                    // Exactly once: overlapping rects would invert twice.
                    QCOMPARE(counts[y * image.width() + x], inverted ? 1 : 0);
                    anyRest = anyRest || (!inverted && alpha > 0);
                    if (!mask.rest().isNull()) {
                        QCOMPARE(qAlpha(mask.rest().pixel(x, y)), inverted ? 0 : alpha);
                    }
                }
            }
            QCOMPARE(mask.hasRestPixels(), anyRest);
            QCOMPARE(mask.rest().isNull(), !anyRest);
        }
    }

    void restIsOnlyKeptOnRequest()
    {
        const QImage image = randomCursor(QSize(8, 8), 3);
        const CursorMask mask = CursorMask::build(image, 255, false);
        QVERIFY(mask.hasRestPixels());
        QVERIFY(mask.rest().isNull());
    }

    void restKeepsDevicePixelRatio()
    {
        QImage image = randomCursor(QSize(8, 8), 4);
        image.setDevicePixelRatio(2.0);
        QCOMPARE(CursorMask::build(image, 255, true).rest().devicePixelRatio(), 2.0);
    }

    void scaledRectsNeverOverlap_data()
    {
        QTest::addColumn<QSize>("target");
        QTest::newRow("same") << QSize(23, 17);
        QTest::newRow("double") << QSize(46, 34);
        QTest::newRow("1.5x") << QSize(35, 26);
        QTest::newRow("shrunk") << QSize(11, 9);
    }

    void scaledRectsNeverOverlap()
    {
        QFETCH(QSize, target);
        const QImage image = randomCursor(QSize(23, 17), 7);
        const CursorMask mask = CursorMask::build(image, 255, true);
        const QList<QRect> scaled = mask.scaled(target);
        QVERIFY(!scaled.isEmpty());
        for (const QRect &r : scaled) {
            QVERIFY(QRect(QPoint(0, 0), target).contains(r));
        }
        for (int count : coverage(scaled, target)) {
            QVERIFY(count <= 1);
        }
    }

    void doublingIsExact()
    {
        const QImage image = randomCursor(QSize(12, 12), 9);
        const CursorMask mask = CursorMask::build(image, 255, true);
        const QList<int> small = coverage(mask.rects(), QSize(12, 12));
        const QList<int> big = coverage(mask.scaled(QSize(24, 24)), QSize(24, 24));
        for (int y = 0; y < 24; ++y) {
            for (int x = 0; x < 24; ++x) {
                QCOMPARE(big[y * 24 + x], small[(y / 2) * 12 + x / 2]);
            }
        }
    }
};

QTEST_GUILESS_MAIN(CursorMaskTest)
#include "tst_cursormask.moc"

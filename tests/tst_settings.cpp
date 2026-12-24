// SPDX-License-Identifier: GPL-2.0-or-later
//
// Keeps xorcursor.kcfg and the settings page in step, and checks that the outline
// options can only be changed while the outline itself is enabled.
#include "ui_xorcursor_config.h"

#include <QFile>
#include <QMap>
#include <QTest>
#include <QXmlStreamReader>

namespace
{
// name -> default, as written in the kcfg
QMap<QString, QString> kcfgEntries()
{
    QFile file(QStringLiteral(XORCURSOR_SOURCE_DIR "/xorcursor.kcfg"));
    QMap<QString, QString> entries;
    if (!file.open(QIODevice::ReadOnly)) {
        return entries;
    }
    QXmlStreamReader xml(&file);
    QString current;
    while (!xml.atEnd()) {
        if (xml.readNext() != QXmlStreamReader::StartElement) {
            continue;
        }
        if (xml.name() == QLatin1String("entry")) {
            current = xml.attributes().value(QLatin1String("name")).toString();
            entries.insert(current, QString());
        } else if (xml.name() == QLatin1String("default")) {
            entries[current] = xml.readElementText().trimmed();
        }
    }
    return entries;
}
}

class SettingsTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void everyEntryHasAWidgetWithTheSameDefault()
    {
        QWidget page;
        Ui::XorCursorEffectConfig ui;
        ui.setupUi(&page);
        const auto entries = kcfgEntries();
        QVERIFY(!entries.isEmpty());

        for (auto it = entries.begin(); it != entries.end(); ++it) {
            QWidget *widget = page.findChild<QWidget *>(QLatin1String("kcfg_") + it.key());
            QVERIFY2(widget, qPrintable(QLatin1String("no widget for ") + it.key()));
            if (auto *spin = qobject_cast<QSpinBox *>(widget)) {
                QCOMPARE(spin->value(), it.value().toInt());
            } else if (auto *check = qobject_cast<QCheckBox *>(widget)) {
                QCOMPARE(check->isChecked(), it.value() == QLatin1String("true"));
            } else if (auto *group = qobject_cast<QGroupBox *>(widget)) {
                QCOMPARE(group->isChecked(), it.value() == QLatin1String("true"));
            } else {
                QFAIL("unexpected widget type");
            }
        }
        for (QWidget *widget : page.findChildren<QWidget *>()) {
            if (widget->objectName().startsWith(QLatin1String("kcfg_"))) {
                QVERIFY2(entries.contains(widget->objectName().mid(5)), qPrintable(widget->objectName()));
            }
        }
    }

    void optInFeaturesAreOffByDefault()
    {
        const auto entries = kcfgEntries();
        for (const char *name : {"AdaptiveOutline", "OutlineInside", "NativeCursorInFullscreen", "InvertClientCursors"}) {
            QCOMPARE(entries.value(QLatin1String(name)), QStringLiteral("false"));
        }
    }

    void outlineOptionsDependOnOutline()
    {
        QWidget page;
        Ui::XorCursorEffectConfig ui;
        ui.setupUi(&page);
        const QList<QWidget *> dependents{ui.outlineWidthLabel, ui.kcfg_OutlineWidth,
                                          ui.kcfg_OutlineInside};
        for (bool enabled : {false, true, false}) {
            ui.kcfg_AdaptiveOutline->setChecked(enabled);
            for (QWidget *widget : dependents) {
                QCOMPARE(widget->isEnabled(), enabled);
                QVERIFY(ui.kcfg_AdaptiveOutline->isAncestorOf(widget));
            }
            QVERIFY(ui.kcfg_NativeCursorInFullscreen->isEnabled());
        }
    }
};

QTEST_MAIN(SettingsTest)
#include "tst_settings.moc"

// SPDX-License-Identifier: GPL-2.0-or-later
//
// A shader that fails to build makes the outline silently fall back to plain
// inversion, so catch that at build time with the reference GLSL compiler.
#include "adaptiveshaders.h"

#include <QFile>
#include <QProcess>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTest>

class ShaderValidationTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void shadersCompileAndLink()
    {
        const QString validator = QStandardPaths::findExecutable(QStringLiteral("glslangValidator"));
        if (validator.isEmpty()) {
            QSKIP("glslangValidator is not installed");
        }
        QTemporaryDir dir;
        const QString vertex = dir.filePath(QStringLiteral("outline.vert"));
        const QString fragment = dir.filePath(QStringLiteral("outline.frag"));
        QVERIFY(write(vertex, XorCursorDetail::adaptiveVertexSource()));
        QVERIFY(write(fragment, XorCursorDetail::adaptiveFragmentSource()));

        QProcess process;
        process.start(validator, {QStringLiteral("-l"), vertex, fragment});
        QVERIFY(process.waitForFinished());
        QVERIFY2(process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0,
                 process.readAllStandardOutput().constData());
    }

private:
    static bool write(const QString &path, const QByteArray &data)
    {
        QFile file(path);
        return file.open(QIODevice::WriteOnly) && file.write(data) == data.size();
    }
};

QTEST_GUILESS_MAIN(ShaderValidationTest)
#include "tst_shadervalidation.moc"

// SPDX-License-Identifier: GPL-2.0-or-later
//
// Renders the real outline shaders with a square test cursor and checks pixels.
// This covers the shader logic only, not how the effect feeds it from KWin.
// Needs an OpenGL context; skipped where none can be created.
#include "adaptiveshaders.h"

#include <QGuiApplication>
#include <QMatrix4x4>
#include <QOffscreenSurface>
#include <QOpenGLContext>
#include <QOpenGLExtraFunctions>
#include <QOpenGLShaderProgram>
#include <QTest>
#include <QVector2D>
#include <QVector3D>

#include <cmath>
#include <memory>
#include <vector>

namespace
{
// 64x64 target; the cursor image is 32x32 at (16,16), opaque in its middle 16x16,
// so the opaque square covers device pixels 24..39.
constexpr int Size = 64;

struct Options {
    float background = 0.2f;
    float white = 1.0f;
    bool linear = false;
    bool inside = false;
};

float oetf(float x)
{
    return x <= 0.0031308f ? 12.92f * x : 1.055f * std::pow(x, 1.0f / 2.4f) - 0.055f;
}

float eotf(float x)
{
    return x <= 0.04045f ? x / 12.92f : std::pow((x + 0.055f) / 1.055f, 2.4f);
}

bool near(float a, float b)
{
    return std::abs(a - b) < 0.01f;
}
}

class ShaderRenderTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase()
    {
        m_surface.create();
        if (!m_context.create() || !m_context.makeCurrent(&m_surface)) {
            QSKIP("no OpenGL context available");
        }
        if (m_context.isOpenGLES() || m_context.format().version() < qMakePair(3, 1)) {
            QSKIP("needs desktop OpenGL 3.1");
        }
        gl = m_context.extraFunctions();

        m_program = std::make_unique<QOpenGLShaderProgram>();
        QVERIFY(m_program->addShaderFromSourceCode(QOpenGLShader::Vertex, XorCursorDetail::adaptiveVertexSource()));
        QVERIFY(m_program->addShaderFromSourceCode(QOpenGLShader::Fragment, XorCursorDetail::adaptiveFragmentSource()));
        m_program->bindAttributeLocation("position", 0);
        m_program->bindAttributeLocation("texcoord", 1);
        QVERIFY2(m_program->link(), qPrintable(m_program->log()));

        GLuint vao = 0;
        gl->glGenVertexArrays(1, &vao);
        gl->glBindVertexArray(vao);
        static const float quad[] = {0, 0, 1, 0, 1, 1, 0, 0, 1, 1, 0, 1};
        GLuint vbo = 0;
        gl->glGenBuffers(1, &vbo);
        gl->glBindBuffer(GL_ARRAY_BUFFER, vbo);
        gl->glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
        for (GLuint attribute : {0u, 1u}) {
            gl->glEnableVertexAttribArray(attribute);
            gl->glVertexAttribPointer(attribute, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
        }

        std::vector<float> cursor(32 * 32 * 4, 0.0f);
        for (int y = 8; y < 24; ++y) {
            for (int x = 8; x < 24; ++x) {
                for (int c = 0; c < 4; ++c) {
                    cursor[(y * 32 + x) * 4 + c] = 1.0f;
                }
            }
        }
        m_cursorTexture = texture(32, cursor);

        m_targetTexture = texture(Size, std::vector<float>(Size * Size * 4, 0.0f));
        GLuint framebuffer = 0;
        gl->glGenFramebuffers(1, &framebuffer);
        gl->glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
        gl->glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_targetTexture, 0);
        QCOMPARE(gl->glCheckFramebufferStatus(GL_FRAMEBUFFER), GLenum(GL_FRAMEBUFFER_COMPLETE));
    }

    void invertsInsideTheCursor()
    {
        render({.background = 0.2f});
        QVERIFY(near(red(32, 32), 0.8f));
    }

    void outlineSurroundsTheCursor()
    {
        render({.background = 0.2f});
        QVERIFY(near(red(23, 32), 1.0f)); // white on dark
        QVERIFY(near(red(22, 32), 1.0f));
        QVERIFY(untouched(20, 32));
        render({.background = 0.8f});
        QVERIFY(near(red(23, 32), 0.0f)); // black on light
    }

    void inwardOutlineStaysInsideTheCursor()
    {
        render({.background = 0.2f, .inside = true});
        QVERIFY(untouched(23, 32));
        QVERIFY(near(red(24, 32), 1.0f));
        QVERIFY(near(red(25, 32), 1.0f));
        QVERIFY(near(red(32, 32), 0.8f));
    }

    void linearBuffersInvertPerceptually()
    {
        // HDR-like: linear light with a white level above 1.
        const float white = 2.0f;
        render({.background = 0.1f, .white = white, .linear = true});
        QVERIFY(near(red(32, 32), eotf(1.0f - oetf(0.1f / white)) * white));
        QVERIFY(near(red(23, 32), white));
        // 0.3 of white in linear light looks lighter than half: black outline.
        render({.background = 0.3f * white, .white = white, .linear = true});
        QVERIFY(near(red(23, 32), 0.0f));
    }

private:
    GLuint texture(int size, const std::vector<float> &data)
    {
        GLuint id = 0;
        gl->glGenTextures(1, &id);
        gl->glBindTexture(GL_TEXTURE_2D, id);
        gl->glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, size, size, 0, GL_RGBA, GL_FLOAT, data.data());
        gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        return id;
    }

    void render(const Options &options)
    {
        std::vector<float> background(Size * Size * 4, options.background);
        const GLuint backgroundTexture = texture(Size, background);

        gl->glViewport(0, 0, Size, Size);
        gl->glClearColor(0.25f, 0.0f, 0.75f, 1.0f); // marks pixels the shader left alone
        gl->glClear(GL_COLOR_BUFFER_BIT);
        gl->glEnable(GL_BLEND);
        gl->glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);

        QVERIFY(m_program->bind());
        QMatrix4x4 projection;
        projection.ortho(0, Size, 0, Size, -1, 1); // device pixel (x,y) = framebuffer (x,y)
        m_program->setUniformValue("modelViewProjectionMatrix", projection);
        m_program->setUniformValue("quadOrigin", QVector2D(12, 12));
        m_program->setUniformValue("quadSize", QVector2D(40, 40));
        m_program->setUniformValue("cursorOrigin", QVector2D(16, 16));
        m_program->setUniformValue("cursorSize", QVector2D(32, 32));
        m_program->setUniformValue("cursorTexelSize", QVector2D(1.0f / 32, 1.0f / 32));
        m_program->setUniformValue("backgroundOrigin", QVector2D(0, 0));
        m_program->setUniformValue("backgroundSize", QVector2D(Size, Size));
        m_program->setUniformValue("cursorTextureMatrix", QMatrix4x4());
        m_program->setUniformValue("backgroundTextureMatrix", QMatrix4x4());
        m_program->setUniformValue("cursorSampler", 0);
        m_program->setUniformValue("backgroundSampler", 1);
        m_program->setUniformValue("alphaThreshold", 254.5f / 255.0f);
        m_program->setUniformValue("outlineRadius", 2.0f);
        m_program->setUniformValue("outlineInside", options.inside ? 1.0f : 0.0f);
        m_program->setUniformValue("whiteLevel", QVector3D(options.white, options.white, options.white));
        m_program->setUniformValue("encodingMode", options.linear ? 1.0f : 0.0f);

        gl->glActiveTexture(GL_TEXTURE0);
        gl->glBindTexture(GL_TEXTURE_2D, m_cursorTexture);
        gl->glActiveTexture(GL_TEXTURE1);
        gl->glBindTexture(GL_TEXTURE_2D, backgroundTexture);
        gl->glDrawArrays(GL_TRIANGLES, 0, 6);
        QCOMPARE(gl->glGetError(), GLenum(GL_NO_ERROR));

        m_pixels.resize(Size * Size * 4);
        gl->glReadPixels(0, 0, Size, Size, GL_RGBA, GL_FLOAT, m_pixels.data());
        gl->glActiveTexture(GL_TEXTURE0);
        gl->glDeleteTextures(1, &backgroundTexture);
    }

    float red(int x, int y) const
    {
        return m_pixels[(y * Size + x) * 4];
    }

    bool untouched(int x, int y) const
    {
        return near(m_pixels[(y * Size + x) * 4], 0.25f) && near(m_pixels[(y * Size + x) * 4 + 2], 0.75f);
    }

    QOffscreenSurface m_surface;
    QOpenGLContext m_context;
    QOpenGLExtraFunctions *gl = nullptr;
    std::unique_ptr<QOpenGLShaderProgram> m_program;
    GLuint m_cursorTexture = 0;
    GLuint m_targetTexture = 0;
    std::vector<float> m_pixels;
};

int main(int argc, char **argv)
{
    // Without a display (CI, Nix sandbox) use the offscreen platform and skip if it
    // has no OpenGL, instead of aborting.
    if (qEnvironmentVariableIsEmpty("DISPLAY") && qEnvironmentVariableIsEmpty("WAYLAND_DISPLAY")
        && qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM")) {
        qputenv("QT_QPA_PLATFORM", "offscreen");
    }
    QGuiApplication app(argc, argv);
    ShaderRenderTest test;
    return QTest::qExec(&test, argc, argv);
}

#include "tst_shaderrender.moc"

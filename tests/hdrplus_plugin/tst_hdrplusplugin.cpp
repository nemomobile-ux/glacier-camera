// SPDX-License-Identifier: LGPL-2.1-or-later

#include "hdrprocessor.h"

#include <QPluginLoader>
#include <QRandomGenerator>
#include <QTest>

class TestHdrPlusPlugin : public QObject {
    Q_OBJECT

private Q_SLOTS:
    void initTestCase();
    void identity();
    void processNothing();
    void processBurst();
    void processBracket();
    void processRaw_data();
    void processRaw();

private:
    QPluginLoader m_loader { QStringLiteral(HDRPLUS_PLUGIN) };
    HdrProcessor* m_processor = nullptr;
    HdrRawProcessor* m_rawProcessor = nullptr;
};

// A gradient with noise, so that the alignment has something to match
static QImage noisyFrame(const QSize& size, int brightness, quint32 seed)
{
    QRandomGenerator random(seed);
    QImage image(size, QImage::Format_RGB32);
    for (int y = 0; y < size.height(); ++y) {
        for (int x = 0; x < size.width(); ++x) {
            const int value = qBound(0, brightness + x - y + int(random.bounded(10)), 255);
            image.setPixel(x, y, qRgb(value, value, value));
        }
    }
    return image;
}

static HdrRawFrame rawFrame(const QSize& size, quint32 seed)
{
    QRandomGenerator random(seed);
    HdrRawFrame frame;
    frame.size = size;
    frame.pixelFormat = QStringLiteral("SRGGB10");
    frame.stride = size.width() * 2;
    frame.bitsPerPixel = 10;
    frame.blackLevel = 64;
    frame.whiteLevel = 1023;
    for (int i = 0; i < 4; ++i) {
        frame.blackLevels[i] = 64;
        frame.whiteLevels[i] = 1023;
    }
    frame.exposureTime = 10000;
    frame.data.resize(frame.stride * size.height());
    quint16* samples = reinterpret_cast<quint16*>(frame.data.data());
    for (int i = 0; i < size.width() * size.height(); ++i)
        samples[i] = quint16(300 + (i % size.width()) * 4 + random.bounded(16));
    return frame;
}

void TestHdrPlusPlugin::initTestCase()
{
    QObject* plugin = m_loader.instance();
    QVERIFY2(plugin, qPrintable(m_loader.errorString()));
    m_processor = qobject_cast<HdrProcessor*>(plugin);
    m_rawProcessor = qobject_cast<HdrRawProcessor*>(plugin);
    QVERIFY(m_processor);
    QVERIFY(m_rawProcessor);
}

void TestHdrPlusPlugin::identity()
{
    QCOMPARE(m_processor->modeId(), 200);
    QCOMPARE(m_processor->name(), QStringLiteral("HDR+ Burst"));
}

void TestHdrPlusPlugin::processNothing()
{
    QVERIFY(m_processor->process(QVector<QImage>()).isNull());
    QVERIFY(m_rawProcessor->processRaw(QVector<HdrRawFrame>()).isNull());
}

void TestHdrPlusPlugin::processBurst()
{
    const QSize size(100, 70);
    const QImage merged = m_processor->process({ noisyFrame(size, 100, 1), noisyFrame(size, 100, 2),
        noisyFrame(size, 100, 3) });
    QCOMPARE(merged.size(), size);
}

void TestHdrPlusPlugin::processBracket()
{
    const QSize size(100, 70);
    const QImage merged = m_processor->processBracket(
        { noisyFrame(size, 40, 1), noisyFrame(size, 100, 2), noisyFrame(size, 200, 3) }, { 0.5f, 1.0f, 2.0f });
    QCOMPARE(merged.size(), size);
}

void TestHdrPlusPlugin::processRaw_data()
{
    QTest::addColumn<int>("count");

    QTest::newRow("one frame") << 1;
    QTest::newRow("burst") << 3;
}

void TestHdrPlusPlugin::processRaw()
{
    QFETCH(int, count);

    const QSize size(100, 70);
    QVector<HdrRawFrame> frames;
    for (int i = 0; i < count; ++i)
        frames.append(rawFrame(size, i + 1));

    const QImage image = m_rawProcessor->processRaw(frames);
    QVERIFY(!image.isNull());
    QVERIFY(image.width() > 0 && image.height() > 0);
}

QTEST_GUILESS_MAIN(TestHdrPlusPlugin)

#include "tst_hdrplusplugin.moc"

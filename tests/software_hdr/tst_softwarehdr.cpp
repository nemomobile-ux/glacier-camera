// SPDX-License-Identifier: LGPL-2.1-or-later

#include "softwarehdr.h"

#include <QTest>

class TestSoftwareHdr : public QObject {
    Q_OBJECT

private Q_SLOTS:
    void noImages();
    void singleImage();
    void midGrayWins();
    void otherSizeAndFormat();
    void manyImages();
};

static QImage filled(const QSize& size, const QColor& color)
{
    QImage image(size, QImage::Format_RGBA8888);
    image.fill(color);
    return image;
}

void TestSoftwareHdr::noImages()
{
    QVERIFY(SoftwareHdr::mergeExposureFusion(QVector<QImage>()).isNull());
    QVERIFY(SoftwareHdr::mergeExposureFusion({ QImage(), QImage() }).isNull());
}

void TestSoftwareHdr::singleImage()
{
    const QImage image = filled(QSize(4, 3), Qt::red);
    QCOMPARE(SoftwareHdr::mergeExposureFusion({ QImage(), image }), image);
}

void TestSoftwareHdr::midGrayWins()
{
    const QImage dark = filled(QSize(8, 6), QColor(10, 10, 10));
    const QImage mid = filled(QSize(8, 6), QColor(128, 128, 128));
    const QImage bright = filled(QSize(8, 6), QColor(250, 250, 250));

    const QImage merged = SoftwareHdr::mergeExposureFusion({ dark, mid, bright });
    QCOMPARE(merged.size(), QSize(8, 6));
    const QColor pixel = merged.pixelColor(7, 5);
    QVERIFY2(qAbs(pixel.red() - 128) < 10, qPrintable(QString::number(pixel.red())));
    QCOMPARE(pixel.alpha(), 255);
}

void TestSoftwareHdr::otherSizeAndFormat()
{
    const QImage first = filled(QSize(8, 6), QColor(128, 128, 128));
    QImage second(QSize(4, 3), QImage::Format_RGB32);
    second.fill(QColor(128, 128, 128));

    const QImage merged = SoftwareHdr::mergeExposureFusion({ first, second });
    QCOMPARE(merged.size(), QSize(8, 6));
    QCOMPARE(merged.pixelColor(0, 0), QColor(128, 128, 128));
}

void TestSoftwareHdr::manyImages()
{
    QVector<QImage> images;
    for (int i = 0; i < 10; ++i)
        images.append(filled(QSize(5, 5), QColor(100, 100, 100)));

    QCOMPARE(SoftwareHdr::mergeExposureFusion(images).pixelColor(4, 4), QColor(100, 100, 100));
}

QTEST_GUILESS_MAIN(TestSoftwareHdr)

#include "tst_softwarehdr.moc"

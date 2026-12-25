// SPDX-License-Identifier: LGPL-2.1-or-later

#include "exifwriter.h"
#include "fileutils.h"

#include <QTemporaryDir>
#include <QTest>

#include <exiv2/exiv2.hpp>

class TestFileUtils : public QObject {
    Q_OBJECT

private Q_SLOTS:
    void initTestCase();
    void fileExists();
    void exifOrientation_data();
    void exifOrientation();
    void exifWriterData();
    void exifWriterMissingFile();

private:
    QString makeJpeg(const QString& name);
    Exiv2::ExifData readExif(const QString& path);

    QTemporaryDir m_dir;
};

void TestFileUtils::initTestCase()
{
    QVERIFY(m_dir.isValid());
}

QString TestFileUtils::makeJpeg(const QString& name)
{
    const QString path = m_dir.filePath(name);
    QImage image(QSize(16, 8), QImage::Format_RGB32);
    image.fill(Qt::blue);
    if (!image.save(path, "JPEG"))
        return QString();
    return path;
}

Exiv2::ExifData TestFileUtils::readExif(const QString& path)
{
    Exiv2::Image::UniquePtr image = Exiv2::ImageFactory::open(path.toStdString());
    image->readMetadata();
    return image->exifData();
}

void TestFileUtils::fileExists()
{
    FileUtils utils;
    const QString path = makeJpeg(QStringLiteral("exists.jpg"));
    QVERIFY(!path.isEmpty());

    QVERIFY(utils.fileExists(path));
    QVERIFY(utils.fileExists(QStringLiteral("file://") + path));
    QVERIFY(!utils.fileExists(m_dir.filePath(QStringLiteral("missing.jpg"))));
    QVERIFY(!utils.fileExists(QString()));
}

void TestFileUtils::exifOrientation_data()
{
    QTest::addColumn<int>("degrees");
    QTest::addColumn<int>("orientation");

    QTest::newRow("0") << 0 << 1;
    QTest::newRow("90") << 90 << 6;
    QTest::newRow("180") << 180 << 3;
    QTest::newRow("270") << 270 << 8;
    QTest::newRow("450") << 450 << 6;
    QTest::newRow("-90") << -90 << 8;
    QTest::newRow("45") << 45 << 1;
}

void TestFileUtils::exifOrientation()
{
    QFETCH(int, degrees);
    QFETCH(int, orientation);

    const QString path = makeJpeg(QStringLiteral("orientation.jpg"));
    QVERIFY(!path.isEmpty());

    FileUtils utils;
    utils.writeBasicExif(QStringLiteral("file://") + path, degrees);

    Exiv2::ExifData exif = readExif(path);
    QCOMPARE(exif["Exif.Image.Orientation"].toInt64(), orientation);
    QCOMPARE(QString::fromStdString(exif["Exif.Image.Make"].toString()), QStringLiteral("NemoMobile"));
    QCOMPARE(exif["Exif.Photo.PixelXDimension"].toInt64(), 16);
    QCOMPARE(exif["Exif.Photo.PixelYDimension"].toInt64(), 8);
}

void TestFileUtils::exifWriterData()
{
    const QString path = makeJpeg(QStringLiteral("data.jpg"));
    QVERIFY(!path.isEmpty());

    PhotoExifData data;
    data.model = QStringLiteral("ov5640");
    data.dateTime = QStringLiteral("2026:12:24 10:20:30");
    data.exposureTimeSeconds = 0.01;
    data.fNumber = 2.8;
    data.isoSpeed = 400;
    QVERIFY(ExifWriter::write(path, QImage(), data));

    Exiv2::ExifData exif = readExif(path);
    QCOMPARE(QString::fromStdString(exif["Exif.Image.Make"].toString()), QStringLiteral("Libcamera"));
    QCOMPARE(QString::fromStdString(exif["Exif.Image.Model"].toString()), QStringLiteral("ov5640"));
    QCOMPARE(QString::fromStdString(exif["Exif.Photo.DateTimeOriginal"].toString()), data.dateTime);
    QCOMPARE(exif["Exif.Photo.ExposureTime"].toRational(), Exiv2::Rational(1, 100));
    QCOMPARE(exif["Exif.Photo.FNumber"].toRational(), Exiv2::Rational(280, 100));
    QCOMPARE(exif["Exif.Photo.ISOSpeedRatings"].toInt64(), 400);
    QVERIFY(exif.findKey(Exiv2::ExifKey("Exif.Photo.PixelXDimension")) == exif.end());
}

void TestFileUtils::exifWriterMissingFile()
{
    QTest::ignoreMessage(QtWarningMsg, QRegularExpression(QStringLiteral("^ExifWriter: exiv2 error:")));
    QVERIFY(!ExifWriter::write(m_dir.filePath(QStringLiteral("missing.jpg")), QImage(), PhotoExifData()));
}

QTEST_GUILESS_MAIN(TestFileUtils)

#include "tst_fileutils.moc"

// SPDX-License-Identifier: LGPL-2.1-or-later

#include "libcameracapture.h"

#include <QSignalSpy>
#include <QTest>

class TestLibcameraCapture : public QObject {
    Q_OBJECT

private Q_SLOTS:
    void noCamera();
    void captureWithoutFrame();
    void hdrPlusPlugin();
    void properties();
};

void TestLibcameraCapture::noCamera()
{
    LibcameraCapture capture;
    QCOMPARE(capture.cameraCount(), 0);
    QVERIFY(capture.cameraNames().isEmpty());

    QSignalSpy errors(&capture, &LibcameraCapture::errorOccurred);
    QTest::ignoreMessage(QtWarningMsg, "LibcameraCapture: \"No cameras available\"");
    capture.start();
    QCOMPARE(errors.count(), 1);
    QCOMPARE(capture.errorString(), QStringLiteral("No cameras available"));
    QVERIFY(!capture.active());

    capture.stop();
    QVERIFY(!capture.active());
}

void TestLibcameraCapture::captureWithoutFrame()
{
    LibcameraCapture capture;
    QSignalSpy saved(&capture, &LibcameraCapture::imageSaved);

    QTest::ignoreMessage(QtWarningMsg, "LibcameraCapture: \"No frame available to capture\"");
    capture.captureToFile(QStringLiteral("/nonexistent/camera.jpg"));
    QCOMPARE(saved.count(), 0);

    capture.setHdrMode(LibcameraCapture::HdrPlusMode);
    QTest::ignoreMessage(QtWarningMsg, "LibcameraCapture: \"Camera is not active\"");
    capture.captureToFile(QStringLiteral("/nonexistent/camera.jpg"));
    QVERIFY(!capture.processing());
    QCOMPARE(saved.count(), 0);
}

void TestLibcameraCapture::hdrPlusPlugin()
{
    LibcameraCapture capture;
    QVERIFY(capture.hdrPlusAvailable());
}

void TestLibcameraCapture::properties()
{
    LibcameraCapture capture;

    QSignalSpy indexChanged(&capture, &LibcameraCapture::cameraIndexChanged);
    capture.setCameraIndex(1);
    QCOMPARE(capture.cameraIndex(), 1);
    capture.setCameraIndex(-3);
    QCOMPARE(capture.cameraIndex(), 0);
    QCOMPARE(indexChanged.count(), 2);

    QSignalSpy orientationChanged(&capture, &LibcameraCapture::deviceOrientationChanged);
    capture.setDeviceOrientation(-90);
    QCOMPARE(capture.deviceOrientation(), 270);
    capture.setDeviceOrientation(630);
    QCOMPARE(capture.deviceOrientation(), 270);
    QCOMPARE(orientationChanged.count(), 1);

    QSignalSpy hdrChanged(&capture, &LibcameraCapture::hdrModeChanged);
    capture.setHdrMode(LibcameraCapture::SoftwareHdrMode);
    capture.setHdrMode(LibcameraCapture::SoftwareHdrMode);
    QCOMPARE(capture.hdrMode(), int(LibcameraCapture::SoftwareHdrMode));
    QCOMPARE(hdrChanged.count(), 1);
    QVERIFY(!capture.hdrSupported());
}

QTEST_GUILESS_MAIN(TestLibcameraCapture)

#include "tst_libcameracapture.moc"

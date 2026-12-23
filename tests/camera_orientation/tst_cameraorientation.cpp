/*
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Library General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Library General Public License for more details.
 *
 * You should have received a copy of the GNU Library General Public License
 * along with this library; see the file COPYING.LIB.  If not, write to
 * the Free Software Foundation, Inc., 51 Franklin Street, Fifth Floor,
 * Boston, MA 02110-1301, USA.
 */

#include "cameraorientation.h"

#include <QSignalSpy>
#include <QTest>

// PinePhone device tree: rear-camera@4c rotation = <270>, front-camera@3c rotation = <90>
static const int RearSensorRotation = 270;
static const int FrontSensorRotation = 90;

class TestCameraOrientation : public QObject {
    Q_OBJECT

private Q_SLOTS:
    void correctionFromSensorRotation_data();
    void correctionFromSensorRotation();
    void rotation_data();
    void rotation();
    void frontIsUpsideDownToRear();
    void properties();
};

void TestCameraOrientation::correctionFromSensorRotation_data()
{
    QTest::addColumn<int>("sensorRotation");
    QTest::addColumn<int>("correction");

    QTest::newRow("0") << 0 << 0;
    QTest::newRow("90 (PinePhone front)") << 90 << 270;
    QTest::newRow("180") << 180 << 180;
    QTest::newRow("270 (PinePhone rear)") << 270 << 90;
}

void TestCameraOrientation::correctionFromSensorRotation()
{
    QFETCH(int, sensorRotation);
    QFETCH(int, correction);

    QCOMPARE(CameraOrientation::correctionFromSensorRotation(sensorRotation), correction);
}

void TestCameraOrientation::rotation_data()
{
    QTest::addColumn<int>("sensorRotation");
    QTest::addColumn<bool>("front");
    QTest::addColumn<int>("device");
    QTest::addColumn<int>("rotation");
    QTest::addColumn<int>("exif");

    // device: the turn of the user interface, 90 = right side up (the top of the phone points left), 270 = left side up.
    // The rear camera keeps the 90 degrees of the 0.3.2 fix in portrait.
    QTest::newRow("rear top up") << RearSensorRotation << false << 0 << 90 << 6;
    QTest::newRow("rear right side up") << RearSensorRotation << false << 90 << 0 << 1;
    QTest::newRow("rear top down") << RearSensorRotation << false << 180 << 270 << 8;
    QTest::newRow("rear left side up") << RearSensorRotation << false << 270 << 180 << 3;

    QTest::newRow("front top up") << FrontSensorRotation << true << 0 << 270 << 8;
    QTest::newRow("front right side up") << FrontSensorRotation << true << 90 << 0 << 1;
    QTest::newRow("front top down") << FrontSensorRotation << true << 180 << 90 << 6;
    QTest::newRow("front left side up") << FrontSensorRotation << true << 270 << 180 << 3;
}

void TestCameraOrientation::rotation()
{
    QFETCH(int, sensorRotation);
    QFETCH(bool, front);
    QFETCH(int, device);
    QFETCH(int, rotation);
    QFETCH(int, exif);

    const int correction = CameraOrientation::correctionFromSensorRotation(sensorRotation);
    const int result = CameraOrientation::rotation(correction, front, device);
    QCOMPARE(result, rotation);
    QCOMPARE(CameraOrientation::exifOrientation(result), exif);
}

// The bug: both cameras got the same rotation, so the selfie was upside down
void TestCameraOrientation::frontIsUpsideDownToRear()
{
    const int rear = CameraOrientation::rotation(CameraOrientation::correctionFromSensorRotation(RearSensorRotation),
        false, 0);
    const int front = CameraOrientation::rotation(CameraOrientation::correctionFromSensorRotation(FrontSensorRotation),
        true, 0);
    QCOMPARE(CameraOrientation::normalized(front - rear), 180);
}

void TestCameraOrientation::properties()
{
    CameraOrientation orientation;
    QSignalSpy spy(&orientation, &CameraOrientation::changed);

    orientation.setCorrectionAngle(-90);
    QCOMPARE(orientation.correctionAngle(), 270);
    orientation.setFrontFacing(true);
    orientation.setDeviceOrientation(450);
    QCOMPARE(orientation.deviceOrientation(), 90);
    QCOMPARE(spy.size(), 3);

    QCOMPARE(orientation.rotation(), 0);
    QCOMPARE(orientation.property("mirrored").toBool(), true);

    orientation.setDeviceOrientation(90);
    QCOMPARE(spy.size(), 3);
}

QTEST_GUILESS_MAIN(TestCameraOrientation)

#include "tst_cameraorientation.moc"

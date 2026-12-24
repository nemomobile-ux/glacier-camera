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

#ifndef CAMERAORIENTATION_H
#define CAMERAORIENTATION_H

#include <QObject>

// Turns the mounting of one camera and the orientation of the device into the rotation of the viewfinder and of the
// saved photo. All angles are in degrees, clockwise, multiples of 90.
class CameraOrientation : public QObject {
    Q_OBJECT
    // Clockwise rotation that makes the camera image upright on the screen in its natural orientation, like
    // QCameraDevice::correctionAngle
    Q_PROPERTY(int correctionAngle READ correctionAngle WRITE setCorrectionAngle NOTIFY changed)
    Q_PROPERTY(bool frontFacing READ frontFacing WRITE setFrontFacing NOTIFY changed)
    // Clockwise rotation of the user interface against the device: 0 top up, 90 right side up, 180 top down, 270 left
    // side up (QOrientationReading)
    Q_PROPERTY(int deviceOrientation READ deviceOrientation WRITE setDeviceOrientation NOTIFY changed)
    Q_PROPERTY(int rotation READ rotation NOTIFY changed)
    Q_PROPERTY(bool mirrored READ frontFacing NOTIFY changed)

public:
    explicit CameraOrientation(QObject* parent = nullptr);

    int correctionAngle() const { return m_correctionAngle; }
    void setCorrectionAngle(int angle);
    bool frontFacing() const { return m_frontFacing; }
    void setFrontFacing(bool front);
    int deviceOrientation() const { return m_deviceOrientation; }
    void setDeviceOrientation(int angle);
    int rotation() const;

    static int normalized(int angle);
    static int correctionFromSensorRotation(int sensorRotation);
    static int rotation(int correctionAngle, bool frontFacing, int deviceOrientation);
    static int exifOrientation(int rotation);

Q_SIGNALS:
    void changed();

private:
    int m_correctionAngle = 0;
    bool m_frontFacing = false;
    int m_deviceOrientation = 0;
};

#endif // CAMERAORIENTATION_H

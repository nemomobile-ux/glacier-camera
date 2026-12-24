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

CameraOrientation::CameraOrientation(QObject* parent)
    : QObject { parent }
{
}

void CameraOrientation::setCorrectionAngle(int angle)
{
    angle = normalized(angle);
    if (m_correctionAngle == angle)
        return;
    m_correctionAngle = angle;
    Q_EMIT changed();
}

void CameraOrientation::setFrontFacing(bool front)
{
    if (m_frontFacing == front)
        return;
    m_frontFacing = front;
    Q_EMIT changed();
}

void CameraOrientation::setDeviceOrientation(int angle)
{
    angle = normalized(angle);
    if (m_deviceOrientation == angle)
        return;
    m_deviceOrientation = angle;
    Q_EMIT changed();
}

int CameraOrientation::rotation() const
{
    return rotation(m_correctionAngle, m_frontFacing, m_deviceOrientation);
}

int CameraOrientation::normalized(int angle)
{
    return ((angle % 360) + 360) % 360;
}

// libcamera properties::Rotation is the correction in the counter-clockwise direction (property_ids_core.yaml), and a
// buffer in Orientation::RotateN holds the image turned N degrees clockwise (orientation.cpp). Both give the same
// clockwise correction.
int CameraOrientation::correctionFromSensorRotation(int sensorRotation)
{
    return normalized(360 - sensorRotation);
}

// Turning the device clockwise turns the scene counter-clockwise in the image of the rear camera, and clockwise in the
// image of the front camera, which looks the other way. deviceOrientation is the turn of the user interface against the
// device, the other way than the device itself. The saved photo is not mirrored and needs the same rotation as the
// mirrored preview.
int CameraOrientation::rotation(int correctionAngle, bool frontFacing, int deviceOrientation)
{
    if (frontFacing)
        return normalized(correctionAngle + deviceOrientation);
    return normalized(correctionAngle - deviceOrientation);
}

// EXIF tag 274: 6 = turn 90 degrees clockwise to show, 3 = 180, 8 = 270
int CameraOrientation::exifOrientation(int rotation)
{
    switch (normalized(rotation)) {
    case 90:
        return 6;
    case 180:
        return 3;
    case 270:
        return 8;
    default:
        return 1;
    }
}

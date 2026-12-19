/*
 * Copyright (C) 2021-2026 Chupligin Sergey <neochapay@gmail.com>
 *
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

import QtQuick
import QtQuick.Controls

import Nemo
import Nemo.Controls

import QtSensors

Page {
    id: previewPage

    property QtObject libcameraCapture: null
    property bool processing: libcameraCapture ? libcameraCapture.processing : false

    headerTools: HeaderToolsLayout {
        id: tools
        title: qsTr("Preview")
        showBackButton: true;
    }

    Image {
        id: previewImage
        anchors.fill: parent
        source: lastImage !== "" ? "file://" + lastImage : ""
        fillMode: Image.PreserveAspectFit
        asynchronous: true
        autoTransform: true
        smooth: true
        visible: !processing
    }

    Item {
        anchors.centerIn: parent
        width: Theme.itemHeightHuge
        height: Theme.itemHeightHuge
        visible: processing

        NemoIcon {
            id: spinnerIcon
            anchors.centerIn: parent
            width: Theme.itemHeightExtraLarge
            height: width
            source: "image://theme/refresh"
            color: Theme.textColor
            opacity: 0.9

            RotationAnimator on rotation {
                from: 0
                to: 360
                duration: 1200
                loops: Animation.Infinite
                running: processing
            }
        }

        Label {
            anchors {
                top: spinnerIcon.bottom
                topMargin: Theme.itemSpacingSmall
                horizontalCenter: parent.horizontalCenter
            }
            text: qsTr("Processing HDR+...")
            color: Theme.textColor
            font.pixelSize: Theme.fontSizeSmall
        }
    }
}

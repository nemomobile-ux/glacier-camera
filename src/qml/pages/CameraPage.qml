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

import QtMultimedia
import QtSensors

import org.glacier.camera 1.0

import "../components"

Page {
    id: cameraPage

    property bool useLibcamera: typeof hasLibcamera !== "undefined" && hasLibcamera
    property QtObject libcameraCapture: null
    property int availableCameras: (useLibcamera && libcameraCapture) ? libcameraCapture.cameraCount : mediaDevices.videoInputs.length

    headerTools: HeaderToolsLayout {
        id: tools
        title: qsTr("Camera")
        tools: [
            ToolButton {
                iconSource: "image://theme/gear";
                onClicked: {
                    var stack = pageStack ? pageStack : ((Window.window && Window.window.pageStack) ? Window.window.pageStack : null);
                    if (stack) {
                        stack.push(Qt.resolvedUrl("qrc:///pages/SettingsPage.qml"), { libcameraCapture: libcameraCapture });
                    } else if (Window.window && Window.window.push) {
                        Window.window.push(Qt.resolvedUrl("qrc:///pages/SettingsPage.qml"), { libcameraCapture: libcameraCapture });
                    } else {
                        console.warn("No page stack available for SettingsPage");
                    }
                }
            }
        ]
    }

    MediaDevices {
        id: mediaDevices
    }

    CaptureSession{
        id: captureSession
        camera: Camera {
            id: camera
            cameraDevice: mediaDevices.videoInputs.length > cameraId ? mediaDevices.videoInputs[cameraId] : mediaDevices.defaultVideoInput
            active: !useLibcamera
        }
        imageCapture:  ImageCapture {
            id: imageCapture
            onImageSaved: function(id, fileName) {
                if (typeof fileUtils !== "undefined" && fileUtils) {
                    fileUtils.writeBasicExif(fileName, cameraOrientation.rotation)
                }
                lastImage = fileName
            }
        }
        recorder: MediaRecorder {
            id: recorder
            onRecorderStateChanged: {
                if (recorderState === MediaRecorder.StoppedState) {
                    getShot.recording = false;
                }
            }
            onErrorOccurred: function(error, errorString) {
                console.warn("Recorder error:", error, errorString);
                getShot.recording = false;
            }
        }
        videoOutput: viewfinder
    }

    CameraOrientation {
        id: cameraOrientation
        correctionAngle: (useLibcamera && libcameraCapture) ? libcameraCapture.correctionAngle : camera.cameraDevice.correctionAngle
        frontFacing: (useLibcamera && libcameraCapture) ? libcameraCapture.frontFacing : camera.cameraDevice.position === CameraDevice.FrontFace
        deviceOrientation: orientationSensor.rotationAngle
    }

    VideoOutput {
        id: viewfinder
        anchors.fill: parent
        orientation: cameraOrientation.rotation
        mirrored: cameraOrientation.mirrored
    }

    PinchArea{
        id: pincharea
        anchors.fill: parent
        pinch.target: viewfinder

        pinch.minimumScale: 1
        pinch.maximumScale: 4.0

        property  real zoomValue: 0
        property double oldZoom: 0

        onPinchStarted: {
            oldZoom = pincharea.scale
            zoomLabel.visible = true
        }

        onPinchUpdated: {
            if(zoomValue < 4.0) {
                zoomValue = oldZoom + pinch.scale
            }
        }
        onPinchFinished: {
            zoomValue = oldZoom + pinch.scale
            if(zoomValue < 4.0 && !useLibcamera) {
                camera.zoomFactor = zoomValue
            }
            zoomLabel.visible = false
        }

        MouseArea {
            id: focusArea
            anchors.fill: parent
            onClicked: function(mouse) {
                var point_x = mouse.x / focusArea.width
                var point_y = mouse.y / focusArea.height
                if (!useLibcamera) {
                    camera.customFocusPoint = Qt.point(point_x, point_y)
                }
                focusPoint.x = mouse.x-focusPoint.radius
                focusPoint.y = mouse.y-focusPoint.radius
                focusPoint.visible = true;
            }
        }
    }

    Label{
        id: zoomLabel
        text: "X "+pincharea.zoomValue.toFixed(1)
        color: Theme.textColor
        font.pixelSize: Theme.fontSizeExtraLarge
        anchors.centerIn: parent

        visible: false
    }

    Connections {
        target: useLibcamera ? libcameraCapture : null
        function onProcessingChanged() {
            if (libcameraCapture.processing) {
                var stack = pageStack ? pageStack : ((Window.window && Window.window.pageStack) ? Window.window.pageStack : null);
                if (stack) {
                    stack.push(Qt.resolvedUrl("qrc:///pages/PreviewPage.qml"), { libcameraCapture: libcameraCapture });
                } else if (Window.window && Window.window.push) {
                    Window.window.push(Qt.resolvedUrl("qrc:///pages/PreviewPage.qml"), { libcameraCapture: libcameraCapture });
                }
            }
        }
    }

    Image{
        id: lastPhoto
        source: lastImage !== "" ? "file://" + lastImage : ""
        width: getShot.width/3*2
        height: width

        anchors{
            left: getShot.right
            leftMargin: width
            verticalCenter: getShot.verticalCenter
        }

        visible: lastImage !== ""

        fillMode: Image.PreserveAspectCrop

        MouseArea{
            anchors.fill: parent
            onClicked: {
                var stack = pageStack ? pageStack : ((Window.window && Window.window.pageStack) ? Window.window.pageStack : null);
                var props = { libcameraCapture: libcameraCapture };
                if (stack) {
                    stack.push(Qt.resolvedUrl("qrc:///pages/PreviewPage.qml"), props);
                } else if (Window.window && Window.window.push) {
                    Window.window.push(Qt.resolvedUrl("qrc:///pages/PreviewPage.qml"), props);
                } else {
                    console.warn("No page stack available for PreviewPage");
                }
            }
        }
    }

    ClickIcon{
        id: cameraChange

        width: getShot.width/3*2
        height: width
        source: "image://theme/refresh"
        anchors{
            right: getShot.left
            rightMargin: width
            verticalCenter: getShot.verticalCenter
        }

        visible: availableCameras > 1;

        onClicked: {
            if(useLibcamera && libcameraCapture) {
                // Use the camera that is actually running, not the root
                // cameraId: page completion can happen before the window
                // restores the saved id, so those two may disagree.
                var current = libcameraCapture.cameraIndex;
                if(current < 0 || current >= availableCameras) {
                    current = 0;
                }
                var next = (current + 1 >= availableCameras) ? 0 : current + 1;
                libcameraCapture.stop();
                cameraId = next;
                libcameraCapture.cameraIndex = next;
                libcameraCapture.start();
            } else {
                camera.stop();
                if(cameraId+1 >= availableCameras) {
                    cameraId = 0;
                } else {
                    cameraId++;
                }
                camera.start();
            }
        }
    }

    NemoIcon {
        id: getShot

        property string imageName: ""
        property string videoName: ""
        property bool recording: false
        property bool holdRecording: false

        width: cameraPage.height/10
        height: width
        source: recording ? "image://theme/media-record" : "image://theme/camera"
        color: shutterMouseArea.pressed ? Theme.accentColor : (recording ? "red" : Theme.fillColor)
        opacity: 0.8

        anchors {
            bottom: parent.bottom
            bottomMargin: width/2
            horizontalCenter: parent.horizontalCenter
        }

        function startVideoRecording() {
            videoName = imageDir + "/video_" + Qt.formatDateTime(new Date(), "yyMMdd_hhmmss") + ".mp4";
            if (useLibcamera && libcameraCapture) {
                // Software video recording is not implemented in libcamera backend yet
                console.warn("Video recording is not supported in libcamera mode");
                return;
            } else {
                recorder.outputLocation = "file://" + videoName;
                recorder.record();
                recording = true;
            }
        }

        function stopVideoRecording() {
            if (!recording)
                return;
            if (useLibcamera && libcameraCapture) {
                // no-op for now
            } else {
                recorder.stop();
            }
            recording = false;
            holdRecording = false;
        }

        MouseArea {
            id: shutterMouseArea
            anchors.fill: parent

            onPressAndHold: {
                getShot.holdRecording = true;
                getShot.startVideoRecording();
            }

            onReleased: {
                if (getShot.holdRecording && getShot.recording) {
                    getShot.stopVideoRecording();
                }
            }

            onClicked: {
                if (getShot.holdRecording) {
                    getShot.holdRecording = false;
                    return;
                }
                if (getShot.recording)
                    return;
                if (useLibcamera && libcameraCapture && libcameraCapture.processing)
                    return;

                getShot.imageName = imageDir + "/camera_" + Qt.formatDateTime(new Date(), "yyMMdd_hhmmss") + ".jpg";
                if(useLibcamera && libcameraCapture) {
                    libcameraCapture.captureToFile(getShot.imageName)
                } else {
                    captureSession.imageCapture.captureToFile(getShot.imageName)
                }
            }
        }
    }

    Rectangle{
        id: focusPoint
        width: getShot.width/3
        height: width

        radius: width/2

        color: Theme.accentColor
        visible: false

        onVisibleChanged: {
            if(visible === true) {
                opacity = 1
                focusAnimation.start()
            }
        }
    }
    SequentialAnimation {
        id: focusAnimation
        NumberAnimation {
            target: focusPoint
            property: "opacity"
            duration: 500
            to: 0
        }
        PropertyAction {
            target: focusPoint
            property: "visible"
            value: false
        }
    }

    OrientationSensor {
        id: orientationSensor
        active: true

        property int rotationAngle: reading && reading.orientation ? getOrientation(reading.orientation) : 0
        function getOrientation(value) {
            switch (value) {
            case 1:
                return 0
            case 2:
                return 180
            case 3:
                return 270
            default:
                return 90
            }
        }
    }

    function savedCameraIndex(max) {
        var id = Number(settings.value("cameraId", 0))
        if (!isFinite(id) || id < 0 || id >= max) {
            return 0
        }
        return id
    }

    Component.onCompleted: {
        if(useLibcamera) {
            libcameraCapture = Qt.createQmlObject('import org.glacier.camera 1.0; LibcameraCapture { }', cameraPage)
            if (libcameraCapture) {
                // The window restores cameraId in its own onCompleted, which
                // may run after this page is completed. Restore it here too so
                // the saved camera is actually the one we start.
                cameraId = savedCameraIndex(libcameraCapture.cameraCount)
                libcameraCapture.cameraIndex = cameraId
                var savedHdrMode = settings.value("hdrMode", -1)
                if (savedHdrMode == -1 || savedHdrMode === null || savedHdrMode === undefined) {
                    savedHdrMode = libcameraCapture.hdrPlusAvailable ? 200 : 0
                    settings.setValue("hdrMode", savedHdrMode)
                } else if (savedHdrMode == 200 && !libcameraCapture.hdrPlusAvailable) {
                    savedHdrMode = 0
                    settings.setValue("hdrMode", savedHdrMode)
                }
                hdrMode = savedHdrMode
                // Keep the capture backend in sync when the HDR mode changes
                // in settings. The settings page does not hide this page, so
                // an onVisibleChanged hook was not enough.
                libcameraCapture.hdrMode = Qt.binding(function() { return hdrMode })
                libcameraCapture.deviceOrientation = Qt.binding(function() { return orientationSensor.rotationAngle })
                libcameraCapture.videoSink = viewfinder.videoSink
                libcameraCapture.imageSaved.connect(function(fileName) { lastImage = fileName })
                libcameraCapture.errorOccurred.connect(function(message) { console.warn("libcamera error:", message) })
                libcameraCapture.start()
            } else {
                console.warn("Failed to create LibcameraCapture, falling back to QtMultimedia")
                useLibcamera = false
                cameraId = savedCameraIndex(mediaDevices.videoInputs.length)
                camera.start()
            }
        } else {
            cameraId = savedCameraIndex(mediaDevices.videoInputs.length)
            camera.start()
        }
    }

    Component.onDestruction: {
        if(useLibcamera && libcameraCapture) {
            libcameraCapture.stop()
        } else {
            camera.stop()
        }
    }
}

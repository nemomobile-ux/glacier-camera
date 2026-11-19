/*
 * Copyright (C) 2026 Chupligin Sergey <neochapay@gmail.com>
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

#ifndef LIBCAMERACAPTURE_H
#define LIBCAMERACAPTURE_H

#include <QImage>
#include <QMutex>
#include <QObject>
#include <QSize>
#include <QStringList>
#include <QVector>
#include <QVideoSink>

#include <atomic>

#include <libcamera/camera.h>
#include <libcamera/camera_manager.h>
#include <libcamera/control_ids.h>
#include <libcamera/controls.h>
#include <libcamera/framebuffer_allocator.h>
#include <libcamera/property_ids.h>
#include <libcamera/request.h>
#include <libcamera/stream.h>

#include <memory>
#include <vector>

class LibcameraCapture : public QObject {
    Q_OBJECT
    Q_PROPERTY(QVideoSink* videoSink READ videoSink WRITE setVideoSink NOTIFY videoSinkChanged)
    Q_PROPERTY(int cameraIndex READ cameraIndex WRITE setCameraIndex NOTIFY cameraIndexChanged)
    Q_PROPERTY(int cameraCount READ cameraCount NOTIFY cameraCountChanged)
    Q_PROPERTY(bool active READ active WRITE setActive NOTIFY activeChanged)
    Q_PROPERTY(QString errorString READ errorString NOTIFY errorStringChanged)
    Q_PROPERTY(QStringList cameraNames READ cameraNames NOTIFY cameraCountChanged)
    Q_PROPERTY(bool hdrSupported READ hdrSupported NOTIFY hdrSupportedChanged)
    Q_PROPERTY(int hdrMode READ hdrMode WRITE setHdrMode NOTIFY hdrModeChanged)

public:
    static constexpr int SoftwareHdrMode = 100;

    explicit LibcameraCapture(QObject* parent = nullptr);
    ~LibcameraCapture() override;

    QVideoSink* videoSink() const { return m_videoSink; }
    void setVideoSink(QVideoSink* sink);

    int cameraIndex() const { return m_cameraIndex; }
    void setCameraIndex(int index);

    int cameraCount() const;
    bool active() const { return m_active.load(); }
    void setActive(bool active);

    QString errorString() const { return m_errorString; }
    QStringList cameraNames() const;

    bool hdrSupported() const { return m_hdrSupported; }
    int hdrMode() const { return m_hdrMode; }
    void setHdrMode(int mode);

    Q_INVOKABLE void start();
    Q_INVOKABLE void stop();
    Q_INVOKABLE void captureToFile(const QString& filePath);

Q_SIGNALS:
    void videoSinkChanged();
    void cameraIndexChanged();
    void cameraCountChanged();
    void activeChanged();
    void errorStringChanged();
    void imageSaved(const QString& fileName);
    void errorOccurred(const QString& message);
    void hdrSupportedChanged();
    void hdrModeChanged();

private:
    void initManager();
    void shutdown();
    bool configureCamera();
    void cleanupCamera();
    void requestComplete(libcamera::Request* request);
    void presentFrame(const QImage& image);
    void setError(const QString& message);
    bool isSoftwareHdrMode() const;
    void startSoftwareHdrCapture(const QString& filePath);
    void finishSoftwareHdrCapture();

    std::unique_ptr<libcamera::CameraManager> m_manager;
    std::shared_ptr<libcamera::Camera> m_camera;
    std::unique_ptr<libcamera::CameraConfiguration> m_config;
    std::unique_ptr<libcamera::FrameBufferAllocator> m_allocator;
    std::vector<std::unique_ptr<libcamera::Request>> m_requests;
    libcamera::Stream* m_stream = nullptr;

    QVideoSink* m_videoSink = nullptr;
    int m_cameraIndex = 0;
    std::atomic<bool> m_active { false };
    bool m_managerStarted = false;
    QString m_errorString;

    QMutex m_frameMutex;
    QImage m_lastImage;
    QSize m_streamSize;
    libcamera::PixelFormat m_pixelFormat;
    std::atomic<bool> m_frameProcessing { false };

    bool m_hdrSupported = false;
    int m_hdrMode = libcamera::controls::HdrModeOff;

    // Software HDR capture state
    std::atomic<bool> m_hdrCapturePending { false };
    QString m_hdrCapturePath;
    int m_hdrBracketIndex = -1; // -1 = not capturing, 0..N-1 = capturing bracket
    int m_hdrBracketCount = 3;
    QVector<QImage> m_hdrBracketFrames;
    int32_t m_baseExposureTime = 0;
    float m_baseAnalogueGain = 1.0f;

    QString m_cameraModel;
};

#endif // LIBCAMERACAPTURE_H

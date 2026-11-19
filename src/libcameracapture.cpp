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

#include "libcameracapture.h"
#include "exifwriter.h"
#include "softwarehdr.h"

#include <QColor>
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QFileInfo>
#include <QMetaObject>
#include <QPointer>
#include <QThread>
#include <QVideoFrame>
#include <QVideoFrameFormat>
#include <QtGlobal>

#include <libcamera/formats.h>

#include <algorithm>
#include <cstring>
#include <sys/mman.h>
#include <unistd.h>

using namespace libcamera;

LibcameraCapture::LibcameraCapture(QObject* parent)
    : QObject(parent)
{
    initManager();
}

LibcameraCapture::~LibcameraCapture()
{
    shutdown();
}

void LibcameraCapture::initManager()
{
    m_manager = std::make_unique<CameraManager>();
    int ret = m_manager->start();
    if (ret) {
        setError(QStringLiteral("Failed to start camera manager: %1").arg(ret));
        m_manager.reset();
        return;
    }
    m_managerStarted = true;
    qDebug() << "LibcameraCapture: camera manager started, cameras:" << cameraCount();
    Q_EMIT cameraCountChanged();
}

void LibcameraCapture::shutdown()
{
    stop();
    if (m_manager) {
        m_manager->stop();
        m_manager.reset();
        m_managerStarted = false;
    }
}

int LibcameraCapture::cameraCount() const
{
    if (!m_manager)
        return 0;
    return static_cast<int>(m_manager->cameras().size());
}

QStringList LibcameraCapture::cameraNames() const
{
    QStringList names;
    if (!m_manager)
        return names;
    for (const auto& cam : m_manager->cameras()) {
        names << QString::fromStdString(cam->id());
    }
    return names;
}

void LibcameraCapture::setVideoSink(QVideoSink* sink)
{
    if (m_videoSink == sink)
        return;
    m_videoSink = sink;
    Q_EMIT videoSinkChanged();
}

void LibcameraCapture::setCameraIndex(int index)
{
    if (index < 0)
        index = 0;
    if (m_cameraIndex == index)
        return;
    const bool wasActive = m_active;
    if (wasActive)
        stop();
    m_cameraIndex = index;
    Q_EMIT cameraIndexChanged();
    if (wasActive)
        start();
}

void LibcameraCapture::setActive(bool active)
{
    if (active)
        start();
    else
        stop();
}

void LibcameraCapture::setError(const QString& message)
{
    if (m_errorString == message)
        return;
    m_errorString = message;
    qWarning() << "LibcameraCapture:" << message;
    Q_EMIT errorStringChanged();
    if (!message.isEmpty())
        Q_EMIT errorOccurred(message);
}

bool LibcameraCapture::isSoftwareHdrMode() const
{
    return m_hdrMode == SoftwareHdrMode;
}

void LibcameraCapture::setHdrMode(int mode)
{
    if (m_hdrMode == mode)
        return;

    m_hdrMode = mode;
    Q_EMIT hdrModeChanged();

    // HDR mode is typically applied at stream start; restart if active.
    if (m_active.load()) {
        stop();
        start();
    }
}

void LibcameraCapture::start()
{
    if (m_active)
        return;
    if (!m_manager || !m_managerStarted) {
        setError(QStringLiteral("Camera manager is not available"));
        return;
    }

    const auto& cameras = m_manager->cameras();
    if (cameras.empty()) {
        setError(QStringLiteral("No cameras available"));
        return;
    }

    int index = m_cameraIndex;
    if (index < 0 || index >= static_cast<int>(cameras.size()))
        index = 0;

    m_camera = cameras[index];
    if (!m_camera) {
        setError(QStringLiteral("Failed to select camera"));
        return;
    }

    qDebug() << "LibcameraCapture: starting camera index" << index << QString::fromStdString(m_camera->id());

    if (m_camera->acquire()) {
        setError(QStringLiteral("Failed to acquire camera"));
        m_camera.reset();
        return;
    }

    m_cameraModel.clear();
    const auto& props = m_camera->properties();
    if (auto model = props.get(libcamera::properties::Model))
        m_cameraModel = QString::fromStdString(std::string(*model));
    if (m_cameraModel.isEmpty())
        m_cameraModel = QString::fromStdString(m_camera->id());

    const bool hdrSupported = m_camera->controls().find(&libcamera::controls::HdrMode) != m_camera->controls().end();
    if (m_hdrSupported != hdrSupported) {
        m_hdrSupported = hdrSupported;
        Q_EMIT hdrSupportedChanged();
    }
    qDebug() << "LibcameraCapture: HDR supported:" << m_hdrSupported << "mode:" << m_hdrMode << "model:" << m_cameraModel;

    if (!configureCamera()) {
        if (m_camera) {
            m_camera->release();
            m_camera.reset();
        }
        return;
    }

    m_camera->requestCompleted.connect(this, &LibcameraCapture::requestComplete);

    libcamera::ControlList controls(m_camera->controls());
    if (m_hdrSupported && !isSoftwareHdrMode()) {
        controls.set(libcamera::controls::HdrMode, m_hdrMode);
    }

    if (m_camera->start((m_hdrSupported && !isSoftwareHdrMode()) ? &controls : nullptr)) {
        setError(QStringLiteral("Failed to start camera"));
        cleanupCamera();
        return;
    }

    for (auto& request : m_requests) {
        if (m_camera->queueRequest(request.get()) < 0) {
            setError(QStringLiteral("Failed to queue request"));
        }
    }

    setError(QString());
    m_active.store(true);
    qDebug() << "LibcameraCapture: camera started, stream size" << m_streamSize << "format" << m_pixelFormat.toString().c_str();
    Q_EMIT activeChanged();
}

void LibcameraCapture::stop()
{
    if (!m_active.load() && !m_camera)
        return;

    const bool wasActive = m_active.exchange(false);
    m_frameProcessing.store(false);

    if (m_camera) {
        m_camera->stop();
        m_camera->requestCompleted.disconnect(this, &LibcameraCapture::requestComplete);
    }
    cleanupCamera();

    if (wasActive)
        Q_EMIT activeChanged();
}

bool LibcameraCapture::configureCamera()
{
    m_config = m_camera->generateConfiguration({ StreamRole::Viewfinder });
    if (!m_config || m_config->empty()) {
        setError(QStringLiteral("Failed to generate camera configuration"));
        return false;
    }

    StreamConfiguration& streamConfig = m_config->at(0);
    const std::vector<PixelFormat> preferred = {
        formats::RGB888,
        formats::BGR888,
        formats::XRGB8888,
        formats::XBGR8888,
        formats::ARGB8888,
        formats::ABGR8888,
        formats::YUYV,
        formats::UYVY,
        formats::NV12,
    };

    bool chosen = false;
    for (const auto& fmt : preferred) {
        for (const auto& available : streamConfig.formats().pixelformats()) {
            if (available == fmt) {
                streamConfig.pixelFormat = fmt;
                chosen = true;
                break;
            }
        }
        if (chosen)
            break;
    }

    // Prefer a modest viewfinder resolution for performance
    const auto sizes = streamConfig.formats().sizes(streamConfig.pixelFormat);
    if (!sizes.empty()) {
        libcamera::Size best = sizes.front();
        bool found720 = false;
        for (const auto& s : sizes) {
            if (s.width <= 1280 && s.height <= 720) {
                if (!found720 || s.width * s.height > best.width * best.height) {
                    best = s;
                    found720 = true;
                }
            }
        }
        if (!found720) {
            for (const auto& s : sizes) {
                if (s.width * s.height < best.width * best.height)
                    best = s;
            }
        }
        streamConfig.size = best;
    } else if (streamConfig.size.width == 0 || streamConfig.size.height == 0) {
        streamConfig.size = { 1280, 720 };
    }

    streamConfig.bufferCount = 4;

    CameraConfiguration::Status status = m_config->validate();
    if (status == CameraConfiguration::Invalid) {
        setError(QStringLiteral("Invalid camera configuration"));
        return false;
    }

    if (m_camera->configure(m_config.get()) < 0) {
        setError(QStringLiteral("Failed to configure camera"));
        return false;
    }

    m_stream = streamConfig.stream();
    m_streamSize = QSize(streamConfig.size.width, streamConfig.size.height);
    m_pixelFormat = streamConfig.pixelFormat;
    qDebug() << "LibcameraCapture: configured stream" << m_streamSize << "format" << m_pixelFormat.toString().c_str()
             << "buffers" << streamConfig.bufferCount;

    m_allocator = std::make_unique<FrameBufferAllocator>(m_camera);
    if (m_allocator->allocate(m_stream) < 0) {
        setError(QStringLiteral("Failed to allocate buffers"));
        return false;
    }

    const auto& buffers = m_allocator->buffers(m_stream);
    for (const auto& buffer : buffers) {
        auto request = m_camera->createRequest();
        if (!request) {
            setError(QStringLiteral("Failed to create request"));
            return false;
        }
        if (request->addBuffer(m_stream, buffer.get()) < 0) {
            setError(QStringLiteral("Failed to add buffer to request"));
            return false;
        }
        m_requests.push_back(std::move(request));
    }

    return true;
}

void LibcameraCapture::cleanupCamera()
{
    m_requests.clear();
    m_allocator.reset();
    m_config.reset();
    if (m_camera) {
        m_camera->release();
        m_camera.reset();
    }
    m_stream = nullptr;
    m_cameraModel.clear();
    if (m_hdrSupported) {
        m_hdrSupported = false;
        Q_EMIT hdrSupportedChanged();
    }
}

void LibcameraCapture::requestComplete(Request* request)
{
    if (request->status() == Request::RequestCancelled)
        return;

    if (!m_camera || !m_stream || !m_active.load()) {
        if (m_camera) {
            request->reuse(Request::ReuseBuffers);
            m_camera->queueRequest(request);
        }
        return;
    }

    bool known = false;
    for (const auto& req : m_requests) {
        if (req.get() == request) {
            known = true;
            break;
        }
    }
    if (!known)
        return;

    auto it = request->buffers().find(m_stream);
    if (it == request->buffers().end()) {
        request->reuse(Request::ReuseBuffers);
        m_camera->queueRequest(request);
        return;
    }

    FrameBuffer* buffer = it->second;
    if (!buffer || buffer->planes().empty()) {
        request->reuse(Request::ReuseBuffers);
        m_camera->queueRequest(request);
        return;
    }

    // Drop frame if previous one is still being processed/presented
    if (m_frameProcessing.exchange(true)) {
        request->reuse(Request::ReuseBuffers);
        m_camera->queueRequest(request);
        return;
    }

    const FrameBuffer::Plane& plane = buffer->planes()[0];
    void* memory = mmap(nullptr, plane.length, PROT_READ, MAP_SHARED, plane.fd.get(), plane.offset);
    if (memory == MAP_FAILED) {
        m_frameProcessing.store(false);
        request->reuse(Request::ReuseBuffers);
        m_camera->queueRequest(request);
        return;
    }

    // Copy raw data so we can requeue the buffer immediately
    QByteArray data(static_cast<const char*>(memory), static_cast<int>(plane.length));
    int bytesPerLine = m_streamSize.height() > 0 ? static_cast<int>(plane.length / m_streamSize.height()) : 0;
    munmap(memory, plane.length);

    // Requeue buffer as soon as possible to keep the pipeline flowing
    request->reuse(Request::ReuseBuffers);
    request->controls().clear();

    // For software HDR bracket capture, try to vary exposure for upcoming frames
    if (m_hdrCapturePending.load() && m_hdrBracketIndex >= 0 && m_hdrBracketIndex < m_hdrBracketCount) {
        const auto& camControls = m_camera->controls();
        const bool hasExposure = camControls.find(&libcamera::controls::ExposureTime) != camControls.end();
        const bool hasGain = camControls.find(&libcamera::controls::AnalogueGain) != camControls.end();
        const bool hasAe = camControls.find(&libcamera::controls::AeEnable) != camControls.end();

        if (hasAe)
            request->controls().set(libcamera::controls::AeEnable, false);

        // Simple bracket around base exposure: 1/2x, 1x, 2x
        float factors[3] = { 0.5f, 1.0f, 2.0f };
        float factor = factors[qBound(0, m_hdrBracketIndex, 2)];
        if (hasExposure && m_baseExposureTime > 0) {
            int32_t exposure = static_cast<int32_t>(m_baseExposureTime * factor);
            if (exposure < 1)
                exposure = 1;
            request->controls().set(libcamera::controls::ExposureTime, exposure);
        } else if (hasGain && m_baseAnalogueGain > 0.0f) {
            request->controls().set(libcamera::controls::AnalogueGain, m_baseAnalogueGain * factor);
        }
    } else if (isSoftwareHdrMode()) {
        // Restore AE when not in bracket capture
        const auto& camControls = m_camera->controls();
        if (camControls.find(&libcamera::controls::AeEnable) != camControls.end())
            request->controls().set(libcamera::controls::AeEnable, true);
    }

    m_camera->queueRequest(request);

    const QSize size = m_streamSize;
    const PixelFormat format = m_pixelFormat;

    // Capture metadata for software HDR bracketing
    bool collectHdrFrame = false;
    int hdrBracketStep = -1;
    if (m_hdrCapturePending.load() && m_hdrBracketIndex >= 0 && m_hdrBracketIndex < m_hdrBracketCount) {
        const libcamera::ControlList& metadata = request->metadata();
        if (m_baseExposureTime == 0) {
            const auto exp = metadata.get(libcamera::controls::ExposureTime);
            if (exp)
                m_baseExposureTime = *exp;

            const auto gain = metadata.get(libcamera::controls::AnalogueGain);
            if (gain)
                m_baseAnalogueGain = *gain;

            if (m_baseExposureTime <= 0)
                m_baseExposureTime = 10000; // fallback 10ms
            if (m_baseAnalogueGain <= 0.0f)
                m_baseAnalogueGain = 1.0f;
        }
        collectHdrFrame = true;
        hdrBracketStep = m_hdrBracketIndex;
    }

    QPointer<LibcameraCapture> self(this);
    QImage image;
    if (format == formats::RGB888 && size.height() > 0 && bytesPerLine > 0) {
        image = QImage(reinterpret_cast<const uchar*>(data.constData()), size.width(), size.height(), bytesPerLine, QImage::Format_RGB888).copy();
    } else if (format == formats::BGR888 && size.height() > 0 && bytesPerLine > 0) {
        image = QImage(reinterpret_cast<const uchar*>(data.constData()), size.width(), size.height(), bytesPerLine, QImage::Format_BGR888).copy();
    } else if ((format == formats::XRGB8888 || format == formats::XBGR8888 || format == formats::ARGB8888 || format == formats::ABGR8888)
               && size.height() > 0 && bytesPerLine > 0) {
        QImage::Format qfmt = QImage::Format_ARGB32;
        if (format == formats::XRGB8888 || format == formats::XBGR8888)
            qfmt = QImage::Format_RGB32;
        image = QImage(reinterpret_cast<const uchar*>(data.constData()), size.width(), size.height(), bytesPerLine, qfmt).copy();
    } else if (format == formats::YUYV || format == formats::UYVY) {
        const uchar* src = reinterpret_cast<const uchar*>(data.constData());
        const bool yuyv = (format == formats::YUYV);
        const int width = size.width();
        const int height = size.height();
        QImage rgbaImage(size, QImage::Format_RGBA8888);
        for (int j = 0; j < height; ++j) {
            const uchar* row = src + j * width * 2;
            uchar* dst = rgbaImage.scanLine(j);
            for (int i = 0; i < width; i += 2) {
                int y0, u, y1, v;
                if (yuyv) {
                    y0 = row[i * 2 + 0];
                    u  = row[i * 2 + 1] - 128;
                    y1 = row[i * 2 + 2];
                    v  = row[i * 2 + 3] - 128;
                } else {
                    u  = row[i * 2 + 0] - 128;
                    y0 = row[i * 2 + 1];
                    v  = row[i * 2 + 2] - 128;
                    y1 = row[i * 2 + 3];
                }

                const int c0 = y0 - 16;
                const int c1 = y1 - 16;
                const int d = u;
                const int e = v;
                auto conv = [&](int c, uchar* p) {
                    int r = (298 * c + 409 * e + 128) >> 8;
                    int g = (298 * c - 100 * d - 208 * e + 128) >> 8;
                    int b = (298 * c + 516 * d + 128) >> 8;
                    p[0] = static_cast<uchar>(qBound(0, r, 255));
                    p[1] = static_cast<uchar>(qBound(0, g, 255));
                    p[2] = static_cast<uchar>(qBound(0, b, 255));
                    p[3] = 255;
                };

                conv(c0, dst + i * 4);
                if (i + 1 < width)
                    conv(c1, dst + (i + 1) * 4);
            }
        }
        image = rgbaImage;
    } else if (format == formats::NV12) {
        const uchar* y = reinterpret_cast<const uchar*>(data.constData());
        const uchar* uv = y + size.width() * size.height();
        QImage rgbaImage(size, QImage::Format_RGBA8888);
        for (int j = 0; j < size.height(); ++j) {
            uchar* dst = rgbaImage.scanLine(j);
            for (int i = 0; i < size.width(); ++i) {
                int yIndex = j * size.width() + i;
                int uvIndex = (j / 2) * size.width() + (i & ~1);
                int Y = y[yIndex];
                int U = uv[uvIndex] - 128;
                int V = uv[uvIndex + 1] - 128;
                int r = qBound(0, static_cast<int>(Y + 1.402 * V), 255);
                int g = qBound(0, static_cast<int>(Y - 0.344136 * U - 0.714136 * V), 255);
                int b = qBound(0, static_cast<int>(Y + 1.772 * U), 255);
                dst[i * 4 + 0] = static_cast<uchar>(r);
                dst[i * 4 + 1] = static_cast<uchar>(g);
                dst[i * 4 + 2] = static_cast<uchar>(b);
                dst[i * 4 + 3] = 255;
            }
        }
        image = rgbaImage;
    }

    if (image.isNull()) {
        m_frameProcessing.store(false);
        return;
    }

    if (collectHdrFrame) {
        m_hdrBracketFrames.append(image);
        m_hdrBracketIndex++;
        if (m_hdrBracketIndex >= m_hdrBracketCount) {
            // Merge and save asynchronously relative to request handling (still in callback thread here)
            finishSoftwareHdrCapture();
        }
    }

    QMetaObject::invokeMethod(this, [self, image]() {
        if (!self.isNull())
            self->presentFrame(image);
    }, Qt::QueuedConnection);
}

void LibcameraCapture::presentFrame(const QImage& image)
{
    if (!m_active.load()) {
        m_frameProcessing.store(false);
        return;
    }

    {
        QMutexLocker locker(&m_frameMutex);
        if (m_lastImage.isNull())
            qDebug() << "LibcameraCapture: first frame received" << image.size();
        m_lastImage = image;
    }

    if (m_videoSink) {
        QImage converted = image;
        if (converted.format() != QImage::Format_RGBA8888)
            converted = converted.convertToFormat(QImage::Format_RGBA8888);

        QVideoFrameFormat cf(converted.size(), QVideoFrameFormat::Format_RGBA8888);
        QVideoFrame frame(cf);
        if (frame.map(QVideoFrame::WriteOnly)) {
            const int bytesToCopy = qMin(frame.bytesPerLine(0), converted.bytesPerLine());
            const int height = converted.height();
            for (int y = 0; y < height; ++y) {
                memcpy(frame.bits(0) + y * frame.bytesPerLine(0),
                       converted.constScanLine(y),
                       static_cast<size_t>(bytesToCopy));
            }
            frame.unmap();
            m_videoSink->setVideoFrame(frame);
        }
    }

    m_frameProcessing.store(false);
}

void LibcameraCapture::captureToFile(const QString& filePath)
{
    if (isSoftwareHdrMode()) {
        startSoftwareHdrCapture(filePath);
        return;
    }

    QImage image;
    {
        QMutexLocker locker(&m_frameMutex);
        image = m_lastImage;
    }

    if (image.isNull()) {
        setError(QStringLiteral("No frame available to capture"));
        return;
    }

    QFileInfo info(filePath);
    QDir dir = info.dir();
    if (!dir.exists()) {
        dir.mkpath(QStringLiteral("."));
    }

    if (image.save(filePath)) {
        PhotoExifData exif;
        exif.make = QStringLiteral("NemoMobile");
        exif.model = m_cameraModel;
        exif.dateTime = QDateTime::currentDateTime().toString(QStringLiteral("yyyy:MM:dd HH:mm:ss"));
        ExifWriter::write(filePath, image, exif);
        Q_EMIT imageSaved(filePath);
    } else {
        setError(QStringLiteral("Failed to save image: %1").arg(filePath));
    }
}

void LibcameraCapture::startSoftwareHdrCapture(const QString& filePath)
{
    if (!m_active.load()) {
        setError(QStringLiteral("Camera is not active"));
        return;
    }
    if (m_hdrCapturePending.load()) {
        setError(QStringLiteral("HDR capture already in progress"));
        return;
    }

    {
        QMutexLocker locker(&m_frameMutex);
        // reset bracket state
    }
    m_hdrCapturePath = filePath;
    m_hdrBracketFrames.clear();
    m_hdrBracketIndex = 0;
    m_hdrBracketCount = 3;
    m_baseExposureTime = 0;
    m_baseAnalogueGain = 1.0f;
    m_hdrCapturePending.store(true);
    qDebug() << "LibcameraCapture: starting software HDR capture to" << filePath;
}

void LibcameraCapture::finishSoftwareHdrCapture()
{
    QVector<QImage> frames = m_hdrBracketFrames;
    const QString path = m_hdrCapturePath;

    m_hdrBracketFrames.clear();
    m_hdrBracketIndex = -1;
    m_hdrCapturePending.store(false);
    m_hdrCapturePath.clear();

    QImage merged = SoftwareHdr::mergeExposureFusion(frames);
    if (merged.isNull()) {
        // Fallback to last frame if merge failed
        QMutexLocker locker(&m_frameMutex);
        merged = m_lastImage;
    }

    if (merged.isNull()) {
        QMetaObject::invokeMethod(this, [this, path]() {
            setError(QStringLiteral("Software HDR capture failed: %1").arg(path));
        }, Qt::QueuedConnection);
        return;
    }

    QFileInfo info(path);
    QDir dir = info.dir();
    if (!dir.exists())
        dir.mkpath(QStringLiteral("."));

    if (merged.save(path)) {
        PhotoExifData exif;
        exif.make = QStringLiteral("NemoMobile");
        exif.model = m_cameraModel;
        exif.dateTime = QDateTime::currentDateTime().toString(QStringLiteral("yyyy:MM:dd HH:mm:ss"));
        ExifWriter::write(path, merged, exif);

        QMetaObject::invokeMethod(this, [this, path]() {
            Q_EMIT imageSaved(path);
        }, Qt::QueuedConnection);
    } else {
        QMetaObject::invokeMethod(this, [this, path]() {
            setError(QStringLiteral("Failed to save HDR image: %1").arg(path));
        }, Qt::QueuedConnection);
    }
}

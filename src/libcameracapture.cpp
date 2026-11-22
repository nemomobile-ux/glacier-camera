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
#include "hdrprocessor.h"
#include "softwarehdr.h"

#include <QColor>
#include <QCoreApplication>
#include <array>
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QFileInfo>
#include <QJsonObject>
#include <QMetaObject>
#include <QPluginLoader>
#include <QPointer>
#include <QThread>
#include <QTimer>
#include <QVideoFrame>
#include <QVideoFrameFormat>
#include <QtGlobal>

#include <libcamera/formats.h>

#include <algorithm>
#include <cstring>
#include <limits>
#include <sys/mman.h>
#include <unistd.h>

using namespace libcamera;

namespace {

static float frameMeanLuma(const QImage& image)
{
    if (image.isNull())
        return 105.0f;
    const int step = std::max(1, image.width() / 128);
    uint64_t sum = 0;
    uint32_t count = 0;
    for (int y = 0; y < image.height(); y += step) {
        const uchar* row = image.constScanLine(y);
        const int bpp = image.depth() / 8;
        if (bpp < 3)
            continue;
        for (int x = 0; x < image.width(); x += step) {
            const int idx = x * bpp;
            sum += (uint32_t(row[idx]) * 77u + uint32_t(row[idx + 1]) * 150u + uint32_t(row[idx + 2]) * 29u) >> 8;
            ++count;
        }
    }
    return count > 0 ? static_cast<float>(sum / count) : 105.0f;
}

static float frameHighlightRatio(const QImage& image)
{
    if (image.isNull())
        return 0.0f;
    const int step = std::max(1, image.width() / 128);
    uint64_t highlights = 0;
    uint64_t count = 0;
    for (int y = 0; y < image.height(); y += step) {
        const uchar* row = image.constScanLine(y);
        const int bpp = image.depth() / 8;
        if (bpp < 3)
            continue;
        for (int x = 0; x < image.width(); x += step) {
            const int idx = x * bpp;
            const uint32_t l = (uint32_t(row[idx]) * 77u + uint32_t(row[idx + 1]) * 150u + uint32_t(row[idx + 2]) * 29u) >> 8;
            if (l > 245)
                ++highlights;
            ++count;
        }
    }
    return count > 0 ? static_cast<float>(highlights) / static_cast<float>(count) : 0.0f;
}

struct FrameStats {
    float mean = 0.0f;
    float clipped = 0.0f;   // fraction near white
    float crushed = 0.0f;   // fraction near black
};

static FrameStats frameStats(const QImage& image)
{
    FrameStats s;
    if (image.isNull())
        return s;
    const int step = std::max(1, image.width() / 160);
    uint64_t sum = 0, count = 0, clipped = 0, crushed = 0;
    for (int y = 0; y < image.height(); y += step) {
        const uchar* row = image.constScanLine(y);
        const int bpp = image.depth() / 8;
        if (bpp < 3)
            continue;
        for (int x = 0; x < image.width(); x += step) {
            const int idx = x * bpp;
            const uint32_t l = (uint32_t(row[idx]) * 77u
                              + uint32_t(row[idx + 1]) * 150u
                              + uint32_t(row[idx + 2]) * 29u) >> 8;
            sum += l;
            if (l >= 250) ++clipped;
            if (l <= 5) ++crushed;
            ++count;
        }
    }
    if (count > 0) {
        s.mean = static_cast<float>(sum) / static_cast<float>(count) / 255.0f;
        s.clipped = static_cast<float>(clipped) / static_cast<float>(count);
        s.crushed = static_cast<float>(crushed) / static_cast<float>(count);
    }
    return s;
}

static void readExposureControlRange(libcamera::Camera* camera, int32_t& minExposure, int32_t& maxExposure)
{
    minExposure = 200;
    maxExposure = 125000;
    if (!camera)
        return;
    const auto& controls = camera->controls();
    const auto it = controls.find(&controls::ExposureTime);
    if (it == controls.end())
        return;
    minExposure = it->second.min().get<int32_t>();
    maxExposure = it->second.max().get<int32_t>();
    if (maxExposure < minExposure)
        maxExposure = minExposure;
}

struct ExposureBracket {
    int32_t baseExposure = 0;
    QVector<float> factors;
    bool estimated = false;
};

static ExposureBracket chooseExposureBracket(libcamera::Camera* camera,
                                             int32_t lastExposure,
                                             float avgLuma,
                                             float highlightRatio)
{
    int32_t minExposure = 200;
    int32_t maxExposure = 125000;
    if (camera) {
        const auto& controls = camera->controls();
        const auto it = controls.find(&controls::ExposureTime);
        if (it != controls.end()) {
            minExposure = it->second.min().get<int32_t>();
            maxExposure = it->second.max().get<int32_t>();
        }
    }
    if (maxExposure < minExposure)
        maxExposure = minExposure;

    // Estimate the exposure that produced the viewfinder frame. UVC cameras
    // often report the control range but omit the actual exposure from frame
    // metadata, so use the middle-low part of the range as a starting guess
    // and correct it by the measured scene brightness.
    const int64_t guessedCurrent = lastExposure > 0 ? lastExposure : maxExposure / 4;
    const float luma = avgLuma > 1.0f ? avgLuma : 105.0f;
    float brightnessScale = qBound(0.20f, 105.0f / luma, 4.0f);
    // A clipped preview underestimates scene brightness: white pixels all read
    // 255 even when the scene is much brighter. Shorten the whole bracket when
    // a significant part of the frame is clipped, otherwise the long frame
    // blows out completely and the merged whites get artifacts.
    if (highlightRatio > 0.02f)
        brightnessScale *= qBound(0.25f, 1.0f - highlightRatio * 1.5f, 1.0f);
    brightnessScale = qBound(0.15f, brightnessScale, 4.0f);
    const int64_t desired = static_cast<int64_t>(guessedCurrent * brightnessScale);

    // 0.2x / 1x / 2.5x: the short frame must be dark enough that even a bright
    // lamp is not clipped (0.4x still left clipped highlights), while the long
    // frame still recovers shadows. Clamp the base so both ends stay within
    // the sensor's control range.
    const int64_t minNormal = static_cast<int64_t>(minExposure) * 5;     // min / 0.2
    const int64_t maxNormal = static_cast<int64_t>(maxExposure) * 2 / 5; // max / 2.5
    const int64_t normal = std::max(minNormal, std::min(desired, maxNormal));

    return {
        static_cast<int32_t>(normal),
        QVector<float>{ 0.2f, 1.0f, 2.5f },
        lastExposure <= 0
    };
}

} // namespace

LibcameraCapture::LibcameraCapture(QObject* parent)
    : QObject(parent)
{
    loadHdrPlugins();
    const QByteArray modeOverride = qgetenv("GLACIER_CAMERA_HDR_MODE");
    if (!modeOverride.isEmpty())
        m_hdrMode = modeOverride.toInt();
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

bool LibcameraCapture::isHdrPlusMode() const
{
    return m_hdrMode == HdrPlusMode && m_hdrPlusProcessor != nullptr;
}

void LibcameraCapture::loadHdrPlugins()
{
    QStringList pluginDirs;
    // Explicit environment override wins. This is useful when running an
    // installed binary against a freshly built plugin from the source tree.
    const QByteArray envPluginDir = qgetenv("GLACIER_CAMERA_PLUGIN_DIR");
    if (!envPluginDir.isEmpty())
        pluginDirs << QString::fromLocal8Bit(envPluginDir).split(QLatin1Char(':'));

    // When launched from the build directory with the installed binary, prefer
    // the plugin built in that tree over the system-wide one.
    const QString cwd = QDir::currentPath();
    pluginDirs << cwd + QStringLiteral("/src/plugins/hdrplus");
    pluginDirs << cwd + QStringLiteral("/plugins/hdrplus");
    pluginDirs << QCoreApplication::applicationDirPath() + QStringLiteral("/plugins/hdrplus");
    pluginDirs << QCoreApplication::applicationDirPath() + QStringLiteral("/plugins");
    pluginDirs << QCoreApplication::applicationDirPath() + QStringLiteral("/../lib/glacier-camera/plugins");
    pluginDirs << QCoreApplication::applicationDirPath() + QStringLiteral("/../lib64/glacier-camera/plugins");
#ifdef GLACIER_CAMERA_PLUGIN_DIR
    pluginDirs << QStringLiteral(GLACIER_CAMERA_PLUGIN_DIR);
#endif

    QStringList seen;
    for (const QString& dirPath : pluginDirs) {
        QDir dir(dirPath);
        if (!dir.exists())
            continue;
        const QFileInfoList entries = dir.entryInfoList(QDir::Files);
        for (const QFileInfo& entry : entries) {
            const QString filePath = entry.absoluteFilePath();
            if (seen.contains(filePath))
                continue;
            seen.append(filePath);
            if (!QLibrary::isLibrary(filePath))
                continue;

            auto loader = std::make_shared<QPluginLoader>(filePath);
            QObject* plugin = loader->instance();
            if (!plugin) {
                qWarning() << "LibcameraCapture: failed to load plugin" << filePath << loader->errorString();
                continue;
            }

            HdrProcessor* processor = qobject_cast<HdrProcessor*>(plugin);
            if (!processor) {
                loader->unload();
                continue;
            }

            qDebug() << "LibcameraCapture: loaded HDR processor plugin" << processor->name() << "mode" << processor->modeId() << "from" << filePath;
            if (processor->modeId() == HdrPlusMode && m_hdrPlusProcessor == nullptr) {
                m_hdrPlusProcessor = processor;
                m_hdrRawProcessor = qobject_cast<HdrRawProcessor*>(plugin);
                m_hdrPlusLoader = loader;
                m_pluginLoaders.push_back(loader);
                if (m_hdrRawProcessor)
                    qDebug() << "LibcameraCapture: HDR processor supports RAW capture";
                // The first matching plugin is the preferred one. Loading more
                // copies (e.g. build tree + installed path) is only log noise.
                break;
            }
            m_pluginLoaders.push_back(std::move(loader));
        }
        if (m_hdrPlusProcessor)
            break;
    }

    if (m_hdrPlusProcessor)
        qDebug() << "LibcameraCapture: HDR+ plugin available:" << m_hdrPlusProcessor->name();
    else
        qDebug() << "LibcameraCapture: HDR+ plugin not available";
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
    m_cfaPattern = -1;
    const auto& props = m_camera->properties();
    if (auto model = props.get(libcamera::properties::Model))
        m_cameraModel = QString::fromStdString(std::string(*model));
    if (m_cameraModel.isEmpty())
        m_cameraModel = QString::fromStdString(m_camera->id());
    if (auto cfa = props.get(libcamera::properties::draft::ColorFilterArrangement))
        m_cfaPattern = static_cast<int>(*cfa);

    // Diagnostic: show which exposure controls the camera actually exposes.
    for (const auto& item : m_camera->controls()) {
        qDebug() << "Camera control:" << item.first->name().c_str()
                 << "range" << m_camera->controls().at(item.first).toString().c_str();
    }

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

    const bool useHardwareHdr = m_hdrSupported && !isSoftwareHdrMode() && !isHdrPlusMode() && m_hdrMode != SoftwareHdrMode && m_hdrMode != HdrPlusMode;
    libcamera::ControlList controls(m_camera->controls());
    if (useHardwareHdr) {
        controls.set(libcamera::controls::HdrMode, m_hdrMode);
    }

    if (m_camera->start(useHardwareHdr ? &controls : nullptr)) {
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

    const QString autoCapture = QString::fromLocal8Bit(qgetenv("GLACIER_CAMERA_AUTO_CAPTURE"));
    if (!autoCapture.isEmpty()) {
        QTimer::singleShot(2000, this, [this, autoCapture]() {
            qDebug() << "Auto capture to" << autoCapture;
            captureToFile(autoCapture);
        });
    }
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
    m_rawAvailable = false;
    m_rawStream = nullptr;

    m_config = m_camera->generateConfiguration({ StreamRole::Viewfinder, StreamRole::Raw });
    if (!m_config || m_config->size() < 1) {
        m_config = m_camera->generateConfiguration({ StreamRole::Viewfinder });
    }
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

    if (m_config->size() > 1) {
        StreamConfiguration& rawConfig = m_config->at(1);
        rawConfig.bufferCount = 4;
        // Keep raw format chosen by libcamera; just ensure a reasonable size if possible.
    }

    const libcamera::PixelFormat savedPixelFormat = streamConfig.pixelFormat;
    const libcamera::Size savedSize = streamConfig.size;

    CameraConfiguration::Status status = m_config->validate();
    if (status == CameraConfiguration::Invalid) {
        // Fall back to viewfinder-only if raw made config invalid.
        m_rawStream = nullptr;
        m_rawAvailable = false;
        m_config = m_camera->generateConfiguration({ StreamRole::Viewfinder });
        if (!m_config || m_config->empty()) {
            setError(QStringLiteral("Invalid camera configuration"));
            return false;
        }
        StreamConfiguration& vfOnly = m_config->at(0);
        vfOnly.pixelFormat = savedPixelFormat;
        vfOnly.size = savedSize;
        vfOnly.bufferCount = 4;
        status = m_config->validate();
        if (status == CameraConfiguration::Invalid) {
            setError(QStringLiteral("Invalid camera configuration"));
            return false;
        }
    }

    if (m_camera->configure(m_config.get()) < 0) {
        setError(QStringLiteral("Failed to configure camera"));
        return false;
    }

    m_stream = m_config->at(0).stream();
    m_streamSize = QSize(m_config->at(0).size.width, m_config->at(0).size.height);
    m_pixelFormat = m_config->at(0).pixelFormat;
    qDebug() << "LibcameraCapture: configured viewfinder stream" << m_streamSize << "format" << m_pixelFormat.toString().c_str()
             << "buffers" << m_config->at(0).bufferCount;

    if (m_config->size() > 1) {
        m_rawStream = m_config->at(1).stream();
        m_rawStreamSize = QSize(m_config->at(1).size.width, m_config->at(1).size.height);
        m_rawPixelFormat = m_config->at(1).pixelFormat;
        qDebug() << "LibcameraCapture: configured raw stream" << m_rawStreamSize << "format" << m_rawPixelFormat.toString().c_str();
    }

    m_allocator = std::make_unique<FrameBufferAllocator>(m_camera);
    if (m_allocator->allocate(m_stream) < 0) {
        setError(QStringLiteral("Failed to allocate viewfinder buffers"));
        return false;
    }
    if (m_rawStream && m_allocator->allocate(m_rawStream) < 0) {
        qWarning() << "LibcameraCapture: failed to allocate raw buffers, continuing without raw";
        m_rawStream = nullptr;
    }

    const auto& buffers = m_allocator->buffers(m_stream);
    const auto* rawBuffers = m_rawStream ? &m_allocator->buffers(m_rawStream) : nullptr;
    const size_t rawCount = rawBuffers ? rawBuffers->size() : 0;

    for (size_t i = 0; i < buffers.size(); ++i) {
        auto request = m_camera->createRequest();
        if (!request) {
            setError(QStringLiteral("Failed to create request"));
            return false;
        }
        if (request->addBuffer(m_stream, buffers[i].get()) < 0) {
            setError(QStringLiteral("Failed to add viewfinder buffer to request"));
            return false;
        }
        if (m_rawStream && rawBuffers && i < rawCount) {
            if (request->addBuffer(m_rawStream, (*rawBuffers)[i].get()) < 0) {
                qWarning() << "LibcameraCapture: failed to add raw buffer to request";
            }
        }
        m_requests.push_back(std::move(request));
    }

    m_rawAvailable = m_rawStream != nullptr;
    qDebug() << "LibcameraCapture: raw available" << m_rawAvailable;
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
    m_rawStream = nullptr;
    m_rawAvailable = false;
    m_hdrRawCapture.store(false);
    m_hdrRawFrames.clear();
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

    // Multi-planar NV12 stores UV in a second plane. Copy it as well so the
    // conversion below can respect the real Y/UV strides.
    QByteArray nv12UvData;
    int nv12UvStride = 0;
    if (m_pixelFormat == formats::NV12 && buffer->planes().size() > 1) {
        const FrameBuffer::Plane& uvPlane = buffer->planes()[1];
        void* uvMemory = mmap(nullptr, uvPlane.length, PROT_READ, MAP_SHARED, uvPlane.fd.get(), uvPlane.offset);
        if (uvMemory != MAP_FAILED) {
            nv12UvData = QByteArray(static_cast<const char*>(uvMemory), static_cast<int>(uvPlane.length));
            nv12UvStride = m_streamSize.height() > 1
                ? static_cast<int>(uvPlane.length / (m_streamSize.height() / 2)) : 0;
            munmap(uvMemory, uvPlane.length);
        }
    }

    // Optionally capture RAW buffer for HDR+.
    HdrRawFrame rawFrame;
    bool hasRawFrame = false;
    if (m_hdrRawCapture.load() && m_rawStream) {
        auto rawIt = request->buffers().find(m_rawStream);
        if (rawIt != request->buffers().end() && rawIt->second && !rawIt->second->planes().empty()) {
            const FrameBuffer::Plane& rawPlane = rawIt->second->planes()[0];
            void* rawMemory = mmap(nullptr, rawPlane.length, PROT_READ, MAP_SHARED, rawPlane.fd.get(), rawPlane.offset);
            if (rawMemory != MAP_FAILED) {
                rawFrame.data = QByteArray(static_cast<const char*>(rawMemory), static_cast<int>(rawPlane.length));
                rawFrame.size = m_rawStreamSize;
                rawFrame.pixelFormat = QString::fromStdString(m_rawPixelFormat.toString());
                rawFrame.stride = m_rawStreamSize.height() > 0 ? static_cast<int>(rawPlane.length / m_rawStreamSize.height()) : 0;
                // Parse bits per pixel from pixel format string (e.g. SBGGR10_CSI2P -> 10)
                {
                    QString fmt = rawFrame.pixelFormat;
                    int bits = 0;
                    for (int i = 0; i < fmt.size(); ++i) {
                        if (fmt[i].isDigit()) {
                            int j = i;
                            while (j < fmt.size() && fmt[j].isDigit()) ++j;
                            bits = fmt.mid(i, j - i).toInt();
                            break;
                        }
                    }
                    rawFrame.bitsPerPixel = bits > 0 ? bits : 16;
                    const int wl = (rawFrame.bitsPerPixel >= 16) ? 65535 : ((1 << rawFrame.bitsPerPixel) - 1);
                    rawFrame.whiteLevel = wl;
                    for (int i = 0; i < 4; ++i)
                        rawFrame.whiteLevels[i] = wl;
                }
                munmap(rawMemory, rawPlane.length);

                const libcamera::ControlList& md = request->metadata();
                if (const auto ag = md.get(libcamera::controls::AnalogueGain))
                    rawFrame.analogueGain = *ag;
                if (const auto dg = md.get(libcamera::controls::DigitalGain))
                    rawFrame.digitalGain = *dg;
                if (const auto et = md.get(libcamera::controls::ExposureTime))
                    rawFrame.exposureTime = *et;
                if (const auto cg = md.get(libcamera::controls::ColourGains)) {
                    rawFrame.colourGainsR = (*cg)[0];
                    rawFrame.colourGainsB = (*cg)[1];
                }
                if (const auto ccm = md.get(libcamera::controls::ColourCorrectionMatrix)) {
                    for (size_t i = 0; i < 9 && i < ccm->size(); ++i)
                        rawFrame.colourCorrectionMatrix[i] = (*ccm)[i];
                }
                if (const auto bl = md.get(libcamera::controls::SensorBlackLevels)) {
                    if (!bl->empty()) {
                        rawFrame.blackLevel = (*bl)[0];
                        for (size_t i = 0; i < 4 && i < bl->size(); ++i)
                            rawFrame.blackLevels[i] = (*bl)[i];
                    }
                }
                rawFrame.cfaPattern = m_cfaPattern;
                for (int i = 0; i < 4; ++i)
                    rawFrame.whiteLevels[i] = rawFrame.whiteLevel;
                hasRawFrame = !rawFrame.data.isEmpty();
            }
        }
    }

    // Requeue buffer as soon as possible to keep the pipeline flowing
    request->reuse(Request::ReuseBuffers);
    request->controls().clear();

    // Both HDR modes capture an adaptive dark/normal/bright bracket. A control
    // set here affects a frame SAMPLE_DELAY completions later, so the first
    // probe is only sampled after that delay.
    if (m_hdrCapturePending.load() && m_bracketPhase != LibcameraCapture::BracketPhase::Finished) {
        const auto& camControls = m_camera->controls();
        const bool hasExposure = camControls.find(&libcamera::controls::ExposureTime) != camControls.end();
        const bool hasGain = camControls.find(&libcamera::controls::AnalogueGain) != camControls.end();
        const bool hasAe = camControls.find(&libcamera::controls::AeEnable) != camControls.end();
        const char* modeName = isSoftwareHdrMode() ? "Software HDR" : "HDR+";

        if (hasAe)
            request->controls().set(libcamera::controls::AeEnable, false);

        if (hasExposure && m_baseExposureTime > 0) {
            const int64_t requested = static_cast<int64_t>(m_baseExposureTime * m_probeLevel);
            const int64_t bounded = std::max<int64_t>(m_ctrlMinExposure,
                                  std::min(requested, static_cast<int64_t>(m_ctrlMaxExposure)));
            const int32_t exposure = static_cast<int32_t>(bounded);
            request->controls().set(libcamera::controls::ExposureTime, exposure);
            m_lastAppliedLevel = static_cast<double>(exposure) / m_baseExposureTime;
        } else if (hasGain && m_baseAnalogueGain > 0.0f) {
            const float gain = m_baseAnalogueGain * static_cast<float>(m_probeLevel);
            request->controls().set(libcamera::controls::AnalogueGain, gain);
            m_lastAppliedLevel = m_probeLevel;
        } else {
            m_lastAppliedLevel = m_probeLevel;
            qDebug() << modeName << "control: camera exposes neither ExposureTime nor Gain; frames cannot be bridged";
        }
        if (m_sampleCountdown == 0) {
            qDebug() << modeName << "probe: level" << m_probeLevel << "applied" << m_lastAppliedLevel
                     << "phase" << static_cast<int>(m_bracketPhase) << "index" << m_hdrBracketIndex;
        }
    } else if (isSoftwareHdrMode() || m_hdrMode == HdrPlusMode) {
        // Restore AE when not in burst capture
        const auto& camControls = m_camera->controls();
        if (camControls.find(&libcamera::controls::AeEnable) != camControls.end())
            request->controls().set(libcamera::controls::AeEnable, true);
    }

    m_camera->queueRequest(request);

    const QSize size = m_streamSize;
    const PixelFormat format = m_pixelFormat;

    // Track current gain/exposure for scene-adaptive HDR+ even outside bracket capture.
    if (const auto ag = request->metadata().get(libcamera::controls::AnalogueGain))
        m_lastAnalogueGain = *ag;
    if (const auto et = request->metadata().get(libcamera::controls::ExposureTime))
        m_lastExposureTime = *et;

    // Capture metadata for software HDR bracketing
    bool collectHdrFrame = false;
    int hdrBracketStep = -1;
    if (m_hdrCapturePending.load() && m_bracketPhase != LibcameraCapture::BracketPhase::Finished) {
        const libcamera::ControlList& metadata = request->metadata();
        if (const auto ag = metadata.get(libcamera::controls::AnalogueGain))
            m_lastAnalogueGain = *ag;
        if (m_baseExposureTime == 0) {
            const auto exp = metadata.get(libcamera::controls::ExposureTime);
            if (exp)
                m_baseExposureTime = *exp;

            const auto gain = metadata.get(libcamera::controls::AnalogueGain);
            if (gain)
                m_baseAnalogueGain = *gain;

            if (m_baseExposureTime <= 0)
                m_baseExposureTime = 0; // unknown exposure: leave AE handling to camera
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
        const int rowStride = std::max(width * 2, bytesPerLine);
        QImage rgbaImage(size, QImage::Format_RGBA8888);
        for (int j = 0; j < height; ++j) {
            const uchar* row = src + j * rowStride;
            uchar* dst = rgbaImage.scanLine(j);
            for (int i = 0; i < width; i += 2) {
                int y0, u, y1, v;
                if (yuyv) {
                    y0 = row[i * 2 + 0];
                    u = row[i * 2 + 1] - 128;
                    y1 = row[i * 2 + 2];
                    v = row[i * 2 + 3] - 128;
                } else {
                    u = row[i * 2 + 0] - 128;
                    y0 = row[i * 2 + 1];
                    v = row[i * 2 + 2] - 128;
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
        const int width = size.width();
        const int height = size.height();
        int yStride = bytesPerLine;
        // Single-plane NV12 reports (Y + UV/2) bytes per row in bytesPerLine.
        if (nv12UvData.isEmpty() && yStride > width)
            yStride = (yStride * 2) / 3;
        yStride = std::max(yStride, width);
        const int uvStride = nv12UvData.isEmpty() ? yStride : std::max(nv12UvStride, width);
        const uchar* y = reinterpret_cast<const uchar*>(data.constData());
        const uchar* uv = reinterpret_cast<const uchar*>(
            nv12UvData.isEmpty() ? data.constData() + static_cast<int>(yStride) * height : nv12UvData.constData());
        QImage rgbaImage(size, QImage::Format_RGBA8888);
        for (int j = 0; j < height; ++j) {
            uchar* dst = rgbaImage.scanLine(j);
            for (int i = 0; i < width; ++i) {
                int yIndex = j * yStride + i;
                int uvIndex = (j / 2) * uvStride + (i & ~1);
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

    if (collectHdrFrame && m_bracketPhase != LibcameraCapture::BracketPhase::Finished) {
        const char* modeName = isSoftwareHdrMode() ? "Software HDR" : "HDR+";
        // A control set at completion N reaches the frame at N+3 or N+4. Hold
        // each probe level for SAMPLE_DELAY completions, then judge that frame.
        // We only change the level at sample points, so the level used by the
        // sample is the one the state machine decided SAMPLE_DELAY frames ago.
        constexpr int SAMPLE_DELAY = 4;
        constexpr int MAX_PROBES = 5;
        constexpr float CLIP_LIMIT = 0.003f;   // 0.3% near-white pixels
        constexpr float CRUSH_LIMIT = 0.003f;  // 0.3% near-black pixels
        // Do not chase a single clipping lamp down to a nearly black frame.
        constexpr double DARK_FLOOR = 0.125;   // dark frame >= base / 8
        constexpr double BRIGHT_CEIL = 4.0;    // bright frame <= base * 4

        if (m_sampleCountdown > 0) {
            m_sampleCountdown--;
            m_hdrSkippedFrames.append(image);
        } else {
            const double level = m_probeLevel;
            const FrameStats st = frameStats(image);
            bool accept = false;
            bool finished = false;
            const double minLevel = std::max(DARK_FLOOR,
                static_cast<double>(m_ctrlMinExposure) / std::max(1, m_baseExposureTime));
            const double maxLevel = std::min(BRIGHT_CEIL,
                static_cast<double>(m_ctrlMaxExposure) / std::max(1, m_baseExposureTime));

            switch (m_bracketPhase) {
            case BracketPhase::Dark:
                // Darken until the highlight is no longer clipped.
                if (st.clipped > CLIP_LIMIT && level > minLevel + 1e-6 && m_probeStep < MAX_PROBES) {
                    m_probeLevel = std::max(minLevel, level * 0.5);
                    m_probeStep++;
                    qDebug() << modeName << "dark probe rejected: clipped" << st.clipped
                             << "next level" << m_probeLevel;
                } else {
                    accept = true;
                    m_bracketPhase = BracketPhase::Normal;
                    m_probeLevel = 1.0;
                    m_probeStep = 0;
                    qDebug() << modeName << "dark frame accepted at level" << level
                             << "clipped" << st.clipped;
                }
                break;
            case BracketPhase::Normal:
                // The normal frame uses the AE-estimated base exposure.
                accept = true;
                m_bracketPhase = BracketPhase::Bright;
                m_probeLevel = 2.0;
                m_probeStep = 0;
                qDebug() << modeName << "normal frame accepted at level" << level
                         << "mean" << st.mean;
                break;
            case BracketPhase::Bright:
                // Brighten until shadows are no longer crushed.
                if (st.crushed > CRUSH_LIMIT && level < maxLevel - 1e-6 && m_probeStep < MAX_PROBES) {
                    m_probeLevel = std::min(maxLevel, level * 2.0);
                    m_probeStep++;
                    qDebug() << modeName << "bright probe rejected: crushed" << st.crushed
                             << "next level" << m_probeLevel;
                } else {
                    accept = true;
                    m_bracketPhase = BracketPhase::Finished;
                    finished = true;
                    qDebug() << modeName << "bright frame accepted at level" << level
                             << "crushed" << st.crushed;
                }
                break;
            case BracketPhase::Finished:
                break;
            }

            if (accept) {
                m_hdrBracketFrames.append(image);
                m_frameLevels.append(level);
                if (m_hdrRawCapture.load() && hasRawFrame)
                    m_hdrRawFrames.append(rawFrame);
                qDebug() << modeName << "bracket frame" << m_hdrBracketFrames.size()
                         << "level" << level << "mean" << st.mean
                         << "clipped" << st.clipped << "crushed" << st.crushed;
            } else {
                m_hdrSkippedFrames.append(image);
            }
            if (!finished)
                m_sampleCountdown = SAMPLE_DELAY;
        }
        m_hdrBracketIndex++;

        if (m_bracketPhase == BracketPhase::Finished && !m_hdrBracketFrames.isEmpty()) {
            // Convert absolute probe levels to exposure factors relative to
            // the normal frame so the plugin can normalize radiance correctly.
            if (m_frameLevels.size() == 3 && m_frameLevels[1] > 0.0) {
                m_hdrExposureFactors.clear();
                for (double l : m_frameLevels)
                    m_hdrExposureFactors.append(static_cast<float>(l / m_frameLevels[1]));
            }
            qDebug() << modeName << "adaptive bracket factors" << m_hdrExposureFactors;
            if (m_hdrMode == HdrPlusMode)
                finishHdrPlusCapture();
            else
                finishSoftwareHdrCapture();
        }
    }

    QMetaObject::invokeMethod(this, [self, image]() {
        if (!self.isNull())
            self->presentFrame(image); }, Qt::QueuedConnection);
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
    // Debug/testing override: QML may set the mode after construction, so
    // apply the environment override again at capture time.
    const QByteArray modeOverride = qgetenv("GLACIER_CAMERA_HDR_MODE");
    if (!modeOverride.isEmpty())
        m_hdrMode = modeOverride.toInt();

    if (isHdrPlusMode()) {
        startHdrPlusCapture(filePath);
        return;
    }

    if (m_hdrMode == HdrPlusMode && !m_hdrPlusProcessor) {
        qWarning() << "LibcameraCapture: HDR+ mode requested but plugin is not available, falling back to normal capture";
    }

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
    if (m_hdrCapturePending.load() || m_processing.load()) {
        setError(QStringLiteral("HDR capture already in progress"));
        return;
    }

    float avgLuma = 105.0f;
    float highlightRatio = 0.0f;
    {
        QMutexLocker locker(&m_frameMutex);
        avgLuma = frameMeanLuma(m_lastImage);
        highlightRatio = frameHighlightRatio(m_lastImage);
    }
    m_hdrCapturePath = filePath;
    m_hdrBracketFrames.clear();
    m_hdrBracketIndex = 0;
    m_hdrSkippedFrames.clear();
    m_frameLevels.clear();
    readExposureControlRange(m_camera.get(), m_ctrlMinExposure, m_ctrlMaxExposure);
    m_bracketPhase = BracketPhase::Dark;
    m_probeLevel = 1.0;
    m_lastAppliedLevel = 0.0;
    m_probeStep = 0;
    m_sampleCountdown = 4;
    m_hdrRawCapture.store(false);
    m_hdrRawFrames.clear();

    const ExposureBracket bracket = chooseExposureBracket(m_camera.get(), m_lastExposureTime, avgLuma, highlightRatio);
    m_hdrExposureEstimated = bracket.estimated;
    m_baseExposureTime = bracket.baseExposure;
    m_hdrExposureFactors = bracket.factors;
    m_baseAnalogueGain = m_lastAnalogueGain > 0.0f ? m_lastAnalogueGain : 1.0f;
    m_hdrCapturePending.store(true);
    qDebug() << "LibcameraCapture: starting software HDR capture to" << filePath
             << "adaptive bracket, base" << m_baseExposureTime
             << "initial factors" << m_hdrExposureFactors;
}

void LibcameraCapture::startHdrPlusCapture(const QString& filePath)
{
    if (!m_active.load()) {
        setError(QStringLiteral("Camera is not active"));
        return;
    }
    if (m_hdrCapturePending.load() || m_processing.load()) {
        setError(QStringLiteral("HDR capture already in progress"));
        return;
    }
    if (!m_hdrPlusProcessor) {
        setError(QStringLiteral("HDR+ plugin is not available"));
        return;
    }

    m_hdrCapturePath = filePath;
    m_hdrBracketFrames.clear();
    m_hdrRawFrames.clear();
    m_hdrSkippedFrames.clear();
    m_hdrBracketIndex = 0;

    // Scene-adaptive capture strategy: estimate brightness/highlights from last frame.
    float avgLuma = 128.0f;
    float highlightRatio = 0.0f;
    {
        QMutexLocker locker(&m_frameMutex);
        if (!m_lastImage.isNull()) {
            const QImage& img = m_lastImage;
            const int step = std::max(1, img.width() / 128);
            uint64_t sum = 0;
            uint32_t count = 0;
            uint32_t highlights = 0;
            for (int y = 0; y < img.height(); y += step) {
                const uchar* row = img.constScanLine(y);
                const int bpp = img.depth() / 8;
                if (bpp < 3)
                    continue;
                for (int x = 0; x < img.width(); x += step) {
                    const int idx = x * bpp;
                    const uchar r = row[idx + 0];
                    const uchar g = row[idx + 1];
                    const uchar b = row[idx + 2];
                    const uint32_t l = (uint32_t(r) * 77u + uint32_t(g) * 150u + uint32_t(b) * 29u) >> 8;
                    sum += l;
                    ++count;
                    if (l > 245)
                        ++highlights;
                }
            }
            if (count > 0) {
                avgLuma = static_cast<float>(sum) / static_cast<float>(count);
                highlightRatio = static_cast<float>(highlights) / static_cast<float>(count);
            }
        }
    }
    m_hdrSceneHighlightRatio = highlightRatio;

    const float ag = m_lastAnalogueGain > 0.0f ? m_lastAnalogueGain : 1.0f;

    // HDR+ is an adaptive three-frame bracket: the short exposure is darkened
    // until clipping disappears, the normal frame uses the AE estimate, and
    // the long exposure is brightened until shadows are no longer crushed.
    const ExposureBracket bracket = chooseExposureBracket(m_camera.get(), m_lastExposureTime, avgLuma, highlightRatio);
    m_hdrExposureEstimated = bracket.estimated;
    m_baseExposureTime = bracket.baseExposure;
    m_hdrExposureFactors = bracket.factors;
    m_baseAnalogueGain = m_lastAnalogueGain > 0.0f ? m_lastAnalogueGain : 1.0f;
    m_hdrPreCaptureLuma = avgLuma;
    m_frameLevels.clear();
    m_bracketPhase = BracketPhase::Dark;
    m_probeLevel = 1.0;
    m_lastAppliedLevel = 0.0;
    m_probeStep = 0;
    m_sampleCountdown = 4;
    m_hdrRawCapture.store(m_rawAvailable && m_hdrRawProcessor != nullptr);
    m_hdrCapturePending.store(true);
    qDebug() << "HDR+ start: lastExposure" << m_lastExposureTime << "baseExposure" << m_baseExposureTime
             << "factors" << m_hdrExposureFactors << "lastGain" << m_lastAnalogueGain
             << "preCaptureLuma" << m_hdrPreCaptureLuma << "highlightRatio" << highlightRatio;
    qDebug() << "LibcameraCapture: starting HDR+ bracket capture to" << filePath
             << "raw" << m_hdrRawCapture.load()
             << "adaptive 3-frame bracket"
             << "ag" << ag
             << "avgLuma" << avgLuma
             << "highlightRatio" << highlightRatio;
}

void LibcameraCapture::finishSoftwareHdrCapture()
{
    qDebug() << "LibcameraCapture: finishing software HDR capture, frames" << m_hdrBracketFrames.size()
             << "skipped" << m_hdrSkippedFrames.size();
    QVector<QImage> frames = m_hdrBracketFrames;
    QVector<QImage> skippedFrames = m_hdrSkippedFrames;
    const QString path = m_hdrCapturePath;

    m_hdrBracketFrames.clear();
    m_hdrSkippedFrames.clear();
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
        QMetaObject::invokeMethod(this, [this, path]() { setError(QStringLiteral("Software HDR capture failed: %1").arg(path)); }, Qt::QueuedConnection);
        return;
    }

    QFileInfo info(path);
    QDir dir = info.dir();
    if (!dir.exists())
        dir.mkpath(QStringLiteral("."));

    // Save every input frame and an annotated map showing which frame
    // contributed most to each pixel of the merged result.
    QDir debugDir(dir);
    debugDir.mkpath(QStringLiteral("hdr_debug"));
    const QString debugPath = debugDir.absoluteFilePath(QStringLiteral("hdr_debug"));
    qDebug() << "Software HDR debug dir:" << debugPath << "frames:" << frames.size();
    if (!debugDir.exists(QStringLiteral("hdr_debug")))
        debugDir.mkpath(QStringLiteral("hdr_debug"));
    for (int i = 0; i < skippedFrames.size(); ++i)
        skippedFrames[i].save(debugPath + QStringLiteral("/settling_%1.png").arg(i, 2, 10, QChar('0')));
    for (int i = 0; i < frames.size(); ++i) {
        const QString framePath = debugPath + QStringLiteral("/frame_%1.png").arg(i, 2, 10, QChar('0'));
        const bool ok = frames[i].save(framePath);
        qDebug() << "save frame" << i << framePath << ok;
    }

    if (!frames.isEmpty() && merged.size() == frames.first().size()) {
        QImage annotated(merged.size(), QImage::Format_RGBA8888);
        annotated.fill(Qt::black);
        static const QColor frameColors[4] = {
            QColor(220, 60, 60), QColor(60, 180, 60),
            QColor(60, 100, 220), QColor(220, 180, 60)
        };
        for (int y = 0; y < merged.height(); ++y) {
            uchar* dst = annotated.scanLine(y);
            const uchar* mrow = merged.constScanLine(y);
            for (int x = 0; x < merged.width(); ++x) {
                int bestIndex = 0;
                float bestWeight = -1.0f;
                for (int i = 0; i < frames.size(); ++i) {
                    const uchar* p = frames[i].constScanLine(y) + x * 4;
                    const float w = SoftwareHdr::wellExposedness(p[0] / 255.0f, p[1] / 255.0f, p[2] / 255.0f);
                    if (w > bestWeight) {
                        bestWeight = w;
                        bestIndex = i;
                    }
                }
                const QColor& c = frameColors[bestIndex % 4];
                // Blend the merged image with a color tint for the dominant frame.
                dst[x * 4 + 0] = static_cast<uchar>((mrow[x * 4 + 0] * 0.65f) + (c.red() * 0.35f));
                dst[x * 4 + 1] = static_cast<uchar>((mrow[x * 4 + 1] * 0.65f) + (c.green() * 0.35f));
                dst[x * 4 + 2] = static_cast<uchar>((mrow[x * 4 + 2] * 0.65f) + (c.blue() * 0.35f));
                dst[x * 4 + 3] = 255;
            }
        }
        annotated.save(debugPath + QStringLiteral("/merged_annotated.png"));
    }

    merged.save(debugPath + QStringLiteral("/merged.png"));

    if (merged.save(path)) {
        PhotoExifData exif;
        exif.make = QStringLiteral("NemoMobile");
        exif.model = m_cameraModel;
        exif.dateTime = QDateTime::currentDateTime().toString(QStringLiteral("yyyy:MM:dd HH:mm:ss"));
        ExifWriter::write(path, merged, exif);

        QMetaObject::invokeMethod(this, [this, path]() { Q_EMIT imageSaved(path); }, Qt::QueuedConnection);
    } else {
        QMetaObject::invokeMethod(this, [this, path]() { setError(QStringLiteral("Failed to save HDR image: %1").arg(path)); }, Qt::QueuedConnection);
    }
}

void LibcameraCapture::finishHdrPlusCapture()
{
    QVector<QImage> frames = m_hdrBracketFrames;
    QVector<HdrRawFrame> rawFrames = m_hdrRawFrames;
    QVector<QImage> skippedFrames = m_hdrSkippedFrames;
    const QString path = m_hdrCapturePath;
    const QVector<float> exposureFactors = m_hdrExposureFactors;
    const QByteArray debugDirOverride = qgetenv("GLACIER_CAMERA_DEBUG_DIR");
    HdrProcessor* processor = m_hdrPlusProcessor;
    HdrRawProcessor* rawProcessor = m_hdrRawProcessor;
    // Keep the plugin loaded while the worker thread uses its interfaces, even
    // if the capture object is destroyed while processing is in flight.
    std::shared_ptr<QPluginLoader> pluginLoader = m_hdrPlusLoader;
    const QString cameraModel = m_cameraModel;
    const bool rawCapture = m_hdrRawCapture.load();

    m_hdrBracketFrames.clear();
    m_hdrRawFrames.clear();
    m_hdrSkippedFrames.clear();
    m_hdrBracketIndex = -1;
    m_hdrCapturePending.store(false);
    m_hdrRawCapture.store(false);
    m_hdrCapturePath.clear();

    if (!m_processing.exchange(true))
        Q_EMIT processingChanged();

    QPointer<LibcameraCapture> self(this);
    QThread* thread = QThread::create([self, frames, rawFrames, skippedFrames, path, exposureFactors, debugDirOverride, processor, rawProcessor, pluginLoader, cameraModel, rawCapture]() {
        qDebug() << "LibcameraCapture: finishing HDR+ capture, frames" << frames.size()
                 << "skipped" << skippedFrames.size() << "raw" << rawFrames.size()
                 << "factors" << exposureFactors;
        QImage merged;
        // The bracket-aware RGB path is preferred: it knows the exposure of
        // every frame. RAW processing remains a fallback for plugins/cameras
        // without bracket support.
        if (processor && exposureFactors.size() == 3) {
            qDebug() << "LibcameraCapture: processing HDR+ exposure bracket";
            merged = processor->processBracket(frames, exposureFactors);
        }
        if (merged.isNull() && rawCapture && rawProcessor && !rawFrames.isEmpty()) {
            qDebug() << "LibcameraCapture: processing HDR+ RAW burst, frames" << rawFrames.size();
            merged = rawProcessor->processRaw(rawFrames);
        }
        if (merged.isNull() && processor)
            merged = processor->process(frames);
        qDebug() << "LibcameraCapture: HDR+ merged null" << merged.isNull();

        if (merged.isNull() && !self.isNull()) {
            QMutexLocker locker(&self->m_frameMutex);
            merged = self->m_lastImage;
        }

        bool saved = false;
        QString error;
        if (merged.isNull()) {
            error = QStringLiteral("HDR+ capture failed: %1").arg(path);
        } else {
            QFileInfo info(path);
            QDir dir = info.dir();
            if (!dir.exists())
                dir.mkpath(QStringLiteral("."));

            // Save HDR+ input frames and merged result for debugging. By default
            // this is <photo directory>/hdr_debug; env override is available for
            // automated tests.
            QDir debugBase = debugDirOverride.isEmpty() ? dir : QDir(QString::fromLocal8Bit(debugDirOverride));
            debugBase.mkpath(QStringLiteral("hdr_debug"));
            const QString debugPath = debugBase.absoluteFilePath(QStringLiteral("hdr_debug"));
            qDebug() << "HDR+ debug dir:" << debugPath;
            // Remove stale files from earlier captures so the directory always
            // describes the current bracket only.
            QDir debugFiles(debugPath);
            const QStringList stale = debugFiles.entryList(
                QStringList{ QStringLiteral("frame_*.png"), QStringLiteral("settling_*.png"), QStringLiteral("merged.png") },
                QDir::Files);
            for (const QString& name : stale)
                debugFiles.remove(name);
            for (int i = 0; i < skippedFrames.size(); ++i)
                skippedFrames[i].save(debugPath + QStringLiteral("/settling_%1.png").arg(i, 2, 10, QChar('0')));
            for (int i = 0; i < frames.size(); ++i)
                frames[i].save(debugPath + QStringLiteral("/frame_%1.png").arg(i, 2, 10, QChar('0')));
            merged.save(debugPath + QStringLiteral("/merged.png"));

            if (merged.save(path)) {
                PhotoExifData exif;
                exif.make = QStringLiteral("NemoMobile");
                exif.model = cameraModel;
                exif.dateTime = QDateTime::currentDateTime().toString(QStringLiteral("yyyy:MM:dd HH:mm:ss"));
                ExifWriter::write(path, merged, exif);
                saved = true;
            } else {
                error = QStringLiteral("Failed to save HDR+ image: %1").arg(path);
            }
        }

        if (!self.isNull()) {
            QMetaObject::invokeMethod(self.data(), [self, saved, path, error]() {
                if (self.isNull())
                    return;
                if (self->m_processing.exchange(false))
                    Q_EMIT self->processingChanged();
                if (saved)
                    Q_EMIT self->imageSaved(path);
                else
                    self->setError(error); }, Qt::QueuedConnection);
        }
    });
    QObject::connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    thread->start();
}

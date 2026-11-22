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

#ifndef HDRPROCESSOR_H
#define HDRPROCESSOR_H

#include <QByteArray>
#include <QImage>
#include <QSize>
#include <QString>
#include <QVector>
#include <QtPlugin>

#include <cstdint>

struct HdrRawFrame {
    QByteArray data;
    QSize size;
    QString pixelFormat; // libcamera pixel format name
    int stride = 0;
    int bitsPerPixel = 0;
    int blackLevel = 0;
    int blackLevels[4] = { 0, 0, 0, 0 }; // sensor order as reported
    int whiteLevel = 65535;
    int whiteLevels[4] = { 65535, 65535, 65535, 65535 };
    int cfaPattern = -1; // libcamera ColorFilterArrangement
    float colourCorrectionMatrix[9] = {
        1.f, 0.f, 0.f,
        0.f, 1.f, 0.f,
        0.f, 0.f, 1.f
    };
    float analogueGain = 1.0f;
    float digitalGain = 1.0f;
    int32_t exposureTime = 0;
    float colourGainsR = 1.0f;
    float colourGainsB = 1.0f;
    // Optional calibrated noise model: var = A * signal + B, in raw DN^2.
    // Per-Bayer-phase [ (y&1)*2+(x&1) ]; scalar A/B used as fallback.
    float noiseModelA = 0.0f;
    float noiseModelB = 0.0f;
    float noiseModelACh[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    float noiseModelBCh[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
};

class HdrProcessor {
public:
    virtual ~HdrProcessor() = default;

    // Human-readable name shown in UI/logs.
    virtual QString name() const = 0;

    // Numeric mode id exposed to QML/settings. Use a unique value (e.g. 200).
    virtual int modeId() const = 0;

    // Merge/denoise a burst of frames. Frames are expected to be the same size.
    // Implementations may return a null image on failure.
    virtual QImage process(const QVector<QImage>& frames) const = 0;

    // Merge an explicit exposure bracket. exposureFactors[i] is the exposure
    // multiplier used for frames[i] (e.g. 0.5, 1.0, 2.0). The default falls
    // back to the generic burst path for plugins that do not implement it.
    virtual QImage processBracket(const QVector<QImage>& frames,
                                  const QVector<float>& exposureFactors) const
    {
        Q_UNUSED(exposureFactors);
        return process(frames);
    }
};

#define HdrProcessor_iid "org.nemomobile.glacier-camera.HdrProcessor/1.1"
Q_DECLARE_INTERFACE(HdrProcessor, HdrProcessor_iid)

class HdrRawProcessor {
public:
    virtual ~HdrRawProcessor() = default;

    // Process RAW burst frames. Returns RGB image or null on failure/unsupported format.
    virtual QImage processRaw(const QVector<HdrRawFrame>& frames) const = 0;
};

#define HdrRawProcessor_iid "org.nemomobile.glacier-camera.HdrRawProcessor/1.0"
Q_DECLARE_INTERFACE(HdrRawProcessor, HdrRawProcessor_iid)

#endif // HDRPROCESSOR_H

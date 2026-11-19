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

#include "softwarehdr.h"

#include <QtGlobal>
#include <cmath>

float SoftwareHdr::wellExposedness(float r, float g, float b)
{
    // Mertens-like well-exposedness term (Gaussian around mid-gray), per channel.
    const float sigma = 0.2f;
    const float inv2sigma2 = 1.0f / (2.0f * sigma * sigma);
    auto w = [inv2sigma2](float c) -> float {
        const float d = c - 0.5f;
        return std::exp(-(d * d) * inv2sigma2);
    };
    return w(r) * w(g) * w(b);
}

QImage SoftwareHdr::mergeExposureFusion(const QVector<QImage>& images)
{
    QVector<QImage> valid;
    valid.reserve(images.size());
    for (const QImage& img : images) {
        if (!img.isNull())
            valid.append(img);
    }

    if (valid.isEmpty())
        return QImage();
    if (valid.size() == 1)
        return valid.first();

    const QSize size = valid.first().size();
    QVector<QImage> converted;
    converted.reserve(valid.size());
    for (const QImage& img : valid) {
        QImage c = img;
        if (c.size() != size)
            c = c.scaled(size, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
        if (c.format() != QImage::Format_RGBA8888)
            c = c.convertToFormat(QImage::Format_RGBA8888);
        converted.append(c);
    }

    QImage result(size, QImage::Format_RGBA8888);
    result.fill(Qt::black);

    const int width = size.width();
    const int height = size.height();
    const int count = converted.size();

    for (int y = 0; y < height; ++y) {
        const uchar* srcPtrs[8]; // small fixed stack for common bracket counts
        QVector<const uchar*> dynPtrs;
        const uchar** rows = nullptr;
        if (count <= 8) {
            for (int i = 0; i < count; ++i)
                srcPtrs[i] = converted[i].constScanLine(y);
            rows = srcPtrs;
        } else {
            dynPtrs.resize(count);
            for (int i = 0; i < count; ++i)
                dynPtrs[i] = converted[i].constScanLine(y);
            rows = dynPtrs.data();
        }

        uchar* dst = result.scanLine(y);
        for (int x = 0; x < width; ++x) {
            float sumR = 0.0f, sumG = 0.0f, sumB = 0.0f, sumW = 0.0f;
            for (int i = 0; i < count; ++i) {
                const uchar* p = rows[i] + x * 4;
                const float r = p[0] / 255.0f;
                const float g = p[1] / 255.0f;
                const float b = p[2] / 255.0f;
                const float w = wellExposedness(r, g, b) + 1e-6f; // avoid zero weights
                sumR += w * r;
                sumG += w * g;
                sumB += w * b;
                sumW += w;
            }

            if (sumW <= 0.0f)
                sumW = 1.0f;

            const int r = qBound(0, static_cast<int>((sumR / sumW) * 255.0f + 0.5f), 255);
            const int g = qBound(0, static_cast<int>((sumG / sumW) * 255.0f + 0.5f), 255);
            const int b = qBound(0, static_cast<int>((sumB / sumW) * 255.0f + 0.5f), 255);
            dst[x * 4 + 0] = static_cast<uchar>(r);
            dst[x * 4 + 1] = static_cast<uchar>(g);
            dst[x * 4 + 2] = static_cast<uchar>(b);
            dst[x * 4 + 3] = 255;
        }
    }

    return result;
}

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

#ifndef RAWPIPELINE_H
#define RAWPIPELINE_H

#include "../../hdrprocessor.h"

#include <QImage>
#include <QVector>

#include <cstdint>
#include <vector>

struct RawOffset {
    float dx = 0.0f;
    float dy = 0.0f;
};

struct RawTileGrid {
    int tileSize = 64;
    int cols = 0;
    int rows = 0;
    std::vector<RawOffset> offsets; // rows * cols
    std::vector<float> motion; // rows * cols
};

class RawPipeline {
public:
    QImage processBurst(const QVector<HdrRawFrame>& frames, int scale = 1) const;

    QImage demosaic(const HdrRawFrame& frame) const;
    HdrRawFrame mergeFrames(const QVector<HdrRawFrame>& frames, const QVector<RawTileGrid>& grids, int referenceIndex) const;
    HdrRawFrame mergeFramesDftWiener(const QVector<HdrRawFrame>& frames, const QVector<RawTileGrid>& grids, int referenceIndex) const;

    RawTileGrid estimateTileOffsets(const QImage& reference, const QImage& frame, RawOffset global, int maxShift) const;
    RawOffset estimateGlobalTranslation(const QImage& reference, const QImage& frame, int maxShift) const;
    RawTileGrid estimateTileOffsetsRaw(const HdrRawFrame& reference, const HdrRawFrame& frame, RawOffset global, int maxShift) const;
    RawOffset estimateGlobalTranslationRaw(const HdrRawFrame& reference, const HdrRawFrame& frame, int maxShift) const;

    static RawOffset offsetForPixel(const RawTileGrid& grid, int x, int y);
    static float motionForPixel(const RawTileGrid& grid, int x, int y);

    static int parseBitsPerPixel(const QString& fmt);
    static bool isPackedFormat(const QString& fmt);
    static int readPackedSample(const uchar* row, int x, int bpp);

private:
    enum class BayerPattern {
        RGGB,
        BGGR,
        GRBG,
        GBRG,
        Unknown
    };

    static BayerPattern parseBayerPattern(const QString& fmt, int cfaPattern);
    static float blackFor(const HdrRawFrame& frame, int x, int y);
    static float whiteFor(const HdrRawFrame& frame, int x, int y);
};

#endif // RAWPIPELINE_H

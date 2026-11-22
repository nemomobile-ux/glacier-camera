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

#include "hdrplusprocessor.h"
#include "rawpipeline.h"

#include <QDebug>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStandardPaths>
#include <QtGlobal>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

namespace {

struct Offset {
    int dx = 0;
    int dy = 0;
};

static QVector<QImage> normalizeFrames(const QVector<QImage>& frames, QSize& outSize)
{
    QVector<QImage> normalized;
    normalized.reserve(frames.size());
    for (const QImage& frame : frames) {
        if (frame.isNull())
            continue;
        if (outSize.isEmpty())
            outSize = frame.size();
        QImage img = frame;
        if (img.size() != outSize)
            img = img.scaled(outSize, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
        if (img.format() != QImage::Format_RGBA8888)
            img = img.convertToFormat(QImage::Format_RGBA8888);
        normalized.append(img);
    }
    return normalized;
}

static std::vector<uint8_t> toGrayscale(const QImage& image, int scale)
{
    const int w = std::max(1, image.width() / scale);
    const int h = std::max(1, image.height() / scale);
    std::vector<uint8_t> gray(static_cast<size_t>(w * h), 0);

    for (int y = 0; y < h; ++y) {
        const int sy = std::min(image.height() - 1, y * scale);
        const uchar* src = image.constScanLine(sy);
        for (int x = 0; x < w; ++x) {
            const int sx = std::min(image.width() - 1, x * scale);
            const uchar* p = src + sx * 4;
            // Integer luma approximation.
            gray[static_cast<size_t>(y * w + x)] = static_cast<uint8_t>((77 * p[0] + 150 * p[1] + 29 * p[2]) >> 8);
        }
    }
    return gray;
}

static uint64_t frameSharpness(const QImage& image)
{
    const int scale = 4;
    const int w = std::max(1, image.width() / scale);
    const int h = std::max(1, image.height() / scale);
    const std::vector<uint8_t> gray = toGrayscale(image, scale);
    if (w < 3 || h < 3)
        return 0;

    uint64_t score = 0;
    for (int y = 1; y < h - 1; ++y) {
        for (int x = 1; x < w - 1; ++x) {
            const int c = gray[static_cast<size_t>(y * w + x)];
            const int lap = std::abs(4 * c
                - gray[static_cast<size_t>((y - 1) * w + x)]
                - gray[static_cast<size_t>((y + 1) * w + x)]
                - gray[static_cast<size_t>(y * w + (x - 1))]
                - gray[static_cast<size_t>(y * w + (x + 1))]);
            score += static_cast<uint64_t>(lap);
        }
    }
    return score;
}

static const std::array<float, 256>& srgbToLinearLut()
{
    static const std::array<float, 256> lut = [] {
        std::array<float, 256> t {};
        for (int i = 0; i < 256; ++i) {
            const float c = i / 255.0f;
            t[static_cast<size_t>(i)] = (c <= 0.04045f) ? (c / 12.92f) : std::pow((c + 0.055f) / 1.055f, 2.4f);
        }
        return t;
    }();
    return lut;
}

static inline float linearToSrgb(float c)
{
    c = std::clamp(c, 0.0f, 1.0f);
    if (c <= 0.0031308f)
        return 12.92f * c;
    return 1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f;
}

static uint64_t sadAtOffset(const std::vector<uint8_t>& ref, const std::vector<uint8_t>& img, int w, int h, int dx, int dy, int border)
{
    const int x0 = std::max(border, -dx);
    const int x1 = std::min(w - border, w - dx);
    const int y0 = std::max(border, -dy);
    const int y1 = std::min(h - border, h - dy);
    if (x1 <= x0 || y1 <= y0)
        return std::numeric_limits<uint64_t>::max() / 4;

    uint64_t sad = 0;
    for (int y = y0; y < y1; ++y) {
        const size_t refRow = static_cast<size_t>(y * w);
        const size_t imgRow = static_cast<size_t>((y + dy) * w);
        for (int x = x0; x < x1; ++x) {
            const int a = ref[refRow + static_cast<size_t>(x)];
            const int b = img[imgRow + static_cast<size_t>(x + dx)];
            sad += static_cast<uint64_t>(std::abs(a - b));
        }
    }

    // Normalize by compared area to make scales comparable.
    const uint64_t area = static_cast<uint64_t>(x1 - x0) * static_cast<uint64_t>(y1 - y0);
    return sad * 1000 / std::max<uint64_t>(1, area);
}

static Offset estimateGlobalTranslation(const QImage& reference, const QImage& frame, int maxShift)
{
    if (reference.size() != frame.size() || reference.isNull() || frame.isNull())
        return {};

    // Coarse-to-fine pyramid on grayscale.
    const int scales[] = { 8, 4, 2, 1 };
    Offset best { 0, 0 };

    for (int scale : scales) {
        const int w = std::max(1, reference.width() / scale);
        const int h = std::max(1, reference.height() / scale);
        if (w < 16 || h < 16)
            continue;

        const std::vector<uint8_t> refGray = toGrayscale(reference, scale);
        const std::vector<uint8_t> frmGray = toGrayscale(frame, scale);

        const int scaledMax = std::max(1, maxShift / scale);
        const int searchRadius = (scale == 8) ? scaledMax : 2;
        const int border = std::max(2, std::min(w, h) / 16);

        Offset localBest = { best.dx / scale, best.dy / scale };
        uint64_t bestSad = sadAtOffset(refGray, frmGray, w, h, localBest.dx, localBest.dy, border);

        for (int dy = localBest.dy - searchRadius; dy <= localBest.dy + searchRadius; ++dy) {
            for (int dx = localBest.dx - searchRadius; dx <= localBest.dx + searchRadius; ++dx) {
                if (std::abs(dx) > scaledMax || std::abs(dy) > scaledMax)
                    continue;
                const uint64_t sad = sadAtOffset(refGray, frmGray, w, h, dx, dy, border);
                if (sad < bestSad) {
                    bestSad = sad;
                    localBest = { dx, dy };
                }
            }
        }

        best = { localBest.dx * scale, localBest.dy * scale };
    }

    best.dx = qBound(-maxShift, best.dx, maxShift);
    best.dy = qBound(-maxShift, best.dy, maxShift);
    return best;
}

struct TileGrid {
    int tileSize = 64;
    int cols = 0;
    int rows = 0;
    std::vector<Offset> offsets; // rows * cols
    std::vector<float> motion; // rows * cols, normalized SAD at chosen offset
};

static uint64_t sadTileAtOffset(const std::vector<uint8_t>& ref, const std::vector<uint8_t>& img,
    int w, int h, int tileX, int tileY, int tileW, int tileH, int dx, int dy)
{
    const int x0 = std::max(0, tileX - dx);
    const int x1 = std::min(tileX + tileW, w - dx);
    const int y0 = std::max(0, tileY - dy);
    const int y1 = std::min(tileY + tileH, h - dy);
    if (x1 <= x0 || y1 <= y0)
        return std::numeric_limits<uint64_t>::max() / 4;

    uint64_t sad = 0;
    for (int y = y0; y < y1; ++y) {
        const size_t refRow = static_cast<size_t>(y * w);
        const size_t imgRow = static_cast<size_t>((y + dy) * w);
        for (int x = x0; x < x1; ++x) {
            const int a = ref[refRow + static_cast<size_t>(x)];
            const int b = img[imgRow + static_cast<size_t>(x + dx)];
            sad += static_cast<uint64_t>(std::abs(a - b));
        }
    }

    const uint64_t area = static_cast<uint64_t>(x1 - x0) * static_cast<uint64_t>(y1 - y0);
    return sad * 1000 / std::max<uint64_t>(1, area);
}

static TileGrid estimateTileOffsets(const QImage& reference, const QImage& frame, Offset global, int maxShift)
{
    TileGrid grid;
    if (reference.size() != frame.size() || reference.isNull() || frame.isNull())
        return grid;

    const int scale = 2; // align on downscaled image for speed
    const int w = std::max(1, reference.width() / scale);
    const int h = std::max(1, reference.height() / scale);
    const std::vector<uint8_t> refGray = toGrayscale(reference, scale);
    const std::vector<uint8_t> frmGray = toGrayscale(frame, scale);

    grid.tileSize = 64;
    grid.cols = std::max(1, (reference.width() + grid.tileSize - 1) / grid.tileSize);
    grid.rows = std::max(1, (reference.height() + grid.tileSize - 1) / grid.tileSize);
    grid.offsets.assign(static_cast<size_t>(grid.cols * grid.rows), global);
    grid.motion.assign(static_cast<size_t>(grid.cols * grid.rows), 0.0f);

    const int searchRadius = 4;
    const int scaledMax = std::max(1, maxShift / scale);

    for (int ty = 0; ty < grid.rows; ++ty) {
        for (int tx = 0; tx < grid.cols; ++tx) {
            const int tileX = (tx * grid.tileSize) / scale;
            const int tileY = (ty * grid.tileSize) / scale;
            const int tileW = std::max(8, std::min(w - tileX, grid.tileSize / scale));
            const int tileH = std::max(8, std::min(h - tileY, grid.tileSize / scale));
            if (tileX >= w || tileY >= h)
                continue;

            Offset base { global.dx / scale, global.dy / scale };
            uint64_t bestSad = sadTileAtOffset(refGray, frmGray, w, h, tileX, tileY, tileW, tileH, base.dx, base.dy);
            Offset best = base;

            for (int dy = base.dy - searchRadius; dy <= base.dy + searchRadius; ++dy) {
                for (int dx = base.dx - searchRadius; dx <= base.dx + searchRadius; ++dx) {
                    if (std::abs(dx) > scaledMax || std::abs(dy) > scaledMax)
                        continue;
                    const uint64_t sad = sadTileAtOffset(refGray, frmGray, w, h, tileX, tileY, tileW, tileH, dx, dy);
                    if (sad < bestSad) {
                        bestSad = sad;
                        best = { dx, dy };
                    }
                }
            }

            const size_t idx = static_cast<size_t>(ty * grid.cols + tx);
            grid.offsets[idx] = { qBound(-maxShift, best.dx * scale, maxShift),
                qBound(-maxShift, best.dy * scale, maxShift) };
            grid.motion[idx] = static_cast<float>(bestSad);
        }
    }

    return grid;
}

static Offset offsetForPixel(const TileGrid& grid, int x, int y)
{
    if (grid.cols <= 0 || grid.rows <= 0 || grid.offsets.empty())
        return {};

    const float half = grid.tileSize * 0.5f;
    const float gx = (static_cast<float>(x) - half) / static_cast<float>(grid.tileSize);
    const float gy = (static_cast<float>(y) - half) / static_cast<float>(grid.tileSize);

    int x0 = static_cast<int>(std::floor(gx));
    int y0 = static_cast<int>(std::floor(gy));
    int x1 = x0 + 1;
    int y1 = y0 + 1;
    const float tx = gx - static_cast<float>(x0);
    const float ty = gy - static_cast<float>(y0);

    x0 = qBound(0, x0, grid.cols - 1);
    x1 = qBound(0, x1, grid.cols - 1);
    y0 = qBound(0, y0, grid.rows - 1);
    y1 = qBound(0, y1, grid.rows - 1);

    const auto off = [&](int cx, int cy) -> Offset {
        return grid.offsets[static_cast<size_t>(cy * grid.cols + cx)];
    };

    const Offset o00 = off(x0, y0);
    const Offset o10 = off(x1, y0);
    const Offset o01 = off(x0, y1);
    const Offset o11 = off(x1, y1);

    const float dx0 = o00.dx + (o10.dx - o00.dx) * tx;
    const float dx1 = o01.dx + (o11.dx - o01.dx) * tx;
    const float dy0 = o00.dy + (o10.dy - o00.dy) * tx;
    const float dy1 = o01.dy + (o11.dy - o01.dy) * tx;

    return { static_cast<int>(std::lround(dx0 + (dx1 - dx0) * ty)),
        static_cast<int>(std::lround(dy0 + (dy1 - dy0) * ty)) };
}

static float motionForPixel(const TileGrid& grid, int x, int y)
{
    if (grid.cols <= 0 || grid.rows <= 0 || grid.motion.size() != grid.offsets.size())
        return 0.0f;

    const float half = grid.tileSize * 0.5f;
    const float gx = (static_cast<float>(x) - half) / static_cast<float>(grid.tileSize);
    const float gy = (static_cast<float>(y) - half) / static_cast<float>(grid.tileSize);

    int x0 = static_cast<int>(std::floor(gx));
    int y0 = static_cast<int>(std::floor(gy));
    int x1 = x0 + 1;
    int y1 = y0 + 1;
    const float tx = gx - static_cast<float>(x0);
    const float ty = gy - static_cast<float>(y0);

    x0 = qBound(0, x0, grid.cols - 1);
    x1 = qBound(0, x1, grid.cols - 1);
    y0 = qBound(0, y0, grid.rows - 1);
    y1 = qBound(0, y1, grid.rows - 1);

    const auto m = [&](int cx, int cy) -> float {
        return grid.motion[static_cast<size_t>(cy * grid.cols + cx)];
    };

    const float m00 = m(x0, y0);
    const float m10 = m(x1, y0);
    const float m01 = m(x0, y1);
    const float m11 = m(x1, y1);
    const float a = m00 + (m10 - m00) * tx;
    const float b = m01 + (m11 - m01) * tx;
    return a + (b - a) * ty;
}

static float estimateNoiseLevel(const QVector<QImage>& frames, const QVector<TileGrid>& grids, int referenceIndex)
{
    if (frames.size() < 2)
        return 1.0f;

    const int altIndex = (referenceIndex == 0) ? 1 : 0;
    const QImage& ref = frames[referenceIndex];
    const QImage& alt = frames[altIndex];
    if (ref.size() != alt.size() || ref.isNull() || alt.isNull())
        return 1.0f;

    std::vector<int> diffs;
    diffs.reserve(4096);
    const int step = 16;
    const int w = ref.width();
    const int h = ref.height();

    for (int y = step; y < h - step; y += step) {
        for (int x = step; x < w - step; x += step) {
            Offset off { 0, 0 };
            if (altIndex < grids.size())
                off = offsetForPixel(grids[altIndex], x, y);
            const int sx = x + off.dx;
            const int sy = y + off.dy;
            if (sx < 1 || sx >= w - 1 || sy < 1 || sy >= h - 1)
                continue;

            const uchar* rp = ref.constScanLine(y) + x * 4;
            const uchar* ap = alt.constScanLine(sy) + sx * 4;
            const int dr = std::abs(rp[0] - ap[0]);
            const int dg = std::abs(rp[1] - ap[1]);
            const int db = std::abs(rp[2] - ap[2]);
            const int diff = (dr + dg + db) / 3;

            // Skip high-gradient areas to avoid motion/edges biasing noise estimate.
            const uchar* rpL = ref.constScanLine(y) + (x - 1) * 4;
            const uchar* rpR = ref.constScanLine(y) + (x + 1) * 4;
            const uchar* rpU = ref.constScanLine(y - 1) + x * 4;
            const uchar* rpD = ref.constScanLine(y + 1) + x * 4;
            const int grad = std::abs(rp[0] - rpL[0]) + std::abs(rp[0] - rpR[0])
                + std::abs(rp[0] - rpU[0]) + std::abs(rp[0] - rpD[0]);
            if (grad > 40)
                continue;

            diffs.push_back(diff);
        }
    }

    if (diffs.size() < 32)
        return 1.0f;

    auto mid = diffs.begin() + diffs.size() / 2;
    std::nth_element(diffs.begin(), mid, diffs.end());
    const float medianDiff = static_cast<float>(*mid);
    // Pairwise difference sigma ~ sqrt(2)*sigma_noise; convert roughly.
    const float sigma = std::max(1.0f, medianDiff / 1.4142f);
    return sigma;
}

static QImage mergeWithTileOffsets(const QVector<QImage>& frames, const QVector<TileGrid>& grids, int referenceIndex, float noiseSigma)
{
    if (frames.isEmpty())
        return QImage();
    qDebug() << "HdrPlusProcessor: mergeWithTileOffsets start";

    const QSize size = frames.first().size();
    QImage output(size, QImage::Format_RGBA8888);
    output.fill(Qt::black);

    const int width = size.width();
    const int height = size.height();
    const int count = frames.size();
    const auto& lin = srgbToLinearLut();
    const float noiseFactor = std::clamp(noiseSigma / 4.0f, 0.7f, 3.0f);

    for (int y = 0; y < height; ++y) {
        uchar* dst = output.scanLine(y);

        for (int x = 0; x < width; ++x) {
            const uchar* samples[16];
            int sampleFrame[16];
            int sampleCount = 0;
            int sumR = 0, sumG = 0, sumB = 0;

            for (int i = 0; i < count && sampleCount < 16; ++i) {
                Offset off { 0, 0 };
                if (i != referenceIndex && i < grids.size())
                    off = offsetForPixel(grids[i], x, y);
                const int sy = y + off.dy;
                const int sx = x + off.dx;
                if (sy < 0 || sy >= height || sx < 0 || sx >= width)
                    continue;
                const uchar* p = frames[i].constScanLine(sy) + sx * 4;
                samples[sampleCount] = p;
                sampleFrame[sampleCount] = i;
                sumR += p[0];
                sumG += p[1];
                sumB += p[2];
                ++sampleCount;
            }

            if (sampleCount <= 0) {
                dst[x * 4 + 0] = 0;
                dst[x * 4 + 1] = 0;
                dst[x * 4 + 2] = 0;
                dst[x * 4 + 3] = 255;
                continue;
            }

            const int meanR = sumR / sampleCount;
            const int meanG = sumG / sampleCount;
            const int meanB = sumB / sampleCount;

            int refR = meanR, refG = meanG, refB = meanB;
            for (int i = 0; i < sampleCount; ++i) {
                if (sampleFrame[i] == referenceIndex) {
                    refR = samples[i][0];
                    refG = samples[i][1];
                    refB = samples[i][2];
                    break;
                }
            }

            float wSumR = 0.0f, wSumG = 0.0f, wSumB = 0.0f, wSum = 0.0f;
            for (int i = 0; i < sampleCount; ++i) {
                const uchar* p = samples[i];
                const int r = p[0];
                const int g = p[1];
                const int b = p[2];

                const int drMean = r - meanR;
                const int dgMean = g - meanG;
                const int dbMean = b - meanB;
                const int distMean2 = drMean * drMean + dgMean * dgMean + dbMean * dbMean;

                const int drRef = r - refR;
                const int dgRef = g - refG;
                const int dbRef = b - refB;
                const int distRef2 = drRef * drRef + dgRef * dgRef + dbRef * dbRef;

                const float tMeanHigh = 35.0f * noiseFactor;
                const float tMeanMid = 20.0f * noiseFactor;
                float w = 4.0f;
                if (distMean2 > tMeanHigh * tMeanHigh)
                    w = 0.0f;
                else if (distMean2 > tMeanMid * tMeanMid)
                    w = 1.0f;

                // Ghost rejection: downweight samples inconsistent with reference.
                if (sampleFrame[i] != referenceIndex) {
                    Offset off { 0, 0 };
                    if (sampleFrame[i] < grids.size())
                        off = offsetForPixel(grids[sampleFrame[i]], x, y);

                    const float tRefHigh = 30.0f * noiseFactor;
                    const float tRefMid = 18.0f * noiseFactor;
                    const float tRefLow = 10.0f * noiseFactor;
                    if (distRef2 > tRefHigh * tRefHigh) {
                        w *= 0.1f;
                    } else if (distRef2 > tRefMid * tRefMid) {
                        w *= 0.35f;
                    } else if (distRef2 > tRefLow * tRefLow) {
                        // Borderline case: check 3x3 patch consistency with reference.
                        int patchDiff = 0;
                        int patchCount = 0;
                        for (int py = -1; py <= 1; ++py) {
                            const int ry = y + py;
                            const int fy = y + py + off.dy;
                            if (ry < 0 || ry >= height || fy < 0 || fy >= height)
                                continue;
                            const uchar* refRow = frames[referenceIndex].constScanLine(ry);
                            const uchar* frmRow = frames[sampleFrame[i]].constScanLine(fy);
                            for (int px = -1; px <= 1; ++px) {
                                const int rx = x + px;
                                const int fx = x + px + off.dx;
                                if (rx < 0 || rx >= width || fx < 0 || fx >= width)
                                    continue;
                                const uchar* rp = refRow + rx * 4;
                                const uchar* fp = frmRow + fx * 4;
                                patchDiff += std::abs(rp[0] - fp[0]) + std::abs(rp[1] - fp[1]) + std::abs(rp[2] - fp[2]);
                                ++patchCount;
                            }
                        }
                        if (patchCount > 0) {
                            const int avgPatchDiff = patchDiff / patchCount;
                            const float tPatchHigh = 45.0f * noiseFactor;
                            const float tPatchMid = 25.0f * noiseFactor;
                            if (avgPatchDiff > tPatchHigh)
                                w *= 0.25f;
                            else if (avgPatchDiff > tPatchMid)
                                w *= 0.6f;
                        }
                    }

                    if (sampleFrame[i] < grids.size()) {
                        const float motion = motionForPixel(grids[sampleFrame[i]], x, y);
                        const float tMotionHigh = 15000.0f * noiseFactor;
                        const float tMotionMid = 8000.0f * noiseFactor;
                        if (motion > tMotionHigh)
                            w *= 0.15f;
                        else if (motion > tMotionMid)
                            w *= 0.4f;
                    }
                } else {
                    w += 2.0f;
                }

                if (w <= 0.01f)
                    continue;

                wSumR += w * lin[static_cast<size_t>(r)];
                wSumG += w * lin[static_cast<size_t>(g)];
                wSumB += w * lin[static_cast<size_t>(b)];
                wSum += w;
            }

            if (wSum <= 0.0f) {
                for (int i = 0; i < sampleCount; ++i) {
                    const uchar* p = samples[i];
                    wSumR += lin[static_cast<size_t>(p[0])];
                    wSumG += lin[static_cast<size_t>(p[1])];
                    wSumB += lin[static_cast<size_t>(p[2])];
                    wSum += 1.0f;
                }
            }

            const float invW = 1.0f / std::max(wSum, 1e-6f);
            dst[x * 4 + 0] = static_cast<uchar>(qBound(0, static_cast<int>(linearToSrgb(wSumR * invW) * 255.0f + 0.5f), 255));
            dst[x * 4 + 1] = static_cast<uchar>(qBound(0, static_cast<int>(linearToSrgb(wSumG * invW) * 255.0f + 0.5f), 255));
            dst[x * 4 + 2] = static_cast<uchar>(qBound(0, static_cast<int>(linearToSrgb(wSumB * invW) * 255.0f + 0.5f), 255));
            dst[x * 4 + 3] = 255;
        }
    }

    qDebug() << "HdrPlusProcessor: mergeWithTileOffsets done";
    return output;
}

static inline float srgbToLinearF(float c)
{
    c = std::clamp(c, 0.0f, 1.0f);
    return (c <= 0.04045f) ? (c / 12.92f) : std::pow((c + 0.055f) / 1.055f, 2.4f);
}
static inline float linearToSrgbF(float c)
{
    c = std::clamp(c, 0.0f, 1.0f);
    return (c <= 0.0031308f) ? (12.92f * c) : (1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f);
}

static std::vector<float> downsample2(const std::vector<float>& src, int w, int h, int& ow, int& oh)
{
    ow = std::max(1, (w + 1) / 2);
    oh = std::max(1, (h + 1) / 2);
    std::vector<float> dst(static_cast<size_t>(ow) * oh, 0.0f);
    static const int k[5] = { 1, 4, 6, 4, 1 };
    // horizontal
    std::vector<float> tmp(static_cast<size_t>(ow) * h, 0.0f);
    for (int y = 0; y < h; ++y) {
        for (int ox = 0; ox < ow; ++ox) {
            const int cx = ox * 2;
            float sum = 0.0f, wsum = 0.0f;
            for (int dx = -2; dx <= 2; ++dx) {
                int sx = std::clamp(cx + dx, 0, w - 1);
                const float kw = float(k[dx + 2]);
                sum += kw * src[static_cast<size_t>(y) * w + sx];
                wsum += kw;
            }
            tmp[static_cast<size_t>(y) * ow + ox] = sum / wsum;
        }
    }
    for (int oy = 0; oy < oh; ++oy) {
        const int cy = oy * 2;
        for (int x = 0; x < ow; ++x) {
            float sum = 0.0f, wsum = 0.0f;
            for (int dy = -2; dy <= 2; ++dy) {
                int sy = std::clamp(cy + dy, 0, h - 1);
                const float kw = float(k[dy + 2]);
                sum += kw * tmp[static_cast<size_t>(sy) * ow + x];
                wsum += kw;
            }
            dst[static_cast<size_t>(oy) * ow + x] = sum / wsum;
        }
    }
    return dst;
}

static std::vector<float> upsample2(const std::vector<float>& src, int w, int h, int tw, int th)
{
    std::vector<float> dst(static_cast<size_t>(tw) * th, 0.0f);
    for (int y = 0; y < th; ++y) {
        const float fy = (y * 0.5f);
        int y0 = std::clamp(int(std::floor(fy)), 0, h - 1);
        int y1 = std::clamp(y0 + 1, 0, h - 1);
        const float ty = fy - std::floor(fy);
        for (int x = 0; x < tw; ++x) {
            const float fx = (x * 0.5f);
            int x0 = std::clamp(int(std::floor(fx)), 0, w - 1);
            int x1 = std::clamp(x0 + 1, 0, w - 1);
            const float tx = fx - std::floor(fx);
            const float v00 = src[static_cast<size_t>(y0) * w + x0];
            const float v10 = src[static_cast<size_t>(y0) * w + x1];
            const float v01 = src[static_cast<size_t>(y1) * w + x0];
            const float v11 = src[static_cast<size_t>(y1) * w + x1];
            dst[static_cast<size_t>(y) * tw + x] = (v00 * (1-tx) + v10 * tx) * (1-ty) + (v01 * (1-tx) + v11 * tx) * ty;
        }
    }
    return dst;
}

static void applyExposureFusionToneMap(QImage& image)
{
    if (image.isNull() || image.format() != QImage::Format_RGBA8888)
        return;

    const int w = image.width();
    const int h = image.height();
    const size_t N = static_cast<size_t>(w) * h;
    std::vector<float> r(N), g(N), b(N), luma(N);
    for (int y = 0; y < h; ++y) {
        const uchar* p = image.constScanLine(y);
        for (int x = 0; x < w; ++x) {
            const size_t i = static_cast<size_t>(y) * w + x;
            r[i] = srgbToLinearF(p[x * 4 + 0] / 255.0f);
            g[i] = srgbToLinearF(p[x * 4 + 1] / 255.0f);
            b[i] = srgbToLinearF(p[x * 4 + 2] / 255.0f);
            luma[i] = 0.2126f * r[i] + 0.7152f * g[i] + 0.0722f * b[i];
        }
    }

    // Determine exposure ratio from scene: more highlight compression when highlights exist.
    double sum = 0; int count = 0; int highlights = 0;
    for (size_t i = 0; i < N; i += 16) {
        sum += luma[i]; ++count;
        if (luma[i] > 0.9f) ++highlights;
    }
    const float avg = count > 0 ? float(sum / count) : 0.3f;
    const float hlRatio = count > 0 ? float(highlights) / float(count) : 0.0f;
    float longGain = 2.5f;
    if (hlRatio > 0.10f) longGain = 6.0f;
    else if (hlRatio > 0.05f) longGain = 4.0f;
    else if (hlRatio > 0.02f) longGain = 3.0f;
    else if (hlRatio > 0.005f) longGain = 2.5f;
    else if (avg < 0.15f) longGain = 3.0f;

    // Synthetic exposures in grayscale (linear).
    std::vector<float> shortE(N), longE(N);
    for (size_t i = 0; i < N; ++i) {
        shortE[i] = std::clamp(luma[i], 0.0f, 1.0f);
        longE[i] = std::clamp(luma[i] * longGain, 0.0f, 1.0f);
    }

    // Weight function: favor well-exposed pixels, penalize only near-clipped.
    auto weight = [](float v) -> float {
        const float d = (v - 0.5f) / 0.4f;
        float w = std::exp(-0.5f * d * d);
        if (v > 0.98f) w *= std::clamp((1.0f - v) / 0.02f, 0.0f, 1.0f);
        return std::max(w, 1e-4f);
    };

    std::vector<float> wS(N), wL(N);
    for (size_t i = 0; i < N; ++i) {
        wS[i] = weight(shortE[i]);
        wL[i] = weight(longE[i]);
        const float s = wS[i] + wL[i];
        wS[i] /= s; wL[i] /= s;
    }

    // Build Gaussian pyramids for weights and Laplacian for exposures.
    const int levels = 4;
    struct Level { std::vector<float> data; int w, h; };
    std::vector<Level> gS(levels), gL(levels), lS(levels), lL(levels);
    gS[0] = { wS, w, h }; gL[0] = { wL, w, h };
    lS[0] = { shortE, w, h }; lL[0] = { longE, w, h };

    std::vector<std::vector<float>> gaussShort(levels), gaussLong(levels);
    gaussShort[0] = shortE; gaussLong[0] = longE;
    for (int lv = 1; lv < levels; ++lv) {
        int nw, nh;
        gaussShort[lv] = downsample2(gaussShort[lv-1], gS[lv-1].w, gS[lv-1].h, nw, nh);
        gaussLong[lv] = downsample2(gaussLong[lv-1], gL[lv-1].w, gL[lv-1].h, nw, nh);
        gS[lv].data = downsample2(gS[lv-1].data, gS[lv-1].w, gS[lv-1].h, gS[lv].w, gS[lv].h);
        gL[lv].data = downsample2(gL[lv-1].data, gL[lv-1].w, gL[lv-1].h, gL[lv].w, gL[lv].h);
    }
    for (int lv = 0; lv < levels; ++lv) {
        const int lw = gS[lv].w, lh = gS[lv].h;
        lS[lv].w = lw; lS[lv].h = lh; lL[lv].w = lw; lL[lv].h = lh;
        lS[lv].data.resize(static_cast<size_t>(lw)*lh);
        lL[lv].data.resize(static_cast<size_t>(lw)*lh);
        if (lv == levels - 1) {
            lS[lv].data = gaussShort[lv];
            lL[lv].data = gaussLong[lv];
        } else {
            auto upS = upsample2(gaussShort[lv+1], gS[lv+1].w, gS[lv+1].h, lw, lh);
            auto upL = upsample2(gaussLong[lv+1], gL[lv+1].w, gL[lv+1].h, lw, lh);
            for (size_t i = 0; i < lS[lv].data.size(); ++i) {
                lS[lv].data[i] = gaussShort[lv][i] - upS[i];
                lL[lv].data[i] = gaussLong[lv][i] - upL[i];
            }
        }
    }

    // Blend Laplacian pyramids.
    std::vector<Level> fused(levels);
    for (int lv = 0; lv < levels; ++lv) {
        fused[lv].w = gS[lv].w; fused[lv].h = gS[lv].h;
        fused[lv].data.resize(static_cast<size_t>(fused[lv].w)*fused[lv].h);
        for (size_t i = 0; i < fused[lv].data.size(); ++i) {
            fused[lv].data[i] = gS[lv].data[i] * lS[lv].data[i] + gL[lv].data[i] * lL[lv].data[i];
        }
    }

    // Reconstruct.
    std::vector<float> result = fused[levels-1].data;
    int rw = fused[levels-1].w, rh = fused[levels-1].h;
    for (int lv = levels - 2; lv >= 0; --lv) {
        auto up = upsample2(result, rw, rh, fused[lv].w, fused[lv].h);
        rw = fused[lv].w; rh = fused[lv].h;
        result.assign(static_cast<size_t>(rw)*rh, 0.0f);
        for (size_t i = 0; i < result.size(); ++i)
            result[i] = up[i] + fused[lv].data[i];
    }

    // Recolorize and write back.
    for (int y = 0; y < h; ++y) {
        uchar* p = image.scanLine(y);
        for (int x = 0; x < w; ++x) {
            const size_t i = static_cast<size_t>(y) * w + x;
            const float oldLum = std::max(1e-6f, luma[i]);
            float newLum = std::clamp(result[i], 0.0f, 1.0f);
            // The weighted pyramid mostly selects the short exposure in bright
            // areas, so an explicit shoulder is required to actually recover
            // backlit highlights instead of leaving them at their original
            // clipped value. This compresses luminance only; chroma is scaled
            // below, so skin does not turn gray.
            const float shoulder = 0.55f;
            if (newLum > shoulder) {
                const float t = (newLum - shoulder) / (1.0f - shoulder);
                newLum = shoulder + (1.0f - shoulder) * (1.0f - std::exp(-t));
            }
            const float scale = newLum / oldLum;
            // Preserve chroma ratios, with highlight desaturation.
            float nr = r[i] * scale;
            float ng = g[i] * scale;
            float nb = b[i] * scale;
            const float maxC = std::max({nr, ng, nb});
            if (maxC > 1.0f) {
                // Soft rolloff
                const float roll = 1.0f / (1.0f + (maxC - 1.0f));
                nr *= roll; ng *= roll; nb *= roll;
            }
            p[x * 4 + 0] = static_cast<uchar>(std::clamp(linearToSrgbF(nr), 0.0f, 1.0f) * 255.0f + 0.5f);
            p[x * 4 + 1] = static_cast<uchar>(std::clamp(linearToSrgbF(ng), 0.0f, 1.0f) * 255.0f + 0.5f);
            p[x * 4 + 2] = static_cast<uchar>(std::clamp(linearToSrgbF(nb), 0.0f, 1.0f) * 255.0f + 0.5f);
            p[x * 4 + 3] = 255;
        }
    }
}

static float imageMeanLuma(const QImage& image)
{
    if (image.isNull())
        return 0.0f;
    double sum = 0;
    int count = 0;
    for (int y = 0; y < image.height(); y += 4) {
        const uchar* p = image.constScanLine(y);
        for (int x = 0; x < image.width(); x += 4) {
            sum += 0.2126 * p[x * 4 + 0] + 0.7152 * p[x * 4 + 1] + 0.0722 * p[x * 4 + 2];
            ++count;
        }
    }
    return count > 0 ? static_cast<float>(sum / (count * 255.0)) : 0.0f;
}

static QImage scaleBrightness(const QImage& image, float scale)
{
    QImage out = image;
    if (out.isNull() || out.format() != QImage::Format_RGBA8888)
        return out;
    scale = qBound(0.05f, scale, 20.0f);
    for (int y = 0; y < out.height(); ++y) {
        uchar* p = out.scanLine(y);
        for (int x = 0; x < out.width(); ++x) {
            for (int c = 0; c < 3; ++c)
                p[x * 4 + c] = static_cast<uchar>(qBound(0, static_cast<int>(p[x * 4 + c] * scale + 0.5f), 255));
        }
    }
    return out;
}

// Fuse a real exposure bracket. Frames are sRGB-encoded; radiance is recovered
// by dividing the linearized signal by its exposure multiplier. Well-exposed
// frames get the largest weights, so the short frame supplies highlights and
// the long frame supplies shadows.
static QImage fuseExposureBracket(const QVector<QImage>& frames, const QVector<float>& exposureFactors)
{
    QSize size;
    QVector<QImage> normalized = normalizeFrames(frames, size);
    if (normalized.isEmpty())
        return QImage();
    if (normalized.size() == 1)
        return normalized.first();

    QVector<float> factors = exposureFactors;
    if (factors.size() != normalized.size())
        factors = QVector<float>(normalized.size(), 1.0f);
    for (float& f : factors)
        f = std::max(0.01f, f);

    int referenceIndex = 0;
    float bestDistance = std::abs(std::log(factors[0]));
    for (int i = 1; i < factors.size(); ++i) {
        const float d = std::abs(std::log(factors[i]));
        if (d < bestDistance) {
            bestDistance = d;
            referenceIndex = i;
        }
    }

    const int w = size.width();
    const int h = size.height();
    const size_t N = static_cast<size_t>(w) * h;
    const int count = normalized.size();
    const int maxShift = qBound(8, std::min(w, h) / 60, 32);

    // Align against the reference after normalizing brightness; raw SAD would
    // otherwise lock onto the exposure difference instead of camera motion.
    QVector<Offset> offsets(count);
    const float refMean = std::max(1e-3f, imageMeanLuma(normalized[referenceIndex]));
    for (int i = 0; i < count; ++i) {
        if (i == referenceIndex)
            continue;
        const float mean = std::max(1e-3f, imageMeanLuma(normalized[i]));
        const QImage matched = scaleBrightness(normalized[i], refMean / mean);
        offsets[i] = estimateGlobalTranslation(normalized[referenceIndex], matched, maxShift);
        qDebug() << "HdrPlusProcessor: bracket frame" << i << "factor" << factors[i]
                 << "offset" << offsets[i].dx << offsets[i].dy;
    }

    const auto& lut = srgbToLinearLut();
    std::vector<std::vector<float>> linR(count, std::vector<float>(N));
    std::vector<std::vector<float>> linG(count, std::vector<float>(N));
    std::vector<std::vector<float>> linB(count, std::vector<float>(N));
    for (int i = 0; i < count; ++i) {
        for (int y = 0; y < h; ++y) {
            const int sy = qBound(0, y + offsets[i].dy, h - 1);
            const uchar* row = normalized[i].constScanLine(sy);
            for (int x = 0; x < w; ++x) {
                const int sx = qBound(0, x + offsets[i].dx, w - 1);
                const uchar* p = row + sx * 4;
                const size_t idx = static_cast<size_t>(y) * w + x;
                linR[i][idx] = lut[p[0]];
                linG[i][idx] = lut[p[1]];
                linB[i][idx] = lut[p[2]];
            }
        }
    }

    std::vector<float> fusedR(N, 0.0f), fusedG(N, 0.0f), fusedB(N, 0.0f);
    double sumLog = 0.0;
    int logCount = 0;
    for (size_t idx = 0; idx < N; ++idx) {
        float sr = 0.0f, sg = 0.0f, sb = 0.0f;
        float weightSum = 0.0f;
        for (int i = 0; i < count; ++i) {
            const float lr = linR[i][idx];
            const float lg = linG[i][idx];
            const float lb = linB[i][idx];
            const float observed = 0.2126f * lr + 0.7152f * lg + 0.0722f * lb;
            const float peak = std::max({ lr, lg, lb });

            const float d = (observed - 0.35f) / 0.30f;
            float weight = std::exp(-0.5f * d * d);
            // A clipped frame has no usable information in that pixel. Reject
            // it strongly so its flat white cannot leak into the lamp area and
            // turn into a bright patch/artifact after tone mapping.
            if (peak > 0.85f)
                weight *= qBound(0.0f, (1.0f - peak) / 0.15f, 1.0f);
            if (observed < 0.03f)
                weight *= qBound(0.0f, observed / 0.03f, 1.0f);
            weight = std::max(weight, 1e-5f);

            // The same weight is used for all channels. Per-channel clipping
            // weights desaturate highlights unevenly and produce blue fringes
            // around lamps.
            const float invFactor = 1.0f / factors[i];
            sr += weight * lr * invFactor;
            sg += weight * lg * invFactor;
            sb += weight * lb * invFactor;
            weightSum += weight;
        }
        const float invWeight = 1.0f / std::max(weightSum, 1e-6f);
        fusedR[idx] = sr * invWeight;
        fusedG[idx] = sg * invWeight;
        fusedB[idx] = sb * invWeight;
        const float lum = 0.2126f * fusedR[idx] + 0.7152f * fusedG[idx] + 0.0722f * fusedB[idx];
        if (lum > 1e-4f) {
            sumLog += std::log(lum);
            ++logCount;
        }
    }

    const float logAverage = logCount > 0 ? static_cast<float>(std::exp(sumLog / logCount)) : 0.18f;
    const float key = qBound(0.2f, 0.18f / std::max(logAverage, 1e-4f), 8.0f);
    qDebug() << "HdrPlusProcessor: bracket radiance logAverage" << logAverage << "key" << key;

    QImage result(size, QImage::Format_RGBA8888);
    for (int y = 0; y < h; ++y) {
        uchar* dst = result.scanLine(y);
        for (int x = 0; x < w; ++x) {
            const size_t idx = static_cast<size_t>(y) * w + x;
            const float lum = std::max(1e-5f,
                0.2126f * fusedR[idx] + 0.7152f * fusedG[idx] + 0.0722f * fusedB[idx]);
            const float v = lum * key;
            const float white = 4.0f;
            const float mapped = std::clamp(v * (1.0f + v / (white * white)) / (1.0f + v), 0.0f, 1.0f);
            const float scale = mapped / lum;

            float r = fusedR[idx] * scale;
            float g = fusedG[idx] * scale;
            float b = fusedB[idx] * scale;
            const float maxC = std::max({ r, g, b });
            if (maxC > 1.0f) {
                const float roll = 1.0f / (1.0f + (maxC - 1.0f));
                r *= roll; g *= roll; b *= roll;
            }
            // Only desaturate the extreme ends. `mapped` is linear luminance:
            // 0.25 already covers most midtones, so neutralizing there made the
            // whole image gray. Keep the thresholds near the actual clipping
            // points and use a small strength so normal chroma survives.
            const float highlightT = qBound(0.0f, (mapped - 0.92f) / 0.08f, 1.0f);
            if (highlightT > 0.0f) {
                const float neutral = 0.12f * highlightT;
                r = r * (1.0f - neutral) + mapped * neutral;
                g = g * (1.0f - neutral) + mapped * neutral;
                b = b * (1.0f - neutral) + mapped * neutral;
            }
            const float shadowT = qBound(0.0f, (0.04f - mapped) / 0.04f, 1.0f);
            if (shadowT > 0.0f) {
                const float neutral = 0.20f * shadowT;
                r = r * (1.0f - neutral) + mapped * neutral;
                g = g * (1.0f - neutral) + mapped * neutral;
                b = b * (1.0f - neutral) + mapped * neutral;
            }
            dst[x * 4 + 0] = static_cast<uchar>(std::clamp(linearToSrgbF(r), 0.0f, 1.0f) * 255.0f + 0.5f);
            dst[x * 4 + 1] = static_cast<uchar>(std::clamp(linearToSrgbF(g), 0.0f, 1.0f) * 255.0f + 0.5f);
            dst[x * 4 + 2] = static_cast<uchar>(std::clamp(linearToSrgbF(b), 0.0f, 1.0f) * 255.0f + 0.5f);
            dst[x * 4 + 3] = 255;
        }
    }
    return result;
}

static void applyLocalToneMap(QImage& image)
{
    if (image.isNull() || image.format() != QImage::Format_RGBA8888)
        return;

    const int w = image.width();
    const int h = image.height();
    if (w < 8 || h < 8)
        return;

    const int scale = 8;
    const int sw = std::max(1, w / scale);
    const int sh = std::max(1, h / scale);
    std::vector<float> lum(static_cast<size_t>(sw * sh), 0.0f);

    for (int y = 0; y < sh; ++y) {
        for (int x = 0; x < sw; ++x) {
            float sum = 0.0f;
            int count = 0;
            for (int dy = 0; dy < scale; ++dy) {
                const int sy = std::min(h - 1, y * scale + dy);
                const uchar* row = image.constScanLine(sy);
                for (int dx = 0; dx < scale; ++dx) {
                    const int sx = std::min(w - 1, x * scale + dx);
                    const uchar* p = row + sx * 4;
                    sum += 0.2126f * p[0] + 0.7152f * p[1] + 0.0722f * p[2];
                    ++count;
                }
            }
            lum[static_cast<size_t>(y * sw + x)] = sum / std::max(1, count * 255);
        }
    }

    // Separable box blur on downscaled luminance map.
    const int radius = 2;
    std::vector<float> tmp(static_cast<size_t>(sw * sh), 0.0f);
    std::vector<float> blurred(static_cast<size_t>(sw * sh), 0.0f);
    for (int y = 0; y < sh; ++y) {
        for (int x = 0; x < sw; ++x) {
            float sum = 0.0f;
            int count = 0;
            for (int dx = -radius; dx <= radius; ++dx) {
                const int sx = qBound(0, x + dx, sw - 1);
                sum += lum[static_cast<size_t>(y * sw + sx)];
                ++count;
            }
            tmp[static_cast<size_t>(y * sw + x)] = sum / count;
        }
    }
    for (int y = 0; y < sh; ++y) {
        for (int x = 0; x < sw; ++x) {
            float sum = 0.0f;
            int count = 0;
            for (int dy = -radius; dy <= radius; ++dy) {
                const int sy = qBound(0, y + dy, sh - 1);
                sum += tmp[static_cast<size_t>(sy * sw + x)];
                ++count;
            }
            blurred[static_cast<size_t>(y * sw + x)] = sum / count;
        }
    }

    auto sampleBlur = [&](int x, int y) -> float {
        const float fx = (static_cast<float>(x) + 0.5f) / static_cast<float>(scale) - 0.5f;
        const float fy = (static_cast<float>(y) + 0.5f) / static_cast<float>(scale) - 0.5f;
        int x0 = static_cast<int>(std::floor(fx));
        int y0 = static_cast<int>(std::floor(fy));
        int x1 = x0 + 1;
        int y1 = y0 + 1;
        const float tx = fx - x0;
        const float ty = fy - y0;
        x0 = qBound(0, x0, sw - 1);
        x1 = qBound(0, x1, sw - 1);
        y0 = qBound(0, y0, sh - 1);
        y1 = qBound(0, y1, sh - 1);
        const float v00 = blurred[static_cast<size_t>(y0 * sw + x0)];
        const float v10 = blurred[static_cast<size_t>(y0 * sw + x1)];
        const float v01 = blurred[static_cast<size_t>(y1 * sw + x0)];
        const float v11 = blurred[static_cast<size_t>(y1 * sw + x1)];
        const float a = v00 + (v10 - v00) * tx;
        const float b = v01 + (v11 - v01) * tx;
        return a + (b - a) * ty;
    };

    for (int y = 0; y < h; ++y) {
        uchar* p = image.scanLine(y);
        for (int x = 0; x < w; ++x) {
            const float r = p[x * 4 + 0] / 255.0f;
            const float g = p[x * 4 + 1] / 255.0f;
            const float b = p[x * 4 + 2] / 255.0f;
            const float yLum = 0.2126f * r + 0.7152f * g + 0.0722f * b;
            const float localRaw = std::clamp(sampleBlur(x, y), 0.02f, 0.98f);
            const float edge = std::clamp(std::abs(localRaw - yLum) * 2.5f, 0.0f, 1.0f);
            const float local = localRaw + (yLum - localRaw) * edge;

            // Local tone map: shadow lift, local contrast, highlight rolloff.
            const float shadow = 0.40f * (1.0f - local);
            const float localContrast = 0.15f * (yLum - local);
            float target = yLum + shadow * yLum * (1.0f - yLum) + localContrast;
            // Reinhard-style highlight compression.
            target = target / (1.0f + 0.35f * target);
            target = target / (1.0f / 1.15f);
            target = std::clamp(target, 0.0f, 1.0f);

            float gain = (yLum > 1e-4f) ? (target / yLum) : (1.0f + shadow);
            gain = std::clamp(gain, 0.55f, 2.5f);
            float nr = r * gain;
            float ng = g * gain;
            float nb = b * gain;

            // Soft highlight rolloff and desaturation to prevent blown-out areas.
            const float maxC = std::max({ nr, ng, nb });
            if (maxC > 0.92f) {
                const float over = maxC - 0.92f;
                const float compressedMax = 0.92f + 0.08f * over / (0.08f + over);
                const float s = compressedMax / maxC;
                nr *= s; ng *= s; nb *= s;
                const float hl = std::clamp((compressedMax - 0.92f) / 0.08f, 0.0f, 1.0f);
                const float lum2 = 0.2126f * nr + 0.7152f * ng + 0.0722f * nb;
                nr += (lum2 - nr) * hl * 0.35f;
                ng += (lum2 - ng) * hl * 0.35f;
                nb += (lum2 - nb) * hl * 0.35f;
            }
            nr = std::clamp(nr, 0.0f, 1.0f);
            ng = std::clamp(ng, 0.0f, 1.0f);
            nb = std::clamp(nb, 0.0f, 1.0f);

            p[x * 4 + 0] = static_cast<uchar>(nr * 255.0f + 0.5f);
            p[x * 4 + 1] = static_cast<uchar>(ng * 255.0f + 0.5f);
            p[x * 4 + 2] = static_cast<uchar>(nb * 255.0f + 0.5f);
        }
    }
}

static void applyDehaze(QImage& image)
{
    // Paper: global tone curve that pushes low pixel values even lower while preserving midtones/highlights.
    // Allow up to 0.1% of pixels to be clamped to zero, but only adjust pixels below 7% of white level.
    if (image.isNull() || image.format() != QImage::Format_RGBA8888)
        return;
    const int w = image.width(), h = image.height();
    const int total = w * h;
    if (total <= 0) return;
    // Build luma histogram.
    std::array<int, 256> hist {};
    for (int y = 0; y < h; ++y) {
        const uchar* p = image.constScanLine(y);
        for (int x = 0; x < w; ++x) {
            int l = (77 * p[x*4] + 150 * p[x*4+1] + 29 * p[x*4+2]) >> 8;
            hist[std::clamp(l, 0, 255)]++;
        }
    }
    const int limit = std::max(1, total / 1000); // 0.1%
    int cum = 0, black = 0;
    for (int i = 0; i < 256; ++i) { cum += hist[i]; if (cum > limit) { black = i; break; } }
    const int cutoff = 18; // ~7% of 255
    if (black <= 0 || black >= cutoff) return;
    black = std::min(black, cutoff - 1);
    for (int y = 0; y < h; ++y) {
        uchar* p = image.scanLine(y);
        for (int x = 0; x < w; ++x) {
            const float r = p[x * 4 + 0] / 255.0f;
            const float g = p[x * 4 + 1] / 255.0f;
            const float b = p[x * 4 + 2] / 255.0f;
            const float lv = (77.0f * r + 150.0f * g + 29.0f * b) / 256.0f * 255.0f;
            if (lv >= cutoff)
                continue;
            const float t = (lv - black) / float(std::max(1, cutoff - black));
            const float newLv = t * cutoff;
            const float scale = newLv / std::max(lv, 1.0f);
            // Scale all channels together; per-channel remapping of shadows
            // creates blue/purple casts in near-black areas.
            p[x * 4 + 0] = static_cast<uchar>(std::clamp(r * scale * 255.0f + 0.5f, 0.0f, 255.0f));
            p[x * 4 + 1] = static_cast<uchar>(std::clamp(g * scale * 255.0f + 0.5f, 0.0f, 255.0f));
            p[x * 4 + 2] = static_cast<uchar>(std::clamp(b * scale * 255.0f + 0.5f, 0.0f, 255.0f));
        }
    }
}

[[maybe_unused]] static void applyHueTuning(QImage& image)
{
    // Disabled in the finishing chains: shifting purples/cyans toward blue
    // creates blue/purple casts in dark areas and halos around bright lamps.
    // Kept here only as a reference for paper-style tuning experiments.
    if (image.isNull() || image.format() != QImage::Format_RGBA8888)
        return;
    const int w = image.width(), h = image.height();
    for (int y = 0; y < h; ++y) {
        uchar* p = image.scanLine(y);
        for (int x = 0; x < w; ++x) {
            float r = p[x*4] / 255.0f, g = p[x*4+1] / 255.0f, b = p[x*4+2] / 255.0f;
            const float maxC = std::max({r,g,b}), minC = std::min({r,g,b});
            const float l = (maxC + minC) * 0.5f;
            const float d = maxC - minC;
            if (d < 1e-4f) continue;
            float s = d / (1.0f - std::abs(2.0f * l - 1.0f) + 1e-6f);
            float hdeg = 0.0f;
            if (maxC == r) hdeg = 60.0f * std::fmod(((g - b) / d), 6.0f);
            else if (maxC == g) hdeg = 60.0f * (((b - r) / d) + 2.0f);
            else hdeg = 60.0f * (((r - g) / d) + 4.0f);
            if (hdeg < 0) hdeg += 360.0f;

            // Blues/greens saturation boost.
            if ((hdeg >= 90.0f && hdeg <= 170.0f) || (hdeg >= 200.0f && hdeg <= 260.0f))
                s = std::clamp(s * 1.10f, 0.0f, 1.0f);
            // Bluish cyans/purples toward light blue.
            if (hdeg >= 170.0f && hdeg <= 210.0f) hdeg = hdeg + (210.0f - hdeg) * 0.25f; // cyan->blue
            if (hdeg >= 260.0f && hdeg <= 300.0f) hdeg = hdeg - (hdeg - 240.0f) * 0.20f; // purple->blue

            const float c2 = (1.0f - std::abs(2.0f * l - 1.0f)) * s;
            const float hh = hdeg / 60.0f;
            const float x2 = c2 * (1.0f - std::abs(std::fmod(hh, 2.0f) - 1.0f));
            float r1=0,g1=0,b1=0;
            if (hh < 1) { r1=c2; g1=x2; }
            else if (hh < 2) { r1=x2; g1=c2; }
            else if (hh < 3) { g1=c2; b1=x2; }
            else if (hh < 4) { g1=x2; b1=c2; }
            else if (hh < 5) { r1=x2; b1=c2; }
            else { r1=c2; b1=x2; }
            const float m = l - c2 * 0.5f;
            p[x*4] = static_cast<uchar>(std::clamp(r1+m,0.0f,1.0f)*255.0f+0.5f);
            p[x*4+1] = static_cast<uchar>(std::clamp(g1+m,0.0f,1.0f)*255.0f+0.5f);
            p[x*4+2] = static_cast<uchar>(std::clamp(b1+m,0.0f,1.0f)*255.0f+0.5f);
        }
    }
}

static void applyDithering(QImage& image)
{
    // Simple blue-noise-like dithering to reduce 8-bit quantization artifacts.
    if (image.isNull() || image.format() != QImage::Format_RGBA8888)
        return;
    // Small ordered dither pattern (Bayer 4x4 normalized to [-0.5,0.5])
    static const float b4[16] = {
        0,8,2,10, 12,4,14,6, 3,11,1,9, 15,7,13,5
    };
    const int w = image.width(), h = image.height();
    for (int y = 0; y < h; ++y) {
        uchar* p = image.scanLine(y);
        for (int x = 0; x < w; ++x) {
            const float d = (b4[(y % 4) * 4 + (x % 4)] / 15.0f - 0.5f) * (1.0f / 255.0f) * 255.0f; // ~[-0.5,0.5] LSB
            for (int c = 0; c < 3; ++c) {
                float v = float(p[x*4+c]) + d;
                p[x*4+c] = static_cast<uchar>(std::clamp(int(v + 0.5f), 0, 255));
            }
        }
    }
}

static void applyChromaDenoise(QImage& image)
{
    // Approximate bilateral chroma denoise in YCbCr, two passes.
    // Threshold is in gamma-encoded Y; keep it above dark skin tones.
    if (image.isNull() || image.format() != QImage::Format_RGBA8888)
        return;
    const int w = image.width(), h = image.height();
    std::vector<float> Y(static_cast<size_t>(w * h));
    std::vector<float> Cb(static_cast<size_t>(w * h));
    std::vector<float> Cr(static_cast<size_t>(w * h));
    for (int y = 0; y < h; ++y) {
        const uchar* p = image.constScanLine(y);
        for (int x = 0; x < w; ++x) {
            const size_t i = static_cast<size_t>(y) * w + x;
            const float r = p[x * 4 + 0] / 255.0f;
            const float g = p[x * 4 + 1] / 255.0f;
            const float b = p[x * 4 + 2] / 255.0f;
            Y[i] = 0.299f * r + 0.587f * g + 0.114f * b;
            Cb[i] = 0.5f + (b - Y[i]) * 0.564f;
            Cr[i] = 0.5f + (r - Y[i]) * 0.713f;
        }
    }
    auto pass = [&](std::vector<float>& C, const std::vector<float>& refY) {
        std::vector<float> out = C;
        for (int y = 1; y < h - 1; ++y) {
            for (int x = 1; x < w - 1; ++x) {
                const size_t i = static_cast<size_t>(y) * w + x;
                if (refY[i] > 0.55f)
                    continue; // only denoise deep shadows, preserve skin chroma
                float sum = 0.0f, wsum = 0.0f;
                for (int dy = -1; dy <= 1; ++dy) {
                    for (int dx = -1; dx <= 1; ++dx) {
                        const size_t j = static_cast<size_t>(y + dy) * w + (x + dx);
                        const float dw = std::exp(-std::pow((refY[j] - refY[i]) * 10.0f, 2.0f));
                        sum += dw * C[j];
                        wsum += dw;
                    }
                }
                if (wsum > 1e-6f) {
                    const float filtered = sum / wsum;
                    out[i] = C[i] * 0.75f + filtered * 0.25f;
                }
            }
        }
        C.swap(out);
    };
    pass(Cb, Y);
    pass(Cr, Y);
    for (int y = 0; y < h; ++y) {
        uchar* p = image.scanLine(y);
        for (int x = 0; x < w; ++x) {
            const size_t i = static_cast<size_t>(y) * w + x;
            const float yv = Y[i];
            const float cb = Cb[i] - 0.5f;
            const float cr = Cr[i] - 0.5f;
            float r = yv + 1.402f * cr;
            float g = yv - 0.344136f * cb - 0.714136f * cr;
            float b = yv + 1.772f * cb;
            p[x * 4 + 0] = static_cast<uchar>(std::clamp(r, 0.0f, 1.0f) * 255.0f + 0.5f);
            p[x * 4 + 1] = static_cast<uchar>(std::clamp(g, 0.0f, 1.0f) * 255.0f + 0.5f);
            p[x * 4 + 2] = static_cast<uchar>(std::clamp(b, 0.0f, 1.0f) * 255.0f + 0.5f);
        }
    }
}

static void applyGlobalToneAdjustment(QImage& image)
{
    // Shadow lift applied to luminance only. Applying the curve to each RGB
    // channel independently desaturates skin and midtones, which made faces
    // look gray. Scaling all channels by the same factor preserves chroma.
    if (image.isNull() || image.format() != QImage::Format_RGBA8888)
        return;
    const int w = image.width(), h = image.height();
    for (int y = 0; y < h; ++y) {
        uchar* p = image.scanLine(y);
        for (int x = 0; x < w; ++x) {
            const float r = p[x * 4 + 0] / 255.0f;
            const float g = p[x * 4 + 1] / 255.0f;
            const float b = p[x * 4 + 2] / 255.0f;
            const float yv = 0.2126f * r + 0.7152f * g + 0.0722f * b;
            float ny = yv + 0.25f * (0.5f - yv) * (1.0f - yv);
            ny = std::clamp(ny, 0.0f, 1.0f);
            const float scale = ny / std::max(yv, 1e-6f);
            p[x * 4 + 0] = static_cast<uchar>(std::clamp(r * scale, 0.0f, 1.0f) * 255.0f + 0.5f);
            p[x * 4 + 1] = static_cast<uchar>(std::clamp(g * scale, 0.0f, 1.0f) * 255.0f + 0.5f);
            p[x * 4 + 2] = static_cast<uchar>(std::clamp(b * scale, 0.0f, 1.0f) * 255.0f + 0.5f);
        }
    }
}

static void applyPyramidSharpen(QImage& image, float amount = 0.35f)
{
    if (image.isNull() || image.format() != QImage::Format_RGBA8888)
        return;
    const int w = image.width(), h = image.height();
    if (w < 5 || h < 5)
        return;
    auto gaussianBlur = [&](const QImage& src, int radius) -> QImage {
        QImage dst = src.copy();
        // Separable box approximation for speed.
        std::vector<float> tmp(static_cast<size_t>(w * h * 3), 0.0f);
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                for (int c = 0; c < 3; ++c) {
                    float sum = 0.0f; int n = 0;
                    for (int dx = -radius; dx <= radius; ++dx) {
                        int sx = qBound(0, x + dx, w - 1);
                        sum += src.constScanLine(y)[sx * 4 + c];
                        ++n;
                    }
                    tmp[(static_cast<size_t>(y) * w + x) * 3 + c] = sum / n;
                }
            }
        }
        for (int y = 0; y < h; ++y) {
            uchar* d = dst.scanLine(y);
            for (int x = 0; x < w; ++x) {
                for (int c = 0; c < 3; ++c) {
                    float sum = 0.0f; int n = 0;
                    for (int dy = -radius; dy <= radius; ++dy) {
                        int sy = qBound(0, y + dy, h - 1);
                        sum += tmp[(static_cast<size_t>(sy) * w + x) * 3 + c];
                        ++n;
                    }
                    d[x * 4 + c] = static_cast<uchar>(std::clamp(sum / n, 0.0f, 255.0f));
                }
                d[x * 4 + 3] = 255;
            }
        }
        return dst;
    };
    QImage blur1 = gaussianBlur(image, 1);
    QImage blur2 = gaussianBlur(blur1, 2);
    for (int y = 0; y < h; ++y) {
        uchar* o = image.scanLine(y);
        const uchar* b1 = blur1.constScanLine(y);
        const uchar* b2 = blur2.constScanLine(y);
        for (int x = 0; x < w; ++x) {
            for (int c = 0; c < 3; ++c) {
                float detail1 = o[x * 4 + c] - b1[x * 4 + c];
                float detail2 = b1[x * 4 + c] - b2[x * 4 + c];
                float v = o[x * 4 + c] + amount * detail1 + amount * 0.5f * detail2;
                o[x * 4 + c] = static_cast<uchar>(std::clamp(v, 0.0f, 255.0f));
            }
            o[x * 4 + 3] = 255;
        }
    }
}

static void applyBlueNoiseDither(QImage& image)
{
    if (image.isNull() || image.format() != QImage::Format_RGBA8888)
        return;
    static const unsigned char blue8[64] = {
        0, 48, 12, 60, 3, 51, 15, 63,
        32, 16, 44, 28, 35, 19, 47, 31,
        8, 56, 4, 52, 11, 59, 7, 55,
        40, 24, 36, 20, 43, 27, 39, 23,
        2, 50, 14, 62, 1, 49, 13, 61,
        34, 18, 46, 30, 33, 17, 45, 29,
        10, 58, 6, 54, 9, 57, 5, 53,
        42, 26, 38, 22, 41, 25, 37, 21
    };
    const int w = image.width(), h = image.height();
    for (int y = 0; y < h; ++y) {
        uchar* p = image.scanLine(y);
        for (int x = 0; x < w; ++x) {
            const float d = (blue8[(y % 8) * 8 + (x % 8)] / 63.0f - 0.5f);
            for (int c = 0; c < 3; ++c) {
                float v = float(p[x * 4 + c]) + d;
                p[x * 4 + c] = static_cast<uchar>(std::clamp(int(v + 0.5f), 0, 255));
            }
        }
    }
}

static void applyCACorrection(QImage& image)
{
    // Simple lateral CA correction using calibration file if present.
    QStringList paths;
    const QString env = QString::fromLocal8Bit(qgetenv("GLACIER_CAMERA_CALIBRATION"));
    if (!env.isEmpty()) paths << env;
    paths << QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation) + QStringLiteral("/calibration.json");
    paths << QStringLiteral("/etc/glacier-camera/calibration.json");
    float caRed = 0.0f, caBlue = 0.0f;
    bool found = false;
    for (const QString& pth : paths) {
        QFile f(pth);
        if (!f.open(QIODevice::ReadOnly)) continue;
        const QJsonDocument doc = QJsonDocument::fromJson(f.readAll());
        if (!doc.isObject()) continue;
        const QJsonObject o = doc.object();
        caRed = float(o.value("caRed").toDouble(0.0));
        caBlue = float(o.value("caBlue").toDouble(0.0));
        found = true;
        break;
    }
    if (!found || (std::abs(caRed) < 1e-6f && std::abs(caBlue) < 1e-6f))
        return;
    if (image.isNull() || image.format() != QImage::Format_RGBA8888)
        return;
    QImage src = image;
    const int w = image.width(), h = image.height();
    const float cx = (w - 1) * 0.5f, cy = (h - 1) * 0.5f;
    auto sample = [&](float fx, float fy, int c) -> uchar {
        int x0 = std::clamp(int(std::floor(fx)), 0, w-1);
        int y0 = std::clamp(int(std::floor(fy)), 0, h-1);
        int x1 = std::min(x0+1, w-1), y1 = std::min(y0+1, h-1);
        float tx = fx-x0, ty = fy-y0;
        auto s = [&](int x,int y){ return float(src.constScanLine(y)[x*4+c]); };
        float v = (s(x0,y0)*(1-tx)+s(x1,y0)*tx)*(1-ty) + (s(x0,y1)*(1-tx)+s(x1,y1)*tx)*ty;
        return uchar(std::clamp(v,0.0f,255.0f));
    };
    for (int y = 0; y < h; ++y) {
        uchar* p = image.scanLine(y);
        for (int x = 0; x < w; ++x) {
            const float dx = x-cx, dy = y-cy;
            p[x*4+0] = sample(cx+dx*(1.0f+caRed), cy+dy*(1.0f+caRed), 0);
            p[x*4+2] = sample(cx+dx*(1.0f+caBlue), cy+dy*(1.0f+caBlue), 2);
        }
    }
}

static void applyUnsharpMask(QImage& image, float amount = 0.35f)
{
    if (image.isNull() || image.format() != QImage::Format_RGBA8888)
        return;
    if (image.width() < 3 || image.height() < 3)
        return;

    QImage blurred = image.copy();
    const int w = image.width();
    const int h = image.height();

    // Simple 3x3 box blur as approximation.
    for (int y = 1; y < h - 1; ++y) {
        const uchar* r0 = image.constScanLine(y - 1);
        const uchar* r1 = image.constScanLine(y);
        const uchar* r2 = image.constScanLine(y + 1);
        uchar* dst = blurred.scanLine(y);
        for (int x = 1; x < w - 1; ++x) {
            for (int c = 0; c < 3; ++c) {
                int sum = 0;
                sum += r0[(x - 1) * 4 + c] + r0[x * 4 + c] + r0[(x + 1) * 4 + c];
                sum += r1[(x - 1) * 4 + c] + r1[x * 4 + c] + r1[(x + 1) * 4 + c];
                sum += r2[(x - 1) * 4 + c] + r2[x * 4 + c] + r2[(x + 1) * 4 + c];
                dst[x * 4 + c] = static_cast<uchar>((sum + 4) / 9);
            }
            dst[x * 4 + 3] = 255;
        }
    }

    for (int y = 0; y < h; ++y) {
        uchar* o = image.scanLine(y);
        const uchar* b = blurred.constScanLine(y);
        for (int x = 0; x < w; ++x) {
            float maxDiff = 0.0f;
            for (int c = 0; c < 3; ++c)
                maxDiff = std::max(maxDiff, static_cast<float>(std::abs(o[x * 4 + c] - b[x * 4 + c])));
            // Halo-aware: reduce sharpening on very strong edges, keep in mid-frequency detail.
            const float edge = std::clamp((maxDiff - 8.0f) / 40.0f, 0.0f, 1.0f);
            const float localAmount = amount * (1.0f - 0.7f * edge);
            for (int c = 0; c < 3; ++c) {
                const int orig = o[x * 4 + c];
                const int blur = b[x * 4 + c];
                const int v = static_cast<int>(orig + localAmount * (orig - blur) + 0.5f);
                o[x * 4 + c] = static_cast<uchar>(qBound(0, v, 255));
            }
            o[x * 4 + 3] = 255;
        }
    }
}

enum class BayerPattern {
    RGGB,
    BGGR,
    GRBG,
    GBRG,
    Unknown
};

static BayerPattern parseBayerPattern(const QString& fmt)
{
    const QString f = fmt.toUpper();
    if (f.contains(QStringLiteral("RGGB")))
        return BayerPattern::RGGB;
    if (f.contains(QStringLiteral("BGGR")))
        return BayerPattern::BGGR;
    if (f.contains(QStringLiteral("GRBG")))
        return BayerPattern::GRBG;
    if (f.contains(QStringLiteral("GBRG")))
        return BayerPattern::GBRG;
    return BayerPattern::Unknown;
}

static int parseBitsPerPixel(const QString& fmt)
{
    // Try common suffixes.
    for (int bits : { 16, 14, 12, 10, 8 }) {
        if (fmt.contains(QString::number(bits)))
            return bits;
    }
    return 0;
}

static bool isPackedFormat(const QString& fmt)
{
    const QString f = fmt.toUpper();
    return f.contains(QStringLiteral("CSI2P")) || f.contains(QStringLiteral("MIPI"))
        || f.contains(QStringLiteral("IPU3")) || f.contains(QStringLiteral("PISP_COMP1"));
}

static QImage demosaicBayerToRgb(const HdrRawFrame& frame)
{
    if (frame.data.isEmpty() || frame.size.isEmpty())
        return QImage();

    const int w = frame.size.width();
    const int h = frame.size.height();
    if (w < 4 || h < 4)
        return QImage();

    BayerPattern pattern = parseBayerPattern(frame.pixelFormat);
    if (frame.cfaPattern >= 0) {
        switch (frame.cfaPattern) {
        case 0:
            pattern = BayerPattern::RGGB;
            break;
        case 1:
            pattern = BayerPattern::GRBG;
            break;
        case 2:
            pattern = BayerPattern::GBRG;
            break;
        case 3:
            pattern = BayerPattern::BGGR;
            break;
        default:
            break;
        }
    }
    if (pattern == BayerPattern::Unknown)
        return QImage();

    const bool packed = isPackedFormat(frame.pixelFormat);
    int bpp = frame.bitsPerPixel > 0 ? frame.bitsPerPixel : parseBitsPerPixel(frame.pixelFormat);
    if (bpp <= 0)
        bpp = 16;

    const int bytesPerSample = (bpp > 8) ? 2 : 1;
    const int stride = frame.stride > 0 ? frame.stride : (packed ? ((w * bpp + 7) / 8) : (w * bytesPerSample));
    if (frame.data.size() < stride * h)
        return QImage();

    auto blackFor = [&](int x, int y) -> float {
        const int idx = (y & 1) * 2 + (x & 1);
        int bl = frame.blackLevels[idx];
        if (bl <= 0)
            bl = frame.blackLevel;
        return static_cast<float>(std::max(0, bl));
    };

    auto whiteFor = [&](int x, int y) -> float {
        const int idx = (y & 1) * 2 + (x & 1);
        int wl = frame.whiteLevels[idx];
        if (wl <= 0)
            wl = frame.whiteLevel;
        return static_cast<float>(std::max(frame.blackLevel + 1, wl));
    };

    auto readPacked = [&](const uchar* row, int x) -> int {
        if (bpp == 10) {
            const int group = x / 4;
            const int index = x % 4;
            const int base = group * 5;
            const uchar* p = row + base;
            const int lsb = (p[4] >> (index * 2)) & 0x03;
            return (p[index] << 2) | lsb;
        }
        if (bpp == 12) {
            const int group = x / 2;
            const int index = x % 2;
            const int base = group * 3;
            const uchar* p = row + base;
            if (index == 0)
                return (p[0] << 4) | (p[2] & 0x0F);
            return (p[1] << 4) | ((p[2] >> 4) & 0x0F);
        }
        if (bpp == 14) {
            // 14-bit CSI2P: 4 pixels in 7 bytes.
            const int group = x / 4;
            const int index = x % 4;
            const uchar* p = row + group * 7;
            if (index == 0)
                return (p[0] << 6) | (p[4] & 0x3F);
            if (index == 1)
                return (p[1] << 6) | ((p[4] >> 6) & 0x03) | ((p[5] & 0x0F) << 2);
            if (index == 2)
                return (p[2] << 6) | ((p[5] >> 4) & 0x0F) | ((p[6] & 0x03) << 4);
            return (p[3] << 6) | ((p[6] >> 2) & 0x3F);
        }
        return 0;
    };

    auto readRawInt = [&](int x, int y) -> int {
        x = qBound(0, x, w - 1);
        y = qBound(0, y, h - 1);
        const uchar* row = reinterpret_cast<const uchar*>(frame.data.constData()) + y * stride;
        if (packed)
            return readPacked(row, x);
        if (bytesPerSample == 1)
            return row[x];
        return row[x * 2] | (row[x * 2 + 1] << 8);
    };

    auto readSample = [&](int x, int y) -> float {
        x = qBound(0, x, w - 1);
        y = qBound(0, y, h - 1);
        int raw = readRawInt(x, y);

        // Simple hot-pixel suppression: clamp extreme outliers vs same-color neighbors.
        if (x >= 2 && x < w - 2 && y >= 2 && y < h - 2) {
            const int n1 = readRawInt(x - 2, y);
            const int n2 = readRawInt(x + 2, y);
            const int n3 = readRawInt(x, y - 2);
            const int n4 = readRawInt(x, y + 2);
            int maxN = std::max(std::max(n1, n2), std::max(n3, n4));
            if (raw > maxN + std::max(64, maxN / 8))
                raw = (n1 + n2 + n3 + n4) / 4;
        }

        const float black = blackFor(x, y);
        const float white = whiteFor(x, y);
        const float invRange = 1.0f / std::max(1.0f, white - black);
        const float v = (static_cast<float>(raw) - black) * invRange;
        return std::clamp(v, 0.0f, 1.0f);
    };

    auto isRed = [&](int x, int y) -> bool {
        switch (pattern) {
        case BayerPattern::RGGB:
            return (y % 2 == 0 && x % 2 == 0);
        case BayerPattern::BGGR:
            return (y % 2 == 1 && x % 2 == 1);
        case BayerPattern::GRBG:
            return (y % 2 == 0 && x % 2 == 1);
        case BayerPattern::GBRG:
            return (y % 2 == 1 && x % 2 == 0);
        default:
            return false;
        }
    };
    auto isBlue = [&](int x, int y) -> bool {
        switch (pattern) {
        case BayerPattern::RGGB:
            return (y % 2 == 1 && x % 2 == 1);
        case BayerPattern::BGGR:
            return (y % 2 == 0 && x % 2 == 0);
        case BayerPattern::GRBG:
            return (y % 2 == 1 && x % 2 == 0);
        case BayerPattern::GBRG:
            return (y % 2 == 0 && x % 2 == 1);
        default:
            return false;
        }
    };

    QImage rgb(w, h, QImage::Format_RGBA8888);
    for (int y = 0; y < h; ++y) {
        uchar* dst = rgb.scanLine(y);
        for (int x = 0; x < w; ++x) {
            float r = 0, g = 0, b = 0;
            const bool red = isRed(x, y);
            const bool blue = isBlue(x, y);
            const bool green = !red && !blue;
            if (red) {
                r = readSample(x, y);
                g = (readSample(x - 1, y) + readSample(x + 1, y) + readSample(x, y - 1) + readSample(x, y + 1)) * 0.25f;
                b = (readSample(x - 1, y - 1) + readSample(x + 1, y - 1) + readSample(x - 1, y + 1) + readSample(x + 1, y + 1)) * 0.25f;
            } else if (blue) {
                b = readSample(x, y);
                g = (readSample(x - 1, y) + readSample(x + 1, y) + readSample(x, y - 1) + readSample(x, y + 1)) * 0.25f;
                r = (readSample(x - 1, y - 1) + readSample(x + 1, y - 1) + readSample(x - 1, y + 1) + readSample(x + 1, y + 1)) * 0.25f;
            } else {
                g = readSample(x, y);
                // green on red row / blue row
                const bool redRow = (pattern == BayerPattern::RGGB || pattern == BayerPattern::GRBG) ? (y % 2 == 0) : (y % 2 == 1);
                if (redRow) {
                    r = (readSample(x - 1, y) + readSample(x + 1, y)) * 0.5f;
                    b = (readSample(x, y - 1) + readSample(x, y + 1)) * 0.5f;
                } else {
                    b = (readSample(x - 1, y) + readSample(x + 1, y)) * 0.5f;
                    r = (readSample(x, y - 1) + readSample(x, y + 1)) * 0.5f;
                }
            }

            // Apply simple white balance from metadata.
            r = std::clamp(r * frame.colourGainsR, 0.0f, 1.0f);
            b = std::clamp(b * frame.colourGainsB, 0.0f, 1.0f);

            // Apply colour correction matrix in linear space.
            const float cr = frame.colourCorrectionMatrix[0] * r + frame.colourCorrectionMatrix[1] * g + frame.colourCorrectionMatrix[2] * b;
            const float cg = frame.colourCorrectionMatrix[3] * r + frame.colourCorrectionMatrix[4] * g + frame.colourCorrectionMatrix[5] * b;
            const float cb = frame.colourCorrectionMatrix[6] * r + frame.colourCorrectionMatrix[7] * g + frame.colourCorrectionMatrix[8] * b;
            r = std::clamp(cr, 0.0f, 1.0f);
            g = std::clamp(cg, 0.0f, 1.0f);
            b = std::clamp(cb, 0.0f, 1.0f);

            // Simple gamma for display (approx sRGB).
            r = linearToSrgb(r);
            g = linearToSrgb(g);
            b = linearToSrgb(b);

            dst[x * 4 + 0] = static_cast<uchar>(qBound(0, static_cast<int>(r * 255.0f + 0.5f), 255));
            dst[x * 4 + 1] = static_cast<uchar>(qBound(0, static_cast<int>(g * 255.0f + 0.5f), 255));
            dst[x * 4 + 2] = static_cast<uchar>(qBound(0, static_cast<int>(b * 255.0f + 0.5f), 255));
            dst[x * 4 + 3] = 255;
        }
    }

    return rgb;
}

static HdrRawFrame mergeRawBayerFrames(const QVector<HdrRawFrame>& frames, const QVector<TileGrid>& grids, int referenceIndex)
{
    if (frames.isEmpty())
        return {};

    const HdrRawFrame& ref = frames[referenceIndex];
    BayerPattern pattern = parseBayerPattern(ref.pixelFormat);
    if (ref.cfaPattern >= 0) {
        switch (ref.cfaPattern) {
        case 0:
            pattern = BayerPattern::RGGB;
            break;
        case 1:
            pattern = BayerPattern::GRBG;
            break;
        case 2:
            pattern = BayerPattern::GBRG;
            break;
        case 3:
            pattern = BayerPattern::BGGR;
            break;
        default:
            break;
        }
    }
    if (pattern == BayerPattern::Unknown)
        return {};

    const bool packed = isPackedFormat(ref.pixelFormat);
    int bpp = ref.bitsPerPixel > 0 ? ref.bitsPerPixel : parseBitsPerPixel(ref.pixelFormat);
    if (bpp <= 0)
        bpp = 16;

    const int bytesPerSample = (bpp > 8) ? 2 : 1;
    const int w = ref.size.width();
    const int h = ref.size.height();
    const int inStride = ref.stride > 0 ? ref.stride : (packed ? ((w * bpp + 7) / 8) : (w * bytesPerSample));
    if (ref.data.size() < inStride * h)
        return {};

    // For packed input, write unpacked 16-bit output for simplicity.
    const int outBpp = (packed || bpp > 8) ? 16 : 8;
    const int outBytesPerSample = (outBpp > 8) ? 2 : 1;
    const int outStride = w * outBytesPerSample;

    HdrRawFrame out = ref;
    out.bitsPerPixel = outBpp;
    out.stride = outStride;
    out.pixelFormat = ref.pixelFormat;
    if (packed) {
        // Output is unpacked; normalize format name if needed.
        out.pixelFormat = ref.pixelFormat;
        out.pixelFormat.replace(QStringLiteral("_CSI2P"), QStringLiteral(""));
        out.pixelFormat.replace(QStringLiteral("_MIPI"), QStringLiteral(""));
    }
    out.data = QByteArray(outStride * h, '\0');

    auto readPacked = [&](const uchar* row, int x) -> int {
        if (bpp == 10) {
            const int group = x / 4;
            const int index = x % 4;
            const uchar* p = row + group * 5;
            const int lsb = (p[4] >> (index * 2)) & 0x03;
            return (p[index] << 2) | lsb;
        }
        if (bpp == 12) {
            const int group = x / 2;
            const int index = x % 2;
            const uchar* p = row + group * 3;
            if (index == 0)
                return (p[0] << 4) | (p[2] & 0x0F);
            return (p[1] << 4) | ((p[2] >> 4) & 0x0F);
        }
        if (bpp == 14) {
            const int group = x / 4;
            const int index = x % 4;
            const uchar* p = row + group * 7;
            if (index == 0)
                return (p[0] << 6) | (p[4] & 0x3F);
            if (index == 1)
                return (p[1] << 6) | ((p[4] >> 6) & 0x03) | ((p[5] & 0x0F) << 2);
            if (index == 2)
                return (p[2] << 6) | ((p[5] >> 4) & 0x0F) | ((p[6] & 0x03) << 4);
            return (p[3] << 6) | ((p[6] >> 2) & 0x3F);
        }
        return 0;
    };

    auto readRaw = [&](const HdrRawFrame& f, int x, int y) -> int {
        x = qBound(0, x, w - 1);
        y = qBound(0, y, h - 1);
        const int fPacked = isPackedFormat(f.pixelFormat);
        const int fBpp = f.bitsPerPixel > 0 ? f.bitsPerPixel : parseBitsPerPixel(f.pixelFormat);
        const int fBytesPerSample = (fBpp > 8) ? 2 : 1;
        const int fStride = f.stride > 0 ? f.stride : (fPacked ? ((w * fBpp + 7) / 8) : (w * fBytesPerSample));
        const uchar* row = reinterpret_cast<const uchar*>(f.data.constData()) + y * fStride;
        if (fPacked) {
            // Use frame's own bpp for packed read.
            int fbpp = fBpp;
            if (fbpp == 10) {
                const int group = x / 4;
                const int index = x % 4;
                const uchar* p = row + group * 5;
                const int lsb = (p[4] >> (index * 2)) & 0x03;
                return (p[index] << 2) | lsb;
            }
            if (fbpp == 12) {
                const int group = x / 2;
                const int index = x % 2;
                const uchar* p = row + group * 3;
                if (index == 0)
                    return (p[0] << 4) | (p[2] & 0x0F);
                return (p[1] << 4) | ((p[2] >> 4) & 0x0F);
            }
            if (fbpp == 14) {
                const int group = x / 4;
                const int index = x % 4;
                const uchar* p = row + group * 7;
                if (index == 0)
                    return (p[0] << 6) | (p[4] & 0x3F);
                if (index == 1)
                    return (p[1] << 6) | ((p[4] >> 6) & 0x03) | ((p[5] & 0x0F) << 2);
                if (index == 2)
                    return (p[2] << 6) | ((p[5] >> 4) & 0x0F) | ((p[6] & 0x03) << 4);
                return (p[3] << 6) | ((p[6] >> 2) & 0x3F);
            }
            return 0;
        }
        if (fBytesPerSample == 1)
            return row[x];
        return row[x * 2] | (row[x * 2 + 1] << 8);
    };

    auto writeRaw = [&](int x, int y, int value) {
        uchar* row = reinterpret_cast<uchar*>(out.data.data()) + y * outStride;
        value = qBound(0, value, (outBytesPerSample == 1) ? 255 : 65535);
        if (outBytesPerSample == 1) {
            row[x] = static_cast<uchar>(value);
        } else {
            row[x * 2] = static_cast<uchar>(value & 0xFF);
            row[x * 2 + 1] = static_cast<uchar>((value >> 8) & 0xFF);
        }
    };

    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            int sum = 0;
            int count = 0;
            int refVal = readRaw(ref, x, y);
            int sumSq = 0;

            for (int i = 0; i < frames.size(); ++i) {
                Offset off { 0, 0 };
                if (i != referenceIndex && i < grids.size())
                    off = offsetForPixel(grids[i], x, y);
                // Constrain to even offsets to preserve Bayer phase.
                off.dx &= ~1;
                off.dy &= ~1;
                const int sx = x + off.dx;
                const int sy = y + off.dy;
                if (sx < 0 || sx >= w || sy < 0 || sy >= h)
                    continue;
                const int v = readRaw(frames[i], sx, sy);
                sum += v;
                sumSq += v * v;
                ++count;
            }

            if (count <= 0) {
                writeRaw(x, y, refVal);
                continue;
            }

            const int mean = sum / count;
            int wSum = 0;
            int wCount = 0;
            for (int i = 0; i < frames.size(); ++i) {
                Offset off { 0, 0 };
                if (i != referenceIndex && i < grids.size())
                    off = offsetForPixel(grids[i], x, y);
                off.dx &= ~1;
                off.dy &= ~1;
                const int sx = x + off.dx;
                const int sy = y + off.dy;
                if (sx < 0 || sx >= w || sy < 0 || sy >= h)
                    continue;
                const int v = readRaw(frames[i], sx, sy);
                const int diff = std::abs(v - refVal);
                const int threshold = std::max(4, (ref.whiteLevel - ref.blackLevel) / 64);
                int weight = 4;
                if (diff > threshold * 2)
                    weight = 0;
                else if (diff > threshold)
                    weight = 1;
                if (i == referenceIndex && weight > 0)
                    weight += 1;
                wSum += weight * v;
                wCount += weight;
            }
            if (wCount <= 0) {
                wSum = sum;
                wCount = count;
            }
            writeRaw(x, y, (wSum + wCount / 2) / wCount);
        }
    }

    return out;
}

} // namespace

QString HdrPlusProcessor::name() const
{
    return QStringLiteral("HDR+ Burst");
}

int HdrPlusProcessor::modeId() const
{
    return 200;
}

QImage HdrPlusProcessor::process(const QVector<QImage>& frames) const
{
    QSize size;
    const QVector<QImage> normalized = normalizeFrames(frames, size);
    if (normalized.isEmpty())
        return QImage();
    if (normalized.size() == 1)
        return normalized.first();

    int referenceIndex = normalized.size() / 2;
    uint64_t bestSharpness = 0;
    for (int i = 0; i < normalized.size(); ++i) {
        const uint64_t s = frameSharpness(normalized[i]);
        if (i == 0 || s > bestSharpness) {
            bestSharpness = s;
            referenceIndex = i;
        }
    }
    const QImage& reference = normalized[referenceIndex];
    qDebug() << "HdrPlusProcessor: reference frame" << referenceIndex << "sharpness" << static_cast<qulonglong>(bestSharpness);

    // Allow moderate handshake; scale with image size.
    const int maxShift = qBound(16, std::min(size.width(), size.height()) / 40, 64);

    QVector<TileGrid> grids;
    grids.resize(normalized.size());
    for (int i = 0; i < normalized.size(); ++i) {
        if (i == referenceIndex)
            continue;
        const Offset global = estimateGlobalTranslation(reference, normalized[i], maxShift);
        grids[i] = estimateTileOffsets(reference, normalized[i], global, maxShift);
        qDebug() << "HdrPlusProcessor: frame" << i << "global offset" << global.dx << global.dy
                 << "tiles" << grids[i].cols << "x" << grids[i].rows;
    }

    const float noiseSigma = estimateNoiseLevel(normalized, grids, referenceIndex);
    auto meanLuma = [](const QImage& img) -> float {
        if (img.isNull()) return 0.0f;
        double s = 0; int n = 0;
        for (int y = 0; y < img.height(); y += 4)
            for (int x = 0; x < img.width(); x += 4) {
                const uchar* p = img.constScanLine(y) + x * 4;
                s += 0.2126 * p[0] + 0.7152 * p[1] + 0.0722 * p[2];
                ++n;
            }
        return n > 0 ? float(s / (n * 255.0)) : 0.0f;
    };
    qDebug() << "HdrPlusProcessor: merging" << normalized.size() << "frames, size" << size << "noiseSigma" << noiseSigma;
    for (int i = 0; i < normalized.size(); ++i)
        qDebug() << "  frame" << i << "mean" << meanLuma(normalized[i]);
    QImage merged = mergeWithTileOffsets(normalized, grids, referenceIndex, noiseSigma);
    qDebug() << "HdrPlusProcessor: merge done, null" << merged.isNull() << "mean" << meanLuma(merged);
    if (!merged.isNull()) {
        qDebug() << "HdrPlusProcessor: exposure fusion tone map";
        try {
            applyExposureFusionToneMap(merged);
            qDebug() << "after exposure fusion mean" << meanLuma(merged);
        } catch (const std::exception& e) {
            qDebug() << "exception in exposure fusion:" << e.what();
        } catch (...) {
            qDebug() << "unknown exception in exposure fusion";
        }
        applyChromaDenoise(merged);
        qDebug() << "after chroma denoise mean" << meanLuma(merged);
        applyDehaze(merged);
        qDebug() << "after dehaze mean" << meanLuma(merged);
        applyCACorrection(merged);
        applyPyramidSharpen(merged, 0.20f);
        qDebug() << "after sharpen mean" << meanLuma(merged);
        applyGlobalToneAdjustment(merged);
        qDebug() << "after global tone mean" << meanLuma(merged);
        applyBlueNoiseDither(merged);
        qDebug() << "HdrPlusProcessor: postprocess done mean" << meanLuma(merged);
    }
    return merged;
}

QImage HdrPlusProcessor::processBracket(const QVector<QImage>& frames,
                                        const QVector<float>& exposureFactors) const
{
    qDebug() << "HdrPlusProcessor: fusing exposure bracket" << frames.size()
             << "frames, factors" << exposureFactors;
    QImage merged = fuseExposureBracket(frames, exposureFactors);
    if (merged.isNull()) {
        qWarning() << "HdrPlusProcessor: bracket fusion failed";
        return QImage();
    }
    qDebug() << "HdrPlusProcessor: bracket fused mean" << imageMeanLuma(merged);

    try {
        applyChromaDenoise(merged);
        applyDehaze(merged);
        applyCACorrection(merged);
        // No aggressive sharpening or dithering on the bracket path: residual
        // registration error around a bright lamp only turns into a visible
        // halo/artifact, and an ordered dither pattern shows up in flat whites.
        applyGlobalToneAdjustment(merged);
    } catch (const std::exception& e) {
        qWarning() << "HdrPlusProcessor: bracket postprocess failed:" << e.what();
    } catch (...) {
        qWarning() << "HdrPlusProcessor: unknown bracket postprocess failure";
    }
    qDebug() << "HdrPlusProcessor: bracket postprocess done mean" << imageMeanLuma(merged);
    return merged;
}

QImage HdrPlusProcessor::processRaw(const QVector<HdrRawFrame>& frames) const
{
    if (frames.isEmpty())
        return QImage();

    qDebug() << "HdrPlusProcessor: processing RAW burst, frames" << frames.size() << "format" << frames.first().pixelFormat
             << "size" << frames.first().size << "bits" << frames.first().bitsPerPixel;

    RawPipeline rawPipeline;
    // The 2x RAW super-resolution path currently breaks the Bayer phase:
    // samples are splatted only to even HR coordinates but the demosaicer
    // still sees the original CFA. Keep the standard LR merge until that
    // path is redesigned with an explicit tiled CFA.
    QImage merged = rawPipeline.processBurst(frames, 1);
    auto meanLuma = [](const QImage& img) -> float {
        if (img.isNull()) return 0.0f;
        double s = 0; int n = 0;
        for (int y = 0; y < img.height(); y += 4)
            for (int x = 0; x < img.width(); x += 4) {
                const uchar* p = img.constScanLine(y) + x * 4;
                s += 0.2126 * p[0] + 0.7152 * p[1] + 0.0722 * p[2];
                ++n;
            }
        return n > 0 ? float(s / (n * 255.0)) : 0.0f;
    };
    qDebug() << "processRaw: merged mean" << meanLuma(merged);
    if (!merged.isNull()) {
        try {
            applyExposureFusionToneMap(merged);
            qDebug() << "processRaw: after exposure fusion mean" << meanLuma(merged);
            applyChromaDenoise(merged);
            applyDehaze(merged);
            qDebug() << "processRaw: after dehaze mean" << meanLuma(merged);
            applyPyramidSharpen(merged, 0.20f);
            applyGlobalToneAdjustment(merged);
            applyBlueNoiseDither(merged);
            qDebug() << "processRaw: final mean" << meanLuma(merged);
        } catch (const std::exception& e) {
            qWarning() << "HdrPlusProcessor: RAW postprocess failed:" << e.what();
        } catch (...) {
            qWarning() << "HdrPlusProcessor: unknown RAW postprocess failure";
        }
        return merged;
    }

    // Fallback: demosaic individually and reuse RGB pipeline.
    QVector<QImage> rgbFrames;
    rgbFrames.reserve(frames.size());
    for (const HdrRawFrame& frame : frames) {
        QImage rgb = rawPipeline.demosaic(frame);
        if (!rgb.isNull())
            rgbFrames.append(rgb);
    }
    if (rgbFrames.isEmpty())
        return QImage();
    return process(rgbFrames);
}

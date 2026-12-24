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

#include "rawpipeline.h"

#include <QDebug>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStandardPaths>
#include <QtGlobal>

#include <QThread>

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <cstdint>
#include <limits>
#include <vector>

namespace {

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
            gray[static_cast<size_t>(y * w + x)] = static_cast<uint8_t>((77 * p[0] + 150 * p[1] + 29 * p[2]) >> 8);
        }
    }
    return gray;
}

static std::vector<uint8_t> rawToGrayscale2x2(const HdrRawFrame& f)
{
    const int w = f.size.width();
    const int h = f.size.height();
    const int gw = std::max(1, w / 2);
    const int gh = std::max(1, h / 2);
    std::vector<uint8_t> gray(static_cast<size_t>(gw) * gh, 0);
    if (f.data.isEmpty() || w < 2 || h < 2)
        return gray;
    const bool packed = RawPipeline::isPackedFormat(f.pixelFormat);
    const int bpp = f.bitsPerPixel > 0 ? f.bitsPerPixel : RawPipeline::parseBitsPerPixel(f.pixelFormat);
    const int bps = (bpp > 8) ? 2 : 1;
    const int stride = f.stride > 0 ? f.stride : (packed ? ((w * bpp + 7) / 8) : (w * bps));
    if (stride <= 0 || static_cast<qint64>(stride) * h > f.data.size())
        return gray;
    const int safeBpp = qBound(8, bpp, 24);
    const float maxV = float((uint32_t(1) << safeBpp) - 1);
    auto read = [&](int x, int y) -> float {
        x = std::clamp(x, 0, w - 1);
        y = std::clamp(y, 0, h - 1);
        const uchar* row = reinterpret_cast<const uchar*>(f.data.constData()) + y * stride;
        int v = 0;
        if (packed) {
            v = RawPipeline::readPackedSample(row, x, bpp);
        } else if (bps == 1) {
            v = row[x];
        } else {
            v = row[x * 2] | (row[x * 2 + 1] << 8);
        }
        return float(v) / maxV;
    };
    for (int y = 0; y < gh; ++y) {
        for (int x = 0; x < gw; ++x) {
            const int sx = x * 2;
            const int sy = y * 2;
            const float v = (read(sx, sy) + read(sx + 1, sy) + read(sx, sy + 1) + read(sx + 1, sy + 1)) * 0.25f;
            gray[static_cast<size_t>(y) * gw + x] = uint8_t(std::clamp(v * 255.0f, 0.0f, 255.0f));
        }
    }
    return gray;
}

using Cpx = std::complex<float>;

static void fft1d(Cpx* data, int n, bool inverse)
{
    for (int i = 1, j = 0; i < n; ++i) {
        int bit = n >> 1;
        for (; j & bit; bit >>= 1)
            j ^= bit;
        j ^= bit;
        if (i < j)
            std::swap(data[i], data[j]);
    }
    for (int len = 2; len <= n; len <<= 1) {
        const float ang = 2.0f * float(M_PI) / float(len) * (inverse ? 1.0f : -1.0f);
        const Cpx wlen(std::cos(ang), std::sin(ang));
        for (int i = 0; i < n; i += len) {
            Cpx w(1.0f, 0.0f);
            for (int j = 0; j < (len >> 1); ++j) {
                const Cpx u = data[i + j];
                const Cpx v = data[i + j + (len >> 1)] * w;
                data[i + j] = u + v;
                data[i + j + (len >> 1)] = u - v;
                w *= wlen;
            }
        }
    }
    if (inverse) {
        for (int i = 0; i < n; ++i)
            data[i] /= float(n);
    }
}

static void fft2d(std::vector<Cpx>& a, int n, bool inverse)
{
    std::vector<Cpx> tmp(n);
    for (int y = 0; y < n; ++y)
        fft1d(&a[y * n], n, inverse);
    for (int x = 0; x < n; ++x) {
        for (int y = 0; y < n; ++y)
            tmp[y] = a[y * n + x];
        fft1d(tmp.data(), n, inverse);
        for (int y = 0; y < n; ++y)
            a[y * n + x] = tmp[y];
    }
}

static std::vector<float> raisedCosineWindow2d(int n)
{
    std::vector<float> w(n * n);
    for (int y = 0; y < n; ++y) {
        const float wy = 0.5f - 0.5f * std::cos(2.0f * float(M_PI) * (y + 0.5f) / float(n));
        for (int x = 0; x < n; ++x) {
            const float wx = 0.5f - 0.5f * std::cos(2.0f * float(M_PI) * (x + 0.5f) / float(n));
            w[y * n + x] = wx * wy;
        }
    }
    return w;
}

static float noiseShapeFactor(int wx, int wy, int n)
{
    const float fx = std::min(wx, n - wx) / float(n / 2);
    const float fy = std::min(wy, n - wy) / float(n / 2);
    const float f = std::sqrt(fx * fx + fy * fy) / std::sqrt(2.0f);
    return 1.0f + 1.5f * f;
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
            sad += static_cast<uint64_t>(std::abs(int(ref[refRow + x]) - int(img[imgRow + x + dx])));
        }
    }
    const uint64_t area = static_cast<uint64_t>(x1 - x0) * static_cast<uint64_t>(y1 - y0);
    return sad * 1000 / std::max<uint64_t>(1, area);
}

static uint64_t sadTileAtOffset(const std::vector<uint8_t>& ref, const std::vector<uint8_t>& img,
    int w, int h, int tileX, int tileY, int tileW, int tileH, int dx, int dy)
{
    const int x0 = std::max({ tileX, 0, -dx });
    const int x1 = std::min({ tileX + tileW, w, w - dx });
    const int y0 = std::max({ tileY, 0, -dy });
    const int y1 = std::min({ tileY + tileH, h, h - dy });
    if (x1 <= x0 || y1 <= y0)
        return std::numeric_limits<uint64_t>::max() / 4;
    uint64_t sad = 0;
    for (int y = y0; y < y1; ++y) {
        const size_t refRow = static_cast<size_t>(y * w);
        const size_t imgRow = static_cast<size_t>((y + dy) * w);
        for (int x = x0; x < x1; ++x)
            sad += static_cast<uint64_t>(std::abs(int(ref[refRow + x]) - int(img[imgRow + x + dx])));
    }
    const uint64_t area = static_cast<uint64_t>(x1 - x0) * static_cast<uint64_t>(y1 - y0);
    return sad * 1000 / std::max<uint64_t>(1, area);
}

static uint64_t ssdAtOffset(const std::vector<uint8_t>& ref, const std::vector<uint8_t>& img, int w, int h, int dx, int dy, int border)
{
    const int x0 = std::max(border, -dx);
    const int x1 = std::min(w - border, w - dx);
    const int y0 = std::max(border, -dy);
    const int y1 = std::min(h - border, h - dy);
    if (x1 <= x0 || y1 <= y0)
        return std::numeric_limits<uint64_t>::max() / 4;
    uint64_t ssd = 0;
    for (int y = y0; y < y1; ++y) {
        const size_t refRow = static_cast<size_t>(y * w);
        const size_t imgRow = static_cast<size_t>((y + dy) * w);
        for (int x = x0; x < x1; ++x) {
            const int d = int(ref[refRow + x]) - int(img[imgRow + x + dx]);
            ssd += static_cast<uint64_t>(d * d);
        }
    }
    const uint64_t area = static_cast<uint64_t>(x1 - x0) * static_cast<uint64_t>(y1 - y0);
    return ssd * 1000 / std::max<uint64_t>(1, area);
}

static RawOffset bestShiftFFT_L2(const std::vector<uint8_t>& ref, const std::vector<uint8_t>& img, int w, int h, int maxShift)
{
    // FFT-based cross-correlation for coarse L2 alignment. Maximizes sum(ref*img_shifted).
    int n = 1;
    while (n < std::max(w, h))
        n <<= 1;
    // Limit FFT size for memory.
    if (n > 1024) {
        // Fall back to direct L2 on large levels.
        RawOffset best { 0, 0 };
        uint64_t bestSsd = ssdAtOffset(ref, img, w, h, 0, 0, std::max(2, std::min(w, h) / 16));
        const int border = std::max(2, std::min(w, h) / 16);
        for (int dy = -maxShift; dy <= maxShift; ++dy)
            for (int dx = -maxShift; dx <= maxShift; ++dx) {
                uint64_t s = ssdAtOffset(ref, img, w, h, dx, dy, border);
                if (s < bestSsd) {
                    bestSsd = s;
                    best = { float(dx), float(dy) };
                }
            }
        return best;
    }
    std::vector<Cpx> A(n * n, Cpx(0, 0)), B(n * n, Cpx(0, 0));
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            A[y * n + x] = Cpx(float(ref[y * w + x]), 0.0f);
            B[y * n + x] = Cpx(float(img[y * w + x]), 0.0f);
        }
    fft2d(A, n, false);
    fft2d(B, n, false);
    for (int i = 0; i < n * n; ++i)
        A[i] = A[i] * std::conj(B[i]);
    fft2d(A, n, true);

    RawOffset best { 0, 0 };
    float bestVal = -1e30f;
    for (int dy = -maxShift; dy <= maxShift; ++dy) {
        for (int dx = -maxShift; dx <= maxShift; ++dx) {
            int sy = (dy + n) % n;
            int sx = (dx + n) % n;
            float v = A[sy * n + sx].real();
            if (v > bestVal) {
                bestVal = v;
                best = { float(dx), float(dy) };
            }
        }
    }
    return best;
}

static RawOffset refineSubpixelL2(const std::vector<uint8_t>& ref, const std::vector<uint8_t>& img,
    int w, int h, RawOffset best, int maxShift, int border)
{
    const int ux = qBound(-maxShift, static_cast<int>(std::lround(best.dx)), maxShift);
    const int uy = qBound(-maxShift, static_cast<int>(std::lround(best.dy)), maxShift);

    // Collect 3x3 D2 (SSD) neighbourhood.
    double A[6] = { 0, 0, 0, 0, 0, 0 }; // a,b,c,d,e,f for a u^2 + b u v + c v^2 + d u + e v + f
    // Build least-squares via normal equations for 6 params using 9 samples.
    // We accumulate sums.
    double S[6][6] = { { 0 } };
    double rhs[6] = { 0 };
    for (int dv = -1; dv <= 1; ++dv) {
        for (int du = -1; du <= 1; ++du) {
            int x = ux + du;
            int y = uy + dv;
            if (std::abs(x) > maxShift || std::abs(y) > maxShift)
                continue;
            uint64_t ssd = ssdAtOffset(ref, img, w, h, x, y, border);
            double val = static_cast<double>(ssd);
            double u = du, v = dv;
            double basis[6] = { u * u, u * v, v * v, u, v, 1.0 };
            for (int i = 0; i < 6; ++i) {
                rhs[i] += basis[i] * val;
                for (int j = 0; j < 6; ++j)
                    S[i][j] += basis[i] * basis[j];
            }
        }
    }

    // Solve 6x6 linear system by Gaussian elimination.
    double M[6][7];
    for (int i = 0; i < 6; ++i) {
        for (int j = 0; j < 6; ++j)
            M[i][j] = S[i][j];
        M[i][6] = rhs[i];
    }
    for (int col = 0; col < 6; ++col) {
        // pivot
        int piv = col;
        double bestabs = std::abs(M[col][col]);
        for (int r = col + 1; r < 6; ++r) {
            if (std::abs(M[r][col]) > bestabs) {
                bestabs = std::abs(M[r][col]);
                piv = r;
            }
        }
        if (bestabs < 1e-12)
            return best;
        if (piv != col)
            for (int c = 0; c <= 6; ++c)
                std::swap(M[col][c], M[piv][c]);
        double div = M[col][col];
        for (int c = 0; c <= 6; ++c)
            M[col][c] /= div;
        for (int r = 0; r < 6; ++r) {
            if (r == col)
                continue;
            double factor = M[r][col];
            for (int c = 0; c <= 6; ++c)
                M[r][c] -= factor * M[col][c];
        }
    }
    for (int i = 0; i < 6; ++i)
        A[i] = M[i][6];

    // Gradient: 2a u + b v + d = 0; b u + 2c v + e = 0.
    double a = A[0], b = A[1], c = A[2], d = A[3], e = A[4];
    double det = 4.0 * a * c - b * b;
    if (std::abs(det) < 1e-12)
        return best;
    double su = -(2.0 * c * d - b * e) / det;
    double sv = -(2.0 * a * e - b * d) / det;
    su = std::clamp(su, -0.5, 0.5);
    sv = std::clamp(sv, -0.5, 0.5);
    return { static_cast<float>(ux + su), static_cast<float>(uy + sv) };
}

static inline float linearToSrgb(float c)
{
    c = std::clamp(c, 0.0f, 1.0f);
    if (c <= 0.0031308f)
        return 12.92f * c;
    return 1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f;
}

static void dct8x8(const float in[64], float out[64])
{
    static const float c[8][8] = {
        { 0.3535533906f, 0.3535533906f, 0.3535533906f, 0.3535533906f, 0.3535533906f, 0.3535533906f, 0.3535533906f, 0.3535533906f },
        { 0.4903926402f, 0.4157348062f, 0.2777851165f, 0.0975451610f, -0.0975451610f, -0.2777851165f, -0.4157348062f, -0.4903926402f },
        { 0.4619397663f, 0.1913417162f, -0.1913417162f, -0.4619397663f, -0.4619397663f, -0.1913417162f, 0.1913417162f, 0.4619397663f },
        { 0.4157348062f, -0.0975451610f, -0.4903926402f, -0.2777851165f, 0.2777851165f, 0.4903926402f, 0.0975451610f, -0.4157348062f },
        { 0.3535533906f, -0.3535533906f, -0.3535533906f, 0.3535533906f, 0.3535533906f, -0.3535533906f, -0.3535533906f, 0.3535533906f },
        { 0.2777851165f, -0.4903926402f, 0.0975451610f, 0.4157348062f, -0.4157348062f, -0.0975451610f, 0.4903926402f, -0.2777851165f },
        { 0.1913417162f, -0.4619397663f, 0.4619397663f, -0.1913417162f, -0.1913417162f, 0.4619397663f, -0.4619397663f, 0.1913417162f },
        { 0.0975451610f, -0.2777851165f, 0.4157348062f, -0.4903926402f, 0.4903926402f, -0.4157348062f, 0.2777851165f, -0.0975451610f },
    };
    float tmp[64];
    for (int y = 0; y < 8; ++y)
        for (int u = 0; u < 8; ++u) {
            float s = 0.0f;
            for (int x = 0; x < 8; ++x)
                s += c[u][x] * in[y * 8 + x];
            tmp[y * 8 + u] = s;
        }
    for (int u = 0; u < 8; ++u)
        for (int v = 0; v < 8; ++v) {
            float s = 0.0f;
            for (int y = 0; y < 8; ++y)
                s += c[v][y] * tmp[y * 8 + u];
            out[v * 8 + u] = s;
        }
}

static void idct8x8(const float in[64], float out[64])
{
    static const float c[8][8] = {
        { 0.3535533906f, 0.3535533906f, 0.3535533906f, 0.3535533906f, 0.3535533906f, 0.3535533906f, 0.3535533906f, 0.3535533906f },
        { 0.4903926402f, 0.4157348062f, 0.2777851165f, 0.0975451610f, -0.0975451610f, -0.2777851165f, -0.4157348062f, -0.4903926402f },
        { 0.4619397663f, 0.1913417162f, -0.1913417162f, -0.4619397663f, -0.4619397663f, -0.1913417162f, 0.1913417162f, 0.4619397663f },
        { 0.4157348062f, -0.0975451610f, -0.4903926402f, -0.2777851165f, 0.2777851165f, 0.4903926402f, 0.0975451610f, -0.4157348062f },
        { 0.3535533906f, -0.3535533906f, -0.3535533906f, 0.3535533906f, 0.3535533906f, -0.3535533906f, -0.3535533906f, 0.3535533906f },
        { 0.2777851165f, -0.4903926402f, 0.0975451610f, 0.4157348062f, -0.4157348062f, -0.0975451610f, 0.4903926402f, -0.2777851165f },
        { 0.1913417162f, -0.4619397663f, 0.4619397663f, -0.1913417162f, -0.1913417162f, 0.4619397663f, -0.4619397663f, 0.1913417162f },
        { 0.0975451610f, -0.2777851165f, 0.4157348062f, -0.4903926402f, 0.4903926402f, -0.4157348062f, 0.2777851165f, -0.0975451610f },
    };
    float tmp[64];
    for (int y = 0; y < 8; ++y)
        for (int x = 0; x < 8; ++x) {
            float s = 0.0f;
            for (int v = 0; v < 8; ++v)
                s += c[v][y] * in[v * 8 + x];
            tmp[y * 8 + x] = s;
        }
    for (int y = 0; y < 8; ++y)
        for (int x = 0; x < 8; ++x) {
            float s = 0.0f;
            for (int u = 0; u < 8; ++u)
                s += c[u][x] * tmp[y * 8 + u];
            out[y * 8 + x] = s;
        }
}

static float noiseVarFor(const HdrRawFrame& frame, int x, int y, float signal, float gain)
{
    const int ch = (y & 1) * 2 + (x & 1);
    float a = frame.noiseModelACh[ch];
    float b = frame.noiseModelBCh[ch];
    if (a <= 0.0f && b <= 0.0f) {
        a = frame.noiseModelA;
        b = frame.noiseModelB;
    }
    if (a > 0.0f || b > 0.0f)
        return std::max(1.0f, a * std::max(0.0f, signal) + b);
    // Fallback heuristic: shot + read noise in raw DN^2.
    const float g = std::max(1.0f, gain);
    return std::max(1.0f, 4.0f * g * g + std::max(0.0f, signal) * g * 0.5f);
}

} // namespace

RawPipeline::BayerPattern RawPipeline::parseBayerPattern(const QString& fmt, int cfaPattern)
{
    if (cfaPattern >= 0) {
        switch (cfaPattern) {
        case 0:
            return BayerPattern::RGGB;
        case 1:
            return BayerPattern::GRBG;
        case 2:
            return BayerPattern::GBRG;
        case 3:
            return BayerPattern::BGGR;
        default:
            break;
        }
    }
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

int RawPipeline::parseBitsPerPixel(const QString& fmt)
{
    for (int bits : { 16, 14, 12, 10, 8 }) {
        if (fmt.contains(QString::number(bits)))
            return bits;
    }
    return 0;
}

bool RawPipeline::isPackedFormat(const QString& fmt)
{
    const QString f = fmt.toUpper();
    return f.contains(QStringLiteral("CSI2P")) || f.contains(QStringLiteral("MIPI"))
        || f.contains(QStringLiteral("IPU3")) || f.contains(QStringLiteral("PISP_COMP1"));
}

int RawPipeline::readPackedSample(const uchar* row, int x, int bpp)
{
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
}

float RawPipeline::blackFor(const HdrRawFrame& frame, int x, int y)
{
    const int idx = (y & 1) * 2 + (x & 1);
    int bl = frame.blackLevels[idx];
    if (bl <= 0)
        bl = frame.blackLevel;
    return static_cast<float>(std::max(0, bl));
}

float RawPipeline::whiteFor(const HdrRawFrame& frame, int x, int y)
{
    const int idx = (y & 1) * 2 + (x & 1);
    int wl = frame.whiteLevels[idx];
    if (wl <= 0)
        wl = frame.whiteLevel;
    return static_cast<float>(std::max(frame.blackLevel + 1, wl));
}

RawOffset RawPipeline::estimateGlobalTranslation(const QImage& reference, const QImage& frame, int maxShift) const
{
    if (reference.size() != frame.size() || reference.isNull() || frame.isNull())
        return {};
    const int scales[] = { 8, 4, 2, 1 };
    RawOffset best { 0, 0 };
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
        RawOffset localBest { best.dx / scale, best.dy / scale };
        uint64_t bestSad = sadAtOffset(refGray, frmGray, w, h, localBest.dx, localBest.dy, border);
        for (int dy = static_cast<int>(localBest.dy) - searchRadius; dy <= static_cast<int>(localBest.dy) + searchRadius; ++dy) {
            for (int dx = static_cast<int>(localBest.dx) - searchRadius; dx <= static_cast<int>(localBest.dx) + searchRadius; ++dx) {
                if (std::abs(dx) > scaledMax || std::abs(dy) > scaledMax)
                    continue;
                const uint64_t sad = sadAtOffset(refGray, frmGray, w, h, dx, dy, border);
                if (sad < bestSad) {
                    bestSad = sad;
                    localBest = { static_cast<float>(dx), static_cast<float>(dy) };
                }
            }
        }
        // Subpixel parabolic refinement at finest scale.
        if (scale == 1) {
            auto sadF = [&](int dx, int dy) -> float {
                return static_cast<float>(sadAtOffset(refGray, frmGray, w, h, dx, dy, border));
            };
            const int bx = static_cast<int>(std::lround(localBest.dx));
            const int by = static_cast<int>(std::lround(localBest.dy));
            const float sL = sadF(bx - 1, by), sR = sadF(bx + 1, by), sC = sadF(bx, by);
            const float sU = sadF(bx, by - 1), sD = sadF(bx, by + 1);
            const float denomX = sL - 2.0f * sC + sR;
            const float denomY = sU - 2.0f * sC + sD;
            if (std::abs(denomX) > 1e-3f)
                localBest.dx = bx + std::clamp(0.5f * (sL - sR) / denomX, -0.5f, 0.5f);
            if (std::abs(denomY) > 1e-3f)
                localBest.dy = by + std::clamp(0.5f * (sU - sD) / denomY, -0.5f, 0.5f);
        }
        best = { localBest.dx * scale, localBest.dy * scale };
    }
    best.dx = qBound(static_cast<float>(-maxShift), best.dx, static_cast<float>(maxShift));
    best.dy = qBound(static_cast<float>(-maxShift), best.dy, static_cast<float>(maxShift));
    return best;
}

RawOffset RawPipeline::estimateGlobalTranslationRaw(const HdrRawFrame& reference, const HdrRawFrame& frame, int maxShift) const
{
    if (reference.size != frame.size || reference.data.isEmpty() || frame.data.isEmpty())
        return {};
    // Paper: align on 2x2 downsampled grayscale raw, coarse-to-fine pyramid.
    // Coarse levels: FFT L2/cross-correlation. Finest: L1.
    const std::vector<uint8_t> ref0 = rawToGrayscale2x2(reference);
    const std::vector<uint8_t> frm0 = rawToGrayscale2x2(frame);
    const int w0 = std::max(1, reference.size.width() / 2);
    const int h0 = std::max(1, reference.size.height() / 2);
    const int scales[] = { 8, 4, 2, 1 }; // relative to 2x2-downsampled image
    RawOffset best { 0, 0 };
    for (int scale : scales) {
        const int w = std::max(1, w0 / scale);
        const int h = std::max(1, h0 / scale);
        if (w < 16 || h < 16)
            continue;
        std::vector<uint8_t> refGray(static_cast<size_t>(w) * h), frmGray(static_cast<size_t>(w) * h);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                const int sx = std::min(w0 - 1, x * scale);
                const int sy = std::min(h0 - 1, y * scale);
                refGray[y * w + x] = ref0[sy * w0 + sx];
                frmGray[y * w + x] = frm0[sy * w0 + sx];
            }
        const int scaledMax = std::max(1, maxShift / (2 * scale)); // maxShift is in raw pixels
        const int border = std::max(2, std::min(w, h) / 16);
        RawOffset localBest { best.dx / (2.0f * scale), best.dy / (2.0f * scale) };

        if (scale >= 2) {
            // Coarse levels: FFT L2/cross-correlation.
            RawOffset fftBest = bestShiftFFT_L2(refGray, frmGray, w, h, scaledMax);
            // Paper: subpixel alignment via quadratic fit to 3x3 D2 neighbourhood.
            localBest = refineSubpixelL2(refGray, frmGray, w, h, fftBest, scaledMax, border);
        } else {
            // Finest level: L1.
            uint64_t bestSad = sadAtOffset(refGray, frmGray, w, h, int(std::lround(localBest.dx)), int(std::lround(localBest.dy)), border);
            const int searchRadius = 2;
            for (int dy = int(std::lround(localBest.dy)) - searchRadius; dy <= int(std::lround(localBest.dy)) + searchRadius; ++dy) {
                for (int dx = int(std::lround(localBest.dx)) - searchRadius; dx <= int(std::lround(localBest.dx)) + searchRadius; ++dx) {
                    if (std::abs(dx) > scaledMax || std::abs(dy) > scaledMax)
                        continue;
                    const uint64_t sad = sadAtOffset(refGray, frmGray, w, h, dx, dy, border);
                    if (sad < bestSad) {
                        bestSad = sad;
                        localBest = { float(dx), float(dy) };
                    }
                }
            }
            // Subpixel parabolic refinement.
            auto sadF = [&](int dx, int dy) -> float { return float(sadAtOffset(refGray, frmGray, w, h, dx, dy, border)); };
            const int bx = int(std::lround(localBest.dx));
            const int by = int(std::lround(localBest.dy));
            const float sL = sadF(bx - 1, by), sR = sadF(bx + 1, by), sC = sadF(bx, by);
            const float sU = sadF(bx, by - 1), sD = sadF(bx, by + 1);
            const float denomX = sL - 2.0f * sC + sR;
            const float denomY = sU - 2.0f * sC + sD;
            if (std::abs(denomX) > 1e-3f)
                localBest.dx = bx + std::clamp(0.5f * (sL - sR) / denomX, -0.5f, 0.5f);
            if (std::abs(denomY) > 1e-3f)
                localBest.dy = by + std::clamp(0.5f * (sU - sD) / denomY, -0.5f, 0.5f);
        }
        best = { localBest.dx * (2.0f * scale), localBest.dy * (2.0f * scale) };
    }
    best.dx = qBound(float(-maxShift), best.dx, float(maxShift));
    best.dy = qBound(float(-maxShift), best.dy, float(maxShift));
    return best;
}

RawTileGrid RawPipeline::estimateTileOffsets(const QImage& reference, const QImage& frame, RawOffset global, int maxShift) const
{
    RawTileGrid grid;
    if (reference.size() != frame.size() || reference.isNull() || frame.isNull())
        return grid;
    const int scale = 2;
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
            RawOffset base { global.dx / scale, global.dy / scale };
            const int bdx = static_cast<int>(std::lround(base.dx));
            const int bdy = static_cast<int>(std::lround(base.dy));
            uint64_t bestSad = sadTileAtOffset(refGray, frmGray, w, h, tileX, tileY, tileW, tileH, bdx, bdy);
            RawOffset best { static_cast<float>(bdx), static_cast<float>(bdy) };
            for (int dy = bdy - searchRadius; dy <= bdy + searchRadius; ++dy) {
                for (int dx = bdx - searchRadius; dx <= bdx + searchRadius; ++dx) {
                    if (std::abs(dx) > scaledMax || std::abs(dy) > scaledMax)
                        continue;
                    const uint64_t sad = sadTileAtOffset(refGray, frmGray, w, h, tileX, tileY, tileW, tileH, dx, dy);
                    if (sad < bestSad) {
                        bestSad = sad;
                        best = { static_cast<float>(dx), static_cast<float>(dy) };
                    }
                }
            }
            // Subpixel parabolic refinement.
            {
                auto sadF = [&](int dx, int dy) -> float {
                    return static_cast<float>(sadTileAtOffset(refGray, frmGray, w, h, tileX, tileY, tileW, tileH, dx, dy));
                };
                const int ix = static_cast<int>(std::lround(best.dx));
                const int iy = static_cast<int>(std::lround(best.dy));
                const float sL = sadF(ix - 1, iy), sR = sadF(ix + 1, iy), sC = sadF(ix, iy);
                const float sU = sadF(ix, iy - 1), sD = sadF(ix, iy + 1);
                const float denomX = sL - 2.0f * sC + sR;
                const float denomY = sU - 2.0f * sC + sD;
                if (std::abs(denomX) > 1e-3f)
                    best.dx = ix + std::clamp(0.5f * (sL - sR) / denomX, -0.5f, 0.5f);
                if (std::abs(denomY) > 1e-3f)
                    best.dy = iy + std::clamp(0.5f * (sU - sD) / denomY, -0.5f, 0.5f);
            }
            const size_t idx = static_cast<size_t>(ty * grid.cols + tx);
            grid.offsets[idx] = { qBound(static_cast<float>(-maxShift), best.dx * scale, static_cast<float>(maxShift)),
                qBound(static_cast<float>(-maxShift), best.dy * scale, static_cast<float>(maxShift)) };
            grid.motion[idx] = static_cast<float>(bestSad);
        }
    }
    return grid;
}

RawTileGrid RawPipeline::estimateTileOffsetsRaw(const HdrRawFrame& reference, const HdrRawFrame& frame, RawOffset global, int maxShift) const
{
    RawTileGrid grid;
    if (reference.size != frame.size || reference.data.isEmpty() || frame.data.isEmpty())
        return grid;
    // Align on 2x2 downsampled raw grayscale.
    const std::vector<uint8_t> refGray = rawToGrayscale2x2(reference);
    const std::vector<uint8_t> frmGray = rawToGrayscale2x2(frame);
    const int w0 = std::max(1, reference.size.width() / 2);
    const int h0 = std::max(1, reference.size.height() / 2);
    // Use half-res for tiles (another 2x) for speed, then refine with L1 at finest.
    const int scale = 2;
    const int w = std::max(1, w0 / scale);
    const int h = std::max(1, h0 / scale);
    std::vector<uint8_t> refS(static_cast<size_t>(w) * h), frmS(static_cast<size_t>(w) * h);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            refS[y * w + x] = refGray[std::min(h0 - 1, y * scale) * w0 + std::min(w0 - 1, x * scale)];
            frmS[y * w + x] = frmGray[std::min(h0 - 1, y * scale) * w0 + std::min(w0 - 1, x * scale)];
        }

    grid.tileSize = 64;
    grid.cols = std::max(1, (reference.size.width() + grid.tileSize - 1) / grid.tileSize);
    grid.rows = std::max(1, (reference.size.height() + grid.tileSize - 1) / grid.tileSize);
    grid.offsets.assign(static_cast<size_t>(grid.cols * grid.rows), RawOffset {});
    grid.motion.assign(static_cast<size_t>(grid.cols * grid.rows), 0.0f);

    const int scaledMax = std::max(1, maxShift / (2 * scale)); // raw->2x2->scale
    const int searchRadius = 4;
    for (int ty = 0; ty < grid.rows; ++ty) {
        for (int tx = 0; tx < grid.cols; ++tx) {
            const int tileX = (tx * grid.tileSize) / (2 * scale);
            const int tileY = (ty * grid.tileSize) / (2 * scale);
            const int tileW = std::max(4, grid.tileSize / (2 * scale));
            const int tileH = std::max(4, grid.tileSize / (2 * scale));
            RawOffset base { global.dx / (2.0f * scale), global.dy / (2.0f * scale) };
            const int bdx = int(std::lround(base.dx));
            const int bdy = int(std::lround(base.dy));
            uint64_t bestSad = sadTileAtOffset(refS, frmS, w, h, tileX, tileY, tileW, tileH, bdx, bdy);
            RawOffset best { float(bdx), float(bdy) };
            for (int dy = bdy - searchRadius; dy <= bdy + searchRadius; ++dy) {
                for (int dx = bdx - searchRadius; dx <= bdx + searchRadius; ++dx) {
                    if (std::abs(dx) > scaledMax || std::abs(dy) > scaledMax)
                        continue;
                    // L1 at fine tile matching (paper: L1 at finest).
                    const uint64_t sad = sadTileAtOffset(refS, frmS, w, h, tileX, tileY, tileW, tileH, dx, dy);
                    if (sad < bestSad) {
                        bestSad = sad;
                        best = { float(dx), float(dy) };
                    }
                }
            }
            // Subpixel refinement (L1 parabolic).
            {
                auto sadF = [&](int dx, int dy) -> float { return float(sadTileAtOffset(refS, frmS, w, h, tileX, tileY, tileW, tileH, dx, dy)); };
                const int ix = int(std::lround(best.dx));
                const int iy = int(std::lround(best.dy));
                const float sL = sadF(ix - 1, iy), sR = sadF(ix + 1, iy), sC = sadF(ix, iy);
                const float sU = sadF(ix, iy - 1), sD = sadF(ix, iy + 1);
                const float denomX = sL - 2.0f * sC + sR;
                const float denomY = sU - 2.0f * sC + sD;
                if (std::abs(denomX) > 1e-3f)
                    best.dx = ix + std::clamp(0.5f * (sL - sR) / denomX, -0.5f, 0.5f);
                if (std::abs(denomY) > 1e-3f)
                    best.dy = iy + std::clamp(0.5f * (sU - sD) / denomY, -0.5f, 0.5f);
            }
            const size_t idx = static_cast<size_t>(ty * grid.cols + tx);
            grid.offsets[idx] = { qBound(float(-maxShift), best.dx * (2.0f * scale), float(maxShift)),
                qBound(float(-maxShift), best.dy * (2.0f * scale), float(maxShift)) };
            grid.motion[idx] = static_cast<float>(bestSad);
        }
    }
    return grid;
}

RawOffset RawPipeline::offsetForPixel(const RawTileGrid& grid, int x, int y)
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
    const float tx = gx - x0;
    const float ty = gy - y0;
    x0 = qBound(0, x0, grid.cols - 1);
    x1 = qBound(0, x1, grid.cols - 1);
    y0 = qBound(0, y0, grid.rows - 1);
    y1 = qBound(0, y1, grid.rows - 1);
    auto off = [&](int cx, int cy) { return grid.offsets[static_cast<size_t>(cy * grid.cols + cx)]; };
    const RawOffset o00 = off(x0, y0), o10 = off(x1, y0), o01 = off(x0, y1), o11 = off(x1, y1);
    const float dx0 = o00.dx + (o10.dx - o00.dx) * tx;
    const float dx1 = o01.dx + (o11.dx - o01.dx) * tx;
    const float dy0 = o00.dy + (o10.dy - o00.dy) * tx;
    const float dy1 = o01.dy + (o11.dy - o01.dy) * tx;
    return { dx0 + (dx1 - dx0) * ty, dy0 + (dy1 - dy0) * ty };
}

float RawPipeline::motionForPixel(const RawTileGrid& grid, int x, int y)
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
    const float tx = gx - x0;
    const float ty = gy - y0;
    x0 = qBound(0, x0, grid.cols - 1);
    x1 = qBound(0, x1, grid.cols - 1);
    y0 = qBound(0, y0, grid.rows - 1);
    y1 = qBound(0, y1, grid.rows - 1);
    auto m = [&](int cx, int cy) { return grid.motion[static_cast<size_t>(cy * grid.cols + cx)]; };
    const float a = m(x0, y0) + (m(x1, y0) - m(x0, y0)) * tx;
    const float b = m(x0, y1) + (m(x1, y1) - m(x0, y1)) * tx;
    return a + (b - a) * ty;
}

namespace {

struct RawCalibration {
    bool loaded = false;
    int blackLevel = -1;
    int blackLevels[4] = { -1, -1, -1, -1 };
    int whiteLevel = -1;
    int whiteLevels[4] = { -1, -1, -1, -1 };
    float colourGainsR = -1.0f;
    float colourGainsB = -1.0f;
    bool hasCCM = false;
    float ccm[9] = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };
    float noiseA = -1.0f;
    float noiseB = -1.0f;
    float noiseACh[4] = { -1, -1, -1, -1 };
    float noiseBCh[4] = { -1, -1, -1, -1 };
    float lscRadialK[4] = { 0, 0, 0, 0 };
    bool hasLsc = false;
    float caRed = 0.0f;
    float caBlue = 0.0f;
};

static RawCalibration loadRawCalibration()
{
    static RawCalibration cached;
    static bool tried = false;
    if (tried)
        return cached;
    tried = true;

    QStringList paths;
    const QString env = QString::fromLocal8Bit(qgetenv("GLACIER_CAMERA_CALIBRATION"));
    if (!env.isEmpty())
        paths << env;
    paths << QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation) + QStringLiteral("/calibration.json");
    paths << QStringLiteral("/etc/glacier-camera/calibration.json");

    for (const QString& p : paths) {
        QFile f(p);
        if (!f.open(QIODevice::ReadOnly))
            continue;
        const QJsonDocument doc = QJsonDocument::fromJson(f.readAll());
        if (!doc.isObject())
            continue;
        const QJsonObject o = doc.object();
        cached.loaded = true;
        if (o.contains("blackLevel"))
            cached.blackLevel = o.value("blackLevel").toInt(-1);
        if (o.contains("whiteLevel"))
            cached.whiteLevel = o.value("whiteLevel").toInt(-1);
        if (o.contains("colourGainsR"))
            cached.colourGainsR = float(o.value("colourGainsR").toDouble(-1));
        if (o.contains("colourGainsB"))
            cached.colourGainsB = float(o.value("colourGainsB").toDouble(-1));
        if (o.contains("noiseA"))
            cached.noiseA = float(o.value("noiseA").toDouble(-1));
        if (o.contains("noiseB"))
            cached.noiseB = float(o.value("noiseB").toDouble(-1));
        if (o.contains("caRed"))
            cached.caRed = float(o.value("caRed").toDouble(0));
        if (o.contains("caBlue"))
            cached.caBlue = float(o.value("caBlue").toDouble(0));
        auto readArr4 = [&](const char* key, int* dst) {
            const QJsonArray a = o.value(QLatin1String(key)).toArray();
            for (int i = 0; i < 4 && i < a.size(); ++i)
                dst[i] = a[i].toInt(dst[i]);
        };
        auto readArr4f = [&](const char* key, float* dst) {
            const QJsonArray a = o.value(QLatin1String(key)).toArray();
            for (int i = 0; i < 4 && i < a.size(); ++i)
                dst[i] = float(a[i].toDouble(dst[i]));
        };
        readArr4("blackLevels", cached.blackLevels);
        readArr4("whiteLevels", cached.whiteLevels);
        readArr4f("noiseACh", cached.noiseACh);
        readArr4f("noiseBCh", cached.noiseBCh);
        readArr4f("lscRadialK", cached.lscRadialK);
        for (float v : cached.lscRadialK)
            if (v != 0.0f)
                cached.hasLsc = true;
        const QJsonArray ccm = o.value("colourCorrectionMatrix").toArray();
        if (ccm.size() == 9) {
            cached.hasCCM = true;
            for (int i = 0; i < 9; ++i)
                cached.ccm[i] = float(ccm[i].toDouble(cached.ccm[i]));
        }
        break;
    }
    return cached;
}

static void applyCalibration(HdrRawFrame& f)
{
    const RawCalibration c = loadRawCalibration();
    if (!c.loaded)
        return;
    if (c.blackLevel >= 0)
        f.blackLevel = c.blackLevel;
    for (int i = 0; i < 4; ++i)
        if (c.blackLevels[i] >= 0)
            f.blackLevels[i] = c.blackLevels[i];
    if (c.whiteLevel >= 0)
        f.whiteLevel = c.whiteLevel;
    for (int i = 0; i < 4; ++i)
        if (c.whiteLevels[i] >= 0)
            f.whiteLevels[i] = c.whiteLevels[i];
    if (c.colourGainsR > 0)
        f.colourGainsR = c.colourGainsR;
    if (c.colourGainsB > 0)
        f.colourGainsB = c.colourGainsB;
    if (c.hasCCM)
        for (int i = 0; i < 9; ++i)
            f.colourCorrectionMatrix[i] = c.ccm[i];
    if (c.noiseA >= 0)
        f.noiseModelA = c.noiseA;
    if (c.noiseB >= 0)
        f.noiseModelB = c.noiseB;
    for (int i = 0; i < 4; ++i) {
        if (c.noiseACh[i] >= 0)
            f.noiseModelACh[i] = c.noiseACh[i];
        if (c.noiseBCh[i] >= 0)
            f.noiseModelBCh[i] = c.noiseBCh[i];
    }
}

static RawCalibration rawCalibration()
{
    return loadRawCalibration();
}
} // namespace

QImage RawPipeline::demosaic(const HdrRawFrame& frame) const
{
    if (frame.data.isEmpty() || frame.size.isEmpty())
        return QImage();
    const int w = frame.size.width();
    const int h = frame.size.height();
    if (w < 4 || h < 4)
        return QImage();

    const BayerPattern pattern = parseBayerPattern(frame.pixelFormat, frame.cfaPattern);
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

    auto readRawInt = [&](int x, int y) -> int {
        x = qBound(0, x, w - 1);
        y = qBound(0, y, h - 1);
        const uchar* row = reinterpret_cast<const uchar*>(frame.data.constData()) + y * stride;
        if (packed)
            return readPackedSample(row, x, bpp);
        if (bytesPerSample == 1)
            return row[x];
        return row[x * 2] | (row[x * 2 + 1] << 8);
    };

    auto readSampleRaw = [&](int x, int y) -> float {
        x = qBound(0, x, w - 1);
        y = qBound(0, y, h - 1);
        int raw = readRawInt(x, y);
        if (x >= 2 && x < w - 2 && y >= 2 && y < h - 2) {
            const int n1 = readRawInt(x - 2, y), n2 = readRawInt(x + 2, y);
            const int n3 = readRawInt(x, y - 2), n4 = readRawInt(x, y + 2);
            int maxN = std::max(std::max(n1, n2), std::max(n3, n4));
            if (raw > maxN + std::max(64, maxN / 8))
                raw = (n1 + n2 + n3 + n4) / 4;
        }
        const float black = blackFor(frame, x, y);
        const float white = whiteFor(frame, x, y);
        const float invRange = 1.0f / std::max(1.0f, white - black);
        return std::clamp((static_cast<float>(raw) - black) * invRange, 0.0f, 1.0f);
    };

    // Lens shading correction: calibration per-channel radial K or heuristic.
    float lscK[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    {
        const RawCalibration cal = rawCalibration();
        if (cal.hasLsc) {
            for (int ch = 0; ch < 4; ++ch)
                lscK[ch] = std::clamp(cal.lscRadialK[ch], 0.0f, 1.0f);
        } else {
            const int cx = w / 2, cy = h / 2;
            auto avgRegion = [&](int x0, int y0, int x1, int y1, int ch) -> float {
                float s = 0;
                int n = 0;
                for (int yy = y0; yy < y1; ++yy) {
                    for (int xx = x0; xx < x1; ++xx) {
                        if (((yy & 1) * 2 + (xx & 1)) != ch)
                            continue;
                        s += readSampleRaw(xx, yy);
                        ++n;
                    }
                }
                return n > 0 ? s / n : 0.0f;
            };
            for (int ch = 0; ch < 4; ++ch) {
                const float center = avgRegion(cx - w / 16, cy - h / 16, cx + w / 16, cy + h / 16, ch);
                const float corners = (avgRegion(0, 0, w / 8, h / 8, ch) + avgRegion(w - w / 8, 0, w, h / 8, ch)
                                          + avgRegion(0, h - h / 8, w / 8, h, ch) + avgRegion(w - w / 8, h - h / 8, w, h, ch))
                    * 0.25f;
                if (center > 0.01f && corners > 0.01f && corners < center)
                    lscK[ch] = std::clamp((center / corners - 1.0f) / 2.0f, 0.0f, 0.6f);
            }
        }
    }

    auto readSample = [&](int x, int y) -> float {
        const float v = readSampleRaw(x, y);
        const int ch = (y & 1) * 2 + (x & 1);
        const float k = lscK[ch];
        if (k <= 0.0f)
            return v;
        const float nx = (static_cast<float>(x) - w * 0.5f) / (w * 0.5f);
        const float ny = (static_cast<float>(y) - h * 0.5f) / (h * 0.5f);
        const float r2 = nx * nx + ny * ny;
        return std::clamp(v * (1.0f + k * r2), 0.0f, 1.0f);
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
    auto processRows = [&](int yBegin, int yEnd) {
        for (int y = yBegin; y < yEnd; ++y) {
            uchar* dst = rgb.scanLine(y);
            for (int x = 0; x < w; ++x) {
                float r = 0, g = 0, b = 0;
                const bool red = isRed(x, y);
                const bool blue = isBlue(x, y);
                auto s = [&](int sx, int sy) { return readSample(sx, sy); };

                // Malvar-He-Cutler high-quality linear demosaic.
                if (red || blue) {
                    const float c = s(x, y);
                    // G at R/B
                    g = (-s(x, y - 2) - s(x, y + 2) - s(x - 2, y) - s(x + 2, y)
                            + 2.0f * (s(x, y - 1) + s(x, y + 1) + s(x - 1, y) + s(x + 1, y))
                            + 4.0f * c)
                        / 8.0f;
                    g = std::clamp(g, 0.0f, 1.0f);

                    if (red) {
                        r = c;
                        // B at R
                        b = (-1.5f * (s(x, y - 2) + s(x, y + 2) + s(x - 2, y) + s(x + 2, y))
                                + 2.0f * (s(x - 1, y - 1) + s(x + 1, y - 1) + s(x - 1, y + 1) + s(x + 1, y + 1))
                                + 6.0f * c)
                            / 8.0f;
                    } else {
                        b = c;
                        // R at B
                        r = (-1.5f * (s(x, y - 2) + s(x, y + 2) + s(x - 2, y) + s(x + 2, y))
                                + 2.0f * (s(x - 1, y - 1) + s(x + 1, y - 1) + s(x - 1, y + 1) + s(x + 1, y + 1))
                                + 6.0f * c)
                            / 8.0f;
                    }
                } else {
                    g = s(x, y);
                    const bool redRow = (pattern == BayerPattern::RGGB || pattern == BayerPattern::GRBG) ? (y % 2 == 0) : (y % 2 == 1);
                    if (redRow) {
                        // G at R row, B col: R is horizontal, B is vertical
                        r = (0.5f * (s(x, y - 2) + s(x, y + 2))
                                - (s(x - 1, y - 1) + s(x + 1, y - 1) + s(x - 1, y + 1) + s(x + 1, y + 1)
                                    + s(x - 2, y) + s(x + 2, y))
                                + 4.0f * (s(x - 1, y) + s(x + 1, y))
                                + 5.0f * g)
                            / 8.0f;
                        b = (0.5f * (s(x - 2, y) + s(x + 2, y))
                                - (s(x - 1, y - 1) + s(x + 1, y - 1) + s(x - 1, y + 1) + s(x + 1, y + 1)
                                    + s(x, y - 2) + s(x, y + 2))
                                + 4.0f * (s(x, y - 1) + s(x, y + 1))
                                + 5.0f * g)
                            / 8.0f;
                    } else {
                        // G at B row, R col: B is horizontal, R is vertical
                        b = (0.5f * (s(x, y - 2) + s(x, y + 2))
                                - (s(x - 1, y - 1) + s(x + 1, y - 1) + s(x - 1, y + 1) + s(x + 1, y + 1)
                                    + s(x - 2, y) + s(x + 2, y))
                                + 4.0f * (s(x - 1, y) + s(x + 1, y))
                                + 5.0f * g)
                            / 8.0f;
                        r = (0.5f * (s(x - 2, y) + s(x + 2, y))
                                - (s(x - 1, y - 1) + s(x + 1, y - 1) + s(x - 1, y + 1) + s(x + 1, y + 1)
                                    + s(x, y - 2) + s(x, y + 2))
                                + 4.0f * (s(x, y - 1) + s(x, y + 1))
                                + 5.0f * g)
                            / 8.0f;
                    }
                }

                r = std::clamp(r, 0.0f, 1.0f);
                g = std::clamp(g, 0.0f, 1.0f);
                b = std::clamp(b, 0.0f, 1.0f);

                r = std::max(0.0f, r * frame.colourGainsR);
                b = std::max(0.0f, b * frame.colourGainsB);
                float cr = frame.colourCorrectionMatrix[0] * r + frame.colourCorrectionMatrix[1] * g + frame.colourCorrectionMatrix[2] * b;
                float cg = frame.colourCorrectionMatrix[3] * r + frame.colourCorrectionMatrix[4] * g + frame.colourCorrectionMatrix[5] * b;
                float cb = frame.colourCorrectionMatrix[6] * r + frame.colourCorrectionMatrix[7] * g + frame.colourCorrectionMatrix[8] * b;
                cr = std::max(0.0f, cr);
                cg = std::max(0.0f, cg);
                cb = std::max(0.0f, cb);

                // Soft highlight rolloff: compress only near-clipped highlights, preserve skin.
                const float luma = 0.2126f * cr + 0.7152f * cg + 0.0722f * cb;
                const float knee = 0.92f;
                if (luma > knee) {
                    const float over = luma - knee;
                    const float range = 1.0f - knee;
                    const float compressed = knee + range * over / (range + over);
                    const float scale = (luma > 1e-6f) ? (compressed / luma) : 1.0f;
                    cr *= scale;
                    cg *= scale;
                    cb *= scale;
                }

                // Desaturate only very bright highlights to reduce color clipping.
                const float maxC = std::max({ cr, cg, cb });
                if (maxC > 0.98f) {
                    const float hl = std::clamp((maxC - 0.98f) / 0.02f, 0.0f, 1.0f);
                    const float lum2 = 0.2126f * cr + 0.7152f * cg + 0.0722f * cb;
                    cr = cr + (lum2 - cr) * hl * 0.20f;
                    cg = cg + (lum2 - cg) * hl * 0.20f;
                    cb = cb + (lum2 - cb) * hl * 0.20f;
                }

                r = linearToSrgb(std::clamp(cr, 0.0f, 1.0f));
                g = linearToSrgb(std::clamp(cg, 0.0f, 1.0f));
                b = linearToSrgb(std::clamp(cb, 0.0f, 1.0f));
                dst[x * 4 + 0] = static_cast<uchar>(qBound(0, static_cast<int>(r * 255.0f + 0.5f), 255));
                dst[x * 4 + 1] = static_cast<uchar>(qBound(0, static_cast<int>(g * 255.0f + 0.5f), 255));
                dst[x * 4 + 2] = static_cast<uchar>(qBound(0, static_cast<int>(b * 255.0f + 0.5f), 255));
                dst[x * 4 + 3] = 255;
            }
        }
    };

    const int hw = std::max(1, QThread::idealThreadCount());
    const int threadCount = std::clamp(hw, 1, 8);
    if (threadCount <= 1 || h < 64) {
        processRows(0, h);
    } else {
        QVector<QThread*> threads;
        threads.reserve(threadCount);
        const int rowsPerThread = (h + threadCount - 1) / threadCount;
        for (int t = 0; t < threadCount; ++t) {
            const int yBegin = t * rowsPerThread;
            const int yEnd = std::min(h, yBegin + rowsPerThread);
            if (yBegin >= yEnd)
                break;
            QThread* thread = QThread::create(processRows, yBegin, yEnd);
            threads.append(thread);
            thread->start();
        }
        for (QThread* thread : threads) {
            thread->wait();
            delete thread;
        }
    }
    return rgb;
}

HdrRawFrame RawPipeline::mergeFrames(const QVector<HdrRawFrame>& frames, const QVector<RawTileGrid>& grids, int referenceIndex) const
{
    if (frames.isEmpty())
        return {};
    const HdrRawFrame& ref = frames[referenceIndex];
    const BayerPattern pattern = parseBayerPattern(ref.pixelFormat, ref.cfaPattern);
    if (pattern == BayerPattern::Unknown)
        return {};

    const bool packed = isPackedFormat(ref.pixelFormat);
    int bpp = ref.bitsPerPixel > 0 ? ref.bitsPerPixel : parseBitsPerPixel(ref.pixelFormat);
    if (bpp <= 0)
        bpp = 16;
    const int w = ref.size.width();
    const int h = ref.size.height();
    const int inStride = ref.stride > 0 ? ref.stride : (packed ? ((w * bpp + 7) / 8) : (w * ((bpp > 8) ? 2 : 1)));
    if (ref.data.size() < inStride * h)
        return {};

    const int outBpp = (packed || bpp > 8) ? 16 : 8;
    const int outBytesPerSample = (outBpp > 8) ? 2 : 1;
    const int outStride = w * outBytesPerSample;

    HdrRawFrame out = ref;
    out.bitsPerPixel = outBpp;
    out.stride = outStride;
    if (packed) {
        out.pixelFormat.replace(QStringLiteral("_CSI2P"), QStringLiteral(""));
        out.pixelFormat.replace(QStringLiteral("_MIPI"), QStringLiteral(""));
    }
    out.data = QByteArray(outStride * h, '\0');

    auto readRawAt = [&](const HdrRawFrame& f, int x, int y) -> int {
        x = qBound(0, x, w - 1);
        y = qBound(0, y, h - 1);
        const bool fPacked = isPackedFormat(f.pixelFormat);
        const int fBpp = f.bitsPerPixel > 0 ? f.bitsPerPixel : parseBitsPerPixel(f.pixelFormat);
        const int fBytesPerSample = (fBpp > 8) ? 2 : 1;
        const int fStride = f.stride > 0 ? f.stride : (fPacked ? ((w * fBpp + 7) / 8) : (w * fBytesPerSample));
        const uchar* row = reinterpret_cast<const uchar*>(f.data.constData()) + y * fStride;
        if (fPacked)
            return readPackedSample(row, x, fBpp);
        if (fBytesPerSample == 1)
            return row[x];
        return row[x * 2] | (row[x * 2 + 1] << 8);
    };
    auto readRaw = [&](const HdrRawFrame& f, float fx, float fy) -> float {
        const bool fPacked = isPackedFormat(f.pixelFormat);
        const int ix = static_cast<int>(std::floor(fx));
        const int iy = static_cast<int>(std::floor(fy));
        if (fPacked)
            return static_cast<float>(readRawAt(f, ix, iy));
        const float tx = fx - ix;
        const float ty = fy - iy;
        if (std::abs(tx) < 1e-4f && std::abs(ty) < 1e-4f)
            return static_cast<float>(readRawAt(f, ix, iy));
        const int px = (ix & 1);
        const int py = (iy & 1);
        const int x0 = ix - px;
        const int y0 = iy - py;
        const int x1 = x0 + 2;
        const int y1 = y0 + 2;
        const float lx = (fx - x0) / 2.0f;
        const float ly = (fy - y0) / 2.0f;
        const float v00 = static_cast<float>(readRawAt(f, x0, y0));
        const float v10 = static_cast<float>(readRawAt(f, x1, y0));
        const float v01 = static_cast<float>(readRawAt(f, x0, y1));
        const float v11 = static_cast<float>(readRawAt(f, x1, y1));
        return (v00 * (1 - lx) + v10 * lx) * (1 - ly) + (v01 * (1 - lx) + v11 * lx) * ly;
    };

    auto writeRaw = [&](int x, int y, int value) {
        uchar* row = reinterpret_cast<uchar*>(out.data.data()) + y * outStride;
        const int maxV = (outBytesPerSample == 1) ? 255 : 65535;
        const int wl = static_cast<int>(whiteFor(ref, x, y));
        value = qBound(0, value, std::min(maxV, wl > 0 ? wl : maxV));
        if (outBytesPerSample == 1)
            row[x] = static_cast<uchar>(value);
        else {
            row[x * 2] = static_cast<uchar>(value & 0xFF);
            row[x * 2 + 1] = static_cast<uchar>((value >> 8) & 0xFF);
        }
    };

    auto processRows = [&](int yBegin, int yEnd) {
        for (int y = yBegin; y < yEnd; ++y) {
            for (int x = 0; x < w; ++x) {
                const float refVal = readRaw(ref, static_cast<float>(x), static_cast<float>(y));
                const float refBlack = blackFor(ref, x, y);
                const float gain = std::max(1.0f, ref.analogueGain * ref.digitalGain);
                const float signal = std::max(0.0f, refVal - refBlack);
                const float varNoise = noiseVarFor(ref, x, y, signal, gain);
                const float sigmaNoise = std::sqrt(varNoise);

                float vals[16];
                int vFrame[16];
                int vSx[16];
                int vSy[16];
                int n = 0;
                for (int i = 0; i < frames.size() && n < 16; ++i) {
                    RawOffset off { 0, 0 };
                    if (i != referenceIndex && i < grids.size())
                        off = offsetForPixel(grids[i], x, y);
                    // Keep subpixel offset; readRaw does same-phase bilinear sampling.
                    const float sx = x + off.dx, sy = y + off.dy;
                    if (sx < 0 || sx >= w - 1 || sy < 0 || sy >= h - 1)
                        continue;

                    float v = readRaw(frames[i], sx, sy);
                    const float fGain = std::max(1.0f, frames[i].analogueGain * frames[i].digitalGain);
                    if (std::abs(fGain - gain) > 1e-3f) {
                        const float fBlack = blackFor(frames[i], static_cast<int>(std::lround(sx)), static_cast<int>(std::lround(sy)));
                        v = (v - fBlack) * (gain / fGain) + refBlack;
                    }
                    vals[n] = v;
                    vFrame[n] = i;
                    vSx[n] = static_cast<int>(std::lround(sx));
                    vSy[n] = static_cast<int>(std::lround(sy));
                    ++n;
                }
                if (n <= 0) {
                    writeRaw(x, y, refVal);
                    continue;
                }

                const float outlierThr = std::max(4.0f, 4.0f * sigmaNoise);
                const float patchThr = std::max(3.0f, 2.5f * sigmaNoise);
                const float refWl = whiteFor(ref, x, y);
                const bool refClipped = refVal >= refWl - 2.0f;
                double wSum = 0.0, wSum2 = 0.0, wTotal = 0.0;
                int mCount = 0;
                for (int i = 0; i < n; ++i) {
                    const float fWl = whiteFor(frames[vFrame[i]], vSx[i], vSy[i]);
                    const bool fClipped = vals[i] >= fWl - 2.0f;
                    const float diff = static_cast<float>(std::abs(vals[i] - refVal));
                    float wFrame = 1.0f;

                    if (refClipped && !fClipped) {
                        // Reference is blown out but this frame has detail: prefer it.
                        wFrame = 1.0f;
                    } else if (!refClipped && fClipped) {
                        // This frame is blown out, reference has detail: ignore clipped.
                        wFrame = 0.0f;
                    } else if (diff > outlierThr) {
                        wFrame = 0.0f;
                    } else if (diff > patchThr) {
                        wFrame = std::clamp(1.0f - (diff - patchThr) / std::max(1.0f, outlierThr - patchThr), 0.0f, 1.0f);
                        if (vFrame[i] != referenceIndex) {
                            float patchDiff = 0.0f;
                            int patchCount = 0;
                            for (int dy = -2; dy <= 2; dy += 2) {
                                for (int dx = -2; dx <= 2; dx += 2) {
                                    const int rx = x + dx;
                                    const int ry = y + dy;
                                    const int fx = vSx[i] + dx;
                                    const int fy = vSy[i] + dy;
                                    if (rx < 0 || rx >= w || ry < 0 || ry >= h || fx < 0 || fx >= w || fy < 0 || fy >= h)
                                        continue;
                                    patchDiff += std::abs(readRaw(ref, rx, ry) - readRaw(frames[vFrame[i]], fx, fy));
                                    ++patchCount;
                                }
                            }
                            if (patchCount > 0) {
                                const float avgPatchDiff = static_cast<float>(patchDiff) / static_cast<float>(patchCount);
                                if (avgPatchDiff > patchThr)
                                    wFrame *= std::clamp(1.0f - (avgPatchDiff - patchThr) / std::max(1.0f, outlierThr - patchThr), 0.0f, 1.0f);
                            }
                        }
                    }
                    if (vFrame[i] == referenceIndex)
                        wFrame = std::max(wFrame, refClipped ? 0.0f : 0.5f);

                    if (wFrame > 0.01f) {
                        wSum += wFrame * vals[i];
                        wSum2 += wFrame * static_cast<double>(vals[i]) * vals[i];
                        wTotal += wFrame;
                        ++mCount;
                    }
                }
                if (wTotal <= 1e-6) {
                    for (int i = 0; i < n; ++i) {
                        wSum += vals[i];
                        wSum2 += static_cast<double>(vals[i]) * vals[i];
                        wTotal += 1.0;
                        ++mCount;
                    }
                }

                const float mean = static_cast<float>(wSum / wTotal);
                const float varTemporal = static_cast<float>(std::max(0.0, wSum2 / wTotal - static_cast<double>(mean) * mean));

                // Spatial variance on same-Bayer-phase 3x3 neighborhood in reference.
                double sSum = 0.0, sSum2 = 0.0;
                int sCount = 0;
                for (int dy = -2; dy <= 2; dy += 2) {
                    for (int dx = -2; dx <= 2; dx += 2) {
                        const int nx = x + dx;
                        const int ny = y + dy;
                        if (nx < 0 || nx >= w || ny < 0 || ny >= h)
                            continue;
                        const float sv = static_cast<float>(readRaw(ref, nx, ny));
                        sSum += sv;
                        sSum2 += static_cast<double>(sv) * sv;
                        ++sCount;
                    }
                }
                float varSpatial = varNoise;
                if (sCount > 1)
                    varSpatial = static_cast<float>(std::max(0.0, sSum2 / sCount - (sSum / sCount) * (sSum / sCount)));

                // Motion confidence from tile alignment scores.
                float motion = 0.0f;
                int motionCount = 0;
                for (int i = 0; i < frames.size(); ++i) {
                    if (i == referenceIndex || i >= grids.size())
                        continue;
                    if (grids[i].cols <= 0 || grids[i].rows <= 0)
                        continue;
                    motion += motionForPixel(grids[i], x, y);
                    ++motionCount;
                }
                if (motionCount > 0)
                    motion /= static_cast<float>(motionCount);
                // motion is SAD*1000/area from alignment; lower is better.
                const float motionConfidence = std::clamp(1.0f - motion / 40000.0f, 0.15f, 1.0f);

                // Wiener-like shrinkage: combine temporal and spatial evidence.
                // Higher spatial variance => likely texture, keep reference.
                const float varObs = std::min(varTemporal, varSpatial);
                float gWiener = std::clamp((varObs - varNoise) / (varObs + varNoise + 1e-6f), 0.0f, 1.0f);
                gWiener *= motionConfidence;
                // Also reduce merge strength when few frames survived outlier rejection.
                const float frameConfidence = std::clamp(static_cast<float>(mCount) / static_cast<float>(std::max(1, n)), 0.0f, 1.0f);
                gWiener *= (0.5f + 0.5f * frameConfidence);

                const int merged = static_cast<int>(std::lround(refVal + gWiener * (mean - static_cast<float>(refVal))));
                writeRaw(x, y, merged);
            }
        }
    };

    const int hw = std::max(1, QThread::idealThreadCount());
    const int threadCount = std::clamp(hw, 1, 8);
    if (threadCount <= 1 || h < 64) {
        processRows(0, h);
    } else {
        QVector<QThread*> threads;
        threads.reserve(threadCount);
        const int rowsPerThread = (h + threadCount - 1) / threadCount;
        for (int t = 0; t < threadCount; ++t) {
            const int yBegin = t * rowsPerThread;
            const int yEnd = std::min(h, yBegin + rowsPerThread);
            if (yBegin >= yEnd)
                break;
            QThread* thread = QThread::create(processRows, yBegin, yEnd);
            threads.append(thread);
            thread->start();
        }
        for (QThread* thread : threads) {
            thread->wait();
            delete thread;
        }
    }
    return out;
}

HdrRawFrame RawPipeline::mergeFramesDftWiener(const QVector<HdrRawFrame>& frames, const QVector<RawTileGrid>& grids, int referenceIndex) const
{
    if (frames.isEmpty())
        return {};
    const HdrRawFrame& ref = frames[referenceIndex];
    if (parseBayerPattern(ref.pixelFormat, ref.cfaPattern) == BayerPattern::Unknown)
        return {};

    const bool packed = isPackedFormat(ref.pixelFormat);
    int bpp = ref.bitsPerPixel > 0 ? ref.bitsPerPixel : parseBitsPerPixel(ref.pixelFormat);
    if (bpp <= 0)
        bpp = 16;
    const int w = ref.size.width();
    const int h = ref.size.height();
    const int inStride = ref.stride > 0 ? ref.stride : (packed ? ((w * bpp + 7) / 8) : (w * ((bpp > 8) ? 2 : 1)));
    if (ref.data.size() < inStride * h || packed)
        return {};

    const int outBpp = (bpp > 8) ? 16 : 8;
    const int outBytesPerSample = (outBpp > 8) ? 2 : 1;
    const int outStride = w * outBytesPerSample;

    HdrRawFrame out = ref;
    out.bitsPerPixel = outBpp;
    out.stride = outStride;
    out.data = QByteArray(outStride * h, '\0');

    auto readRawAt = [&](const HdrRawFrame& f, int x, int y) -> float {
        x = qBound(0, x, w - 1);
        y = qBound(0, y, h - 1);
        const int fBpp = f.bitsPerPixel > 0 ? f.bitsPerPixel : parseBitsPerPixel(f.pixelFormat);
        const int fBps = (fBpp > 8) ? 2 : 1;
        const int fStride = f.stride > 0 ? f.stride : w * fBps;
        const uchar* row = reinterpret_cast<const uchar*>(f.data.constData()) + y * fStride;
        int v = (fBps == 1) ? row[x] : (row[x * 2] | (row[x * 2 + 1] << 8));
        const float fGain = std::max(1.0f, f.analogueGain * f.digitalGain);
        const float rGain = std::max(1.0f, ref.analogueGain * ref.digitalGain);
        const float fExposure = std::max(1.0f, static_cast<float>(f.exposureTime));
        const float rExposure = std::max(1.0f, static_cast<float>(ref.exposureTime));
        const float fBlack = blackFor(f, x, y);
        const float rBlack = blackFor(ref, x, y);
        return (static_cast<float>(v) - fBlack) * ((rGain * rExposure) / (fGain * fExposure)) + rBlack;
    };
    auto readRaw = [&](const HdrRawFrame& f, float fx, float fy) -> float {
        const int ix = static_cast<int>(std::floor(fx));
        const int iy = static_cast<int>(std::floor(fy));
        const float tx = fx - ix;
        const float ty = fy - iy;
        if (std::abs(tx) < 1e-4f && std::abs(ty) < 1e-4f)
            return readRawAt(f, ix, iy);
        const int px = (ix & 1);
        const int py = (iy & 1);
        const int x0 = ix - px;
        const int y0 = iy - py;
        const int x1 = x0 + 2;
        const int y1 = y0 + 2;
        const float lx = (fx - x0) / 2.0f;
        const float ly = (fy - y0) / 2.0f;
        const float v00 = readRawAt(f, x0, y0);
        const float v10 = readRawAt(f, x1, y0);
        const float v01 = readRawAt(f, x0, y1);
        const float v11 = readRawAt(f, x1, y1);
        return (v00 * (1 - lx) + v10 * lx) * (1 - ly) + (v01 * (1 - lx) + v11 * lx) * ly;
    };
    auto writeRaw = [&](int x, int y, float value) {
        uchar* row = reinterpret_cast<uchar*>(out.data.data()) + y * outStride;
        const int maxV = (outBytesPerSample == 1) ? 255 : 65535;
        const int wl = static_cast<int>(whiteFor(ref, x, y));
        int iv = qBound(0, static_cast<int>(value + 0.5f), std::min(maxV, wl > 0 ? wl : maxV));
        if (outBytesPerSample == 1)
            row[x] = static_cast<uchar>(iv);
        else {
            row[x * 2] = static_cast<uchar>(iv & 0xFF);
            row[x * 2 + 1] = static_cast<uchar>((iv >> 8) & 0xFF);
        }
    };

    const float rGain = std::max(1.0f, ref.analogueGain * ref.digitalGain);
    const float avgLuma = [&]() -> float {
        double s = 0;
        int n = 0;
        for (int y = 0; y < h; y += 16)
            for (int x = 0; x < w; x += 16) {
                s += readRawAt(ref, x, y);
                ++n;
            }
        return n > 0 ? float(s / n) : 0.0f;
    }();
    const bool darkScene = rGain >= 8.0f || avgLuma < (whiteFor(ref, w / 2, h / 2) * 0.15f);
    const int tileN = darkScene ? 32 : 16;
    const int tileStep = tileN / 2; // 50% overlap
    const std::vector<float> window = raisedCosineWindow2d(tileN);

    std::vector<float> acc(static_cast<size_t>(w) * h, 0.0f);
    std::vector<float> wgt(static_cast<size_t>(w) * h, 0.0f);

    // Process each Bayer phase independently.
    for (int phaseY = 0; phaseY < 2; ++phaseY) {
        for (int phaseX = 0; phaseX < 2; ++phaseX) {
            // Tile grid in phase coordinates.
            const int phaseW = (w - phaseX + 1) / 2;
            const int phaseH = (h - phaseY + 1) / 2;
            const int tilesX = std::max(1, (phaseW - tileN + tileStep) / tileStep);
            const int tilesY = std::max(1, (phaseH - tileN + tileStep) / tileStep);

            for (int ty = 0; ty < tilesY; ++ty) {
                for (int tx = 0; tx < tilesX; ++tx) {
                    const int px0 = phaseX + (tx * tileStep) * 2;
                    const int py0 = phaseY + (ty * tileStep) * 2;

                    // Gather reference tile.
                    std::vector<float> refTile(static_cast<size_t>(tileN) * tileN, 0.0f);
                    bool ok = true;
                    double tileSq = 0.0;
                    for (int j = 0; j < tileN && ok; ++j) {
                        for (int i = 0; i < tileN; ++i) {
                            const int sx = px0 + i * 2;
                            const int sy = py0 + j * 2;
                            if (sx < 0 || sx >= w || sy < 0 || sy >= h) {
                                ok = false;
                                break;
                            }
                            const float v = readRawAt(ref, sx, sy);
                            refTile[j * tileN + i] = v;
                            tileSq += double(v) * double(v);
                        }
                    }
                    if (!ok)
                        continue;
                    const float tileRms = std::sqrt(static_cast<float>(tileSq / double(tileN * tileN)));

                    // Check clipping in ref tile; substitute from other frames if clipped.
                    for (int j = 0; j < tileN; ++j) {
                        for (int i = 0; i < tileN; ++i) {
                            const int sx = px0 + i * 2;
                            const int sy = py0 + j * 2;
                            float& v = refTile[j * tileN + i];
                            const float wl = whiteFor(ref, sx, sy);
                            if (v >= wl - 2.0f) {
                                for (int fi = 0; fi < frames.size(); ++fi) {
                                    if (fi == referenceIndex)
                                        continue;
                                    RawOffset off { 0, 0 };
                                    if (fi < grids.size())
                                        off = offsetForPixel(grids[fi], sx, sy);
                                    const float fv = readRaw(frames[fi], sx + off.dx, sy + off.dy);
                                    const int isx = qBound(0, static_cast<int>(std::lround(sx + off.dx)), w - 1);
                                    const int isy = qBound(0, static_cast<int>(std::lround(sy + off.dy)), h - 1);
                                    if (fv < whiteFor(frames[fi], isx, isy) - 2.0f) {
                                        v = fv;
                                        break;
                                    }
                                }
                            }
                        }
                    }

                    const float signal = std::max(0.0f, tileRms - float(ref.blackLevel));
                    const float varNoise = noiseVarFor(ref, px0 + tileN, py0 + tileN, signal, rGain);
                    const float sigma2 = varNoise;
                    // DFT noise variance scaling as in paper: n^2 for DFT, 1/4 for window, 2 for difference.
                    const float n2 = float(tileN * tileN);
                    const float winScale = 1.0f / 16.0f; // paper: 1/4^2 for 2D window
                    const float dftSigma2 = sigma2 * n2 * winScale * 2.0f;
                    const float cRobust = 8.0f;

                    // 2D DFT of reference tile.
                    std::vector<Cpx> T0(n2);
                    for (int k = 0; k < int(n2); ++k)
                        T0[k] = Cpx(refTile[k] * window[k], 0.0f);
                    fft2d(T0, tileN, false);

                    std::vector<Cpx> mergedT(n2, Cpx(0, 0));
                    float usedFrames = 0.0f;
                    for (int fi = 0; fi < frames.size(); ++fi) {
                        RawOffset off { 0, 0 };
                        if (fi != referenceIndex && fi < grids.size())
                            off = offsetForPixel(grids[fi], px0 + tileN, py0 + tileN);
                        std::vector<Cpx> Tz(n2);
                        bool frameOk = true;
                        for (int j = 0; j < tileN && frameOk; ++j) {
                            for (int i = 0; i < tileN; ++i) {
                                const float sx = px0 + i * 2 + off.dx;
                                const float sy = py0 + j * 2 + off.dy;
                                if (sx < -2 || sx >= w + 2 || sy < -2 || sy >= h + 2) {
                                    frameOk = false;
                                    break;
                                }
                                Tz[j * tileN + i] = Cpx(readRaw(frames[fi], sx, sy) * window[j * tileN + i], 0.0f);
                            }
                        }
                        if (!frameOk)
                            continue;
                        fft2d(Tz, tileN, false);

                        if (fi == referenceIndex) {
                            for (int k = 0; k < int(n2); ++k)
                                mergedT[k] += T0[k];
                            usedFrames += 1.0f;
                            continue;
                        }

                        // Pairwise temporal Wiener: Az = |Dz|^2 / (|Dz|^2 + c*sigma^2)
                        for (int k = 0; k < int(n2); ++k) {
                            const Cpx Dz = T0[k] - Tz[k];
                            const float d2 = std::norm(Dz);
                            const float Az = d2 / (d2 + cRobust * dftSigma2 + 1e-6f);
                            mergedT[k] += (1.0f - Az) * Tz[k] + Az * T0[k];
                        }
                        usedFrames += 1.0f;
                    }
                    if (usedFrames <= 0.0f)
                        continue;
                    const float invN = 1.0f / usedFrames;
                    for (int k = 0; k < int(n2); ++k)
                        mergedT[k] *= invN;

                    // Spatial 2D Wiener denoising with noise shaping.
                    const float spatialSigma2 = dftSigma2 / std::max(1.0f, usedFrames); // after averaging N frames
                    for (int wy = 0; wy < tileN; ++wy) {
                        for (int wx = 0; wx < tileN; ++wx) {
                            const int k = wy * tileN + wx;
                            if (wx == 0 && wy == 0)
                                continue; // preserve DC
                            const float ns = noiseShapeFactor(wx, wy, tileN);
                            const float s2 = spatialSigma2 * ns * ns;
                            const float p2 = std::norm(mergedT[k]);
                            const float wiener = std::max(0.0f, (p2 - s2) / (p2 + 1e-6f));
                            mergedT[k] *= wiener;
                        }
                    }

                    fft2d(mergedT, tileN, true);

                    // Overlap-add.
                    for (int j = 0; j < tileN; ++j) {
                        for (int i = 0; i < tileN; ++i) {
                            const int sx = px0 + i * 2;
                            const int sy = py0 + j * 2;
                            if (sx < 0 || sx >= w || sy < 0 || sy >= h)
                                continue;
                            const float ww = window[j * tileN + i];
                            const size_t idx = static_cast<size_t>(sy) * w + sx;
                            acc[idx] += mergedT[j * tileN + i].real() * ww;
                            wgt[idx] += ww;
                        }
                    }
                }
            }
        }
    }

    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const size_t idx = static_cast<size_t>(y) * w + x;
            float v = wgt[idx] > 1e-6f ? acc[idx] / wgt[idx] : readRawAt(ref, x, y);
            // Highlight recovery: if still clipped, use the brightest non-clipped
            // frame value (not the darkest) to preserve skin color and luminance.
            const float wl = whiteFor(ref, x, y);
            if (v >= wl - 1.0f) {
                float best = v;
                bool found = false;
                for (int fi = 0; fi < frames.size(); ++fi) {
                    RawOffset off { 0, 0 };
                    if (fi != referenceIndex && fi < grids.size())
                        off = offsetForPixel(grids[fi], x, y);
                    const float fv = readRaw(frames[fi], x + off.dx, y + off.dy);
                    if (fv < wl - 2.0f && (!found || fv > best)) {
                        best = fv;
                        found = true;
                    }
                }
                if (found)
                    v = best;
            }
            writeRaw(x, y, v);
        }
    }
    return out;
}

QImage RawPipeline::processBurst(const QVector<HdrRawFrame>& frames, int scale) const
{
    if (frames.isEmpty())
        return QImage();

    struct ProxyFrame {
        QImage rgb;
        HdrRawFrame raw;
        uint64_t sharpness = 0;
    };

    QVector<ProxyFrame> proxies;
    proxies.reserve(frames.size());
    for (const HdrRawFrame& f : frames) {
        QImage rgb = demosaic(f);
        if (rgb.isNull())
            continue;
        ProxyFrame p;
        p.rgb = rgb;
        p.raw = f;
        proxies.append(p);
    }
    if (proxies.isEmpty()) {
        qWarning() << "RawPipeline: demosaic failed for all frames";
        return QImage();
    }
    if (proxies.size() == 1)
        return proxies.first().rgb;

    // Score sharpness for every frame and discard only genuinely blurry ones.
    // Limiting the search to the first 3 frames used to zero the sharpness of
    // all later frames, so the 60% filter threw away most of the burst.
    uint64_t bestSharpness = 0;
    int referenceIndex = 0;
    const int refSearchCount = static_cast<int>(proxies.size());
    for (int i = 0; i < refSearchCount; ++i) {
        const QImage& img = proxies[i].rgb;
        const int step = 4;
        uint64_t s = 0;
        for (int y = step; y < img.height() - step; y += step) {
            const uchar* row = img.constScanLine(y);
            const uchar* rowU = img.constScanLine(y - step);
            const uchar* rowD = img.constScanLine(y + step);
            for (int x = step; x < img.width() - step; x += step) {
                const int c = row[x * 4 + 1]; // paper: green channel gradients
                s += static_cast<uint64_t>(std::abs(c - rowU[x * 4 + 1]) + std::abs(c - rowD[x * 4 + 1])
                    + std::abs(c - row[(x - step) * 4 + 1]) + std::abs(c - row[(x + step) * 4 + 1]));
            }
        }
        proxies[i].sharpness = s;
        if (i == 0 || s > bestSharpness) {
            bestSharpness = s;
            referenceIndex = i;
        }
    }

    QVector<ProxyFrame> filtered;
    filtered.reserve(proxies.size());
    for (int i = 0; i < proxies.size(); ++i) {
        if (i == referenceIndex || proxies[i].sharpness * 100 >= bestSharpness * 60)
            filtered.append(proxies[i]);
    }
    if (filtered.size() < 2)
        filtered = proxies;

    // Recompute reference in filtered set.
    referenceIndex = 0;
    bestSharpness = 0;
    for (int i = 0; i < filtered.size(); ++i) {
        if (i == 0 || filtered[i].sharpness > bestSharpness) {
            bestSharpness = filtered[i].sharpness;
            referenceIndex = i;
        }
    }

    const QImage& reference = filtered[referenceIndex].rgb;
    const int maxShift = qBound(16, std::min(reference.width(), reference.height()) / 40, 64);
    QVector<RawTileGrid> grids;
    grids.resize(filtered.size());
    for (int i = 0; i < filtered.size(); ++i) {
        if (i == referenceIndex)
            continue;
        const HdrRawFrame& refRaw = filtered[referenceIndex].raw;
        const HdrRawFrame& curRaw = filtered[i].raw;
        RawOffset global;
        if (!refRaw.data.isEmpty() && !curRaw.data.isEmpty() && refRaw.size == curRaw.size) {
            global = estimateGlobalTranslationRaw(refRaw, curRaw, maxShift);
            grids[i] = estimateTileOffsetsRaw(refRaw, curRaw, global, maxShift);
        } else {
            global = estimateGlobalTranslation(reference, filtered[i].rgb, maxShift);
            grids[i] = estimateTileOffsets(reference, filtered[i].rgb, global, maxShift);
        }
    }

    QVector<HdrRawFrame> rawFrames;
    rawFrames.reserve(filtered.size());
    for (const ProxyFrame& p : filtered) {
        HdrRawFrame f = p.raw;
        applyCalibration(f);
        rawFrames.append(f);
    }

    HdrRawFrame mergedRaw;
    if (scale >= 2 && !rawFrames.isEmpty()) {
        // Multi-frame RAW super-resolution: 2x shift-and-add with robust weighting.
        const int sr = 2;
        const HdrRawFrame& refF = rawFrames[referenceIndex];
        const int sw = refF.size.width();
        const int sh = refF.size.height();
        const int hrW = sw * sr;
        const int hrH = sh * sr;
        const int hrStride = hrW * 2;
        HdrRawFrame hr = refF;
        hr.size = QSize(hrW, hrH);
        hr.bitsPerPixel = 16;
        hr.stride = hrStride;
        hr.pixelFormat.replace(QStringLiteral("_CSI2P"), QStringLiteral(""));
        hr.pixelFormat.replace(QStringLiteral("_MIPI"), QStringLiteral(""));
        hr.data = QByteArray(hrStride * hrH, '\0');
        std::vector<float> acc(static_cast<size_t>(hrW) * hrH, 0.0f);
        std::vector<float> wgt(static_cast<size_t>(hrW) * hrH, 0.0f);

        auto readRawAt = [&](const HdrRawFrame& f, int x, int y) -> float {
            x = qBound(0, x, sw - 1);
            y = qBound(0, y, sh - 1);
            const bool fPacked = isPackedFormat(f.pixelFormat);
            const int fBpp = f.bitsPerPixel > 0 ? f.bitsPerPixel : parseBitsPerPixel(f.pixelFormat);
            const int fBps = (fBpp > 8) ? 2 : 1;
            const int fStride = f.stride > 0 ? f.stride : (fPacked ? ((sw * fBpp + 7) / 8) : (sw * fBps));
            const uchar* row = reinterpret_cast<const uchar*>(f.data.constData()) + y * fStride;
            int v = fPacked ? readPackedSample(row, x, fBpp) : ((fBps == 1) ? row[x] : (row[x * 2] | (row[x * 2 + 1] << 8)));
            const float fGain = std::max(1.0f, f.analogueGain * f.digitalGain);
            const float rGain = std::max(1.0f, refF.analogueGain * refF.digitalGain);
            const float fExposure = std::max(1.0f, static_cast<float>(f.exposureTime));
            const float rExposure = std::max(1.0f, static_cast<float>(refF.exposureTime));
            const float fBlack = blackFor(f, x, y);
            const float rBlack = blackFor(refF, x, y);
            return (static_cast<float>(v) - fBlack) * ((rGain * rExposure) / (fGain * fExposure)) + rBlack;
        };

        const float rGain = std::max(1.0f, refF.analogueGain * refF.digitalGain);
        for (int fi = 0; fi < rawFrames.size(); ++fi) {
            for (int y = 0; y < sh; ++y) {
                for (int x = 0; x < sw; ++x) {
                    RawOffset poff { 0, 0 };
                    if (fi != referenceIndex && fi < grids.size())
                        poff = offsetForPixel(grids[fi], x, y);
                    const float hrx = x * sr + poff.dx * sr;
                    const float hry = y * sr + poff.dy * sr;
                    const int ihx = static_cast<int>(std::floor(hrx));
                    const int ihy = static_cast<int>(std::floor(hry));
                    const float fx = hrx - ihx;
                    const float fy = hry - ihy;

                    const int sx = x + static_cast<int>(std::lround(poff.dx));
                    const int sy = y + static_cast<int>(std::lround(poff.dy));
                    if (sx < 0 || sx >= sw || sy < 0 || sy >= sh)
                        continue;
                    const float val = readRawAt(rawFrames[fi], sx, sy);
                    const float refVal = readRawAt(refF, x, y);
                    const float diff = std::abs(val - refVal);
                    const float signal = std::max(0.0f, refVal - static_cast<float>(refF.blackLevel));
                    const float varNoise = noiseVarFor(refF, x, y, signal, rGain);
                    const float sigmaN = std::sqrt(varNoise);
                    float robustW = 1.0f;
                    if (diff > 6.0f * sigmaN)
                        robustW = 0.05f;
                    else if (diff > 3.0f * sigmaN)
                        robustW = 0.25f;
                    if (fi != referenceIndex && fi < grids.size()) {
                        const float motion = motionForPixel(grids[fi], x, y);
                        robustW *= std::clamp(1.0f - motion / 50000.0f, 0.15f, 1.0f);
                    }

                    // Bilinear splat to same-Bayer-phase HR neighbors.
                    for (int oy = 0; oy <= 2; oy += 2) {
                        for (int ox = 0; ox <= 2; ox += 2) {
                            int hx = ihx + ox;
                            int hy = ihy + oy;
                            // High-res Bayer phase must match the base (2x,2y) even phase.
                            if ((hx & 1) != 0 || (hy & 1) != 0)
                                continue;
                            if (hx < 0 || hx >= hrW || hy < 0 || hy >= hrH)
                                continue;
                            const float wxk = (ox == 0) ? (1.0f - fx) : fx;
                            const float wyk = (oy == 0) ? (1.0f - fy) : fy;
                            const float wk = wxk * wyk * robustW;
                            if (wk <= 1e-6f)
                                continue;
                            const size_t idx = static_cast<size_t>(hy) * hrW + hx;
                            acc[idx] += wk * val;
                            wgt[idx] += wk;
                        }
                    }
                }
            }
        }

        std::vector<float> hrVal(static_cast<size_t>(hrW) * hrH, 0.0f);
        std::vector<uint8_t> hrHas(static_cast<size_t>(hrW) * hrH, 0);
        for (int y = 0; y < hrH; ++y) {
            for (int x = 0; x < hrW; ++x) {
                const size_t idx = static_cast<size_t>(y) * hrW + x;
                if (wgt[idx] > 0.0f) {
                    hrVal[idx] = acc[idx] / wgt[idx];
                    hrHas[idx] = 1;
                }
            }
        }
        // Hole-fill: interpolate missing same-phase HR pixels from neighbors.
        for (int y = 0; y < hrH; ++y) {
            for (int x = 0; x < hrW; ++x) {
                const size_t idx = static_cast<size_t>(y) * hrW + x;
                if (hrHas[idx])
                    continue;
                float s = 0.0f, swSum = 0.0f;
                for (int dy = -2; dy <= 2; dy += 2) {
                    for (int dx = -2; dx <= 2; dx += 2) {
                        if (dx == 0 && dy == 0)
                            continue;
                        int nx = x + dx, ny = y + dy;
                        if (nx < 0 || nx >= hrW || ny < 0 || ny >= hrH)
                            continue;
                        if (((nx & 1) != (x & 1)) || ((ny & 1) != (y & 1)))
                            continue;
                        const size_t nidx = static_cast<size_t>(ny) * hrW + nx;
                        if (!hrHas[nidx])
                            continue;
                        const float ww = 1.0f / (1.0f + std::abs(dx) + std::abs(dy));
                        s += ww * hrVal[nidx];
                        swSum += ww;
                    }
                }
                hrVal[idx] = swSum > 0.0f ? s / swSum : readRawAt(refF, qBound(0, x / sr, sw - 1), qBound(0, y / sr, sh - 1));
                hrHas[idx] = 1;
            }
        }
        for (int y = 0; y < hrH; ++y) {
            uchar* row = reinterpret_cast<uchar*>(hr.data.data()) + y * hrStride;
            for (int x = 0; x < hrW; ++x) {
                const size_t idx = static_cast<size_t>(y) * hrW + x;
                const int wl = static_cast<int>(whiteFor(refF, x / sr, y / sr));
                int iv = qBound(0, static_cast<int>(hrVal[idx] + 0.5f), wl > 0 ? wl : 65535);
                row[x * 2] = static_cast<uchar>(iv & 0xFF);
                row[x * 2 + 1] = static_cast<uchar>((iv >> 8) & 0xFF);
            }
        }
        mergedRaw = hr;
    } else {
        mergedRaw = mergeFramesDftWiener(rawFrames, grids, referenceIndex);
        if (mergedRaw.data.isEmpty()) {
            mergedRaw = mergeFrames(rawFrames, grids, referenceIndex);
            // Frequency-domain Wiener denoise fallback on merged RAW (8x8 DCT, same-Bayer-phase).
            if (!mergedRaw.data.isEmpty()) {
                const int rw = mergedRaw.size.width();
                const int rh = mergedRaw.size.height();
                const int rbpp = mergedRaw.bitsPerPixel > 0 ? mergedRaw.bitsPerPixel : parseBitsPerPixel(mergedRaw.pixelFormat);
                const int rBytes = (rbpp > 8) ? 2 : 1;
                const int rStride = mergedRaw.stride > 0 ? mergedRaw.stride : rw * rBytes;
                const bool rPacked = isPackedFormat(mergedRaw.pixelFormat);
                if (!rPacked && mergedRaw.data.size() >= rStride * rh && rw >= 16 && rh >= 16) {
                    QByteArray denoised = mergedRaw.data;
                    const float gain = std::max(1.0f, mergedRaw.analogueGain * mergedRaw.digitalGain);
                    auto readV = [&](const QByteArray& buf, int x, int y) -> float {
                        x = qBound(0, x, rw - 1);
                        y = qBound(0, y, rh - 1);
                        const uchar* row = reinterpret_cast<const uchar*>(buf.constData()) + y * rStride;
                        if (rBytes == 1)
                            return static_cast<float>(row[x]);
                        return static_cast<float>(row[x * 2] | (row[x * 2 + 1] << 8));
                    };
                    auto writeV = [&](QByteArray& buf, int x, int y, float v) {
                        uchar* row = reinterpret_cast<uchar*>(buf.data()) + y * rStride;
                        const int maxV = (rBytes == 1) ? 255 : 65535;
                        int iv = qBound(0, static_cast<int>(v + 0.5f), maxV);
                        if (rBytes == 1)
                            row[x] = static_cast<uchar>(iv);
                        else {
                            row[x * 2] = static_cast<uchar>(iv & 0xFF);
                            row[x * 2 + 1] = static_cast<uchar>((iv >> 8) & 0xFF);
                        }
                    };

                    for (int phaseY = 0; phaseY < 2; ++phaseY) {
                        for (int phaseX = 0; phaseX < 2; ++phaseX) {
                            for (int by = phaseY; by + 14 < rh; by += 16) {
                                for (int bx = phaseX; bx + 14 < rw; bx += 16) {
                                    float block[64], dct[64], inv[64];
                                    double mean = 0.0;
                                    for (int j = 0; j < 8; ++j)
                                        for (int i = 0; i < 8; ++i) {
                                            const float v = readV(mergedRaw.data, bx + i * 2, by + j * 2);
                                            block[j * 8 + i] = v;
                                            mean += v;
                                        }
                                    mean /= 64.0;
                                    const float signal = std::max(0.0f, static_cast<float>(mean) - static_cast<float>(mergedRaw.blackLevel));
                                    const float varNoise = noiseVarFor(mergedRaw, bx + phaseX, by + phaseY, signal, gain);
                                    dct8x8(block, dct);
                                    for (int k = 0; k < 64; ++k) {
                                        if (k == 0)
                                            continue;
                                        const float p = dct[k] * dct[k];
                                        const float wiener = std::max(0.0f, (p - varNoise) / (p + 1e-6f));
                                        dct[k] *= wiener;
                                    }
                                    idct8x8(dct, inv);
                                    for (int j = 0; j < 8; ++j)
                                        for (int i = 0; i < 8; ++i)
                                            writeV(denoised, bx + i * 2, by + j * 2, inv[j * 8 + i]);
                                }
                            }
                        }
                    }
                    mergedRaw.data = denoised;
                }
            }
        }
    }

    QImage out;
    if (!mergedRaw.data.isEmpty())
        out = demosaic(mergedRaw);
    if (out.isNull()) {
        qWarning() << "RawPipeline: RAW merge/demosaic failed, returning reference proxy";
        out = reference;
    }

    // Simple chroma denoise: smooth color differences while preserving luma.
    if (!out.isNull() && out.format() == QImage::Format_RGBA8888 && out.width() > 2 && out.height() > 2) {
        QImage src = out;
        const int w = out.width();
        const int h = out.height();
        auto processRows = [&](int yBegin, int yEnd) {
            for (int y = yBegin; y < yEnd; ++y) {
                const uchar* r0 = src.constScanLine(y - 1);
                const uchar* r1 = src.constScanLine(y);
                const uchar* r2 = src.constScanLine(y + 1);
                uchar* dst = out.scanLine(y);
                for (int x = 1; x < w - 1; ++x) {
                    auto yuv = [](const uchar* p, int i, float& Y, float& U, float& V) {
                        const float R = p[i], G = p[i + 1], B = p[i + 2];
                        Y = 0.299f * R + 0.587f * G + 0.114f * B;
                        U = B - Y;
                        V = R - Y;
                    };
                    float Yc, Uc, Vc;
                    yuv(r1, x * 4, Yc, Uc, Vc);
                    float Us = 0, Vs = 0, wSum = 0;
                    const uchar* rows[3] = { r0, r1, r2 };
                    for (int dy = 0; dy < 3; ++dy) {
                        for (int dx = -1; dx <= 1; ++dx) {
                            float Yt, Ut, Vt;
                            yuv(rows[dy], (x + dx) * 4, Yt, Ut, Vt);
                            const float dY = Yt - Yc;
                            const float wgt = std::exp(-(dY * dY) / (2.0f * 30.0f * 30.0f));
                            Us += wgt * Ut;
                            Vs += wgt * Vt;
                            wSum += wgt;
                        }
                    }
                    Us = wSum > 0.0f ? Us / wSum : Uc;
                    Vs = wSum > 0.0f ? Vs / wSum : Vc;
                    const float U = Uc * 0.5f + Us * 0.5f;
                    const float V = Vc * 0.5f + Vs * 0.5f;
                    const float nr = qBound(0.0f, Yc + V, 255.0f);
                    const float nb = qBound(0.0f, Yc + U, 255.0f);
                    const float ng = qBound(0.0f, (Yc - 0.299f * nr - 0.114f * nb) / 0.587f, 255.0f);
                    dst[x * 4 + 0] = static_cast<uchar>(nr + 0.5f);
                    dst[x * 4 + 1] = static_cast<uchar>(ng + 0.5f);
                    dst[x * 4 + 2] = static_cast<uchar>(nb + 0.5f);
                }
            }
        };

        const int hw = std::max(1, QThread::idealThreadCount());
        const int threadCount = std::clamp(hw, 1, 8);
        const int startY = 1;
        const int endY = h - 1;
        const int rows = endY - startY;
        if (threadCount <= 1 || rows < 64) {
            processRows(startY, endY);
        } else {
            QVector<QThread*> threads;
            threads.reserve(threadCount);
            const int rowsPerThread = (rows + threadCount - 1) / threadCount;
            for (int t = 0; t < threadCount; ++t) {
                const int yBegin = startY + t * rowsPerThread;
                const int yEnd = std::min(endY, yBegin + rowsPerThread);
                if (yBegin >= yEnd)
                    break;
                QThread* thread = QThread::create(processRows, yBegin, yEnd);
                threads.append(thread);
                thread->start();
            }
            for (QThread* thread : threads) {
                thread->wait();
                delete thread;
            }
        }
    }

    // Simple lateral chromatic aberration correction from calibration.
    const RawCalibration cal = rawCalibration();
    if (cal.loaded && (std::abs(cal.caRed) > 1e-6f || std::abs(cal.caBlue) > 1e-6f)
        && !out.isNull() && out.format() == QImage::Format_RGBA8888) {
        QImage src = out;
        const int cw = out.width(), ch = out.height();
        const float ccx = (cw - 1) * 0.5f;
        const float ccy = (ch - 1) * 0.5f;
        auto sampleCh = [&](int x, int y, int c) -> float {
            x = qBound(0, x, cw - 1);
            y = qBound(0, y, ch - 1);
            return src.constScanLine(y)[x * 4 + c];
        };
        auto sampleBil = [&](float fx, float fy, int c) -> uchar {
            int x0 = std::clamp(int(std::floor(fx)), 0, cw - 1);
            int y0 = std::clamp(int(std::floor(fy)), 0, ch - 1);
            int x1 = std::min(x0 + 1, cw - 1);
            int y1 = std::min(y0 + 1, ch - 1);
            const float tx = fx - x0, ty = fy - y0;
            const float v00 = sampleCh(x0, y0, c), v10 = sampleCh(x1, y0, c);
            const float v01 = sampleCh(x0, y1, c), v11 = sampleCh(x1, y1, c);
            const float v = (v00 * (1 - tx) + v10 * tx) * (1 - ty) + (v01 * (1 - tx) + v11 * tx) * ty;
            return static_cast<uchar>(qBound(0.0f, v, 255.0f));
        };
        for (int y = 0; y < ch; ++y) {
            uchar* dst = out.scanLine(y);
            for (int x = 0; x < cw; ++x) {
                const float dx = x - ccx;
                const float dy = y - ccy;
                dst[x * 4 + 0] = sampleBil(ccx + dx * (1.0f + cal.caRed), ccy + dy * (1.0f + cal.caRed), 0);
                dst[x * 4 + 2] = sampleBil(ccx + dx * (1.0f + cal.caBlue), ccy + dy * (1.0f + cal.caBlue), 2);
            }
        }
    }

    return out;
}

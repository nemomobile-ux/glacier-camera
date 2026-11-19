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

#include "exifwriter.h"

#include <QDateTime>
#include <QDebug>

#include <exiv2/exiv2.hpp>

#include <cmath>

bool ExifWriter::write(const QString& filePath, const QImage& image, const PhotoExifData& data)
{
    try {
        Exiv2::Image::UniquePtr exivImage = Exiv2::ImageFactory::open(filePath.toStdString());
        if (!exivImage) {
            qWarning() << "ExifWriter: failed to open image for EXIF:" << filePath;
            return false;
        }

        exivImage->readMetadata();
        Exiv2::ExifData& exif = exivImage->exifData();

        if (!data.make.isEmpty())
            exif["Exif.Image.Make"] = data.make.toStdString();
        if (!data.model.isEmpty())
            exif["Exif.Image.Model"] = data.model.toStdString();

        const QString dt = data.dateTime.isEmpty()
            ? QDateTime::currentDateTime().toString(QStringLiteral("yyyy:MM:dd HH:mm:ss"))
            : data.dateTime;
        exif["Exif.Image.DateTime"] = dt.toStdString();
        exif["Exif.Photo.DateTimeOriginal"] = dt.toStdString();
        exif["Exif.Photo.DateTimeDigitized"] = dt.toStdString();

        if (data.orientation >= 1 && data.orientation <= 8)
            exif["Exif.Image.Orientation"] = static_cast<uint16_t>(data.orientation);

        if (!image.isNull()) {
            exif["Exif.Photo.PixelXDimension"] = static_cast<uint32_t>(image.width());
            exif["Exif.Photo.PixelYDimension"] = static_cast<uint32_t>(image.height());
        }

        if (data.exposureTimeSeconds > 0.0) {
            // Represent as rational 1/N or N/1
            if (data.exposureTimeSeconds < 1.0) {
                const int denom = qBound(1, static_cast<int>(std::lround(1.0 / data.exposureTimeSeconds)), 1000000);
                exif["Exif.Photo.ExposureTime"] = Exiv2::Rational(1, denom);
            } else {
                exif["Exif.Photo.ExposureTime"] = Exiv2::Rational(static_cast<int>(std::lround(data.exposureTimeSeconds)), 1);
            }
        }

        if (data.fNumber > 0.0) {
            const int num = static_cast<int>(std::lround(data.fNumber * 100.0));
            exif["Exif.Photo.FNumber"] = Exiv2::Rational(num, 100);
        }

        if (data.isoSpeed > 0) {
            exif["Exif.Photo.ISOSpeedRatings"] = static_cast<uint16_t>(qBound(0, data.isoSpeed, 65535));
            exif["Exif.Photo.PhotographicSensitivity"] = static_cast<uint16_t>(qBound(0, data.isoSpeed, 65535));
        }

        exif["Exif.Image.Software"] = std::string("glacier-camera");
        exif["Exif.Photo.ColorSpace"] = static_cast<uint16_t>(1); // sRGB

        exivImage->setExifData(exif);
        exivImage->writeMetadata();
        return true;
    } catch (const Exiv2::Error& e) {
        qWarning() << "ExifWriter: exiv2 error:" << e.what();
        return false;
    } catch (...) {
        qWarning() << "ExifWriter: unknown error writing EXIF";
        return false;
    }
}

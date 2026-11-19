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

#ifndef EXIFWRITER_H
#define EXIFWRITER_H

#include <QImage>
#include <QString>

struct PhotoExifData {
    QString make = QStringLiteral("Libcamera");
    QString model;
    QString dateTime; // "YYYY:MM:DD HH:MM:SS"
    int orientation = 1; // EXIF orientation
    double exposureTimeSeconds = 0.0; // e.g. 1/100
    double fNumber = 0.0;
    int isoSpeed = 0;
};

class ExifWriter {
public:
    static bool write(const QString& filePath, const QImage& image, const PhotoExifData& data);
};

#endif // EXIFWRITER_H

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

#include "fileutils.h"
#include "exifwriter.h"

#include <QDateTime>
#include <QFile>
#include <QImage>

FileUtils::FileUtils(QObject* parent)
    : QObject { parent }
{
}

bool FileUtils::fileExists(QString fileName)
{
    if (fileName.startsWith("file://")) {
        fileName = fileName.remove("file://");
    }

    return QFile::exists(fileName);
}

void FileUtils::writeBasicExif(const QString& fileName, int orientationDegrees)
{
    QString path = fileName;
    if (path.startsWith("file://")) {
        path = path.remove("file://");
    }

    PhotoExifData data;
    data.make = QStringLiteral("NemoMobile");
    data.dateTime = QDateTime::currentDateTime().toString(QStringLiteral("yyyy:MM:dd HH:mm:ss"));
    const int normalized = ((orientationDegrees % 360) + 360) % 360;
    switch (normalized) {
    case 90:
        data.orientation = 6;
        break;
    case 180:
        data.orientation = 3;
        break;
    case 270:
        data.orientation = 8;
        break;
    default:
        data.orientation = 1;
        break;
    }
    ExifWriter::write(path, QImage(path), data);
}

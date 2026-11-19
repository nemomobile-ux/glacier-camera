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

#ifndef SOFTWAREHDR_H
#define SOFTWAREHDR_H

#include <QImage>
#include <QVector>

class SoftwareHdr
{
public:
    // Merge bracketed exposures into a single LDR image using simple exposure fusion.
    // Input images should have the same size; they will be converted as needed.
    static QImage mergeExposureFusion(const QVector<QImage>& images);

private:
    static float wellExposedness(float r, float g, float b);
};

#endif // SOFTWAREHDR_H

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

#ifndef HDRPLUSPROCESSOR_H
#define HDRPLUSPROCESSOR_H

#include "../../hdrprocessor.h"

#include <QObject>

class HdrPlusProcessor : public QObject, public HdrProcessor, public HdrRawProcessor {
    Q_OBJECT
    Q_PLUGIN_METADATA(IID HdrProcessor_iid FILE "hdrplusplugin.json")
    Q_INTERFACES(HdrProcessor HdrRawProcessor)

public:
    QString name() const override;
    int modeId() const override;
    QImage process(const QVector<QImage>& frames) const override;
    QImage processBracket(const QVector<QImage>& frames,
                          const QVector<float>& exposureFactors) const override;
    QImage processRaw(const QVector<HdrRawFrame>& frames) const override;
};

#endif // HDRPLUSPROCESSOR_H

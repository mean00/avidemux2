
/***************************************************************************
Custom slider
***************************************************************************/

/***************************************************************************
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 ***************************************************************************/
#include "ADM_mwNavSlider.h"
#include "ADM_assert.h"
#include "ADM_default.h"
#include "ADM_inttype.h"
#include <QPainter>
#include <QSlider>
#include <QStyleOptionSlider>
#include <QStylePainter>
#include <QWheelEvent>
#include <stdio.h>
#include <stdlib.h>
/**
    \fn ADM_QSlider
*/
ADM_mwNavSlider::ADM_mwNavSlider(QWidget *parent) : ADM_flyNavSlider(parent)
{
    segments = NULL;
    numOfSegments = 0;
}
/**
    \fn dtor
*/
ADM_mwNavSlider::~ADM_mwNavSlider()
{
    if (segments)
        delete[] segments;
    segments = NULL;
}
/**
    \fn drawCutPoints
*/
void ADM_mwNavSlider::drawCutPoints(void)
{
    if (!segments || numOfSegments < 2 || !totalDuration)
        return;

    int pos, prevpos;
    prevpos = -1;
    QPainter painter(this);
    for (uint32_t i = 1; i < numOfSegments; i++)
    {
        if (segments[i] == ADM_NO_PTS)
            continue;
        pos = (int)(((double)segments[i] * width()) / (double)totalDuration);
        if (pos < 1)
            pos = 1;
        if (pos > width() - 1)
            pos = width() - 1;
        if (pos == prevpos)
            painter.setPen(Qt::darkMagenta);
        else
            painter.setPen(Qt::red);
        prevpos = pos;

        if (layoutDirection() == Qt::LeftToRight)
            painter.drawLine(pos, 1, pos, height() - 3);
        else
            painter.drawLine(width() - pos, 1, width() - pos, height() - 3);
    }
}

/**
    \fn paintEvent
*/
void ADM_mwNavSlider::paintEvent(QPaintEvent *event)
{
    drawCutPoints();

    QSlider::paintEvent(event);

    if (totalDuration > 0)
    {
        uint64_t a = markerATime, b = markerBTime;
        if (a > b)
            std::swap(a, b);
        int left = (int)(((double)a * width()) / (double)totalDuration);
        int right = (int)(((double)b * width()) / (double)totalDuration);
        left = qBound(1, left, width() - 1);
        right = qBound(1, right, width() - 1);
        if (layoutDirection() == Qt::RightToLeft)
        {
            int swp = width() - right;
            right = width() - left;
            left = swp;
        }
        int span = right - left;
        if (span > 2)
        {
            QPainter painter(this);
            painter.setRenderHint(QPainter::Antialiasing, true);
            QRect selRect(left, 6, span, height() - 12);
            painter.fillRect(selRect, QColor(75, 131, 195, 90));
            painter.setPen(QColor(92, 152, 224));
            painter.drawLine(left, 6, right, 6);
            painter.drawLine(left, height() - 6, right, height() - 6);

            // Draw compact [A] and [B] badges
            QFont badgeFont = painter.font();
            badgeFont.setPixelSize(10);
            badgeFont.setBold(true);
            painter.setFont(badgeFont);

            auto drawBadge = [&](int x, const char *label) {
                int bw = 14, bh = 16;
                int bx = qBound(1, x - bw / 2, width() - bw - 1);
                int by = (height() - bh) / 2;
                QRect br(bx, by, bw, bh);
                painter.setPen(QColor(110, 165, 230));
                painter.setBrush(QColor(37, 40, 48));
                painter.drawRoundedRect(br, 3, 3);
                painter.setPen(QColor(230, 235, 245));
                painter.drawText(br, Qt::AlignCenter, label);
            };
            drawBadge(left, "A");
            drawBadge(right, "B");
        }
    }
    else
    {
        drawSelection();
    }

    // Draw the draggable handle on top of markers A and B
    QStylePainter stylePainter(this);
    QStyleOptionSlider opt;
    initStyleOption(&opt);
    opt.subControls = QStyle::SC_SliderHandle;
    if (isSliderDown())
        opt.activeSubControls = QStyle::SC_SliderHandle;
    stylePainter.drawComplexControl(QStyle::CC_Slider, opt);
}
/**
    \fn setMarkerA
*/
void ADM_mwNavSlider::setMarkerA(uint64_t frameIndex)
{
    setMarkers(frameIndex, markerBTime);
}
/**
    \fn setMarkerB
*/
void ADM_mwNavSlider::setMarkerB(uint64_t frameIndex)
{
    setMarkers(markerATime, frameIndex);
}
/**
    \fn setMarkers
*/
void ADM_mwNavSlider::setMarkers(uint64_t frameIndexA, uint64_t frameIndexB)
{
    if (frameIndexA > totalDuration)
        printf("[ADM_QSlider] Marker A is out of bounds (%" PRIu64 ", %" PRIu64 ")\n", markerATime, totalDuration);
    else if (frameIndexB > totalDuration)
        printf("[ADM_QSlider] Marker B is out of bounds (%" PRIu64 ", %" PRIu64 ")\n", markerBTime, totalDuration);
    else
    {
        markerATime = frameIndexA;
        markerBTime = frameIndexB;

        repaint();
    }
}
/**
    \fn setTotalDuration
*/
void ADM_mwNavSlider::setTotalDuration(uint64_t duration)
{
    totalDuration = duration;
    repaint();
}
/**
    \fn setSegments
*/
void ADM_mwNavSlider::setSegments(uint32_t numOfSegs, uint64_t *segPts)
{
    if (segments)
        delete[] segments;
    segments = new uint64_t[numOfSegs];
    for (uint32_t i = 0; i < numOfSegs; i++)
        segments[i] = segPts[i];
    numOfSegments = numOfSegs;
}
/*
    \fn wheelEvent
 */
void ADM_mwNavSlider::wheelEvent(QWheelEvent *e)
{
#if QT_VERSION < QT_VERSION_CHECK(5, 0, 0)
    // printf("Wheel : %d\n",e->delta());
    emit sliderAction(e->delta());
#else
    emit sliderAction(e->angleDelta().ry());
#endif
}
// EOF

/***************************************************************************
*                                                                         *
*   This program is free software; you can redistribute it and/or modify  *
*   it under the terms of the GNU General Public License as published by  *
*   the Free Software Foundation; either version 2 of the License, or     *
*   (at your option) any later version.                                   *
*                                                                         *
***************************************************************************///

#include <QPainter>
#include <QRubberBand>
#include <QMouseEvent>

#include "ADM_default.h"
#include "DIA_flyDialogQt4.h"

#define HANDLE_SIZE       6     // size of painted handles
#define GRAB_MARGIN       8     // width of the sensitive zone along the border
#define CORNER_GRAB_SIZE  18    // size of the sensitive zone of the corners
#define MIN_BAND_SIZE     4     // minimum width / height when resizing

/**

*/
ADM_QRubberBand::ADM_QRubberBand(QWidget *parent) : QRubberBand(QRubberBand::Rectangle, parent)
{
}

ADM_QRubberBand::~ADM_QRubberBand()
{
}

/**
    \fn paintEvent
    \brief Override platform-dependent appearance of QRubberBand
*/
void ADM_QRubberBand::paintEvent(QPaintEvent *event)
{
    QPainter painter(this);
    QPen pen;
    pen.setWidth(2);
    QColor color(Qt::red);
    pen.setColor(color);
    painter.setPen(pen);
    QRect adjustedRect = rect().adjusted(1,1,-1,-1);
    painter.drawRect(adjustedRect);
    color.setAlpha(50);
    QBrush brush = QBrush(color, Qt::DiagCrossPattern);
    adjustedRect = adjustedRect.adjusted(1,1,-1,-1);
    painter.fillRect(adjustedRect, brush);

    // Resize handles: four corners, plus the middle of the sides if there is room
    int w = width();
    int h = height();
    int hs = HANDLE_SIZE;
    if(w < 2*hs+4 || h < 2*hs+4)
        hs = 3;
    int x0 = 2, x1 = (w - hs) / 2, x2 = w - hs - 2;
    int y0 = 2, y1 = (h - hs) / 2, y2 = h - hs - 2;
    QColor solid(Qt::red);
    painter.fillRect(x0, y0, hs, hs, solid);
    painter.fillRect(x2, y0, hs, hs, solid);
    painter.fillRect(x0, y2, hs, hs, solid);
    painter.fillRect(x2, y2, hs, hs, solid);
    if(w >= 4*hs+8)
    {
        painter.fillRect(x1, y0, hs, hs, solid);
        painter.fillRect(x1, y2, hs, hs, solid);
    }
    if(h >= 4*hs+8)
    {
        painter.fillRect(x0, y1, hs, hs, solid);
        painter.fillRect(x2, y1, hs, hs, solid);
    }
    painter.end();
}

/**
    \fn Ctor
*/
ADM_rubberControl::ADM_rubberControl(ADM_flyDialog *fly, QWidget *parent) : QWidget(parent)
{
#define FIRST_RUN_MARKER (-99)
    nestedIgnore = FIRST_RUN_MARKER;
    flyParent=fly;
    rubberControlParent = parent;
    rubberband = new ADM_QRubberBand(this);
    rubberband->setAttribute(Qt::WA_TransparentForMouseEvents);
    setMouseTracking(true); // update cursor shape on hover
    drag = false;
    dragEdges = ADM_RUBBER_EDGE_NONE;
    activeEdges = ADM_RUBBER_EDGE_NONE;
    dragAnchor = ADM_RUBBER_EDGE_NONE;
}

/**
    \fn resizeEvent
*/
void ADM_rubberControl::resizeEvent(QResizeEvent *)
{
    rubberband->resize(size());
}

/**
    \fn showEvent
    \brief Inhibit callback until the dialog has become visible.
*/
void ADM_rubberControl::showEvent(QShowEvent *event)
{
    QWidget::showEvent(event);
    if (nestedIgnore == FIRST_RUN_MARKER)
        nestedIgnore = 0;
}

/**
    \fn hitTest
    \brief Return the edges under the given position (widget coordinates),
           ADM_RUBBER_EDGE_NONE means the inner area.
*/
int ADM_rubberControl::hitTest(const QPoint &pos) const
{
    int w = width();
    int h = height();
    // keep an inner area to grab the selection for moving even if it is small
    int mx = GRAB_MARGIN, my = GRAB_MARGIN;
    if(mx > w/3) mx = w/3;
    if(my > h/3) my = h/3;
    if(mx < 2) mx = 2;
    if(my < 2) my = 2;
    // corners are easier to hit with a larger zone, but leave room for the
    // side handles and the inner area on small selections
    int cx = CORNER_GRAB_SIZE, cy = CORNER_GRAB_SIZE;
    if(cx > w/3) cx = w/3;
    if(cy > h/3) cy = h/3;
    if(cx < mx) cx = mx;
    if(cy < my) cy = my;

    bool nearLeft   = pos.x() < cx;
    bool nearRight  = pos.x() >= w - cx;
    bool nearTop    = pos.y() < cy;
    bool nearBottom = pos.y() >= h - cy;
    // corners
    if(nearTop && nearLeft)     return ADM_RUBBER_EDGE_TOP | ADM_RUBBER_EDGE_LEFT;
    if(nearTop && nearRight)    return ADM_RUBBER_EDGE_TOP | ADM_RUBBER_EDGE_RIGHT;
    if(nearBottom && nearLeft)  return ADM_RUBBER_EDGE_BOTTOM | ADM_RUBBER_EDGE_LEFT;
    if(nearBottom && nearRight) return ADM_RUBBER_EDGE_BOTTOM | ADM_RUBBER_EDGE_RIGHT;
    // sides
    if(pos.x() < mx)      return ADM_RUBBER_EDGE_LEFT;
    if(pos.x() >= w - mx) return ADM_RUBBER_EDGE_RIGHT;
    if(pos.y() < my)      return ADM_RUBBER_EDGE_TOP;
    if(pos.y() >= h - my) return ADM_RUBBER_EDGE_BOTTOM;
    return ADM_RUBBER_EDGE_NONE;
}

/**
    \fn updateCursor
*/
void ADM_rubberControl::updateCursor(int edges)
{
    Qt::CursorShape shape;
    switch(edges)
    {
        case ADM_RUBBER_EDGE_TOP | ADM_RUBBER_EDGE_LEFT:
        case ADM_RUBBER_EDGE_BOTTOM | ADM_RUBBER_EDGE_RIGHT:
            shape = Qt::SizeFDiagCursor; break;
        case ADM_RUBBER_EDGE_TOP | ADM_RUBBER_EDGE_RIGHT:
        case ADM_RUBBER_EDGE_BOTTOM | ADM_RUBBER_EDGE_LEFT:
            shape = Qt::SizeBDiagCursor; break;
        case ADM_RUBBER_EDGE_LEFT:
        case ADM_RUBBER_EDGE_RIGHT:
            shape = Qt::SizeHorCursor; break;
        case ADM_RUBBER_EDGE_TOP:
        case ADM_RUBBER_EDGE_BOTTOM:
            shape = Qt::SizeVerCursor; break;
        default:
            shape = Qt::SizeAllCursor; break;
    }
    setCursor(shape);
}

/**
    \fn enterEvent
*/
#if QT_VERSION < QT_VERSION_CHECK(6,0,0)
void ADM_rubberControl::enterEvent(QEvent *event)
#else
void ADM_rubberControl::enterEvent(QEnterEvent *event)
#endif
{
    if(!drag)
        updateCursor(hitTest(mapFromGlobal(QCursor::pos())));
}

/**
    \fn leaveEvent
*/
void ADM_rubberControl::leaveEvent(QEvent *event)
{
    if(!drag)
        unsetCursor();
}

#if QT_VERSION < QT_VERSION_CHECK(6,0,0)
    #define EVENT_GLOBAL_POS(e) ((e)->globalPos())
    #define EVENT_POS(e)        ((e)->pos())
#else
    #define EVENT_GLOBAL_POS(e) ((e)->globalPosition().toPoint())
    #define EVENT_POS(e)        ((e)->position().toPoint())
#endif

/**
    \fn mousePressEvent
*/
void ADM_rubberControl::mousePressEvent(QMouseEvent *event)
{
    if(event->button() != Qt::LeftButton)
        return;
    QPoint p = EVENT_POS(event);
    dragEdges = hitTest(p);
    // fixed corner: opposite to the grabbed edges, for a side the farther corner
    dragAnchor = ADM_RUBBER_EDGE_NONE;
    if(dragEdges & ADM_RUBBER_EDGE_LEFT)
        dragAnchor |= ADM_RUBBER_EDGE_RIGHT;
    else if(dragEdges & ADM_RUBBER_EDGE_RIGHT)
        dragAnchor |= ADM_RUBBER_EDGE_LEFT;
    else
        dragAnchor |= (2 * p.x() < width()) ? ADM_RUBBER_EDGE_RIGHT : ADM_RUBBER_EDGE_LEFT;
    if(dragEdges & ADM_RUBBER_EDGE_TOP)
        dragAnchor |= ADM_RUBBER_EDGE_BOTTOM;
    else if(dragEdges & ADM_RUBBER_EDGE_BOTTOM)
        dragAnchor |= ADM_RUBBER_EDGE_TOP;
    else
        dragAnchor |= (2 * p.y() < height()) ? ADM_RUBBER_EDGE_BOTTOM : ADM_RUBBER_EDGE_TOP;
    updateCursor(dragEdges);
    dragOffset = EVENT_GLOBAL_POS(event) - pos();
    dragGeometry = geometry();
    drag = true;
}

/**
    \fn mouseReleaseEvent
*/
void ADM_rubberControl::mouseReleaseEvent(QMouseEvent *event)
{
    if(event->button() != Qt::LeftButton)
        return;
    drag = false;
    dragEdges = ADM_RUBBER_EDGE_NONE;
    updateCursor(hitTest(EVENT_POS(event)));
}

/**
    \fn mouseMoveEvent
*/
void ADM_rubberControl::mouseMoveEvent(QMouseEvent *event)
{
    if (!drag)
    {
        updateCursor(hitTest(EVENT_POS(event)));
        return;
    }

    int pw = rubberControlParent->size().width();
    int ph = rubberControlParent->size().height();

    if (dragEdges == ADM_RUBBER_EDGE_NONE)
    {
        // move the whole selection
        int x, y, w, h;
        QPoint delta = EVENT_GLOBAL_POS(event) - dragOffset;
        x = delta.x();
        y = delta.y();
        w = dragGeometry.width();
        h = dragGeometry.height();
        if (x < 0) x = 0;
        if (y < 0) y = 0;
        if ((x+w) > pw) x = pw - w;
        if ((y+h) > ph) y = ph - h;
        // double check
        if (x < 0) x = 0;
        if (y < 0) y = 0;
        move(x,y);
        flyParent->bandMoved(x, y, w, h);
        return;
    }

    // resize: move the grabbed edges only, the others stay where they were
    QPoint d = EVENT_GLOBAL_POS(event) - dragOffset - dragGeometry.topLeft();
    int left   = dragGeometry.x();
    int top    = dragGeometry.y();
    int right  = left + dragGeometry.width();   // exclusive
    int bottom = top + dragGeometry.height();   // exclusive

    if (dragEdges & ADM_RUBBER_EDGE_LEFT)
    {
        left += d.x();
        if (left > right - MIN_BAND_SIZE) left = right - MIN_BAND_SIZE;
        if (left < 0) left = 0;
    }
    if (dragEdges & ADM_RUBBER_EDGE_RIGHT)
    {
        right += d.x();
        if (right < left + MIN_BAND_SIZE) right = left + MIN_BAND_SIZE;
        if (right > pw) right = pw;
    }
    if (dragEdges & ADM_RUBBER_EDGE_TOP)
    {
        top += d.y();
        if (top > bottom - MIN_BAND_SIZE) top = bottom - MIN_BAND_SIZE;
        if (top < 0) top = 0;
    }
    if (dragEdges & ADM_RUBBER_EDGE_BOTTOM)
    {
        bottom += d.y();
        if (bottom < top + MIN_BAND_SIZE) bottom = top + MIN_BAND_SIZE;
        if (bottom > ph) bottom = ph;
    }

    QRect g(left, top, right - left, bottom - top);
    if (g == geometry())
        return;
    if (nestedIgnore)
    {   // e.g. dialog not yet shown, just follow the mouse
        setGeometry(g);
        return;
    }
    nestedIgnore++;
    setGeometry(g);
    nestedIgnore--;
    activeEdges = dragEdges;
    flyParent->bandResized(g.x(), g.y(), g.width(), g.height());
    activeEdges = ADM_RUBBER_EDGE_NONE;
}
//EOF

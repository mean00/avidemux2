/***************************************************************************
        Color grading filter: color wheel, scope view and side tab widgets
        Copyright 2026 szlldm
 ***************************************************************************/

/***************************************************************************
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 ***************************************************************************/
#include <cmath>
#include <QColor>
#include <QFont>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPen>
#include <QStyleOptionTab>
#include <QStylePainter>
#include <QWheelEvent>
#include "Q_colorGrading.h"

#define CG_PI 3.14159265358979323846

static inline float clampf(float x, float lo, float hi)
{
    return x < lo ? lo : (x > hi ? hi : x);
}

static inline float smoothstepf(float e0, float e1, float x)
{
    float t = clampf((x - e0) / (e1 - e0), 0.f, 1.f);
    return t * t * (3.f - 2.f * t);
}

static inline QPointF mousePos(QMouseEvent *ev)
{
#if QT_VERSION >= QT_VERSION_CHECK(6,0,0)
    return ev->position();
#else
    return ev->localPos();
#endif
}

/* ======================================================================
                        tabs on the left side
   ====================================================================== */
cgSideTabBar::cgSideTabBar(QWidget *parent) : QTabBar(parent)
{
    setElideMode(Qt::ElideNone);
    setUsesScrollButtons(false);
    setExpanding(false);
}
/**
    \fn tabSizeHint
    \brief the base class sizes a West tab for vertical text: swap the dimensions for horizontal text
*/
QSize cgSideTabBar::tabSizeHint(int index) const
{
    QSize s = QTabBar::tabSizeHint(index);
    s.transpose();
    s.rwidth() += 8;
    s.rheight() += 6;
    return s;
}
/**
    \fn paintEvent
    \brief the tab shape as a West tab, the label as a North (horizontal) one
*/
void cgSideTabBar::paintEvent(QPaintEvent *ev)
{
    QStylePainter p(this);
    for(int i = 0; i < count(); i++)
    {
        QStyleOptionTab opt;
        initStyleOption(&opt, i);
        p.drawControl(QStyle::CE_TabBarTabShape, opt);
        opt.shape = QTabBar::RoundedNorth;
        p.drawControl(QStyle::CE_TabBarTabLabel, opt);
    }
}

cgSideTabWidget::cgSideTabWidget(QWidget *parent) : QTabWidget(parent)
{
    setTabBar(new cgSideTabBar(this));  // before the position, the bar takes the shape from it
    setTabPosition(QTabWidget::West);
}

/* ======================================================================
                              cgColorWheel
   ====================================================================== */
#define CG_ARC_GAP      5.f     // between disc and arcs
#define CG_ARC_T        14.f    // arc thickness
#define CG_WHEEL_MARGIN 4.f     // room for the knobs / puck outline
#define CG_PUCK_R       6.f
#define CG_WHEEL_R      60.f    // disc radius: the wheel has a fixed size
#define CG_KEY_STEP     0.01f   // arrow keys: puck step (fraction of the radius)
#define CG_KEY_STEP_FINE 0.002f

cgColorWheel::cgColorWheel(QWidget *parent) : QWidget(parent)
{
    _hue = _amount = _level = _sat = 0.f;
    _defHue = _defAmount = _defLevel = _defSat = 0.f;
    _drag = PART_NONE;
    _dragFine = false;
    _dragStartValue = _dragStartAngle = 0.f;
    _discDpr = 0.f;
    _arcsDpr = 0.f;
    _arcsHue = -1.f;
    setMouseTracking(false);
    setFocusPolicy(Qt::StrongFocus);
    setSizePolicy(QSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed));
    setFixedSize(sizeHint());
}

static QSize wheelSizeFor(float R)
{
    float halfW = R + CG_ARC_GAP + CG_ARC_T + CG_WHEEL_MARGIN;
    float halfH = R + CG_PUCK_R + 1.f;     // the arcs end level with the disc
    return QSize((int)ceilf(2.f * halfW), (int)ceilf(2.f * halfH));
}

QSize cgColorWheel::sizeHint(void) const
{
    return wheelSizeFor(CG_WHEEL_R);
}

/**
    \fn screenAngle
    \brief hue (engine convention: 0 = red, 120 = green, 240 = blue) to the screen angle,
           placed approximately where the vectorscope shows that tint
*/
float cgColorWheel::screenAngle(float hueDeg)
{
    return hueDeg + 104.f;
}

/**
    \fn tintColor
    \brief display color of a tint, same hue directions as the engine
*/
void cgColorWheel::tintColor(float hueDeg, float sat, int *r, int *g, int *b)
{
    double h = hueDeg * CG_PI / 180.;
    double v[3];
    for(int i = 0; i < 3; i++)
        v[i] = 0.58 + 0.42 * sat * cos(h - i * 2. * CG_PI / 3.);
    *r = (int)lrint(clampf((float)v[0], 0.f, 1.f) * 255.);
    *g = (int)lrint(clampf((float)v[1], 0.f, 1.f) * 255.);
    *b = (int)lrint(clampf((float)v[2], 0.f, 1.f) * 255.);
}

void cgColorWheel::setValues(float hueDeg, float amount, float level, float sat)
{
    hueDeg = fmodf(hueDeg, 360.f);
    if(hueDeg < 0.f) hueDeg += 360.f;
    _hue = hueDeg;
    _amount = clampf(amount, 0.f, 1.f);
    _level = clampf(level, -1.f, 1.f);
    _sat = clampf(sat, -1.f, 1.f);
    update();
}

void cgColorWheel::setDefaults(float hueDeg, float amount, float level, float sat)
{
    _defHue = hueDeg;
    _defAmount = amount;
    _defLevel = level;
    _defSat = sat;
}

/**
    \fn geometry
    \brief center and radius of the disc. The whole (O) is right aligned: extra width goes to the left.
*/
void cgColorWheel::geometry(QPointF *center, float *radius) const
{
    float w = (float)width(), h = (float)height();
    float R = w * 0.5f - CG_ARC_GAP - CG_ARC_T - CG_WHEEL_MARGIN;
    float rh = h * 0.5f - CG_PUCK_R - 1.f;
    if(rh < R) R = rh;
    if(R < 10.f) R = 10.f;
    *radius = R;
    *center = QPointF(w - (R + CG_ARC_GAP + CG_ARC_T + CG_WHEEL_MARGIN), h * 0.5f);
}

/**
    \fn arcSpan
    \brief half span of the arcs in degrees from the horizontal: the outer edge of the
           round caps is level with the top / bottom of the disc
*/
float cgColorWheel::arcSpan(void) const
{
    QPointF c;
    float R;
    geometry(&c, &R);
    float s = (R - CG_ARC_T * 0.5f) / arcMid();
    return asinf(clampf(s, 0.1f, 1.f)) * (float)(180. / CG_PI);
}

float cgColorWheel::arcMid(void) const
{
    QPointF c;
    float R;
    geometry(&c, &R);
    return R + CG_ARC_GAP + CG_ARC_T * 0.5f;
}

/**
    \fn hit
    \brief which part is under p; for the arcs, angle = elevation in degrees (+ = up)
*/
cgColorWheel::Part cgColorWheel::hit(const QPointF &p, float *angle) const
{
    QPointF c;
    float R;
    geometry(&c, &R);
    double dx = p.x() - c.x(), dy = c.y() - p.y();
    double r = sqrt(dx * dx + dy * dy);
    *angle = (float)(atan2(dy, fabs(dx)) * 180. / CG_PI);
    if(r <= R + CG_ARC_GAP * 0.5f)
        return PART_DISC;
    if(r <= R + CG_ARC_GAP + CG_ARC_T + 6.f && fabsf(*angle) <= arcSpan() + 12.f)
        return (dx < 0.) ? PART_SAT : PART_LEVEL;
    return PART_NONE;
}

float *cgColorWheel::arcValue(Part part)
{
    if(part == PART_SAT) return &_sat;
    if(part == PART_LEVEL) return &_level;
    return NULL;
}

QPointF cgColorWheel::puckPos(void) const
{
    QPointF c;
    float R;
    geometry(&c, &R);
    double a = screenAngle(_hue) * CG_PI / 180.;
    return QPointF(c.x() + cos(a) * _amount * R, c.y() - sin(a) * _amount * R);
}

QPointF cgColorWheel::knobPos(Part part) const
{
    QPointF c;
    float R;
    geometry(&c, &R);
    float v = (part == PART_SAT) ? _sat : _level;
    double a = v * arcSpan() * CG_PI / 180.;
    double rm = arcMid();
    double side = (part == PART_SAT) ? -1. : 1.;
    return QPointF(c.x() + side * cos(a) * rm, c.y() - sin(a) * rm);
}

void cgColorWheel::setFromPoint(const QPointF &p)
{
    QPointF c;
    float R;
    geometry(&c, &R);
    double dx = p.x() - c.x(), dy = c.y() - p.y();
    double dist = sqrt(dx * dx + dy * dy);
    _amount = clampf((float)(dist / R), 0.f, 1.f);
    if(dist > 0.5)
    {
        float h = (float)(atan2(dy, dx) * 180. / CG_PI) - screenAngle(0.f);
        h = fmodf(h, 360.f);
        if(h < 0.f) h += 360.f;
        _hue = h;
    }
    update();
}

/**
    \fn buildDisc
    \brief cached hue / saturation disc at device resolution, antialiased edge
*/
void cgColorWheel::buildDisc(void)
{
    float dpr = (float)devicePixelRatioF();
    QPointF c;
    float R;
    geometry(&c, &R);
    int side = (int)ceilf((2.f * R + 2.f) * dpr);
    if(side < 4) side = 4;
    QImage img(side, side, QImage::Format_ARGB32_Premultiplied);
    float rd = R * dpr, cx = side * 0.5f, cy = side * 0.5f;
    for(int y = 0; y < side; y++)
    {
        QRgb *line = (QRgb *)img.scanLine(y);
        for(int x = 0; x < side; x++)
        {
            float dx = x + 0.5f - cx, dy = cy - (y + 0.5f);
            float r = sqrtf(dx * dx + dy * dy);
            float a = clampf(rd - r + 0.5f, 0.f, 1.f);
            if(a <= 0.f) { line[x] = 0; continue; }
            float hue = (float)(atan2(dy, dx) * 180. / CG_PI) - screenAngle(0.f);
            float sat = clampf(r / rd, 0.f, 1.f);
            int cr, cg, cb;
            tintColor(hue, sat, &cr, &cg, &cb);
            // slightly darker towards the rim reads better
            float shade = 0.78f + 0.12f * (1.f - sat);
            int A = (int)(a * 255.f + 0.5f);
            line[x] = qRgba((int)(cr * shade * a), (int)(cg * shade * a), (int)(cb * shade * a), A);
        }
    }
    img.setDevicePixelRatio(dpr);
    _disc = img;
    _discDpr = dpr;
}

/**
    \fn arcColor
    \brief v in [-1,1]. Saturation: grey to the tint of the wheel, level: dark to bright.
*/
void cgColorWheel::arcColor(Part part, float v, int *r, int *g, int *b) const
{
    float t = (clampf(v, -1.f, 1.f) + 1.f) * 0.5f;
    if(part == PART_SAT)
    {
        tintColor(_hue, t, r, g, b);
        return;
    }
    int k = (int)lrint((0.06f + 0.90f * t) * 255.f);
    *r = *g = *b = k;
}

/**
    \fn buildArcs
    \brief both arcs (round caps, antialiased, darker outline) at device resolution;
           rebuilt when the size changes, or when the hue changes (the saturation arc shows it)
*/
void cgColorWheel::buildArcs(void)
{
    float dpr = (float)devicePixelRatioF();
    int W = (int)ceilf(width() * dpr), H = (int)ceilf(height() * dpr);
    if(W < 1 || H < 1) return;
    QImage img(W, H, QImage::Format_ARGB32_Premultiplied);
    img.fill(0);
    QPointF c;
    float R;
    geometry(&c, &R);
    float cx = (float)c.x() * dpr, cy = (float)c.y() * dpr;
    float rm = arcMid() * dpr, half = CG_ARC_T * 0.5f * dpr;
    float span = arcSpan() * (float)(CG_PI / 180.);
    float capX = rm * cosf(span), capY = rm * sinf(span);
    int y0 = (int)floorf(cy - capY - half - 2.f), y1 = (int)ceilf(cy + capY + half + 2.f);
    if(y0 < 0) y0 = 0;
    if(y1 > H) y1 = H;
    for(int side = 0; side < 2; side++)
    {
        Part part = side ? PART_LEVEL : PART_SAT;
        float sgn = side ? 1.f : -1.f;
        // horizontal extent of this arc
        float xa = cx + sgn * (capX - half - 2.f), xb = cx + sgn * (rm + half + 2.f);
        int x0 = (int)floorf(xa < xb ? xa : xb), x1 = (int)ceilf(xa < xb ? xb : xa);
        if(x0 < 0) x0 = 0;
        if(x1 > W) x1 = W;
        for(int y = y0; y < y1; y++)
        {
            QRgb *line = (QRgb *)img.scanLine(y);
            for(int x = x0; x < x1; x++)
            {
                float dx = (x + 0.5f - cx) * sgn, dy = cy - (y + 0.5f);
                float phi = atan2f(dy, dx);
                float d;    // signed distance to the arc band with round caps, device pixels
                if(fabsf(phi) <= span)
                {
                    float r = sqrtf(dx * dx + dy * dy);
                    d = fabsf(r - rm) - half;
                }else
                {
                    float ey = (phi > 0.f) ? capY : -capY;
                    float ex = dx - capX, ez = dy - ey;
                    d = sqrtf(ex * ex + ez * ez) - half;
                }
                float a = clampf(0.5f - d, 0.f, 1.f);
                if(a <= 0.f) continue;
                int cr, cg, cb;
                arcColor(part, clampf(phi / span, -1.f, 1.f), &cr, &cg, &cb);
                // darker outline
                float shade = 1.f - 0.45f * smoothstepf(-1.6f * dpr, 0.f, d);
                line[x] = qRgba((int)(cr * shade * a), (int)(cg * shade * a), (int)(cb * shade * a), (int)(a * 255.f + 0.5f));
            }
        }
    }
    img.setDevicePixelRatio(dpr);
    _arcs = img;
    _arcsDpr = dpr;
    _arcsHue = _hue;
}

void cgColorWheel::resizeEvent(QResizeEvent *ev)
{
    _disc = QImage();
    _arcs = QImage();
    QWidget::resizeEvent(ev);
}

void cgColorWheel::paintEvent(QPaintEvent *ev)
{
    float dpr = (float)devicePixelRatioF();
    if(_disc.isNull() || _discDpr != dpr)
        buildDisc();
    if(_arcs.isNull() || _arcsDpr != dpr || _arcsHue != _hue)
        buildArcs();
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    QPointF c;
    float R;
    geometry(&c, &R);
    QRectF discRect(c.x() - R - 1.f, c.y() - R - 1.f, 2.f * R + 2.f, 2.f * R + 2.f);
    p.drawImage(discRect, _disc);
    if(!_arcs.isNull())
        p.drawImage(QRectF(0, 0, width(), height()), _arcs);

    // arcs: zero tick, knobs
    float rm = arcMid();
    for(int side = 0; side < 2; side++)
    {
        Part part = side ? PART_LEVEL : PART_SAT;
        float sgn = side ? 1.f : -1.f;
        p.setPen(QPen(QColor(0, 0, 0, 150), 1.2));
        p.drawLine(QPointF(c.x() + sgn * (rm - CG_ARC_T * 0.5f + 1.f), c.y()),
                   QPointF(c.x() + sgn * (rm + CG_ARC_T * 0.5f - 1.f), c.y()));
        float v = (part == PART_SAT) ? _sat : _level;
        int r, g, b;
        arcColor(part, v, &r, &g, &b);
        QPointF k = knobPos(part);
        double kr = CG_ARC_T * 0.5 + 1.0;
        p.setPen(QPen(QColor(0, 0, 0, 220), 2.5));
        p.setBrush(QColor(r, g, b));
        p.drawEllipse(k, kr, kr);
        p.setPen(QPen(QColor(255, 255, 255, 240), 1.5));
        p.setBrush(Qt::NoBrush);
        p.drawEllipse(k, kr, kr);
    }

    // rim, half amount ring, cross hair
    p.setBrush(Qt::NoBrush);
    p.setPen(QPen(QColor(20, 20, 20, 200), 1.2));
    p.drawEllipse(c, R, R);
    p.setPen(QPen(QColor(0, 0, 0, 60), 1.0));
    p.drawEllipse(c, R * 0.5, R * 0.5);
    p.drawLine(QPointF(c.x() - R, c.y()), QPointF(c.x() + R, c.y()));
    p.drawLine(QPointF(c.x(), c.y() - R), QPointF(c.x(), c.y() + R));

    // puck
    QPointF pk = puckPos();
    if(_amount > 0.f)
    {
        p.setPen(QPen(QColor(255, 255, 255, 170), 1.5));
        p.drawLine(c, pk);
    }
    int r, g, b;
    tintColor(_hue, _amount, &r, &g, &b);
    p.setPen(QPen(QColor(0, 0, 0, 220), 2.5));
    p.setBrush(QColor(r, g, b));
    p.drawEllipse(pk, CG_PUCK_R, CG_PUCK_R);
    p.setPen(QPen(QColor(255, 255, 255, 240), 1.5));
    p.setBrush(Qt::NoBrush);
    p.drawEllipse(pk, CG_PUCK_R, CG_PUCK_R);
    if(hasFocus())
    {
        p.setPen(QPen(palette().color(QPalette::Highlight), 1.0, Qt::DotLine));
        p.drawEllipse(c, R + 2.5, R + 2.5);
    }
    if(!isEnabled())
        p.fillRect(QRectF(0, 0, width(), height()), QColor(40, 40, 40, 140));
}

void cgColorWheel::mousePressEvent(QMouseEvent *ev)
{
    if(ev->button() != Qt::LeftButton)
    {
        QWidget::mousePressEvent(ev);
        return;
    }
    QPointF pos = mousePos(ev);
    float angle;
    Part part = hit(pos, &angle);
    // fine adjustment is chosen when the drag starts: pressing or releasing Shift later
    // would rescale the whole movement and make the puck / knob jump
    _dragFine = (ev->modifiers() & Qt::ShiftModifier) != 0;
    if(part == PART_DISC)
    {
        QPointF pk = puckPos();
        double dx = pos.x() - pk.x(), dy = pos.y() - pk.y();
        if(dx * dx + dy * dy > 81.)
        {
            // click away from the puck: jump there
            setFromPoint(pos);
            emit changed();
        }
        _dragStartMouse = pos;
        _dragStartPuck = puckPos();
    }else if(part == PART_SAT || part == PART_LEVEL)
    {
        float *v = arcValue(part);
        QPointF k = knobPos(part);
        double dx = pos.x() - k.x(), dy = pos.y() - k.y();
        double kr = CG_ARC_T * 0.5 + 2.0;
        if(dx * dx + dy * dy > kr * kr)
        {
            // click away from the knob: jump there
            *v = clampf(angle / arcSpan(), -1.f, 1.f);
            update();
            emit changed();
        }
        _dragStartValue = *v;
        _dragStartAngle = angle;
    }
    _drag = part;
}

void cgColorWheel::mouseMoveEvent(QMouseEvent *ev)
{
    if(_drag == PART_NONE) return;
    QPointF pos = mousePos(ev);
    double k = _dragFine ? 0.2 : 1.0;
    if(_drag == PART_DISC)
    {
        QPointF target(_dragStartPuck.x() + (pos.x() - _dragStartMouse.x()) * k,
                       _dragStartPuck.y() + (pos.y() - _dragStartMouse.y()) * k);
        setFromPoint(target);
    }else
    {
        QPointF c;
        float R;
        geometry(&c, &R);
        double dx = pos.x() - c.x(), dy = c.y() - pos.y();
        float angle = (float)(atan2(dy, fabs(dx)) * 180. / CG_PI);
        float *v = arcValue(_drag);
        *v = clampf(_dragStartValue + (float)k * (angle - _dragStartAngle) / arcSpan(), -1.f, 1.f);
        update();
    }
    emit changed();
}

void cgColorWheel::mouseReleaseEvent(QMouseEvent *ev)
{
    _drag = PART_NONE;
    QWidget::mouseReleaseEvent(ev);
}

void cgColorWheel::mouseDoubleClickEvent(QMouseEvent *ev)
{
    _drag = PART_NONE;
    float angle;
    Part part = hit(mousePos(ev), &angle);
    if(part == PART_SAT)
        _sat = _defSat;
    else if(part == PART_LEVEL)
        _level = _defLevel;
    else if(part == PART_DISC)
    {
        _hue = _defHue;
        _amount = _defAmount;
    }else
        return;
    update();
    emit changed();
}

void cgColorWheel::wheelEvent(QWheelEvent *ev)
{
    int d = ev->angleDelta().y();
    if(!d) return;
    float step = (ev->modifiers() & Qt::ShiftModifier) ? 0.002f : 0.01f;
    float angle;
#if QT_VERSION >= QT_VERSION_CHECK(5,14,0)
    QPointF pos = ev->position();
#else
    QPointF pos = ev->posF();
#endif
    Part part = hit(pos, &angle);
    if(part == PART_NONE)
    {
        // empty space around the (O): not ours
        ev->ignore();
        return;
    }
    float *v = arcValue(part);
    if(v)
        *v = clampf(*v + step * d / 120.f, -1.f, 1.f);
    else
        _amount = clampf(_amount + step * d / 120.f, 0.f, 1.f);
    update();
    emit changed();
    ev->accept();
}

/**
    \fn keyPressEvent
    \brief arrow keys move the puck on the screen (Shift = fine)
*/
void cgColorWheel::keyPressEvent(QKeyEvent *ev)
{
    float dx = 0.f, dy = 0.f;   // dy: up
    switch(ev->key())
    {
        case Qt::Key_Left:  dx = -1.f; break;
        case Qt::Key_Right: dx = 1.f; break;
        case Qt::Key_Up:    dy = 1.f; break;
        case Qt::Key_Down:  dy = -1.f; break;
        default:
            QWidget::keyPressEvent(ev);
            return;
    }
    float step = (ev->modifiers() & Qt::ShiftModifier) ? CG_KEY_STEP_FINE : CG_KEY_STEP;
    double a = screenAngle(_hue) * CG_PI / 180.;
    double x = cos(a) * _amount + dx * step;
    double y = sin(a) * _amount + dy * step;
    double len = sqrt(x * x + y * y);
    if(len > 1.)
    {
        // at the rim: keep the direction, stay on the rim
        x /= len;
        y /= len;
        len = 1.;
    }
    _amount = (float)len;
    if(len > 1e-6)
    {
        float h = (float)(atan2(y, x) * 180. / CG_PI) - screenAngle(0.f);
        h = fmodf(h, 360.f);
        if(h < 0.f) h += 360.f;
        _hue = h;
    }
    if(_amount < 1e-4f) _amount = 0.f;
    update();
    emit changed();
    ev->accept();
}

/* ======================================================================
                              cgScopeView
   ====================================================================== */
cgScopeView::cgScopeView(QWidget *parent) : QWidget(parent)
{
    _type = CG_SCOPE_HISTOGRAM_LUMA;
    _zoom = false;
    _valid = false;
    _kr = 0.2126f;
    _kb = 0.0722f;
    memset(_hist, 0, sizeof(_hist));
    memset(_clip, 0, sizeof(_clip));
    _ch = (float)CG_SCOPE_H;
}

int cgScopeView::contentHeight(int type) const
{
    if(type == CG_SCOPE_VECTORSCOPE || type == CG_SCOPE_HISTOGRAM_RGB)
        return height();
    return height() < CG_SCOPE_H ? height() : CG_SCOPE_H;
}

void cgScopeView::traceSize(int type, int *w, int *h) const
{
    double dpr = devicePixelRatioF();
    *w = (int)lrint(width() * dpr);
    *h = (int)lrint(contentHeight(type) * dpr);
}

void cgScopeView::clear(void)
{
    _valid = false;
    update();
}

void cgScopeView::setTrace(int type, bool zoom, const uint32_t *trace, int w, int h, float kr, float kb)
{
    _type = type;
    _zoom = zoom;
    _kr = kr;
    _kb = kb;
    if(!cgScopeIsHistogram(type) && trace && w > 0 && h > 0)
    {
        QImage img((const uchar *)trace, w, h, w * 4, QImage::Format_ARGB32_Premultiplied);
        _trace = img.copy();
        _trace.setDevicePixelRatio(devicePixelRatioF());
    }
    _valid = true;
    update();
}

void cgScopeView::setHistogram(const float *hist, const float *clip)
{
    memcpy(_hist, hist, sizeof(_hist));
    memcpy(_clip, clip, sizeof(_clip));
}

/**
    \fn drawLevels
    \brief waveform graticule: 0..100% in 10% steps, out of range areas shaded
*/
void cgScopeView::drawLevels(QPainter &p, float x0, float x1, bool labels, bool shade)
{
    float H = _ch;
    float yTop = cgWaveformY(1.f) * H, yBot = cgWaveformY(0.f) * H;
    if(shade)
    {
        p.fillRect(QRectF(x0, 0, x1 - x0, yTop), QColor(90, 30, 30, 60));
        p.fillRect(QRectF(x0, yBot, x1 - x0, H - yBot), QColor(30, 30, 90, 60));
    }
    QFont f = font();
    f.setPointSizeF(7.0);
    p.setFont(f);
    for(int i = 0; i <= 10; i++)
    {
        float y = cgWaveformY(i / 10.f) * H;
        bool major = (i == 0 || i == 5 || i == 10);
        p.setPen(QPen(QColor(200, 200, 200, major ? 70 : 28), 1.0));
        p.drawLine(QPointF(x0, y), QPointF(x1, y));
        if(labels && major)
        {
            p.setPen(QColor(170, 170, 170, 200));
            p.drawText(QPointF(x0 + 3, y - 2), QString::number(i * 10));
        }
    }
}

/* histogram colors: red and blue kept pure (any red in the blue reads as purple) */
static const QColor cgHistFill[4]    = { QColor(190, 22, 15), QColor(40, 150, 45), QColor(15, 75, 215), QColor(150, 150, 150) };
static const QColor cgHistOutline[4] = { QColor(255, 75, 60), QColor(90, 230, 90), QColor(70, 140, 255), QColor(235, 235, 235) };

/**
    \fn histogramPath
    \brief curve of one histogram channel (0..3 = R, G, B, luma) inside r
*/
QPainterPath cgScopeView::histogramPath(int c, const QRectF &r, bool closed) const
{
    QPainterPath path;
    float H = (float)r.height() - 6.f;     // a little headroom at the top
    if(closed)
        path.moveTo(r.left(), r.bottom());
    for(int i = 0; i < CG_HIST_N; i++)
    {
        QPointF pt(r.left() + r.width() * i / (CG_HIST_N - 1), r.bottom() - 1.f - _hist[c * CG_HIST_N + i] * H);
        if(!closed && !i)
            path.moveTo(pt);
        else
            path.lineTo(pt);
    }
    if(closed)
    {
        path.lineTo(r.right(), r.bottom());
        path.closeSubpath();
    }
    return path;
}

static inline float histX(const QRectF &r, float level)
{
    return (float)(r.left() + r.width() * cgHistX(level));
}

/**
    \fn drawHistogramGrid
    \brief vertical lines at 25 / 50 / 75 % of the valid range
*/
void cgScopeView::drawHistogramGrid(QPainter &p, const QRectF &r)
{
    p.setPen(QPen(QColor(200, 200, 200, 30), 1.0));
    for(int i = 1; i < 4; i++)
    {
        float x = histX(r, i / 4.f);
        p.drawLine(QPointF(x, r.top()), QPointF(x, r.bottom()));
    }
}

/**
    \fn drawHistogramRange
    \brief drawn over the curves: everything outside the valid range is darkened, the range
           ends get a line, tick marks and (labels) 0 / 100
*/
void cgScopeView::drawHistogramRange(QPainter &p, const QRectF &r, bool labels)
{
    float x0 = histX(r, 0.f), x1 = histX(r, 1.f);
    QColor shade(0, 0, 0, 150);
    p.fillRect(QRectF(r.left(), r.top(), x0 - r.left(), r.height()), shade);
    p.fillRect(QRectF(x1, r.top(), r.right() - x1, r.height()), shade);
    p.setPen(QPen(QColor(220, 220, 220, 90), 1.0));
    p.drawLine(QPointF(x0, r.top()), QPointF(x0, r.bottom()));
    p.drawLine(QPointF(x1, r.top()), QPointF(x1, r.bottom()));
    p.setPen(QPen(QColor(230, 230, 230, 220), 1.5));
    const float tick = 5.f;
    for(int k = 0; k < 2; k++)
    {
        float x = k ? x1 : x0;
        p.drawLine(QPointF(x, r.top()), QPointF(x, r.top() + tick));
        p.drawLine(QPointF(x, r.bottom() - tick), QPointF(x, r.bottom()));
    }
    if(labels)
    {
        QFont f = font();
        f.setPointSizeF(7.0);
        p.setFont(f);
        p.setPen(QColor(190, 190, 190, 220));
        p.drawText(QPointF(x0 + 3.f, r.top() + 11.f), QString("0"));
        p.drawText(QPointF(x1 - 19.f, r.top() + 11.f), QString("100"));
    }
}

/**
    \fn drawClipDot
    \brief clipping indicators of one channel (> 0.1% of the pixels) at the top corners of r
*/
void cgScopeView::drawClipDot(QPainter &p, int c, const QRectF &r, const QColor &col)
{
    p.setPen(Qt::NoPen);
    p.setBrush(col);
    if(_clip[c * 2] > 0.001f)
        p.drawEllipse(QPointF(r.left() + 7.f, r.top() + 7.f), 3.2, 3.2);
    if(_clip[c * 2 + 1] > 0.001f)
        p.drawEllipse(QPointF(r.right() - 7.f, r.top() + 7.f), 3.2, 3.2);
}

/**
    \fn drawHistogram
    \brief R, G, B filled on top of each other (additive), luma as a line
*/
void cgScopeView::drawHistogram(QPainter &p)
{
    float W = (float)width(), H = _ch;
    QRectF r(0, 0, W, H);
    drawHistogramGrid(p, r);
    p.setPen(Qt::NoPen);
    p.setCompositionMode(QPainter::CompositionMode_Plus);
    for(int c = 0; c < 3; c++)
    {
        p.setBrush(cgHistFill[c]);
        p.drawPath(histogramPath(c, r, true));
    }
    p.setCompositionMode(QPainter::CompositionMode_SourceOver);
    p.setBrush(Qt::NoBrush);
    p.setPen(QPen(QColor(235, 235, 235, 210), 1.2));
    p.drawPath(histogramPath(3, r, false));
    drawHistogramRange(p, r, true);
    // clipping indicators: R, G, B side by side
    p.setPen(Qt::NoPen);
    for(int c = 0; c < 3; c++)
    {
        p.setBrush(cgHistOutline[c]);
        if(_clip[c * 2] > 0.001f)
            p.drawEllipse(QPointF(7.f + 9.f * c, 7.f), 3.2, 3.2);
        if(_clip[c * 2 + 1] > 0.001f)
            p.drawEllipse(QPointF(W - 25.f + 9.f * c, 7.f), 3.2, 3.2);
    }
}

/**
    \fn drawHistogramLuma
*/
void cgScopeView::drawHistogramLuma(QPainter &p)
{
    QRectF r(0, 0, width(), _ch);
    drawHistogramGrid(p, r);
    p.setPen(Qt::NoPen);
    p.setBrush(QColor(150, 150, 150, 150));
    p.drawPath(histogramPath(3, r, true));
    p.setBrush(Qt::NoBrush);
    p.setPen(QPen(cgHistOutline[3], 1.2));
    p.drawPath(histogramPath(3, r, false));
    drawHistogramRange(p, r, true);
    drawClipDot(p, 3, r, QColor(240, 240, 240));
}

/**
    \fn drawHistogramRgb
    \brief R, G and B in three rows, using the whole square view
*/
void cgScopeView::drawHistogramRgb(QPainter &p)
{
    static const char *names[3] = { "R", "G", "B" };
    const float gap = 6.f;
    float W = (float)width();
    float rowH = (_ch - 2.f * gap) / 3.f;
    QFont f = font();
    f.setPointSizeF(7.5);
    p.setFont(f);
    for(int c = 0; c < 3; c++)
    {
        QRectF r(0, c * (rowH + gap), W, rowH);
        if(c)   // separator
        {
            p.fillRect(QRectF(0, r.top() - gap, W, gap), palette().color(QPalette::Window));
        }
        drawHistogramGrid(p, r);
        p.setPen(Qt::NoPen);
        p.setBrush(cgHistFill[c]);
        p.drawPath(histogramPath(c, r, true));
        p.setBrush(Qt::NoBrush);
        p.setPen(QPen(cgHistOutline[c], 1.2));
        p.drawPath(histogramPath(c, r, false));
        drawHistogramRange(p, r, c == 0);
        drawClipDot(p, c, r, cgHistOutline[c]);
        p.setPen(cgHistOutline[c]);
        p.drawText(QPointF(r.right() - 26.f, r.top() + 11.f), QString(names[c]));
    }
}

/**
    \fn drawCumulative
    \brief cumulative distribution: fraction of pixels at or below each level
*/
void cgScopeView::drawCumulative(QPainter &p)
{
    float W = (float)width(), H = _ch;
    const float top = 6.f, bottom = H - 2.f;
    QRectF r(0, 0, W, H);
    float x0 = histX(r, 0.f), x1 = histX(r, 1.f);
    drawHistogramGrid(p, r);
    for(int i = 0; i <= 4; i++)
    {
        float y = bottom - (bottom - top) * i / 4.f;
        p.setPen(QPen(QColor(200, 200, 200, (i == 0 || i == 4) ? 60 : 30), 1.0));
        p.drawLine(QPointF(0, y), QPointF(W, y));
    }
    // linear reference: an evenly distributed image
    p.setPen(QPen(QColor(200, 200, 200, 55), 1.0, Qt::DotLine));
    p.drawLine(QPointF(x0, bottom), QPointF(x1, top));
    static const QColor col[4] = { QColor(255, 60, 45, 235), QColor(80, 215, 80, 230), QColor(55, 135, 255, 240), QColor(240, 240, 240, 240) };
    p.setBrush(Qt::NoBrush);
    for(int c = 0; c < 4; c++)
    {
        QPainterPath path;
        for(int i = 0; i < CG_HIST_N; i++)
        {
            QPointF pt(W * i / (CG_HIST_N - 1), bottom - _hist[c * CG_HIST_N + i] * (bottom - top));
            if(!i) path.moveTo(pt); else path.lineTo(pt);
        }
        p.setPen(QPen(col[c], c == 3 ? 1.6 : 1.2));
        p.drawPath(path);
    }
    drawHistogramRange(p, r, false);
    // fraction labels, inside the valid range (the range labels would collide with 100%)
    QFont f = font();
    f.setPointSizeF(7.0);
    p.setFont(f);
    p.setPen(QColor(170, 170, 170, 200));
    for(int i = 1; i <= 4; i++)
    {
        float y = bottom - (bottom - top) * i / 4.f;
        p.drawText(QPointF(x0 + 3.f, y + 10.f), QString::number(i * 25) + QString("%"));
    }
}

void cgScopeView::drawVectorscope(QPainter &p)
{
    float W = (float)width(), H = _ch;
    float cx, cy, sc;
    cgVectorscopeGeometry(W, H, _zoom, &cx, &cy, &sc);
    p.setBrush(Qt::NoBrush);
    p.setPen(QPen(QColor(200, 200, 200, 60), 1.0));
    p.drawEllipse(QPointF(cx, cy), 0.5 * sc, 0.5 * sc);
    p.setPen(QPen(QColor(200, 200, 200, 25), 1.0));
    p.drawEllipse(QPointF(cx, cy), 0.25 * sc, 0.25 * sc);
    p.drawLine(QPointF(cx - 0.5f * sc, cy), QPointF(cx + 0.5f * sc, cy));
    p.drawLine(QPointF(cx, cy - 0.5f * sc), QPointF(cx, cy + 0.5f * sc));

    float kg = 1.f - _kr - _kb;
    // skin tone line
    {
        float r = 0.85f, g = 0.6f, b = 0.45f;
        float Y = _kr * r + kg * g + _kb * b;
        float cb = (b - Y) / (2.f - 2.f * _kb), cr = (r - Y) / (2.f - 2.f * _kr);
        float len = sqrtf(cb * cb + cr * cr);
        p.setPen(QPen(QColor(210, 160, 110, 110), 1.0));
        p.drawLine(QPointF(cx, cy), QPointF(cx + cb / len * 0.5f * sc, cy - cr / len * 0.5f * sc));
    }
    // 75% and 100% targets
    static const float prim[6][3] = { {1,0,0}, {1,0,1}, {0,0,1}, {0,1,1}, {0,1,0}, {1,1,0} };
    static const char *names[6] = { "R", "Mg", "B", "Cy", "G", "Yl" };
    QFont f = font();
    f.setPointSizeF(7.0);
    p.setFont(f);
    for(int t = 0; t < 6; t++)
    {
        for(int k = 0; k < 2; k++)
        {
            float lvl = k ? 1.f : 0.75f;
            float r = prim[t][0] * lvl, g = prim[t][1] * lvl, b = prim[t][2] * lvl;
            float Y = _kr * r + kg * g + _kb * b;
            float cb = (b - Y) / (2.f - 2.f * _kb), cr = (r - Y) / (2.f - 2.f * _kr);
            QPointF pt(cx + cb * sc, cy - cr * sc);
            QColor col((int)(70 + 170 * prim[t][0]), (int)(70 + 170 * prim[t][1]), (int)(70 + 170 * prim[t][2]), k ? 110 : 190);
            p.setPen(QPen(col, 1.0));
            float s = k ? 3.f : 5.f;
            p.drawRect(QRectF(pt.x() - s, pt.y() - s, 2 * s, 2 * s));
            if(k)
            {
                float len = sqrtf(cb * cb + cr * cr);
                QPointF lp(pt.x() + cb / len * 10.f - 6.f, pt.y() - cr / len * 10.f + 4.f);
                p.drawText(lp, QString(names[t]));
            }
        }
    }
    if(_zoom)
    {
        p.setPen(QColor(170, 170, 170, 200));
        p.drawText(QPointF(W - 22.f, H - 6.f), QString("2x"));
    }
}

void cgScopeView::paintEvent(QPaintEvent *ev)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    // the view is square for the vectorscope; the other scopes use the top part, the rest
    // stays empty so that nothing moves when the scope type changes
    _ch = (float)contentHeight(_type);
    QRectF all(0, 0, width(), _ch);
    p.fillRect(all, QColor(16, 16, 16));
    if(!_valid)
        return;
    switch(_type)
    {
        case CG_SCOPE_HISTOGRAM:
            drawHistogram(p);
            break;
        case CG_SCOPE_HISTOGRAM_LUMA:
            drawHistogramLuma(p);
            break;
        case CG_SCOPE_HISTOGRAM_RGB:
            drawHistogramRgb(p);
            break;
        case CG_SCOPE_CUMULATIVE:
            drawCumulative(p);
            break;
        case CG_SCOPE_WAVEFORM:
        case CG_SCOPE_WAVEFORM_RGB:
        case CG_SCOPE_SAT_WAVEFORM:
            // saturation never leaves 0..100%: no out of range shading
            drawLevels(p, 0.f, (float)width(), true, _type != CG_SCOPE_SAT_WAVEFORM);
            p.setRenderHint(QPainter::SmoothPixmapTransform, true);
            p.drawImage(all, _trace);
            break;
        case CG_SCOPE_PARADE:
        case CG_SCOPE_YCBCR_PARADE:
        {
            bool ycc = (_type == CG_SCOPE_YCBCR_PARADE);
            static const char *rgbNames[3] = { "R", "G", "B" };
            static const char *yccNames[3] = { "Y", "Cb", "Cr" };
            const char **names = ycc ? yccNames : rgbNames;
            for(int c = 0; c < 3; c++)
            {
                float x0, x1;
                cgParadePanel(c, &x0, &x1);
                drawLevels(p, x0 * width(), x1 * width(), c == 0);
            }
            p.setRenderHint(QPainter::SmoothPixmapTransform, true);
            p.drawImage(all, _trace);
            QFont f = font();
            f.setPointSizeF(7.5);
            p.setFont(f);
            for(int c = 0; c < 3; c++)
            {
                float x0, x1;
                cgParadePanel(c, &x0, &x1);
                static const QColor label[3] = { QColor(255, 80, 60, 220), QColor(110, 255, 110, 220), QColor(80, 150, 255, 230) };
                static const QColor yccLabel[3] = { QColor(220, 220, 220, 220), QColor(100, 160, 255, 230), QColor(255, 120, 95, 230) };
                p.setPen(ycc ? yccLabel[c] : label[c]);
                p.drawText(QPointF(x1 * width() - (ycc && c ? 17.f : 12.f), 11.f), QString(names[c]));
            }
            break;
        }
        default:
            drawVectorscope(p);
            p.setRenderHint(QPainter::SmoothPixmapTransform, true);
            p.drawImage(all, _trace);
            break;
    }
}
// EOF

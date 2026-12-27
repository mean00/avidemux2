/***************************************************************************
                          Color grading filter, dialog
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
#ifndef Q_colorGrading_h
#define Q_colorGrading_h
#include <vector>
#include <stddef.h>
#include <QImage>
#include <QPainterPath>
#include <QPointF>
#include <QWidget>
#include <QTabBar>
#include <QTabWidget>
#include "ui_colorGrading.h"
#include "colorGrading.h"
#include "DIA_flyDialogQt4.h"
#include "DIA_flyColorGrading.h"

class QLabel;
class QSlider;
class QDoubleSpinBox;
class QCheckBox;
class QComboBox;
class QGridLayout;
class QPushButton;
class QScrollArea;
class QPainter;
class QHBoxLayout;

/**
    \class cgColorWheel
    \brief 3-way corrector control, laid out like (O), fixed size:
           - disc: the puck angle is the hue of the tint, its distance from the center the amount.
             Drag (Shift held when the drag starts = fine), mouse wheel = amount, double-click = reset hue and amount,
             arrow keys = move the puck (Shift = fine).
           - left arc: saturation of the tonal range, right arc: level (brightness), -1 at the
             bottom, 0 in the middle, +1 at the top. The arcs end level with the disc. Click / drag along the arc (Shift = fine),
             mouse wheel over the arc, double-click on the arc = reset that value.
*/
class cgColorWheel : public QWidget
{
    Q_OBJECT
  public:
                cgColorWheel(QWidget *parent = NULL);
    void        setValues(float hueDeg, float amount, float level, float sat);  // does not emit changed()
    void        setDefaults(float hueDeg, float amount, float level, float sat);
    float       hue(void) const { return _hue; }
    float       amount(void) const { return _amount; }
    float       level(void) const { return _level; }
    float       saturation(void) const { return _sat; }
    QSize       sizeHint(void) const;
    static void tintColor(float hueDeg, float sat, int *r, int *g, int *b);
    static float screenAngle(float hueDeg);    // degrees, counter clockwise from +x (vectorscope like layout)

  signals:
    void        changed(void);

  protected:
    void        paintEvent(QPaintEvent *ev);
    void        resizeEvent(QResizeEvent *ev);
    void        mousePressEvent(QMouseEvent *ev);
    void        mouseMoveEvent(QMouseEvent *ev);
    void        mouseReleaseEvent(QMouseEvent *ev);
    void        mouseDoubleClickEvent(QMouseEvent *ev);
    void        wheelEvent(QWheelEvent *ev);
    void        keyPressEvent(QKeyEvent *ev);

  private:
    enum Part { PART_NONE, PART_DISC, PART_SAT, PART_LEVEL };
    float       _hue, _amount, _level, _sat;
    float       _defHue, _defAmount, _defLevel, _defSat;
    Part        _drag;
    bool        _dragFine;      // Shift was held when the drag started
    QPointF     _dragStartMouse, _dragStartPuck;
    float       _dragStartValue, _dragStartAngle;
    QImage      _disc;
    float       _discDpr;
    QImage      _arcs;
    float       _arcsDpr, _arcsHue;

    void        geometry(QPointF *center, float *radius) const;     // disc
    float       arcMid(void) const;                                 // radius of the arc center line
    float       arcSpan(void) const;                                // half span of the arcs, degrees
    Part        hit(const QPointF &p, float *angle) const;          // angle: along the arc, degrees
    float       *arcValue(Part part);
    QPointF     puckPos(void) const;
    QPointF     knobPos(Part part) const;
    void        setFromPoint(const QPointF &p);
    void        buildDisc(void);
    void        buildArcs(void);
    void        arcColor(Part part, float v, int *r, int *g, int *b) const;
};

/**
    \class cgSideTabBar
    \brief tab bar for tabs on the left side, with horizontal text
*/
class cgSideTabBar : public QTabBar
{
  public:
                cgSideTabBar(QWidget *parent = NULL);
  protected:
    QSize       tabSizeHint(int index) const;
    void        paintEvent(QPaintEvent *ev);
};

/**
    \class cgSideTabWidget
    \brief tab widget with the tabs on the left side, horizontal text
*/
class cgSideTabWidget : public QTabWidget
{
  public:
                cgSideTabWidget(QWidget *parent = NULL);
};

/**
    \class cgScopeView
    \brief draws a scope trace (computed by cgComputeScope at device resolution) and an
           antialiased graticule
*/
class cgScopeView : public QWidget
{
  public:
                cgScopeView(QWidget *parent = NULL);
    void        traceSize(int type, int *w, int *h) const;   // device pixels of the area used by that scope
    int         contentHeight(int type) const;              // logical; the vectorscope uses the whole square
    void        setTrace(int type, bool zoom, const uint32_t *trace, int w, int h, float kr, float kb);
    void        setHistogram(const float *hist, const float *clip);
    void        clear(void);

  protected:
    void        paintEvent(QPaintEvent *ev);

  private:
    int         _type;
    bool        _zoom;
    bool        _valid;
    float       _kr, _kb;
    float       _ch;            // logical height of the area used by the current scope
    QImage      _trace;
    float       _hist[4 * CG_HIST_N];
    float       _clip[8];

    void        drawLevels(QPainter &p, float x0, float x1, bool labels, bool shade = true);
    void        drawHistogram(QPainter &p);
    void        drawHistogramLuma(QPainter &p);
    void        drawHistogramRgb(QPainter &p);
    QPainterPath histogramPath(int channel, const QRectF &r, bool closed) const;
    void        drawHistogramGrid(QPainter &p, const QRectF &r);
    void        drawHistogramRange(QPainter &p, const QRectF &r, bool labels);
    void        drawClipDot(QPainter &p, int channel, const QRectF &r, const QColor &col);
    void        drawCumulative(QPainter &p);
    void        drawVectorscope(QPainter &p);
};

/**
    \struct cgFloatControl
    \brief one float parameter: label + slider + spin box. The spin box holds the value.
*/
struct cgFloatControl
{
    size_t          offset;     // in colorGrading
    float           scale;      // displayed value = parameter * scale
    int             decimals;
    QLabel          *label;     // double-click target (reset)
    QSlider         *slider;
    QDoubleSpinBox  *spin;
    int             tab;
};

struct cgBoolControl
{
    size_t          offset;
    QCheckBox       *box;
    int             tab;
};

struct cgWheelControl
{
    size_t          hueOffset;
    size_t          amountOffset;
    size_t          levelOffset;
    size_t          satOffset;
    cgColorWheel    *wheel;
    QLabel          *hueLabel;
    QLabel          *colorLabel;
    QLabel          *satLabel;
    QLabel          *levelLabel;
    int             tab;
};

/**
    \class Ui_colorGradingWindow
*/
class Ui_colorGradingWindow : public QDialog
{
    Q_OBJECT

  protected:
    int                         lock;
    flyColorGrading             *myFly;
    ADM_QCanvas                 *canvas;
    Ui_colorGradingDialog       ui;
    colorGrading                defaults;
    int                         currentTab;     // tab being built
    QTabWidget                  *tabs;

    std::vector<cgFloatControl> floats;
    std::vector<cgBoolControl>  bools;
    std::vector<cgWheelControl> wheels;
    std::vector<QWidget *>      tabOrder;

    QComboBox                   *matrixCombo;
    int                         tabOptions;
    // analyzer panel
    static int                  lastScope;      // SCOPE_ITEM_xxx of the last dialog (this run only, not saved)
    QComboBox                   *scopeCombo;
    QComboBox                   *overlayCombo;
    cgScopeView                 *scopeView;
    QScrollArea                 *infoScroll;
    QLabel                      *infoLabel;

    void        addFloat(QGridLayout *grid, int row, int col, const QString &name, const QString &tip,
                         size_t offset, float minV, float maxV, float scale, int decimals, const QString &suffix);
    void        addBool(QGridLayout *grid, int row, int col, int span, const QString &name, const QString &tip, size_t offset);
    void        addWheel(QHBoxLayout *row, const QString &title, const QString &tip,
                         size_t hueOffset, size_t amountOffset, size_t levelOffset, size_t satOffset);
    static double controlValue(const cgFloatControl &c);
    void        setControlValue(cgFloatControl &c, double v);
    void        fitPreview(void);
    QPushButton *makeTabReset(void);
    void        addTabReset(QGridLayout *grid, int row, int col, int span);
    void        buildTabs(void);
    void        buildAnalyzer(void);
    void        refresh(void);
    void        updateWheelReadout(cgWheelControl &w);

    virtual bool eventFilter(QObject *obj, QEvent *ev);

  public:
                Ui_colorGradingWindow(QWidget *parent, colorGrading *param, ADM_coreVideoFilter *in);
                ~Ui_colorGradingWindow();
    void        gather(colorGrading *param);
    void        paramsToUi(const colorGrading &p);
    void        uiToParams(colorGrading *p);
    void        updateAnalyzer(void);
    void        scopeTraceSize(int type, int *w, int *h);

  private slots:
    void        sliderUpdate(int foo);
    void        floatSliderChanged(int v);
    void        floatSpinChanged(double v);
    void        boolChanged(bool v);
    void        wheelChanged(void);
    void        intChanged(int v);
    void        reset(void);
    void        resetTab(void);
    void        analyzerOptionChanged(int v);
};
#endif // Q_colorGrading_h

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
#include <cmath>
#include <utility>
#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QDoubleSpinBox>
#include <QAbstractButton>
#include <QBoxLayout>
#include <QEvent>
#include <QFont>
#include <QFontDatabase>
#include <QFrame>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLayout>
#include <QPushButton>
#include <QScrollArea>
#include <QSlider>
#include <QTabBar>
#include <QVariant>
#include <QVBoxLayout>
#include "Q_colorGrading.h"
#include "ADM_toolkitQt.h"

#define CGT(x) QCoreApplication::translate("colorGrading", x)
#define OFF(f) offsetof(colorGrading, f)
#define TAB_PROPERTY "cgTab"

static inline float *fptr(colorGrading *p, size_t off) { return (float *)((char *)p + off); }
static inline const float *fptr(const colorGrading *p, size_t off) { return (const float *)((const char *)p + off); }
static inline bool *bptr(colorGrading *p, size_t off) { return (bool *)((char *)p + off); }
static inline const bool *bptr(const colorGrading *p, size_t off) { return (const bool *)((const char *)p + off); }

static inline QString degreeSign(void)
{
    return QString::fromUtf8("\xC2\xB0");
}

static inline double pow10i(int d)
{
    double r = 1.;
    while(d-- > 0) r *= 10.;
    return r;
}

enum
{
    SCOPE_ITEM_HISTOGRAM_LUMA = 0,  // default
    SCOPE_ITEM_HISTOGRAM,
    SCOPE_ITEM_HISTOGRAM_RGB,
    SCOPE_ITEM_CUMULATIVE,
    SCOPE_ITEM_WAVEFORM,
    SCOPE_ITEM_WAVEFORM_RGB,
    SCOPE_ITEM_PARADE,
    SCOPE_ITEM_YCBCR_PARADE,
    SCOPE_ITEM_SAT_WAVEFORM,
    SCOPE_ITEM_VECTORSCOPE,
    SCOPE_ITEM_VECTORSCOPE_ZOOM,
    SCOPE_ITEM_COUNT
};
// the scope combo box holds separators: its items carry their SCOPE_ITEM_xxx as item data

int Ui_colorGradingWindow::lastScope = SCOPE_ITEM_HISTOGRAM_LUMA;

/**
    \fn ctor
*/
Ui_colorGradingWindow::Ui_colorGradingWindow(QWidget *parent, colorGrading *param, ADM_coreVideoFilter *in) : QDialog(parent)
{
    lock = 0;
    myFly = NULL;
    currentTab = -1;
    tabs = NULL;
    matrixCombo = NULL;
    tabOptions = -1;
    scopeCombo = NULL;
    overlayCombo = NULL;
    scopeView = NULL;
    infoScroll = NULL;
    infoLabel = NULL;

    ui.setupUi(this);
    ColorGradingEngine::resetParams(&defaults);

    uint32_t width = in->getInfo()->width;
    uint32_t height = in->getInfo()->height;
    canvas = new ADM_QCanvas(ui.graphicsView, width, height);

    lock++; // no processing while widgets are created
    tabs = new cgSideTabWidget(this);
    tabs->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);
    ui.leftLayout->insertWidget(0, tabs);
    buildTabs();
    buildAnalyzer();

    myFly = new flyColorGrading(this, width, height, in, canvas, ui.horizontalSlider);
    memcpy(&(myFly->param), param, sizeof(colorGrading));
    myFly->window = this;
    myFly->_cookie = &ui;
    myFly->addControl(ui.toolboxLayout, ControlOption::PeekOriginalBtn);
    // tab order: tab bar, controls of the tabs, preview controls, navigation slider (added by the
    // preview), analyzer, dialog buttons in their visual order
    tabOrder.insert(tabOrder.begin(), tabs->tabBar());
    myFly->setTabOrder(tabOrder);
    {
        std::vector<QWidget *> tail;
        tail.push_back(ui.horizontalSlider);
        tail.push_back(scopeCombo);
        tail.push_back(overlayCombo);
        tail.push_back(infoScroll);
        QLayout *bl = ui.buttonBox->layout();
        for(int i = 0; bl && i < bl->count(); i++)
        {
            QAbstractButton *b = qobject_cast<QAbstractButton *>(bl->itemAt(i)->widget());
            if(b) tail.push_back(b);
        }
        for(size_t i = 0; i + 1 < tail.size(); i++)
            QWidget::setTabOrder(tail[i], tail[i + 1]);
    }
    // the preview is fitted whenever the view gets its final size (see fitPreview)
    ui.graphicsView->installEventFilter(this);
    analyzerOptionChanged(0);   // scope type of the remembered combo item (no processing: locked)
    lock--;
    myFly->upload();

    connect(ui.horizontalSlider, SIGNAL(valueChanged(int)), this, SLOT(sliderUpdate(int)));
    QPushButton *resetButton = ui.buttonBox->button(QDialogButtonBox::Reset);
    if(resetButton)
    {
        resetButton->setToolTip(CGT("Reset all settings"));
        connect(resetButton, SIGNAL(clicked()), this, SLOT(reset()));
    }

    QT6_CRASH_WORKAROUND(colorGradingWindow)

    setModal(true);
}
/**
    \fn dtor
*/
Ui_colorGradingWindow::~Ui_colorGradingWindow()
{
    if(myFly) delete myFly;
    myFly = NULL;
    if(canvas) delete canvas;
    canvas = NULL;
}

/* ---------------------------------------------------------------------
                            widget factories
   --------------------------------------------------------------------- */
/**
    \fn addFloat
    \brief label, slider and spin box in a grid, 4 grid columns per control column
*/
void Ui_colorGradingWindow::addFloat(QGridLayout *grid, int row, int col, const QString &name, const QString &tip,
                                     size_t offset, float minV, float maxV, float scale, int decimals, const QString &suffix)
{
    cgFloatControl c;
    c.offset = offset;
    c.scale = scale;
    c.decimals = decimals;
    c.tab = currentTab;
    double res = pow10i(decimals);

    QLabel *label = new QLabel(name);
    label->setToolTip(tip + CGT("\n(double-click to reset)"));
    label->installEventFilter(this);
    c.label = label;
    c.slider = new QSlider(Qt::Horizontal);
    c.slider->setRange((int)lrint(minV * scale * res), (int)lrint(maxV * scale * res));
    c.slider->setToolTip(tip);
    c.slider->setMinimumWidth(120);
    c.spin = new QDoubleSpinBox();
    c.spin->setRange(minV * scale, maxV * scale);
    c.spin->setDecimals(decimals);
    c.spin->setSingleStep(decimals ? 1.0 / res * 5. : 1.0);
    c.spin->setSuffix(suffix);
    c.spin->setToolTip(tip);
    c.spin->setKeyboardTracking(false);
    c.spin->installEventFilter(this);   // Enter commits the value instead of accepting the dialog

    grid->addWidget(c.label, row, col * 4 + 0);
    grid->addWidget(c.slider, row, col * 4 + 1);
    grid->addWidget(c.spin, row, col * 4 + 2);
    grid->setColumnStretch(col * 4 + 1, 1);
    if(col > 0)
        grid->setColumnMinimumWidth(col * 4 - 1, 18);

    connect(c.slider, SIGNAL(valueChanged(int)), this, SLOT(floatSliderChanged(int)));
    connect(c.spin, SIGNAL(valueChanged(double)), this, SLOT(floatSpinChanged(double)));
    tabOrder.push_back(c.slider);
    tabOrder.push_back(c.spin);
    floats.push_back(c);
}
/**
    \fn addBool
*/
void Ui_colorGradingWindow::addBool(QGridLayout *grid, int row, int col, int span, const QString &name, const QString &tip, size_t offset)
{
    cgBoolControl b;
    b.offset = offset;
    b.box = new QCheckBox(name);
    b.box->setToolTip(tip);
    b.tab = currentTab;
    grid->addWidget(b.box, row, col, 1, span);
    connect(b.box, SIGNAL(toggled(bool)), this, SLOT(boolChanged(bool)));
    tabOrder.push_back(b.box);
    bools.push_back(b);
}
/**
    \fn addWheel
    \brief [title + hue / color / saturation / level read-out] [(O) color wheel with saturation and level arcs]
*/
void Ui_colorGradingWindow::addWheel(QHBoxLayout *row, const QString &title, const QString &tip,
                                     size_t hueOffset, size_t amountOffset, size_t levelOffset, size_t satOffset)
{
    cgWheelControl w;
    w.hueOffset = hueOffset;
    w.amountOffset = amountOffset;
    w.levelOffset = levelOffset;
    w.satOffset = satOffset;
    w.tab = currentTab;
    w.wheel = new cgColorWheel();
    w.wheel->setToolTip(tip + CGT("\nDisc: direction = tint, distance = strength. Drag the point (hold Shift\n"
                                  "before dragging = fine), arrow keys move it (Shift = fine),\n"
                                  "mouse wheel = strength, double-click = reset.\n"
                                  "Left arc: saturation, right arc: level (brightness). Click or drag along the arc,\n"
                                  "mouse wheel over the arc, double-click on the arc = reset."));
    w.wheel->setDefaults(*fptr(&defaults, hueOffset), *fptr(&defaults, amountOffset),
                         *fptr(&defaults, levelOffset), *fptr(&defaults, satOffset));
    w.hueLabel = new QLabel();
    w.colorLabel = new QLabel();
    w.satLabel = new QLabel();
    w.levelLabel = new QLabel();
    QLabel *titleLabel = new QLabel(title);
    QFont bold = titleLabel->font();
    bold.setBold(true);
    titleLabel->setFont(bold);
    titleLabel->setToolTip(tip);
    QLabel *labels[4] = { w.hueLabel, w.colorLabel, w.satLabel, w.levelLabel };
    QVBoxLayout *text = new QVBoxLayout();
    text->setSpacing(2);
    text->addWidget(titleLabel);
    text->addSpacing(10);
    for(int i = 0; i < 4; i++)
    {
        labels[i]->setMinimumWidth(78);     // room for "Color 100%": the wheel does not move while values change
        labels[i]->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
        text->addWidget(labels[i]);
    }
    text->addStretch(1);

    // the wheel has a fixed size: extra width goes between the read-out and the wheel
    row->addLayout(text);
    row->addStretch(1);
    row->addWidget(w.wheel, 0, Qt::AlignVCenter);
    connect(w.wheel, SIGNAL(changed()), this, SLOT(wheelChanged()));
    tabOrder.push_back(w.wheel);
    wheels.push_back(w);
}
/**
    \fn addTabReset
    \brief reset button for the controls of the tab being built
*/
QPushButton *Ui_colorGradingWindow::makeTabReset(void)
{
    QPushButton *b = new QPushButton(CGT("Reset tab"));
    b->setToolTip(CGT("Reset the controls of this tab only"));
    b->setProperty(TAB_PROPERTY, currentTab);
    connect(b, SIGNAL(clicked()), this, SLOT(resetTab()));
    tabOrder.push_back(b);
    return b;
}

void Ui_colorGradingWindow::addTabReset(QGridLayout *grid, int row, int col, int span)
{
    grid->addWidget(makeTabReset(), row, col, 1, span, Qt::AlignRight | Qt::AlignBottom);
}

/* ---------------------------------------------------------------------
                            layout
   --------------------------------------------------------------------- */
/**
    \fn buildTabs
*/
void Ui_colorGradingWindow::buildTabs(void)
{
    // ---- Light
    {
        currentTab = tabs->count();
        QWidget *page = new QWidget();
        QGridLayout *g = new QGridLayout(page);
        addFloat(g, 0, 0, CGT("Exposure"), CGT("Exposure correction in stops, applied in linear light"),
                 OFF(exposure), -4.f, 4.f, 1.f, 2, CGT(" EV"));
        addFloat(g, 1, 0, CGT("Contrast"), CGT("Contrast around middle grey"),
                 OFF(contrast), -1.f, 1.f, 100.f, 0, QString());
        addFloat(g, 2, 0, CGT("Highlights"), CGT("Local highlight recovery (negative) or boost (positive), edge aware"),
                 OFF(highlights), -1.f, 1.f, 100.f, 0, QString());
        addFloat(g, 3, 0, CGT("Shadows"), CGT("Local shadow lift (positive) or deepening (negative), edge aware"),
                 OFF(shadows), -1.f, 1.f, 100.f, 0, QString());
        addFloat(g, 0, 1, CGT("Whites"), CGT("Brightest tones (white point)"),
                 OFF(whites), -1.f, 1.f, 100.f, 0, QString());
        addFloat(g, 1, 1, CGT("Blacks"), CGT("Darkest tones (black point)"),
                 OFF(blacks), -1.f, 1.f, 100.f, 0, QString());
        addFloat(g, 2, 1, CGT("Clarity"), CGT("Local mid-tone contrast (texture), negative values soften"),
                 OFF(clarity), -1.f, 1.f, 100.f, 0, QString());
        addBool(g, 3, 4, 2, CGT("Protect highlights"),
                CGT("Soft roll-off instead of hard clipping when brightening, and keep white white when darkening"),
                OFF(highlightRolloff));
        addTabReset(g, 3, 6, 1);
        g->setRowStretch(4, 1);     // rows packed at the top, same spacing as the other tabs
        tabs->addTab(page, CGT("Light"));
    }
    // ---- Color
    {
        currentTab = tabs->count();
        QWidget *page = new QWidget();
        QGridLayout *g = new QGridLayout(page);
        addFloat(g, 0, 0, CGT("Temperature"), CGT("White balance: positive warms (corrects bluish light), negative cools"),
                 OFF(temperature), -1.f, 1.f, 100.f, 0, QString());
        addFloat(g, 1, 0, CGT("Tint"), CGT("White balance: positive adds magenta (corrects green cast), negative adds green"),
                 OFF(tint), -1.f, 1.f, 100.f, 0, QString());
        addFloat(g, 2, 0, CGT("Hue"), CGT("Rotate all hues"),
                 OFF(hueShift), -180.f, 180.f, 1.f, 0, degreeSign());
        addFloat(g, 0, 1, CGT("Vibrance"), CGT("Saturation of muted colors, protects skin tones and saturated colors"),
                 OFF(vibrance), -1.f, 1.f, 100.f, 0, QString());
        addFloat(g, 1, 1, CGT("Saturation"), CGT("Saturation of all colors"),
                 OFF(saturation), -1.f, 1.f, 100.f, 0, QString());
        g->setRowStretch(3, 1);
        addTabReset(g, 3, 6, 1);
        tabs->addTab(page, CGT("Color"));
    }
    // ---- 3-way color wheels
    {
        currentTab = tabs->count();
        QWidget *page = new QWidget();
        QHBoxLayout *h = new QHBoxLayout(page);
        struct { const char *title; const char *tip; size_t hue, amount, luma, sat; } wheelDesc[3] =
        {
            { QT_TRANSLATE_NOOP("colorGrading", "Lift (shadows)"),    QT_TRANSLATE_NOOP("colorGrading", "Shadows"),    OFF(liftHue),  OFF(liftAmount),  OFF(liftLuma),  OFF(liftSat) },
            { QT_TRANSLATE_NOOP("colorGrading", "Gamma (midtones)"),  QT_TRANSLATE_NOOP("colorGrading", "Midtones"),   OFF(gammaHue), OFF(gammaAmount), OFF(gammaLuma), OFF(gammaSat) },
            { QT_TRANSLATE_NOOP("colorGrading", "Gain (highlights)"), QT_TRANSLATE_NOOP("colorGrading", "Highlights"), OFF(gainHue),  OFF(gainAmount),  OFF(gainLuma),  OFF(gainSat) }
        };
        for(int i = 0; i < 3; i++)
        {
            QGroupBox *box = new QGroupBox();      // no title: it is drawn inside, above the read-out
            QHBoxLayout *row = new QHBoxLayout(box);
            row->setContentsMargins(6, 6, 6, 6);
            row->setSpacing(4);
            addWheel(row, CGT(wheelDesc[i].title), CGT(wheelDesc[i].tip), wheelDesc[i].hue, wheelDesc[i].amount,
                     wheelDesc[i].luma, wheelDesc[i].sat);
            h->addWidget(box, 1);
        }
        h->addWidget(makeTabReset(), 0, Qt::AlignBottom);
        tabs->addTab(page, CGT("Color wheels"));
    }
    // ---- Options
    {
        currentTab = tabOptions = tabs->count();
        QWidget *page = new QWidget();
        QGridLayout *g = new QGridLayout(page);
        addBool(g, 0, 0, 2, CGT("Dither output"), CGT("Ordered dither when rounding to 8 bit, avoids banding in gradients"), OFF(dither));
        QLabel *mLabel = new QLabel(CGT("YUV matrix"));
        matrixCombo = new QComboBox();
        matrixCombo->addItem(CGT("Auto (from stream)"));
        matrixCombo->addItem(CGT("BT.601"));
        matrixCombo->addItem(CGT("BT.709"));
        matrixCombo->addItem(CGT("BT.2020"));
        matrixCombo->setToolTip(CGT("Color matrix used to convert to RGB for grading"));
        connect(matrixCombo, SIGNAL(currentIndexChanged(int)), this, SLOT(intChanged(int)));
        g->addWidget(mLabel, 1, 0);
        g->addWidget(matrixCombo, 1, 1, Qt::AlignLeft);
        tabOrder.push_back(matrixCombo);
        QLabel *hint = new QLabel(CGT("Tip: double-click the name of a control to reset it."));
        g->addWidget(hint, 2, 0, 1, 3);
        g->setColumnStretch(2, 1);
        g->setRowStretch(3, 1);
        addTabReset(g, 4, 3, 1);
        tabs->addTab(page, CGT("Options"));
    }
    currentTab = -1;
    tabs->setCurrentIndex(0);
}

/**
    \fn buildAnalyzer
    \brief content of the analyzer panel on the right. Everything has a fixed width,
           so that changing text or scopes never changes the layout.
*/
void Ui_colorGradingWindow::buildAnalyzer(void)
{
    QLabel *title = new QLabel(CGT("<b>Analyzer</b>"));
    ui.analyzerLayout->addWidget(title);

    QHBoxLayout *row = new QHBoxLayout();
    scopeCombo = new QComboBox();
    scopeCombo->setMaxVisibleItems(SCOPE_ITEM_COUNT + 2);   // all items and separators, no scrolling
    scopeCombo->addItem(CGT("Histogram (luma)"), QVariant((int)SCOPE_ITEM_HISTOGRAM_LUMA));
    scopeCombo->addItem(CGT("Histogram (RGB + luma)"), QVariant((int)SCOPE_ITEM_HISTOGRAM));
    scopeCombo->addItem(CGT("Histogram (R, G, B rows)"), QVariant((int)SCOPE_ITEM_HISTOGRAM_RGB));
    scopeCombo->addItem(CGT("Cumulative histogram"), QVariant((int)SCOPE_ITEM_CUMULATIVE));
    scopeCombo->insertSeparator(scopeCombo->count());
    scopeCombo->addItem(CGT("Waveform (luma)"), QVariant((int)SCOPE_ITEM_WAVEFORM));
    scopeCombo->addItem(CGT("Waveform (RGB overlay)"), QVariant((int)SCOPE_ITEM_WAVEFORM_RGB));
    scopeCombo->addItem(CGT("RGB parade"), QVariant((int)SCOPE_ITEM_PARADE));
    scopeCombo->addItem(CGT("YCbCr parade"), QVariant((int)SCOPE_ITEM_YCBCR_PARADE));
    scopeCombo->addItem(CGT("Saturation waveform"), QVariant((int)SCOPE_ITEM_SAT_WAVEFORM));
    scopeCombo->insertSeparator(scopeCombo->count());
    scopeCombo->addItem(CGT("Vectorscope"), QVariant((int)SCOPE_ITEM_VECTORSCOPE));
    scopeCombo->addItem(CGT("Vectorscope 2x"), QVariant((int)SCOPE_ITEM_VECTORSCOPE_ZOOM));
    int lastIndex = scopeCombo->findData(QVariant(lastScope));
    scopeCombo->setCurrentIndex(lastIndex >= 0 ? lastIndex : 0);
    row->addWidget(scopeCombo, 1);
    ui.analyzerLayout->addLayout(row);

    scopeView = new cgScopeView();
    // square, so that switching to / from the vectorscope never moves the widgets below;
    // the other scopes use the top part
    scopeView->setFixedSize(CG_SCOPE_W, CG_SCOPE_W);
    scopeView->setToolTip(CGT("Scopes of the graded image. Hold \"Peek Original\" to see the scopes of the original."));
    ui.analyzerLayout->addWidget(scopeView);

    QHBoxLayout *row2 = new QHBoxLayout();
    QLabel *ovLabel = new QLabel(CGT("Preview overlay:"));
    overlayCombo = new QComboBox();
    overlayCombo->addItem(CGT("None"));
    overlayCombo->addItem(CGT("Clipping warning"));
    overlayCombo->addItem(CGT("False color (exposure)"));
    overlayCombo->addItem(CGT("Gamut warning"));
    overlayCombo->setToolTip(CGT("Clipping: red = clipped highlights, blue = crushed blacks.\n"
                                 "False color: purple < 2.5%, blue < 20%, green = middle grey (38-46%),\n"
                                 "pink = skin one stop over (52-60%), yellow 90-97%, red = clipping.\n"
                                 "Gamut warning: magenta stripes = colors outside the R'G'B' range,\n"
                                 "they clip when converted for display."));
    row2->addWidget(ovLabel);
    row2->addWidget(overlayCombo, 1);
    ui.analyzerLayout->addLayout(row2);

    infoLabel = new QLabel();
    QFont mono = QFontDatabase::systemFont(QFontDatabase::FixedFont);
    mono.setPointSizeF(8.5);
    infoLabel->setFont(mono);
    infoLabel->setAlignment(Qt::AlignTop | Qt::AlignLeft);
    infoLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
    infoLabel->setWordWrap(false);
    infoScroll = new QScrollArea();
    infoScroll->setWidget(infoLabel);
    infoScroll->setWidgetResizable(true);
    infoScroll->setFrameShape(QFrame::NoFrame);
    infoScroll->setFixedWidth(CG_SCOPE_W);
    infoScroll->setMinimumHeight(60);
    ui.analyzerLayout->addWidget(infoScroll, 1);

    connect(scopeCombo, SIGNAL(currentIndexChanged(int)), this, SLOT(analyzerOptionChanged(int)));
    connect(overlayCombo, SIGNAL(currentIndexChanged(int)), this, SLOT(analyzerOptionChanged(int)));

    int panelWidth = ui.analyzerFrame->sizeHint().width();
    if(panelWidth < CG_SCOPE_W + 8)
        panelWidth = CG_SCOPE_W + 24;
    ui.analyzerFrame->setFixedWidth(panelWidth);
}

/* ---------------------------------------------------------------------
                            parameters <-> widgets
   --------------------------------------------------------------------- */
double Ui_colorGradingWindow::controlValue(const cgFloatControl &c)
{
    return c.spin->value();
}

void Ui_colorGradingWindow::setControlValue(cgFloatControl &c, double v)
{
    c.spin->setValue(v);
    v = c.spin->value();    // rounded / clamped by the spin box
    c.slider->setValue((int)lrint(v * pow10i(c.decimals)));
}

void Ui_colorGradingWindow::updateWheelReadout(cgWheelControl &w)
{
    w.hueLabel->setText(CGT("Hue %1").arg(QString::asprintf("%.0f", w.wheel->hue()) + degreeSign()));
    w.colorLabel->setText(CGT("Color %1%").arg(QString::asprintf("%.0f", w.wheel->amount() * 100.f)));
    w.satLabel->setText(CGT("Sat %1").arg(QString::asprintf("%+.0f", w.wheel->saturation() * 100.f)));
    w.levelLabel->setText(CGT("Level %1").arg(QString::asprintf("%+.0f", w.wheel->level() * 100.f)));
}

/**
    \fn paramsToUi
*/
void Ui_colorGradingWindow::paramsToUi(const colorGrading &p)
{
    lock++;
    for(size_t i = 0; i < floats.size(); i++)
    {
        cgFloatControl &c = floats[i];
        setControlValue(c, *fptr(&p, c.offset) * c.scale);
    }
    for(size_t i = 0; i < bools.size(); i++)
        bools[i].box->setChecked(*bptr(&p, bools[i].offset));
    for(size_t i = 0; i < wheels.size(); i++)
    {
        wheels[i].wheel->setValues(*fptr(&p, wheels[i].hueOffset), *fptr(&p, wheels[i].amountOffset),
                                   *fptr(&p, wheels[i].levelOffset), *fptr(&p, wheels[i].satOffset));
        updateWheelReadout(wheels[i]);
    }
    if(matrixCombo)
        matrixCombo->setCurrentIndex(p.matrix <= 3 ? (int)p.matrix : 0);
    lock--;
}
/**
    \fn uiToParams
*/
void Ui_colorGradingWindow::uiToParams(colorGrading *p)
{
    for(size_t i = 0; i < floats.size(); i++)
        *fptr(p, floats[i].offset) = (float)(controlValue(floats[i]) / floats[i].scale);
    for(size_t i = 0; i < bools.size(); i++)
        *bptr(p, bools[i].offset) = bools[i].box->isChecked();
    for(size_t i = 0; i < wheels.size(); i++)
    {
        *fptr(p, wheels[i].hueOffset) = wheels[i].wheel->hue();
        *fptr(p, wheels[i].amountOffset) = wheels[i].wheel->amount();
        *fptr(p, wheels[i].levelOffset) = wheels[i].wheel->level();
        *fptr(p, wheels[i].satOffset) = wheels[i].wheel->saturation();
    }
    if(matrixCombo)
        p->matrix = (uint32_t)(matrixCombo->currentIndex() < 0 ? 0 : matrixCombo->currentIndex());
}
/**
    \fn gather
*/
void Ui_colorGradingWindow::gather(colorGrading *param)
{
    myFly->download();
    memcpy(param, &(myFly->param), sizeof(colorGrading));
}
/**
    \fn refresh
    \brief widgets changed: reprocess the preview
*/
void Ui_colorGradingWindow::refresh(void)
{
    if(lock || !myFly) return;
    lock++;
    myFly->download();
    myFly->sameImage();
    lock--;
}
/* ---------------------------------------------------------------------
                            slots
   --------------------------------------------------------------------- */
void Ui_colorGradingWindow::sliderUpdate(int foo)
{
    if(!myFly) return;
    myFly->sliderChanged();
}

void Ui_colorGradingWindow::floatSliderChanged(int v)
{
    if(lock) return;
    QObject *s = sender();
    for(size_t i = 0; i < floats.size(); i++)
    {
        if(floats[i].slider != s) continue;
        lock++;
        floats[i].spin->setValue(v / pow10i(floats[i].decimals));
        lock--;
        break;
    }
    refresh();
}

void Ui_colorGradingWindow::floatSpinChanged(double v)
{
    if(lock) return;
    QObject *s = sender();
    for(size_t i = 0; i < floats.size(); i++)
    {
        if(floats[i].spin != s) continue;
        lock++;
        floats[i].slider->setValue((int)lrint(v * pow10i(floats[i].decimals)));
        lock--;
        break;
    }
    refresh();
}

void Ui_colorGradingWindow::boolChanged(bool v)
{
    refresh();
}

void Ui_colorGradingWindow::wheelChanged(void)
{
    QObject *s = sender();
    for(size_t i = 0; i < wheels.size(); i++)
        if(wheels[i].wheel == s)
            updateWheelReadout(wheels[i]);
    refresh();
}

void Ui_colorGradingWindow::intChanged(int v)
{
    refresh();
}

/**
    \fn reset
    \brief global reset: every setting
*/
void Ui_colorGradingWindow::reset(void)
{
    if(lock || !myFly) return;
    colorGrading p;
    ColorGradingEngine::resetParams(&p);
    myFly->param = p;
    paramsToUi(p);
    refresh();
}

/**
    \fn resetTab
    \brief reset the controls of one tab
*/
void Ui_colorGradingWindow::resetTab(void)
{
    if(lock || !myFly || !sender()) return;
    int tab = sender()->property(TAB_PROPERTY).toInt();
    colorGrading p = myFly->param;
    uiToParams(&p);
    for(size_t i = 0; i < floats.size(); i++)
        if(floats[i].tab == tab)
            *fptr(&p, floats[i].offset) = *fptr(&defaults, floats[i].offset);
    for(size_t i = 0; i < bools.size(); i++)
        if(bools[i].tab == tab)
            *bptr(&p, bools[i].offset) = *bptr(&defaults, bools[i].offset);
    for(size_t i = 0; i < wheels.size(); i++)
        if(wheels[i].tab == tab)
        {
            *fptr(&p, wheels[i].hueOffset) = *fptr(&defaults, wheels[i].hueOffset);
            *fptr(&p, wheels[i].amountOffset) = *fptr(&defaults, wheels[i].amountOffset);
            *fptr(&p, wheels[i].levelOffset) = *fptr(&defaults, wheels[i].levelOffset);
            *fptr(&p, wheels[i].satOffset) = *fptr(&defaults, wheels[i].satOffset);
        }
    if(tab == tabOptions)
        p.matrix = defaults.matrix;
    myFly->param = p;
    paramsToUi(p);
    refresh();
}

void Ui_colorGradingWindow::analyzerOptionChanged(int v)
{
    if(!myFly) return;   // signals fired while the combo boxes are being filled
    QVariant item = scopeCombo->itemData(scopeCombo->currentIndex());
    int idx = item.isValid() ? item.toInt() : SCOPE_ITEM_HISTOGRAM_LUMA;
    lastScope = idx;
    switch(idx)
    {
        case SCOPE_ITEM_HISTOGRAM:          myFly->scopeType = CG_SCOPE_HISTOGRAM; break;
        case SCOPE_ITEM_HISTOGRAM_RGB:      myFly->scopeType = CG_SCOPE_HISTOGRAM_RGB; break;
        case SCOPE_ITEM_CUMULATIVE:         myFly->scopeType = CG_SCOPE_CUMULATIVE; break;
        case SCOPE_ITEM_WAVEFORM:           myFly->scopeType = CG_SCOPE_WAVEFORM; break;
        case SCOPE_ITEM_WAVEFORM_RGB:       myFly->scopeType = CG_SCOPE_WAVEFORM_RGB; break;
        case SCOPE_ITEM_PARADE:             myFly->scopeType = CG_SCOPE_PARADE; break;
        case SCOPE_ITEM_YCBCR_PARADE:       myFly->scopeType = CG_SCOPE_YCBCR_PARADE; break;
        case SCOPE_ITEM_SAT_WAVEFORM:       myFly->scopeType = CG_SCOPE_SAT_WAVEFORM; break;
        case SCOPE_ITEM_VECTORSCOPE:
        case SCOPE_ITEM_VECTORSCOPE_ZOOM:   myFly->scopeType = CG_SCOPE_VECTORSCOPE; break;
        default:                            myFly->scopeType = CG_SCOPE_HISTOGRAM_LUMA; break;
    }
    myFly->scopeZoom = (idx == SCOPE_ITEM_VECTORSCOPE_ZOOM);
    myFly->overlayMode = overlayCombo->currentIndex();
    if(lock) return;
    lock++;
    myFly->sameImage();
    lock--;
}

/**
    \fn fitPreview
    \brief fit the preview into the view. The preview's own handler reacts to resizes of the
           dialog only, and on opening the view gets its final size after that.
*/
void Ui_colorGradingWindow::fitPreview(void)
{
    if(!myFly || !canvas || canvas->height() <= 0) return;
    QWidget *view = ui.graphicsView;
    if(view->width() < 30 || view->height() < 30) return;
    myFly->fitCanvasIntoView(view->width(), view->height());
    myFly->adjustCanvasPosition();
}

/**
    \fn eventFilter
    \brief - double-click on a control name resets it
           - Enter in a spin box commits the typed value, without accepting the dialog
           - resize of the preview view: fit the preview
*/
bool Ui_colorGradingWindow::eventFilter(QObject *obj, QEvent *ev)
{
    switch(ev->type())
    {
        case QEvent::MouseButtonDblClick:
            for(size_t i = 0; i < floats.size(); i++)
            {
                if(floats[i].label != obj) continue;
                // the spin box handler syncs the slider and refreshes
                floats[i].spin->setValue(*fptr(&defaults, floats[i].offset) * floats[i].scale);
                return true;
            }
            break;
        case QEvent::KeyPress:
        {
            QKeyEvent *k = static_cast<QKeyEvent *>(ev);
            if(k->key() != Qt::Key_Return && k->key() != Qt::Key_Enter)
                break;
            for(size_t i = 0; i < floats.size(); i++)
            {
                QDoubleSpinBox *spin = floats[i].spin;
                if(spin != obj) continue;
                if(!spin->hasFocus()) break;
                spin->interpretText();  // emits valueChanged (no keyboard tracking)
                spin->selectAll();
                return true;
            }
            break;
        }
        case QEvent::Resize:
            if(obj == ui.graphicsView)
                fitPreview();
            break;
        default:
            break;
    }
    return QDialog::eventFilter(obj, ev);
}

/**
    \fn scopeTraceSize
*/
void Ui_colorGradingWindow::scopeTraceSize(int type, int *w, int *h)
{
    if(scopeView)
        scopeView->traceSize(type, w, h);
    else
        *w = *h = 0;
}

/**
    \fn updateAnalyzer
    \brief called by the preview after each processed frame
*/
void Ui_colorGradingWindow::updateAnalyzer(void)
{
    if(!myFly || !scopeView) return;
    scopeView->setHistogram(myFly->hist, myFly->clip);
    scopeView->setTrace(myFly->scopeType, myFly->scopeZoom, myFly->trace.empty() ? NULL : &myFly->trace[0],
                        myFly->traceW, myFly->traceH, myFly->kr, myFly->kb);

    const cgFrameStats &st = myFly->stats;
    if(!st.valid)
    {
        infoLabel->setText(CGT("No measurement"));
        return;
    }
    float keyEv = st.logKey - log2f(0.18f);
    float pLo = ColorGradingEngine::percentile(st, 0.003f) * 100.f;
    float pMid = ColorGradingEngine::percentile(st, 0.5f) * 100.f;
    float pHi = ColorGradingEngine::percentile(st, 0.997f) * 100.f;
    float warm = log2f(st.illum[0] / st.illum[2]);
    float green = log2f(st.illum[1] / sqrtf(st.illum[0] * st.illum[2]));
    QString cast1 = (warm > 0.15f) ? CGT("warm") : ((warm < -0.15f) ? CGT("cool") : CGT("neutral"));
    QString cast2 = (green > 0.10f) ? CGT("+green") : ((green < -0.10f) ? CGT("+magenta") : QString());
    QString keyDesc = (keyEv < -2.5f) ? CGT("low key") : ((keyEv > 1.0f) ? CGT("high key") : CGT("normal"));

    // label / value rows; the labels are padded to the longest one (translations differ in length)
    std::vector<std::pair<QString, QString> > rows;
    rows.push_back(std::make_pair(CGT("Scene key"), CGT("%1 EV  %2").arg(QString::asprintf("%+5.2f", keyEv), keyDesc)));
    rows.push_back(std::make_pair(CGT("Tones"), QString::asprintf("%3.0f / %3.0f / %3.0f %%", pLo, pMid, pHi)));
    rows.push_back(std::make_pair(QString(), CGT("(0.3 / 50 / 99.7 percentile)")));
    rows.push_back(std::make_pair(CGT("Clipped"), CGT("black %1% white %2%")
                   .arg(QString::asprintf("%5.2f", st.clipLow * 100.f), QString::asprintf("%5.2f", st.clipHigh * 100.f))));
    rows.push_back(std::make_pair(CGT("Saturation"), QString::asprintf("%5.1f%%", st.meanSat * 100.f)));
    rows.push_back(std::make_pair(CGT("Light"), cast1 + cast2));
    rows.push_back(std::make_pair(QString(), QString::asprintf("R/B %+.2f  G %+.2f", warm, green)));
    rows.push_back(std::make_pair(CGT("WB confidence"), QString::asprintf("%3.0f%%", st.illumConfidence * 100.f)));
    rows.push_back(std::make_pair(CGT("Letterbox"), CGT("T%1 B%2 L%3 R%4")
                   .arg(st.cropTop).arg(st.cropBottom).arg(st.cropLeft).arg(st.cropRight)));
    int labelWidth = 0;
    for(size_t i = 0; i < rows.size(); i++)
        if(rows[i].first.length() > labelWidth) labelWidth = rows[i].first.length();

    QString text = myFly->statsOriginal ? CGT("Shown frame (original)") : CGT("Shown frame (graded)");
    text += QString("\n");
    for(size_t i = 0; i < rows.size(); i++)
        text += QString(" ") + rows[i].first.leftJustified(labelWidth + 2) + rows[i].second + QString("\n");
    text += QString("\n");
    text += CGT("Processing %1 ms / frame").arg(QString::asprintf("%5.1f", myFly->lastMs));
    infoLabel->setText(text);
}

/**
    \fn DIA_getColorGrading
*/
uint8_t DIA_getColorGrading(colorGrading *param, ADM_coreVideoFilter *in)
{
    uint8_t ret = 0;
    Ui_colorGradingWindow dialog(qtLastRegisteredDialog(), param, in);

    qtRegisterDialog(&dialog);

    if(dialog.exec() == QDialog::Accepted)
    {
        dialog.gather(param);
        ret = 1;
    }

    qtUnregisterDialog(&dialog);

    return ret;
}
// EOF

#include "ui/appearance/style.h"
#include "ui/appearance/icons.h"
#include "ui/appearance/theme.h"

#include <QAbstractItemView>
#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QEvent>
#include <QFrame>
#include <QGroupBox>
#include <QHeaderView>
#include <QLineEdit>
#include <QLinearGradient>
#include <QMenu>
#include <QPainter>
#include <QPainterPath>
#include <QProgressBar>
#include <QPushButton>
#include <QRadioButton>
#include <QScrollBar>
#include <QSlider>
#include <QSpinBox>
#include <QSplitter>
#include <QStyleOption>
#include <QStyleOptionButton>
#include <QStyleOptionComboBox>
#include <QStyleOptionFrame>
#include <QStyleOptionGroupBox>
#include <QStyleOptionHeader>
#include <QStyleOptionMenuItem>
#include <QStyleOptionProgressBar>
#include <QStyleOptionSlider>
#include <QStyleOptionSpinBox>
#include <QStyleOptionTab>
#include <QStyleOptionToolButton>
#include <QStyleOptionViewItem>
#include <QTabBar>
#include <QTabWidget>
#include <QTimer>
#include <QToolButton>
#include <QVariantAnimation>
#include <cmath>

namespace phoneshrink::appearance {
namespace {

using namespace Qt::StringLiterals;

inline qreal pixelAlign(qreal v, qreal dpr) {
    if (dpr <= 0.0) dpr = 1.0;
    return (std::floor(v * dpr) + 0.5) / dpr;
}

inline qreal painterDpr(const QPainter *p) {
    if (p && p->device()) {
        const qreal d = p->device()->devicePixelRatioF();
        if (d > 0.0) return d;
    }
    return 1.0;
}

inline QRectF insetRect(const QRect &r, qreal inset = 0.5) {
    return QRectF(r).adjusted(inset, inset, -inset, -inset);
}

inline bool isToggleCheckbox(const QWidget *w) {
    return w && w->property("psToggle").toBool();
}

inline bool isSegmentedTabBar(const QWidget *w) {
    return w && w->property("psSegmented").toBool();
}

inline bool isSearchLineEdit(const QWidget *w) {
    return w && w->property("psSearch").toBool();
}

inline bool isSegmentButton(const QWidget *w) {
    return w && w->property("psSegmentItem").toBool();
}

inline bool isCompactWidget(const QWidget *w) {
    return w && w->property("psCompact").toBool();
}

inline bool isFilterActive(const QWidget *w) {
    return w && w->property("psFilterActive").toBool();
}

inline QString buttonRole(const QWidget *w) {
    if (!w) return {};
    return w->property("psButton").toString();
}

} // namespace

RefinedStyle::RefinedStyle() : QProxyStyle(u"Fusion"_s) {}

RefinedStyle::~RefinedStyle() {
    for (auto &perWidget : anims_) {
        for (auto &st : perWidget) {
            if (st.anim) st.anim->stop();
        }
    }
    anims_.clear();
}

qreal RefinedStyle::animatedValue(const QWidget *widget, const char *key, qreal target, int durationMs) const {
    if (!widget) return target;
    const int dur = animDuration(durationMs);
    auto &map = anims_[widget];
    const QByteArray k(key);
    auto it = map.find(k);
    if (it == map.end()) {
        AnimState st;
        st.value = target;
        st.target = target;
        map.insert(k, st);
        auto *mutableWidget = const_cast<QWidget *>(widget);
        QObject::connect(mutableWidget, &QObject::destroyed, this, [this, widget]() {
            anims_.remove(widget);
            busyBars_.remove(widget);
        });
        return target;
    }
    if (qFuzzyCompare(it->target, target)) return it->value;
    it->target = target;
    if (dur <= 0) {
        if (it->anim) it->anim->stop();
        it->value = target;
        return target;
    }
    if (!it->anim) {
        auto *a = new QVariantAnimation(const_cast<RefinedStyle *>(this));
        a->setEasingCurve(QEasingCurve::OutCubic);
        QObject::connect(a, &QVariantAnimation::valueChanged, this, [this, widget, k](const QVariant &v) {
            auto wit = anims_.find(widget);
            if (wit == anims_.end()) return;
            auto kit = wit->find(k);
            if (kit == wit->end()) return;
            kit->value = v.toReal();
            const_cast<QWidget *>(widget)->update();
        });
        it->anim = a;
    }
    it->anim->stop();
    it->anim->setDuration(dur);
    it->anim->setStartValue(it->value);
    it->anim->setEndValue(target);
    it->anim->start();
    return it->value;
}

void RefinedStyle::ensureBusyTicker(const QWidget *bar) const {
    if (!bar || isReducedMotion()) return;
    if (!busyBars_.contains(bar)) {
        busyBars_.insert(bar, true);
        auto *mutableBar = const_cast<QWidget *>(bar);
        QObject::connect(mutableBar, &QObject::destroyed, this, [this, bar]() {
            busyBars_.remove(bar);
        });
    }
    if (!busyTimer_) {
        busyTimer_ = new QTimer(const_cast<RefinedStyle *>(this));
        busyTimer_->setInterval(30);
        QObject::connect(busyTimer_, &QTimer::timeout, this, [this]() {
            if (busyBars_.isEmpty() || isReducedMotion()) {
                busyTimer_->stop();
                return;
            }
            busyPhase_ = std::fmod(busyPhase_ + 0.025, 1.0);
            bool anyActive = false;
            for (auto it = busyBars_.begin(); it != busyBars_.end();) {
                auto *pb = qobject_cast<const QProgressBar *>(it.key());
                if (!pb || pb->minimum() != 0 || pb->maximum() != 0) {
                    it = busyBars_.erase(it);
                    continue;
                }
                if (pb->isVisible()) {
                    const_cast<QProgressBar *>(pb)->update();
                    anyActive = true;
                }
                ++it;
            }
            if (!anyActive && busyBars_.isEmpty()) busyTimer_->stop();
        });
    }
    if (!busyTimer_->isActive()) busyTimer_->start();
}

void RefinedStyle::paintFocusHalo(QPainter *p, const QRectF &rect, qreal radius, bool insideOnly) const {
    const auto &t = tokens();
    p->save();
    p->setRenderHint(QPainter::Antialiasing, true);
    p->setBrush(Qt::NoBrush);
    if (!t.highContrast && t.focusHalo.alpha() > 0 && !insideOnly) {
        QPen haloPen(t.focusHalo, 3.0);
        haloPen.setJoinStyle(Qt::RoundJoin);
        p->setPen(haloPen);
        p->drawRoundedRect(rect.adjusted(1.5, 1.5, -1.5, -1.5), qMax(2.0, radius), qMax(2.0, radius));
    }
    QPen ringPen(t.focusRing, 1.6);
    ringPen.setJoinStyle(Qt::RoundJoin);
    p->setPen(ringPen);
    p->drawRoundedRect(rect.adjusted(0.8, 0.8, -0.8, -0.8), qMax(2.0, radius), qMax(2.0, radius));
    p->restore();
}

void RefinedStyle::polish(QWidget *widget) {
    QProxyStyle::polish(widget);
    if (!widget || usesSystemPalette()) return;

    if (qobject_cast<QPushButton *>(widget) || qobject_cast<QToolButton *>(widget) ||
        qobject_cast<QComboBox *>(widget) || qobject_cast<QCheckBox *>(widget) ||
        qobject_cast<QRadioButton *>(widget) || qobject_cast<QTabBar *>(widget) ||
        qobject_cast<QSlider *>(widget) || qobject_cast<QScrollBar *>(widget) ||
        qobject_cast<QAbstractSpinBox *>(widget)) {
        widget->setAttribute(Qt::WA_Hover, true);
    }

    if (auto *edit = qobject_cast<QLineEdit *>(widget)) {
        edit->setAttribute(Qt::WA_Hover, true);
        const bool embedded = qobject_cast<const QAbstractSpinBox *>(edit->parentWidget()) != nullptr ||
                              qobject_cast<const QComboBox *>(edit->parentWidget()) != nullptr;
        if (embedded) {
            edit->setTextMargins(0, 0, 0, 0);
        } else if (isSearchLineEdit(edit)) {
            edit->setTextMargins(26, 0, 4, 0);
        } else {
            edit->setTextMargins(4, 0, 4, 0);
        }
    }

    if (auto *menu = qobject_cast<QMenu *>(widget)) {
        menu->installEventFilter(this);
    } else if (auto *combo = qobject_cast<QComboBox *>(widget)) {
        if (auto *view = combo->view()) {
            if (auto *popup = view->window(); popup && popup != combo->window()) {
                popup->installEventFilter(this);
            }
        }
    } else if (auto *tabs = qobject_cast<QTabBar *>(widget)) {
        if (isSegmentedTabBar(tabs)) {
            tabs->setDrawBase(false);
        }
    } else if (auto *splitter = qobject_cast<QSplitterHandle *>(widget)) {
        splitter->setAttribute(Qt::WA_Hover, true);
    }
}

void RefinedStyle::unpolish(QWidget *widget) {
    if (widget) {
        widget->removeEventFilter(this);
    }
    QProxyStyle::unpolish(widget);
}

bool RefinedStyle::eventFilter(QObject *watched, QEvent *event) {
    if (event && event->type() == QEvent::Show) {
        if (auto *w = qobject_cast<QWidget *>(watched)) {
            if (w->isWindow() && !usesSystemPalette()) {
                syncNativeWindowTheme(*w);
            }
        }
    }
    return QProxyStyle::eventFilter(watched, event);
}

int RefinedStyle::pixelMetric(PixelMetric m, const QStyleOption *opt, const QWidget *w) const {
    if (usesSystemPalette()) return QProxyStyle::pixelMetric(m, opt, w);
    switch (m) {
    case PM_ScrollBarExtent:
        return 12;
    case PM_ScrollBarSliderMin:
        return 28;
    case PM_SplitterWidth:
        return 6;
    case PM_IndicatorWidth:
        return isToggleCheckbox(w) ? metric::toggleWidth : 16;
    case PM_IndicatorHeight:
        return isToggleCheckbox(w) ? metric::toggleHeight : 16;
    case PM_ExclusiveIndicatorWidth:
    case PM_ExclusiveIndicatorHeight:
        return 16;
    case PM_CheckBoxLabelSpacing:
    case PM_RadioButtonLabelSpacing:
        return 8;
    case PM_ButtonMargin:
        return 6;
    case PM_ButtonIconSize:
        return metric::icon;
    case PM_FocusFrameHMargin:
    case PM_FocusFrameVMargin:
        return 2;
    case PM_MenuPanelWidth:
        return 1;
    case PM_MenuHMargin:
        return 4;
    case PM_MenuVMargin:
        return 5;
    case PM_TabBarTabHSpace:
        return isSegmentedTabBar(w) ? 24 : 20;
    case PM_TabBarTabVSpace:
        return isSegmentedTabBar(w) ? 8 : 10;
    case PM_TabBarTabOverlap:
        return isSegmentedTabBar(w) ? 0 : QProxyStyle::pixelMetric(m, opt, w);
    case PM_TabBarBaseHeight:
    case PM_TabBarBaseOverlap:
        return 0;
    case PM_SliderThickness:
    case PM_SliderControlThickness:
        return 20;
    case PM_SliderLength:
        return 16;
    default:
        return QProxyStyle::pixelMetric(m, opt, w);
    }
}

int RefinedStyle::styleHint(StyleHint hint, const QStyleOption *opt, const QWidget *w, QStyleHintReturn *ret) const {
    if (usesSystemPalette()) return QProxyStyle::styleHint(hint, opt, w, ret);
    switch (hint) {
    case SH_DialogButtonLayout:
        return QDialogButtonBox::WinLayout;
    case SH_ScrollBar_Transient:
        return 0;
    case SH_ComboBox_Popup:
        return 0;
    case SH_ItemView_ShowDecorationSelected:
        return 1;
    case SH_Widget_Animate:
        return isReducedMotion() ? 0 : 1;
    case SH_Menu_MouseTracking:
        return 1;
    case SH_TabBar_Alignment:
        return isSegmentedTabBar(w) ? Qt::AlignCenter : Qt::AlignLeft;
    default:
        return QProxyStyle::styleHint(hint, opt, w, ret);
    }
}

QSize RefinedStyle::sizeFromContents(ContentsType type, const QStyleOption *opt, const QSize &size, const QWidget *w) const {
    if (usesSystemPalette()) return QProxyStyle::sizeFromContents(type, opt, size, w);

    switch (type) {
    case CT_PushButton: {
        QSize sz = QProxyStyle::sizeFromContents(type, opt, size, w);
        if (isSegmentButton(w)) {
            sz.setWidth(qMax(sz.width() + 10, 48));
            sz.setHeight(metric::segmentedHeight - 4);
            return sz;
        }
        const QString role = buttonRole(w);
        const bool compact = isCompactWidget(w);
        const auto *btnOpt = qstyleoption_cast<const QStyleOptionButton *>(opt);
        const bool hasText = btnOpt && !btnOpt->text.isEmpty();
        const bool hasIcon = btnOpt && !btnOpt->icon.isNull();
        const int hPad = (role == u"quiet"_s || compact) ? 10 : 14;
        if (hasText) {
            int wCalc = opt->fontMetrics.horizontalAdvance(btnOpt->text) + hPad * 2;
            if (hasIcon) wCalc += btnOpt->iconSize.width() + 6;
            const bool hideMenuArrow = w && w->property("psHideMenuArrow").toBool();
            if ((btnOpt->features & QStyleOptionButton::HasMenu) && !hideMenuArrow) wCalc += 14;
            if (w && !w->property("psBadge").toString().isEmpty()) {
                wCalc += opt->fontMetrics.horizontalAdvance(w->property("psBadge").toString()) + 16;
            }
            sz.setWidth(qMax(sz.width(), wCalc));
        } else if (hasIcon) {
            sz.setWidth(qMax(sz.width(), compact ? 26 : 30));
        }
        const int minH = compact ? metric::compactControl : metric::control;
        sz.setHeight(qMax(sz.height(), minH));
        return sz;
    }
    case CT_LineEdit: {
        QSize sz = QProxyStyle::sizeFromContents(type, opt, size, w);
        const int minH = isSearchLineEdit(w) ? (metric::control - 2) : metric::control;
        sz.setHeight(qMax(sz.height(), minH));
        return sz;
    }
    case CT_ComboBox: {
        QSize sz = QProxyStyle::sizeFromContents(type, opt, size, w);
        sz.setWidth(sz.width() + 14);
        sz.setHeight(qMax(sz.height(), isCompactWidget(w) ? metric::compactControl : metric::control));
        return sz;
    }
    case CT_SpinBox: {
        QSize sz = QProxyStyle::sizeFromContents(type, opt, size, w);
        sz.setWidth(sz.width() + 8);
        sz.setHeight(qMax(sz.height(), isCompactWidget(w) ? metric::compactControl : metric::control));
        return sz;
    }
    case CT_CheckBox: {
        QSize sz = QProxyStyle::sizeFromContents(type, opt, size, w);
        if (isToggleCheckbox(w)) {
            sz.setHeight(qMax(sz.height(), metric::toggleHeight + 4));
            sz.setWidth(qMax(sz.width(), metric::toggleWidth + 4));
        } else {
            sz.setHeight(qMax(sz.height(), 24));
        }
        return sz;
    }
    case CT_MenuItem: {
        QSize sz = QProxyStyle::sizeFromContents(type, opt, size, w);
        if (const auto *mi = qstyleoption_cast<const QStyleOptionMenuItem *>(opt)) {
            if (mi->menuItemType == QStyleOptionMenuItem::Separator) {
                return QSize(sz.width(), 9);
            }
            sz.setHeight(qMax(sz.height(), 30));
            sz.setWidth(sz.width() + 24);
        }
        return sz;
    }
    case CT_TabBarTab: {
        QSize sz = QProxyStyle::sizeFromContents(type, opt, size, w);
        if (isSegmentedTabBar(w)) {
            sz.setHeight(metric::segmentedHeight);
            sz.setWidth(qMax(sz.width() + 8, 64));
        } else {
            sz.setHeight(qMax(sz.height(), 30));
        }
        return sz;
    }
    case CT_HeaderSection: {
        QSize sz = QProxyStyle::sizeFromContents(type, opt, size, w);
        sz.setHeight(qMax(sz.height(), 28));
        return sz;
    }
    default:
        return QProxyStyle::sizeFromContents(type, opt, size, w);
    }
}

QRect RefinedStyle::subElementRect(SubElement element, const QStyleOption *opt, const QWidget *w) const {
    if (usesSystemPalette()) return QProxyStyle::subElementRect(element, opt, w);

    if (element == SE_CheckBoxIndicator) {
        const int indW = isToggleCheckbox(w) ? metric::toggleWidth : 16;
        const int indH = isToggleCheckbox(w) ? metric::toggleHeight : 16;
        const int y = opt->rect.top() + (opt->rect.height() - indH) / 2;
        if (opt->direction == Qt::RightToLeft) {
            return QRect(opt->rect.right() - indW + 1, y, indW, indH);
        }
        return QRect(opt->rect.left(), y, indW, indH);
    }
    if (element == SE_CheckBoxContents) {
        const QRect ind = subElementRect(SE_CheckBoxIndicator, opt, w);
        const int gap = 8;
        if (opt->direction == Qt::RightToLeft) {
            return QRect(opt->rect.left(), opt->rect.top(), qMax(0, ind.left() - opt->rect.left() - gap), opt->rect.height());
        }
        const int left = ind.right() + 1 + gap;
        return QRect(left, opt->rect.top(), qMax(0, opt->rect.right() - left + 1), opt->rect.height());
    }
    if (element == SE_ProgressBarGroove || element == SE_ProgressBarContents) {
        return opt->rect;
    }
    if (element == SE_LineEditContents) {
        if (w && (qobject_cast<const QAbstractSpinBox *>(w->parentWidget()) ||
                  qobject_cast<const QComboBox *>(w->parentWidget()))) {
            return opt->rect;
        }
        const int hPad = isSearchLineEdit(w) ? 6 : 7;
        return opt->rect.adjusted(hPad, 2, -hPad, -2);
    }
    return QProxyStyle::subElementRect(element, opt, w);
}

QRect RefinedStyle::subControlRect(ComplexControl cc, const QStyleOptionComplex *opt,
                                   SubControl sc, const QWidget *w) const {
    if (usesSystemPalette()) return QProxyStyle::subControlRect(cc, opt, sc, w);

    if (cc == CC_ScrollBar) {
        // Hide legacy arrow buttons for clean floating pill scrollbars (Doc 02 §2.1 #12).
        if (sc == SC_ScrollBarAddLine || sc == SC_ScrollBarSubLine) {
            return QRect();
        }
        if (sc == SC_ScrollBarGroove) {
            return opt->rect;
        }
        if (const auto *sb = qstyleoption_cast<const QStyleOptionSlider *>(opt)) {
            const bool horiz = (sb->orientation == Qt::Horizontal);
            const QRect groove = opt->rect;
            const int totalLen = horiz ? groove.width() : groove.height();
            const int range = sb->maximum - sb->minimum;
            if (range <= 0 || totalLen <= 0) {
                return sc == SC_ScrollBarSlider ? groove : QRect();
            }
            const int minSlider = pixelMetric(PM_ScrollBarSliderMin, opt, w);
            const int sliderLen = qBound(minSlider,
                int(qreal(sb->pageStep) / qreal(range + sb->pageStep) * totalLen), totalLen);
            const int avail = qMax(0, totalLen - sliderLen);
            const int pos = qRound(qreal(sb->sliderPosition - sb->minimum) / qreal(range) * avail);
            if (sc == SC_ScrollBarSlider) {
                return horiz
                    ? QRect(groove.left() + pos, groove.top(), sliderLen, groove.height())
                    : QRect(groove.left(), groove.top() + pos, groove.width(), sliderLen);
            }
            if (sc == SC_ScrollBarSubPage) {
                return horiz
                    ? QRect(groove.left(), groove.top(), pos, groove.height())
                    : QRect(groove.left(), groove.top(), groove.width(), pos);
            }
            if (sc == SC_ScrollBarAddPage) {
                return horiz
                    ? QRect(groove.left() + pos + sliderLen, groove.top(), totalLen - pos - sliderLen, groove.height())
                    : QRect(groove.left(), groove.top() + pos + sliderLen, groove.width(), totalLen - pos - sliderLen);
            }
        }
    }

    if (cc == CC_ComboBox) {
        const int arrowW = 26;
        if (sc == SC_ComboBoxFrame) return opt->rect;
        if (sc == SC_ComboBoxArrow) {
            return QRect(opt->rect.right() - arrowW + 1, opt->rect.top(), arrowW, opt->rect.height());
        }
        if (sc == SC_ComboBoxEditField) {
            return opt->rect.adjusted(10, 2, -arrowW, -2);
        }
    }

    if (cc == CC_SpinBox) {
        const int btnW = 22;
        const int midY = opt->rect.top() + opt->rect.height() / 2;
        if (sc == SC_SpinBoxFrame) return opt->rect;
        if (sc == SC_SpinBoxEditField) {
            return opt->rect.adjusted(8, 2, -btnW - 2, -2);
        }
        if (sc == SC_SpinBoxUp) {
            return QRect(opt->rect.right() - btnW + 1, opt->rect.top() + 1, btnW - 1, midY - opt->rect.top() - 1);
        }
        if (sc == SC_SpinBoxDown) {
            return QRect(opt->rect.right() - btnW + 1, midY, btnW - 1, opt->rect.bottom() - midY);
        }
    }

    return QProxyStyle::subControlRect(cc, opt, sc, w);
}

void RefinedStyle::drawPrimitive(PrimitiveElement el, const QStyleOption *opt, QPainter *p, const QWidget *w) const {
    if (usesSystemPalette()) {
        QProxyStyle::drawPrimitive(el, opt, p, w);
        return;
    }
    const auto &t = tokens();

    switch (el) {
    case PE_FrameFocusRect: {
        // Non-jittering outer focus glow drawn cleanly inside focus bounds.
        if (w && (qobject_cast<const QAbstractItemView *>(w) || qobject_cast<const QAbstractItemView *>(w->parentWidget()))) {
            paintFocusHalo(p, QRectF(opt->rect).adjusted(1, 1, -1, -1), metric::radius, true);
        }
        return;
    }

    case PE_PanelLineEdit: {
        // SpinBox & editable ComboBox paint their own outer chrome; never draw a nested inner frame.
        if (w && (qobject_cast<const QAbstractSpinBox *>(w->parentWidget()) ||
                  qobject_cast<const QComboBox *>(w->parentWidget()))) {
            return;
        }
        const bool enabled = opt->state & State_Enabled;
        const bool focused = enabled && (opt->state & State_HasFocus || (w && w->hasFocus()));
        const bool hovered = enabled && (opt->state & State_MouseOver);
        const bool search = isSearchLineEdit(w);
        const QRectF r = insetRect(opt->rect, 0.5);
        const qreal rad = search ? (r.height() * 0.5) : metric::radius;

        p->save();
        p->setRenderHint(QPainter::Antialiasing, true);
        const QColor bg = !enabled ? t.disabledBg
                        : search   ? (t.dark ? t.wellBg : QColor("#EAECEF"))
                                   : t.inputBg;
        QColor border = !enabled ? t.disabledOutline
                      : focused  ? t.focusRing
                      : hovered  ? t.controlOutline
                                 : (w && w->property("psField").toBool() ? t.controlOutline : t.controlBorder);

        p->setPen(QPen(border, 1.0));
        p->setBrush(bg);
        p->drawRoundedRect(r, rad, rad);

        // Subtle inner top recess shadow in Light mode
        if (enabled && !t.dark && !focused) {
            QPainterPath clip;
            clip.addRoundedRect(r.adjusted(0.5, 0.5, -0.5, -0.5), rad, rad);
            p->setClipPath(clip);
            p->setPen(QPen(QColor(0, 0, 0, 14), 1.0));
            p->drawLine(QPointF(r.left() + 2, r.top() + 1.0), QPointF(r.right() - 2, r.top() + 1.0));
            p->setClipping(false);
        }

        if (search) {
            const QRectF iconRect(r.left() + 10.0, r.center().y() - 7.0, 14.0, 14.0);
            paintGlyph(*p, iconRect, Glyph::Search, enabled ? t.textSecondary : t.disabledText);

            if (const auto *le = qobject_cast<const QLineEdit *>(w)) {
                const QString hint = le->property("psShortcutHint").toString();
                if (!hint.isEmpty() && le->text().isEmpty() && !focused) {
                    QFont hf = le->font();
                    hf.setPixelSize(11);
                    hf.setWeight(QFont::Medium);
                    p->setFont(hf);
                    const QFontMetrics fm(hf);
                    const int tw = fm.horizontalAdvance(hint);
                    const QRectF chipRect(r.right() - tw - 18.0, r.center().y() - 9.0, tw + 10.0, 18.0);
                    if (chipRect.left() > r.left() + 80.0) {
                        p->setPen(QPen(t.hairline, 1.0));
                        p->setBrush(t.dark ? QColor(255, 255, 255, 14) : QColor(255, 255, 255, 190));
                        p->drawRoundedRect(chipRect, 4.0, 4.0);
                        p->setPen(t.textTertiary);
                        p->drawText(chipRect, Qt::AlignCenter, hint);
                    }
                }
            }
        }
        p->restore();
        if (focused) paintFocusHalo(p, QRectF(opt->rect), rad);
        return;
    }

    case PE_IndicatorCheckBox: {
        const bool enabled = opt->state & State_Enabled;
        const bool checked = opt->state & State_On;
        const bool mixed = opt->state & State_NoChange;
        const bool hovered = enabled && (opt->state & State_MouseOver);
        const bool pressed = enabled && (opt->state & State_Sunken);

        if (isToggleCheckbox(w)) {
            const qreal progress = animatedValue(w, "toggle", checked ? 1.0 : 0.0, 150);
            const QRectF track = insetRect(opt->rect, 0.5);
            const qreal rad = track.height() * 0.5;

            auto lerpColor = [](const QColor &a, const QColor &b, qreal f) {
                return QColor::fromRgbF(
                    a.redF() + (b.redF() - a.redF()) * f,
                    a.greenF() + (b.greenF() - a.greenF()) * f,
                    a.blueF() + (b.blueF() - a.blueF()) * f,
                    a.alphaF() + (b.alphaF() - a.alphaF()) * f);
            };
            const QColor offTrack = t.dark ? QColor("#3E3E45") : QColor("#CFD3DC");
            const QColor onTrack = hovered ? t.accentHover : t.accent;
            const QColor trackFill = !enabled ? t.disabledBg : lerpColor(offTrack, onTrack, progress);

            p->save();
            p->setRenderHint(QPainter::Antialiasing, true);
            p->setPen(enabled ? QPen(checked ? Qt::transparent : t.controlBorder, 1.0) : QPen(t.disabledOutline, 1.0));
            p->setBrush(trackFill);
            p->drawRoundedRect(track, rad, rad);

            // White circular thumb (16x16 inside 34x20)
            const qreal pad = 2.0;
            const qreal knobSize = track.height() - pad * 2.0;
            const qreal knobW = pressed ? knobSize + 2.0 : knobSize;
            const qreal minX = track.left() + pad;
            const qreal maxX = track.right() - pad - knobW;
            const qreal x = minX + (maxX - minX) * progress;
            const QRectF knobRect(x, track.top() + pad, knobW, knobSize);

            if (enabled) {
                p->setPen(Qt::NoPen);
                p->setBrush(QColor(0, 0, 0, t.dark ? 70 : 34));
                p->drawRoundedRect(knobRect.translated(0, 0.9), knobSize * 0.5, knobSize * 0.5);
                p->setBrush(QColor("#FFFFFF"));
            } else {
                p->setPen(t.dark ? Qt::NoPen : QPen(QColor(0, 0, 0, 22), 0.75));
                p->setBrush(t.dark ? QColor("#7E808A") : QColor(255, 255, 255, 210));
            }
            p->drawRoundedRect(knobRect, knobSize * 0.5, knobSize * 0.5);
            p->restore();
            return;
        }

        // Standard crisp checkbox (16x16, 4.5px radius)
        const QRectF box = insetRect(opt->rect, 0.5);
        p->save();
        p->setRenderHint(QPainter::Antialiasing, true);
        if (checked || mixed) {
            const QColor fill = !enabled ? t.disabledBg
                              : pressed  ? t.accentPressed
                              : hovered  ? t.accentHover
                                         : t.accent;
            p->setPen(enabled ? Qt::NoPen : QPen(t.disabledOutline, 1.0));
            p->setBrush(fill);
            p->drawRoundedRect(box, 4.5, 4.5);

            QPen markPen(enabled ? t.onAccent : t.disabledText, 1.8, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
            p->setPen(markPen);
            if (mixed) {
                p->drawLine(QPointF(box.left() + 4.0, box.center().y()), QPointF(box.right() - 4.0, box.center().y()));
            } else {
                QPainterPath tick;
                tick.moveTo(box.left() + 3.6, box.center().y() + 0.3);
                tick.lineTo(box.left() + 6.6, box.bottom() - 4.0);
                tick.lineTo(box.right() - 3.3, box.top() + 4.0);
                p->drawPath(tick);
            }
        } else {
            p->setPen(QPen(!enabled ? t.disabledOutline : (hovered ? t.accent : t.controlOutline), 1.1));
            p->setBrush(!enabled ? t.disabledBg : (pressed ? t.pressedBg : t.inputBg));
            p->drawRoundedRect(box, 4.5, 4.5);
        }
        p->restore();
        return;
    }

    case PE_IndicatorRadioButton: {
        const bool enabled = opt->state & State_Enabled;
        const bool checked = opt->state & State_On;
        const bool hovered = enabled && (opt->state & State_MouseOver);
        const QRectF circle = insetRect(opt->rect, 0.75);

        p->save();
        p->setRenderHint(QPainter::Antialiasing, true);
        if (checked) {
            p->setPen(Qt::NoPen);
            p->setBrush(!enabled ? t.disabledOutline : (hovered ? t.accentHover : t.accent));
            p->drawEllipse(circle);
            p->setBrush(enabled ? t.onAccent : t.disabledBg);
            p->drawEllipse(circle.center(), 3.0, 3.0);
        } else {
            p->setPen(QPen(!enabled ? t.disabledOutline : (hovered ? t.accent : t.controlOutline), 1.2));
            p->setBrush(!enabled ? t.disabledBg : t.inputBg);
            p->drawEllipse(circle);
        }
        p->restore();
        return;
    }

    case PE_PanelMenu: {
        const QRectF r = insetRect(opt->rect, 0.5);
        p->save();
        p->setRenderHint(QPainter::Antialiasing, true);
        p->setPen(QPen(t.popoverBorder, 1.0));
        p->setBrush(t.popoverBg);
        p->drawRoundedRect(r, metric::popoverRadius, metric::popoverRadius);
        p->restore();
        return;
    }

    case PE_FrameMenu:
        return;

    case PE_FrameTabWidget: {
        // Clean minimal pane without clunky Fusion sunken box.
        p->save();
        p->setPen(Qt::NoPen);
        p->setBrush(Qt::NoBrush);
        p->restore();
        return;
    }

    case PE_PanelItemViewItem: {
        if (const auto *vopt = qstyleoption_cast<const QStyleOptionViewItem *>(opt)) {
            const bool selected = vopt->state & State_Selected;
            const bool hovered = vopt->state & State_MouseOver;
            const bool active = vopt->state & State_Active;
            if (!selected && !hovered) return;
            p->save();
            p->setRenderHint(QPainter::Antialiasing, true);
            const QRectF r = QRectF(vopt->rect).adjusted(4.0, 1.5, -4.0, -1.5);
            p->setPen(Qt::NoPen);
            if (selected) {
                p->setBrush(active ? t.selectionBg : t.selectionInactiveBg);
            } else {
                p->setBrush(t.hoverBg);
            }
            p->drawRoundedRect(r, metric::radius, metric::radius);
            p->restore();
            return;
        }
        break;
    }

    case PE_Frame:
    case PE_FrameGroupBox: {
        if (w && w->property("psCard").toBool()) {
            const QRectF r = insetRect(opt->rect, 0.5);
            p->save();
            p->setRenderHint(QPainter::Antialiasing, true);
            p->setPen(QPen(t.cardHairline, 1.0));
            p->setBrush(t.cardBg);
            p->drawRoundedRect(r, metric::cardRadius, metric::cardRadius);
            p->restore();
            return;
        }
        if (el == PE_Frame && w && qobject_cast<const QAbstractScrollArea *>(w)) {
            const auto *frame = qobject_cast<const QFrame *>(w);
            if (frame && frame->frameShape() == QFrame::NoFrame) return;
            const QRectF r = insetRect(opt->rect, 0.5);
            p->save();
            p->setRenderHint(QPainter::Antialiasing, true);
            p->setPen(QPen(t.hairline, 1.0));
            p->setBrush(Qt::NoBrush);
            p->drawRoundedRect(r, metric::mediaRadius, metric::mediaRadius);
            p->restore();
            return;
        }
        break;
    }

    default:
        break;
    }

    QProxyStyle::drawPrimitive(el, opt, p, w);
}

void RefinedStyle::drawControl(ControlElement el, const QStyleOption *opt, QPainter *p, const QWidget *w) const {
    if (usesSystemPalette()) {
        QProxyStyle::drawControl(el, opt, p, w);
        return;
    }
    const auto &t = tokens();

    switch (el) {
    case CE_PushButtonBevel: {
        if (isSegmentButton(w)) {
            // Container SegmentedGroup draws the sliding pill background; only draw focus halo if keyboard focused.
            const bool enabled = opt->state & State_Enabled;
            const bool focused = enabled && (opt->state & State_HasFocus);
            if (focused) paintFocusHalo(p, QRectF(opt->rect).adjusted(1, 1, -1, -1), metric::radius - 1, true);
            return;
        }
        const auto *btn = qstyleoption_cast<const QStyleOptionButton *>(opt);
        if (!btn) break;

        const QString role = buttonRole(w);
        const bool enabled = btn->state & State_Enabled;
        const bool hovered = enabled && (btn->state & State_MouseOver);
        const bool pressed = enabled && (btn->state & State_Sunken);
        const bool checked = btn->state & State_On;
        const bool focused = enabled && (btn->state & State_HasFocus);
        const bool filterAct = isFilterActive(w);
        const bool compact = isCompactWidget(w);
        const bool dangerSolid = w && w->property("psDangerSolid").toBool();

        const QRectF r = insetRect(btn->rect, 0.5);
        const qreal rad = compact ? (r.height() * 0.5) : metric::radius;

        p->save();
        p->setRenderHint(QPainter::Antialiasing, true);

        if (role == u"primary"_s) {
            if (!enabled) {
                p->setPen(QPen(t.disabledOutline, 1.0));
                p->setBrush(t.disabledBg);
                p->drawRoundedRect(r, rad, rad);
            } else {
                QLinearGradient grad(r.topLeft(), r.bottomLeft());
                if (pressed) {
                    grad.setColorAt(0.0, t.accentPressed);
                    grad.setColorAt(1.0, t.accentPressed);
                } else if (hovered) {
                    grad.setColorAt(0.0, t.accent);
                    grad.setColorAt(1.0, t.accentHover);
                } else {
                    grad.setColorAt(0.0, t.accentTop);
                    grad.setColorAt(1.0, t.accent);
                }
                p->setPen(QPen(pressed ? t.accentPressed : (hovered ? t.accentHover : t.accent), 1.0));
                p->setBrush(grad);
                p->drawRoundedRect(r, rad, rad);

                // Subtle top inner highlight
                if (!pressed) {
                    QPainterPath clip;
                    clip.addRoundedRect(r.adjusted(0.5, 0.5, -0.5, -0.5), rad, rad);
                    p->setClipPath(clip);
                    p->setPen(QPen(QColor(255, 255, 255, t.dark ? 44 : 62), 1.0));
                    p->drawLine(QPointF(r.left() + 2, r.top() + 1.0), QPointF(r.right() - 2, r.top() + 1.0));
                    p->setClipping(false);
                }
            }
        } else if (role == u"danger"_s) {
            if (!enabled) {
                p->setPen(QPen(t.disabledOutline, 1.0));
                p->setBrush(t.disabledBg);
            } else if (dangerSolid) {
                const QColor bg = pressed ? t.dangerSolidPressed : (hovered ? t.dangerSolidHover : t.dangerSolid);
                p->setPen(QPen(bg, 1.0));
                p->setBrush(bg);
            } else {
                const QColor bg = pressed ? t.dangerSurface.darker(t.dark ? 115 : 105)
                                : hovered ? t.dangerSurface
                                          : t.controlBg;
                p->setPen(QPen(t.dangerInk, 1.0));
                p->setBrush(bg);
            }
            p->drawRoundedRect(r, rad, rad);
        } else if (role == u"quiet"_s) {
            if (!enabled) {
                p->setPen(Qt::NoPen);
                p->setBrush(Qt::NoBrush);
            } else if (filterAct || checked) {
                p->setPen(QPen(t.accent, 1.0));
                p->setBrush(t.selectionBg);
            } else if (pressed) {
                p->setPen(Qt::NoPen);
                p->setBrush(t.pressedBg);
            } else if (hovered) {
                p->setPen(Qt::NoPen);
                p->setBrush(t.hoverBg);
            } else {
                p->setPen(Qt::NoPen);
                p->setBrush(Qt::NoBrush);
            }
            p->drawRoundedRect(r, rad, rad);
        } else {
            // Secondary (and default QPushButton)
            if (!enabled) {
                p->setPen(QPen(t.disabledOutline, 1.0));
                p->setBrush(t.disabledBg);
                p->drawRoundedRect(r, rad, rad);
            } else if (checked || filterAct) {
                p->setPen(QPen(t.accent, 1.0));
                p->setBrush(pressed ? t.pressedBg : t.selectionBg);
                p->drawRoundedRect(r, rad, rad);
            } else {
                const QColor bg = pressed ? t.pressedBg : (hovered ? t.hoverBg : t.controlBg);
                const QColor border = hovered ? t.controlOutline : t.controlBorder;
                // Light-mode grounding edge under button
                if (!t.dark && !pressed) {
                    p->setPen(Qt::NoPen);
                    p->setBrush(t.bottomShadow);
                    p->drawRoundedRect(r.translated(0, 0.8), rad, rad);
                }
                p->setPen(QPen(border, 1.0));
                p->setBrush(bg);
                p->drawRoundedRect(r, rad, rad);

                // Dark-mode subtle top glass highlight
                if (t.dark && !pressed) {
                    QPainterPath clip;
                    clip.addRoundedRect(r.adjusted(0.5, 0.5, -0.5, -0.5), rad, rad);
                    p->setClipPath(clip);
                    p->setPen(QPen(t.topHighlight, 1.0));
                    p->drawLine(QPointF(r.left() + 2, r.top() + 1.0), QPointF(r.right() - 2, r.top() + 1.0));
                    p->setClipping(false);
                }
            }
        }
        p->restore();

        if (focused) {
            paintFocusHalo(p, QRectF(btn->rect), rad);
        }
        return;
    }

    case CE_PushButtonLabel: {
        const auto *btn = qstyleoption_cast<const QStyleOptionButton *>(opt);
        if (!btn) break;

        const QString role = buttonRole(w);
        const bool enabled = btn->state & State_Enabled;
        const bool checked = btn->state & State_On;
        const bool filterAct = isFilterActive(w);
        const bool dangerSolid = w && w->property("psDangerSolid").toBool();
        const bool segItem = isSegmentButton(w);
        const QString badgeText = w ? w->property("psBadge").toString() : QString();

        QColor fg = t.textPrimary;
        if (!enabled) {
            fg = t.disabledText;
        } else if (role == u"primary"_s || (role == u"danger"_s && dangerSolid)) {
            fg = t.onAccent;
        } else if (role == u"danger"_s) {
            fg = t.dangerInk;
        } else if (segItem) {
            fg = checked ? t.textPrimary : t.textSecondary;
        } else if (checked || filterAct) {
            fg = t.selectionText;
        }

        p->save();
        p->setRenderHint(QPainter::Antialiasing, true);
        QFont f = btn->fontMetrics.horizontalAdvance(u"a"_s) >= 0 ? p->font() : QFont();
        if (role == u"primary"_s || role == u"danger"_s || (segItem && checked)) {
            f.setWeight(QFont::DemiBold);
            p->setFont(f);
        }

        const QFontMetrics fm(p->font());
        const bool hasIcon = !btn->icon.isNull();
        const bool hasText = !btn->text.isEmpty();
        const bool hideMenuArrow = w && w->property("psHideMenuArrow").toBool();
        const bool hasMenu = (btn->features & QStyleOptionButton::HasMenu) && !hideMenuArrow;
        const bool hasBadge = !badgeText.isEmpty();

        const int iconW = hasIcon ? btn->iconSize.width() : 0;
        const int iconH = hasIcon ? btn->iconSize.height() : 0;
        const int textW = hasText ? fm.horizontalAdvance(btn->text) : 0;
        const int gap = (hasIcon && hasText) ? 6 : 0;
        const int menuW = hasMenu ? 14 : 0;
        int badgeW = 0;
        if (hasBadge) {
            QFont bf = p->font();
            bf.setPixelSize(11);
            bf.setWeight(QFont::DemiBold);
            badgeW = QFontMetrics(bf).horizontalAdvance(badgeText) + 12;
        }
        const int badgeGap = (hasBadge && (hasText || hasIcon)) ? 6 : 0;
        const int totalW = iconW + gap + textW + badgeGap + badgeW + menuW;

        QRect contentRect = btn->rect.adjusted(6, 0, -6, 0);
        int x = contentRect.left() + qMax(0, (contentRect.width() - totalW) / 2);
        const int cy = contentRect.center().y();

        if (hasIcon) {
            const QIcon::Mode imode = !enabled ? QIcon::Disabled : QIcon::Normal;
            const QRect iconRect(x, cy - iconH / 2 + 1, iconW, iconH);
            btn->icon.paint(p, iconRect, Qt::AlignCenter, imode);
            x += iconW + gap;
        }

        if (hasText) {
            p->setPen(fg);
            const int availW = qMax(0, contentRect.right() - x - badgeGap - badgeW - menuW + 1);
            const QString drawn = fm.elidedText(btn->text, Qt::ElideRight, availW);
            p->drawText(QRect(x, contentRect.top(), availW, contentRect.height()),
                        Qt::AlignVCenter | Qt::AlignLeft | Qt::TextShowMnemonic, drawn);
            x += qMin(textW, availW);
        }

        if (hasBadge) {
            x += badgeGap;
            QFont bf = p->font();
            bf.setPixelSize(11);
            bf.setWeight(QFont::DemiBold);
            bf.setFeature(QFont::Tag("tnum"), 1);
            const QRectF bRect(x, cy - 8.5, badgeW, 18.0);
            p->setPen(Qt::NoPen);
            p->setBrush(role == u"primary"_s ? QColor(255, 255, 255, 56) : t.activeSurface);
            p->drawRoundedRect(bRect, 9.0, 9.0);
            p->setFont(bf);
            p->setPen(role == u"primary"_s ? t.onAccent : t.activeInk);
            p->drawText(bRect, Qt::AlignCenter, badgeText);
            x += badgeW;
        }

        if (hasMenu) {
            const QRectF arrowRect(x + 3.0, cy - 5.5, 11.0, 11.0);
            paintGlyph(*p, arrowRect, Glyph::ChevronDown, fg);
        }
        p->restore();
        return;
    }

    case CE_CheckBox: {
        const auto *cb = qstyleoption_cast<const QStyleOptionButton *>(opt);
        if (!cb) break;
        const bool enabled = cb->state & State_Enabled;
        const bool focused = enabled && (cb->state & State_HasFocus);

        QStyleOptionButton indOpt = *cb;
        indOpt.rect = subElementRect(SE_CheckBoxIndicator, cb, w);
        drawPrimitive(PE_IndicatorCheckBox, &indOpt, p, w);

        if (!cb->text.isEmpty()) {
            const QRect textRect = subElementRect(SE_CheckBoxContents, cb, w);
            p->save();
            p->setPen(enabled ? t.textPrimary : t.disabledText);
            p->drawText(textRect, Qt::AlignVCenter | Qt::AlignLeft | Qt::TextShowMnemonic, cb->text);
            p->restore();
        }
        if (focused) {
            const qreal rad = isToggleCheckbox(w) ? (indOpt.rect.height() * 0.5) : 4.5;
            paintFocusHalo(p, QRectF(indOpt.rect).adjusted(-1.5, -1.5, 1.5, 1.5), rad);
        }
        return;
    }

    case CE_ShapedFrame: {
        if (const auto *fr = qstyleoption_cast<const QStyleOptionFrame *>(opt)) {
            if (fr->frameShape == QFrame::HLine || fr->frameShape == QFrame::VLine) {
                const qreal dpr = painterDpr(p);
                p->save();
                p->setRenderHint(QPainter::Antialiasing, false);
                p->setPen(QPen(t.hairline, 1.0));
                if (fr->frameShape == QFrame::HLine) {
                    const qreal y = pixelAlign(fr->rect.center().y(), dpr);
                    p->drawLine(QPointF(fr->rect.left(), y), QPointF(fr->rect.right() + 1, y));
                } else {
                    const qreal x = pixelAlign(fr->rect.center().x(), dpr);
                    p->drawLine(QPointF(x, fr->rect.top()), QPointF(x, fr->rect.bottom() + 1));
                }
                p->restore();
                return;
            }
        }
        break;
    }

    case CE_ComboBoxLabel: {
        const auto *cb = qstyleoption_cast<const QStyleOptionComboBox *>(opt);
        if (!cb || cb->editable) break;
        const bool enabled = cb->state & State_Enabled;
        const bool activeFilter = isFilterActive(w);
        QRect editRect = subControlRect(CC_ComboBox, cb, SC_ComboBoxEditField, w);
        p->save();
        if (!cb->currentIcon.isNull()) {
            const int iconW = cb->iconSize.width() > 0 ? cb->iconSize.width() : metric::icon;
            const int iconH = cb->iconSize.height() > 0 ? cb->iconSize.height() : metric::icon;
            const QRect iconRect(editRect.left(), editRect.center().y() - iconH / 2 + 1, iconW, iconH);
            cb->currentIcon.paint(p, iconRect, Qt::AlignCenter, enabled ? QIcon::Normal : QIcon::Disabled);
            editRect.setLeft(iconRect.right() + 7);
        }
        if (!cb->currentText.isEmpty()) {
            p->setPen(!enabled ? t.disabledText : (activeFilter ? t.selectionText : t.textPrimary));
            const QFontMetrics fm(p->font(), p->device());
            const QString drawn = fm.elidedText(cb->currentText, Qt::ElideRight, qMax(0, editRect.width() - 1));
            p->drawText(editRect, Qt::AlignVCenter | Qt::AlignLeft | Qt::TextSingleLine, drawn);
        }
        p->restore();
        return;
    }

    case CE_ProgressBar: {
        drawControl(CE_ProgressBarGroove, opt, p, w);
        drawControl(CE_ProgressBarContents, opt, p, w);
        return;
    }

    case CE_ProgressBarGroove: {
        const auto *pb = qstyleoption_cast<const QStyleOptionProgressBar *>(opt);
        if (!pb) break;
        const QRectF r = QRectF(pb->rect);
        const qreal barH = qMin(r.height(), qreal(metric::progressHeight));
        const QRectF track(r.left(), r.center().y() - barH * 0.5, r.width(), barH);
        const qreal rad = barH * 0.5;

        p->save();
        p->setRenderHint(QPainter::Antialiasing, true);
        p->setPen(Qt::NoPen);
        p->setBrush(t.dark ? QColor("#323238") : QColor("#E2E5EC"));
        p->drawRoundedRect(track, rad, rad);
        p->restore();
        return;
    }

    case CE_ProgressBarContents: {
        const auto *pb = qstyleoption_cast<const QStyleOptionProgressBar *>(opt);
        if (!pb) break;

        const bool busy = (pb->minimum == 0 && pb->maximum == 0);
        const QRectF r = QRectF(pb->rect);
        const qreal barH = qMin(r.height(), qreal(metric::progressHeight));
        const QRectF track(r.left(), r.center().y() - barH * 0.5, r.width(), barH);
        const qreal rad = barH * 0.5;

        p->save();
        p->setRenderHint(QPainter::Antialiasing, true);
        p->setPen(Qt::NoPen);

        QPainterPath clip;
        clip.addRoundedRect(track, rad, rad);
        p->setClipPath(clip, Qt::IntersectClip);

        if (busy) {
            ensureBusyTicker(w);
            const qreal segW = qMax(track.width() * 0.34, 28.0);
            const qreal travel = track.width() + segW;
            const qreal x = track.left() - segW + (isReducedMotion() ? 0.5 : busyPhase_) * travel;
            const QRectF seg(x, track.top(), segW, track.height());
            QLinearGradient g(seg.left(), 0, seg.right(), 0);
            QColor edge = t.accent;
            edge.setAlpha(0);
            g.setColorAt(0.0, edge);
            g.setColorAt(0.35, t.accentTop);
            g.setColorAt(0.65, t.accent);
            g.setColorAt(1.0, edge);
            p->setBrush(g);
            p->drawRoundedRect(seg, rad, rad);
        } else if (pb->maximum > pb->minimum && pb->progress > pb->minimum) {
            const qreal frac = qBound(0.0, qreal(pb->progress - pb->minimum) / qreal(pb->maximum - pb->minimum), 1.0);
            const qreal fillW = qMax(barH, track.width() * frac);
            QLinearGradient g(track.left(), track.top(), track.left(), track.bottom());
            g.setColorAt(0.0, t.accentTop);
            g.setColorAt(1.0, t.accent);
            p->setBrush(g);
            p->drawRoundedRect(QRectF(track.left(), track.top(), fillW, track.height()), rad, rad);
        }
        p->restore();
        return;
    }

    case CE_TabBarTabShape: {
        const auto *tab = qstyleoption_cast<const QStyleOptionTab *>(opt);
        if (!tab) break;
        const auto *bar = qobject_cast<const QTabBar *>(w);

        if (isSegmentedTabBar(w) && bar && bar->count() > 0) {
            const int idx = bar->tabAt(tab->rect.center());
            const int cur = bar->currentIndex();
            QRect totalRect = bar->tabRect(0);
            for (int i = 1; i < bar->count(); ++i) totalRect = totalRect.united(bar->tabRect(i));
            const QRectF trackRect = QRectF(totalRect).adjusted(0.5, 0.5, -0.5, -0.5);

            // Clip recessed track painting strictly to this tab's own rect so painting the
            // selected tab last (e.g. idx == 0) NEVER erases previously drawn neighbor labels.
            p->save();
            p->setClipRect(tab->rect, Qt::IntersectClip);
            p->setRenderHint(QPainter::Antialiasing, true);
            p->setPen(QPen(t.dark ? QColor(255, 255, 255, 16) : QColor(0, 0, 0, 14), 1.0));
            p->setBrush(t.segmentedTrack);
            p->drawRoundedRect(trackRect, 7.0, 7.0);

            // Subtle 1px half-height divider on right edge between unselected adjacent tabs
            if (idx >= 0 && idx < bar->count() - 1 && idx != cur && idx + 1 != cur) {
                const qreal dx = pixelAlign(tab->rect.right() + 0.5, painterDpr(p));
                const qreal cy = trackRect.center().y();
                p->setRenderHint(QPainter::Antialiasing, false);
                p->setPen(QPen(t.hairline, 1.0));
                p->drawLine(QPointF(dx, cy - 6.0), QPointF(dx, cy + 6.0));
                p->setRenderHint(QPainter::Antialiasing, true);
            }

            // Elevated active pill strictly inside the selected tab's own rect
            if (tab->state & State_Selected) {
                const QRectF pill = QRectF(tab->rect).adjusted(2.0, 2.0, -2.0, -2.0);
                if (!t.dark) {
                    p->setPen(Qt::NoPen);
                    p->setBrush(QColor(0, 0, 0, 22));
                    p->drawRoundedRect(pill.translated(0, 0.8), 5.0, 5.0);
                }
                p->setPen(QPen(t.dark ? QColor(255, 255, 255, 24) : QColor(0, 0, 0, 16), 1.0));
                p->setBrush(t.segmentedActive);
                p->drawRoundedRect(pill, 5.0, 5.0);
                if (t.dark) {
                    p->setPen(QPen(t.topHighlight, 1.0));
                    p->drawLine(QPointF(pill.left() + 4, pill.top() + 0.8), QPointF(pill.right() - 4, pill.top() + 0.8));
                }
            }
            p->restore();

            if ((tab->state & State_Selected) && (tab->state & State_HasFocus)) {
                paintFocusHalo(p, QRectF(tab->rect).adjusted(1, 1, -1, -1), 5.0, true);
            }
            return;
        }

        // Standard non-segmented tab: clean pill style
        const bool selected = tab->state & State_Selected;
        const bool hovered = tab->state & State_MouseOver;
        p->save();
        p->setRenderHint(QPainter::Antialiasing, true);
        const QRectF r = QRectF(tab->rect).adjusted(2.0, 2.0, -2.0, -2.0);
        if (selected) {
            p->setPen(QPen(t.hairline, 1.0));
            p->setBrush(t.cardBg);
            p->drawRoundedRect(r, metric::radius, metric::radius);
        } else if (hovered) {
            p->setPen(Qt::NoPen);
            p->setBrush(t.hoverBg);
            p->drawRoundedRect(r, metric::radius, metric::radius);
        }
        p->restore();
        return;
    }

    case CE_TabBarTabLabel: {
        const auto *tab = qstyleoption_cast<const QStyleOptionTab *>(opt);
        if (!tab) break;
        const bool selected = tab->state & State_Selected;
        const bool enabled = tab->state & State_Enabled;
        p->save();
        QFont f = p->font();
        f.setWeight(selected ? QFont::DemiBold : QFont::Normal);
        p->setFont(f);
        p->setPen(!enabled ? t.disabledText : (selected ? t.textPrimary : t.textSecondary));

        QRect r = tab->rect.adjusted(6, 0, -6, 0);
        if (!tab->icon.isNull()) {
            const int iw = tab->iconSize.width();
            const int ih = tab->iconSize.height();
            const int tw = p->fontMetrics().horizontalAdvance(tab->text);
            const int total = iw + (tw > 0 ? 5 + tw : 0);
            int x = r.left() + qMax(0, (r.width() - total) / 2);
            tab->icon.paint(p, QRect(x, r.center().y() - ih / 2 + 1, iw, ih),
                            Qt::AlignCenter, enabled ? QIcon::Normal : QIcon::Disabled);
            if (tw > 0) {
                p->drawText(QRect(x + iw + 5, r.top(), r.right() - (x + iw + 5) + 1, r.height()),
                            Qt::AlignVCenter | Qt::AlignLeft, tab->text);
            }
        } else {
            p->drawText(r, Qt::AlignCenter, tab->text);
        }
        p->restore();
        return;
    }

    case CE_MenuItem: {
        const auto *mi = qstyleoption_cast<const QStyleOptionMenuItem *>(opt);
        if (!mi) break;
        p->save();
        p->setRenderHint(QPainter::Antialiasing, true);

        if (mi->menuItemType == QStyleOptionMenuItem::Separator) {
            const qreal y = pixelAlign(mi->rect.center().y(), painterDpr(p));
            p->setPen(QPen(t.hairline, 1.0));
            p->drawLine(QPointF(mi->rect.left() + 10.0, y), QPointF(mi->rect.right() - 10.0, y));
            p->restore();
            return;
        }

        const bool enabled = mi->state & State_Enabled;
        const bool selected = enabled && (mi->state & State_Selected);
        const QRectF itemRect = QRectF(mi->rect).adjusted(5.0, 1.0, -5.0, -1.0);
        if (selected) {
            p->setPen(Qt::NoPen);
            p->setBrush(t.accent);
            p->drawRoundedRect(itemRect, metric::radius, metric::radius);
        }

        const QColor fg = !enabled ? t.disabledText : (selected ? t.onAccent : t.textPrimary);
        const QColor scColor = !enabled ? t.disabledText : (selected ? QColor(255, 255, 255, 200) : t.textTertiary);

        int x = int(itemRect.left()) + 8;
        const int iconCol = 20;
        if (mi->checkType != QStyleOptionMenuItem::NotCheckable && mi->checked) {
            paintGlyph(*p, QRectF(x + 1, itemRect.center().y() - 7.0, 14.0, 14.0), Glyph::Check, fg);
        } else if (!mi->icon.isNull()) {
            const QRect ir(x, int(itemRect.center().y()) - 8, 16, 16);
            mi->icon.paint(p, ir, Qt::AlignCenter,
                           !enabled ? QIcon::Disabled : (selected ? QIcon::Selected : QIcon::Normal));
        }
        x += iconCol + 4;

        QString text = mi->text;
        QString shortcut;
        const int tabPos = text.indexOf(u'\t');
        if (tabPos >= 0) {
            shortcut = text.mid(tabPos + 1);
            text = text.left(tabPos);
        }

        const int rightPad = (mi->menuItemType == QStyleOptionMenuItem::SubMenu) ? 20 : 10;
        const int scW = shortcut.isEmpty() ? 0 : (mi->fontMetrics.horizontalAdvance(shortcut) + 12);
        p->setPen(fg);
        p->drawText(QRect(x, int(itemRect.top()), int(itemRect.right()) - x - scW - rightPad, int(itemRect.height())),
                    Qt::AlignVCenter | Qt::AlignLeft | Qt::TextShowMnemonic, text);

        if (!shortcut.isEmpty()) {
            p->setPen(scColor);
            p->drawText(QRect(int(itemRect.right()) - scW - rightPad + 4, int(itemRect.top()), scW, int(itemRect.height())),
                        Qt::AlignVCenter | Qt::AlignRight, shortcut);
        }

        if (mi->menuItemType == QStyleOptionMenuItem::SubMenu) {
            paintGlyph(*p, QRectF(itemRect.right() - 16.0, itemRect.center().y() - 6.0, 12.0, 12.0), Glyph::ChevronRight, fg);
        }
        p->restore();
        return;
    }

    case CE_Splitter: {
        const bool hovered = opt->state & (State_MouseOver | State_Sunken);
        const bool horiz = opt->state & State_Horizontal;
        const qreal dpr = painterDpr(p);
        p->save();
        p->setPen(Qt::NoPen);
        if (hovered) {
            p->setBrush(t.accent);
            if (horiz) {
                const qreal x = opt->rect.center().x() - 1.0;
                p->drawRect(QRectF(x, opt->rect.top(), 2.0, opt->rect.height()));
            } else {
                const qreal y = opt->rect.center().y() - 1.0;
                p->drawRect(QRectF(opt->rect.left(), y, opt->rect.width(), 2.0));
            }
        } else {
            p->setPen(QPen(t.hairline, 1.0));
            if (horiz) {
                const qreal x = pixelAlign(opt->rect.center().x(), dpr);
                p->drawLine(QPointF(x, opt->rect.top()), QPointF(x, opt->rect.bottom() + 1));
            } else {
                const qreal y = pixelAlign(opt->rect.center().y(), dpr);
                p->drawLine(QPointF(opt->rect.left(), y), QPointF(opt->rect.right() + 1, y));
            }
        }
        p->restore();
        return;
    }

    case CE_HeaderSection: {
        const auto *hdr = qstyleoption_cast<const QStyleOptionHeader *>(opt);
        if (!hdr) break;
        const qreal dpr = painterDpr(p);
        p->save();
        p->fillRect(hdr->rect, t.windowBg);
        // 1px bottom hairline
        p->setPen(QPen(t.hairline, 1.0));
        const qreal by = pixelAlign(hdr->rect.bottom(), dpr);
        p->drawLine(QPointF(hdr->rect.left(), by), QPointF(hdr->rect.right() + 1, by));
        // Subtle half-height right divider
        if (hdr->position != QStyleOptionHeader::End && hdr->position != QStyleOptionHeader::OnlyOneSection) {
            const qreal rx = pixelAlign(hdr->rect.right(), dpr);
            const qreal cy = hdr->rect.center().y();
            p->setPen(QPen(t.cardHairline, 1.0));
            p->drawLine(QPointF(rx, cy - 6.0), QPointF(rx, cy + 6.0));
        }
        p->restore();
        return;
    }

    case CE_HeaderLabel: {
        const auto *hdr = qstyleoption_cast<const QStyleOptionHeader *>(opt);
        if (!hdr) break;
        p->save();
        QFont f = p->font();
        f.setPixelSize(11);
        f.setWeight(QFont::DemiBold);
        p->setFont(f);
        p->setPen(t.textSecondary);
        p->drawText(hdr->rect.adjusted(8, 0, -8, 0), int(hdr->textAlignment) | Qt::AlignVCenter, hdr->text);
        p->restore();
        return;
    }

    default:
        break;
    }

    QProxyStyle::drawControl(el, opt, p, w);
}

void RefinedStyle::drawComplexControl(ComplexControl cc, const QStyleOptionComplex *opt, QPainter *p, const QWidget *w) const {
    if (usesSystemPalette()) {
        QProxyStyle::drawComplexControl(cc, opt, p, w);
        return;
    }
    const auto &t = tokens();

    switch (cc) {
    case CC_ComboBox: {
        const auto *cb = qstyleoption_cast<const QStyleOptionComboBox *>(opt);
        if (!cb) break;
        const bool enabled = cb->state & State_Enabled;
        const bool hovered = enabled && (cb->state & State_MouseOver);
        const bool pressed = enabled && (cb->state & State_On || cb->state & State_Sunken);
        const bool focused = enabled && (cb->state & State_HasFocus || (w && w->hasFocus()));
        const bool compact = isCompactWidget(w);
        const bool activeFilter = isFilterActive(w);

        const QRectF r = insetRect(cb->rect, 0.5);
        const qreal rad = compact ? (r.height() * 0.5) : metric::radius;

        p->save();
        p->setRenderHint(QPainter::Antialiasing, true);
        if (!t.dark && enabled && !pressed && !activeFilter) {
            p->setPen(Qt::NoPen);
            p->setBrush(t.bottomShadow);
            p->drawRoundedRect(r.translated(0, 0.7), rad, rad);
        }

        const QColor bg = !enabled     ? t.disabledBg
                        : activeFilter ? t.selectionBg
                        : pressed      ? t.pressedBg
                        : hovered      ? t.hoverBg
                                       : t.controlBg;
        const QColor border = !enabled     ? t.disabledOutline
                            : focused      ? t.focusRing
                            : activeFilter ? t.accent
                            : hovered      ? t.controlOutline
                                           : (w && w->property("psField").toBool() ? t.controlOutline : t.controlBorder);

        p->setPen(QPen(border, 1.0));
        p->setBrush(bg);
        p->drawRoundedRect(r, rad, rad);

        if (t.dark && enabled && !pressed && !activeFilter) {
            QPainterPath clip;
            clip.addRoundedRect(r.adjusted(0.5, 0.5, -0.5, -0.5), rad, rad);
            p->setClipPath(clip);
            p->setPen(QPen(t.topHighlight, 1.0));
            p->drawLine(QPointF(r.left() + 2, r.top() + 1.0), QPointF(r.right() - 2, r.top() + 1.0));
            p->setClipping(false);
        }

        // Single Windows downward chevron (Doc 02 §2.1 #6)
        const QRect arrowR = subControlRect(CC_ComboBox, cb, SC_ComboBoxArrow, w);
        const QRectF chev(arrowR.center().x() - 6.0, arrowR.center().y() - 6.0, 12.0, 12.0);
        paintGlyph(*p, chev, Glyph::ChevronDown,
                   !enabled ? t.disabledText : (activeFilter ? t.accent : t.textSecondary));
        p->restore();

        if (focused) paintFocusHalo(p, QRectF(cb->rect), rad);
        return;
    }

    case CC_SpinBox: {
        const auto *sb = qstyleoption_cast<const QStyleOptionSpinBox *>(opt);
        if (!sb) break;
        const bool enabled = sb->state & State_Enabled;
        const bool hovered = enabled && (sb->state & State_MouseOver);
        const bool focused = enabled && (sb->state & State_HasFocus || (w && w->hasFocus()));

        const QRectF r = insetRect(sb->rect, 0.5);
        p->save();
        p->setRenderHint(QPainter::Antialiasing, true);

        const QColor border = !enabled ? t.disabledOutline
                            : focused  ? t.focusRing
                            : hovered  ? t.controlOutline
                                       : (w && w->property("psField").toBool() ? t.controlOutline : t.controlBorder);
        p->setPen(QPen(border, 1.0));
        p->setBrush(enabled ? t.inputBg : t.disabledBg);
        p->drawRoundedRect(r, metric::radius, metric::radius);

        // Integrated right stepper buttons
        const QRect upR = subControlRect(CC_SpinBox, sb, SC_SpinBoxUp, w);
        const QRect dnR = subControlRect(CC_SpinBox, sb, SC_SpinBoxDown, w);

        QPainterPath clip;
        clip.addRoundedRect(r.adjusted(0.5, 0.5, -0.5, -0.5), metric::radius, metric::radius);
        p->setClipPath(clip);

        const bool upEnabled = enabled && (sb->stepEnabled & QAbstractSpinBox::StepUpEnabled);
        const bool dnEnabled = enabled && (sb->stepEnabled & QAbstractSpinBox::StepDownEnabled);
        const bool upHot = upEnabled && (sb->activeSubControls & SC_SpinBoxUp);
        const bool dnHot = dnEnabled && (sb->activeSubControls & SC_SpinBoxDown);

        if (upHot && (hovered || (sb->state & State_Sunken))) {
            p->fillRect(upR, (sb->state & State_Sunken) ? t.pressedBg : t.hoverBg);
        }
        if (dnHot && (hovered || (sb->state & State_Sunken))) {
            p->fillRect(dnR, (sb->state & State_Sunken) ? t.pressedBg : t.hoverBg);
        }

        const qreal dpr = painterDpr(p);
        const qreal divX = pixelAlign(upR.left(), dpr);
        const qreal midY = pixelAlign(dnR.top(), dpr);
        p->setPen(QPen(t.hairline, 1.0));
        p->drawLine(QPointF(divX, r.top() + 1), QPointF(divX, r.bottom() - 1));
        p->drawLine(QPointF(divX, midY), QPointF(r.right() - 1, midY));

        paintGlyph(*p, QRectF(upR.center().x() - 4.5, upR.center().y() - 4.5, 9.0, 9.0),
                   Glyph::ChevronUp, upEnabled ? t.textSecondary : t.disabledText);
        paintGlyph(*p, QRectF(dnR.center().x() - 4.5, dnR.center().y() - 4.5, 9.0, 9.0),
                   Glyph::ChevronDown, dnEnabled ? t.textSecondary : t.disabledText);
        p->restore();

        if (focused) paintFocusHalo(p, QRectF(sb->rect), metric::radius);
        return;
    }

    case CC_ScrollBar: {
        const auto *sb = qstyleoption_cast<const QStyleOptionSlider *>(opt);
        if (!sb) break;
        const QRect slider = subControlRect(CC_ScrollBar, sb, SC_ScrollBarSlider, w);
        if (!slider.isValid() || sb->maximum <= sb->minimum) return;

        const bool horiz = sb->orientation == Qt::Horizontal;
        const bool hot = (sb->state & State_MouseOver) || (sb->state & State_Sunken);
        const qreal thick = animatedValue(w, "sbThick", hot ? 8.0 : 6.0, 120);

        QRectF pill;
        if (horiz) {
            pill = QRectF(slider.left() + 2.0, slider.center().y() - thick * 0.5,
                          qMax(12.0, slider.width() - 4.0), thick);
        } else {
            pill = QRectF(slider.center().x() - thick * 0.5, slider.top() + 2.0,
                          thick, qMax(12.0, slider.height() - 4.0));
        }

        QColor fill = t.dark ? QColor(255, 255, 255, hot ? 120 : 68)
                             : QColor(0, 0, 0, hot ? 115 : 64);
        p->save();
        p->setRenderHint(QPainter::Antialiasing, true);
        p->setPen(Qt::NoPen);
        p->setBrush(fill);
        p->drawRoundedRect(pill, thick * 0.5, thick * 0.5);
        p->restore();
        return;
    }

    case CC_Slider: {
        const auto *sl = qstyleoption_cast<const QStyleOptionSlider *>(opt);
        if (!sl) break;
        const bool enabled = sl->state & State_Enabled;
        const bool focused = enabled && (sl->state & State_HasFocus);
        const bool horiz = sl->orientation == Qt::Horizontal;
        const QRect groove = subControlRect(CC_Slider, sl, SC_SliderGroove, w);
        const QRect handle = subControlRect(CC_Slider, sl, SC_SliderHandle, w);

        p->save();
        p->setRenderHint(QPainter::Antialiasing, true);
        const qreal trackT = 4.0;
        QRectF track;
        if (horiz) {
            track = QRectF(groove.left() + 6.0, groove.center().y() - trackT * 0.5,
                           qMax(4.0, groove.width() - 12.0), trackT);
        } else {
            track = QRectF(groove.center().x() - trackT * 0.5, groove.top() + 6.0,
                           trackT, qMax(4.0, groove.height() - 12.0));
        }

        p->setPen(Qt::NoPen);
        p->setBrush(t.dark ? QColor("#3A3A40") : QColor("#D8DCE4"));
        p->drawRoundedRect(track, trackT * 0.5, trackT * 0.5);

        if (enabled && sl->maximum > sl->minimum) {
            QRectF fill = track;
            if (horiz) fill.setRight(qBound(track.left(), qreal(handle.center().x()), track.right()));
            else fill.setTop(qBound(track.top(), qreal(handle.center().y()), track.bottom()));
            p->setBrush(t.accent);
            p->drawRoundedRect(fill, trackT * 0.5, trackT * 0.5);
        }

        const QRectF knob(handle.center().x() - 7.5, handle.center().y() - 7.5, 15.0, 15.0);
        if (enabled) {
            p->setBrush(QColor(0, 0, 0, t.dark ? 75 : 32));
            p->drawEllipse(knob.translated(0, 1.0));
        }
        p->setPen(QPen(enabled ? (focused ? t.focusRing : t.controlBorder) : t.disabledOutline, 1.0));
        p->setBrush(enabled ? QColor("#FFFFFF") : t.disabledBg);
        p->drawEllipse(knob);
        p->restore();

        if (focused) paintFocusHalo(p, knob.adjusted(-1.5, -1.5, 1.5, 1.5), 9.0);
        return;
    }

    case CC_ToolButton: {
        const auto *tb = qstyleoption_cast<const QStyleOptionToolButton *>(opt);
        if (!tb) break;
        const bool enabled = tb->state & State_Enabled;
        const bool hovered = enabled && (tb->state & State_MouseOver);
        const bool pressed = enabled && (tb->state & State_Sunken);
        const bool checked = tb->state & State_On;
        const bool disclosure = w && w->property("psDisclosure").toBool();

        p->save();
        p->setRenderHint(QPainter::Antialiasing, true);
        const QRectF r = insetRect(tb->rect, 0.5);
        if (checked && !disclosure) {
            p->setPen(QPen(t.accent, 1.0));
            p->setBrush(t.selectionBg);
            p->drawRoundedRect(r, metric::radius, metric::radius);
        } else if (pressed) {
            p->setPen(Qt::NoPen);
            p->setBrush(t.pressedBg);
            p->drawRoundedRect(r, metric::radius, metric::radius);
        } else if (hovered) {
            p->setPen(Qt::NoPen);
            p->setBrush(t.hoverBg);
            p->drawRoundedRect(r, metric::radius, metric::radius);
        }
        p->restore();
        drawControl(CE_ToolButtonLabel, tb, p, w);
        return;
    }

    case CC_GroupBox: {
        const auto *gb = qstyleoption_cast<const QStyleOptionGroupBox *>(opt);
        if (!gb) break;
        p->save();
        p->setRenderHint(QPainter::Antialiasing, true);
        const QRect textR = subControlRect(CC_GroupBox, gb, SC_GroupBoxLabel, w);
        const int topOffset = gb->text.isEmpty() ? 0 : (textR.bottom() + 4);
        const QRectF cardR(gb->rect.left() + 0.5, gb->rect.top() + topOffset + 0.5,
                           gb->rect.width() - 1.0, qMax(8.0, gb->rect.height() - topOffset - 1.0));
        p->setPen(QPen(t.cardHairline, 1.0));
        p->setBrush(t.cardBg);
        p->drawRoundedRect(cardR, metric::cardRadius, metric::cardRadius);

        if (!gb->text.isEmpty()) {
            QFont f = p->font();
            f.setPixelSize(12);
            f.setWeight(QFont::DemiBold);
            p->setFont(f);
            p->setPen(t.textSecondary);
            p->drawText(QRect(gb->rect.left() + 4, gb->rect.top(), gb->rect.width() - 8, topOffset),
                        Qt::AlignLeft | Qt::AlignVCenter, gb->text);
        }
        p->restore();
        return;
    }

    default:
        break;
    }

    QProxyStyle::drawComplexControl(cc, opt, p, w);
}

} // namespace phoneshrink::appearance

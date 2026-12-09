#pragma once

#include "ui/appearance/icons.h"
#include "ui/appearance/theme.h"

#include <QDialog>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QMessageBox>
#include <QPointer>
#include <QPushButton>
#include <QVBoxLayout>
#include <functional>
#include <memory>
#include <utility>

namespace phoneshrink {

inline QLabel *makeLabel(const QString &text = {}, const char *id = nullptr) {
    auto *w = new QLabel(text);
    w->setTextFormat(Qt::PlainText);
    if (id) w->setObjectName(id);
    return w;
}

inline QLabel *makeWrapLabel(const QString &text = {}, const char *id = nullptr,
                             appearance::Type type = appearance::Type::Body) {
    auto *w = makeLabel(text, id);
    w->setWordWrap(true);
    w->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    if (type != appearance::Type::Body) appearance::setType(*w, type);
    return w;
}

inline QPushButton *makeButton(const QString &text, const char *id,
                               appearance::Button role = appearance::Button::Secondary,
                               QWidget *parent = nullptr) {
    auto *w = new QPushButton(text, parent);
    w->setObjectName(id);
    w->setAutoDefault(false);
    appearance::setButton(*w, role);
    return w;
}

inline QVBoxLayout *makeBlock(QWidget *w, int gap = 10, int pad = 14) {
    auto *l = new QVBoxLayout(w);
    l->setSpacing(gap);
    l->setContentsMargins(pad, pad, pad, pad);
    return l;
}

// 1px horizontal hairline divider for dialog sections & footers.
inline QFrame *makeHairline(QWidget *parent = nullptr) {
    auto *line = new QFrame(parent);
    line->setFrameShape(QFrame::HLine);
    line->setFrameShadow(QFrame::Plain);
    line->setFixedHeight(1);
    return line;
}

// Native Windows dialog footer button row: [leftAuxiliary] <stretch> [primary] [secondary/cancel]
// Follows QDialogButtonBox::WinLayout per Doc 02 §2.2.
inline QHBoxLayout *makeDialogButtonRow(QPushButton *primary, QPushButton *secondary,
                                        QWidget *leftAuxiliary = nullptr) {
    auto *row = new QHBoxLayout;
    row->setContentsMargins(0, 0, 0, 0);
    row->setSpacing(appearance::space::small);
    if (leftAuxiliary) row->addWidget(leftAuxiliary);
    row->addStretch(1);
    if (primary) row->addWidget(primary);
    if (secondary) row->addWidget(secondary);
    return row;
}

// Enforces destructive confirmation safety on custom QDialogs:
// Enter = Cancel, Esc = Cancel, danger action never auto-defaults (explicit click or Space only).
inline void applyDangerDialogContract(QDialog &dialog, QPushButton &dangerAction, QPushButton &cancel) {
    Q_UNUSED(dialog);
    appearance::setButton(dangerAction, appearance::Button::Danger);
    appearance::setButton(cancel, appearance::Button::Secondary);
    dangerAction.setAutoDefault(false);
    dangerAction.setDefault(false);
    cancel.setAutoDefault(true);
    cancel.setDefault(true);
    cancel.setFocus();
}

// Syncs native Win32 DWM dark/light frame & Win11 rounded corners for standard dialogs.
inline void configureDialog(QDialog &dialog, const QString &title = {}, bool resizable = false) {
    if (!title.isEmpty()) dialog.setWindowTitle(title);
    dialog.setSizeGripEnabled(resizable);
    appearance::syncNativeWindowTheme(dialog);
}

inline QPixmap messageIconPixmap(QMessageBox::Icon icon, qreal dpr) {
    const auto &t = appearance::tokens();
    switch (icon) {
    case QMessageBox::Warning:
        return appearance::duotoneIcon(appearance::Glyph::Warning, t.warningInk).pixmap(QSize(32, 32), dpr);
    case QMessageBox::Critical:
        return appearance::duotoneIcon(appearance::Glyph::AlertCircle, t.dangerInk).pixmap(QSize(32, 32), dpr);
    case QMessageBox::Information:
        return appearance::duotoneIcon(appearance::Glyph::Info, t.activeInk).pixmap(QSize(32, 32), dpr);
    case QMessageBox::Question:
        return appearance::duotoneIcon(appearance::Glyph::Info, t.accent).pixmap(QSize(32, 32), dpr);
    case QMessageBox::NoIcon:
    default:
        return {};
    }
}

inline void showMessage(QWidget *owner, QMessageBox::Icon icon, const QString &title, const QString &text,
                        const QString &okLabel = QStringLiteral("确定")) {
    const QPointer<QWidget> guard(owner);
    QPointer<QMessageBox> box(new QMessageBox(icon, title, text, QMessageBox::Ok, owner));
    box->setTextFormat(Qt::PlainText);
    if (const QPixmap pm = messageIconPixmap(icon, box->devicePixelRatioF()); !pm.isNull()) {
        box->setIconPixmap(pm);
    }
    if (auto *ok = static_cast<QPushButton *>(box->button(QMessageBox::Ok))) {
        ok->setText(okLabel);
        appearance::setButton(*ok, appearance::Button::Primary);
    }
    appearance::syncNativeWindowTheme(*box);
    box->exec();
    if (box) delete box.data();
    Q_UNUSED(guard);
}

inline QMessageBox *makeConfirmBox(QWidget *owner, const QString &title, const QString &text, const QString &action,
                                   appearance::Button role = appearance::Button::Danger) {
    auto *box = new QMessageBox(QMessageBox::Question, title, text, QMessageBox::Yes | QMessageBox::No, owner);
    box->setTextFormat(Qt::PlainText);
    auto *accept = static_cast<QPushButton *>(box->button(QMessageBox::Yes));
    auto *cancel = static_cast<QPushButton *>(box->button(QMessageBox::No));
    accept->setText(action);
    cancel->setText(QStringLiteral("取消"));
    if (role == appearance::Button::Danger) {
        appearance::setDangerConfirmation(*box, *accept, *cancel);
        box->setIconPixmap(messageIconPixmap(QMessageBox::Warning, box->devicePixelRatioF()));
    } else {
        box->setIconPixmap(messageIconPixmap(QMessageBox::Question, box->devicePixelRatioF()));
        appearance::setButton(*accept, role);
        appearance::setButton(*cancel, appearance::Button::Secondary);
        box->setDefaultButton(accept);
        box->setEscapeButton(cancel);
    }
    appearance::syncNativeWindowTheme(*box);
    return box;
}

inline bool confirm(QWidget *owner, const QString &title, const QString &text, const QString &action,
                    appearance::Button role = appearance::Button::Danger) {
    const QPointer<QWidget> guard(owner);
    QPointer<QMessageBox> box(makeConfirmBox(owner, title, text, action, role));
    const auto result = box->exec();
    const bool alive = !box.isNull();
    if (alive) delete box.data();
    return (!owner || guard) && alive && result == QMessageBox::Yes;
}

inline QPointer<QMessageBox> confirmAsync(QWidget *owner, const QString &title, const QString &text, const QString &action,
                                          std::function<void(bool)> done,
                                          appearance::Button role = appearance::Button::Danger) {
    auto *box = makeConfirmBox(owner, title, text, action, role);
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->setWindowModality(owner ? Qt::WindowModal : Qt::ApplicationModal);
    const QPointer<QWidget> guard(owner);
    const auto settled = std::make_shared<bool>(false);
    QObject::connect(box, &QDialog::finished, box, [box, owner, guard, settled, done = std::move(done)](int r) mutable {
        box->deleteLater();
        if (*settled) return;
        *settled = true;
        if (done) done((!owner || guard) && r == QMessageBox::Yes);
    });
    box->open();
    return box;
}

} // namespace phoneshrink

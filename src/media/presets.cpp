#include "media/presets.h"
#include "ui/appearance/chrome.h"
#include "ui/appearance/icons.h"
#include "ui/appearance/theme.h"
#include "ui/appearance/widgets.h"
#include "ui/dialogs.h"
#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QFile>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QPointer>
#include <QSaveFile>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QTabBar>
#include <QTabWidget>
#include <QVBoxLayout>

namespace phoneshrink::media {
namespace {
using namespace appearance;
constexpr qsizetype fileLimit = 1024 * 1024;

QIcon roleIcon(Glyph g, Button role) {
    if (usesSystemPalette()) return icon(g);
    const auto &t = tokens();
    if (role == Button::Primary) return icon(g, t.onAccent);
    if (role == Button::Danger) return icon(g, t.dangerInk);
    return icon(g);
}

std::optional<QJsonObject> readFile(const QString &path, QString &error) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        if (!QFileInfo::exists(path)) return QJsonObject{};
        error = file.errorString();
        return {};
    }
    if (file.size() > fileLimit) {
        error = QStringLiteral("预设文件过大。");
        return {};
    }
    const auto bytes = file.read(fileLimit + 1);
    const auto doc = QJsonDocument::fromJson(bytes);
    if (bytes.size() > fileLimit || !doc.isObject() || file.error() != QFileDevice::NoError) {
        error = QStringLiteral("无法读取预设文件，请检查文件内容及访问权限。");
        return {};
    }
    return doc.object();
}

class PresetPane final : public QWidget {
public:
    PresetPane(QWidget *owner, QString workspace, PresetSection sec, std::function<bool()> onBeforeApply)
        : QWidget(owner), path(workspace + '/' + sec.fileName), section(std::move(sec)),
          beforeApply(std::move(onBeforeApply)) {
        auto *body = new QVBoxLayout(this);
        body->setContentsMargins(0, space::small, 0, 0);
        body->setSpacing(space::related);

        // Top inset grouped card: preset selector + New / Delete actions
        auto *selectorCard = new SettingsCard(QString(), this);
        selectorCard->setRowPadding(12, 8);
        auto *topHost = new QWidget(selectorCard);
        auto *top = new QHBoxLayout(topHost);
        top->setContentsMargins(0, 0, 0, 0);
        top->setSpacing(space::small);

        auto *caption = makeLabel(QStringLiteral("预设"));
        setType(*caption, Type::Callout);
        selected = new QComboBox(topHost);
        selected->setObjectName("presetSaved");
        selected->setAccessibleName(QStringLiteral("选择预设"));
        caption->setBuddy(selected);
        selected->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        selected->setMinimumContentsLength(12);
        setField(*selected);

        auto *fresh = makeButton(QStringLiteral("新建"), "presetNew", Button::Secondary, topHost);
        fresh->setIcon(icon(Glyph::Plus));
        fresh->setToolTip(QStringLiteral("从当前设置创建新的自定义预设"));

        remove = makeButton(QStringLiteral("删除"), "presetDelete", Button::Quiet, topHost);
        remove->setIcon(icon(Glyph::Trash2));
        remove->setToolTip(QStringLiteral("删除选中的自定义预设"));

        top->addWidget(caption);
        top->addWidget(selected, 1);
        top->addWidget(fresh);
        top->addWidget(remove);
        selectorCard->addFullRow(topHost);
        body->addWidget(selectorCard);

        // Middle editor host
        editorArea = new QVBoxLayout;
        editorArea->setContentsMargins(0, 0, 0, 0);
        editorArea->setSpacing(0);
        body->addLayout(editorArea, 1);

        // Bottom inset grouped card: preset name + Save / Apply actions
        auto *saveCard = new SettingsCard(QString(), this);
        saveCard->setRowPadding(12, 8);
        auto *footerHost = new QWidget(saveCard);
        auto *footer = new QHBoxLayout(footerHost);
        footer->setContentsMargins(0, 0, 0, 0);
        footer->setSpacing(space::small);

        auto *nameLabel = makeLabel(QStringLiteral("名称"));
        setType(*nameLabel, Type::Callout);
        name = new QLineEdit(footerHost);
        name->setObjectName("presetName");
        name->setMaxLength(32);
        name->setAccessibleName(QStringLiteral("预设名称"));
        name->setPlaceholderText(this->section.example);
        nameLabel->setBuddy(name);
        setField(*name);

        save = makeButton(QStringLiteral("保存预设"), "presetSave", Button::Primary, footerHost);
        save->setIcon(roleIcon(Glyph::Check, Button::Primary));
        connect(&ThemeBus::instance(), &ThemeBus::themeChanged, save, [s = save] {
            s->setIcon(roleIcon(Glyph::Check, Button::Primary));
        });
        apply = makeButton(this->section.applyLabel.isEmpty() ? QStringLiteral("应用到主界面") : this->section.applyLabel,
                           "presetApply", Button::Secondary, footerHost);
        apply->setVisible(bool(this->section.apply));

        footer->addWidget(nameLabel);
        footer->addWidget(name, 1);
        footer->addWidget(save);
        footer->addWidget(apply);
        saveCard->addFullRow(footerHost);
        body->addWidget(saveCard);

        // Semantic feedback banner (preserves QLabel #presetFeedback)
        feedbackBanner = new CalloutBanner(QString(), Status::Neutral, this);
        feedback = feedbackBanner->label();
        feedback->setObjectName("presetFeedback");
        body->addWidget(feedbackBanner);

        populate();
        open(0);

        connect(selected, &QComboBox::activated, this, [this](int next) { switchTo(next); });
        connect(fresh, &QPushButton::clicked, this, [this] {
            if (!mayDiscard()) return;
            open(0);
            name->setFocus();
        });
        connect(name, &QLineEdit::textChanged, this, [this] { refresh(); });
        connect(save, &QPushButton::clicked, this, [this] { saveDraft(); });
        connect(remove, &QPushButton::clicked, this, [this] { removeSaved(); });
        connect(apply, &QPushButton::clicked, this, [this] {
            const auto value = editor.value();
            const auto callback = this->section.apply;
            if (!value || draft() || index <= 0 || !this->beforeApply()) return;
            callback(*value);
        });
    }

    bool draft() const {
        return name->text().trimmed() != originalName || editor.value() != originalValue;
    }

    bool mayDiscard() {
        return !draft() || confirm(this, QStringLiteral("放弃未保存的修改？"),
                                   QStringLiteral("这次修改还没保存，已保存的预设不会受影响。"),
                                   QStringLiteral("放弃修改"));
    }

    void discardDraft() { open(index); }

private:
    QString path;
    PresetSection section;
    std::function<bool()> beforeApply;
    QJsonObject saved;
    PresetEditor editor{};
    QWidget *editorHost = nullptr;
    QComboBox *selected = nullptr;
    QLineEdit *name = nullptr;
    QPushButton *save = nullptr, *apply = nullptr, *remove = nullptr;
    CalloutBanner *feedbackBanner = nullptr;
    QLabel *feedback = nullptr;
    QVBoxLayout *editorArea = nullptr;
    QString originalName, readError;
    std::optional<QJsonObject> originalValue;
    int index = 0;

    bool savedEntry(int i) const { return i > section.builtIns.size(); }
    QString keyAt(int i) const { return selected->itemData(i).toString(); }

    void populate() {
        readError.clear();
        saved = readFile(path, readError).value_or(QJsonObject{});
        selected->clear();
        selected->addItem(QStringLiteral("当前设置 · 新预设"));
        for (const auto &key : section.builtIns.keys()) selected->addItem(QStringLiteral("内置 · ") + key, key);
        for (auto it = saved.constBegin(); it != saved.constEnd(); ++it)
            if (!section.builtIns.contains(it.key()) && section.valid(it.value().toObject()))
                selected->addItem(it.key(), it.key());
    }

    bool switchTo(int next) {
        selected->setCurrentIndex(index);
        if (next == index) return true;
        if (!mayDiscard()) return false;
        open(next);
        return true;
    }

    void open(int next) {
        index = next;
        selected->setCurrentIndex(next);
        const auto key = keyAt(next);
        const auto value = next == 0 ? section.current : (savedEntry(next) ? saved : section.builtIns).value(key).toObject();
        if (editorHost) {
            delete editorHost;
            editorHost = nullptr;
            editor = {};
        }
        editor = section.edit(this, value);
        if (qobject_cast<QTabWidget *>(editor.widget)) {
            editorHost = editor.widget;
            editorArea->addWidget(editorHost, 1);
        } else {
            auto *scroll = new QScrollArea(this);
            scroll->setWidgetResizable(true);
            scroll->setFrameShape(QFrame::NoFrame);
            scroll->viewport()->setAutoFillBackground(false);
            auto *wrap = new QWidget;
            wrap->setAutoFillBackground(false);
            auto *vl = new QVBoxLayout(wrap);
            vl->setContentsMargins(space::tight, space::tight, space::tight, space::tight);
            vl->setSpacing(space::related);
            vl->addWidget(editor.widget);
            vl->addStretch(1);
            scroll->setWidget(wrap);
            wrap->show();
            editorHost = scroll;
            editorArea->addWidget(editorHost, 1);
        }
        if (editorHost) editorHost->show();
        if (editor.widget) editor.widget->show();
        originalName = savedEntry(next) ? key : QString();
        name->setText(originalName);
        originalValue = editor.value();
        for (auto *box : editor.widget->findChildren<QComboBox *>())
            connect(box, &QComboBox::currentIndexChanged, this, [this] { refresh(); });
        for (auto *spin : editor.widget->findChildren<QSpinBox *>())
            connect(spin, &QSpinBox::valueChanged, this, [this] { refresh(); });
        for (auto *dspin : editor.widget->findChildren<QDoubleSpinBox *>())
            connect(dspin, &QDoubleSpinBox::valueChanged, this, [this] { refresh(); });
        for (auto *check : editor.widget->findChildren<QCheckBox *>())
            connect(check, &QCheckBox::toggled, this, [this] { refresh(); });
        for (auto *edit : editor.widget->findChildren<QLineEdit *>())
            connect(edit, &QLineEdit::textChanged, this, [this] { refresh(); });
        refresh();
    }

    void status(const QString &text, Status tone) {
        feedbackBanner->setText(text);
        feedbackBanner->setStatus(tone);
    }

    void refresh() {
        const auto value = editor.value();
        const auto key = name->text().trimmed();
        const bool changed = draft();
        const bool reserved = section.builtIns.contains(key);
        save->setText(savedEntry(index) && key != originalName ? QStringLiteral("另存为预设") : QStringLiteral("保存预设"));
        save->setEnabled(readError.isEmpty() && value && changed && !key.isEmpty() && !reserved);
        apply->setEnabled(index > 0 && !changed && value.has_value());
        remove->setEnabled(savedEntry(index));
        if (!readError.isEmpty()) status(readError + QStringLiteral(" 未改动已有预设。"), Status::Warning);
        else if (!value) status(QStringLiteral("请先修正上方标出的设置。"), Status::Warning);
        else if (reserved) status(QStringLiteral("这个名称属于内置预设，请另取一个。"), Status::Warning);
        else if (changed) status(key.isEmpty() ? QStringLiteral("给这份设置起个名字，就可以保存。")
                                               : QStringLiteral("有修改还没保存。"), Status::Neutral);
        else if (savedEntry(index)) status(QStringLiteral("已保存。"), Status::Success);
        else status(QStringLiteral("调整参数后起个名字，方便下次直接选用。"), Status::Neutral);
    }

    bool write(const QJsonObject &next) {
        const auto bytes = QJsonDocument(next).toJson(QJsonDocument::Indented);
        if (bytes.size() > fileLimit) {
            status(QStringLiteral("预设文件已满，请先删除不再使用的预设。"), Status::Warning);
            return false;
        }
        QSaveFile file(path);
        if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.commit()) {
            status(QStringLiteral("没能保存修改。请检查工作区的写入权限或剩余空间，再试一次。"), Status::Warning);
            feedbackBanner->setToolTip(file.errorString());
            feedback->setToolTip(file.errorString());
            return false;
        }
        feedbackBanner->setToolTip({});
        feedback->setToolTip({});
        return true;
    }

    void saveDraft() {
        const auto value = editor.value();
        if (!save->isEnabled() || !value) return;
        const auto key = name->text().trimmed();
        if (key.isEmpty() || section.builtIns.contains(key)) return;
        QString error;
        auto next = readFile(path, error);
        if (!next) { status(error + QStringLiteral(" 已有预设没有改动。"), Status::Warning); return; }
        if (next->contains(key) &&
            !confirm(this, QStringLiteral("替换预设？"),
                     QStringLiteral("用这次的设置替换「") + key + QStringLiteral("」？"),
                     QStringLiteral("替换预设"), Button::Danger)) return;
        next->insert(key, *value);
        if (!write(*next)) return;
        populate();
        int savedIndex = -1;
        for (int i = int(section.builtIns.size()) + 1; i < selected->count(); ++i)
            if (keyAt(i) == key) { savedIndex = i; break; }
        open(savedIndex >= 0 ? savedIndex : 0);
        status(QStringLiteral("「") + key + QStringLiteral("」已保存。下次可以从主界面的「我的预设」里选用。"), Status::Success);
    }

    void removeSaved() {
        if (!savedEntry(index)) return;
        const auto key = keyAt(index);
        if (!confirm(this, QStringLiteral("删除预设？"),
                     QStringLiteral("删除「") + key + QStringLiteral("」？已加入的任务不会改变。"),
                     QStringLiteral("删除预设"), Button::Danger)) return;
        QString error;
        auto next = readFile(path, error);
        if (!next) { status(error + QStringLiteral(" 已有预设没有改动。"), Status::Warning); return; }
        next->remove(key);
        if (!write(*next)) return;
        populate();
        open(0);
        status(QStringLiteral("已删除「") + key + QStringLiteral("」。"), Status::Neutral);
    }
};

class PresetDialog final : public QDialog {
public:
    using QDialog::QDialog;
    QList<PresetPane *> panes;
    void reject() override {
        for (auto *pane : panes)
            if (!pane->mayDiscard()) return;
        QDialog::reject();
    }
};
} // namespace

QJsonObject readPresetFile(const QString &workspace, const QString &fileName,
                           const std::function<bool(const QJsonObject &)> &valid) {
    QString error;
    const auto source = readFile(workspace + '/' + fileName, error);
    QJsonObject result;
    if (source) for (auto it = source->constBegin(); it != source->constEnd(); ++it)
        if (valid(it.value().toObject())) result[it.key()] = it.value();
    return result;
}

void managePresetSections(QWidget *owner, const QString &workspace, QList<PresetSection> sections, int first) {
    QPointer<PresetDialog> dialog(new PresetDialog(owner));
    dialog->setObjectName("mediaPresets");
    dialog->setWindowTitle(QStringLiteral("管理预设"));
    dialog->setMinimumSize(560, 520);
    dialog->resize(680, 620);

    auto *root = new QVBoxLayout(dialog);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);

    auto *chrome = WindowChrome::attach(dialog, {WindowChrome::Kind::Dialog, true, true, false, false, 0});
    chrome->insertIntoLayout(root);

    auto *layout = new QVBoxLayout;
    layout->setContentsMargins(space::section, space::related, space::section, space::related);
    layout->setSpacing(space::related);

    QTabWidget *tabs = nullptr;
    if (sections.size() > 1) {
        tabs = new QTabWidget(dialog);
        tabs->setObjectName("presetKinds");
        tabs->setDocumentMode(true);
        setSegmentedTabs(*tabs->tabBar());
        layout->addWidget(tabs, 1);
    }

    for (auto &section : sections) {
        const auto heading = section.title;
        auto *pane = new PresetPane(dialog, workspace, std::move(section), [dialog] {
            if (!dialog) return false;
            dialog->accept();
            return true;
        });
        dialog->panes << pane;
        if (tabs) {
            const int tabIdx = tabs->addTab(pane, heading);
            if (heading == QStringLiteral("视频")) tabs->setTabIcon(tabIdx, icon(Glyph::Video));
            else if (heading == QStringLiteral("图片")) tabs->setTabIcon(tabIdx, icon(Glyph::Image));
        } else {
            layout->addWidget(pane, 1);
        }
    }

    if (tabs) {
        tabs->setCurrentIndex(first);
        QObject::connect(tabs, &QTabWidget::currentChanged, dialog,
            [dialog, tabs, current = tabs->currentIndex()](int next) mutable {
                if (next == current || next < 0) return;
                { const QSignalBlocker block(tabs); tabs->setCurrentIndex(current); }
                auto *pane = dialog->panes[current];
                if (!pane->mayDiscard()) return;
                if (pane->draft()) pane->discardDraft();
                current = next;
                const QSignalBlocker block(tabs);
                tabs->setCurrentIndex(next);
            });
    }
    root->addLayout(layout, 1);

    root->addWidget(makeHairline(dialog));

    auto *footerWrap = new QVBoxLayout;
    footerWrap->setContentsMargins(space::section, space::related, space::section, space::related);
    footerWrap->setSpacing(0);
    auto *close = makeButton(QStringLiteral("关闭"), "presetClose", Button::Secondary, dialog);
    QObject::connect(close, &QPushButton::clicked, dialog, &PresetDialog::reject);
    footerWrap->addLayout(makeDialogButtonRow(nullptr, close));
    root->addLayout(footerWrap);

    dialog->exec();
    if (dialog) delete dialog.data();
}
} // namespace phoneshrink::media

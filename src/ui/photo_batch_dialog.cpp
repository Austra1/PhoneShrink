#include "ui/photo_batch_dialog.h"
#include "device/protocol.h"
#include "ui/appearance/chrome.h"
#include "ui/appearance/icons.h"
#include "ui/appearance/theme.h"
#include "ui/appearance/widgets.h"
#include "ui/dialogs.h"
#include <QComboBox>
#include <QDialog>
#include <QHBoxLayout>
#include <QScrollArea>
#include <QSpinBox>
#include <QVBoxLayout>

namespace phoneshrink {
using namespace Qt::StringLiterals;
using namespace appearance;

bool runPhotoBatchDialog(QWidget *parent, queue::OutputMode mode, const PhotoCompression &chosen,
                         QList<PhotoBatchRow> &rows, const QList<queue::ExportIssue> &issues,
                         const std::function<PhotoDecision(const PhotoBatchRow &, const PhotoCompression &)> &decide,
                         bool individual, bool keepBackup) {
    using F = image::Format;
    QDialog dialog(parent);
    dialog.setObjectName("productPhotoBatch");
    dialog.setWindowTitle(u"确认照片输出 · "_s + queue::modeText(mode));
    dialog.setMinimumSize(620, 420);
    dialog.resize(740, 520);

    auto *root = new QVBoxLayout(&dialog);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);

    auto *chrome = WindowChrome::attach(&dialog, {WindowChrome::Kind::Dialog, true, true, false, false, 0});
    chrome->insertIntoLayout(root);

    auto *header = new QVBoxLayout;
    header->setContentsMargins(space::outer, space::related, space::outer, space::small);
    header->setSpacing(space::small);

    auto *statsRow = new QHBoxLayout;
    statsRow->setContentsMargins(0, 0, 0, 0);
    statsRow->setSpacing(space::small);

    auto *readyBadge = new StatusBadge(u"可直接处理 0"_s, Status::Success, &dialog);
    auto *needsBadge = new StatusBadge(u"需改选 0"_s, Status::Warning, &dialog);
    auto *browseBadge = new StatusBadge(u"只可浏览 0"_s, Status::Neutral, &dialog);
    statsRow->addWidget(readyBadge);
    statsRow->addWidget(needsBadge);
    statsRow->addWidget(browseBadge);
    statsRow->addStretch(1);

    auto *summary = makeLabel({}, "productPhotoBatchSummary");
    setType(*summary, Type::Detail);
    setMuted(*summary, true);
    setTabularNumbers(*summary);
    statsRow->addWidget(summary);
    header->addLayout(statsRow);

    if (mode == queue::OutputMode::PhoneReplace) {
        auto *warnBanner = new CalloutBanner(
            keepBackup ? u"替换手机原件：校验通过且体积更小后才会覆盖原件；替换时电脑保留原图备份。点「开始任务」才执行。"_s
                       : u"替换手机原件：校验通过且体积更小后才会覆盖原件；替换完成后不保留电脑端原图备份。点「开始任务」才执行。"_s,
            Status::Warning, &dialog);
        warnBanner->label()->setObjectName("productPhotoBatchDangerNotice");
        header->addWidget(warnBanner);
    }
    root->addLayout(header);

    auto *scroll = new QScrollArea(&dialog);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->viewport()->setAutoFillBackground(false);
    auto *list = new QWidget;
    list->setAutoFillBackground(false);
    auto *items = new QVBoxLayout(list);
    items->setContentsMargins(space::outer, space::tight, space::outer, space::related);
    items->setSpacing(space::related);
    scroll->setWidget(list);
    root->addWidget(scroll, 1);

    enum class RowState { None, Ready, Needs, Browse };
    struct Controls {
        qsizetype rowIndex = -1;
        QComboBox *route = nullptr, *matte = nullptr;
        QSpinBox *quality = nullptr;
        QLabel *status = nullptr;
        StatusBadge *badge = nullptr;
        RowState state = RowState::None;
    };
    QList<Controls> controls;
    int collapsedReady = 0;
    if (!individual) {
        for (const auto &r : rows) if (r.decision.plan) ++collapsedReady;
        if (collapsedReady > 0) {
            auto *collapsedBanner = new CalloutBanner(
                u"另有 %1 张照片已按当前批量设置就绪（未勾选「入队前逐张调整」，此处仅展开需关注项）。"_s.arg(collapsedReady),
                Status::Neutral, list);
            collapsedBanner->label()->setObjectName("productPhotoBatchCollapsed");
            setTabularNumbers(*collapsedBanner->label());
            items->addWidget(collapsedBanner);
        }
    }

    const int targetVal = int(chosen.format) * 2 + (chosen.format == F::Unknown ? 0 : int(chosen.lossless));
    for (qsizetype rowIdx = 0; rowIdx < rows.size(); ++rowIdx) {
        const auto &r = rows[rowIdx];
        if (!individual && r.decision.plan) continue;
        const auto leaf = displayIdentity(displayPath(r.name).section(u'/', -1));

        auto *card = new SettingsCard(QString(), list);
        card->setRowPadding(12, 8);

        auto *titleHost = new QWidget(card);
        auto *titleRow = new QHBoxLayout(titleHost);
        titleRow->setContentsMargins(0, 0, 0, 0);
        titleRow->setSpacing(space::small);

        auto *nameLbl = new appearance::ElidedLabel(leaf, Qt::ElideMiddle, titleHost);
        setType(*nameLbl, Type::Callout);
        {
            QFont nf = nameLbl->font();
            nf.setWeight(QFont::DemiBold);
            nameLbl->setFont(nf);
        }
        auto *fmtBadge = new StatusBadge(image::formatName(r.sourceFormat), Status::Neutral, titleHost);
        auto *rowBadge = new StatusBadge(QString(), Status::Neutral, titleHost);

        titleRow->addWidget(nameLbl, 1);
        titleRow->addWidget(fmtBadge, 0, Qt::AlignVCenter);
        titleRow->addWidget(rowBadge, 0, Qt::AlignVCenter);
        card->addFullRow(titleHost);

        auto *route = new QComboBox;
        route->setObjectName("photoItemRoute");
        route->setAccessibleName(u"输出："_s + leaf);
        route->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        route->setMinimumContentsLength(10);
        route->addItem(u"按原图推荐"_s, 0);
        const auto addOpt = [&](F f, bool lossless) {
            route->addItem(image::formatName(f) + (r.sourceFormat == F::Raw ? u" · 显影副本"_s : lossless ? u" · 无损"_s : u" · 有损"_s),
                           int(f) * 2 + int(lossless));
        };
        addOpt(F::Png, true); addOpt(F::WebP, true); addOpt(F::WebP, false); addOpt(F::Jpeg, false);
        if (r.sourceFormat == F::Tiff) addOpt(F::Tiff, true);
        if (const int idx = route->findData(targetVal); idx >= 0) route->setCurrentIndex(idx);
        else { route->addItem(u"当前批量设置（需改选）"_s, targetVal); route->setCurrentIndex(route->count() - 1); }

        auto *quality = new QSpinBox;
        quality->setObjectName("photoItemQuality");
        quality->setRange(1, 100);
        quality->setValue(chosen.quality);
        quality->setPrefix(u"Q "_s);
        quality->setMinimumWidth(86);
        setTabularNumbers(*quality);

        auto *matte = new QComboBox;
        matte->setObjectName("photoItemMatte");
        matte->addItem(u"透明底色：白色"_s, QVariant::fromValue(0xffffffffu));
        matte->addItem(u"透明底色：黑色"_s, QVariant::fromValue(0xff000000u));
        matte->addItem(u"有透明区域时跳过"_s, QVariant::fromValue(0u));
        if (const int mIdx = matte->findData(chosen.matte); mIdx >= 0) matte->setCurrentIndex(mIdx);
        setField(*route); setField(*quality); setField(*matte);

        if (!r.decision.browse) {
            auto *ctrlHost = new QWidget(card);
            auto *line = new QHBoxLayout(ctrlHost);
            line->setContentsMargins(0, 0, 0, 0);
            line->setSpacing(space::small);
            line->addWidget(route, 1);
            line->addWidget(quality);
            line->addWidget(matte);
            card->addFullRow(ctrlHost);
        } else {
            for (QWidget *w : {static_cast<QWidget *>(route), static_cast<QWidget *>(quality), static_cast<QWidget *>(matte)}) {
                w->setParent(list);
                w->hide();
            }
        }

        auto *state = makeWrapLabel({}, nullptr, Type::Detail);
        setMuted(*state, true);
        card->addFullRow(state);
        items->addWidget(card);

        controls << Controls{rowIdx, route, matte, quality, state, rowBadge, RowState::None};
    }

    for (const auto &issue : issues) {
        items->addWidget(new CalloutBanner(issue.source + u" · "_s + issue.reason, Status::Warning, list));
    }
    items->addStretch(1);

    root->addWidget(makeHairline(&dialog));

    auto *footerWrap = new QVBoxLayout;
    footerWrap->setContentsMargins(space::outer, space::related, space::outer, space::related);
    footerWrap->setSpacing(0);

    const bool danger = mode == queue::OutputMode::PhoneReplace;
    const Button addRole = danger ? Button::Danger : Button::Primary;
    const Glyph addGlyph = danger ? Glyph::ArrowRightLeft : Glyph::Plus;
    const auto syncAddIcon = [addRole, addGlyph](QPushButton *btn) {
        if (usesSystemPalette()) { btn->setIcon(icon(addGlyph)); return; }
        const auto &t = tokens();
        btn->setIcon(icon(addGlyph, addRole == Button::Danger ? t.dangerInk : t.onAccent));
    };
    auto *add = makeButton(danger ? u"确认并加入替换队列"_s : u"确认并加入队列"_s,
                           "confirmPhotoBatch", addRole, &dialog);
    syncAddIcon(add);
    QObject::connect(&ThemeBus::instance(), &ThemeBus::themeChanged, add, [add, syncAddIcon] { syncAddIcon(add); });
    auto *cancel = makeButton(u"取消"_s, "cancelPhotoBatch", Button::Secondary, &dialog);
    if (danger) {
        applyDangerDialogContract(dialog, *add, *cancel);
    } else {
        add->setAutoDefault(true);
        add->setDefault(true);
    }
    // Native Windows dialog button order: [Primary/Danger] [Cancel]
    footerWrap->addLayout(makeDialogButtonRow(add, cancel));
    root->addLayout(footerWrap);

    int ready = collapsedReady, needs = 0, browse = 0;
    const auto refreshHeader = [&] {
        readyBadge->setText(u"可直接处理 %1"_s.arg(ready));
        needsBadge->setText(u"需改选 %1"_s.arg(needs));
        needsBadge->setVisible(needs > 0);
        browseBadge->setText(u"只可浏览 %1"_s.arg(browse));
        browseBadge->setVisible(browse > 0);
        summary->setText(u"可直接处理 %1 · 需改选 %2 · 只可浏览 %3"_s.arg(ready).arg(needs).arg(browse));
        add->setEnabled(ready > 0);
        add->setText(danger ? u"加入 %1 张到替换队列"_s.arg(ready) : u"加入 %1 张待开始"_s.arg(ready));
    };
    const auto applyDelta = [&](RowState oldState, RowState newState) {
        if (oldState == newState) return;
        if (oldState == RowState::Ready) --ready;
        else if (oldState == RowState::Needs) --needs;
        else if (oldState == RowState::Browse) --browse;
        if (newState == RowState::Ready) ++ready;
        else if (newState == RowState::Needs) ++needs;
        else if (newState == RowState::Browse) ++browse;
    };
    const auto updateRow = [&](qsizetype idx, bool recompute) {
        auto &c = controls[idx];
        auto &row = rows[c.rowIndex];
        const int rv = c.route->currentData().toInt();
        const auto fmt = F(rv / 2);
        if (recompute) {
            row.decision = decide(row, {fmt, bool(rv % 2), c.quality->value(),
                                        fmt == F::Jpeg ? c.matte->currentData().toUInt() : 0, chosen.jpegPreset, chosen.options});
        }
        const auto &d = row.decision;
        c.quality->setVisible(!d.browse && rv && !(rv % 2));
        c.matte->setVisible(!d.browse && fmt == F::Jpeg && row.sourceFormat != F::Jpeg);
        RowState nextState = RowState::Ready;
        if (d.browse) {
            nextState = RowState::Browse;
            c.badge->setStatus(Status::Neutral, u"只可浏览"_s);
            c.status->setText(u"只可浏览 · "_s + d.reason);
        } else if (!d.plan) {
            nextState = RowState::Needs;
            c.badge->setStatus(Status::Warning, u"需改选"_s);
            c.status->setText(u"需要改选 · "_s + d.reason);
        } else {
            nextState = RowState::Ready;
            c.badge->setStatus(Status::Success, u"可直接处理"_s);
            QString desc = u"可直接处理 · "_s + d.caption;
            if (!d.losses.isEmpty()) desc += u" · 属性变化："_s + d.losses.join(u"、"_s);
            c.status->setText(desc);
        }
        applyDelta(c.state, nextState);
        c.state = nextState;
    };

    for (qsizetype i = 0; i < controls.size(); ++i) {
        updateRow(i, false);
        const auto onChanged = [&updateRow, &refreshHeader, i] { updateRow(i, true); refreshHeader(); };
        QObject::connect(controls[i].route, &QComboBox::currentIndexChanged, &dialog, onChanged);
        QObject::connect(controls[i].matte, &QComboBox::currentIndexChanged, &dialog, onChanged);
        QObject::connect(controls[i].quality, &QSpinBox::valueChanged, &dialog, onChanged);
    }
    refreshHeader();
    QObject::connect(cancel, &QPushButton::clicked, &dialog, &QDialog::reject);
    QObject::connect(add, &QPushButton::clicked, &dialog, &QDialog::accept);
    return dialog.exec() == QDialog::Accepted;
}
} // namespace phoneshrink

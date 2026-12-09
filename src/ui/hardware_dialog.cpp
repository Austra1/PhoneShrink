#include "ui/hardware_dialog.h"
#include "media/media.h"
#include "queue/queue.h"
#include "ui/appearance/art.h"
#include "ui/appearance/chrome.h"
#include "ui/appearance/icons.h"
#include "ui/appearance/theme.h"
#include "ui/appearance/widgets.h"
#include "ui/dialogs.h"
#include <QClipboard>
#include <QDialog>
#include <QGuiApplication>
#include <QHash>
#include <QHBoxLayout>
#include <QLayoutItem>
#include <QPlainTextEdit>
#include <QVBoxLayout>

namespace phoneshrink {
namespace {
using namespace Qt::StringLiterals;
using namespace appearance;

QString capabilityChipText(const media::Capability &c, int gpuOrdinal = 0) {
    QString base;
    if (c.encoder == u"hevc_nvenc"_s) base = u"NVENC HEVC"_s;
    else if (c.encoder == u"h264_nvenc"_s) base = u"NVENC H.264"_s;
    else if (c.encoder == u"av1_nvenc"_s) base = u"NVENC AV1"_s;
    else if (c.encoder == u"hevc_qsv"_s) base = u"QSV HEVC"_s;
    else if (c.encoder == u"h264_qsv"_s) base = u"QSV H.264"_s;
    else if (c.encoder == u"av1_qsv"_s) base = u"QSV AV1"_s;
    else if (c.encoder == u"hevc_amf"_s) base = u"AMF HEVC"_s;
    else if (c.encoder == u"h264_amf"_s) base = u"AMF H.264"_s;
    else if (c.encoder == u"av1_amf"_s) base = u"AMF AV1"_s;
    else if (c.encoder == u"libx264"_s) base = u"CPU x264"_s;
    else if (c.encoder == u"libx265"_s) base = u"CPU x265"_s;
    else base = media::codecLabel(c.encoder);
    if (gpuOrdinal > 0) base += u" #%1"_s.arg(gpuOrdinal);
    if (c.available && c.supports10Bit) base += u" 10-bit"_s;
    return base;
}

void syncTransparentDetails(QPlainTextEdit &edit) {
    const auto &t = tokens();
    QPalette pal = edit.palette();
    if (!t.highContrast) {
        pal.setColor(QPalette::Base, Qt::transparent);
        pal.setColor(QPalette::Text, t.textPrimary);
    }
    edit.setPalette(pal);
    if (edit.viewport()) edit.viewport()->setAutoFillBackground(t.highContrast);
}

void clearLayout(QLayout *layout) {
    while (QLayoutItem *item = layout->takeAt(0)) {
        if (QLayout *sub = item->layout()) clearLayout(sub);
        if (QWidget *w = item->widget()) delete w;
        delete item;
    }
}
} // namespace

void showHardwareDialog(QWidget *parent, queue::Queue &jobs, QPointer<QDialog> &slot) {
    if (slot) { slot->show(); slot->raise(); slot->activateWindow(); return; }
    auto *dialog = new QDialog(parent);
    slot = dialog;
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setObjectName("productHardwareDialog");
    dialog->setWindowTitle(u"本机编码能力"_s);
    dialog->setMinimumSize(540, 420);
    dialog->resize(640, 500);

    auto *root = new QVBoxLayout(dialog);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);

    auto *chrome = WindowChrome::attach(dialog, {WindowChrome::Kind::Dialog, true, true, false, false, 0});
    chrome->insertIntoLayout(root);

    auto *body = new QVBoxLayout;
    body->setContentsMargins(space::outer, space::related, space::outer, space::related);
    body->setSpacing(space::related);

    auto *summaryBanner = new CalloutBanner(QString(), Status::Neutral, dialog);
    summaryBanner->setGlyph(Glyph::Cpu);
    auto *summary = summaryBanner->label();
    summary->setObjectName("productHardwareStatus");
    setTabularNumbers(*summary);

    auto *spinner = new Spinner(16, summaryBanner);
    spinner->setRunning(false);
    spinner->hide();
    summaryBanner->setTrailingWidget(spinner);
    body->addWidget(summaryBanner);

    auto *chipsCard = new SettingsCard(u"硬件与软件编码器"_s, dialog);
    chipsCard->setRowPadding(12, 10);
    auto *chipsHost = new QWidget(chipsCard);
    auto *chipsLayout = new QVBoxLayout(chipsHost);
    chipsLayout->setContentsMargins(0, 0, 0, 0);
    chipsLayout->setSpacing(space::small);
    chipsCard->addFullRow(chipsHost);
    chipsCard->hide();
    body->addWidget(chipsCard);

    auto *detailsCard = new SettingsCard(u"检测明细"_s, dialog);
    detailsCard->setRowPadding(12, 10);
    detailsCard->setFooterText(u"已通过实际试编检测本机显卡与 CPU 编码能力（暂不显示显卡占用率）。"_s);
    auto *details = new QPlainTextEdit(dialog);
    details->setObjectName("productHardwareDetails");
    details->setAccessibleName(u"编码与解码检测详情"_s);
    details->setReadOnly(true);
    details->setFrameShape(QFrame::NoFrame);
    details->setFont(monoFont(12));
    syncTransparentDetails(*details);
    QObject::connect(&ThemeBus::instance(), &ThemeBus::themeChanged, details, [details] { syncTransparentDetails(*details); });
    detailsCard->addFullRow(details);
    body->addWidget(detailsCard, 1);
    root->addLayout(body, 1);

    root->addWidget(makeHairline(dialog));

    auto *footerWrap = new QVBoxLayout;
    footerWrap->setContentsMargins(space::outer, space::related, space::outer, space::related);
    footerWrap->setSpacing(0);

    auto *copyBtn = makeButton(u"复制详情"_s, "productHardwareCopy", Button::Secondary, dialog);
    copyBtn->setIcon(icon(Glyph::Copy));
    auto *again = makeButton(u"重新检测"_s, "productRedetect", Button::Secondary, dialog);
    again->setIcon(icon(Glyph::Refresh));
    auto *close = makeButton(u"关闭"_s, "productHardwareClose", Button::Secondary, dialog);
    close->setAutoDefault(true);
    close->setDefault(true);
    footerWrap->addLayout(makeDialogButtonRow(again, close, copyBtn));
    root->addLayout(footerWrap);

    QObject::connect(close, &QPushButton::clicked, dialog, &QDialog::close);
    QObject::connect(copyBtn, &QPushButton::clicked, dialog, [copyBtn, details] {
        const QString text = details->toPlainText();
        if (text.isEmpty()) return;
        if (auto *cb = QGuiApplication::clipboard()) cb->setText(text);
        ToastChip::showNear(copyBtn, u"已复制检测详情"_s, Status::Success);
    });

    const auto update = [&jobs, details, again, copyBtn, summaryBanner, spinner, chipsCard, chipsHost, chipsLayout] {
        QStringList lines;
        clearLayout(chipsLayout);
        if (!jobs.error().isEmpty()) {
            summaryBanner->setText(u"检测未完成"_s);
            summaryBanner->setStatus(Status::Warning);
            spinner->setRunning(false);
            spinner->hide();
            chipsCard->hide();
            lines << jobs.error();
        } else if (jobs.checking()) {
            summaryBanner->setText(u"正在检测电脑显卡和编码能力…"_s);
            summaryBanner->setStatus(Status::Active);
            spinner->show();
            spinner->setRunning(true);
            chipsCard->hide();
        } else {
            spinner->setRunning(false);
            spinner->hide();
            int available = 0;
            const auto &caps = jobs.capabilities();
            QHash<QString, int> encoderTotals, labelTotals;
            for (const auto &c : caps) {
                ++encoderTotals[c.encoder];
                ++labelTotals[media::capabilityLabel(c)];
            }
            QHash<QString, int> encoderSeen, labelSeen;
            QHBoxLayout *row = nullptr;
            int inRow = 0;
            constexpr int perRow = 4;
            for (const auto &c : caps) {
                if (c.available) ++available;
                const int encOrd = ++encoderSeen[c.encoder];
                const QString baseLabel = media::capabilityLabel(c);
                const int lblOrd = ++labelSeen[baseLabel];
                const QString displayLabel = labelTotals.value(baseLabel) > 1
                    ? baseLabel + u" (#%1)"_s.arg(lblOrd) : baseLabel;
                lines << displayLabel + (c.available ? u" · 可用\n"_s : u" · 不可用\n"_s) + c.detail;
                if (!row || inRow >= perRow) {
                    if (row) row->addStretch(1);
                    row = new QHBoxLayout;
                    row->setContentsMargins(0, 0, 0, 0);
                    row->setSpacing(space::small);
                    chipsLayout->addLayout(row);
                    inRow = 0;
                }
                const int chipOrd = encoderTotals.value(c.encoder) > 1 ? encOrd : 0;
                auto *chip = new StatusBadge(capabilityChipText(c, chipOrd), c.available ? Status::Success : Status::Neutral, chipsHost);
                QString tip = displayLabel + (c.available ? u" · 可用"_s : u" · 不可用"_s);
                if (c.available && c.cudaDecode) tip += u"\n支持 CUDA 硬件解码"_s;
                if (!c.detail.isEmpty()) tip += u"\n"_s + c.detail;
                chip->setToolTip(tip);
                row->addWidget(chip);
                ++inRow;
            }
            if (row) row->addStretch(1);
            chipsCard->setVisible(!caps.isEmpty());
            summaryBanner->setText(available ? u"检测完成 · %1 个编码选项可用"_s.arg(available)
                                             : u"检测完成 · 未发现可用编码选项"_s);
            summaryBanner->setStatus(available ? Status::Success : Status::Warning);
        }
        const QString plain = lines.join(u"\n\n"_s);
        details->setPlainText(plain);
        copyBtn->setEnabled(!plain.isEmpty());
        again->setEnabled(!jobs.busy() && !jobs.checking() && jobs.error().isEmpty());
        again->setToolTip(jobs.busy() ? u"当前任务执行中，请完成或暂停后再检测"_s : QString{});
    };
    QObject::connect(&jobs, &queue::Queue::changed, dialog, update);
    QObject::connect(again, &QPushButton::clicked, dialog, [&jobs] { jobs.discover(true); });
    update();
    dialog->show();
}
} // namespace phoneshrink

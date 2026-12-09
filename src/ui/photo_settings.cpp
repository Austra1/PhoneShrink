#include "ui/photo_settings.h"
#include "contracts/media_types.h"
#include "ui/appearance/icons.h"
#include "ui/appearance/theme.h"
#include "ui/appearance/widgets.h"
#include <QCheckBox>
#include <QComboBox>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QToolButton>
#include <QVBoxLayout>

namespace phoneshrink {
namespace {
using namespace Qt::StringLiterals;
using F = image::Format;
struct Output { F format; const char *id, *label; };
constexpr Output outputs[] = {
    {F::Unknown, "auto", "按原图推荐"}, {F::Png, "png", "PNG"},
    {F::WebP, "webp", "WebP"}, {F::Jpeg, "jpeg", "JPEG"}, {F::Tiff, "tiff", "TIFF"}
};
QString idFor(F f) { for (const auto &o : outputs) if (o.format == f) return QLatin1String(o.id); return {}; }
constexpr quint32 kWhite = 0xffffffffu, kBlack = 0xff000000u;
int jpegQualityFor(image::Preset p) { return p == image::Preset::High ? 92 : p == image::Preset::Compact ? 75 : 85; }

QString routeCaption(F src, const PhotoCompression &c) {
    QString out = image::formatName(c.format) + (src == F::Raw ? u" · 显影副本"_s : c.lossless ? u" · 无损"_s : QStringLiteral(" · 有损 Q%1").arg(c.quality));
    if (c.options.effort != image::PhotoEffort::Balanced)
        out += c.options.effort == image::PhotoEffort::Fast ? u" · 优先速度"_s : u" · 优先更小文件"_s;
    return out;
}

PhotoDecision finishPhotoPlan(F src, PhotoCompression c, bool autoChoice, bool allowSimplePreset, QStringList losses) {
    const auto caption = routeCaption(src, c);
    if (allowSimplePreset && !c.options.advanced() && c.format == src &&
        ((src == F::Png && c.lossless) || (src == F::Jpeg && !c.lossless && (autoChoice || c.quality == jpegQualityFor(c.jpegPreset))))) {
        const auto p = image::makePlan(src, src == F::Png ? image::Preset::Lossless : c.jpegPreset);
        QStringList keptLosses;
        if (src == F::Jpeg && losses.contains(u"HDR 增益图"_s)) keptLosses << u"HDR 增益图"_s;
        return {p ? std::optional{p->toJson()} : std::nullopt, caption, {}, std::move(keptLosses), false};
    }
    const auto p = image::makePhotoPlan(src, c.format, c.lossless, c.lossless ? 0 : c.quality, losses, c.matte, c.options);
    return p ? PhotoDecision{p->toJson(), caption, {}, std::move(losses), false}
             : PhotoDecision{{}, caption, u"该图片格式不支持这种压缩方式（如 JPEG 仅支持有损、PNG 仅支持无损）"_s, {}, false};
}

void resolveAutoChoice(F actual, PhotoCompression &c) {
    if (c.format != F::Unknown) return;
    c.quality = jpegQualityFor(c.jpegPreset);
    if (actual == F::Jpeg) { c.format = F::Jpeg; c.lossless = false; }
    else if (actual == F::WebP) { c.format = F::WebP; c.lossless = true; }
    else if (actual == F::Tiff) { c.format = F::Tiff; c.lossless = true; }
    else if (actual == F::Heif || actual == F::Avif) { c.format = F::WebP; c.lossless = false; }
    else if (actual == F::Raw) { c.format = F::Jpeg; c.lossless = false; }
    else { c.format = F::Png; c.lossless = true; }
}
} // namespace

image::Format photoFormatFromName(QByteArrayView name) {
    const auto ext = pathExtension(name);
    if (asciiEqualsIgnoreCase(ext, "jpg") || asciiEqualsIgnoreCase(ext, "jpeg") || asciiEqualsIgnoreCase(ext, "jpe")) return F::Jpeg;
    if (asciiEqualsIgnoreCase(ext, "png")) return F::Png;
    if (asciiEqualsIgnoreCase(ext, "gif")) return F::Gif;
    if (asciiEqualsIgnoreCase(ext, "webp")) return F::WebP;
    if (asciiEqualsIgnoreCase(ext, "bmp")) return F::Bmp;
    if (asciiEqualsIgnoreCase(ext, "tif") || asciiEqualsIgnoreCase(ext, "tiff")) return F::Tiff;
    if (asciiEqualsIgnoreCase(ext, "heic") || asciiEqualsIgnoreCase(ext, "heif") || asciiEqualsIgnoreCase(ext, "hif")) return F::Heif;
    if (asciiEqualsIgnoreCase(ext, "avif")) return F::Avif;
    for (const auto *r : {"dng", "arw", "cr2", "cr3", "nef", "nrw", "orf", "raf", "rw2", "pef", "srw", "raw", "rwl", "x3f", "mpo"})
        if (asciiEqualsIgnoreCase(ext, r)) return F::Raw;
    return F::Unknown;
}

PhotoDecision decidePhotoFromInfo(const image::PhotoInfo &info, const QByteArray &name, PhotoCompression c) {
    using K = image::PhotoKind;
    if (info.kind == K::Browse || info.kind == K::Unknown)
        return {{}, {}, info.reason.isEmpty() ? u"无法确认文件结构，只可浏览"_s : info.reason, {}, true};
    const auto extFmt = photoFormatFromName(name);
    const bool hdrPng = info.hdr && !c.options.editsContent() && info.format == F::Png && extFmt == F::Png &&
                        (c.format == F::Unknown || (c.format == F::Png && c.lossless));
    if (hdrPng && !c.options.advanced()) {
        const auto p = image::makePlan(F::Png, image::Preset::Lossless);
        return {p ? std::optional{p->toJson()} : std::nullopt, u"PNG · 无损"_s, {}, {}, false};
    }
    if (info.hdr && !hdrPng) return {{}, {}, info.reason.isEmpty() ? u"HDR 静态图暂只可浏览"_s : info.reason, {}, true};
    if (info.kind == K::Collection && info.format != F::Tiff) return {{}, {}, info.reason, {}, true};

    const bool autoChoice = c.format == F::Unknown;
    resolveAutoChoice(info.format, c);
    if (c.format != F::Png && c.format != F::WebP) c.options.effort = image::PhotoEffort::Balanced;
    const auto caption = routeCaption(info.format, c);

    if (c.options.editsContent() && (info.kind != K::Still || !c.options.validFor(c.format)))
        return {{}, caption, u"缩小尺寸和移除拍摄信息只用于输出为 JPEG、PNG 或 WebP 的单张静态照片。"_s, {}, false};
    if (c.options.advanced() && !c.options.editsContent() && info.format == F::Png && c.format == F::Png) {
        const auto p = image::makePhotoPlan(info.format, c.format, true, 0, {}, 0, c.options);
        return p ? PhotoDecision{p->toJson(), caption, {}, {}, false} : PhotoDecision{{}, caption, u"无法使用所选 PNG 压缩力度"_s, {}, false};
    }
    if (info.kind == K::Collection && c.format != F::Tiff) return {{}, caption, u"请选择 TIFF 无损保留所有页面"_s, {}, false};
    if (c.format == F::Tiff && info.format != F::Tiff) return {{}, caption, u"TIFF 仅用于多页图片无损压缩，普通照片请改选 PNG、WebP 或 JPEG"_s, {}, false};
    if (const auto issue = image::photoTargetIssue(info, c.format, c.lossless, c.options); !issue.isEmpty()) return {{}, caption, issue, {}, false};
    if (c.format == F::Jpeg && info.alpha && !c.matte) return {{}, caption, u"透明图片转 JPEG 时，请先选一个不透明背景色"_s, {}, false};
    auto losses = image::photoOptionChanges(image::photoLosses(info, c.format), info, c.options);
    return finishPhotoPlan(info.format, c, autoChoice, info.format == extFmt && info.colorModel != image::ColorModel::Cmyk, std::move(losses));
}

PhotoDecision decidePhotoByName(const QByteArray &name, PhotoCompression c, image::Format knownFormat) {
    const auto src = knownFormat != F::Unknown ? knownFormat : photoFormatFromName(name);
    if (src == F::Gif) return {{}, {}, u"动态图片（GIF）只可浏览，不参与压缩"_s, {}, true};
    if (src == F::Unknown) return {{}, {}, u"不支持的图片格式，只可浏览"_s, {}, true};
    const bool autoChoice = c.format == F::Unknown;
    resolveAutoChoice(src, c);
    if (c.format != F::Png && c.format != F::WebP) c.options.effort = image::PhotoEffort::Balanced;
    if (c.format == F::Tiff && src != F::Tiff) return {{}, routeCaption(src, c), u"TIFF 仅用于多页图片无损压缩，普通照片请改选 PNG、WebP 或 JPEG"_s, {}, false};
    return finishPhotoPlan(src, c, autoChoice, true, {});
}

QJsonObject PhotoCompression::toJson() const {
    QJsonObject json{{u"version"_s, options.advanced() ? 2 : 1}, {u"format"_s, idFor(format)}, {u"jpegPreset"_s, int(jpegPreset)}};
    if (format != F::Unknown) {
        json[u"lossless"_s] = lossless;
        if (!lossless) json[u"quality"_s] = quality;
        if (format == F::Jpeg) json[u"matte"_s] = qint64(matte);
    }
    options.write(json);
    return json;
}

std::optional<PhotoCompression> PhotoCompression::fromJson(const QJsonObject &j) {
    const int ver = j[u"version"_s].toInt(), tier = j[u"jpegPreset"_s].toInt(-1);
    if ((ver != 1 && ver != 2) || tier < 0 || tier > int(image::Preset::Compact)) return {};
    PhotoCompression out; out.jpegPreset = image::Preset(tier);
    bool known = false;
    for (const auto &e : outputs) if (j[u"format"_s].toString() == QLatin1String(e.id)) { out.format = e.format; known = true; break; }
    const auto opt = image::PhotoOptions::read(j);
    if (!known || !opt || !opt->validFor(out.format)) return {};
    out.options = *opt;
    if (out.format == F::Unknown) return out;
    if (!j[u"lossless"_s].isBool()) return {};
    out.lossless = j[u"lossless"_s].toBool();
    if ((out.format == F::Jpeg && out.lossless) || ((out.format == F::Png || out.format == F::Tiff) && !out.lossless)) return {};
    if (!out.lossless && ((out.quality = j[u"quality"_s].toInt()) < 1 || out.quality > 100)) return {};
    if (out.format == F::Jpeg) {
        const auto m = j[u"matte"_s].toInteger(-1);
        if (m != 0 && m != kWhite && m != kBlack) return {};
        out.matte = quint32(m);
    }
    return out;
}

PhotoSettingsFields::PhotoSettingsFields(QWidget *owner, const char *prefix, bool explicitFormats)
    : QWidget(owner), explicitFormats(explicitFormats) {
    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(appearance::space::small);

    const auto field = [&](const char *suffix, int minChars = 7) {
        auto *box = new QComboBox;
        box->setObjectName(QLatin1String(prefix) + QLatin1String(suffix));
        box->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        box->setMinimumContentsLength(minChars);
        box->setMinimumWidth(124);
        appearance::setField(*box);
        return box;
    };

    primaryCard = new appearance::SettingsCard({}, this);
    primaryCard->setRowPadding(12, 8);

    format = field("PhotoFormat");
    for (const auto &o : outputs) format->addItem(QString::fromUtf8(o.label), int(o.format));
    jpeg = field("ImagePreset");
    jpeg->addItem(u"高画质"_s, int(image::Preset::High));
    jpeg->addItem(u"均衡"_s, int(image::Preset::Balanced));
    jpeg->addItem(u"高压缩"_s, int(image::Preset::Compact));
    jpeg->setCurrentIndex(1);
    jpeg->setToolTip(u"只影响按原图推荐时的 JPEG 压缩，不影响无损输出。"_s);
    mode = field("PhotoMode");
    quality = new QSpinBox;
    quality->setObjectName(QLatin1String(prefix) + QLatin1String("PhotoQuality"));
    quality->setRange(1, 100);
    quality->setValue(85);
    quality->setMinimumWidth(96);
    quality->setToolTip(u"数值越高越偏向保留画质，文件通常也更大。"_s);
    appearance::setField(*quality);
    appearance::setTabularNumbers(*quality);
    matte = field("PhotoMatte", 8);
    matte->addItem(u"有透明区域时询问"_s, QVariant::fromValue(0u));
    matte->addItem(u"白色"_s, QVariant::fromValue(kWhite));
    matte->addItem(u"黑色"_s, QVariant::fromValue(kBlack));
    matte->setToolTip(u"只对含透明区域的图片生效。JPEG 不支持透明。"_s);

    formatRow = primaryCard->addRow(u"输出格式"_s, format);
    jpegRow = primaryCard->addRow(u"JPEG 画质"_s, jpeg);
    modeRow = primaryCard->addRow(u"压缩方式"_s, mode);
    qualityRow = primaryCard->addRow(u"有损画质"_s, quality);
    matteRow = primaryCard->addRow(u"透明底色"_s, matte);
    root->addWidget(primaryCard);

    advanced = new QToolButton(this);
    advanced->setObjectName(QLatin1String(prefix) + QLatin1String("PhotoAdvanced"));
    advanced->setProperty("psDisclosure", true);
    advanced->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    advanced->setArrowType(Qt::NoArrow);
    advanced->setAutoRaise(true);
    advanced->setCheckable(true);
    advanced->setText(u"高级设置"_s);
    advanced->setIconSize(QSize(14, 14));
    advanced->setFont(appearance::font(appearance::Type::Callout, advanced->font()));
    updateAdvancedIcon();
    root->addWidget(advanced, 0, Qt::AlignLeft);

    advancedCard = new appearance::SettingsCard({}, this);
    advancedCard->setRowPadding(12, 8);
    advancedBody = advancedCard;
    effort = field("PhotoEffort", 8);
    effort->addItem(u"优先速度"_s, int(image::PhotoEffort::Fast));
    effort->addItem(u"均衡（默认）"_s, int(image::PhotoEffort::Balanced));
    effort->addItem(u"优先更小文件"_s, int(image::PhotoEffort::Smaller));
    effort->setCurrentIndex(1);
    effort->setToolTip(u"适用于 PNG 和 WebP。更高力度会尝试更多压缩策略，但不保证每张图都更小。"_s);
    effortRow = advancedCard->addRow(u"压缩力度"_s, effort);

    longEdge = field("PhotoLongEdge", 8);
    longEdge->addItem(u"保留原尺寸"_s, 0);
    for (const int edge : {4096, 2560, 1920, 1280}) longEdge->addItem(QStringLiteral("长边最多 %1 像素").arg(edge), edge);
    longEdge->setToolTip(u"等比例缩小；比上限小的照片不会放大。"_s);
    advancedCard->addRow(u"输出尺寸"_s, longEdge);

    stripCapture = new QCheckBox(u"移除内嵌拍摄和定位信息"_s);
    stripCapture->setObjectName(QLatin1String(prefix) + QLatin1String("PhotoStripCapture"));
    stripCapture->setToolTip(u"输出不含 EXIF、定位、描述或内嵌缩略图，保留兼容的色彩配置；未勾选时保留拍摄 EXIF 信息（已旋转像素自动归正方向）。"_s);
    appearance::setField(*stripCapture);
    appearance::setToggleSwitch(*stripCapture);
    advancedCard->addFullRow(stripCapture);
    root->addWidget(advancedCard);

    formatRow->setVisible(explicitFormats);
    connect(format, &QComboBox::currentIndexChanged, this, [this] { formatsChanged(); });
    connect(mode, &QComboBox::currentIndexChanged, this, [this] { sync(); });
    connect(advanced, &QToolButton::toggled, this, [this](bool) {
        updateAdvancedIcon();
        sync();
    });
    connect(&appearance::ThemeBus::instance(), &appearance::ThemeBus::themeChanged, this, [this] {
        updateAdvancedIcon();
    });
    formatsChanged();
}

void PhotoSettingsFields::updateAdvancedIcon() {
    if (!advanced) return;
    advanced->setIcon(appearance::mutedIcon(advanced->isChecked() ? appearance::Glyph::ChevronDown : appearance::Glyph::ChevronRight));
}

void PhotoSettingsFields::formatsChanged() {
    const QSignalBlocker blocker(mode);
    const auto f = F(format->currentData().toInt());
    mode->clear();
    if (f != F::Jpeg) mode->addItem(u"无损"_s, true);
    if (f == F::Jpeg || f == F::WebP) mode->addItem(u"有损"_s, false);
    sync();
}

void PhotoSettingsFields::sync() {
    const auto f = F(format->currentData().toInt());
    formatRow->setVisible(explicitFormats);
    jpegRow->setVisible(f == F::Unknown);
    modeRow->setVisible(f != F::Unknown);
    qualityRow->setVisible(f != F::Unknown && !mode->currentData().toBool());
    matteRow->setVisible(f == F::Jpeg);
    const bool hasAdv = explicitFormats && f != F::Tiff;
    advanced->setVisible(hasAdv);
    advancedBody->setVisible(hasAdv && advanced->isChecked());
    effortRow->setVisible(f != F::Jpeg);
    if (primaryCard && primaryCard->cardFrame()) primaryCard->cardFrame()->update();
    if (advancedCard && advancedCard->cardFrame()) advancedCard->cardFrame()->update();
}

PhotoCompression PhotoSettingsFields::value() const {
    const auto f = F(format->currentData().toInt());
    image::PhotoOptions opt{};
    if (explicitFormats && f != F::Tiff) {
        if (f != F::Jpeg) opt.effort = image::PhotoEffort(effort->currentData().toInt());
        opt.longEdge = longEdge->currentData().toInt();
        opt.stripCapture = stripCapture->isChecked();
    }
    return {f, f != F::Unknown && mode->currentData().toBool(), quality->value(),
            f == F::Jpeg ? matte->currentData().toUInt() : 0, image::Preset(jpeg->currentData().toInt()), opt};
}

void PhotoSettingsFields::setValue(const PhotoCompression &s) {
    const auto pick = [](QComboBox *b, const QVariant &v) { if (const int i = b->findData(v); i >= 0) b->setCurrentIndex(i); };
    pick(format, int(s.format));
    if (s.format != F::Unknown) pick(mode, s.lossless);
    quality->setValue(s.quality); pick(matte, s.matte); pick(jpeg, int(s.jpegPreset));
    pick(effort, int(s.options.effort)); pick(longEdge, s.options.longEdge);
    stripCapture->setChecked(s.options.stripCapture); advanced->setChecked(s.options.advanced());
}
}

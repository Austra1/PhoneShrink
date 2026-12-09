#include "image/detail.h"
#include "image/photo.h"
#include "runtime/layout.h"
#include "runtime/local_path.h"
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QTemporaryDir>
#include <algorithm>
#include <utility>

namespace phoneshrink::image {
PhotoInfo structure(QByteArrayView);
using namespace detail;
namespace {
using namespace Qt::StringLiterals;
QString presetId(Preset p) {
    static constexpr const char *names[] = {"high", "balanced", "compact", "lossless"};
    return int(p) >= 0 && int(p) < 4 ? QLatin1String(names[int(p)]) : QString{};
}
QString statusId(Status s) {
    static constexpr const char *names[] = {"Verified", "Skipped", "Failed", "Cancelled"};
    return int(s) >= 0 && int(s) < 4 ? QLatin1String(names[int(s)]) : QString{};
}
} // namespace

Format sniffFormat(QByteArrayView v) {
    if (v.startsWith("\xff\xd8")) return Format::Jpeg;
    if (v.startsWith("\x89PNG\r\n\x1a\n")) return Format::Png;
    if (v.startsWith("GIF87a") || v.startsWith("GIF89a")) return Format::Gif;
    if (v.size() >= 12 && v.startsWith("RIFF") && v.sliced(8, 4) == "WEBP") return Format::WebP;
    if (v.startsWith("BM")) return Format::Bmp;
    if (v.startsWith(QByteArrayView("II\x2a\0", 4)) || v.startsWith(QByteArrayView("MM\0\x2a", 4)) ||
        v.startsWith(QByteArrayView("II\x2b\0", 4)) || v.startsWith(QByteArrayView("MM\0\x2b", 4)))
        return Format::Tiff;
    if (v.size() >= 16 && v.sliced(4, 4) == "ftyp" && be32(v, 0) >= 16) {
        bool heif = false;
        const auto end = std::min<qsizetype>(v.size(), be32(v, 0));
        for (qsizetype i = 8; i + 4 <= end; i += i == 8 ? 8 : 4) {
            const auto b = v.sliced(i, 4);
            if (b == "avif" || b == "avis") return Format::Avif;
            heif |= b == "heic" || b == "heix" || b == "hevc" || b == "hevx" ||
                    b == "heim" || b == "heis" || b == "hevm" || b == "hevs" ||
                    b == "mif1" || b == "msf1";
        }
        if (heif) return Format::Heif;
    }
    return Format::Unknown;
}

QString formatName(Format f) {
    static constexpr const char *names[] = {"Unknown", "JPEG", "PNG", "GIF", "WebP", "BMP", "TIFF", "HEIF", "AVIF", "DNG / RAW"};
    return int(f) >= 0 && int(f) < 10 ? QLatin1String(names[int(f)]) : u"Unknown"_s;
}
QString outputName(Format f) {
    return f == Format::Jpeg ? u"verified.jpg"_s : f == Format::Png ? u"verified.png"_s
         : f == Format::WebP ? u"verified.webp"_s : f == Format::Tiff ? u"verified.tiff"_s : QString{};
}

std::optional<Plan> makePlan(Format f, Preset p) {
    if (f == Format::Png && p == Preset::Lossless)
        return Plan{f, p, 1, 0, u"oxipng"_s, u"libpng"_s, Format::Unknown, {}, 0};
    if (f == Format::Jpeg) {
        const int q = p == Preset::High ? 92 : p == Preset::Balanced ? 85 : p == Preset::Compact ? 75 : 0;
        if (q) return Plan{f, p, 1, q, u"libjpeg-turbo"_s, u"libjpeg-turbo"_s, Format::Unknown, {}, 0};
    }
    return std::nullopt;
}

std::optional<Plan> makePhotoPlan(Format source, Format output, bool lossless, int quality, QStringList accommodations,
                                  quint32 matte, PhotoOptions options, std::optional<bool> skipIfLarger) {
    if (source == Format::Unknown || source == Format::Gif || outputName(output).isEmpty() ||
        (output == Format::Tiff && source != Format::Tiff) ||
        (lossless && output == Format::Jpeg) || (!lossless && (output == Format::Tiff || output == Format::Png)) ||
        (lossless ? quality != 0 : quality < 1 || quality > 100) ||
        (matte && (output != Format::Jpeg || (matte >> 24) != 255)) || accommodations.size() > 128 ||
        !options.validFor(output))
        return {};
    auto ordered = accommodations; ordered.removeDuplicates(); ordered.sort();
    if (ordered != accommodations) return {};
    const bool skipLarger = skipIfLarger.value_or(source == output && !options.stripCapture);
    if (options.advanced() && !options.editsContent() && source == Format::Png && output == Format::Png) {
        if (!accommodations.isEmpty()) return {};
        auto plan = *makePlan(Format::Png, Preset::Lossless);
        plan.ruleVersion = 3; plan.output = Format::Png; plan.options = options; plan.skipIfLarger = skipLarger;
        return plan;
    }
    return Plan{source, lossless ? Preset::Lossless : Preset::Balanced, options.advanced() ? 3 : 2, quality,
                u"photo-engine"_s, u"photo-engine"_s, output, std::move(accommodations), matte, options, skipLarger};
}

QJsonObject Plan::toJson() const {
    QJsonObject json{{u"format"_s, formatName(format)}, {u"preset"_s, presetId(preset)}, {u"ruleVersion"_s, ruleVersion},
                     {u"jpegQuality"_s, jpegQuality}, {u"backend"_s, backend}, {u"verifier"_s, verifier}};
    if (ruleVersion == 2 || ruleVersion == 3) {
        json[u"output"_s] = formatName(outputFormat());
        json[u"accommodations"_s] = QJsonArray::fromStringList(accommodations);
        json[u"matte"_s] = qint64(matte);
        if (ruleVersion == 3) options.write(json);
    }
    const bool defaultSkipLarger = (format == outputFormat() && !options.stripCapture);
    if (skipIfLarger != defaultSkipLarger) json[u"skipIfLarger"_s] = skipIfLarger;
    return json;
}

std::optional<Plan> Plan::fromJson(const QJsonObject &json) {
    const auto f = json[u"format"_s].toString(), p = json[u"preset"_s].toString();
    const int ver = json[u"ruleVersion"_s].toInt();
    if (json.contains(u"skipIfLarger"_s) && !json[u"skipIfLarger"_s].isBool()) return {};
    const std::optional<bool> skipLarger = json.contains(u"skipIfLarger"_s)
        ? std::optional<bool>{json[u"skipIfLarger"_s].toBool()} : std::nullopt;
    if (ver == 2 || ver == 3) {
        const auto fmtId = [](const QString &id) {
            for (auto fmt : {Format::Jpeg, Format::Png, Format::Bmp, Format::WebP, Format::Heif, Format::Avif, Format::Tiff, Format::Raw})
                if (formatName(fmt) == id) return fmt;
            return Format::Unknown;
        };
        QStringList losses;
        for (const auto &v : json[u"accommodations"_s].toArray()) if (v.isString()) losses << v.toString(); else return {};
        const auto options = PhotoOptions::read(json);
        if (!options || (ver == 3) != options->advanced()) return {};
        const auto plan = makePhotoPlan(fmtId(f), fmtId(json[u"output"_s].toString()), p == u"lossless",
            json[u"jpegQuality"_s].toInt(), losses, quint32(json[u"matte"_s].toInteger()), *options, skipLarger);
        return plan && plan->ruleVersion == ver ? plan : std::nullopt;
    }
    if (ver != 1) return {};
    const auto format = f == u"JPEG" ? Format::Jpeg : f == u"PNG" ? Format::Png : Format::Unknown;
    for (auto preset : {Preset::High, Preset::Balanced, Preset::Compact, Preset::Lossless}) {
        if (p != presetId(preset)) continue;
        if (auto plan = makePlan(format, preset); plan && plan->jpegQuality == json[u"jpegQuality"_s].toInt()) {
            if (skipLarger) plan->skipIfLarger = *skipLarger;
            return plan;
        }
    }
    return {};
}

QJsonObject Report::toJson() const {
    QJsonArray items;
    for (const auto &c : checks) items.append(QJsonObject{{u"id"_s, c.id}, {u"detail"_s, c.detail}, {u"passed"_s, c.passed}});
    QJsonObject json{{u"format"_s, formatName(format)}, {u"status"_s, statusId(status)}, {u"code"_s, code}, {u"detail"_s, detail},
                     {u"width"_s, dimensions.isValid() ? dimensions.width() : 0},
                     {u"height"_s, dimensions.isValid() ? dimensions.height() : 0}, {u"bitDepth"_s, bitDepth},
                     {u"sourceBytes"_s, sourceBytes}, {u"outputBytes"_s, outputBytes}, {u"checks"_s, items}};
    if (!sourceDescription.isEmpty()) json[u"sourceDescription"_s] = sourceDescription;
    if (!outputDescription.isEmpty()) json[u"outputDescription"_s] = outputDescription;
    if (!accommodations.isEmpty()) json[u"accommodations"_s] = QJsonArray::fromStringList(accommodations);
    return json;
}

Tools Tools::locate() {
    const auto path = runtime::installRoot();
    if (path.isEmpty()) return {};
    const QDir root(path);
    if (runtime::isPortable()) return {root.filePath(u"tools/oxipng.exe"_s)};
    const QDir imageBin(root.filePath(u".tools/bin/image"_s));
    for (const auto &sub : imageBin.entryList({u"oxipng*"_s}, QDir::Dirs, QDir::Name | QDir::Reversed))
        if (const auto exe = imageBin.filePath(sub + u"/oxipng.exe"_s); QFileInfo::exists(exe)) return {exe};
    return {root.filePath(u".tools/bin/image/oxipng-10.2.1-2/oxipng.exe"_s)};
}

Engine::Engine(Tools tools) : tools(std::move(tools)) {}

Issue detail::readFile(const QString &path, QByteArray &data, qint64 &bytes, const Cancel &cancel) {
    const auto cleaned = QDir::cleanPath(QFileInfo(path).absoluteFilePath());
    const auto apiPath = runtime::fileApiPath(cleaned);
    QFile f(apiPath);
    if (!QFileInfo(apiPath).isFile() || !f.open(QIODevice::ReadOnly)) return {u"file_read"_s, u"无法读取本地文件"_s};
    bytes = f.size();
    if (bytes > maxFileBytes) return skipped(u"file_limit"_s, u"文件超过 256 MiB 本地处理上限"_s);
    if (bytes <= 0) return {u"empty_file"_s, u"本地文件为空"_s};
    data.resizeForOverwrite(bytes);
    for (qint64 off = 0; off < bytes && !cancel.load(); ) {
        const auto n = f.read(data.data() + off, std::min<qint64>(bytes - off, 1024 * 1024));
        if (n <= 0) return {u"file_read"_s, u"未能完整读取本地文件"_s};
        off += n;
    }
    return {};
}

Result Engine::compress(const QString &source, const Plan &plan, const QString &workDirectory,
                        const Cancel &cancel) const {
    Result result;
    auto &report = result.report;
    auto finish = [&](Issue issue) {
        if (cancel.load()) { report.status = Status::Cancelled; report.code = u"cancelled"_s; report.detail = u"已取消图片压缩"_s; }
        else {
            report.status = issue.skip ? Status::Skipped : Status::Failed;
            report.code = std::move(issue.code); report.detail = std::move(issue.detail);
            report.checks.push_back({report.code, report.detail, false});
        }
        return std::move(result);
    };
    if (cancel.load()) return finish({});
    if (plan.ruleVersion < 1 || plan.ruleVersion > 3 || outputName(plan.outputFormat()).isEmpty())
        return finish({u"plan_mismatch"_s, u"当前图片规则或参数无效；请重新确认任务"_s});

    QByteArray input;
    if (const auto rd = readFile(source, input, report.sourceBytes, cancel); rd || cancel.load()) return finish(rd);
    report.format = sniffFormat(input);
    const bool rawMatch = plan.ruleVersion != 1 && plan.format == Format::Raw &&
                          (report.format == Format::Tiff || report.format == Format::Unknown);
    if (report.format != plan.format && !rawMatch)
        return finish(skipped(u"format_mismatch"_s, u"实际格式 %1 与原文件名对应的 %2 不符"_s
                              .arg(formatName(report.format), formatName(plan.format))));
    passed(report, u"signature"_s, u"文件签名与格式相符"_s);

    const auto absDir = QDir::cleanPath(QFileInfo(workDirectory).absoluteFilePath());
    const auto canon = QFileInfo(runtime::fileApiPath(absDir)).canonicalFilePath();
    const auto directory = canon.isEmpty() ? absDir : canon;
    if (workDirectory.isEmpty() || directory.isEmpty() || !QFileInfo(runtime::fileApiPath(directory)).isDir())
        return finish({u"work_directory"_s, u"任务工作目录不存在"_s});
    const QDir work(directory);
    const auto name = outputName(plan.outputFormat());
    const auto target = work.filePath(name);
    if (const QFileInfo ex(runtime::fileApiPath(target)); ex.exists() || ex.isSymLink())
        return finish({u"output_exists"_s, u"工作目录已有成品，未覆盖"_s});

    QTemporaryDir scratch(work.filePath(u"image-XXXXXX"_s));
    if (!scratch.isValid()) return finish({u"work_directory"_s, u"无法创建图片任务临时目录"_s});
    const auto candidate = scratch.filePath(name);
    const bool directOxipng = plan.optimizesPng() ||
        (plan.format == Format::Png && plan.outputFormat() == Format::Png &&
         plan.preset == Preset::Lossless && plan.options.longEdge == 0 && plan.options.stripCapture &&
         structure(input).orientation == 1);
    if (directOxipng && !plan.accommodations.isEmpty()) report.accommodations = plan.accommodations;
    const auto issue = directOxipng
        ? compressPng(input, tools, scratch.path(), candidate, report, cancel,
                      plan.options.effort, plan.options.stripCapture)
        : plan.ruleVersion != 1 ? compressPhoto(input, plan, candidate, report, cancel, false)
                                : compressJpeg(input, plan, candidate, report, cancel, false);
    if (issue || cancel.load()) return finish(issue);

    if (report.outputBytes <= 0) return finish({u"missing_output"_s, u"没有可用的成品"_s});
    if (plan.skipIfLarger && report.outputBytes >= report.sourceBytes)
        return finish(skipped(u"no_savings"_s, u"成品不比原图小"_s));
    if (plan.options.effort != PhotoEffort::Balanced)
        passed(report, u"photo_effort"_s, plan.options.effort == PhotoEffort::Fast ? u"压缩力度：优先速度"_s : u"压缩力度：优先更小文件"_s);
    passed(report, u"size"_s, report.outputBytes < report.sourceBytes ? u"成品严格小于原图"_s : u"已完成跨格式或元数据剥离转换"_s);
    if (!QFile::rename(runtime::fileApiPath(candidate), runtime::fileApiPath(target))) return finish({u"publish"_s, u"无法落盘成品"_s});
    if (cancel.load()) { QFile::remove(runtime::fileApiPath(target)); return finish({}); }
    report.status = Status::Verified; report.code = u"verified"_s; report.detail = u"本地图片压缩完成"_s;
    result.path = target;
    return result;
}
} // namespace phoneshrink::image

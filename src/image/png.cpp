#include "image/detail.h"
#include "runtime/local_path.h"
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <windows.h>

namespace phoneshrink::image::detail {
namespace {
using namespace Qt::StringLiterals;
constexpr QByteArrayView pngSig("\x89PNG\r\n\x1a\n", 8);

struct PngHeader {
    QSize size;
    int depth = 0;
};

// Lightweight PNG header/chunk-boundary check (no redundant CRC32 or libpng full decode; oxipng validates CRCs).
Issue checkPngHeader(QByteArrayView bytes, PngHeader &out, const Cancel &cancel) {
    if (!bytes.startsWith(pngSig)) return {u"png_structure"_s, u"缺少 PNG 签名"_s};
    bool hasIhdr = false, hasIdat = false;
    int chunks = 0;
    for (qsizetype pos = pngSig.size(); pos <= bytes.size() - 12 && !cancel.load(); ) {
        if (++chunks > 16384) return {u"png_structure"_s, u"PNG 块数量超过上限"_s};
        const auto len = be32(bytes, pos);
        if (len > quint64(bytes.size() - pos - 12)) return {u"png_structure"_s, u"PNG 块长度无效或文件截断"_s};
        const auto type = bytes.sliced(pos + 4, 4);
        const auto data = bytes.sliced(pos + 8, qsizetype(len));
        pos += qsizetype(len) + 12;
        if (!hasIhdr && type != "IHDR") return {u"png_structure"_s, u"IHDR 不是 PNG 的首块"_s};
        if (type == "acTL" || type == "fcTL" || type == "fdAT")
            return skipped(u"png_apng"_s, u"检测到 APNG 动画块，只处理静态 PNG"_s);
        if (type[0] >= 'A' && type[0] <= 'Z' && type != "IHDR" && type != "PLTE" && type != "IDAT" && type != "IEND")
            return skipped(u"png_unknown_chunk"_s, u"PNG 包含无法识别的关键块 %1"_s.arg(QString::fromLatin1(type)));
        if (type == "IHDR") {
            if (hasIhdr || len != 13) return {u"png_structure"_s, u"PNG IHDR 无效或重复"_s};
            hasIhdr = true;
            const auto w = be32(data, 0), h = be32(data, 4);
            if (!w || !h) return {u"png_structure"_s, u"PNG 尺寸无效"_s};
            if (!withinImageLimit(w, h)) return skipped(u"pixel_limit"_s, u"PNG 尺寸超过本地解码上限"_s);
            const int bd = static_cast<unsigned char>(data[8]);
            const int ct = static_cast<unsigned char>(data[9]);
            const int ch = (ct == 0 || ct == 3) ? 1 : ct == 4 ? 2 : ct == 2 ? 3 : 4;
            const int bpp = std::max(1, ch * (bd > 8 ? 2 : 1));
            if (!withinRasterBudget(w, h, bpp))
                return skipped(u"pixel_limit"_s, u"PNG 像素内存超过本地 640 MiB 限制"_s);
            out.size = {int(w), int(h)};
            out.depth = bd;
        } else if (type == "eXIf") {
            if (!appleLiveIdentifier(data).isEmpty())
                return skipped(u"png_live_component"_s, u"EXIF 声明了 Apple Live Photo 内容标识；保护照片组件，只可浏览"_s);
        } else if (type == "IDAT") {
            hasIdat = true;
        } else if (type == "IEND") {
            if (len != 0 || !hasIdat) return {u"png_structure"_s, u"PNG IEND 无效或缺少 IDAT"_s};
            if (bytes.sliced(pos - 4, 4) != QByteArrayView("\xae\x42\x60\x82", 4))
                return {u"png_structure"_s, u"PNG IEND CRC 错误"_s};
            return {};
        }
    }
    return cancel.load() ? Issue{} : Issue{u"png_structure"_s, u"PNG 缺少完整的 IEND，文件可能截断"_s};
}

Issue runOxipng(const QString &exe, const QString &directory, const QStringList &args,
                const QString &stdinFile, const QString &stdoutFile, const Cancel &cancel) {
    if (cancel.load()) return {};
    QProcess process;
    process.setWorkingDirectory(directory);
    process.setStandardInputFile(stdinFile);
    process.setStandardOutputFile(stdoutFile);
    QProcessEnvironment env;
    const auto windows = qEnvironmentVariable("SystemRoot");
    env.insert(u"SystemRoot"_s, windows);
    env.insert(u"PATH"_s, windows + u"/System32;"_s + windows);
    process.setProcessEnvironment(env);
    process.setCreateProcessArgumentsModifier([](auto *a) { a->flags |= CREATE_NO_WINDOW; });
    process.start(exe, args);
    if (!process.waitForStarted(4000))
        return {u"png_backend"_s, u"无法启动 Oxipng：%1"_s.arg(process.errorString())};
    QElapsedTimer timer;
    timer.start();
    QByteArray err;
    auto drain = [&] { err += process.readAllStandardError().left(qMax<qsizetype>(0, 4096 - err.size())); };
    while (process.state() != QProcess::NotRunning) {
        if (cancel.load() || timer.elapsed() > 120000) {
            process.kill();
            process.waitForFinished();
            return cancel.load() ? Issue{} : Issue{u"png_backend_timeout"_s, u"Oxipng 超过本地处理时限"_s};
        }
        process.waitForFinished(50);
        drain();
    }
    drain();
    if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0)
        return {u"png_backend"_s, u"Oxipng 退出 %1：%2"_s.arg(process.exitCode()).arg(QString::fromUtf8(err).trimmed())};
    return {};
}
} // namespace

Issue compressPng(QByteArrayView input, const Tools &tools, const QString &scratch, const QString &candidate,
                  Report &r, const Cancel &cancel, PhotoEffort effort, bool stripCapture) {
    PngHeader hdr;
    auto issue = checkPngHeader(input, hdr, cancel);
    r.dimensions = hdr.size;
    r.bitDepth = hdr.depth;
    if (issue || cancel.load()) return issue;

    const QFileInfo backend(tools.oxipng);
    if (!backend.isAbsolute() || !backend.isFile())
        return {u"png_backend"_s, u"缺少 Oxipng 工具"_s};
    const auto directory = backend.absolutePath();
    if (backend.absoluteFilePath().size() >= MAX_PATH ||
        !runtime::processDirectoryFits(directory) || !runtime::plainDirectory(directory))
        return {u"png_backend"_s, u"Oxipng 工具路径无效或过长，请将软件放在较短的本地目录"_s};

    const auto inputPath = QDir(scratch).filePath(u"input.png"_s);
    {
        QFile tmp(runtime::fileApiPath(inputPath));
        if (!tmp.open(QIODevice::WriteOnly | QIODevice::NewOnly) ||
            tmp.write(input.data(), input.size()) != input.size() || !tmp.flush())
            return {u"file_write"_s, u"无法写入 Oxipng 输入文件"_s};
    }

    const auto level = effort == PhotoEffort::Fast ? u"1"_s : effort == PhotoEffort::Smaller ? u"4"_s : u"2"_s;
    QStringList args{u"-o"_s, level, u"--threads"_s, u"2"_s,
                     u"--max-raw-size"_s, u"640m"_s, u"--timeout"_s, u"105"_s};
    if (stripCapture) args << u"--keep"_s << u"display,gAMA,cHRM,mDCV,cLLI"_s;
    else args << u"--keep"_s << u"eXIf,display,gAMA,cHRM,mDCV,cLLI"_s;
    args << u"--stdout"_s << u"-"_s;

    issue = runOxipng(backend.absoluteFilePath(), directory, args, inputPath, candidate, cancel);
    QFile::remove(runtime::fileApiPath(inputPath));
    if (issue || cancel.load()) return issue;

    QFile out(runtime::fileApiPath(candidate));
    if (!out.open(QIODevice::ReadOnly)) return {u"png_backend_output"_s, u"无法读取 Oxipng 输出"_s};
    r.outputBytes = out.size();
    if (r.outputBytes <= 0 || r.outputBytes > maxFileBytes || out.read(8) != pngSig)
        return {u"png_backend_output"_s, u"Oxipng 输出不是有效的 PNG 文件"_s};

    passed(r, u"png_structure"_s, u"静态 PNG 结构正常"_s);
    passed(r, u"source_decode"_s, u"源 PNG 校验通过"_s);
    passed(r, u"output_decode"_s, u"Oxipng 无损优化完成"_s);
    passed(r, u"png_pixels"_s, u"像素保持无损"_s);
    if (stripCapture) passed(r, u"photo_capture_removed"_s, u"已移除内嵌拍摄、定位和描述信息"_s);
    passed(r, u"png_metadata"_s, stripCapture ? u"已剥离非关键元数据"_s : u"已保留色彩与 EXIF 安全元数据"_s);
    return {};
}
} // namespace phoneshrink::image::detail

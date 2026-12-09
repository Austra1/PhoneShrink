# PhoneShrink 的授权范围 / License scope

PhoneShrink 的项目自有代码、脚本、文档和原创资源，以自由软件基金会发布的 **GNU 通用公共许可证第 3 版或任何后续版本（GPL-3.0-or-later）** 授权。许可全文见 [LICENSE](LICENSE)。

This grant covers the project's original code, scripts, documentation and artwork, including the Windows application, the thumbnail-decoder source and the Android-side helper source. It does not replace the licenses of third-party components, bundled libraries or upstream code.

## 发布包中的组件

- **PhoneShrink.exe**：项目的 Windows 主程序。Qt 动态库及插件按其随附 LGPL-3.0 和第三方声明分发，用户可自由替换为 ABI 兼容版本。
- **phoneshrink-thumb.exe**：项目的缩略图辅助程序，源码为 `src/catalog/thumb_decode.c`，链接上游 GPL 版 FFmpeg 库；对应源码包同时提供本程序源码、相关依赖和构建配方。
- **FFmpeg / FFprobe / FFplay、ADB、Oxipng、图像编解码库及其他组件**：适用各自许可证；原始许可与清单见便携包 `licenses/` 目录及 `THIRD_PARTY_NOTICES.md`。
- **tools/phoneshrink-replace-{aarch64,armv7a,x86_64}**：项目的 Android 免 Root 原位替换辅助程序（分别对应 `arm64-v8a`、`armeabi-v7a`、`x86_64` 设备），源码为 `src/phone/replace_in_place.c`（GPL-3.0-or-later），静态链接 `musl`（MIT）并以 Zig 0.15.2 交叉编译；对应声明见 `licenses/android-helper/`。

## 对应源码与三年书面提供声明（GPLv3 §6(b) / LGPLv3 Written Offer）

分发 Windows 便携包（`PhoneShrink-<version>-win-x64.zip`）时，在同一发布页同步提供配对的 **`PhoneShrink-<version>-corresponding-source.zip`**。仓库源码或 GitHub 自动生成的 Source code 压缩包不替代该附件，因为它们不包含完整的随包第三方源码和构建输入。

`corresponding-source.zip` 直接内嵌本项目全部源码、脱敏构建配置、全部自编译上游源码（`FFmpeg`、`libvpl`、`AMF`、`nv-codec-headers`、`libheif`）以及核心 GPL/LGPL 依赖源码（`x264`、`jbigkit`、`libde265`、`libraw`）；其余标准 MSYS2 UCRT64 运行库与 Oxipng Rust crate 在 `third-party-sources.tsv` 中按 SHA-256 锁定并提供自动化拉取与校验脚本 `fetch-third-party-sources.ps1`。

**书面对应源码提供承诺（自发布之日起不少于三年）**：依据 GNU GPL v3 第 6(b) 条与 GNU LGPL v2.1 / v3 相关条款，若本版本发布后上述任意外部上游源码镜像（如 MSYS2 归档）发生轮换或无法访问，项目维护者承诺在自本版本最后一次分发之日起**至少三年（3 年）内**，向任何持有本便携包的第三方免费提供与 `third-party-sources.tsv` 中 SHA-256 完全一致的完整对应机器可读源码（仅在确需物理介质邮寄时收取不超过实际制作与邮寄成本的费用）。如需获取对应版本完整源码镜像，请在项目 GitHub 仓库提交 Issue 或查阅同版本 Release 页面说明。

> **Written Offer for Corresponding Source (Valid for at least 3 years)**: Pursuant to GNU GPLv3 §6(b) and applicable GNU LGPLv2.1/v3 terms, if any external upstream source archive listed in `third-party-sources.tsv` becomes unavailable from its upstream mirror, the project maintainers offer to provide any third party with the complete corresponding machine-readable source code matching the locked SHA-256 hashes for at least three (3) years from our last distribution of this release, free of charge via electronic download (or for no more than the reasonable cost of physically performing source distribution), upon request via the project's GitHub Issues or Release page.

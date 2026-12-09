# 随包第三方组件声明（PhoneShrink {{VERSION}}）

本便携包包含 PhoneShrink 自有程序以及随包分发的第三方开源组件。各组件版本、许可与源码出处见 `licenses/components.tsv`、`licenses/binary-manifest.csv` 及 `licenses/` 目录。Microsoft Windows 系统 DLL、手机 USB 驱动与显卡驱动不随包分发。

- **Qt 6（Core / Gui / Network / Widgets 与 Windows 平台/图像插件）**：动态链接分发，遵循 **LGPL-3.0-only**（内嵌第三方说明见 `licenses/qt6-base/`）。用户可使用 ABI 兼容的自编 Qt 6 动态库及插件替换本包内对应文件，本程序不包含签名锁定或完整性校验限制。
- **FFmpeg / FFprobe / FFplay**：标准上游共享库构建（GPL-2.0-or-later，未启用 `nonfree`），启用 `libx264`、`libdav1d`、`zlib`、`bzlib`、`iconv`、NVENC、Intel QSV（`libvpl`）、AMD AMF 与 SDL2 播放。`phoneshrink-thumb.exe` 链接同一组 FFmpeg 共享库。
- **图像编解码库**：`libjpeg-turbo`、`libpng`、`libwebp`、`libtiff`（含 `jbigkit` / `lerc` / `libdeflate` / `xz`）、`libheif`（纯解码版：`libde265` + `dav1d`）、`LibRaw`、`Little CMS 2`、`zlib` 及 `oxipng`（含所依赖 Rust crate 声明，见 `licenses/oxipng/`），均按各自开源协议分发。
- **Android Platform-Tools（ADB `37.0.3-16887417`）**：官方 Google Windows `adb.exe`、`AdbWinApi.dll`、`AdbWinUsbApi.dll`，遵循 **Apache-2.0** 与静态链接的 `libusb` **LGPL-2.1-or-later** 等上游声明（完整上游声明与第三方许可文本见 `licenses/android-platform-tools/NOTICE.txt`）。
- **Android 免 Root 辅助程序运行时（`tools/phoneshrink-replace-aarch64` / `tools/phoneshrink-replace-armv7a` / `tools/phoneshrink-replace-x86_64`）**：项目自有 C 源码以 GPL-3.0-or-later 授权，使用 Zig 0.15.2 静态链接 **musl**（**MIT**）交叉编译为 `aarch64`、`armv7a`、`x86_64` 三架构可执行文件，许可声明见 `licenses/android-helper/musl-COPYRIGHT.txt` 与 `licenses/android-helper/zig-LICENSE.txt`。
- **SQLite & MinGW-w64 / GCC 运行时库**：SQLite 属公有领域；MinGW-w64 / GCC 运行库遵循 GPL-3.0-or-later with GCC Runtime Library Exception 3.1。
- **Lucide Icons（`lucide-static@1.89.0`）**：界面矢量图标（55 个上游 SVG 经 `scripts/generate-glyphs.py` 编译为构建期矢量路径数据 `src/ui/appearance/glyph_data.inl`，无新增运行时 DLL），遵循 **ISC License**（其中源自 Feather 的图标同时附带 **MIT License** 声明），来源与校验记录见 `third_party/lucide-icons/PROVENANCE.json`，完整许可文本见下文。
- **Inter 字体（`4.1` / `Version 4.001;git-66647c0bb`）**：界面拉丁文与等宽数字字体（`Inter-Regular.ttf` 400、`Inter-Medium.ttf` 500、`Inter-SemiBold.ttf` 600，经 `src/ui/appearance/fonts/fonts.qrc` 内嵌于程序资源），遵循 **SIL Open Font License 1.1（OFL-1.1）**，来源与校验记录见 `third_party/fonts-inter/PROVENANCE.json`，完整许可文本见下文。
- Portions of this software are copyright © The FreeType Project (www.freetype.org). All rights reserved.

**对应源码**：同发布页提供 `PhoneShrink-{{VERSION}}-corresponding-source.zip`（直接内嵌本项目源码、自编译上游源码 `FFmpeg`/`libheif`/`libvpl`/`AMF`/`nv-codec-headers` 与核心 GPL/LGPL 依赖源码 `x264`/`jbigkit`/`libde265`/`libraw`，并对标准 MSYS2 运行库与 Rust crate 提供 SHA-256 锁定清单 `third-party-sources.tsv` 与 3 年书面源码提供承诺，详见 `LICENSE_SCOPE.md`）。转发二进制包时，请一并保持许可文本与对应源码的可获取性，并独立核查目标地区关于 H.264 / HEVC 等编解码器的专利合规要求。

---

## 内嵌界面图标与字体完整许可文本

### 1. Lucide Icons（`lucide-static@1.89.0` — ISC / MIT）

- **项目主页**：https://lucide.dev/
- **上游来源**：https://cdn.jsdelivr.net/npm/lucide-static@1.89.0/
- **版本与范围**：`lucide-static@1.89.0`（精选 55 个上游 SVG，完整逐文件 SHA-256 见 `third_party/lucide-icons/PROVENANCE.json`）
- **上游许可文件**：`third_party/lucide-icons/LICENSE`（SHA-256: `b495047bd93a9b06913511076f504daba17d5bbeb3e0650f3bb53a4220329c57`）

```text
ISC License

Copyright (c) 2026 Lucide Icons and Contributors

Permission to use, copy, modify, and/or distribute this software for any
purpose with or without fee is hereby granted, provided that the above
copyright notice and this permission notice appear in all copies.

THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.

---

The following Lucide icons are derived from the Feather project:

airplay, alert-circle, alert-octagon, alert-triangle, aperture, arrow-down-circle, arrow-down-left, arrow-down-right, arrow-down, arrow-left-circle, arrow-left, arrow-right-circle, arrow-right, arrow-up-circle, arrow-up-left, arrow-up-right, arrow-up, at-sign, calendar, cast, check, chevron-down, chevron-left, chevron-right, chevron-up, chevrons-down, chevrons-left, chevrons-right, chevrons-up, circle, clipboard, clock, code, columns, command, compass, corner-down-left, corner-down-right, corner-left-down, corner-left-up, corner-right-down, corner-right-up, corner-up-left, corner-up-right, crosshair, database, divide-circle, divide-square, dollar-sign, download, external-link, feather, frown, hash, headphones, help-circle, info, italic, key, layout, life-buoy, link-2, link, loader, lock, log-in, log-out, maximize, meh, minimize, minimize-2, minus-circle, minus-square, minus, monitor, moon, more-horizontal, more-vertical, move, music, navigation-2, navigation, octagon, pause-circle, percent, plus-circle, plus-square, plus, power, radio, rss, search, server, share, shopping-bag, sidebar, smartphone, smile, square, table-2, tablet, target, terminal, trash-2, trash, triangle, tv, type, upload, x-circle, x-octagon, x-square, x, zoom-in, zoom-out

The MIT License (MIT) (for the icons listed above)

Copyright (c) 2013-present Cole Bemis

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

### 2. Inter Font（`4.1` / `Version 4.001;git-66647c0bb` — SIL Open Font License 1.1）

- **项目主页**：https://rsms.me/inter/
- **版本**：`4.1`（`Version 4.001;git-66647c0bb`，Google Fonts v21 静态 TTF）
- **上游许可来源**：https://cdn.jsdelivr.net/npm/inter-ui@4.1.1/LICENSE.txt（本地副本 `third_party/fonts-inter/OFL.txt`，SHA-256: `cc36dd53b88f8c7f138b9708e0c4b598816e4e52c7e252859e67e1e7edbcf117`）
- **内嵌字体文件与校验（`third_party/fonts-inter/PROVENANCE.json`）**：
  - `Inter-Regular.ttf`（字重 400，324,820 字节，SHA-256: `1b08e7fc267a5c7e1d614100f604b83e7e8a0be241f0f288faa2b3ac93a683ba`）：https://fonts.gstatic.com/s/inter/v21/UcCO3FwrK3iLTeHuS_nVMrMxCp50SjIw2boKoduKmMEVuLyfMZg.ttf
  - `Inter-Medium.ttf`（字重 500，325,304 字节，SHA-256: `8c883f63b2c4157d997319f2c8bc6995ed4357ef371940d31ca159004a4aae63`）：https://fonts.gstatic.com/s/inter/v21/UcCO3FwrK3iLTeHuS_nVMrMxCp50SjIw2boKoduKmMEVuI6fMZg.ttf
  - `Inter-SemiBold.ttf`（字重 600，326,048 字节，SHA-256: `e7a1aaf7eda9f2fad4131725fa556265ec75ca7b2d756260173a040363e8d4f7`）：https://fonts.gstatic.com/s/inter/v21/UcCO3FwrK3iLTeHuS_nVMrMxCp50SjIw2boKoduKmMEVuGKYMZg.ttf

```text
Copyright (c) 2016-2018 The Inter Project Authors (me@rsms.me)

This Font Software is licensed under the SIL Open Font License, Version 1.1.
This license is copied below, and is also available with a FAQ at:
http://scripts.sil.org/OFL

-----------------------------------------------------------
SIL OPEN FONT LICENSE Version 1.1 - 26 February 2007
-----------------------------------------------------------

PREAMBLE
The goals of the Open Font License (OFL) are to stimulate worldwide
development of collaborative font projects, to support the font creation
efforts of academic and linguistic communities, and to provide a free and
open framework in which fonts may be shared and improved in partnership
with others.

The OFL allows the licensed fonts to be used, studied, modified and
redistributed freely as long as they are not sold by themselves. The
fonts, including any derivative works, can be bundled, embedded,
redistributed and/or sold with any software provided that any reserved
names are not used by derivative works. The fonts and derivatives,
however, cannot be released under any other type of license. The
requirement for fonts to remain under this license does not apply
to any document created using the fonts or their derivatives.

DEFINITIONS
"Font Software" refers to the set of files released by the Copyright
Holder(s) under this license and clearly marked as such. This may
include source files, build scripts and documentation.

"Reserved Font Name" refers to any names specified as such after the
copyright statement(s).

"Original Version" refers to the collection of Font Software components as
distributed by the Copyright Holder(s).

"Modified Version" refers to any derivative made by adding to, deleting,
or substituting -- in part or in whole -- any of the components of the
Original Version, by changing formats or by porting the Font Software to a
new environment.

"Author" refers to any designer, engineer, programmer, technical
writer or other person who contributed to the Font Software.

PERMISSION AND CONDITIONS
Permission is hereby granted, free of charge, to any person obtaining
a copy of the Font Software, to use, study, copy, merge, embed, modify,
redistribute, and sell modified and unmodified copies of the Font
Software, subject to the following conditions:

1) Neither the Font Software nor any of its individual components,
in Original or Modified Versions, may be sold by itself.

2) Original or Modified Versions of the Font Software may be bundled,
redistributed and/or sold with any software, provided that each copy
contains the above copyright notice and this license. These can be
included either as stand-alone text files, human-readable headers or
in the appropriate machine-readable metadata fields within text or
binary files as long as those fields can be easily viewed by the user.

3) No Modified Version of the Font Software may use the Reserved Font
Name(s) unless explicit written permission is granted by the corresponding
Copyright Holder. This restriction only applies to the primary font name as
presented to the users.

4) The name(s) of the Copyright Holder(s) or the Author(s) of the Font
Software shall not be used to promote, endorse or advertise any
Modified Version, except to acknowledge the contribution(s) of the
Copyright Holder(s) and the Author(s) or with their explicit written
permission.

5) The Font Software, modified or unmodified, in part or in whole,
must be distributed entirely under this license, and must not be
distributed under any other license. The requirement for fonts to
remain under this license does not apply to any document created
using the Font Software.

TERMINATION
This license becomes null and void if any of the above conditions are
not met.

DISCLAIMER
THE FONT SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO ANY WARRANTIES OF
MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT
OF COPYRIGHT, PATENT, TRADEMARK, OR OTHER RIGHT. IN NO EVENT SHALL THE
COPYRIGHT HOLDER BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY,
INCLUDING ANY GENERAL, SPECIAL, INDIRECT, INCIDENTAL, OR CONSEQUENTIAL
DAMAGES, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
FROM, OUT OF THE USE OR INABILITY TO USE THE FONT SOFTWARE OR FROM
OTHER DEALINGS IN THE FONT SOFTWARE.
```

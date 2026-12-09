# PhoneShrink

用 Windows 电脑直连安卓手机压缩视频和照片。

## 主要功能

- **直连手机浏览**：支持 USB 调试（ADB，推荐）与文件传输（MTP）两种连接方式。
- **视频压缩**：支持 NVIDIA / Intel / AMD 硬件加速与 CPU 编码，提供体积优先、均衡、画质优先预设及自定义参数。
- **照片压缩**：支持常见格式及 HEIF / AVIF / RAW 等主流手机照片压缩、分辨率调整与格式转换，自动保护动图和实况照片。
- **先试压再批量**：支持单条视频或照片快速试压对比画质与体积，确认满意后加入队列批量处理。
- **安全保存**：默认仅导出到电脑；也支持在手机原目录新建副本或原地替换原件，替换时默认在电脑保留原件备份。

## 快速上手

1. 前往 **Releases** 下载 `PhoneShrink-0.17.0-win-x64.zip`，解压后双击 `PhoneShrink.exe`。
2. 用数据线连接安卓手机并选择 ADB 或 MTP 模式。
3. 选择视频或照片，试压确认后加入队列开始压缩。

如需从源码自行编译，见 [构建指南](docs/BUILDING.md)。

## 开源许可

本项目采用 **GPL-3.0-or-later** 开源（详见 [LICENSE](LICENSE) 与 [LICENSE_SCOPE.md](LICENSE_SCOPE.md)），随包第三方组件声明见 [THIRD_PARTY_NOTICES.md](third_party/notices/THIRD_PARTY_NOTICES.md)。Release 页同步提供配对源码包 `*-corresponding-source.zip`。

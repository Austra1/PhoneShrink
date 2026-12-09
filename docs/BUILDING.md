# 从源码构建 PhoneShrink

本指南说明如何在 Windows 10/11 (x64) 上使用项目内隔离的 MSYS2 UCRT64 工具链从源码编译、测试与打包 PhoneShrink。

## 环境要求

- **工具链**：MSYS2 UCRT64（GCC C++20、CMake ≥ 3.22、Ninja）、PowerShell
- **核心库**：Qt 6（`Core`、`Gui`、`Network`、`Widgets`、`Concurrent`；测试另需 `Test`）、SQLite3、`libjpeg-turbo`、`libpng`、`zlib`、`libtiff`、`libwebp`、`libheif`（仅启用 `libde265` + `dav1d` 解码）、`LibRaw`、`lcms2`
- **外部工具**：上游 FFmpeg 共享库（`ffmpeg` / `ffprobe` / `ffplay`）、Google Android Platform-Tools（`adb`）、`oxipng`；重新交叉编译 Android 端静态助手时另需 Zig 0.15+

## 编译与测试

```powershell
. .\scripts\toolchain\msys-env.ps1
Enter-ProjectMsys

cmake -S . -B build/dev -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DBUILD_TESTING=ON
cmake --build build/dev --parallel
ctest --test-dir build/dev --output-on-failure -j 4
```

可选脚本：
- 构建上游共享库版 FFmpeg 与解码版 `libheif`：`scripts/toolchain/build-ffmpeg-shared.sh`、`scripts/toolchain/build-libheif-decoder.sh`
- 重新编译 Android 端静态助手：`powershell -NoProfile -ExecutionPolicy Bypass -File scripts/toolchain/build-phone.ps1`
- 重新生成应用图标 / 界面矢量图标：`python scripts/generate-icons.py`、`python scripts/generate-glyphs.py`

## 打包与验证便携版

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/release/build.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/release/verify.ps1 -ZipPath dist/0.17.0/PhoneShrink-0.17.0-win-x64.zip
```

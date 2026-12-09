# PhoneShrink 对应源码（Corresponding Source）

本压缩包提供对应版本 Windows 便携版的完整项目源码、自编译及核心 GPL/LGPL 依赖上游源码归档、第三方组件许可清单与可复现构建配方（详见 `PhoneShrink-0.17.0/docs/BUILDING.md`）。

如需按锁定 SHA-256 补齐外部上游源码归档（见 `third-party-sources.tsv`），解压后在 PowerShell 运行：

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\fetch-third-party-sources.ps1
```

仅下载指定归档时传入 `-Only '<相对文件名>'`。脚本会校验字节数与 SHA-256，不会静默覆盖校验失败的已有文件。

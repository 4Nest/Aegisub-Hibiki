# Aegisub Hibiki

基于 [arch1t3cht/Aegisub](https://github.com/arch1t3cht/Aegisub) 的个人自用分支，面向日常字幕压制、特效排版与外部 VFX 联动场景做了定向增强。

## 主要自用改动

- **视频预览**：虚拟补齐黑边（全局 + 单工程 `.ass` 自动记忆，兼容 16:9 / PGS 坐标）与 HDR BT.2390 色调映射。
- **高精度拾色器**：视频画布实时放大镜（方向键 `1px` 源像素微调、`Ctrl` 慢速阻尼、`C` 复制 `&HBBGGRR&`），双击编辑框 4 色 `AB` 按钮直入取色。
- **自由变换与绘图**：PS 风格自由变换、曲面弯折（Arch / Mesh Warp）、原生矢量图形绘制（含画布圆角调节）与矢量画笔。
- **音频与打轴辅助**：变速不变调（0.5×–2.0×）、声道监听矩阵（5.1 中置 FC / L-R 差信号）、人声滤波、线性/对数/Mel 频谱刻度与频谱叠加波形。
- **外部联动与 MCP**：可停靠外部联动工作台（Mocha Pro / Blender / After Effects / BAE 切片发送与 VSFilterMod `\1img` PNG 序列折叠回传）及原生本地 MCP / Bridge 网关。
- **独立配置隔离**：默认使用独立配置目录（`%APPDATA%\Aegisub-Hibiki`），与原版或其他 Aegisub 分支互不干扰；首选项改为按需懒加载。

## Windows 本地编译

需要 Visual Studio (MSVC x64)、Python 3、Meson、Ninja、CMake：

```powershell
meson setup build-win -Dbuildtype=release -Ddefault_library=static --force-fallback-for=zlib,harfbuzz,freetype2,fribidi -Dfallback_nasm=true
meson compile -C build-win
```

## 致谢

本项目基于开源 [Aegisub](https://github.com/TypesettingTools/Aegisub) 与 [arch1t3cht/Aegisub](https://github.com/arch1t3cht/Aegisub) 构建，遵循原 BSD-3-Clause 许可协议。

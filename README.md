# S9Dock

前行者 **EWEADN S9 Pro** 鼠标的 Windows 任务栏电量胶囊工具（C++ / Win32 / GDI+ 原生版）。

![任务栏电量胶囊预览](assets/preview.png)

## 功能特性

- **原生任务栏电量胶囊**：使用 Win32 + GDI+ 绘制，轻量常驻任务栏右侧；支持横向电池图标、液态水位进度填充、百分比数字显示，自适应浅色/深色任务栏与高 DPI 缩放。
- **HID 直连通信**：直接通过 USB HID Feature Report（`VID: 0x372E` / `PID: 0x1026`，`reportId = 3`）读取电量与性能档位；默认 60 秒轮询，并具备休眠保护避免无谓唤醒。
- **右键自绘菜单**：
  - 电量数值与进度条展示
  - **正常模式（1000Hz）/ 狂暴模式（8000Hz）** 一键切换（写后自动读回校验）
  - 立即刷新电量
  - 开机自启开关（写入/删除 `HKCU\Software\Microsoft\Windows\CurrentVersion\Run`）
  - 低电量提醒开关及阈值循环切换（`15%` / `20%` / `30%`）
  - 退出程序
- **低电量提示**：电量低于阈值时，胶囊自动变红预警并弹出自绘提示条。
- **全屏自动隐藏**：检测到全屏游戏或全屏视频时自动隐藏胶囊，退出后自动恢复。
- **稳定可靠**：单实例运行、任务栏重建自动重挂、多显示器变化重定位、设置持久化与日志自动轮转。

## 目录结构

```text
S9Dock/
├── .github/workflows/build.yml   # Windows CI 自动编译与 Release 发布
├── assets/preview.png            # 任务栏效果预览图
├── src/
│   ├── S9Dock.cpp                # 主程序源码（Win32 / GDI+ / HID）
│   ├── hidprobe.cpp              # HID 设备探测与协议验证小工具
│   ├── S9Dock.rc                 # 图标与版本信息资源脚本
│   └── S9Dock.ico                # 应用图标
├── build.bat                     # 一键编译脚本（支持 MSVC / MinGW-w64）
├── .gitignore
├── LICENSE
└── README.md
```

## 编译方法

在仓库根目录运行 `build.bat`（脚本会自动识别 MSVC 或 MinGW-w64）：

- **MSVC**：在 *x64 Native Tools Command Prompt for VS* 中执行：
  ```bat
  build.bat
  ```
- **MinGW-w64**：确保 `g++` 与 `windres` 已加入 `PATH`，直接执行：
  ```bat
  build.bat
  ```

编译产物位于 `build\` 目录：
- `build\S9Dock.exe`：主程序
- `build\hidprobe.exe`：HID 设备探测工具（控制台）

> 你也可以在推送 `v*` 标签后由 GitHub Actions 自动编译并发布 Windows x64 可执行文件。

## 使用说明

- 双击 `S9Dock.exe` 即可在任务栏右侧显示鼠标电量胶囊。
- 右键点击胶囊打开设置与模式切换菜单。
- 支持的命令行参数：
  - `--startup`：开机自启模式（延迟显示，避免登录阶段争抢）
  - `--test-toast`：启动时立即弹出一次低电量提示条预览
- 配置文件与运行日志路径（自动创建）：
  - `%APPDATA%\S9 Dock\settings.json`
  - `%APPDATA%\S9 Dock\error.log`（超过 256 KB 自动轮转为 `error.log.bak`）

## 免责声明

本项目为非官方开源社区工具，仅用于个人学习与便捷查看设备状态，与前行者（EWEADN）官方无任何隶属或合作关系。

## 许可证

本项目基于 [MIT License](LICENSE) 开源。

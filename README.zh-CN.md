# DCS Eyes

[English README](README.md) · [简体中文使用指南](docs/USER-GUIDE.zh-CN.md) · [English user guide](docs/USER-GUIDE.en-US.md)

DCS Eyes 是 DCS World 的 Windows OpenXR 插件。使用支持眼动追踪的 VR 头显时，你可以用视线移动游戏内的鼠标光标，再用键盘或摇杆操作鼠标左右键。界面可安装插件、配置绑定和查看追踪状态，平时游玩可以关闭界面。

## 开始使用

1. 在头显软件中开启并校准眼动追踪。让 DCS 使用 OpenXR VR 模式，并在 DCS 的 VR 设置中启用「使用鼠标」。
2. 关闭 DCS，打开独立版 EXE，在「快速设置」中选择「安装 DCS Eyes」或「更新 DCS Eyes」。
3. 以 VR 模式启动 DCS，等待设置向导显示已连接。在「鼠标和菜单操作」中设置视线控制、左右键和 VR 菜单回中，再选择「保存更改」。绑定初始为空。请将菜单回中设为与 DCS 相同的快捷键或摇杆按钮。
4. 按照「VR 校准」面板操作。先开启视线控制，再同时按住左右键绑定约 3 秒，按头显里的圆点引导完成校准。

如果 Windows 用户目录包含中文等非 ASCII 字符，安装程序会为 OpenXR 和 DCS Lua 提供指向同一安装目录的 ASCII 路径。优先使用 Windows 短路径，必要时在 `ProgramData` 中创建专用目录联接。设置和日志仍保存在本地 AppData 中。

## 界面和文件

- **快速设置**会用橙色边框标出下一步操作，并显示连接与校准状态。
- **高级设置**包含座舱吸附、双眼深度修正、光标调节、机型控件和重置配置。座舱吸附和双眼深度修正默认开启。
- **诊断**包含视线和光标图、头显调试标记、插件状态，以及「打开日志」。

界面会根据 Windows 的显示语言偏好选择简体中文或英语。找不到支持的语言时使用英语。也可以用 `--language zh-CN` 或 `--language en-US` 为本次启动指定语言。设置和日志通常位于 `%LOCALAPPDATA%\DcsEyes\`。

座舱吸附需要安装配套的钩子和插件，并允许导出本机数据。钩子将当前座舱相机与前一帧的机身位置和姿态配对。可选的 `[Gaze]` 参数 `CursorWaitWeight` 为 0 至 1（默认 0.5），用于混合应用视图和下一帧的光标投影。转头时黄色光标仍可能轻微跳动。

在地面持续转弯时重置视角，可能导致所有吸附点偏移。请等转弯结束，最好停稳后，以正常坐姿再次重置，确认对齐后再使用吸附。详见[使用指南](docs/USER-GUIDE.zh-CN.md#瞄准座舱控件)。

## 从源码构建

需要 Windows x64、支持 C++20 的编译器、CMake 3.24 或更高版本，以及 Python 3.8 或更高版本。使用 Visual Studio 2022 时，请安装「使用 C++ 的桌面开发」组件和 Windows SDK。

```powershell
cmake -S . -B build -A x64
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

若要打包单个 EXE，请在 CMake 使用的 Python 环境中运行 `python -m pip install PyInstaller==6.16.0 luaparser==4.2.0`，再运行 `cmake --build build --config Release --target standalone_gui`。从源码运行 GUI 或座舱导出工具也需要安装 `luaparser`。离线配置、其他工具链和设置文件的详细说明见 [English README](README.md)。

如需修改构建的默认配置，请编辑 [dcs-eyes-defaults.json](dcs-eyes-defaults.json)。CMake 会用它生成安装使用的 INI 和插件内置默认值，独立版 EXE 也会打包此 JSON 供界面和「重置配置」使用。已安装的配置仍保存在 `dcs-eyes.ini` 中，升级时会保留。

当推送到 `main`、提交拉取请求或手动运行时，Windows 构建工作流会执行测试并上传 EXE。推送与 `CMakeLists.txt` 中版本号一致的 `v<版本号>` 附注标签即可发布到 GitHub Releases，标签附注会作为发布说明。发布新版本时还需递增 `DCS_EYES_LAYER_VERSION`，界面才会提示更新。[Windows 构建工作流](.github/workflows/windows.yml)

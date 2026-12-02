# GeekDeskCpp

[English](./README.md) | **简体中文**

> 🏛️ **[奥卡姆的猎人工坊 · Ockham's Hunter Workshop](https://github.com/OckhamsHunterWorkshop)** 出品  
> 「 警惕蔓延的臃肿 —— 如无必要，勿增实体。」

**极简、原生、极致效率的 Windows 10/11 桌面快速启动器（C++20 + Win32 + Direct2D Software）。**

> **设计哲学：做减法，少即是多。**  
> 基于纯原生 C++20 与 Win32 打造，不依赖外部运行时与插件，专注于桌面启动器最核心的体验：**毫秒级呼出、离线拼音直达、文件夹联动、桌面拖放收纳、Win10/Win11 统一分层视效与可靠的本地备份恢复**。

<img width="824" height="620" alt="GeekDeskCpp" src="./GeekDeskCppDemo.png" />

---

## 核心特性

- **原生零依赖 ~1 MB 单文件**：采用 MSVC C++20 静态链接（`/MT` + `/O1 /GL /LTCG /OPT:REF /OPT:ICF`），主程序仅 **~1.00 MB**（`1,043,968` 字节，便携压缩包约 **543 KB**）；无需安装 `VCRUNTIME`/`MSVCP`、`.NET`、WebView2 或任何第三方 DLL，**0 MB 显存占用**（不加载 D3D11/DXGI GPU 用户态驱动）。
- **系统文件选择框进程隔离（`--dialog-helper`）**：选择文件、文件夹与保存备份等系统对话框在短命子进程中运行，选完即退出释放——彻底避免 `explorerframe.dll`、`d3d11`/`dxgi` 以及 OneDrive / Adobe / 各类网盘外壳扩展常驻污染主进程。
- **Win10 / Win11 统一分层合成（Mode A）**：采用 `WS_EX_LAYERED` + `UpdateLayeredWindow` + Direct2D Software（WARP），支持真实 **亚克力透明 (Acrylic)**、桌面壁纸模糊 **云母 / 深云母 (Mica / MicaAlt)**、自定义壁纸与渐变、`0~24 px` 抗锯齿圆角、卡片遮罩浓度，以及 **界面字体 / 字号** 实时调节。
- **桌面拖放收纳 & 按需改名追回**：
  - 从用户桌面（含 OneDrive 桌面）或公共桌面拖入图标/文件时，自动识别来源并弹出轻量 2 项菜单（**移入独立收纳目录** 或 **仅建入口保留桌面**），批量拖入仅询问一次；
  - 物理文件经 Windows 原生 `IFileOperation` 按分组归纳（支持公共桌面提权确认与重名编号），后续软件内分组改名/跨组/移除均不删改原文件，并支持右键 **「移回桌面」**；
  - **零轮询 NTFS `File ID` 改名追回 & 失效引导**：平时 0% 后台扫描；当文件在同盘被重命名或移动后，点击瞬间自动追回新路径并更新默认显示名；若源文件已删入回收站或彻底删除，自动拦截并弹出主题统一的 **「重新定位 / 从分组移除 / 取消」** 引导框；
  - **符合直觉的日常交互**：默认 **双击启动图标**（可在设置中切换为单击），分离 **右键对象区与空白区菜单**（右键已有分组或图标时不混入新建入口），左侧分组栏底部内置 **`+ 分组` / `关联`** 快捷按钮，并支持无定时器跟手分组及磁贴浮空拖拽预览与 `16ms`（60fps）帧节流；
  - **窗口内拖进文件夹 & 直接文件管理**：在普通分组与关联文件夹分组内，均支持将文件/子文件夹直接拖入目标文件夹图标（也支持从资源管理器直接拖进指定子文件夹），经 Windows `IFileOperation` 执行真实磁盘移动（支持 `Ctrl+Z` 撤销）；同时支持右键 **「新建文件夹...」**、**「重命名...」（`F2`，快捷方式自动保留后缀、常规文件仅选主干）** 及确认后安全 **「删除（移至回收站）...」（`Delete`）**；
  - 图标下方名称支持 **两行自动换行** 且保持整行图标严格水平对齐；
  - 分组右键、条目区右键与托盘右键全部采用统一深/浅色 Direct2D 圆角自绘菜单；条目右键「打开所在位置」通过原生 `SHOpenFolderAndSelectItems` 精确直达 `.exe` 真实位置；
  - 支持全局热键（默认 `Ctrl+Q`）与鼠标中键光标左上角对齐呼出、跨屏保持每行图标列数一致、工具栏按钮悬停文字提示。
- **中英双语界面 & 版本可见性**：支持简体中文 / English 实时切换；在设置页底部、托盘悬停、状态诊断、启动日志、`--version` 与 EXE 属性中均可直接查看当前版本与构建号。
- **离线内置拼音检索**：编译期嵌入 `U+4E00..U+9FA5` 汉字拼音表，支持全拼、首字母（含英文驼峰缩写如 `vsc` → `Visual Studio Code`）与高频权重排序。
- **Schema v1 无缝互通 & 一键状态诊断**：直接兼容 `GeekDeskNext` 的 `settings.json` 与 `catalog.json`；全量原子写入、每日快照、损坏自动恢复与 `.gdbackup` 单文件备份恢复；内置一键运行状态诊断与剪贴板报告导出。

---

## 实测资源与稳定性指标（Windows x64 Release）

| 检查项目 | 实测结果 |
| :--- | :--- |
| 单文件可执行体积 | `GeekDeskCpp.exe` **~1.00 MB**（`1,043,968` 字节，MSVC `/MT`；便携压缩包约 **543 KB**） |
| 外部依赖审计（`dumpbin /dependents`） | 仅依赖 Windows 系统 DLL；**无** `VCRUNTIME`/`MSVCP` 运行库、**无** GPU 硬件用户态驱动、**无** `Everything*.dll` |
| 冷启动 + 首帧渲染（`--smoke-ui`） | Private Bytes **11.74 MB**（Working Set **25.85 MB**） |
| 真实目录加载建索引（9 分组 / 78 条目） | **~15 ms** |
| 200 轮高强度压测（`--soak-test 200`） | GDI `63 -> 69`、USER `48 -> 49`、Handles `341 -> 341`、Private Bytes `13.60 MB -> 15.43 MB`（零泄漏） |
| 日常驻留使用（78 条目 + 图标缓存） | 私有内存约 **22–26 MB**（打开过文件选择框也不再涨内存），空闲 CPU **0%**，显存 **0 MB** |

---

## 下载与首次使用说明

1. 前往 [Releases](../../releases) 下载最新的 `GeekDeskCpp-v*-win64-portable.zip`。
2. **解压到独立文件夹**（例如 `D:\Tools\GeekDeskCpp\`，请勿直接在压缩包内双击运行，以免同级 `data\` 目录无法写入）。
3. 双击 `GeekDeskCpp.exe` 启动（默认热键 `Ctrl+Q`，也可在屏幕任意位置点击鼠标中键呼出；默认双击启动图标，可在设置中改为单击）。
   - **首次运行提示**：由于个人开源软件尚未购买商业代码签名证书，Windows 10/11 首次运行可能弹出 SmartScreen **“Windows 已保护你的电脑 / 未知发布者”**，点击 **「更多信息」→「仍要运行」**（*More info → Run anyway*）即可。可核对 Release 中附带的 `.sha256` 校验值确认文件完整。
4. **从 `GeekDeskNext` 迁移**：先退出 `GeekDeskCpp.exe`，将原 `GeekDeskNext\data\` 内的 `catalog.json`、`settings.json` 与 `assets\` 复制到 `GeekDeskCpp.exe` 同级 `data\` 目录即可。

---

## 本地构建与测试

环境要求：Windows 10/11 x64，CMake >= 3.24，Ninja，MSVC x64 构建工具（正式发行默认工具链）或 MinGW-w64 UCRT (`g++` C++20，预设 `mingw-release`)。

```powershell
# 1. 在 VS x64 开发者命令提示符中配置与编译 Release（/W4 /WX 零警告）
cmake --preset msvc-release
cmake --build --preset msvc-release

# 2. 运行全部单元测试（doctest）
ctest --preset msvc-release --output-on-failure

# 3. 查看版本、运行 Mode A 渲染烟雾测试 / 200 轮泄漏压测 / 只读数据校验
.\build\msvc-release\GeekDeskCpp.exe --version | Out-Host
.\build\msvc-release\GeekDeskCpp.exe --smoke-ui --data-dir "<temp-data-dir>" | Out-Host
.\build\msvc-release\GeekDeskCpp.exe --soak-test 200 --data-dir "<temp-data-dir>" | Out-Host
.\build\msvc-release\GeekDeskCpp.exe --verify-data "<your-data-dir>" | Out-Host

# 4. 一键构建、审计、压测并生成便携发行包（脚本会自动初始化 MSVC x64，输出至 dist\）
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\package-release.ps1
```

---

## 致敬

由衷感谢开源项目 [BookerLiu/GeekDesk](https://github.com/BookerLiu/GeekDesk) 在产品设计与交互理念上带来的宝贵灵感！`GeekDeskCpp` 是受其启发而用 C++20 + Win32 + Direct2D 独立重写的一个轻量极简版本，专注于单纯的快速启动与超低资源占用。

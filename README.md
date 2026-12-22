# SeriousShot · 严肃截图

最后更新：2026-12-23 00:21:36 CST

[For the English README, please click here.](README.en.md)

**在 HDR 与广色域屏幕上截图，直接标注，保留颜色；需要时，再深入分析。**

SeriousShot 是面向 macOS 与 Windows 的截图和录屏工具，支持 **HDR 捕获和 SDR 色彩管理**，方便在不同设备上查看和分享图片。

- **选区里直接标注**：添加矩形、椭圆、直线、箭头、文字或七色画笔笔迹；标注可移动、缩放、改色和调整粗细，支持撤销与重做。
- **HDR 与 SDR 都严肃处理**：保留 HDR 信息；HDR、SDR 色彩元数据保留。
- **两种截图格式**　PNG 用于保留细节。Ultra HDR JPEG 通过 ISO 21496-1 增益图兼顾 HDR 呈现与普通 JPEG 查看。
- **截图后马上分析**：Waveform、直方图、Vectorscope、吸管、区域 Mask 和 False Color。
- **[选区录屏](#录屏)**　录制 HDR 或 SDR 视频，可同时保留混音、系统声音和麦克风三条音轨。

## 为什么选择 SeriousShot

### 相比 macOS 自带截图

- **兼容性更好**：macOS 26 在受支持机型上提供 [HEIF 格式的 HDR 截图](https://support.apple.com/en-au/102646)。SeriousShot 提供 PNG 和 Ultra HDR JPEG，便于接入常见的图片查看、编辑与分享流程；Ultra HDR JPEG 在不支持增益图的查看器中仍可作为普通 SDR JPEG 打开。
- **截图时直接写写画画**：不必先截完，再进入标记。在选区中添加形状、直线、七色画笔笔迹、箭头和文字，确认后一次复制或保存。

### 相比 Windows 截图工具与 Xbox Game Bar

- **HDR截图兼容性更好**：对于使用 JXR（JPEG XR）的 Windows HDR 捕获流程，输出 PNG 或 Ultra HDR JPEG。
- **SDR 也输出到标准色彩空间**：对于直接保存显示缓冲区像素、缺少 ICC，或依赖显示器专属 ICC 的传统截图流程，本软件将像素转换到标准 Display P3，并嵌入匹配的矩阵／曲线型 ICC（matrix-shaper profile）。图片的颜色解释不再依赖原显示器的专属配置，也更便于支持标准 ICC 的软件处理。这里包含实际像素转换，不是只替换 ICC 标签。
- **比 Game Bar 的捕获流程多一步就地标注**：在桌面选区内直接添加形状、直线、画笔笔迹、箭头和文字，把截图、标注、输出合在一起。

HDR 呈现仍取决于查看器、系统和屏幕的支持；PNG 的 HDR 呈现需要查看器支持 PQ，Ultra HDR 的 HDR 呈现需要支持增益图。选择 JPEG 的优势是：不支持 HDR 的接收端仍有普通 SDR 图可看。

[下载 SeriousShot 0.2.8](https://github.com/OverDriveHuang/SeriousShot/releases/tag/v0.2.8) · Windows x64 ZIP 和 macOS arm64 DMG

## 截图、标注、分享，一次完成

启动截图后可拖出选区，也可悬停预选窗口并单击确认，包括已打开的 SeriousShot 设置窗口。在选区中添加矩形、椭圆、直线、箭头、文字或画笔笔迹。可移动、缩放标注，修改颜色和粗细，并撤销或重做编辑。最后选择复制、保存或另存为，也可以直接进入分析器。

<img src="docs/images/annotation-toolbar-20261029-150731.png" alt="SeriousShot 0.1.9 标注工具栏：直线、画笔、七色调色板与 DIP 粗细选择" width="700">

## 录屏

1. **选区。** 按录屏快捷键（Windows 默认 `Ctrl+Shift+9`，macOS 默认 `Command+Shift+9`），或从 Windows 系统托盘、macOS 菜单栏的 SeriousShot 图标菜单中选择 **打开录屏面板**。拖动框选区域，或将指针移到窗口上，等红框贴合窗口后单击确认。开录后，录制范围固定在屏幕上。
2. **选模式。** 在工具栏选择 **HDR · BT.2020-PQ** 或 **SDR（裁切）**。两种模式都可用时，首次默认选 HDR，之后沿用你上次主动确认的选择。目标屏幕处于 SDR 模式时，HDR 选项会变灰并显示禁止符号。自动切换到 SDR 时仍会保留原偏好。
3. **选音源。** 每次打开录屏面板时默认 **无声**。可勾选 **系统声音**、**麦克风** 或两者。检查音源时，工具栏会保留当前录制参数，**开始录制** 暂时不可用。需要麦克风权限时，按提示授权。
4. **开始和停止。** 点击 **开始录制** 或再按一次录屏快捷键。看到「等待中」时，可点击 **×** 或按 `Esc` 取消。录制中可暂停和继续。点击 **停止并保存** 或再按录屏快捷键结束。视频以 H.265 硬件编码保存为 MP4，位于默认保存文件夹下的 `Recordings` 子目录。

在 **设置 → 录屏** 中可查看完整保存路径、更换快捷键、调整录制画质和色度采样偏好。SDR 色域默认使用 BT.709（BT.709-sRGB），也可改为 Display P3（P3-sRGB），重启后仍会保留。帧率上限可选 30、60 或 120 帧/秒。实际帧率取决于画面更新速度和设备性能。

<img src="docs/images/settings-recording-zh-CN-20261218-190510.png" alt="macOS 录屏设置，含快捷键、色度采样、帧率、画质、色域与录屏目录" width="860">

### 音轨与电平

双源录制会保存 `Mix`（混音）、`System`（系统声音）和 `Microphone`（麦克风）三条音轨。文件将 `Mix` 标为默认音轨。部分 Windows 播放器会先选 `System`，要同时听到两路声音，请切到 `Mix`。

录制中若有音源中断，对应的电平条会变红。正常静音不会标红。中断期间，应用用静音补齐缺口，原音源恢复后继续录音。另一路仍会录入独立音轨和混音。即使两路都中断，画面也会继续录制。macOS 上更换麦克风或撤销权限后，本段录制不会自动切换到其他麦克风。

### Windows 录屏要求与限制

录屏使用目标屏幕所连接的显卡，需要该显卡支持所选格式的 H.265 硬件编码。支持 NVIDIA NVENC 和 AMD AMF，不会自动切换到另一块显卡。Intel Quick Sync Video 为实验性支持，需要驱动提供 oneVPL 2.x 硬件运行时。Intel 使用 4:2:0，SDR 为 8 位，HDR 需要支持 10 位 HEVC Main 10。此前的候选版在一台 Intel 设备上出现过录制意外停止，原因尚未确定。

要录制 HDR，请先在 Windows 中为目标屏幕开启 HDR，再显示 HDR 内容。Windows 11 允许无边框捕获时，可隐藏系统捕获边框。未获授权时仍可录制。Windows 录音开头极短的声音可能丢失。如需保留开场的短促音效，建议先开始录制，再播放声音。

## 截图置顶、操作反馈与失败恢复

截图可以直接贴在桌面上，支持同时保留多张。贴图可缩放、平移，切换适应窗口或 1:1，随时保存、复制或打开分析器；暂时不用时收起为缩略图，悬停预览并展开。打开置顶后，切换到其他应用时，贴图仍显示在普通窗口上方。

等待屏幕画面时，连续2秒没有收到新的有效画面会提示截图超时。可再次按截图快捷键或从菜单重试；系统上一次捕获尚未结束时，会提示稍后再试。详细日志可查看当前捕获阶段与原始错误，便于排查设备上的截图失败。

## SDR 与 HDR 都有色彩管理

编辑器保存截图和分析器保存原图时，对同一选区的 PNG 和 JPEG 采用相同的 SDR/HDR 判定。截图时确认目标屏幕处于 SDR 模式，就按 SDR 处理。HDR 屏幕上截取的普通 SDR 内容也可以保存为 SDR，应用会检查选区内的源像素。

### PNG：

PNG 支持 SDR 与 HDR 输出，HDR 精度可选 10／12／16-bit：

- **SDR**：Display P3 像素与匹配的 ICC 配置一同保存，让支持色彩管理的查看器正确解释颜色。
- **HDR**：使用 Display P3 / PQ，并写入色彩与亮度信息，供支持 HDR PNG 的软件解释。

### Ultra HDR JPEG：一张图片，兼顾 SDR 与 HDR 查看

HDR 内容保存为带 **ISO 21496-1 + XMP 增益图**的 JPEG：普通 JPEG 查看器读取 SDR 基础图，支持增益图的查看器恢复 HDR。相比依赖特定 HDR 格式查看器的工作流，更便于向不同设备分享。

SeriousShot 根据高光亮度和覆盖面积生成 SDR 基础图。少数亮点对界面和中间调的影响较小，大片高光则获得更多亮度空间。编码器会重新读取压缩后的 SDR 基础图，与原始线性 HDR 像素逐通道比较，并根据增益分布调整增益图的编码精度。

纯 SDR 内容则直接保存为带 ICC 的普通 JPEG。


## 图像分析工作台

![SeriousShot 分析器：左侧源图与采样色块，右侧波形、直方图和矢量示波器](docs/images/analyzer-zh-CN-20261220-025314.png)



- **Waveform／Parade**：观察亮度与各通道在画面中的分布，添加参考线，检查高光与暗部。
- **Histogram**：查看亮度、RGB、色相分布，支持 Adobe Style 的 SDR／HDR 分段显示。
- **Vectorscope**：查看 Y′CbCr、Lab 或 ITP 色平面中的分布及当前工作色域轮廓。SDR Lab 视图在 a*、b* 两轴标出 −128 和 +127 参考刻度。
- **吸管与采样色块**。单击固定一个像素或一块区域的均值，在图表中查看均值和区域分布。选中吸管后，拖动图钉、框边或编号就能移动原取样，编号和配对保持不变。
- **比较两种颜色**。从第一个色块的 Δ 拖到第二个色块。第二张卡片第一行显示总色差，第二行显示 ΔL（SDR lightness）或 ΔI（HDR intensity）、ΔH（hue）和 ΔC（chroma）。正负号表示从第一个颜色到第二个颜色的变化方向。ΔH 旁的括号显示有方向的角差，任一颜色接近中性时显示 (—)。
- **对照局部与整区**。悬停读数与蒙版均值按通道对齐，颜色读数保留四位小数。启用蒙版时，悬停只统计取样框与蒙版重叠的像素，整区均值始终覆盖整个蒙版。
- **Mask 与 False Color**：限定分析区域，或用伪色辅助观察亮度；切换伪色不会改变其他图表的分析数据。

支持 Display P3／sRGB／BT.2020 对应的四种分析工作空间、100／203 nit 分析参考白、Blur 与显示 Gain。面板可以拖动分隔线调整布局，图表可缩放和平移；当前分析界面也可以保存或复制为一张图（也支持HDR）。


## 设置界面

以下以 macOS 为例。**通用** 页可设置登录时自动启动和默认保存文件夹。[录屏](#录屏)页可单独调整视频参数。

<img src="docs/images/settings-general-zh-CN-20261218-190510.png" alt="通用设置，含语言切换、登录时自动启动和默认保存文件夹" width="860">

界面支持简体中文和英文。默认跟随系统显示语言，中文系统使用简体中文，其他语言使用英文。点击设置窗口右上角的 **中** 或 **EN** 保存语言偏好，再点击旁边的重启提示并确认，重启后生效。

**登录时自动启动** 默认关闭。开启后，登录系统时 SeriousShot 会在托盘或菜单栏运行，截图和录屏快捷键可直接使用。手动打开程序时显示设置。退出程序会保留下次登录自启的设置。若 Windows 已禁用此项，请在 Windows 的 **设置 → 应用 → 启动** 中开启 SeriousShot，切回程序后会自动更新勾选状态。

**截图** 页可配置全局截图快捷键（Windows 默认 `Ctrl+Shift+2`，macOS 默认 `Command+Shift+2`）、按 Enter 或双击选区时的完成动作以及输出格式。选用 PNG 可设置 HDR 精度和参考白，选用 JPEG 可调整质量。Windows 另有「Win 10 截图亮度兼容」选项。修改后立即生效。

<img src="docs/images/settings-screenshot-zh-CN-20261220-025314.png" alt="截图快捷键、完成动作、保存格式和 HDR PNG 参数" width="860">

**分析** 页可设置截图放大镜、默认读数、HDR 和 SDR 工作空间、分析参考白、Blur 以及分析器吸管的采样范围和读数。放大镜将 Y 或 Y′ 放在组名右侧，RGB 分三列显示，颜色读数保留四位小数。

<img src="docs/images/settings-analysis-zh-CN-20261220-025314.png" alt="分析设置，含截图放大镜、工作空间、参考白和分析器吸管" width="860">

**贴图** 页可设置新建贴图的默认置顶状态和窗口短边（450–800 DIP，默认 500 DIP）。DIP 表示逻辑像素，窗口随屏幕缩放调整。每张贴图创建后仍可单独调整。

<img src="docs/images/settings-pinned-zh-CN-20261218-190510.png" alt="贴图设置，含默认置顶和默认窗口短边" width="860">

## 开始使用

### Windows 解压运行

下载 [0.2.8 的 Windows x64 ZIP](https://github.com/OverDriveHuang/SeriousShot/releases/tag/v0.2.8)。退出旧版，将整个 ZIP 解压到可写目录，再运行 `SeriousShot.exe`。主程序和更新助手均未签名。

### macOS 软件更新

0.1.5 起支持检查新版本、下载并校验安装包；下载完成后打开 DMG，退出旧版并拖拽替换 Applications 中的应用。首次从 0.1.4 或更早版本升级，需要手工下载并安装当前版本。

### macOS 安装与首次使用

下载 [0.2.8 的 macOS arm64 DMG](https://github.com/OverDriveHuang/SeriousShot/releases/tag/v0.2.8)。需要运行 macOS 15.5 或更高版本的 Apple 芯片 Mac。

1. 打开下载的 **DMG**，把 **SeriousShot.app** 图标拖到 **Applications（应用程序）** 文件夹。
2. 从“应用程序”启动 SeriousShot，设置截图快捷键与默认输出格式。不要直接从 DMG 中运行。
3. 第一次按截图快捷键时，按提示进入 **系统设置 → 隐私与安全性 → 屏幕与系统音频录制**（部分系统版本称“屏幕录制”），允许 SeriousShot；如果系统要求退出并重新打开应用，按提示操作。
4. 再按截图快捷键，选择区域并直接添加标注；点击复制、保存或另存为，需要检查画面时进入分析器。

### macOS 升级与录屏权限恢复

**先退出旧版，再把新版拖到 Applications 中，选择替换。** 如果旧版装在其他位置，请移除旧的 SeriousShot.app，只保留准备使用的新版，避免启动到旧副本；推荐 Applications 中直接替换即可，不保留旧版应用。

macOS 正式版使用 Apple Developer ID 签名，App 与 DMG 均经过公证。如果系统设置里已允许 SeriousShot，但升级后仍无法截图，可按以下步骤重新授权。

1. 启动替换后的新版，按一次截图快捷键，触发权限提示。
2. 进入上述录屏权限设置，**选中 SeriousShot 条目，点击列表下方的“−”删除这条旧授权记录**；不是只把开关关掉。
3. 返回新版，再按一次截图快捷键，让系统重新请求授权。
4. 再进入录屏权限设置，手动打开 SeriousShot 的权限。
5. 系统询问是否退出并重新打开应用时，确认重启 **SeriousShot**；之后再次截图。


### 命令行捕获

命令行支持列出显示器和捕获画面。Windows 在解压后的程序目录运行：

```powershell
.\SeriousShot.exe --help
.\SeriousShot.exe --list-displays
.\SeriousShot.exe --capture
$id = Read-Host '输入 --list-displays 列出的显示器 ID'
.\SeriousShot.exe --capture --display $id 100 80 900 680
```

macOS 可直接运行应用包内的程序：

```sh
/Applications/SeriousShot.app/Contents/MacOS/SeriousShot --help
/Applications/SeriousShot.app/Contents/MacOS/SeriousShot --list-displays
/Applications/SeriousShot.app/Contents/MacOS/SeriousShot --capture
```

`--list-displays` 会列出显示器 ID、主显示器标记、桌面逻辑坐标和尺寸。`--capture` 默认捕获主显示器；可用 `--display ID` 指定显示器，也可在后面提供 `x1 y1 x2 y2` 捕获矩形区域。`ID` 应替换为 `--list-displays` 输出中的实际 ID。坐标使用桌面逻辑点，向右、向下为正；副屏位于主屏左侧或上方时，坐标可能为负数，填写区域时请按目标屏幕在桌面上的位置确定。超出显示器的部分会裁切。输出保持捕获的物理分辨率，并使用应用中保存的格式与输出设置。成功时标准输出返回保存文件的完整路径并以 0 退出；用法错误以 2 退出，捕获失败以 1 退出。


## 系统支持

| 系统 | 最低版本 | 支持与限制 |
|---|---|---|
| macOS | **15.5** | Apple 芯片。截图、标注、分析器和录屏。已测试的显示器组合与已知问题见下表 |
| Windows | **Windows 11**，有限兼容 **Windows 10 21H2** | x64。截图、标注、分析器和[录屏](#windows-录屏要求与限制)。Windows 10 兼容性反馈仅涉及截图 |

### 用户实测范围与已知问题

以下是项目维护者本人在具体设备上的截图试用反馈。“未发现问题”表示其认可该环境下的实际效果，不代表所有设备、驱动、查看器或功能均已通过完整测试。

| 系统与设备 | 测试条件 | 实际反馈 |
|---|---|---|
| Windows 10 21H2 | 同时启用 scRGB gain = **0.5** 与“**HDR 捕获不使用 SDRWhiteLevel 归一化**”；分别测试 HDR 和 Legacy 广色域模式 | 两种模式均未发现问题 |
| Windows 11 本机 26H2 | 分别测试 ACM 开启、Legacy、HDR 开启三种模式 | 三种模式均未发现问题 |
| Windows 11 此前 25H2  | 历史试用分别测试 ACM 开启、Legacy、HDR 开启三种模式 | 三种模式均未发现问题 |
| macOS 15.5，内置非 XDR 屏幕 | 最大 EDR 约 **2** | 未发现问题 |
| macOS 15.5，已测试的一台外接第三方 HDR 显示器 | 外接 HDR 截图 | **截图过曝，已知问题** |
| macOS 26 与 macOS 27，内置及外接 XDR 屏幕 | 均使用 **Reference Mode（参考模式）** | 已测试组合均未发现问题 |
| 上述条件以外的系统版本、显示器或模式组合 | **未测试** | 尚未确认 |

macOS 26／27 的反馈限于上述 Reference Mode 条件，其他模式仍未测试。HDR 预览需要支持 HDR 的屏幕与系统设置；

Windows 颜色处理区分传统 SDR（Legacy）、自动色彩管理（ACM）和 HDR 模式。传统 SDR 路径依据显示器 ICC 做实际颜色转换。无法识别显示模式时使用 Legacy 回退，不支持无边框捕获的系统fallback到带边框捕获API。

**部分 Windows 10 版本可能出现截图亮度异常（偏亮、偏暗或发浅）。** 既往在部分 Windows 10 21H2 系统上观察到捕获线性值约为预期两倍；可尝试开启设置中的“Windows 10 截图亮度兼容”。此兼容设置默认关闭：总开关全选时同时启用 scRGB gain = 0.5  与“HDR 捕获不使用 SDRWhiteLevel 归一化”，已测试的 Windows 11 环境未见上述现象所以不需要打开。
## 开发与反馈

从源码构建请看[开发构建说明](docs/BUILDING.md)。问题反馈请附操作系统版本、内置／外接显示器、HDR 开关状态与复现步骤；分享截图前请移除私人信息。

## 许可证

SeriousShot 采用 [MIT 许可证](LICENSE)，Copyright (c) 2026 OverDrive。允许修改、分发和商业使用，须按许可证保留版权及许可声明。

第三方组件遵循各自的许可证，见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)。

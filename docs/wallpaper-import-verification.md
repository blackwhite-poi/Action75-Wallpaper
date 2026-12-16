# Action75 Wallpaper 壁纸文件夹与 ZIP 导入

## 使用方法

在壁纸库中打开「导入」。

- 选择「壁纸文件夹」时，打开直接包含 `manifest.json` 的作者文件夹。
- 选择「ZIP 压缩包（可多选）」时，可选一个 ZIP，也可按住 Ctrl 点选多个文件，或用 Shift 选择连续的文件，再点「打开」。每个 ZIP 只放一个 Action75 壁纸包，无需手动解压。[ZIP 校验](../apps/manager/src/wallpaper_import/archive.rs)

试播通过后，点壁纸库中的卡片即可播放。重复导入相同内容不会新增卡片。已导入的壁纸若 ID 相同、内容不同，可以确认更新。正在播放的版本继续使用，重新选择卡片或重启后应用新版本，兼容的作者参数沿用原值。[图集示例](wallpaper-import-evidence/author-glow) · [导入界面](../apps/manager/src/wallpaper_import_ui.rs)

支持图集、使用内置材质的 Effekseer CPU 粒子，以及使用已有花型的烟火包。烟火作者包可以带参数定义和封面，选择、顺序和击键间隔由参数组声明。[烟火包制作说明](wallpaper-authoring/implementation.md)

`manifest.json` 中的直接引用与粒子效果实际引用的纹理、模型、曲线都必须随包提供。作者可以用 `preview` 声明封面，图集的底图也可以作为封面。应用会指出缺少的文件、无效图片、路径越界和暂未开放的后端或能力。[入库校验](../apps/manager/src/wallpaper_import.rs) · [粒子依赖检查](../native/windows-player/src/EffekseerBackend.cpp)

## 试播与发布

- 在壁纸库所在卷暂存一份资源快照，检查打开的文件是否位于包目录，拒绝重解析点和硬链接。每包最多 128 MiB、512 个文件与目录，图片最多 16,777,216 总像素。
- 试播使用普通权限令牌、独立的 Windows 桌面和 Job Object。进程在限额生效后运行，只加载候选包。DX12 原生包使用硬件设备，Worker 初始化上限为 15 秒。管理器给整个试播任务 25 秒，包含设备准备、初始化、6 帧验证、画面回读和退出。其他类型仍为 8 秒。[试播进程](../apps/manager/src/wallpaper_import/trial.rs) · [原生试播](../native/windows-player/src/main.cpp)
- 文件夹、ZIP、媒体和在线包下载后的试播均可取消。取消原生试播时，管理器通知播放器释放 Worker，等待最多 1.5 秒，必要时结束整个试播任务。已进入发布步骤的操作会完成入库。取消不会替换已安装版本。
- 在播放器输出可用时，DX12 导入包通过异步首帧流程切换。准备期间继续显示旧版，并保护正在准备的资源版本免遭清理。提交前核对当前发布版本和参数，过期结果不覆盖新版本。若更新后的首次启动失败，播放器尝试恢复上次成功的版本。[版本回归测试](../native/windows-player/tests/wallpaper_recovery.py)
- 每次提交发出完整资源版本。新包通过目录重命名入库，更新在资源准备好后原子替换清单。活动播放器持有已加载的资源与参数定义，用户参数由宿主按壁纸 ID 独立保存。试播失败将清理暂存内容。上次意外退出遗留的暂存目录在下一次导入时回收。[发布与清理](../apps/manager/src/wallpaper_import.rs) · [播放版本切换](../native/windows-player/src/main.cpp)

## 批量 ZIP 导入复验步骤

使用独立的空壁纸库。复制两份[图集示例](wallpaper-import-evidence/author-glow)，分别把 `manifest.json` 的 `id` 改为 `batch-a`、`batch-b`，并设置不同的 `name`。分别压成 `01 青光 A.zip` 和 `03 青光 B.zip`，在同一目录放一个内容损坏的 `02 损坏.zip`。

1. 在 ZIP 选择窗口多选后取消，确认没有启动试播。重新打开并同时选中三个文件，检查进度中的文件名、序号与总数。确认逐包处理，损坏的 ZIP 不影响其他文件。结束时应看到两项成功、一项失败，能查到失败文件名和原因。检查壁纸库只在批次结束时刷新一次，当前播放不变。
2. 再次多选两个原包，确认没有重复卡片或更新提示。只选一个原包，确认仍能定位到原有卡片。单独检查「视频或图片」「壁纸文件夹」和设置页目录选择仍为单选。
3. 分别修改两份示例的名称和封面，保持 ID 不变，重新压包。多选新包，在首次确认时跳过一项，更新另一项。检查两个结果及对应封面。再次修改两份示例并压包，分别复验对后续冲突统一跳过、统一更新，确认选择只在当批生效。
4. 同时选择两个 ID 相同、内容不同且此前未入库的 ZIP。确认第二个包会触发更新提示。选择跳过后，壁纸库中该 ID 应只有一张卡片，名称与先入库的包一致。
5. 准备三个新 ID 的包。第一项入库后，在第二项试播时停止批次。确认第一项仍可播放，后续包没有启动，汇总与实际入库情况相符。再用存在更新冲突的包复验在确认时停止，确认原版不变，下一次导入可以正常取得壁纸库锁。

## 文件夹导入验收证据

自动化从隐藏桌面的壁纸库点击「导入壁纸」，操作 Windows 文件夹选择器，并用另一个隔离的原生播放器记录当前壁纸进程 ID、帧与按键响应。超时对照让隔离运行根内的候选进程刻意阻塞，走正式的 Job 终止和清理路径。[复验脚本](../artifacts/wallpaper-import-qa/verify.py) · [可机读结果](../artifacts/wallpaper-import-qa/acceptance.json)

图集、CPU 粒子分别完成 6 帧绘制和回读，试播进程的完整性级别实测为普通用户。超时对照从选择文件夹到完成记录历时 9.125 秒，原播放实例推进了 548 帧，并返回 85 次按键触发和状态采样。候选以退出码 124 结束，暂存目录和独立桌面均已释放。更新后重启恢复 `0.65×` 的光纹强度和 `0.75×` 的底图亮度，新加的展开速度采用作者默认的 `1.00×`。[可机读结果](../artifacts/wallpaper-import-qa/acceptance.json)

| 检查项 | 证据 |
| --- | --- |
| 新 ID、重复导入、续播 | [导入后壁纸库](../artifacts/wallpaper-import-qa/gallery-imported.png) |
| 同 ID 更新、取消、参数保留和重启 | [更新确认](../artifacts/wallpaper-import-qa/update-confirm.png) · [更新后壁纸库](../artifacts/wallpaper-import-qa/gallery-updated.png) |
| 缺图集、资源越界、缺粒子依赖 | [缺图集](../artifacts/wallpaper-import-qa/import-missing.png) · [路径越界](../artifacts/wallpaper-import-qa/import-boundary.png) · [粒子依赖](../artifacts/wallpaper-import-qa/effect-dependency.png) |
| 超时、播放器连续性、进程和桌面释放 | [超时反馈](../artifacts/wallpaper-import-qa/import-timeout.png) · [验收日志](../artifacts/wallpaper-import-qa/acceptance-run.log) |
| 窄窗口和既有标题栏 | [1080×680 石墨灰壁纸库](../artifacts/wallpaper-import-qa/gallery-compact.png) |

## 构建和复验

Release 构建通过 120 项控制台测试和 18 项原生播放器测试。[控制台日志](../artifacts/wallpaper-import-qa/manager-test.log) · [原生播放器日志](../artifacts/wallpaper-import-qa/native-test.log) · [验收构建产物](../artifacts/wallpaper-import-qa/dist)

Windows x64，使用项目要求的 Visual Studio 2022、CMake、Rust 工具链及带 Pillow 的 Python。以下命令从项目根目录运行，会把原生输出放在独立的验收目录。

```powershell
cmake -S native/windows-player -B artifacts/wallpaper-import-qa/build -G "Visual Studio 17 2022" -A x64 "-DACTION75_DIST_DIR=$PWD/artifacts/wallpaper-import-qa/dist"
cmake --build artifacts/wallpaper-import-qa/build --config Release
ctest --test-dir artifacts/wallpaper-import-qa/build -C Release --output-on-failure
cargo build --release --manifest-path apps/manager/Cargo.toml
cargo test --release --manifest-path apps/manager/Cargo.toml
```

复验脚本读取上述二进制、项目自带的 Effekseer SDK 归档和 `artifacts/wallpaper-import-qa/stalled-trial.exe`。后者可在 VS 开发者 PowerShell 中从同目录的 `stalled-trial.cpp` 编译。脚本的坐标对应 125% 缩放下的 1380×880 逻辑窗口。其他 DPI 可通过 `--click`、`--confirm` 指定按钮的客户区像素坐标。

```powershell
cl /nologo /MT artifacts/wallpaper-import-qa/stalled-trial.cpp /Fe:artifacts/wallpaper-import-qa/stalled-trial.exe /Fo:artifacts/wallpaper-import-qa/stalled-trial.obj /link /SUBSYSTEM:WINDOWS
python artifacts/wallpaper-import-qa/verify.py --suite --confirm 1034 640
```

# 壁纸参数规范与批量检查

将作者包里的 `settings.json` 作为控件 ID、范围、单位、默认值和展示规则的共同依据。模板展开后检查最终文件。改名优先改 `label`，保留 ID、枚举取值及单位的存储含义，确保旧存档仍能读取。确实要变更含义时，先提供迁移和回退验证。

## 新壁纸自带英文

中文字段保持原样，英文写在同一对象内。切换到英文时优先显示非空的作者译文。缺失、空串或只有空格时逐项回退到内置词典，再回退到原文。旧包可不补译文。新增英文字段仍计入设置文件的 32 KiB 限制。

| 位置 | 原字段 | 英文字段 |
|---|---|---|
| 清单标题、简介 | `name`、`description` | `nameEn`、`descriptionEn`，分别最多 256、4096 个 UTF-8 字节 |
| 参数组 | `label`、`entity`、`advancedLabel` | `labelEn`、`entityEn`、`advancedLabelEn` |
| 控件 | `label`、`unit` | `labelEn`、`unitEn` |
| 选项、动作分组和动作项 | `label` | `labelEn` |
| 自定义配色预设 | `name` | `nameEn` |

例如 `{"label":"时长","labelEn":"Duration","unit":"秒","unitEn":"s"}`。只有显示文字会变化。保留 `id`、`value`、`default`、绑定、路径和单位含义。选项的值即使是嵌套对象也要保持原样。切换语言后复核同一个选项、数值和效果，重开作品确认存档可读。

对新包使用 `--require-english` 检查每个已有显示字段的英文是否齐全，通用单位可在两处都写 `%` 或 `×`。该开关检查字段和长度，翻译质量需人工复核。旧包批检省略该开关即可。

## 从仓库根目录检查

使用 Python 3.11 或更高版本，无需装第三方库。

```powershell
python -B tools/wallpaper_parameters.py wallpapers-native/black-hole
python -B tools/wallpaper_parameters.py --require-english examples/native-wallpapers/key-game/pack examples/native-wallpapers/tidal-signal/pack
python -B tools/wallpaper_parameters.py --project tools/fixtures --report artifacts/wallpaper-parameters.json
python -B tools/test_wallpaper_parameters.py -v
```

可用多个包目录、壁纸库或单个 manifest.json。批检按清单路径计数，自动跳过导入归档版本。相同 ID 在不同目录下可能是不同版本。项目模式检查发布清单中的内置包、原生及作者示例和导入样例，并处理粒子示例元数据与素材分开的情况。Windows CI 已接入项目检查和检查器单测。错误会使检查失败，警告用于定位兼容或展示问题。报告只读取声明，不加载 DLL。运行时仍由播放器检查实际值。

## 声明与展示

- 使用版本 1 的设置和 `layered` 布局。设置文件最多 32 KiB、16 组、64 个普通控件。原生包另有一个符合下述规范的背景亮度位置。旧播放器最多读取 64 项，需要兼容旧播放器时将总数限制在 64 项以内。ID 使用 1 至 64 位 ASCII 字母、数字、连字符或下划线。组 ID 互不重复，控件 ID 在包内唯一。避免空组。
- 面板按「常用」「背景」「细节」分栏。搜索框跨栏查找当前可见的名称和 ID。给同一对象的常用项指定相同的 `entity`，用 `advancedLabel` 给运动、按键、位置等细节分组。保留语义明确的中文组名。多变体播放在细节页独立显示。
- 用 `surface: "background"` 标记背景控制项。背景页最上方依次显示总亮度和不透明度，其后是样式、颜色和对应细节。其他对象用显式 `advanced` 布尔值选择常用或细节。省略时 `enabled`、`style`、`brightness`、`opacity`、`glow`、`hue`、`saturation`、`color` 这八种 `appearance` 进入常用区，其他控件进入细节区。
- 滑块从 `min` 起算，`step` 为正，默认值和上限都应能按整数步到达。例如从 0.02 到 3、默认 0.15，可以用 0.01。旧包如有错位，面板在可精确换算的十进制范围内，以声明步长、上限偏移和默认值偏移的最大公约数细分编辑步长。打开面板不会重写原值。不要依赖这种兼容行为设计新包。
- 0 到 1 的不透明度或标明百分号的归一化滑块按百分比显示。普通比例保留原单位。原生包若声明 `desktopOpacityControl`，应引用背景上的 `opacity` 滑块。ABI 2 范围为 0 到 100，默认 100，单位为 %。ABI 1 范围为 0 到 1，默认 1，省略单位。
- 选项的值唯一，默认值属于选项集合。用 `visibleWhen` 引用已有控件并比较合法值，避免自引用和循环。用 `orderedRange` 配对两个上下界滑块，保持范围、步长和单位一致，下限默认值不大于上限默认值。
- 多变体使用 `variant-playback`，在同组内分别指定选择、随机开关和正整数间隔。组合选项值为 0，每种独立变体使用不同的正整数和独立开关。`order` 每个变体只出现一次。其他普通控件沿用基础与高级分组。

## 背景亮度

新原生包建议采用以下声明。已有壁纸保留原 ID、范围、存储单位和默认值，避免放置两个功能相同的滑块。若控件存储倍数且标有 ×，面板会在背景总亮度位置将 1× 显示为 100%。具有非线性映射的旧控件继续按自己的刻度显示。

```json
{"id":"backgroundBrightness","type":"slider","label":"背景亮度","surface":"background","appearance":"brightness","advanced":false,"min":0,"max":200,"default":100,"step":1,"unit":"%"}
```

作者渲染器需读取真实数值。在前景合成之前调节背景 RGB，保持 Alpha 和预乘关系。未提供字段时取 100%。保留星云、灯饰等局部亮度。以相同时间和相同按键比较亮度两端和默认值，在 0% 背景不透明度下检查前景完全一致。纯黑底色相乘仍为黑色，可选非黑主题复核。带渐变的作品需要播放到过渡结束后再读回。

## 加入新控件时的回归

1. 在[离线检查器](../../tools/wallpaper_parameters.py)与[播放器](../../native/windows-player/src/PackSettings.cpp)中检查同一组正常和异常样例。协议有变化时也要检查旧面板与旧播放器。
2. 检查[参数面板](../../apps/manager/src/pack_ui.rs)在切换选项、打开高级区与恢复默认时的显示。预览期间核对包 ID 和修订号，切包后忽略旧回执。预览不应改写持久设置，保存后重载应一致。
3. 按[预览与验收](verification.md)验证真实渲染。检查默认值、两端、随机范围、关闭效果、持续按下与恢复。参数被接受只能说明通信和校验通过，视觉影响还需要回读或实机验证。

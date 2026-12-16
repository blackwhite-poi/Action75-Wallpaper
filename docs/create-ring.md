# 跟做一款「薄荷光环」

取得本仓库（页面上方 **Code → Download ZIP**），解压后进入 `skills/action75-wallpaper-author`。在此目录打开 PowerShell，用已安装的 Python 3 运行：

```powershell
python -m pip install Pillow
python scripts/create_ring.py ./mint-ring --id mint-ring --name "薄荷光环"
```

在控制台选择 **壁纸库 → 导入 → 壁纸文件夹 → mint-ring**，点击新壁纸，再按一个键。青色光环会从键位向外展开。下图是 0.3.8 播放器加载这份示例后的实际画面。

![薄荷光环示例的按键触发画面](images/mint-ring.jpg)

想换动画，编辑成品中的 `ring.png`；想换底色或底图，编辑 `base.png`；想调整面板，编辑 `settings.json`。`manifest.json` 把这些文件关联起来。把整个 `mint-ring` 文件夹交给其他用户，他们就可以通过同一个入口导入。

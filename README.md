# Ptyxis 壁纸

给原生 GNOME Ptyxis 的每个标签页加一张背景图。打开新标签时随机换图，也可以在 Ptyxis 的 **「壁纸…」** 菜单中预览、选择和导入，或用 `pwall` 在终端里直接操作。

## 安装

本项目面向 Linux 上由系统包安装的 Ptyxis，构建和启动检查已在 Fedora 45、Ptyxis 50.1 上通过。需要 `/usr/bin/ptyxis`、GTK 4、libadwaita 和 GTK 4 版 VTE；Flatpak 版未适配。安装只改当前用户的启动入口，不替换系统二进制。

```bash
sudo dnf install git ptyxis gcc glib2-devel pkgconf-pkg-config python3-pillow desktop-file-utils
git clone https://github.com/zx539/ptyxis-wallpaper.git
cd ptyxis-wallpaper
/usr/bin/python3 install.py
```

建议克隆到固定位置，项目路径不要含空格或冒号。安装脚本会创建 `~/壁纸`，并把 `pwall`、`underground-photo` 和 Ptyxis 启动器注册到 `~/.local/bin`。关闭所有 Ptyxis 窗口，从应用菜单重新打开，再把图片放到 `~/壁纸` 或按下文导入。如果找不到 `pwall`，请确认 `~/.local/bin` 已加入 `PATH`。

## 使用

### 图形界面

打开 Ptyxis 右上角主菜单，选择 **「壁纸…」**。点缩略图即可把壁纸应用到当前标签，也可以选择 **「随机换一张」** 或 **「导入并应用…」**。

### 命令行

```bash
pwall help                         # 查看完整帮助（也可用 -h、--help）
pwall pool help                    # 只看随机池命令
pwall list                         # 列出图片和编号；也可用 pwall ls
pwall switch                       # 为当前标签随机换一张
pwall switch 2                     # 选列表中的第 2 张
pwall switch '文件名.png'           # 按文件名选择
pwall add ~/Downloads/新图.png      # 把图片移入 ~/壁纸，并应用到当前标签
pwall join ~/Downloads/新图.png     # 与 add 相同
```

```bash
pwall pool list                   # 查看当前 Ptyxis 实例的随机池
pwall pool remove 2               # 挪出图库第 2 张，不删除图片
pwall pool add '席拉.png'          # 把图库里的图片挪入随机池
pwall pool replace 3 '席拉.png'    # 用池外图片替换池内的一张（满池时也能替换）
```

直接运行 `pwall` 也会显示完整帮助，查看帮助不需要打开 Ptyxis。`underground-photo` 是同一个命令的长别名。`pwall list` 列出图库，可以在其他终端运行。`switch`、`add` 和 `pool` 要在目标 Ptyxis 标签的本地 Shell 中运行；`pool` 使用 `pwall list` 的图库编号，也接受文件名。

### 壁纸规则

- 打开一个实例的首个终端窗口时，从 `~/壁纸` 随机抽最多五张作为候选。同一实例的多个窗口共享随机池；关掉最后一个终端窗口就清空，下次重新抽，不保存池名单。
- 新标签从池内随机选图，有其他可用候选时避开上一次的随机结果；先显示终端，壁纸未命中缓存时在后台解码，空闲时再逐张预热其他候选。切回旧标签时仍用原来的壁纸，修改随机池不会刷新已经打开的标签。
- 池满时，请用 `pwall pool replace` 一进一出。池空时，新标签显示纯色；池内文件缺失或损坏时尝试池内其他候选，不自动从池外补位。会话中新放入图库的图片需手动入池，或等下次抽选。
- 手动选用池外壁纸仍要求当前窗口有至少六个标签。导入仍会验证图片、**移动原文件**并应用到当前标签，但不自动入池；图库已有五张时，导入额外图片也要求当前窗口有至少六个标签。导入遇同名会加编号，不覆盖原图。
- 支持 PNG、JPEG、WebP、GIF、BMP 和 TIFF。动画只显示一帧。背景按比例铺满，不改变原图；图库按页加载缩略图，最多缓存五张缩放后的背景。
- 要调整底色，编辑 [`background.css`](background.css) 中 `.ptyxis-image-surface` 的 `rgba(16, 16, 24, 0.45)`。最后的数值越小，壁纸越明显，文字不受影响。保存后重新打开 Ptyxis。

## 更新、恢复与检查

系统更新 Ptyxis 后，旧补丁会跳过加载，Ptyxis 仍能正常启动。如果新版本的界面模板兼容，可在项目目录运行 `/usr/bin/python3 install.py` 重新生成补丁，再关闭所有 Ptyxis 窗口并重新打开。如果菜单仍未出现，可用 `~/.local/bin/ptyxis --version` 检查启动路径。

要恢复系统的 Ptyxis 启动入口，在项目目录运行：

```bash
/usr/bin/python3 install.py --uninstall
```

卸载只删除指向当前项目的启动链接，保留 `~/壁纸`、Ptyxis 配置和项目文件。

仅构建和检查命令，无需注册桌面入口：

```bash
/usr/bin/python3 build.py
./ptyxis-launch --version
./pwall list
```

构建脚本会从本机的 [Ptyxis](https://gitlab.gnome.org/chergert/ptyxis) 提取界面资源。生成文件和原版源码的本机参考副本不纳入仓库。

如已安装 Mutter 和 `dbus-run-session`，可在构建后用 `/usr/bin/python3 test-integration.py` 在临时 HOME、独立 D-Bus 和无头 Wayland 显示器下回归测试随机池。测试不会打开当前桌面的窗口。

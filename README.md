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
pwall list                         # 列出图片和编号；也可用 pwall ls
pwall switch                       # 为当前标签随机换一张
pwall switch 2                     # 选列表中的第 2 张
pwall switch '文件名.png'           # 按文件名选择
pwall add ~/Downloads/新图.png      # 把图片移入 ~/壁纸，并应用到当前标签
pwall join ~/Downloads/新图.png     # 与 add 相同
```

直接运行 `pwall` 会显示帮助。`underground-photo` 是同一个命令的长别名。`list` 可以在其他终端运行；`switch` 和 `add` 需要直接在要操作的 Ptyxis 标签的本地 Shell 中运行。

### 壁纸规则

- 第一个标签随机选图。多张壁纸可用时，新标签会避开上一次的随机结果；切回旧标签时，它会保留原来的壁纸。
- 随机池最多五张。当前窗口有六个或更多标签时，可以手动选用或导入额外壁纸。关闭标签不会删除任何图片。
- 导入会验证图片并**移动原文件**；若目录中已存在同名文件，导入文件会自动加编号，不覆盖原图。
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

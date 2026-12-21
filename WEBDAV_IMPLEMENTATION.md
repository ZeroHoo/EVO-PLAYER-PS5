# EVO Player v0.14.5 — WebDAV 协议低冲突实现包

本补丁包基于 `EVO-PLAYER-PS5` 最新 `main` 分支（`v0.14.5`）源码结构制作，采用 **「独立模块 + 单点薄钩子（Thin Hook）」** 架构，90% 以上新代码位于纯新增文件中，且保持 `evo_net.c`、`evo_smb_io.c`、`FtpClient.cpp`、`SmbClient.cpp`、`PlaybackController.cpp`、`package-app.sh`、`assets/rml/*` 与 `third_party/ps5-homebrew-ui` **零修改**，最大限度减少后期同步上游代码时的合并冲突。

## 一、一键编译带版本号的 PS5 `.pkg`

在 `EVO-PLAYER-PS5` 仓库根目录（需已安装 Docker Desktop 并执行过 `docker compose build` 与 `./scripts/build-ffmpeg.sh --profile minimal --install`）执行：

```bash
# 1. 解压补丁包覆盖至仓库根目录
tar -xzf evo-webdav-v0.14.5-patch-bundle.tar.gz --strip-components=1

# 2. 一键注入薄钩子 + 跑全量宿主机单测 + 编译带版本号的 PS5 .pkg
./scripts/build-webdav-pkg.sh
```

完成后会在以下路径生成带版本号的最终安装包：
- `output/pkg/EVOPlayer-v0.14.5-webdav.pkg`

如需同时输出给 ShadowMountPlus 用的 `.ffpfsc`，可追加执行：
```bash
docker compose run --rm ps5-dev ./scripts/package-app.sh --ffpfsc --pkg
```

## 二、4 提交低冲突 Git 维护流

验证通过后运行：
```bash
bash scripts/commit-webdav-stack.sh
```
以后每次同步远程最新代码只需：
```bash
git fetch origin && git rebase origin/main
```

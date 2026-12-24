# EVO Player v0.14.5 — WebDAV + Home 固定目录（低冲突完整包）

本补丁包基于 `EVO-PLAYER-PS5` `v0.14.5`，包含完整 WebDAV (HTTP/HTTPS + Alist 302 剥离鉴权) 以及 **Home 页面 WebDAV 目录固定（UI + JSON 双支持）**。

## 一、从已有 `feature/webdav` 分支平滑升级

```powershell
tar -xzf ..\evo-webdav-v0.14.5-homepin-bundle.tar.gz --strip-components=1
python scripts/apply-webdav-hooks.py --check
python scripts/apply-webdav-hooks.py --apply
git add -A
git commit -m "webdav: add Home screen pinned folders (UI + JSON dual support)"
git push
```

## 二、Home 固定目录使用方式

* **PS5 界面操作**：
  * 进入 WebDAV 目录内部：按 **△（Triangle）** 固定/取消固定光标所在子文件夹（或当前目录）到 Home。
  * 在 `Network Storage` 服务器列表：选中 WebDAV 卡片按 **□（Square）** 固定/取消固定该服务器根目录到 Home。
  * 在 Home 底部 `Library` 栏：选中固定的 WebDAV 磁贴按 **×** 一步直达该目录；按 **OPTIONS** 取消固定。
* **JSON 配置**：
  * 多子目录文件：`/data/evoplayer/evo_webdav_home_pins.json`
  * 服务器根目录标志：`/data/evoplayer/evo_network_shares.json` 内添加 `"pinToHome": true`

# Huawei Mouse CD28S for macOS

[English](README.md) | 简体中文

一个用于 HUAWEI Mouse CD28 / CD28S（华为星跃鼠标 GT）的 macOS 原生小工具：调整 DPI 档位与回报率，并屏蔽星闪接收器的周期“幽灵事件”上报，避免屏幕被异常唤醒。

![Huawei Mouse CD28S](img/cn.png)

## 功能

- **DPI：** 4 个档位。用滑块或输入框调整当前激活档位的 DPI（100–30000，步进 50）。
- **回报率：** 125 / 250 / 500 / 1000 / 2000 / 4000 / 8000 Hz。8000 Hz 仅限有线；星闪接收器模式下会自动按 4000 Hz 写入。回报率是设备 profile 级设置，4 个 DPI 档位共用。
- **防止幽灵事件：** 可选的 root 守护进程（`--seize-daemon`）独占星闪接收器的复合 HID 接口（Usage Page 1 / Usage 6），阻止周期 Consumer 上报唤醒屏幕。
- **自动刷新：** 界面每 2 秒检查一次变化。守护进程独占接口时会自己查询鼠标 profile，轮询期间不会释放独占。
- **界面：** 暗色紧凑窗口（580×180）；支持英文、简体中文、繁体中文、日语、韩语，跟随系统语言。关闭窗口即退出 App。

## 环境要求

- macOS 13 及以上
- HUAWEI Mouse CD28 或 CD28S（星闪接收器或 USB）
- “输入监控”权限
- 开启防止幽灵事件需要管理员密码

## 安装

1. 从 Releases 下载 `Huawei Mouse CD28S.dmg`，或在本地构建。
2. 打开 DMG，将 **Huawei Mouse CD28S** 拖入 **Applications**。
3. 打开 App，在 **系统设置 → 隐私与安全性 → 输入监控** 中添加 `Huawei Mouse CD28S.app` 并打开开关，然后重新启动 App。
4. 点击「开启防止幽灵事件」并输入管理员密码。

App 使用 ad-hoc 签名。每次重新构建后 cdhash 会变化，需要在「输入监控」中移除旧条目并重新添加。重启电脑后需要再次开启防护；App 未安装开机自启的 LaunchDaemon。

## 构建

需要 Xcode 命令行工具，以及通过 `rustup` 安装的较新稳定版 Rust（使用 Rust 1.101 测试）。

```sh
./build_app.sh   # 生成 dist/Huawei Mouse CD28S.app
./make_dmg.sh    # 生成 dist/Huawei Mouse CD28S.dmg
```

`make_dmg.sh` 会短暂调用 Finder 设置 DMG 窗口布局。重新生成 `assets/AppIcon.icns` 或 DMG 背景图需要安装 Pillow 的 Python 3；生成好的资源已包含在仓库中。

## 说明

1. 只在 MBP M1 Pro（macOS 15.3.1）上测试过，其它设备及系统未测试。
2. 若发现无法使用或有 bug，可以 fork 本仓库进行修改（也可以使用 AI）。
3. 开源协议：MITNC-1.1（MIT + No Capture），见 [LICENSE](LICENSE)。

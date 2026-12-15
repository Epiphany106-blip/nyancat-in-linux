> ## ⚠️ 先读这条：运行时不要切换终端（VT）
>
> **程序跑起来以后，不要按 `Ctrl+Alt+F1..F12` 切到别的终端。** 它正持有显卡的 DRM master，
> 切走会触发内核收回 master + 桌面重新 modeset，显卡管线会进入一个很别扭的状态。
> 历史版本用阻塞提交，实测能把**整机**搞死到 `Ctrl+Alt+Del` 都没反应。
>
> **想退出：按 `ESC`（或 `q` / `Ctrl+C`）。想安全试：加 `--timeout 20`，到点自己退。**
>
> 万一已经切了、黑屏/卡死/键盘没反应，只能硬重启：按住 **`Alt` + `SysRq`（`PrintScreen`）**，
> 依次按 **`R` `E` `I` `S` `U` `B`**，每个键间隔 1~2 秒（R 交还键盘 → E 结束进程 →
> I 杀残留 → S 同步磁盘 → U 只读挂载 → B 重启）。顺序别乱，`S`/`U` 之后再 `B` 才不会丢数据。

---

# nyancat-in-linux

[![build](https://github.com/Epiphany106-blip/nyancat-in-linux/actions/workflows/build.yml/badge.svg)](https://github.com/Epiphany106-blip/nyancat-in-linux/actions/workflows/build.yml)

在 Linux 的**显卡图层**（DRM/KMS overlay plane）上直接画彩虹猫。不开窗口、不占终端、
不做字符画：像素按 ARGB8888 写进显存缓冲，由显卡扫描输出，猫和彩虹以外的地方是透明的，
背后的控制台文字照样看得见。

![demo](docs/demo.gif)

[▶ 视频演示（49s / 1920×1080@60）](https://cdn.jsdelivr.net/gh/Epiphany106-blip/nyancat-in-linux@main/docs/demo.mp4)

真实 tty 录屏，前 8 秒已裁掉；录屏带音乐，仅作演示。上面动图是其中 6 秒。
（视频走 jsDelivr CDN：GitHub 的 raw 链接一律 `application/octet-stream`，浏览器只会下载不放。）

## 它是什么 / 不是什么

- 是：一个单文件 C 程序，直接用 `/dev/dri/cardN` + KMS atomic 把一块 overlay plane 挂到 CRTC 上。
- 不是：X11/Wayland 客户端、终端里的 ASCII 动画、需要合成器配合的东西。

## 系统要求

- Linux + 已加载的 KMS 驱动（i915 / amdgpu / vkms 都行）；
- 显卡驱动要暴露**支持 ARGB8888 的 overlay plane**（用 `--list` 查）；
- 用 root 从**纯文本 tty** 运行（桌面里的终端一定失败，见下）。

NVIDIA 闭源驱动的 `nvidia-drm` 会暴露 overlay plane，但能不能真的提交看运气，实测有环境可以。

## 编译

```bash
sudo apt install build-essential pkg-config libdrm-dev   # Debian/Ubuntu
sudo zypper install gcc make pkg-config libdrm-devel    # openSUSE
make
```

产物是 `./nyan_overlay`。也可以 `sudo make install`（装到 `/usr/local/bin`）。

## 运行

1. `Ctrl+Alt+F4` 切到一个**纯文本** tty（F1/F2/F3 常常被 Xorg/桌面占着）；
2. 登录后：

```bash
sudo ./nyan_overlay
# 想连音乐一起：
sudo ./nyan_overlay --music /path/to/gb.mp3
# 第一次试，建议让它自己退：
sudo ./nyan_overlay --timeout 20
```

3. **按 `ESC` 退出**（图层撤掉，控制台原样恢复）。

## 参数

| 参数 | 作用 |
| --- | --- |
| `--music FILE` | 用 ffplay 循环播放（`-loop 0`），ESC 时一起停掉 |
| `--timeout S` | S 秒后自动退出，最安全的测试方式 |
| `--scale N` | 1 个舞台单位（Scratch 480×360）= N 屏幕像素，默认 `屏高/360` |
| `--fps F` | 刷新帧率，默认 60 |
| `--card N` | 强制用 `/dev/dri/cardN`（多显卡） |
| `--plane N` | 强制用某个 overlay plane id |
| `--list` | **只读**诊断：列出每张卡的接口与图层，不接管显示，桌面里也能跑 |
| `--debug` | 每秒打印一行状态（fps / 缓冲 / 脏区 / 缩放） |
| `--version` / `--help` | 版本 / 帮助 |

按键：`ESC` `q` `Ctrl+C` 退出；`SPACE` 切换原作品里"点一下鼠标"的 `cameray=-90 / 缩放=0.7` 状态。

## 为什么必须从 tty 跑

X / Wayland 合成器**一直持有** DRM master，这是内核的互斥机制，不是权限问题，加 `sudo` 也没用。
所以：

```bash
# 桌面里的 Konsole 里：
[跳过] card1: 拿不到 DRM master (Device or resource busy) —— 被 X / Wayland 占着
没有可用的显卡。
```

先看能力，再跑：

```bash
./nyan_overlay --list      # 每张卡：驱动名 / 接口通断 / 图层类型 / 是否 ARGB8888
```

## 工作原理

1. 打开 `/dev/dri/cardN`，`drmSetMaster` 拿到主控权；
2. 找接了显示器的 connector → encoder → 活动 CRTC，读当前模式（**不改模式**，控制台画面保留）；
3. 找一块 `DRM_PLANE_TYPE_OVERLAY` 且支持 `DRM_FORMAT_ARGB8888` 的 plane；
4. `drmModeCreateDumbBuffer` 申请线性显存 + `drmModeAddFB2` 建帧缓冲，CPU 直接写像素；
5. `drmModeAtomicCommit`（**只提交本 plane 的属性**，三缓冲轮转，`DRM_MODE_ATOMIC_NONBLOCK`）；
6. 退出时 `CRTC_ID=0 / FB_ID=0` 摘掉图层 → `RmFB` → 销毁 dumb buffer → `drmDropMaster`。

安全设计（都被事故教过）：

- **不做任何阻塞提交**：阻塞 commit 在 VT 被切走时会等一个永不完成的 flip，进程进 D 状态并占住
  DRM 锁，整机跟着死；
- 每帧 `drmIsMaster()` 校验，master 一被收回立刻撤层退出；
- 提交失败不立刻退：软失败（EBUSY）重试同一张缓冲，硬错误等 5 秒；连续拥塞 10 秒才放弃；
- 脏区按**每张缓冲**各记一份（三缓冲轮转下共用一份会留脏图案）；
- `atexit` + 常见信号统一走清理；stdout 行缓冲，被强杀也能在日志里留到最后一行。

## 关于动画逻辑

移植自**作者自己写的** Scratch 作品（`.sb3`，TurboWarp，60 FPS）；造型/彩虹素材也来自这个作品：

- 猫 = 主体本体，**12 个造型 = 6 张图按 1→2→3→4→5→6 重复一遍**，每 0.06 s `next costume`，
  造型号 > 12 回到 `nyancat`（见 `docs/costumes.png`）；
- 摆动 = `加速度` 三角波（`repeat 40 +0.0125` 之后 forever `±80 × ∓0.0125`）积分到 `角色世界x`；
- 彩虹 = 隐藏的 `id=0` 克隆体每 8 帧在 `(x, y±2)` 再造一个克隆，子克隆每帧 `move(x-3, y)`，
  `x < -330` 删除；
- `move x y`：`屏幕 = (世界-相机) × 缩放`，`size = 50 × 缩放 %`；
- 猫造型 544×336@2x → 272×168 单位，彩虹段 100×210@2x → 50×105 单位（各 50% 后 136×84 / 25×52.5）。

省略：背景1/2、遮挡角色的 SVG 造型、"你已经 Nyan 了 X 秒了"列表、`nyan` 那一轨（`--music` 只循环 `gb`）。

## 音乐（仓库里不放音频）

仓库**不包含**任何音频文件。演示里的 `gb` 音乐来自 <https://nyan.cat>（原作者 daniwell 的 Nyan Cat 曲），
想要就自己去 nyan.cat 下载，然后用 `--music` 指给程序：

```bash
sudo ./nyan_overlay --music /path/to/你下载的/gb.mp3
```

`--music` 只调用本机的 `ffplay` 循环播放你给的文件，仓库里没有分发音频；
`docs/demo.mp4` 是带声音的录屏，仅作演示，不想带声音自己重打包即可（`ffmpeg -i demo.mp4 -c:v copy -an demo-muted.mp4`）。

## CI

`.github/workflows/build.yml`：每次 push/PR 在 `ubuntu-latest` 上装 `libdrm-dev` 编译并跑
`./nyan_overlay --help` 冒烟测试，上传产物；打 `v*` tag 时自动把二进制挂到 Release。

## 许可

MIT，见 [LICENSE](LICENSE)。

---

### English TL;DR

Draws a Nyan Cat **directly into a DRM/KMS overlay plane** (ARGB8888, per-pixel alpha) on Linux —
no window, no compositor, no ASCII art. Requires root on a **text VT** (a compositor holds DRM master).
Build with `make` (needs `libdrm-dev`), run `sudo ./nyan_overlay`, quit with `ESC`.
**Do not switch VTs while it runs**; if the machine wedges, use `Alt+SysRq` then `R E I S U B`.

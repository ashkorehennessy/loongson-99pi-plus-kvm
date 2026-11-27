# Loongson 99Pi Plus KVM

面向龙芯 2K0300 久久派 Plus 的轻量级 IP-KVM。视频由 MS2109 UVC
采集卡输出 MJPEG，键盘和鼠标通过 UART 驱动 CH9329，也保留了 ESP32-S3
USB HID 固件作为备选后端。

项目针对定制内核 + ImmortalWrt 用户空间环境开发，不替换久久派 Plus
原有的 U-Boot、内核或设备树。

## 预览

![99Pi Plus KVM Web 界面](docs/preview.png)

## 功能

- 浏览器内显示 uStreamer MJPEG 画面
- MS2109 HDMI 音频采集，浏览器按需播放且无人收听时保持空闲
- CH9329 键盘、绝对鼠标、按键和滚轮
- BIOS、GRUB、rEFInd 等操作系统启动前环境可用
- Ctrl+Alt+Del、Alt+F4、Win、F1–F12 等远程快捷键
- 自动释放键鼠状态和 UART 盲发模式
- 按真实视频区域换算绝对鼠标坐标，忽略 letterbox 黑边
- 静态画面相同帧丢弃
- 三个一键视频预设：720p20、720p15、1080p8
- GPIO 模拟电源键，支持短按开关机和二次确认的长按强制关机
- 类 SolusVM 的文本粘贴，按美式键盘布局限速模拟逐键输入
- LuCI 配置、状态显示和服务重启
- 视频与键鼠服务分离，切换预设不会中断控制通道
- 采集卡冷启动未就绪或重新插入后，视频服务会持续重试并自动恢复
- 最后一个 KVM 客户端离开后按配置休眠采集，重新打开页面自动唤醒
- **N5105 硬件 H.264 级联模式（可选）**：99Pi Plus 在局域网高帧率搬运 MJPEG（最高实测 1080p60），由 x86_64/N5105 路由器通过原生 Intel VAAPI 实时硬解/硬编为低延迟逐帧 fMP4 H.264（浏览器普通 HTTP/MSE 播放），两机自动互斥——Hub 上线时锁定 99Pi 直连界面，Hub 离线超过 5 秒后 99Pi 自动回退至低画质独立应急模式

## 目录

```text
.
├── kvm/                        99Pi Plus 核心包（WebSocket、UART/CH9329、互斥级联）
│   ├── src/                    kvm-daemon、kvm-audio、共用协议头
│   └── files/                  procd 服务、UCI 配置和 Web UI
├── luci-app-loongson-kvm/      99Pi Plus LuCI 配置页
├── kvm-hub/                    N5105 级联 Hub 核心包（VAAPI H.264 fMP4 转码 + 控制/音频代理）
├── luci-app-loongson-kvm-hub/  N5105 级联 Hub LuCI 配置页
├── vaapi/                      N5105 原生 x86_64_musl VAAPI 依赖包（libva-drm、intel-gmmlib、
│                               Gen11 裁剪版 intel-media-driver、私有隔离 kvm-ffmpeg-vaapi）
├── firmware/esp32-s3/          ESP32-S3 USB HID 备选固件
├── tools/ch9329-config.py      CH9329 波特率配置工具
└── LICENSES/                   许可证文本
```

## 硬件连接

当前推荐使用 CH9329：

```text
99Pi UART TX  ─── CH9329 RX
99Pi GND      ─── CH9329 GND
CH9329 USB    ─── 被控电脑
MS2109 USB    ─── 99Pi USB Host
MS2109 HDMI   ─── 被控电脑 HDMI 输出
99Pi GPIO 66  ─── 继电器模块 IN（默认高电平触发）
99Pi 3.3V/GND ─── 继电器模块 DC+/DC-
继电器 COM/NO ─── 并联主板 PWR_SW 两针
```

UART 使用 `115200 8N1`。久久派 ttyS0 的 RX 路径不可靠，因此默认启用盲发，
不依赖 CH9329 ACK。CH9329 初次配置可使用：

```sh
python3 tools/ch9329-config.py /dev/ttyUSB0 --current-baud 9600 --baud 115200
```

电源控制默认使用已经在久久派 Plus 上验证过的 sysfs GPIO 66，短按 400 ms、
长按 5 s。继电器应使用常开触点 `COM + NO`；可在 LuCI 的“电源”页修改 GPIO、
有效电平和按压时长。连接主板前应先观察模块指示灯或测量触点，确认启动时保持释放。

## 加入 ImmortalWrt 源码树

作为自定义 feed 使用：

```sh
echo 'src-git loongson_kvm https://github.com/ashkorehennessy/loongson-99pi-plus-kvm.git' >> feeds.conf.default
./scripts/feeds update loongson_kvm
./scripts/feeds install -a -p loongson_kvm
make menuconfig
```

选择：

```text
Utilities  ---> loongson-kvm
LuCI       ---> Applications ---> luci-app-loongson-kvm
```

然后按正常 ImmortalWrt 流程编译，或只编译相关包。

## 安装

从 GitHub Releases 下载与目标架构匹配的 APK，然后执行：

```sh
apk add --allow-untrusted \
  /tmp/loongson-kvm-0.3.1-r1.apk \
  /tmp/luci-app-loongson-kvm-0.3.1-r1.apk

/etc/init.d/kvm enable
/etc/init.d/kvm-video enable
/etc/init.d/kvm restart
/etc/init.d/kvm-video restart
```

KVM 页面由系统自带的 uHTTPd 提供，入口为：

```text
http://设备地址/kvm/
```

默认端口：

- `80/tcp`：uHTTPd 提供的常驻 KVM 入口（`/kvm/`）
- `8080/tcp`：按需启动的 MJPEG
- `8081/tcp`：键鼠 WebSocket
- `8082/tcp`：PCM 音频 WebSocket

LuCI 入口位于“服务 → KVM”。

默认在最后一个控制客户端断开 300 秒后停止 uStreamer，使 MS2109 退出采集状态；
再次打开 `/kvm/` 会通过控制 WebSocket 自动唤醒视频。休眠会被被控电脑视为 HDMI
显示器拔出，可在 LuCI 关闭“空闲时休眠视频”以保持 EDID/显示器常驻。KVM 页面在线
期间不会休眠；页面连接后电源按钮还会等待 3 秒，避免电脑启动早于 HDMI 就绪。

“文本粘贴”将浏览器中的内容转换为 USB HID 按键，以每个字符约 30 ms 的节奏
排队发送，适合输入命令、地址和配置内容。当前支持美式键盘布局下的可打印 ASCII、
换行和 Tab；非 ASCII 字符会被跳过，文本不会写入日志，加入队列后输入框会立即清空。
发送期间可点击“取消”，按真实键盘、释放全部或断开控制连接也会清空队列并释放按键。

## N5105 硬件 H.264 级联模式

适用于 99Pi Plus 与具备 Intel 核显（如 Jasper Lake N5105）的 x86_64 OpenWrt/ImmortalWrt
路由器处于千兆局域网互联、但通过 EasyTier / WireGuard 等隧道远程访问的场景：

```text
浏览器 (HTTP + WS/MSE H.264)
   │  :80 (/kvm/) + :8081 (kvm-v1 / kvm-video-v1 / kvm-audio-v1)
   ▼
N5105 路由器 (loongson-kvm-hub + Intel VAAPI)
   │  千兆局域网：高帧率 MJPEG (:8080) + 级联控制租约 (:8081) + 按需音频 (:8082)
   ▼
龙芯 99Pi Plus (loongson-kvm) ──► MS2109 HDMI + CH9329 + GPIO 电源
```

- **自动互斥与高可用回退**：
  - `kvm-hub` 启动后主动连接 99Pi `:8081` 注册级联租约并每秒心跳；99Pi 立即锁定直连 Web 页面并拒绝非 Hub 控制/音频连接，仅在 Hub 有观众连入时以高画质无丢帧参数（`--buffers 2 --tcp-nodelay`，关闭 `--slowdown` 与 `--drop-same-frames`）搬运 MJPEG。
  - 当 N5105 停止 `kvm-hub`、重启或断网超过 5 秒，99Pi 自动释放键鼠、清理 `/tmp/kvm-video-cascade.env` 临时覆盖参数，恢复原本 UCI 中配置的低画质独立应急模式。
- **纯原生零 Docker VAAPI 管线**：
  - `vaapi/` 提供面向 `x86_64_musl` 的原生包：`libva-drm`、`intel-gmmlib`、仅保留 Gen11 的裁剪版 `intel-media-driver`，以及安装在私有路径 `/usr/lib/kvm-hub` 的裁剪版 `kvm-ffmpeg-vaapi`（不与系统 `ffmpeg` 冲突）。
  - 转码链路全程在 VAAPI 显存中完成：`mjpeg_vaapi → scale_vaapi(nv12) → h264_vaapi (Constrained Baseline, CQP, async_depth=1)`，配合 `frag_custom` 逐帧 fMP4 封装与浏览器 MSE 自动追帧，普通 HTTP 直接可用。
- **实测表现（N5105 + 99Pi Plus 千兆直连，170 Hz 源屏拍照对比）**：
  - `1080p60` 档位：Glass-to-Glass 延迟约 **30–35 ms**（99Pi 单核约 84%、局域网 ~197 Mbps；N5105 `kvm-hub` CPU 约 8%、`VmRSS` 约 22 MB）
  - `1080p30` 档位：Glass-to-Glass 延迟约 **70–77 ms**（1080p H.264 外网码率约 1 Mbps 级，适合日常默认使用）
  - 空闲待机：N5105 立即停止转码释放核显（`VmRSS` 约 14 MB），超时后通知 99Pi 休眠采集卡。

N5105 侧安装完成后，LuCI 入口位于“服务 → KVM Hub”，网页入口为 `http://路由器地址/kvm/`。

## HDMI 音频

MS2109 同时提供 UVC 视频和 USB Audio Class 音频接口。专用内核需要启用：

```text
CONFIG_SND=y
CONFIG_SND_PCM=y
CONFIG_SND_USB_AUDIO=y
```

默认通过原生 ALSA 设备 `hw:CARD=U0x345f0x2109,DEV=0` 读取 48 kHz、
16-bit HDMI PCM，并在网页端按“开启声音”
后才开始采集。单声道约占 768 kbit/s，双声道约占 1.536 Mbit/s；可在 LuCI
的“音频”页切换。使用 ALSA card ID 而不是 `card0`，因此声卡编号变化不会选错设备。
为兼容“定制 6.9 内核 + ImmortalWrt 用户空间”，核心 APK 私有携带 `libasound`
及直接访问硬件 PCM 所需的最小 ALSA 配置，
不会依赖或安装 ImmortalWrt 构建出的其他内核版本的 `kmod-sound-core`。

## ttyS0 控制台共存

可以保留 `console=ttyS0,115200` 以观察 U-Boot 和内核早期启动，但建议停止
ttyS0 登录终端，并在 `/etc/rc.local` 的 `exit 0` 之前加入：

```sh
dmesg -n 1
```

这样可减少运行期 printk 与 CH9329 数据包争用。删除 ttyS0 登录终端前请确认
网络管理通道可靠。

## 安全边界

当前项目面向可信局域网或私有组网，没有应用层登录认证。不要把 8080、8081 和 8082
直接映射到公网；接入 EasyTier、WireGuard 等网络时，应使用强密钥和防火墙限制
可访问节点。

## 已知限制

- MS2109 不支持通过 `VIDIOC_S_JPEGCOMP` 调节硬件 JPEG 质量。
- MJPEG 带宽明显高于 H.264；本项目优先选择低延迟和低 CPU 占用。
- 相同帧丢弃降低的是静态场景平均带宽，不降低持续变化画面的峰值带宽。
- ttyS0 仍是内核控制台时，紧急 printk 理论上仍可能与 UART 数据交错。

## 作者

OpenAI Codex `<codex@openai.com>`

## 许可证

- `kvm/`、`kvm-hub/`、`firmware/` 和 `tools/`：GPL-2.0-only
- APK 私有携带的 alsa-lib 与 `vaapi/kvm-ffmpeg-vaapi`：LGPL-2.1-or-later
- `vaapi/libva-drm`、`vaapi/intel-gmmlib`、`vaapi/intel-media-driver`：MIT / BSD-3-Clause
- `luci-app-loongson-kvm/` 和 `luci-app-loongson-kvm-hub/`：Apache-2.0

完整文本见 `LICENSES/`。

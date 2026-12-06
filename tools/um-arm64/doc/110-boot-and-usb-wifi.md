# 启动流程与外接 USB 网卡

本文是这台手机上可复现的操作流程：启动 UML 内核 → `umslirp` 提供 `vec0` 网络 →
Debian/systemd 起来 → 把 OTG 口上的 Realtek RTL8812AU 通过 USB/IP 接进 guest →
`wlan0` 关联并联网。

对应构件（2026-12-02）：

| 构件 | 路径 |
| --- | --- |
| 内核 | `~/linux-um-arm64/linux`（SMP，`rtw88_8812au` 内建） |
| 镜像 | `~/uml/disk.img`（Debian 12，systemd） |
| 运行目录 | `~/uml/`（日志在 `logs/`） |
| 启动脚本 | `uml-start`（源码 `tools/um-arm64/harness/uml-start.sh`） |
| slirp 包装 | `umslirp`（已在 PATH） |
| 主机 USB/IP 服务 | `podroid-usbipd`（已在 PATH；Podroid 里是 `libpodroid-usbipd.so`） |
| guest 侧 attach | 镜像内 `/usr/local/sbin/usbip-attach` |

## 0. 数据流

```
 Android / Termux 侧                     guest (UML)
 ─────────────────                       ───────────
 Podroid/Kalidroid                        systemd → networkd → wpa_supplicant
   UsbManager 授权适配器                        │
   podroid-usbipd 监听 127.0.0.1:3240           │
        │ USBDEVFS_*  ioctl                      │
   RTL8812AU（OTG 口）                          │
                                        vhci_hcd ← TCP ← 10.0.2.2:3240
                                           │
                                     rtw88_8812au → wlan0

 umslirp: libslirp，vec0 地址 10.0.2.15/24，网关 10.0.2.2，DNS 10.0.2.3
```

要点：USB/IP 的 socket 是在 **guest 内部**连出去的（`10.0.2.2` 是 slirp 映射到
宿主机 loopback 的网关），所以 USB 流量和普通网络一样走 `vec0`。这也是为什么
UML 必须带网络启动：没有 `vec0` 就没有 USB。

## 1. 前置检查

内核配置应为（在源码树里）：

```
grep -E 'CONFIG_(SMP|USBIP_VHCI_HCD|RTW88_8812AU|UML_IOMEM_EMULATION)=' .config
```

期望：

```
CONFIG_SMP=y
CONFIG_UML_IOMEM_EMULATION=y
CONFIG_USBIP_VHCI_HCD=y
CONFIG_RTW88_8812AU=y
```

镜像里应有：

- `/usr/local/sbin/usbip-attach`
- `/usr/sbin/wpa_supplicant`、`/usr/sbin/wpa_cli`、`/usr/sbin/iw`
- `/usr/lib/firmware/rtw88/rtw8812a_fw.bin`
- `/etc/systemd/network/20-wlan0.network`（内容 `DHCP=ipv4`）

固件缺失时 `wlan0` 仍会出现，但 `ip link set wlan0 up` 时才会报
`Direct firmware load ... failed with error -2`。

适配器插在手机的 OTG 口，接口是 USB 2.0（high speed）。

## 2. 启动内核

推荐直接用启动脚本。它默认使用 `~/uml/disk.img`、`~/linux-um-arm64/linux`、
8 个 vCPU，会先启动 `podroid-usbipd`，并让 guest 开机自动接入网卡：

```sh
uml-start --ssid "YOUR_SSID" --psk "YOUR_PASSWORD"
```

跑完这条命令就直接落在 `root@uml` 的 shell，`wlan0` 已在后台 attach、关联
（凭据只需给一次，之后存在 `~/uml/share/wpa_supplicant.conf`，再运行 `uml-start`
不必重复带参数）。

常用形式：

```sh
uml-start                          # 用已保存的凭据；没有就只 attach 不关联
uml-start --no-usb                 # 不接 USB，直接开机
uml-start --no-wifi                # 不自动 attach/关联
uml-start --ncpus auto             # 让内核按宿主核数决定
uml-start --init /umarm-init       # 跳过 systemd，直接进 shell
uml-start --usb-dev /dev/bus/usb/001/002
uml-start --keep-usb               # guest 退出后保留 usbipd
uml-start -- --extra=kernel,arg    # 原样追加内核参数
```

脚本做的事：

1. 检查内核、镜像、`umslirp`，并拒绝在另一个 guest 正使用同一镜像时启动
   （`--force` 可覆盖）。
2. 若 `127.0.0.1:3240` 还没有监听，用 `termux-usb -r -E` 弹权限并后台启动
   `podroid-usbipd`，等待端口就绪；日志在 `~/uml/logs/usbipd-3240.log`。
3. 把凭据写进 `~/uml/share/`，通过 `hostfs=` 共享给 guest，并追加
   `umarm.wifi=1`。
4. 前台启动 `umslirp -- 内核 ... ncpus=8 ...`；guest 退出时清理自己启动的 usbipd。

guest 里由 `umarm-auto.service`（`ConditionKernelCommandLine=umarm.wifi=1`）
在 `multi-user.target` 阶段执行 `/usr/local/sbin/umarm-auto`：挂载 hostfs、复制
凭据、执行 `usbip-attach`、等 `wlan0` 出现、启动 `wpa_supplicant` 并让
networkd 走 DHCP。它和自动登录的 getty 并行，所以看到的仍是普通 shell。

该 helper 已装进 `~/uml/disk.img`。如果以后从 `rootfs-build` 重建镜像，用
`tools/um-arm64/harness/install-guest-auto.sh` 再装一次即可。

**成功判据**：控制台出现下面两行（8 核实测从 attach 到拿到 IP 约 24 秒）：

```
umarm-auto: wlan0 associated
umarm-auto: wlan0 got IPv4 <地址>/24
```

拿到地址后可以直接 `ping` 或 `getent hosts deb.debian.org` 验证。

**USB 复位**：这颗 8812AU 在手机 OTG 口上偶尔会在 RF 上电时复位重枚举。
现在会自动恢复：

- host 侧：`usbipd` 发现 fd 失效会主动退出；`uml-start` 的后台看门狗看到
  端口关闭后重新 `termux-usb -r` 请求新节点。Android 在重枚举后会撤销按设备
  授权，所以会再弹一次 USB 权限框，**需要点允许**。
- guest 侧：`umarm-auto.service` 是常驻看门狗（`Type=simple`），会不断重试
  `usbip-attach`，成功后重跑 `wpa_supplicant` 并让 networkd 重新 DHCP。

设备没插或未授权时它会在后台等待，插上/授权后自动恢复。判断是否掉线以
usbipd 日志里的 `REAPURB failed: No such device`（或 `usbfs device gone`）
为准；`termux-usb -l` 在 usbipd 持有设备期间可能返回空列表。

**退出**：guest 内唯一干净的退出方式是 `poweroff -f`（`halt -f` 亦可）；
`exit` 只会让 autologin 的 agetty 重新拉起登录 shell。

镜像里的 `/etc/profile.d/uml-exit.sh`（由 `install-guest-auto.sh` 安装）把交互
shell 的 `exit`/`quit` 映射为 `poweroff -f`。别名只在交互 shell 生效，脚本或
非交互 shell 里的 `exit` 不受影响。正在运行的 guest 可以立即启用：

```sh
install -m 644 /run/umarm-share/uml-exit.sh /etc/profile.d/uml-exit.sh
. /etc/profile.d/uml-exit.sh
```

启用后，在交互 shell 输入 `exit` 或 `quit` 会直接关机。

宿主侧的 `SIGINT`/`SIGTERM` 是 UML 的 fatal handler
（`arch/um/os-Linux/main.c`），属于强制终止；`SIGKILL` 会把 stub 留在
ptrace 停止状态，表现为一堆 `[uml-userspace]` 进程。卡住时用 `uml-stop`：

```sh
uml-stop                              # 默认 ~/uml/disk.img
IMAGE=/path/to/disk.img uml-stop      # 指定镜像
```

它先发 `SIGTERM`、10 秒后 `SIGKILL`，并只在确认没有任何 `ubd0=` 内核后
清理孤儿 stub。`uml-start` 在启动前会自动对镜像执行 `e2fsck -p`（必要时
`-fy`），所以强杀后也能正常再启动。

等价的裸命令（`umslirp` 已在 PATH）：

```sh
umslirp -- ~/linux-um-arm64/linux \
    ubd0=$HOME/uml/disk.img \
    root=/dev/ubda rw mem=1024M ncpus=8 \
    con0=fd:0,fd:1 console=tty0
```

- `umslirp` 自己会追加 `vec0:transport=fd,fd=N,mac=...`，命令里不要再手写 `vec0=`。
- `ncpus=8` 需要 SMP 内核；不写时默认是“宿主核数 - 1”（这台手机是 7）。8 个 vCPU
  都是宿主线程，跑满会轻微超售宿主。
- 同一时间只应有一个 guest 使用镜像；并发写 ext4 会损坏文件系统。
- guest 里 `exit` 只会让 agetty 重新拉起登录 shell；要结束 UML 用 `poweroff -f`。
  如果关机卡住，在 Termux 里 kill 掉 `linux` 进程。

启动后 systemd 进入 `multi-user.target`，`tty0` 上自动登录 root。
如果只想快速进 shell，可把 `init=/umarm-init` 加到命令里，跳过 systemd。

## 3. 主机侧：把适配器交给 usbipd

USB 设备普通 uid 打不开 `/dev/bus/usb/...`，必须先经过 UsbManager 授权拿到 fd。

### 3.1 用 Podroid/Kalidroid（推荐）

1. 打开 Podroid，选 UML 引擎。
2. 插上适配器，在 USB 设备页选中它并同意权限弹窗。
3. App 会为每个设备启动一个 `podroid-usbipd`，监听 `127.0.0.1:3240`，之后的设备
   依次用 `3241`、`3242`…。
4. 每个 usbipd 只导出一个 busid：`1-1`。

### 3.2 Termux 手动启动

`termux-usb -e` 的回调是直接 exec 的，**不经过 shell**，所以 `"$TERMUX_USB_FD"`
这种写法不会展开。用一个包装脚本读环境变量：

```sh
cat > ~/uml/usbipd-wrap.sh <<'EOF'
#!/bin/sh
exec podroid-usbipd -f "$TERMUX_USB_FD" -l 127.0.0.1:3240
EOF
chmod 700 ~/uml/usbipd-wrap.sh

termux-usb -l
# 例：/dev/bus/usb/001/002

termux-usb -r -E -e "$HOME/uml/usbipd-wrap.sh" /dev/bus/usb/001/002
```

- `-E` 把已授权 fd 放进 `TERMUX_USB_FD`，由包装脚本展开后传给 `-f`。
- 看到 `usbipd: listening on 127.0.0.1:3240` 才算就绪。
- `uml-start` 会自动生成同样的包装脚本（`~/uml/usbipd-wrap-<port>.sh`）。

## 4. guest 内：激活 wlan0

用 `uml-start` 时这一步已经自动完成；下面是手工流程，用于排查，或在
`--no-wifi` / `init=/umarm-init` 启动后自己执行。

### 4.1 通过 USB/IP 接入适配器

```sh
usbip-attach
```

默认参数就是 `-r 10.0.2.2 -p 3240 -b 1-1`；多设备时指定端口，例如
`usbip-attach -p 3241`。

成功时打印 `usbip-attach: attached on vhci port N`，随后内核枚举并绑定
`rtw88_8812au`。检查：

```sh
cat /sys/devices/platform/vhci_hcd.0/status
dmesg | grep -iE 'vhci|usb 1-|rtw88|firmware'
ip -br link
```

`status` 的 `sta`：4 = 空闲，5 = 已连上但设备还没枚举，6 = 正常使用，
7 = 出错。看到 `wlan0` 且 dmesg 里有 `rtw88_8812au` 即成功。

### 4.2 配置 Wi-Fi 凭据

```sh
cat > /etc/wpa_supplicant/wpa_supplicant.conf <<'EOF'
ctrl_interface=/run/wpa_supplicant
update_config=1

network={
    ssid="YOUR_SSID"
    psk="YOUR_PASSWORD"
}
EOF
chmod 600 /etc/wpa_supplicant/wpa_supplicant.conf
```

也可以先生成再补 ctrl_interface：

```sh
{ echo 'ctrl_interface=/run/wpa_supplicant'; echo 'update_config=1';
  wpa_passphrase "YOUR_SSID" "YOUR_PASSWORD"; } \
  > /etc/wpa_supplicant/wpa_supplicant.conf
```

### 4.3 关联并获取地址

```sh
wpa_supplicant -B -i wlan0 -c /etc/wpa_supplicant/wpa_supplicant.conf
iw dev wlan0 link
systemctl restart systemd-networkd
networkctl status wlan0
ip -4 addr show wlan0
ip route
```

`20-wlan0.network` 让 networkd 在 `wlan0` 上跑 DHCP；`systemd-resolved` 已启用，
DHCP 下发的 DNS 会生效（`/etc/resolv.conf` 指向 resolved 的 stub）。

想用 systemd 管理 wpa_supplicant 时，改用 per-interface 配置
`/etc/wpa_supplicant/wpa_supplicant-wlan0.conf`，然后：

```sh
systemctl enable --now wpa_supplicant@wlan0
```

验证：

```sh
iw dev wlan0 link          # Connected to ... / signal
ping -c3 223.5.5.5         # 绕过 DNS
getent hosts deb.debian.org
```

## 5. 断开与重连

```sh
wpa_cli terminate
ip link set wlan0 down
cat /sys/devices/platform/vhci_hcd.0/status     # 找到占用端口
echo <port> > /sys/devices/platform/vhci_hcd.0/detach
```

重新接入：确认主机侧 usbipd 仍在监听，再执行一次 `usbip-attach`。
杀掉 usbipd 等价于拔掉网卡，guest 会看到设备消失，这是预期行为。

## 6. 故障对照

| 现象 | 先看什么 |
| --- | --- |
| `usbip-attach: connect 10.0.2.2:3240: Connection refused` | 主机 usbipd 没起，或 USB 权限没授予 |
| `status` 一直停在 5（NOTASSIGNED） | 适配器没被 usbipd 接管；用 `podroid-usbipd -d` 看 URB |
| 没有 `wlan0` | dmesg 里 usb 枚举/绑定；驱动是否 `=y` 编进内核 |
| 有 `wlan0` 但 up 失败，dmesg 报 firmware `-2` | 缺 `rtw8812a_fw.bin` |
| `iw dev wlan0 scan` 看不到目标 SSID | 确认频段；镜像已带 `regulatory.db`，启动早期的 `-2` 是 rootfs 挂载前加载失败，helper 会用 `iw reg set CN` 重试 |
| 关联失败 | 密码错误、SSID 大小写；`wpa_cli` 交互看原因 |
| 关联了但没有 IP | `networkctl status wlan0`；必要时 `dhclient wlan0` 手测 |
| unit 失败 / `termux-usb -l` 节点号变化 | 适配器在 RF 上电时复位；拔插 OTG 后重跑 `uml-start`，脚本会自动重启 usbipd |
| 用一会儿设备消失 | usbipd 退出或 TCP 断开，按拔线处理 |

## 7. 相关文件

- 启动/网络：`tools/um-arm64/doc/90-networking.md`
- USB/IP 设计与已知坑：`tools/um-arm64/doc/100-usb.md`
- 启动脚本：`tools/um-arm64/harness/uml-start.sh`（安装为 `~/.local/bin/uml-start`，真实文件）
- 停止/清理：`tools/um-arm64/harness/uml-stop.sh`（安装为 `~/.local/bin/uml-stop`）
- guest 自动联网 helper：`tools/um-arm64/guest/umarm-auto` 和 `.service`
- 重启镜像后装 helper：`tools/um-arm64/harness/install-guest-auto.sh`
- 运行目录/日志：`~/uml/`、`~/uml/logs/`、`~/uml/share/`
- 内核 USB/WiFi 配置片段：`tools/um-arm64/config/usb-wifi.config`
- 编译（bionic 宿主）：`tools/um-arm64/harness/build-termux.sh`
- 主机 usbipd 源码：`~/Podroid/podroid-usbipd.c`
- guest attach 源码：`~/Podroid/build-rootfs/usbip-attach/usbip-attach.c`
- 这两个文件包含本机对 USB/IP 吞吐做过修复的版本：usbipd 不再把 bulk IN
  数据发两遍、reaper 用 `poll()` 等 usbfs 完成（不再 `usleep(2000)`）、两端
  设 `TCP_NODELAY`。若改回用 Podroid 自带的 `libpodroid-usbipd.so`，需要从
  同样修好的源码重新构建，否则初始化会退回 200 秒级甚至卡死。

# 进度总结（2026-12-02）

本文记录这一阶段做到哪、怎么验证、哪些问题还没解决。工程细节和操作手册见
`130-handoff.md`，后续路线见 `140-plan.md`。

## 目标

在 Termux/Android（`untrusted_app`，无 root）上原生运行
`ARCH=um SUBARCH=arm64` 的 UML 内核，启动 Debian 12（systemd）镜像，
并通过 USB/IP 把 OTG 口上的 Realtek RTL8812AU（`0bda:8812`）透传给 guest，
由内核内建的 `rtw88_8812au` 驱动完成 `wlan0` 关联和 DHCP。

## 当前可用状态

| 能力 | 状态 | 证据 |
| --- | --- | --- |
| UML 内核构建（bionic 宿主） | 可用 | `tools/um-arm64/harness/build-termux.sh`，静态 ARM aarch64 |
| Debian 12 + systemd 启动 | 可用 | `uml-start`，自动登录 root |
| umslirp 网络（vec0） | 可用 | 10.0.2.15/24，gw 10.0.2.2 |
| USB/IP 透传 RTL8812AU | 可用 | `usbip-attach` → `vhci_hcd` → `rtw88_8812au` |
| WiFi 关联 + DHCP | 可用 | WPA2 四次握手完成，`wlan0 got IPv4 ...` |
| Monitor mode | 可用 | 用户实测 |
| 设备复位自动恢复 | 可用（需点一次授权） | host 看门狗 + guest 常驻 helper |
| 静默启动 / 中文 / 256 色 / exit 关机 | 可用 | 见下 |

一次成功的 8 核实测（墙钟，2026-12-02）：

```
attach            5052.23
Firmware version  5052.51   (+0.3 s)
authenticate      5072.39   (+20 s)
associated        5073.31
got IPv4          5076.28   (+24 s)
```

## 关键里程碑与修复

### 1. Termux 原生构建

- `build-termux.sh` 生成 bionic shim：补 `ELF_ST_*`、ARM relocation 常量、
  `copy_file_range`，`-D_GNU_SOURCE` 暴露 `strchrnul`。
- Android app data 禁止 `hardlink(2)`，`ln -f vmlinux linux` 用 `cp` 代替。
- 产物：静态链接、bionic、aarch64、16 KB guest 页；
  `CONFIG_SMP=y`、`NR_CPUS=16`、`UML_NET_VECTOR`、`HOSTFS`、
  `USBIP_VHCI_HCD`、`RTW88_8812AU`。

### 2. Android 上的 stub

- Android 拒绝执行 memfd，`arch/um/os-Linux/skas/process.c` 改为把内嵌 stub
  写到内核同目录（或 TMPDIR）再 exec（未提交）。

### 3. USB/IP 吞吐（最大的一次性能修复）

原始实现初始化要 200 秒以上，甚至卡死。三个问题叠加：

1. `podroid-usbipd` 对 bulk/interrupt IN 把数据发了**两遍**，vhci 流错位。
2. reaper 用 `REAPURBNDELAY` + `usleep(2000)`，每笔完成白等最多 2 ms。
3. debug 构建每个 URB 打 3 行日志，I/O 本身拖慢。

修复后：

- IN 数据只发一次；
- reaper 用 `poll()`（usbfs 完成表现为 `POLLOUT`）；
- usbipd 与 `usbip-attach` 两端设 `TCP_NODELAY`；
- 日常用非 debug 构建。

结果：attach → wpa 就绪约 4.5 秒，attach → IPv4 约 24 秒。

### 4. USB 接入链路

- `termux-usb -e` 的回调**不经过 shell**，`"$TERMUX_USB_FD"` 不展开；
  改为包装脚本 `~/uml/usbipd-wrap-<port>.sh` 读环境变量。
- Termux 的 bash 不支持 `/dev/tcp`，端口探测改用 `nc -z`。
- udev 会把 `wlan0` 改名成 `wlx<mac>`，启动参数加 `net.ifnames=0`。
- usbipd 的 argv 里 `127.0.0.1:3240` 会显示成两个参数，`pkill -f` 匹配不到；
  用 `pkill -x podroid-usbipd` 或端口探测。

### 5. WiFi 层

- `wpa_supplicant` 的 `ctrl_interface=DIR=/var/run/wpa_supplicant GROUP=netdev`
  在本镜像里没有 `netdev` 组，改为 `ctrl_interface=/run/wpa_supplicant`。
- 内核 `CONFIG_CFG80211_REQUIRE_SIGNED_REGDB=y`，镜像原缺 `regulatory.db`；
  已注入 upstream 版本（`/usr/lib/firmware/regulatory.db{,.p7s}`）。启动早期
  rootfs 未挂载时加载会报 `-2`，helper 在挂载后执行 `iw reg set CN` 重试。
- 启动时 stock `wpa_supplicant.service` 会失败（那时还没有 `wlan0`），
  无碍，静默启动后看不到。

### 6. 驱动时序（USB/IP 高延迟）

- `RTW_TX_PROBE_TIMEOUT` 500 ms → 2500 ms：否则认证帧的 TX report 还没回来，
  队列就被 purge，表现为 `failed to get tx report from firmware`、认证超时。
- rtw88 USB 控制传输超时 500/1000 ms → 5000 ms（`RTW_USB_CTRL_TIMEOUT`）。
- 实验性：给 8812A 也加 `phy_read_rf` 的 20 µs HSSI 延迟。修完双发后
  `0x8b0` 读超时基本消失，此改动是否必要尚未单独验证。

### 7. 设备复位与自动恢复

- 观察到设备在 RF 上电/发送时偶发复位重枚举；**完全空闲时也会**（`001/011`
  → `001/012`），说明是手机 USB 主机/供电/接触层面，不是 guest 软件。
- 同一张卡（MAC `48:8f:4c:90:29:00`）在树莓派 6.18.50+rpt-rpi-v8 上，
  用同一个 `rtw88_8812au` 驱动正常（`wlan1`），硬件和驱动代码本身没问题。
- 自动恢复设计：
  - usbipd 检测到 fd 失效（`ENODEV` / usbfs `POLLERR`）主动退出；
  - `uml-start` 后台看门狗（1 s 轮询端口）重新 `termux-usb -r` 请求新节点；
  - guest 的 `umarm-auto.service` 改为常驻 supervisor，设备消失立即跳出关联
    等待，重试 `usbip-attach`，成功后重跑 wpa、重新 DHCP。
- 硬限制：Android 在设备重枚举后撤销按设备授权，host 重新请求时会再弹一次
  USB 权限框，**需要用户点允许**。

### 8. 使用体验

- `TERM`：getty 的终端类型从 `linux` 改为 `xterm-256color`。
- 中文：`zh_CN.UTF-8`，首次启动由 `uml-locale.service` 生成（已有则跳过）；
  `LANG/LANGUAGE` 写入 getty 环境、`/etc/default/locale`、`/etc/environment`、
  profile.d、`/etc/bash.bashrc`；加 `stty iutf8`。
- 退出：交互 shell 里 `exit`/`quit` → `poweroff -f`。
  - bash：`/etc/profile.d/uml-exit.sh`（别名）+ `/etc/bash.bashrc` source；
  - zsh：`/etc/zsh/zshrc` 和 `/root/.zshrc` 末尾的函数定义
    （zsh 不读 `/etc/profile.d`，这是之前失效的原因）。
  - 宿主 `SIGINT/SIGTERM` 是 UML 的 fatal handler，不是优雅退出；`SIGKILL`
    会留下 ptrace 停住的 `[uml-userspace]`。`uml-stop` 负责应急停止和清理。
- 静默启动：`uml-start` 默认追加
  `quiet systemd.show_status=0 systemd.log_target=journal`；
  `--verbose` 恢复完整输出。
- apt：已换清华 TUNA（http，`bookworm` / `bookworm-updates` / `bookworm-security`，
  组件 `main contrib`）。
- 工具位置：`~/.local/bin` 下是真实文件（非软链接），`$PREFIX/bin` 里的旧工具已删。

## 已排除

| 猜测 | 结论 |
| --- | --- |
| 网卡坏 | 排除：同卡同驱动在树莓派正常 |
| 驱动代码完全不可用 | 排除：能关联、能 WPA2、monitor 模式可用 |
| 缺固件 | 排除：`rtw8812a_fw.bin` 存在，日志打印固件版本 |
| 纯 OTG 线质量 | 换线无改善；空闲仍会重枚举 |
| USB/IP 天生慢 | 排除：修复后初始化 4.5 秒，接近本地水平 |

## 未解决 / 风险

1. **偶发 USB 复位**：仍然存在，空闲也会发生；可能手机端口供电/主机栈。
   有源 Hub 没实测（用户暂时没有）。
2. **镜像可复现性**：大量自定义（locale/getty/regdb/sources 等）是直接
   debugfs 写进 `~/uml/disk.img` 的，`rootfs-build` 不可写且已落后；
   重镜像会全部丢失。`install-guest-auto.sh` 只覆盖 helper/unit/exit 三件。
3. **Podroid 自带 usbipd 未更新**：app 的 `libpodroid-usbipd.so` 还是旧逻辑
   （双发/2 ms 轮询），只有 Termux 路径的 usbipd 是修好的。
4. **未提交**：内核四处改动、Podroid 两处源码改动都还没提交。
5. **8 核 vs 2 核**：8 核实测成功且快；2 核在某些轮次设备更稳但慢。
   长期稳定性没有量化。
6. **5 GHz/regdb**：regdb 已注入，但目标 AP 在 2.4 GHz 上也成功，5 GHz
   专项验证不足。
7. **Monitory mode**：能用，但与自动关联互斥；需要用 `uml-start --no-wifi`。
8. **网络优先级**：vec0 与 wlan0 都可能下发默认路由；USB/IP 走 10.0.2.2
   直连不受影响，但上网走哪条没专门配置（见 140）。

## 相关文档

- 启动/操作：`110-boot-and-usb-wifi.md`
- 交接：`130-handoff.md`
- 计划：`140-plan.md`
- 网络原理：`90-networking.md`
- USB/IP 设计：`100-usb.md`

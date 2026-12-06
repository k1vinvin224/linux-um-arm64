# 工程交接（2026-12-02）

给下一个接手的人/助手。读完后应能复现启动、继续调试、知道哪些东西不在仓库里、
哪些坑已经踩过。进度见 `120-progress-summary.md`，路线见 `140-plan.md`。

## 1. 环境

- 宿主：Termux on Android，aarch64，8 核；无需 root；SELinux `untrusted_app`。
- 系统内核：`5.15.194-android13`；没有 USER_NS/PID_NS/NETFILTER/BPF_SYSCALL/
  IPV6，也没有 `CGROUP_PIDS/MEMCG/CPUSETS`。
- 构建：NDK r29，`API=30`，`LLVM=1`，静态链接。
- PATH：`~/.local/bin` 优先于 `$PREFIX/bin`。旧位置的
  `umslirp/umnet/podroid-usbipd/linux/uml-start` 已删除。
- `~/.local/bin` 里都是**真实文件**，不是软链接；用户可能清理源码目录。

## 2. 文件与目录地图

| 路径 | 内容 |
| --- | --- |
| `~/linux-um-arm64` | 内核源码树（本仓库），当前 kernel `7.2.0-rc4-...-dirty #12` |
| `~/linux-um-arm64/linux` | 当前内核二进制（115 MB，静态 bionic aarch64） |
| `~/linux-um-arm64/tools/um-arm64/doc/` | 设计/状态/操作文档（00–140） |
| `~/linux-um-arm64/tools/um-arm64/harness/` | 构建与运行脚本（见下） |
| `~/linux-um-arm64/tools/um-arm64/guest/` | 注入镜像的 guest 文件：`umarm-auto`、`.service`、`uml-exit.sh` |
| `~/uml/disk.img` | **唯一的 guest 镜像事实来源**（3.2 GB 稀疏 ext4，label `umlroot`） |
| `~/uml/logs/` | `usbipd-3240.log`、`usbipd-3240.dev`、历史启动日志 |
| `~/uml/share/` | hostfs 共享目录：`wpa_supplicant.conf`（凭据，0600）、`umarm-auto`（热更新副本） |
| `~/uml/regdb/` | 解包的 wireless-regdb（upstream 变体） |
| `~/uml/podroid-usbipd-*.` | usbipd 各版本构建产物（`auto` 为当前逻辑） |
| `~/um-artifacts/rootfs-build/` | 旧 rootfs 树；**root 所有、不可写、已落后** |
| `~/Podroid/podroid-usbipd.c` | 主机侧 usbipd 源码（有未提交修改） |
| `~/Podroid/build-rootfs/usbip-attach/usbip-attach.c` | guest 侧 attach 源码 |
| `~/.local/bin/linux` | 当前内核的副本（源码树清理后仍可用） |
| `~/.local/bin/podroid-usbipd` | 修好的 usbipd（非 debug，20 KB） |
| `~/.local/bin/podroid-usbipd-dbg` | 调试版（带 `USBIPD_DEBUG`） |
| `~/.local/bin/umslirp`、`umnet` | 用户态网络包装 |
| `~/.local/bin/uml-start`、`uml-stop` | 启动/应急停止脚本 |
| `~/.local/bin/usbip-attach-guest` | guest 侧 attach 静态二进制（与镜像内相同） |
| `~/.local/bin/install-guest-auto` | 安装 helper/unit/exit 别名到镜像 |

内核配置要点（`.config`）：

```
CONFIG_SMP=y  CONFIG_NR_CPUS=16  CONFIG_STATIC_LINK=y
CONFIG_UML_NET_VECTOR=y  CONFIG_HOSTFS=y
CONFIG_USBIP_VHCI_HCD=y  CONFIG_RTW88_8812AU=y
```

## 3. 日常操作

### 3.1 构建内核

```sh
cd ~/linux-um-arm64
JOBS=8 tools/um-arm64/harness/build-termux.sh
# 产物：./linux
```

脚本会重建 bionic shim、设置 `HOSTCC/HOSTCXX`、用 `scripts/config`/`olddefconfig`
维护配置。源码树被清后，记得把新 `./linux` 复制到 `~/.local/bin/linux`。

### 3.2 启动

```sh
uml-start                      # 默认 ~/uml/disk.img、8 核、自动 USB/WiFi、静默
uml-start --verbose            # 看完整内核/systemd 启动输出
uml-start --no-wifi            # 不自动关联（抓包/监听模式）
uml-start --no-usb             # 不接 USB
uml-start --ncpus 4            # 改核数
uml-start --ssid X --psk Y     # 首次写凭据到 ~/uml/share/wpa_supplicant.conf
uml-start --keep-usb           # guest 退出后不杀 usbipd
uml-start --force              # 忽略“同一镜像已有 guest”检查
```

默认内核参数（脚本追加）：

```
root=/dev/ubda rw mem=1024M con0=fd:0,fd:1 console=tty0 ncpus=8
hostfs=~/uml/share umarm.wifi=1 net.ifnames=0
quiet systemd.show_status=0 systemd.log_target=journal
```

`umslirp` 自己追加 `vec0:transport=fd,fd=N,mac=...`，不要再手写 `vec0=`。

成功判据（guest 控制台）：

```
umarm-auto: wlan0 associated
umarm-auto: wlan0 got IPv4 <addr>/24
```

### 3.3 停止

- 干净：guest 内 `poweroff -f`（`halt -f`）。
- 交互 shell 的 `exit`/`quit` 已映射为 `poweroff -f`（见 3.6）。
- 卡死：`uml-stop`（先 TERM，10 秒后 KILL；只在没有 `ubd0=` 内核时清
  `uml-userspace` 孤儿）。
- 宿主 `SIGINT`/`SIGTERM` 是 UML 的 fatal handler，不是优雅退出；
  `SIGKILL` 会留下 ptrace 停住的 `[uml-userspace]`。
- `uml-start` 每次启动前会对镜像跑 `e2fsck -p`（失败则 `-fy`）。

### 3.4 USB 授权与自动恢复

- `termux-usb` 的回调**直接 exec、不经 shell**。包装脚本
  `~/uml/usbipd-wrap-<port>.sh` 读 `TERMUX_USB_FD` 再 exec usbipd。
- 设备重枚举后 Android 撤销按设备授权，必须重新点权限框。
- 自动恢复：
  - host：usbipd 在 fd 失效（`ENODEV`/usbfs `POLLERR`）时退出；`uml-start`
    1 秒看门狗重新请求新节点（避免重复弹窗）。
  - guest：`umarm-auto` 是常驻 supervisor，设备消失立即重试 attach、
    重跑 wpa、重新 DHCP。
- 观察点：`usbipd lost; requesting ...`、`usbfs device gone`、
  `REAPURB failed: No such device`、guest 的 `attached/associated/got IPv4`。

### 3.5 镜像与 guest 定制

镜像里有（部分由脚本安装，部分是手工）：

| 文件 | 作用 | 安装方式 |
| --- | --- | --- |
| `/usr/local/sbin/umarm-auto` | WiFi 常驻 supervisor | `install-guest-auto` |
| `/etc/systemd/system/umarm-auto.service` + wants | 启动 supervisor | `install-guest-auto` |
| `/etc/profile.d/uml-exit.sh` | bash 的 exit/quit 别名 | `install-guest-auto` |
| `/usr/local/sbin/usbip-attach` | guest 侧 attach（静态，带 NODELAY） | 手工 debugfs |
| `/usr/lib/firmware/rtw88/rtw8812a_fw.bin` | 8812AU 固件 | 早期手工 |
| `/usr/lib/firmware/regulatory.db{,.p7s}` | upstream regdb | 手工 debugfs |
| `/etc/systemd/system/uml-console-getty.service` | agetty `xterm-256color` + LANG | 手工 |
| `/etc/systemd/system/uml-locale.service` + wants | 首次生成 zh_CN.UTF-8 | 手工 |
| `/etc/locale.gen`、`/etc/default/locale`、`/etc/environment` | 中文环境 | 手工 |
| `/etc/profile.d/uml-locale.sh`、`/etc/bash.bashrc` | 交互 shell 环境/兜底 | 手工 |
| `/etc/zsh/zshrc`、`/root/.zshrc` | zsh 的 exit/quit 函数 | 手工 |
| `/etc/apt/sources.list` | 清华 TUNA | 手工 |
| `/etc/wpa_supplicant/wpa_supplicant.conf` | Wi-Fi 凭据（0600，勿打印 PSK） | 用户/helper |
| `/etc/systemd/network/{10-vec0,20-wlan0}.network` | networkd DHCP | 早期 |
| `/umarm-init` | 跳过 systemd 的备用 init | 早期 |

**写镜像的正确流程**（不要在 guest 运行时写）：

```sh
# 1. 确认没有 guest 使用它
ps -eo args | grep 'ubd0=' | grep -v grep

# 2. 先修文件系统（debugfs 写脏 fs 会产生截断文件！）
e2fsck -fy ~/uml/disk.img

# 3. debugfs 写入并设置权限/属主
debugfs -w -R "rm /path/in/image" ~/uml/disk.img
debugfs -w -R "write /host/file /path/in/image" ~/uml/disk.img
debugfs -w -R "sif /path/in/image mode 0100644" ~/uml/disk.img
debugfs -w -R "sif /path/in/image uid 0" ~/uml/disk.img
debugfs -w -R "sif /path/in/image gid 0" ~/uml/disk.img

# 4. 校验
e2fsck -fn ~/uml/disk.img
```

`install-guest-auto.sh` 已内置“先 e2fsck -fy”。**它只装 helper/unit/exit 三件**；
locale/getty/regdb/sources/usbip-attach 等仍是手工，重镜像会丢（见 140）。

`~/um-artifacts/rootfs-build` 不可写且已落后于镜像，**不要**用它重建镜像来“同步”。

## 4. 主机侧 usbipd / guest attach 构建

usbipd（Android，动态 bionic）：

```sh
NDK=/data/data/com.termux/files/usr/opt/android-ndk-r29
$NDK/toolchains/llvm/prebuilt/linux-aarch64/bin/clang \
  --target=aarch64-linux-android30 -O2 -pthread -D_GNU_SOURCE \
  -o ~/uml/podroid-usbipd-auto ~/Podroid/podroid-usbipd.c
# 调试版加 -DUSBIPD_DEBUG
install -m 755 ~/uml/podroid-usbipd-auto ~/.local/bin/podroid-usbipd
```

usbip-attach（guest，静态）：

```sh
$NDK/toolchains/llvm/prebuilt/linux-aarch64/bin/clang \
  --target=aarch64-linux-android30 -static -O2 \
  -o ~/uml/usbip-attach-fast ~/Podroid/build-rootfs/usbip-attach/usbip-attach.c
# 然后 debugfs 覆盖镜像里的 /usr/local/sbin/usbip-attach（0755, root）
```

注意：Podroid app 自带的 `libpodroid-usbipd.so` **没有**这些修复；只有
Termux/`~/.local/bin` 这条路径是修好的。若用 app 管理 USB，需要重新构建 APK
（见 140）。

## 5. 未提交改动清单

### 5.1 内核树（本仓库）

| 文件 | 改动 | 原因 |
| --- | --- | --- |
| `arch/um/os-Linux/skas/process.c` | Android 上把内嵌 stub 写成文件再 exec | Android 拒绝 exec memfd |
| `drivers/net/wireless/realtek/rtw88/usb.c` | `RTW_USB_CTRL_TIMEOUT` 5000 ms | USB/IP 下控制传输延迟 |
| `drivers/net/wireless/realtek/rtw88/rtw88xxa.c` | 8812A 也加 HSSI 20 µs 延迟 | 实验性，修双发后是否仍需未单独验证 |
| `drivers/net/wireless/realtek/rtw88/tx.h` | `RTW_TX_PROBE_TIMEOUT` 2500 ms | 等 TX report 太短导致认证失败 |

未跟踪：`arch/arm64/um/vdso/vdso-offsets.h`、`vdso.lds`、`fix_owner.txt`、
`tools/um-arm64/doc/110–140`、`tools/um-arm64/guest/`、
`harness/{build-termux,install-guest-auto,uml-start,uml-stop}.sh`。

`build-termux.sh` 是 Termux 构建的入口，必须保留。

### 5.2 Podroid 仓库（`~/Podroid`）

未提交：

- `podroid-usbipd.c`（约 160 行改动）：
  - `HDR_SIZE` 48（内核按 `sizeof(struct usbip_header)` 读写）
  - `USBDEVFS_DISCONNECT_CLAIM`、`USBDEVFS_GET_SPEED`
  - **删除 bulk/interrupt IN 的第二次数据发送**（流错位根因）
  - reaper 改 `poll(POLLOUT)`，去掉 `usleep(2000)`
  - accepted socket 设 `TCP_NODELAY`
  - 设备丢失（`ENODEV`/`POLLERR`）时 `_exit(1)`，供 host 看门狗恢复
- `build-rootfs/usbip-attach/usbip-attach.c`：TCP 连接设 `TCP_NODELAY`
- 未跟踪：`podroid-usbipd`（构建产物）、`console.log`、`log.txt`、`patch1.py`

## 6. 已知坑与行为怪癖

1. `termux-usb -l` 在 usbipd 持有设备期间常返回空列表；不要用它判断在线。
   用 usbipd 日志的 `ENODEV` 或端口探测。
2. usbipd 的 `/proc/*/cmdline` 里 `127.0.0.1:3240` 显示成两个参数；
   `pkill -f` 带 `:PORT` 匹配不到。用 `pkill -x podroid-usbipd` 或端口。
3. Termux bash 不支持 `/dev/tcp`；端口探测用 `nc -z -w1`。
4. `pgrep -x linux` 在 Termux 曾出现“进程在但找不到”的怪象；判断 guest 用
   `ps -eo args | grep 'ubd0='` 更可靠。
5. 不要单独 kill `[uml-userspace]`：它们是 guest 进程的 stub；只应在确认没有
   UML 内核后清理孤儿。
6. debugfs 写脏文件系统会截断文件；必须先 `e2fsck -fy`。
7. 同一个镜像不能同时跑两个 guest；`uml-start` 有检查，但 `--force` 会绕过。
8. wpa 的 Debian 默认 `ctrl_interface` 引用不存在的 `netdev` 组；已改为
   `/run/wpa_supplicant`。
9. 启动早期 `cfg80211: failed to load regulatory.db` 是 rootfs 挂载前加载失败，
   属正常；helper 挂载后 `iw reg set CN` 重试。
10. store 的 `wpa_supplicant.service` 在 boot 时失败（无 wlan0），无害。
11. `exit` 是镜像里的 shell 行为，不是内核；内核只处理进程退出。zsh 不读
    `/etc/profile.d`，函数必须放进 zsh 的 rc。
12. 宿主 SIGINT/SIGTERM/SIGKILL 都不是优雅退出；`SIGKILL` 会留下孤儿 stub。
13. `~/.local/bin/linux` 是副本；源码树重新编译后要手动同步，否则
    `uml-start` 默认仍用源码树里的 `./linux`（若源码树被清，才回退到 PATH）。
14. monitor mode 与自动关联互斥；抓包用 `--no-wifi`。
15. 设备空闲也会偶发重枚举；这是当前最大的外部不稳定因素。

## 7. 验证清单

```sh
# 内核
file ~/.local/bin/linux        # 静态 ARM aarch64
md5sum ~/linux-um-arm64/linux ~/.local/bin/linux

# 启动
uml-start
# guest:
echo $TERM                     # xterm-256color
echo $LANG                     # zh_CN.UTF-8
locale -a | grep zh_CN
ip -br link                    # lo, vec0, wlan0
iw dev wlan0 link              # Connected to ...
ip -4 addr show wlan0          # inet ...
ping -c3 223.5.5.5

# 自动恢复
# 拔插 OTG 或 kill usbipd，观察：
#   host: usbipd lost; requesting ... again
#   guest: attached / associated / got IPv4

# 退出
exit                           # 交互 shell，应关机

# apt
apt update                     # 应走 mirrors.tuna.tsinghua.edu.cn

# 调试
journalctl -b                  # 静默启动后仍可看 systemd 日志
cat /root/wpa.log              # wpa 状态机
cat ~/uml/logs/usbipd-3240.log # usbipd 错误
```

## 8. 不要做的事

- 不要在 guest 运行时 debugfs 写镜像。
- 不要用 `rootfs-build` 直接重建镜像而不先备份/迁移自定义内容。
- 不要依赖 `termux-usb -l` 判断 usbipd 会话中的设备在线。
- 不要 kill 活跃 guest 的单个 `uml-userspace`。
- 不要在文档/日志里打印 `wpa_supplicant.conf` 的 `psk`。
- 不要用 Podroid app 自带的旧 `libpodroid-usbipd.so` 期待当前吞吐。
- 不要同时跑两个 guest 写同一镜像。
- 不要用 `pkill -f "...:3240"` 杀 usbipd（匹配不到）；用 `pkill -x`。

## 9. 参考

- 操作流程：`110-boot-and-usb-wifi.md`
- 进度：`120-progress-summary.md`
- 计划：`140-plan.md`
- 网络：`90-networking.md`
- USB/IP 设计：`100-usb.md`
- 构建环境偏差：`00-environment-and-deviations.md`

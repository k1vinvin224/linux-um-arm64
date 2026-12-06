# 新计划（2026-12-02）

面向下一个接手的人/助手。当前能力与风险见 `120-progress-summary.md`，
路径与坑见 `130-handoff.md`。先读那两篇，再按这里的优先级推进。

## 接手先做（10 分钟）

1. 读 `120` / `130` / `140`，再读 `110`。
2. `git status`：内核树和 `~/Podroid` 都有**未提交**改动，不要 reset/丢弃。
3. 确认没有 guest：`ps -eo args | grep 'ubd0=' | grep -v grep`。
4. 确认工具：`command -v uml-start podroid-usbipd umslirp linux` 都应指向
   `~/.local/bin`。
5. **不要**用 `~/um-artifacts/rootfs-build` 重建 `~/uml/disk.img`；镜像里很多
   定制只存在于镜像本身（见 130 第 3.5 节）。

## P0 稳定性：USB 复位

这是当前唯一的硬阻塞。现象：偶发重枚举（RF 上电、发送时，甚至空闲）。
自动恢复已可用，但必须点一次 Android USB 授权。

任务：

1. **量化**：空闲 30 分钟，每 5 秒记录设备节点（`termux-usb -l` 在 usbipd
   空闲时可用；会话中不可用）。统计重枚举间隔，与屏幕/充电/CPU 负载对照。
2. **核数对照**：8 / 4 / 2 核各跑 5 次 `uml-start`，记录
   attach→IPv4 时间和复位次数。验收：8 核 10 次中 ≥8 次自动关联+IP
   （授权点击允许）。
3. **供电排除**：拿到有源 Hub 或带外部供电的 Y 线后复测。
   - 仍复位 → 手机 USB 主机栈/xHCI/LPM；
   - 不复位 → 供电，固化硬件建议。
4. 若复位持续：评估换低功耗网卡（8192CU/8188EU）作为长期稳定方案，
   同时保留 8812AU 作为功能验证。
5. 改进恢复体验（可选）：授权框超时后自动重试（已有循环），或在
   `uml-start` 输出更明确的“等待授权”提示。

验收：

- 连续 10 次启动，日志出现 `wlan0 associated` + `got IPv4`；
- 拔插一次 OTG 后，无需重启 guest 即可恢复（允许一次授权点击）；
- `uml-stop`/`poweroff -f` 后无残留 `[uml-userspace]`。

## P1 可复现性：把镜像定制脚本化

当前 `install-guest-auto.sh` 只装 helper/unit/exit 三件；以下仍是手工：
`usbip-attach`、getty 单元、locale 服务与文件、regdb、TUNA 源、zsh/bash
启动文件、`/etc/locale.gen`。

任务：

1. 新增 `tools/um-arm64/harness/install-guest-extras.sh`（或扩展
   `install-guest-auto.sh`），一次性安装上述全部内容：
   - 先 `e2fsck -fy`，最后 `e2fsck -fn` 校验；
   - 每个文件校验注入后内容（diff 或大小）；
   - 幂等（重复运行不重复追加 zsh/bash 配置）。
2. 把 guest 侧源文件集中到 `tools/um-arm64/guest/`（目前已有 helper/unit/exit，
   把 getty/locale/sources/regdb 的模板也放进去）。
3. 处理 `rootfs-build`：由于它 root 所有且落后，二选一：
   - 建一个可写的 `tools/um-arm64/guest-rootfs/` 作为新的事实来源并脚本化
     mke2fs；或
   - 明确“镜像即事实来源”，保留 `install-guest-extras.sh` + 镜像备份策略。
4. Podroid APK：用修好的 `podroid-usbipd.c` / `usbip-attach.c` 重建
   `libpodroid-usbipd.so`，使 app 管理与 Termux 路径行为一致；验证 app
   路径也能恢复。
5. 提交代码：
   - 内核：`process.c`（Android stub）、`usb.c`（5 s）、`tx.h`（2.5 s）、
     `rtw88xxa.c`（HSSI 延迟，标注实验性）；
   - Podroid：usbipd 双发/poll/NODELAY/退出恢复、usbip-attach NODELAY；
   - 脚本/文档。
6. 构建脚本可选地同步 `./linux` → `~/.local/bin/linux`，避免副本过期。

验收：

- 在一个干净（或重建）镜像上，跑一次 `install-guest-extras.sh` 即可得到
  当前全部行为；
- `git status` 干净（或只剩明确的实验分支）。

## P2 性能

已达成：初始化 200 s+ → 约 4.5 s；attach→IPv4 约 24 s（8 核一次成功）。

任务：

1. 5 次 8 核启动记录 attach→IPv4，目标中位数 ≤30 s。
2. 若复位与负载相关，比较 4 核/2 核的时间与稳定性，写入 120/130。
3. 确认 `TCP_NODELAY`、poll reaper、非 debug 构建都在跑（`~/.local/bin`
   是 auto 版）。
4. 评估 5 GHz：`iw reg get`、`iw dev wlan0 scan | grep -E 'freq|SSID'`；
   确认 regdb 生效（CN）并能看到 5 GHz AP。必要时把目标 AP 固定 2.4 GHz
   作为回归基线。

验收：

- 性能表（attach/固件/关联/IP）记录在 120 中；
- 5 GHz 要么可用，要么有明确的根因结论。

## P3 网络与体验

1. **路由优先级**：`vec0`（slirp）和 `wlan0` 都可能下发默认路由。
   USB/IP 走 `10.0.2.2` 直连，不受影响；若希望上网走外接网卡，给
   networkd 配置 metric（例如 `wlan0` 100、`vec0` 2000），并验证
   `ip route get 1.1.1.1`。注意别把 `10.0.2.0/24` 直连路由搞掉。
2. **DNS**：确认 `resolvectl status wlan0` / `/etc/resolv.conf` 使用
   wlan0 DHCP 的 DNS；必要时在 `20-wlan0.network` 里固定。
3. **监听模式文档**：`uml-start --no-wifi` → guest 内 `usbip-attach` →
   `ip link set wlan0 down` → `iw dev wlan0 set monitor control`（或
   `iw phy phy0 interface add mon0 type monitor`），抓包命令与注意功耗。
4. **静默启动**已完成（`quiet systemd.show_status=0
   systemd.log_target=journal`）；如需更干净可给 agetty 加 `--noissue`
   隐藏登录 banner，但不影响功能。
5. 确认 `exit`/`quit` 在 zsh/bash 都生效（当前 zsh 用函数，bash 用别名）。

## P4 文档与上游

1. `100-usb.md` 目前仍写着“尚未对真实设备运行”，已过时；更新为当前状态
   （USB/IP 修复、自动恢复、权限弹窗）。
2. 把 usbipd 的修复要点（双发、poll、NODELAY、退出恢复）沉淀为一份可提交的
   说明；若要上游，需脱离 Podroid 的 app 特定逻辑。
3. UML `process.c` 的 Android stub 落盘改动可作为上游候选。
4. rtw88 的 5 s 控制超时/2.5 s TX 超时是 USB/IP 延迟适配，提交上游前需
   讨论是否可接受；HSSI 延迟实验需单独验证后决定去留。

## 开放问题

- USB 复位的根因：手机端口供电 vs xHCI/LPM？有源 Hub 是唯一干净的判别实验。
- 8 核是否提高复位概率（功耗）？还是随机？需要 P0 的数据。
- 修复双发后，8812A 的 HSSI 20 µs 延迟是否仍然必要？可做 A/B 构建验证。
- 长期用 Termux 路径还是 Podroid app 路径？若是后者，必须先重建 APK。
- 镜像以“手工维护”还是“脚本重建”为准？影响后续所有定制。

## 完成定义（本阶段）

1. 连续 10 次启动成功率达标，复位可自动恢复（授权除外）。
2. `install-guest-extras.sh` 能在干净镜像上重建全部 guest 定制。
3. 内核/Podroid 改动已提交，`git status` 无关键未跟踪文件。
4. 120 的性能/稳定性数据更新，130 的坑与路径保持准确。

# sheng P1/P2 深度睡眠对齐报告（对标 onepluspad-2pro-macos）

本轮按 `P1`（电源域与唤醒链路）与 `P2`（空闲省电与可观测性）把 UniXNU-sheng 补齐到与
`yzddmr6/onepluspad-2pro-macos`（erhai / SM8750）一致的实现与验收流程。所有 SoC 相关地址、
PSCI 状态字、GPIO/PDC 引脚均来自 SM8550 / sheng 自身的 DTB 与源码，未照搬 SM8750 寄存器。

## 改动清单

### P1-4 RPMh 统一睡眠缓存与 BCM 撤票
- `package/QcomRpmh.h/.c`：新增 `qcom_cmd_db_enumerate()`，遍历 cmd-db 全部 slave 记录（3=ARC/rail，5=BCM/bus），不再只查固定资源表。
- `package/ShengSleepRpmhCache.h`（新）：统一 sleep/wake 缓存。
  - 基于 Linux `drivers/interconnect/qcom/sm8550.c` 的 HLOS BCM 列表与 keepalive 列表（CN0、MC0、QUP0、QUP1、QUP2、SH0、SN0）；所有非 keepalive BCM 睡眠值为 0（对应 op2pro 的 `arm64-withdraw-non-keepalive-BCMs-on-sleep`）。
  - `seedBootWord()` 接管启动链残留在 ACTIVE TCS 的完整传输（CMD_ENABLE 已清、ADDR/DATA 仍在），把其作为 awake 值、sleep=0（对应 `arm64-withdraw-boot-chain-and-unused-HLOS-BCMs`）。
  - `setProxy()`/`raisedLevel()` 按 (voter, rail) 维护 `lcx.lvl`/`lmx.lvl` 的 ADSP/USB/PHY 代理票；`xoWakeRestore()` 在每次唤醒时恢复 XO（`clk_rpmh`）。
  - `mmcx.lvl` 仍保留供电（无显示冷保存），与 op2pro 的 `arm64-preserve-mmcx-sleep-vote` 折中一致。
- `package/ShengSleepRpmh.cpp`：改为由 cmd-db 全量播种、`collectActiveVotes()` 刷新、TCS 快照回读诊断；新增 `sheng_rpmh_proxy_arc()`。
- `package/tests/sheng_rpmh_cache_host.cpp`（新）：cmd-db 头解析、boot 字接管、keepalive 区分、代理票合并、容量限制、MMCX 保护全量断言。
- `scripts/build-gop-legacy-display-27.py` 加入新头文件。

### P1-5 扩展唤醒源、PDC 中断布防与时间补偿
- `package/ShengSleepWake.h`（新）：USB-C 供电变化、键盘盖按键、预约唤醒（`pmset` / wake-by-date）、PDC v3.2 IRQ_CFG 编解码、SM8550 `qcom,pdc-ranges` → INTID 映射、`tlmmWakeupCfg()`、`keyboardWake()`、`compensateTime()` 纯逻辑。USB 空口角色翻转被 `usbChanged()` 过滤，不会误唤醒。
- `package/ShengSleep.cpp`：
  - 新增 `ShengWakeUsb`、`ShengWakeKeyboard`、`ShengWakeAlarm`；`poll()` 处理 USB-C 与未布防的键盘状态。
  - `pdcArm()`/`pdcDisarm()` 使用现有 ArmCpu `armcpu_spi_attach()`/`armcpu_spi_mask()` 与 PDC v3.2 寄存器布防：GPIO 线布防时清除 `gpio_irq_mask`/`gpio_irq_sts`、解防时恢复 `gpio_irq_mask`，SPMI 线仅切换 `irq_enable`；当全部快速唤醒源已由 PDC 布防时，轮询周期从 1000 ms 放宽到 10000 ms（看门狗喂狗节拍），对应 op2pro 的 PDC 中断驱动唤醒。
  - `sheng_sleep_alarm(uint32_t utc)` 与 `sheng-sleep-max` 取较早者，经现有 `armcpu_sleep_wake_after(1, timerS)` 限时唤醒。
  - 唤醒后调用 `sheng_sleep_note_slept(ns)` 回拨 `mach_absolute_time()` 并补偿日历。
- `package/ShengBattery.cpp`：`sheng_sleep_typec_misc()` 从电池管理器已有的 AC/USB-online 状态合成 Type-C 位。
- `package/KeyboardProbe.cpp`：`sheng_sleep_kbd_status()` 读取 GPIO 62（MCU 中断）与 GPIO 56（盖状态）。
- `patches/xnu-12377/sheng-sleep-time-compensation.patch`（新，已加入 `series`）：新增 `osfmk/arm64/sheng_sleep_time.c`，在 `clock_wakeup_calendar_legacy()` 中消费该睡眠时长，与 op2pro 的 `sm8750_pm_add_slept` 同口径。
- `package/tests/sheng_sleep_wake_host.cpp`（新）：覆盖唤醒位、USB 附加/角色翻转、PDC 布防、定时唤醒、TLMM wakeup 约束与日历补偿。

### P1-6 异常供电场景
- `patches/xnu-12377/sheng-sleep-external-power.patch`（新，已加入 `series`）：外部电源接入时清除 `lowBatteryCondition`（对应 op2pro 的 `pmrd-external-power-ends-the-low-battery-condition.patch`），避免未完成的低电量睡眠把屏幕永久锁死。
- `package/ShengSleepPower.h`（新）+ `package/ShengBattery.cpp`：低电量（<10%）时即使 `wake-on-ac=0` 且熄屏，充电器接入仍请求 user activity，重新评估适配器与充电策略。
- `package/tests/sheng_sleep_power_host.cpp`（新）。

### P2-7 空闲省电措施对齐
- `package/ShengDpu9Backend.cpp`：允许 30 Hz 刷新率；导出 `sheng_disp_idle_frames()` / `sheng_disp_idle_refresh()`。
- `package/ShengSleepIdle.h`（新）+ `package/ShengPowerPolicy.cpp`：静止 4 s（可配 `sheng-idle-ms`）且无输入/新帧/外接屏/睡眠时 120→30 Hz，任何活动恢复 120 Hz；`sheng-idle-hz=0` 关闭。对应 op2pro 约 0.87 W 的静止省电。
- `package/ShengUfsPark.cpp`：UFS CAP.AHIT 存在时启用 150 ms Auto-Hibern8（`sheng_ufs_ahit_encode_ms(150)`），`park()`/`unpark()` 已保存/恢复 AHIT；USB-C 空口防唤醒见 `ShengSleepWake.h`；Wi-Fi 802.11 PS 与蓝牙睡眠 quiesce 在基线中已有。
- `package/tests/sheng_sleep_idle_host.cpp`（新）。

### P2-8 可观测性与验收流程
- `package/ShengSleepRpmh.cpp`：TCS 快照 `snap=%u/%u`、boot 票数、撤票数、XO 恢复次数写入 `kern.sheng.sleep_status`。
- `package/ShengSleep.cpp` / `package/BootDiagExport.c`：新增 `kern.sheng.sleep_wake` sysctl，输出唤醒位、PDC 引脚/INTID、上次唤醒原因、睡眠时长与预约/限时唤醒配置。
- `scripts/sheng-sleep-accept.py`（新）：采集 `sleep_status`/`sleep_wake` 与电量，量化深睡占比、整机待机耗电与 8 h 外推，输出 JSON 并给出 pass/fail。

## 验证状态

| 项目 | 状态 |
|---|---|
| host 单元测试（`check-sheng-sleep-deep-host.py`） | **全部通过**：集成 driver 32 项、sleep states 30 项，以及 `sleep_votes` / `sleep_plan` / `sleep_guard` / `ufs_park` / `rpmh_cache` / `sleep_wake` / `sleep_power` / `sleep_idle` / `sleep_time`（从补丁提取 `sheng_sleep_time.c` 编译运行）全部 C/C++ 单测；`sheng-sleep-accept.py --selftest` 通过。本机用 Zig 0.17.1 `cc`/`c++` 完成编译链接 |
| XNU 补丁 (`clock.c`, `IOPMrootDomain.cpp`, `sheng_sleep_time.c`) | 全 series 217 个 hunk 行数校验一致；两个新增补丁在按补丁上下文重建的目标文件上 `patch -p1 --dry-run` 与实际 `patch -p1` 均干净通过；新增补丁的目标文件与 series 其余补丁无重叠。仍需在真实 XNU 12377.121.6 构建树复核 |
| 真机 PSCI / TCS / PDC DTB 参数 | **已实测解析**（`reports/fastboot-capture/sleep-dtb.json`）：真机 `1061b595 fastboot`（`product:sheng`、slot a、unlocked、secure）当前 ABL 不支持 `fastboot fetch` / `oem dump`，`fastboot boot` 的 Linux reader 黑屏、EDL 9008 无 SM8550 firehose loader；改用同 SoC 的 stock DTB dump（`sheng-stock-04.dtb`，528,990 B，FDT v17）解析，并由 `scripts/sheng-sleep-dtb-states.py --selftest` 固化验证。完整结果见下节 |
| 实机 CL5 / SS3 唤醒稳定性、PDC 布防、UFS park | **未验证**：当前 stock DTB 未见 SS3 状态字；需在真实 macOS 启动后按阶段 0→4 验证开盖唤醒、TCS sleep/wake 执行、UFS unpark 不丢盘与 8 h 功耗 |

## 真机 stock DTB 实测参数

来源：`work/tools/dtbs/sheng-stock-04.dtb`，输出：`reports/fastboot-capture/sleep-dtb.json`，复现命令：

```bash
python scripts/sheng-sleep-dtb-states.py --dtb ../tools/dtbs/sheng-stock-04.dtb \
  --out reports/fastboot-capture/sleep-dtb.json
```

**PSCI 状态字（唯一 3 个）**

| 状态字 | 节点 | 结论 |
|---|---|---|
| `0x40000004` | `/idle-states/silver-c4`, `gold-c4`, `gold-plus-c4` | C4，已知安全基线 |
| `0x41000044` | `/idle-states/cluster-d4` | **已知危险**（合盖唤醒复位进 fastboot），三层拦截永不启用 |
| `0x4100c344` | `/idle-states/cluster-e3` | 最深的可用候选，作为 CL5 验证起点 |
| — | — | **无 SS3 状态字**：固件未在本 DTB 暴露系统级睡眠态 |

**RPMh TCS（`/soc/apps_rsc@17a00000/drv@2/channel@0`，`qcom,tcs-offset=0xd00`）**

原始 `qcom,tcs-config = (2,3),(0,2),(1,2),(3,0),(4,1)`，按 DT 列序分配 TCS 编号：

| 类型 | 数量 | TCS 编号 |
|---|---|---|
| 2 = active | 3 | 0–2 |
| 0 = sleep | 2 | **3–4** |
| 1 = wake | 2 | **5–6** |
| 3 = control | 0 | — |
| 4 = fast | 1 | 7 |

与 sheng 树内三处独立证据完全吻合：`WifiProbe.cpp:321`（type 2 active×3、type 0 sleep×2、type 1 wake×2 按序编号）、`AdspProbe.cpp:239`（active TCS 0–2）、`ShengSleepVotes.h:23`（`kDefaultTcs = {3, 3, 5, 2, 16}`）及 `sheng_sleep_votes_host.cpp:85`（只写 TCS 3–6）。因此 `sheng-sleep-tcs=3 sheng-wake-tcs=5 sheng-sleep-tcs-sets=2` 可定论，不再依赖猜测。

**PDC 与唤醒引脚（`/soc/interrupt-controller@b220000`，`qcom,kalama-pdc`，phandle 66，`#interrupt-cells=2`）**

- `qcom,pdc-ranges` 5 段：pin 0–93→INTID 512–605，94–124→641–671，125→95，126–137→748–759，138–142→283–287。
- 从 `interrupts` / `interrupts-extended` 解析出 15 条真实 PDC 中断：SPMI pin 1→513、pin 3→515，ADSP pin 6→518，USB pin 14/15/17→526/527/529，I3C pin 30–37→542–549，EUD pin 11→523。
- 结合 Linux `pinctrl-sm8550.c` 的 `sm8550_pdc_map[]` 与 `KeyboardProbe.cpp:111`（IRQ GPIO 62、status GPIO 56、lid hall GPIO 171、tablet hall GPIO 172）：

| 唤醒线 | GPIO | PDC pin | GIC INTID |
|---|---|---|---|
| lid hall | 171 | 120 | 667 |
| keyboard IRQ | 62 | 100 | 647 |
| cover status | 56 | 68 | 580 |
| tablet hall | 172 | 85 | 597 |
| SPMI（电源键/RTC/充电） | — | 1（另 3） | 513（另 515） |

`gamepad_gpio_key` pinctrl 节点中的 `gpio56`/`gpio62` 与 `KeyboardProbe.cpp` 的引脚假设一致。`sheng-sleep-pdc-pins` 编码为 `120*1000000 + 100*1000 + 1 = 120100001`。

## 实机启用步骤（P0 验收通过后）

1. 真机 DTB 参数已在上一节实测取得；进入系统后仍可用 `scripts/sheng-sleep-dtb-states.py --proc-device-tree /proc/device-tree` 复核一次。
2. 追加启动参数并逐阶段验证（先 C4，再 CL5；本 DTB 无 SS3，depth 3 保持 0）：
   `platform-sleep=1 platform-sleep-depth=3 platform-sleep-states=0,40000004,4100c344,0 sheng-sleep-tcs=3 sheng-wake-tcs=5 sheng-sleep-tcs-sets=2 sheng-sleep-wake=0x1f sheng-sleep-pdc-pins=120100001 sheng-sleep-max=3600`
3. 按 `scripts/sheng-sleep-accept.py` 采集一整晚（8 h）数据，对照 op2pro 的「一晚约 2%、深睡占比约 99%」指标；确认 UFS unpark 不丢盘、Wi-Fi 自动重连、8 GiB 机不再出现 1 s dark wake。
4. 验收通过后，才把验证过的参数写入 `board.toml` 默认 `kernel_args` 并解除 ADT `sleep-disabled=1` 门控。

> 注意：预约唤醒入口 `sheng_sleep_alarm(uint32_t utc)` 与 op2pro 的 `sm8750_sleep_alarm()` 一样是供外部驱动/用户态服务调用的导出接口；目前 sheng 树内无 `IOPMrootDomain` 的 wake-by-date 挂钩。

## 真机启动与参数注入记录

镜像来源：`D:\Document\Downloads\sheng\sheng-images-macos-16k-run52343759042`（Actions run 52343759042，main 等价 v1.1.0），平板为 12 GB 内存 SKU，选用 `boot/boot-12gb.img`（71,266,304 B，`flash-sheng.sh` 的 SHA-256 期望 `6f4505fe...`）。该内核**不含本轮 P1/P2 补丁**：`kern.sheng.sleep_status`、`sheng-sleep-pdc-pins`、`sheng-sleep-tcs-sets` 等字符串均不存在，仅有基础 `platform-sleep` 支持，因此本轮真机跑的是「实测 PSCI/TCS 参数 + 官方基线内核」，用于先验证 C4/CL5 与唤醒链路的稳定性。

参数注入链路经源码与文档核实：

1. `boot-12gb.img` 为 Android boot header v4，`kernel_size=71,255,600` = gzip(BootShim + UEFI FD) 71,115,458 B + appended FDT 140,142 B，另有 6,608 B 对齐填充；无独立 ramdisk 字段。
2. gzip 解压后的 73,892,176 B FD 内偏移 `0x300030` 处嵌有 `UNXNFAT1` 卷（268,435,456 B，256 个独立 UEFI/Tiano 压缩的 1 MiB chunk），`EFI/UniXNU/unixnu.toml` 位于 **chunk 178** 的偏移 `540672`。UniXNU 只读取该文件的 `[[entry]] args` 传给 DarwinBoot，再写入 XNU `boot_args.CommandLine`；DTB `/chosen/bootargs` 不参与，故直接改 DTB 的注入路径无效。
3. `scripts/inject-sheng-unxnfat.py` 用 `TianoCompress.exe -e/--uefi` 只重压缩 chunk 178，复用尾部 77 个完全相同的全零压缩块腾出空间，重写 chunk 表并重新 gzip；不写任何分区。回读校验：unixnu.toml 2545→2663 B、chunk 178 压缩后 148470→148470 B、FD 长度不变、`xnu` entry 命令行 989 B（≤1000 B 上限），9 项 staged 参数全部就位。
4. 为满足 UniXNU 1000 字节命令行上限，从默认 930 B 参数中移除 13 项与睡眠验收无关的外围/诊断参数：`fingerprint=1 ethernet=1 awdl=1 als=2 bluetooth=1 dp=3 fb-half=2 gpu-dcvs=1 ca-triple-buffer=1 vm_compression_limit=163840 ci-mps=0 audio=4 apfs-boot-shim=1`；保留 `uefi-watchdog=1`、`timebase-hz=24000000` 与全部显示/输入/存储核心参数。`install` entry 保持原样。

启动记录：已用 `fastboot boot work/tools/boot-12gb-sleep.img`（仅 DTB 注入路径）临时启动一次，Booting OKAY，设备持续运行超过 10 分钟未回 fastboot、未出现 ADB/USB 串口；该次参数未进入内核命令行。真正含 9 项参数的 `work/tools/boot-12gb-sleep-unxnfat.img` 已生成并回读校验通过。

### C4→CL5 分级压测（第一轮，官方基线内核）

按 `reports/sheng-sleep-c4-args.txt` / `reports/sheng-sleep-cl5-args.txt` 生成两个临时镜像（`work/tools/boot-12gb-sleep-c4.img` 71,264,666 B、`work/tools/boot-12gb-sleep-cl5.img` 71,264,669 B），仅 `platform-sleep-depth=1|2` 不同，其余实测参数一致；`platform-sleep-states=0,40000004,4100c344,0`。

| 阶段 | 镜像 | 启动结果 | 观测 |
|---|---|---|---|
| C4 (depth=1, `0x40000004`) | `boot-12gb-sleep-c4.img` | GBL `fastboot boot` OKAY | 连续 40 s 未回退；约 2–4 min 后回到 **ABL** fastboot（`version:0.4`、`secure:no`，`fastboot boot` 报 `Unrecognized command boot`） |
| CL5 (depth=2, `0x4100c344`) | `boot-12gb-sleep-cl5.img` | GBL `fastboot boot` OKAY | **300 s 全程保持运行、未回 fastboot**（`reports/fastboot-capture/hw-monitor.jsonl`：`CL5-r1` 4.1 s 进入 running，窗口结束仍 running）；首次尝试因处于 ABL 入口传输失败 `AdbWriteEndpointSync failed (31)`，重进 GBL 后成功 |

本轮**无法读取内核诊断数据**：官方内核不含 `kern.sheng.sleep_status` / `kern.sheng.sleep_wake`，真机未暴露 ADB、SSH、VNC 或 USB 串口；`fastboot boot work/tools/sheng-dtb-reader.img` 虽 OKAY，但黑屏且无 CDC ACM 枚举，无法用 `scripts/read-sheng-log.py` 取回 BootLog 窗口。因此 C4 回 ABL fastboot 暂不能区分是崩溃/看门狗复位，还是自动唤醒后的正常复位。

新增 `scripts/sheng-sleep-hw-monitor.py`：在 `fastboot boot` 后以 2 s 间隔轮询 `fastboot devices`，把进入/离开 fastboot 的时间戳写成 JSONL，用于量化每轮存活时长与意外复位。后续需在带 P1/P2 补丁的内核上重新执行 C4→CL5，才能采集 sysctl 深睡占比、唤醒源与 8 h 耗电。

## 验收标准（三层）

### 第 1 层：黑盒稳定性（当前官方基线内核可执行）

1. 每阶段 `fastboot boot` 后连续观察 ≥300 s，运行 `python scripts/sheng-sleep-hw-monitor.py --seconds 300 --label <stage>-r<n>`，判定「未回 fastboot」。
2. 物理合盖 → 静置 30–60 s → 开盖，连续 5 轮；每轮 PASS 条件：屏幕 5 s 内点亮、不回 fastboot、不重启、UFS 未丢盘、Wi-Fi 自动重连；出现任一 FAIL 即停在该阶段。
3. 顺序：C4（depth=1，`0x40000004`）→ CL5（depth=2，`0x4100c344`）；本 DTB 无 SS3，`0x41000044` 必须始终被排除在 `platform-sleep-states` 之外。

### 第 2 层：sysctl 可观测验收（需带 P1/P2 补丁的内核）

进系统后采集 `sysctl -n kern.sheng.sleep_status` 与 `sysctl -n kern.sheng.sleep_wake`：

- C4：`stage=2 ready=1 depth=1/1 psci=0x40000004 votes>0 refused=0 last_err=0`，`waits` 随睡眠轮次递增。
- CL5：`depth=2/2 psci=0x4100c344 cut=0 mode=0`（OSI grant）、`refused=0`。
- PDC：`armed=1f`、`intids=667/647/513`、`wake=lid/power/kbd/usb/alarm`；合盖后 `waits` 递增、开盖后 `wake` 正确归因。
- 时间补偿：每次唤醒后系统时间前进与实际睡眠时长一致，不出现回拨或跳变。

### 第 3 层：8 h 功耗验收（需第 2 层内核）

运行 `python scripts/sheng-sleep-accept.py --hours 8`（或手工记录前后电量 + sysctl），脚本 PASS 判据：

- `stage == 2`、`rpmh_votes > 0`、`refusals == 0`
- `deep_sleep_share >= 0.90`（对标 op2pro 约 99%）
- `projected_8h_drain_pct <= 5.0`（对标 op2pro 一晚约 2%）

同时确认 UFS unpark 不丢盘、Wi-Fi 自动重连、8 GiB 机 1 s dark wake 消失。三层全部通过后才把实测参数写入 `board.toml` 默认 `kernel_args` 并解除 ADT `sleep-disabled=1`。

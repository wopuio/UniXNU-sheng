# sheng 低功耗深度睡眠移植（对照 OPPO Pad Mini）

本目录是根据 `GuangYiDing/OPPO-Pad-Mini-macOS-Release` 的深睡机制，为 `UniXNU/UniXNU-sheng`（Xiaomi Pad 6S Pro，SM8550）落地的完整实现。两仓共用同一块地基：OPPO 的 `0050-opd2515-platform-sleep.patch` 明确写明衍生自 sheng 的 `sheng-platform-sleep.patch`，且两机都是 Gunyah 固件、同一套 RPMh cmd-db / apps RSC 与 UFSHCI 寄存器。OPPO 在此之上补完了 **PSCI OSI 模式协商 + RPMh sleep/wake 投票撤轨 + 外设按序下电**，sheng 此前只实现了核心级断电的 `0x40000004` 浅睡眠。

## 1. 移植对照

| 机制 | OPPO Pad Mini (OPD2515) | sheng (SM8550) 落地位置 |
|---|---|---|
| RPMh sleep/wake TCS 投票表 | `Opd2515SleepVotes.h` + `fillVotes()` | `package/ShengSleepVotes.h` + `package/ShengSleepRpmh.cpp`（从实机 cmd-db 查地址，唤醒值取运行态最后投票，绝不硬编码 OPPO 电压值） |
| 睡眠计划与 PSCI OSI 协商 | `Opd2515SleepPlan.h` | `package/ShengSleepPlan.h`（`SuspendMode`、`votesMayGo`、`cutOf`、`secondsOf`、`again`） |
| Gunyah 看门狗守卫与内存 dump | `Opd2515SleepGuard.h` | `package/ShengSleepGuard.h`（SMC 号与 `BootResetCore.h` 完全一致） |
| UFS link hibernate 与时钟门控 | `Opd2515UfsPark.{h,cpp}` + `Opd2515UfsParkProto.h` | `package/ShengUfsPark.{h,cpp}` + `ShengUfsParkProto.h` |
| 分级深度状态与 `goDown/comeUp/deepWait` | `Opd2515Sleep.cpp` | `package/ShengSleep.cpp` + `package/ShengSleep.h`（`sheng_sleep_parse_states`） |
| ArmCpu `register_poll/register_wait/wake_after` | 外部 ArmCpu 组件 | `patches/armcpu/sheng-sleep-deep-wait.patch`（针对 `UniXNU/ArmCpu` 的 `ArmCpu.cpp`） |
| 板级就绪门控 | `0050` 的 `opd2515_sleep_ready` | `patches/xnu-12377/sheng-platform-sleep.patch` 的 `sheng_sleep_ready` |
| PM 超时客户端控制台诊断 | `0052` | `patches/xnu-12377/sheng-sleep-late-clients.patch`（sheng 用 `kprintf`） |
| 主动入睡守护进程 | `tools/tablet/opd-sleepd/` | `tools/tablet/sheng-sleepd/`（`sheng-sleepd.c` + `install.sh`） |
| 睡眠状态 sysctl 与深睡统计日志 | `kern.sheng.sleep_status` 依赖 | `package/BootDiagExport.c`（`kern.sheng.sleep_status` + `[sleep deep]` 行） |
| DTB idle-states 压测 | 实机 DTB | `scripts/sheng-sleep-dtb-states.py` + `scripts/sheng-sleep-stress.py` |
| host 测试 | `tests/sleep_*_host_test.cpp` | `package/tests/sheng_sleep_*_host.cpp` + `scripts/check-sheng-sleep-deep-host.py` |

## 2. 关键安全设计

1. **默认仍是 C4，不冒进。** `gStates = {0, 0x40000004, 0, 0}`，`gDepth = 1`。集群态 `0x41000044` 曾在 sheng 实机合盖唤醒时复位回 fastboot（`porting.toml:2010`），因此 CL5/SS3 必须由实机 DTB `idle-states` 取得状态号后显式开启。
2. **没有实机参数就不发状态号。** `platform-sleep-states=0,40000004,<cl5>,<ss3>` 解析任一状态为 0 时，`gDepth` 自动回退到最后一个非零深度；`armcpu_sleep_deep_state()` 对 0 状态返回 WFI。
3. **撤票的前提是能恢复。** `ShengSleepRpmh.cpp` 只写入在 cmd-db 中查到、且能从 active TCS 读回唤醒值的资源；`votesMayGo()` 还要求 OSI 已授权、UFS 已 park、视频核已关、其他核已 off。任一不满足则不撤轨。
   **`mmcx.lvl` 已从睡眠轨表排除**：显示冷保存尚未移植，撤 MMCX 会清掉 DPU/LM0/LM1 与面板状态导致唤醒后黑屏或卡死，因此 MMCX 在睡眠期间保持供电；`check-sheng-sleep-deep-host.py` 有断言防止它被误加回。
4. **唤醒后按原序恢复。** `restore()` 先撤 sleep/wake TCS 集，再恢复 UFS 时钟与 link，最后恢复 TLMM 中断配置。
5. **看门狗守卫。** Gunyah 30 s 狗仅在内存 dump 确认关闭后启用；深睡时 `boot_reset_watchdog_sleep_suspend()` 关狗、唤醒后 `resume` 开狗并重喂。

### 2.1 `0x41000044` 危险状态规避（三层防线）

**现象与来源**：`0x41000044` 是 SM8550 DTB 中的集群级 `domain-idle-state`（`cluster-sleep-0`）。`porting.toml:2010`（revision `732eb51fb83c06f7d7dc0fc62fba09fc4193f0e1`）记录了 sheng 实机用它做深睡时，合盖唤醒会复位进 fastboot。机制上（推断，未逐寄存器证实）：集群域掉电后 Gunyah/ABL 的唤醒恢复路径异常触发冷复位，ABL 读 PMIC SDAM scratch cell 决定进入 fastboot（`BootResetCore.h`）。这是固件级危险，不是可调配置，因此**无论 DTB 是否声明、boot-arg 是否显式传入，都不得把它发给 PSCI CPU_SUSPEND**。

| 防线 | 位置 | 行为 |
|---|---|---|
| 1. 运行时硬拦截 | `ShengSleep.h`：`SHENG_SLEEP_FORBIDDEN_CLUSTER`、`sheng_sleep_state_forbidden()`、`sheng_sleep_sanitize_states()` | `sleepThread()` 解析 `platform-sleep-states` 后统一 sanitize：C4 槽（深度 1）降级为 `0x40000004`，更深槽（深度 2/3）降级为 `0`（WFI，令 `gDepth` 自动回退到 C4）；`platform-sleep-psci` 覆盖同样拒绝；记 `IOLog` 与 `sheng_deep_sleep_stats[5]`（日志 `[sleep deep]` 的 `blocked=`）。`goDown()`/`deepWait()` 再由 `safePsciState()` 兜底，任何路径都不会发出该状态。 |
| 1b. 可写 sysctl 拦截 | `BootDiagExport.c`：`kern.unixnu.sleep_psci` | 这是能直接调用 `armcpu_sleep_psci_control(1, value)` 的 root 可写入口，避开 `ShengSleep.cpp`；现对 `0x41000044` 返回 `EINVAL`，并更新 `d_sleep_psci` 描述标注 forbidden。 |
| 2. 计划生成屏蔽 | `sheng-sleep-dtb-states.py`（`KNOWN_BAD_CLUSTER`，`classify()` 与 `build_boot_args()` 双重过滤）、`sheng-sleep-stress.py` `build_stages()` | 从 DTB 推导与生成 `platform-sleep-states` 时排除该状态，绝不写入压测 boot-arg。 |
| 3. 判据 STOP | `sheng-sleep-stress.py` `judge()` | 若 `kern.sheng.sleep_status` 出现 `psci=41000044`，立即判 `FAIL` 并停止，不进入下一级。 |

**实机验证规避生效**（无需真的睡进危险态）：
- `sysctl -n kern.unixnu.sleep_psci` 读出当前安全状态；`sysctl -w kern.unixnu.sleep_psci=0x41000044` 应返回 `EINVAL`（十进制 `1090529092`）。
- 以 `platform-sleep-states=0,40000004,41000044,200b354` 启动，日志应出现 `sheng sleep: refused 1 forbidden cluster state(s) 0x41000044 in platform-sleep-states`，且 `kern.sheng.sleep_status` 的 `psci=40000004`、`depth=1/1`，由 `while (gDepth > 0 && gStates[gDepth] == 0) --gDepth` 自动回退到 C4。
- host 侧 `sheng_sleep_states_host.c` 与 `sheng-sleep-stress.py --selftest` 已覆盖危险态注入用例。

## 3. 启动参数与构建

- `platform-sleep=1`：已在 `BootWatchdogPolicy.c:96` 内置；现在必须等 `sheng_sleep_ready=1` 才解除 `gSleepDisabledFlag`。
- `platform-sleep-depth=0..3`：默认 `1`（C4）；`3` 才启用 RPMh 撤轨与 UFS park。
- `platform-sleep-states=0,40000004,<cl5>,<ss3>`：从实机 DTB `idle-states` / PSCI 固件取得。
- `platform-sleep-psci=<hex>`：兼容旧参数，覆盖当前深度的状态号。
- `sheng-sleep-tcs=<n>` `sheng-wake-tcs=<n>` `sheng-sleep-tcs-sets=<1|2>`：仅在实机 `qcom,tcs-config` 与默认 `{3,5,2}` 不同时才覆盖。
- `scripts/build-gop-legacy-display-27.py` 已加入全部新增 `.cpp/.h`。
- `patches/armcpu/sheng-sleep-deep-wait.patch` 针对 `UniXNU/ArmCpu` 的 `ArmCpu.cpp`（已在本工作区 `repos/ArmCpu-main` 快照上 `patch -p1` 实际应用并通过 ArmCpu host 测试；实机构建时须同样应用到所用 ArmCpu 组件源码）。`patches/xnu-12377/sheng-sleep-late-clients.patch` 已追加到 `series`。

## 4. 分阶段实机验收（必须按顺序）

可观测入口：`sysctl -n kern.sheng.sleep_status`（`BootDiagExport.c` 注册，调用 `sheng_sleep_format_status`）输出一行
`stage=%d ready=%u depth=%u/%u psci=%x votes=%d waits=%d refused=%d last_err=%d cut=%d mode=%d; <rpmh>`；
UFS 日志另有 `SL ...`、`[sleep deep]`、`[sleep psci]` 行（`read-sheng-log.py` 解码）。

1. **阶段 0（不改变行为）**：只打 `sheng-platform-sleep.patch` 与 `sheng-sleep-late-clients.patch`，保持 `platform-sleep-depth=1`。确认 `sheng sleep: sleeping, depth 1 (psci 40000004)` 与原有唤醒行为一致，且 `kern.sheng.sleep_status` 可读（`stage=2 ready=1`）。
2. **阶段 1（ArmCpu 扩展）**：应用 `patches/armcpu/sheng-sleep-deep-wait.patch`，确认 `sheng sleep: board deep wait registered (depth 1)`。用 `/sys/kernel/debug/pm_genpd` 或 `rpmh-stats` 核对 C4 功耗与唤醒源。
3. **阶段 2（读取实机状态号）**：从实机 DTB 提取 idle-states 与 TCS 编号（见下节），先用 `platform-sleep-depth=2 platform-sleep-states=0,40000004,<cl5>,0` 逐级压测，观察 `sheng_deep_sleep_stats[2]`（PSCI 拒绝次数）与 `[3]`（最后错误码）。
4. **阶段 3（SS3 撤轨）**：`platform-sleep-depth=3 platform-sleep-states=0,40000004,<cl5>,<ss3>`，UFS park 的 GCC 时钟分支偏移已按 SM8550 `gcc-sm8550.c` 核对（AHB `0x024`，`0x028` 为 tx_symbol_0），先确认 UFS park/unpark 无丢盘（`sheng_ufs_park_proto::lost()`），再确认 `sheng_deep_sleep_stats[4]`（RPMh 投票数 > 0）与唤醒后 `cx.lvl`、`MC0`、`SH0` 恢复（`mmcx.lvl` 已排除，全程保持供电）。用电流计验收空载功耗（OPPO 目标 `<800 mW` 作参考；保留 MMCX 会略高于该值）。
5. **阶段 4（主动入睡）**：在 `/usr/local/libexec` 安装 `sheng-sleepd` 并 `install.sh install <path>`，先 `-n` dry-run 观察断言持有者，再正式启用。

### 4.0 fastboot 阶段只读采集（此阶段不能压测）

fastboot 下 ABL/固件尚未交出系统，没有 `kern.sheng.sleep_status` 与 `pmset sleepnow`，因此深睡压测必须等 UniXNU 启动后进行。fastboot 阶段只做只读采集：

```sh
# 在有 USB 权限的宿主终端执行（勿用 erase/flash 等写命令）
sudo sh scripts/sheng-sleep-fastboot-capture.sh
# 若手头已有固件包里的 dtb / 反编译 dts，可直接离线推导状态号与压测计划：
sudo sh scripts/sheng-sleep-fastboot-capture.sh --dtb path/to/sheng.dtb
```

产出保存在 `reports/fastboot-capture/`：`fastboot-devices.txt`、`getvar-all.txt`（含 serial、unlocked、分区大小），以及有 DTB/DTS 时的 `sleep-dtb.json`、`stress-plan.txt`、`stress-report.md`。系统启动后，用 `/proc/device-tree` 重新导出一次 `sleep-dtb.json` 更准确（ABL overlay 已应用），再按 4.1 执行压测。

### 4.1 DTB idle-states 压测脚本与判据

两个脚本把上述阶段 2/3 变成可重复、不会冒进的实机流程（均带 `--selftest`）：

```sh
# 1) 从实机 DTB 提取状态号与 TCS（纯 Python FDT 解析，无需 dtc）
python3 scripts/sheng-sleep-dtb-states.py --proc-device-tree /proc/device-tree --out sleep-dtb.json
#    也可在读卡/日志机上对抓回的 .dtb 或反编译 .dts 运行：--dtb FILE / --dts FILE
#    输出 derived.c4 / cl5 / ss3 与可用 boot-args；状态号一律取自 DTB，绝不臆造，
#    并标注已知危险的 0x41000044（合盖唤醒回 fastboot）。

# 2) 先按 C4 生成分级压测计划与结果模板
python3 scripts/sheng-sleep-stress.py --dtb-report sleep-dtb.json --out stress-report.md

# 3) 真机逐级压测（C4 -> CL5 -> SS3，任一级 FAIL 即停止，不进入更深状态）
python3 scripts/sheng-sleep-stress.py --dtb-report sleep-dtb.json --run \
  --read-cmd 'sysctl -n kern.sheng.sleep_status' \
  --boot-arg-cmd '<设置 boot-args 并重启的命令，用 {args} 占位>' \
  --sleep-cmd '<触发一次合盖/睡眠唤醒的命令>' --rounds 5 --out stress-report.md
```

每级通过判据（全部满足才允许进入下一级）：

| 阶段 | 必要判据 |
|---|---|
| C4（depth=1） | `stage=2 ready=1 depth=1/1 psci=40000004 refused=0 last_err=0`，每轮 `waits` 严格递增；唤醒正常、无 fastboot 复位 |
| CL5（depth=2） | 上述 + `depth=2/2 psci=<cl5> mode=0`（OSI 模式已授权） |
| SS3（depth=3） | 上述 + `depth=3/3 psci=<ss3> votes>0 cut=0`（RPMh 睡眠投票已发出且计划未被打断），唤醒后 UFS 未丢盘、rail 恢复 |

注意：主线 `sm8550.dtsi` 只有 C4 (`0x40000004`) 与 cluster 态（`0x41000044`、`0x4100c344`），**没有系统级 SS3 状态号**；CL5/SS3 必须由实机 Gunyah 固件的 DTB `idle-states` 提供，脚本在无该状态时不会编造，压测自然停在可用深度。

## 5. host 验证结果

在 x86_64 宿主机运行（UBSan；ASan 在部分受限容器中无法映射 shadow memory，可用 `SHENG_SLEEP_HOST_SANITIZER=undefined` 指定）：

```
python3 scripts/check-sheng-sleep-deep-host.py
sheng_sleep_votes_host.cpp: sleep_votes_host_test: ALL PASS
sheng_sleep_plan_host.cpp: sleep_plan_host_test: ALL PASSED
sheng_sleep_guard_host.cpp: sleep_guard_host_test: ALL PASSED
sheng_ufs_park_host.cpp: ufs_park_host_test: ALL PASS
sheng_sleep_states_host.c: sheng sleep states host: 30 checks PASS
sheng sleep integration host: 32 checks PASS (498 checks in sheng_sleep_host.c)
sheng-sleep-dtb-states.py: selftest PASS (4 states, 1 rsc, C4/CL5/SS3 derived)
sheng-sleep-stress.py: selftest PASS (criteria engine, 13 checks)
PASS: sheng deep sleep host tests
```

## 6. 已知限制

- 显示冷保存（`Opd2515DispCold.cpp`）尚未移植；已按安全默认把 `mmcx.lvl` 从 `ShengSleepRpmh.cpp` 的 `kRailResources[]` 排除，MMCX 在睡眠期间保持供电，避免撤轨后 DPU/LM0/LM1 与面板寄存器丢失导致唤醒黑屏/卡死。代价是深睡空载功耗高于撤 MMCX 的理想值；待移植显示冷保存/恢复并在实机验证后，再把 `mmcx.lvl` 加回睡眠轨表。
- **UFS park GCC 时钟偏移已按 SM8550 核对完毕**：对照 Linux v6.6 `sm8550.dtsi`（UFS HC `0x01d84000`、GCC `0x00100000`，UFS 窗口 `0x177000 = +0x77000`）、`gcc-sm8550.c`、`ufs-qcom.c`、`ufshci.h`，把 `ShengUfsParkProto.h::kBranches` 从 OPPO SM8845P（`gcc-alor.c`）的偏移修正为 SM8550 的 CBCR/mux 偏移。关键差异：SM8550 的 AHB 时钟是 `0x024`，而 `0x028` 是 `gcc_ufs_phy_tx_symbol_0_clk`——照搬 OPPO 的 AHB `0x028` 会关错时钟。UFS HC 侧寄存器（标准 UFSHCI 4.0 + ufs-qcom 的 `REG_UFS_CFG1=0xdc` BIT(26)）两机一致。`sheng_ufs_park_host.cpp` 已用 SM8550 偏移建模，`check-sheng-sleep-deep-host.py` 有防回归断言。初始化 `kShengUfsParkLanes/Axi/Aggre` 前仍建议用实机 DTB `/proc/device-tree` 或 `rpmh-stats` 复核一次时钟名，并先用 `kShengUfsParkUnipro | kShengUfsParkRefClk` 子集验证。
- `sheng-sleepd` 没有 `kern.sheng.screen_wait` sysctl，改用 HID 空闲时间；若后续内核导出 `kern.sheng.sleep_status`，守护进程会自动读取以确认深睡就绪。
- **ArmCpu 深睡等待补丁已落地**：`patches/armcpu/sheng-sleep-deep-wait.patch` 在 `UniXNU/ArmCpu` 的 `ArmCpu.cpp` 增加 `armcpu_sleep_register_poll / _wait / wake_after` 三个导出，并在等待循环中周期调用 `poll()`、以 `boardWait()` 取代一次 WFI。关键修正：`boardWait()` 内部执行板级 `PSCI CPU_SUSPEND`（会掉电并从 reset vector 唤醒），因此让 `boardWait` 与 ArmCpu 自身 CPU_SUSPEND 两条路径**共用** `gSleepDeep` 上下文保存、`gSleepDeepPending` 置位与 PoC `cleanToMemory`，确保唤醒后 `sleepDeepFinish()` 能恢复 SPI/GIC 状态；同时修正 `pollAt` 初始化统一使用原子读取的 `pollMs`。补丁已在本机 `ArmCpu` main 快照（2026-12-28）干净应用，`armcpu_sleep_host.c` 1053 项、`armcpu_psci_idle_host.c` 318 项与 PoC 刷写断言均通过。若实机所用 ArmCpu 版本与 main 有差异，需按实际 `ArmCpu.cpp` 重新生成该补丁。

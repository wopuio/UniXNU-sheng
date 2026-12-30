# sheng staged DTB idle-states sleep test

Run stages in order; stop at the first FAIL. Reboot with the listed boot args
and repeat `sysctl -n kern.sheng.sleep_status` after each lid/power wake.

## Stage 1: C4 (psci=0x40000004)

Boot args: `platform-sleep=1 platform-sleep-depth=1 platform-sleep-states=0,40000004,4100c344,0 sheng-sleep-tcs=3 sheng-wake-tcs=5 sheng-sleep-tcs-sets=2 sheng-sleep-wake=0x1f sheng-sleep-max=3600 sheng-sleep-pdc-pins=120100001`

Criteria: core rail power-down; baseline, must pass before any deeper stage; stage=2, ready=1, depth=1/1, psci=0x40000004, refused=0, last_err=0, waits advancing

| Round | stage | ready | depth | psci | votes | waits | refused | last_err | cut | mode | result |
|---|---|---|---|---|---|---|---|---|---|---|---|
| 1 | | | | | | | | | | | |
| 2 | | | | | | | | | | | |
| 3 | | | | | | | | | | | |
| 4 | | | | | | | | | | | |
| 5 | | | | | | | | | | | |

## Stage 2: CL5 (psci=0x4100c344)

Boot args: `platform-sleep=1 platform-sleep-depth=2 platform-sleep-states=0,40000004,4100c344,0 sheng-sleep-tcs=3 sheng-wake-tcs=5 sheng-sleep-tcs-sets=2 sheng-sleep-wake=0x1f sheng-sleep-max=3600 sheng-sleep-pdc-pins=120100001`

Criteria: cluster/system state; requires OSI mode grant (mode=0); stage=2, ready=1, depth=2/2, psci=0x4100c344, refused=0, last_err=0, waits advancing
           + mode=0 (OSI grant)

| Round | stage | ready | depth | psci | votes | waits | refused | last_err | cut | mode | result |
|---|---|---|---|---|---|---|---|---|---|---|---|
| 1 | | | | | | | | | | | |
| 2 | | | | | | | | | | | |
| 3 | | | | | | | | | | | |
| 4 | | | | | | | | | | | |
| 5 | | | | | | | | | | | |

## Measured idle power (optional, current meter)

| Stage | idle mW | wake ok | UFS intact | notes |
|---|---|---|---|---|
| C4 | | | | |
| CL5 | | | | |

# 架构与工作原理

> 本文描述的是当前**已在宝骏云朵 EQ100 实车测试**的方案。  
> 宝骏云海 v1.09 只是把仪表侧 `vid10010` 补丁做了静态移植，**没有实车测试**；是否可用见 [STATUS.md](STATUS.md)。

## 总览

```text
车机 (Android 9, root)                                   仪表 (AMT630HV100, FreeRTOS)
┌───────────────────────────────┐                        ┌──────────────────────────────┐
│ SrVd (app_process + dex)      │  TCP 127.0.0.1:9998    │ vid10010 补丁 (C, RX 注入)     │
│  └ 虚拟屏 1280×480             │   RGBA 原始帧           │  ├ TCP 10010 收 MJPEG          │
│     └ autoivi AutoActivity    │ ─────────────────────► │  ├ MFC 硬解 → NV12             │
│         (frida resize/setres) │                        │  ├ 写 LCD layer0 (1280×480)    │
│ q100_host (C, aarch64 静态)    │  XG10 v1 / TCP 10010   │  └ luma-key 抠出 layer1 原厂UI │
│  ├ 取帧/合成/调色/JPEG 编码    │ ─────────────────────► │     保留在最上层                 │
│  └ XG10 会话/门控/流控         │                        └──────────────────────────────┘
│ frida guards:                  │
│  ├ autoivi_guard (泊车/布局)   │
│  └ mms_guard (拦截车机强制分屏) │
│ dsh_sr_boot.sh 看门狗          │
│  ├ 冷启动延迟 + autoivi 就绪检查│
│  ├ 帧停滞自愈 + 现场抓取        │
│  └ 行车/泊车交接               │
└───────────────────────────────┘
```

## 工作原理

- 车机不显示辅助行车分屏：autoivi 的 `AutoActivity` 被 `SrVd` 放到原生 1280×480 虚拟屏渲染（与仪表帧缓冲 1:1），`q100_host` 直接从 `SrVd` 取帧。
- 仪表侧通过两个 BL hook 把补丁代码注入原厂 `vid10010` 进程里（纯 RX 代码 + 一块 4 KB 控制块），不改 Bootloader / BAM / ROMA / AWTK；只在收到第一帧并解码成功后才点亮 LCD layer0，断流 3 秒自动回退原厂 layer1。
- 白天 / 黑夜主题、原厂弹窗、电池电量等原厂 UI 由仪表 AWTK layer1 正常绘制；补丁按主题把 layer1 背景变透明、只留 UI 元素叠在 SR 上（白天清浅蓝 page bg；黑夜按页面分类：功率页用白天模板恢复静态暗色 UI、胎压页用原厂车模掩码、电机页只做亮度抠图；电机页探测改用「电机转速」静态标签避开功率动态数字；电池底板使用模板轮廓；安全带图标仅在检测到原厂纯红轮廓时按图标形状清除，避免告警遮罩被挖方块）。
- 车机侧 guard（`autoivi_guard.js`）在 1280×480 全屏 SR 基础上：隐藏原厂 SR 仪表图标、将清洁摄像头提示卡居中到可见区域、在左上角 `(26,10)` 用独立透明悬浮窗显示 34px 时钟（窗口标题 `dsh_clock_overlay`，不进入 AutoActivity 视图树，避免 SurfaceView 挖孔造成 SR 左侧缺块），并把 SR 原生红绿灯三控件整体恢复到右上角 `(1200,98)`（灯体 60×110，方向箭头与倒计时随动）。
- 点击「辅助泊车」时：guard 写 `park_req` → 看门狗停整条 SR 管线 → autoivi 回车主屏按原厂流程显示泊车界面；点回「辅助行车」自动重建 SR 管线回仪表。

## 看门狗（`dsh_sr_boot.sh`，v22）

看门狗的核心工作：

- **启动管线**：`SrVd --w 1280 --h 480 --dpi 160 --port 9998 --fps 40` → 等 `AutoActivity` 窗口 → frida `resize`（LayoutParams 1280×480 + 归位）→ `setres`（Unity `SetResolution(1280,480,false)`）→ `autoivi_guard` → 启动 `q100_host --srfull --sf-native --srvd 127.0.0.1:9998 --fps 30 --quality 70 --enc-thread --trace ... --seconds 3600`。
- **冷启动闸门（v19）**：用 `/proc/sys/kernel/random/boot_id` 对比 `/data/local/dsh/sr_boot_bootid` 区分真冷启动与同一次开机内的看门狗重启。冷启动时：`boot_completed` 后等 20 s → 等 `com.dji.autoivi` 启动成功（进程存在 + `AutoStateService` 已登记，连续两次确认）→ 额外再等 30 s → 补足提速后的总等待（`COLD_BOOT_TOTAL=110` s）→ 才开始起投屏链路。主循环每次起管线前也要求 autoivi 就绪。
- **休眠唤醒闸门（v20）**：熄火后车机通常只是 suspend 而不是 Android 重启（`boot_id` 不变，v19 冷启动闸门不会触发）。看门狗主循环每轮把当前时间写进 `/data/local/dsh/sr_boot_tick`；若下一轮间隔超过 25 s（说明系统挂起过），走 wake gate：清掉旧 park/relayout 标志、停掉休眠前残留的 host/SrVd、等 autoivi 就绪后 `start_pipeline` 整条重建，避免用旧虚拟屏/半截状态硬撑导致仪表不出 SR。
- **下电/充电闸门（v21，v22 修正）**：看门狗每轮通过 `/data/local/tmp/vehicle_gate.dex`（`VehicleGate.java`）读取车辆状态：`VEHICLE_STATE_READY`、`KEY_POWER_STATE`、`EV_CHARGE_PORT_CONNECTED/OPEN`、充电功率。下电（`KEY_POWER_STATE=0/1`）或充电（充电口连接/打开或充电功率>0）时 `stop_pipeline` 停掉 q100_host/autoivi/SrVd、清 park/relayout 标志并进入 suspended 低频轮询，不启动任何 SR 组件；连续两次读到 running 才等 autoivi 就绪后重建管线。v22 起不再单凭 `VEHICLE_STATE_READY=0` 判停（上电未 READY 时会被误判为下电而挂起投屏）。冷启动和休眠唤醒也先过车辆状态闸门，下电充电期间不会空等或重启投屏。
- **帧停滞自愈**：以 `trace.log` 修改时间做心跳，8 s × 2 次判定停帧 → 先抓现场（autoivi 线程栈 `debuggerd -b`、各日志尾部存 `/data/local/dsh/stall_diag_*.txt`，保留最近 5 份）→ 停管线 → 重建（v18 起平均约 20 s，旧版约 80 s）。
- **泊车交接**：见上节。
- **其它自愈**：autoivi pid 变化重挂 hooks；guard 掉了重挂；窗口尺寸漂移重建；host 死了重启。

## 代码位置

| 部分 | 路径 |
|---|---|
| 云朵仪表补丁、刷写/只读探测脚本 | [q100/instrument/](../q100/instrument/) |
| 车机侧 `q100_host` | [q100/host/](../q100/host/) |
| `SrVd` | [q100/srvd/](../q100/srvd/) |
| Frida resize / setres / guards | [q100/frida/](../q100/frida/) |
| 看门狗与 init rc | [q100/sr_boot/](../q100/sr_boot/) |
| 云海 v1.09 仪表侧移植（未实车测试） | [yunhai/](../yunhai/) |

> 云海的仪表补丁地址与云朵不同，见 [yunhai/README.md](../yunhai/README.md)；车机侧脚本沿用了云朵方案，但云海上的实际表现**没有实车验证**。

## 重要坑

- 如果车机上还留着以前的「开机自动分屏」rc（`/system/etc/init/dsh_boot_autostart.rc`，或 `.rc.disabled`），**必须把它移出 `/system/etc/init/`** 并停掉服务。Android 9 的 init 连 `.rc.disabled` 也会解析；残留服务在休眠唤醒后会自己点分屏，把 AutoActivity 拉回主屏，导致 SrVd 收不到帧、仪表没有 SR。
- 具体部署/刷写命令、前置检查和版本基线见 [q100/README.md](../q100/README.md)。

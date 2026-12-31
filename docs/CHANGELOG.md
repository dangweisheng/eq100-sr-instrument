# 版本对应与变更记录

## 当前版本 / 验证状态

| 车型 | 仪表补丁 | 车机侧 | 实车测试 |
|---|---|---|---|
| 宝骏云朵 EQ100 | v24 | q100_host v20、dsh_sr_boot.sh v22 | ✅ 已实车测试（v24 已刷入，待路试确认） |
| 宝骏云海 v1.09 | 实验性移植（未实车测试） | 未实车验证 | ⚠️ 未实车测试 |

## 2026-12-31 车机侧投屏性能优化（偶然轻微卡顿）

- **q100_host v21**：构建由 `-Os` 改为 `-O2`；`g_rgb` / `g_enc_in` 改为双缓冲 ping-pong，编码线程直接读取上一帧缓冲，取消每帧 1.84MB `memcpy`；启动时自设 `setpriority(-5)`，看门狗重建后仍保持优先级。实测合成耗时 `comp` 约 6.5→2.3ms，`q100_host` CPU 约 90%→62%。
- **SrVd v21**：每帧 `new byte[W*H*4]`（2.46MB/帧，约 74MB/s 分配）改为 4 个复用帧缓冲池 + 引用计数，发送线程写完即释放；实测 `SrVd` CPU 约 34%→20%，不再持续制造大对象 GC。帧率门控从固定 25ms（`--fps 40`）改为仅拦截 <12ms 的重复突发帧：原来偶尔一个 25-33ms 的短间隔帧被拒收后会变成 66ms 空档；现在 `raw` 与限帧后帧率一致，日志每 5 秒输出 `fps / raw / gap avg / max / dropped`。
- **实测效果（最近 1200 帧 trace）**：平均 29.9fps，`dt>40ms` 从优化前约 6.4%（部分时段 10%+）降到约 4.9%（4.1-6.4% 随后台负载波动），p99 48.8→45.6ms，最大间隔 70.1→52.1ms。当前尖峰仍有 74/77 是 `cap>35ms`（等待 SrVd 源帧），host 合成/发送自身开销 p95 仅 0.3ms，说明瓶颈已转为 autoivi/SurfaceFlinger 的源帧节奏。
- **后台负载对照**：临时把 QQ 音乐、语音引擎、导航 `renice 10` 后 `dt>40ms` 进一步降到 4.1%、最大间隔 50.7ms，测试后已恢复原优先级；说明后台音乐/语音占 CPU 会放大源帧抖动。建议测试时关闭 QQ 音乐，或后续由看门狗按需降低后台媒体进程优先级。

## 2026-12-31 v24：修复夜间功率输出背景条闪断 + 安全带提示方块

- **夜间页面识别修正**：`night_is_motor_page()` 探针从 `Voltage_text (82,262,90,40)`（与动态 `Power_data (30,232,204,100)` 重叠，功率数字变大左移时会误判成电机页）改为静态标签「电机转速」`(85,231,84,20)`；功率页稳定命中 `page_kind=0`，黑夜「输出功率」背景条/弧形底板不再时有时无，电机页仍能识别（实测 619 个亮像素，功率页 0 个）。
- **安全带提示改为轮廓检测**：删除 `x 208..304, y 6..50` 无条件整块矩形清 alpha；改为在 `seatbelt1_mask.png` / `seatbelt2_mask.png`（原厂 `ICON_SeatBelt` / `ICON_SeatBelt2` 40×40 轮廓）内检测纯红像素（R≥220、G≤60、B≤60，≥32 px）才按图标轮廓清除；安全带图标未显示时不再在告警遮罩上挖出 96×44 方块，红色告警遮罩也不会误触发。
- **模板更新**：`gen_templates.py` 生成 `g_seat1_mask` / `g_seat2_mask`，并在白天模板中排除两个安全带图标区域（`T[6:50,210:254]`、`T[6:50,258:302]`），避免夜间模板把隐藏的安全带图标轮廓恢复成暗色剪影。
- 已重新生成 `q100_templates.inc`、编译并刷入车机仪表 v24（`update_q100_v1.bin` md5 `04577570a2314806713bb8da33d8e515`），等待实车路试确认。

## 2026-12-31 追加：原生 1280×480 全屏 SR + 仪表时钟 / 红绿灯恢复 + 夜间多页面抠图

- **全屏 SR 恢复原生 1280×480**：`SrVd`、`q100/frida/resize.js`、`q100/frida/setres.js` 和看门狗统一从 1024×384 恢复为 1280×480（与仪表 1280×480 帧缓冲 1:1，不再上采样）；看门狗启动 `q100_host` 时改用 `--quality 70`。
- **看门狗 v22（`q100/sr_boot/dsh_sr_boot.sh`）**：车辆状态闸门不再单凭 `VEHICLE_STATE_READY=0` 判停（上电未 READY 时会被误判），改为按 `KEY_POWER_STATE=0/1`、充电口连接/打开、充电功率 >0 判停；窗口漂移与 setres 校验同步改为 1280×480。
- **仪表补丁 v23（`q100/instrument/src/vid10010_q100.c` + `q100/instrument/templates/`）**：夜间按页面分类抠图——功率页用白天模板恢复静态暗色 UI，胎压页用原厂车模掩码，电机页仅做亮度抠图；电池底板改用模板轮廓替代整块矩形；白天/黑夜均清除安全带提示图标区域（`x 208..304, y 6..50`）。
- **autoivi_guard 仪表时钟（`q100/frida/autoivi_guard.js`）**：左上角新增 34px 时间显示，采用独立透明悬浮窗（`x=26, y=10`，窗口标题 `dsh_clock_overlay`），不加入 AutoActivity 视图树，避免 SurfaceView 挖孔导致 SR 左侧缺块；窗口标题必须保持独立名称，否则看门狗会误判窗口漂移重建管线。
- **SR 原生红绿灯恢复**：guard 把 `auto_iv_traffic_light`、`auto_iv_traffic_light_direction`、`auto_tv_traffic_light_timer` 三个控件整体平移到仪表右上角 `(1200, 98)`（灯体 60×110），保留原厂七段倒计时、方向箭头与红/绿/黄状态绘制逻辑；泊车模式下跳过。
- **guard 其它修正**：隐藏与 SR 重叠的原厂 SR 仪表图标、清洁摄像头提示卡整体下移 212px 居中到可见 480px 区域、布局修正保持 1280×480。
- **刷写脚本（`q100/instrument/install_q100_patch.ps1`）**：发送 0x74 前先暂停止投屏（停看门狗、`q100_host`、`SrVd`）再升级，安装完成后重新拉起看门狗，避免升级界面残留 SR 画面。
- 车机侧已实车抓帧/视图树验证：SR 帧完整 1280×480 无缺块，左上角时钟正常显示，右上角 SR 原生红绿灯恢复到 `(1200,98)`。

## 2026-12-31：下电/充电停止投屏 + 黑夜主题背景修复

- **看门狗 v21（`q100/sr_boot/dsh_sr_boot.sh`）**：新增车辆状态闸门（`q100/sr_boot/VehicleGate.java`），读取 `VEHICLE_STATE_READY` / `KEY_POWER_STATE` / 充电口连接 / 充电功率；下电或充电时停止 q100_host/autoivi/SrVd 并进入 suspended 低频轮询，不再反复连接 SR；状态恢复 running 后等 autoivi 就绪并重建管线。冷启动与休眠唤醒也先过车辆状态闸门。
- **仪表补丁 v19（`q100/instrument/src/vid10010_q100.c`）**：新增黑夜主题专用前景保留规则（NEON `m2_night_row_asm`）：保留高亮文字/图标、功率表盘深色弧线（限定弧线区域 mx<52）、灰阶中调像素（mx 64..109 且 b-r<=14，覆盖胎压车图/灰字）、完整不透明电池底板；仅清掉蓝紫色 page bg。白天主题规则不变。
- 实车刷写仪表 v19 补丁（0x71/0x73/0x74）并把 v21 看门狗 + `vehicle_gate.dex` 部署到车机；模拟下电状态验证网关会停掉整条投屏链路，恢复 running 后自动重建管线。

## 2026-12-30：按车型整理仓库（本次）

- **文档 / 目录重组**，不修改固件或源码逻辑：
  - 云朵相关实现归入 `q100/`：`instrument/`、`host/`、`srvd/`、`frida/`、`sr_boot/`
  - 原根 README 的云朵详细指南移到 `q100/README.md`
  - 根 `README.md` 改为总览：车型状态表、入口、目录结构、固件清单
  - 新增 `docs/STATUS.md`（实车验证状态）、`docs/ARCHITECTURE.md`、`docs/SAFETY.md`、本文件
  - 更新 `.gitignore` 为新路径
- **明确验证状态**：
  - ✅ **宝骏云朵 EQ100：已实车测试**
  - ⚠️ **宝骏云海 v1.09：没有实车测试**；无刷写脚本、无实车结论，只有静态移植与编译校验
- 云海固件全部保留在 `yunhai/firmware/`，未重新生成或改写哈希。
- 新增两张**云朵 EQ100 实车效果图**（`screenshots/q100-sr-dark.png` / `q100-sr-light.png`），在根 README、`q100/README.md` 与 `docs/STATUS.md` 中引用；云海没有实车效果图。

## 云海 v1.09 实验性移植（commit `fca520c`，2026-12-30）

- 新增 `yunhai/`：云海 v1.09 原厂 `update.bin`、`mcuapp.bin`、原厂升级包
- 新增静态移植的 `vid10010_yunhai.c`、构建脚本与云海补丁 `update.bin` / 内层 `patch_yunhai_v1.09.zip`
- 完成静态地址重定位、编译、MD5/CRC/UPDF 长度与 hook/代码洞校验
- **没有云海实车测试**；UI 参数沿用云朵 v18；没有云海刷写脚本
- 说明见 [yunhai/README.md](../yunhai/README.md)

## 云朵功能版本基线

- 仪表补丁：**v24**（原生 1280×480 全屏 SR 背景 + 白天/黑夜分主题抠图，夜间功率/胎压/电机页面分类模板，电池底板模板轮廓，安全带图标按原厂轮廓与纯红检测清除）
- `q100_host`：**v20**（srvd 停帧 `[STALL]` 日志；看门狗启动参数 `--fps 30 --quality 70`）
- `dsh_sr_boot.sh`：**v22**（冷启动闸门 + 休眠唤醒闸门 + 下电/充电停止投屏闸门（不单凭 READY=0 判停）+ 原生 1280×480 全屏 SR + 帧停滞自愈提速 + 现场抓取）
- `autoivi_guard.js`：原生 1280×480 布局修正、隐藏原厂 SR 仪表图标、左上角 34px 独立悬浮窗时钟、清洁摄像头提示居中、SR 原生红绿灯恢复到右上角 `(1200,98)`
- 刷写/只读检查/部署见 [q100/README.md](../q100/README.md)

## 更早提交（git log 摘要）

- `502070c` Fix sleep/wake gating and note legacy boot autostart disable
- `388e8a4` Add stock instrument firmware and direct flashing guide
- `2126a21` Add read-only instrument compatibility probe
- `cac6262` Initial commit: Baojun Yunduo EQ100 instrument SR cast bridge
- `fca520c` Add Baojun Yunhai v1.09 firmware and experimental SR patch port

## 2026-12-30 追加：构建工具文档与依赖清单

- 新增 [BUILD-TOOLS.md](BUILD-TOOLS.md)：各组件工具矩阵、安装、本机实测记录、工具二进制不入仓的原因
- 新增 `requirements.txt`（`ziglang==0.17.1`、`pyelftools==0.33`）与 `android-sdk-packages.txt`（android-36 / build-tools 35.0.0 / platform-tools）
- 根 README、q100/README、yunhai/README 增加构建工具入口；未改固件/源码逻辑
- 本机验证：Q100/云海补丁与 zip 构建成功；`q100_host`（Zig）成功；`SrVd` javac+d8（android-36）成功

> 具体 commit 时间与 diff 以 GitHub 仓库的 git 历史为准。

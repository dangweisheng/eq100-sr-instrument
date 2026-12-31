# 版本对应与变更记录

## 当前版本 / 验证状态

| 车型 | 仪表补丁 | 车机侧 | 实车测试 |
|---|---|---|---|
| 宝骏云朵 EQ100 | v19 | q100_host v20、dsh_sr_boot.sh v21 | ✅ 已实车测试 |
| 宝骏云海 v1.09 | 实验性移植（未实车测试） | 未实车验证 | ⚠️ 未实车测试 |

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

- 仪表补丁：**v19**（全屏 SR 背景 + 白天/黑夜分主题抠图，黑夜恢复功率弧线、灰阶胎压图形与完整电池底板）
- `q100_host`：**v20**（srvd 停帧 `[STALL]` 日志）
- `dsh_sr_boot.sh`：**v21**（冷启动闸门 + 休眠唤醒闸门 + 下电/充电停止投屏闸门 + 帧停滞自愈提速 + 现场抓取）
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

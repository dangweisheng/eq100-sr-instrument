# 版本对应与变更记录

## 当前版本 / 验证状态

| 车型 | 仪表补丁 | 车机侧 | 实车测试 |
|---|---|---|---|
| 宝骏云朵 EQ100 | v18 | q100_host v20、dsh_sr_boot.sh v20 | ✅ 已实车测试 |
| 宝骏云海 v1.09 | 实验性移植（未实车测试） | 未实车验证 | ⚠️ 未实车测试 |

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

- 仪表补丁：**v18**（全屏 SR 背景 + 原厂 UI luma-key + 夜间电池电量框修复）
- `q100_host`：**v20**（srvd 停帧 `[STALL]` 日志）
- `dsh_sr_boot.sh`：**v20**（冷启动闸门 + 休眠唤醒闸门 + 帧停滞自愈提速 + 现场抓取）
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

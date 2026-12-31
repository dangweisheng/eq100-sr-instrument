# 宝骏云朵 EQ100 / 云海 v1.09 仪表 SR 投屏改造

把车机 `com.dji.autoivi`（辅助行车 SR 画面）输出投到仪表最底层作为行车背景，原厂 UI（车速、电量、挡位、弹窗、图标等）保留在上层。

> 个人技术研究与学习交流，非官方方案，与主机厂/供应商无关。涉及仪表固件刷写，**风险自负**。

## 实车验证状态（先看这里）

| 车型 | 仪表固件 | 实车测试 | 当前状态 |
|---|---|---|---|
| **宝骏云朵 EQ100** | `Q10000600HA0140006` | ✅ **已实车测试** | 当前 v24 仪表补丁 + v22 看门狗方案（原生 1280×480 全屏 SR + 仪表时钟 / 红绿灯；v24 已刷入，待路试确认）可按 [云朵指南](q100/README.md) 走只读检查 → 刷写 → 车机侧部署 |
| **宝骏云海 v1.09** | `SW:V1.09` / 头 `HV10410S0` | ⚠️ **未实车测试** | 仅完成静态地址移植、编译和固件校验；**没有云海刷写脚本，也没有实车结论** |

> **云朵已实车测试。云海没有实车测试。**
> 云海目前只是实验性移植；请勿把云朵的刷写步骤直接套用到云海。详细见 [docs/STATUS.md](docs/STATUS.md)。

## 实车效果（宝骏云朵 EQ100）

以下为**宝骏云朵 EQ100 实车**的 SR 投屏效果（SR 全屏背景 + 原厂 UI；暗色 / 亮色主题）。**云海 v1.09 没有实车测试，暂无云海实车效果图。**

| 暗色主题 | 亮色主题 |
|---|---|
| ![云朵 EQ100 SR 实车效果 · 暗色主题](screenshots/q100-sr-dark.png) | ![云朵 EQ100 SR 实车效果 · 亮色主题](screenshots/q100-sr-light.png) |

## 按车型进入

- **宝骏云朵 EQ100（已实车测试）** → [q100/README.md](q100/README.md)：只读检查、刷写流程、构建、车机侧部署
- **宝骏云海 v1.09（未实车测试）** → [yunhai/README.md](yunhai/README.md)：固件清单、静态移植要点、限制
- **架构 / 看门狗 / 泊车交接** → [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)
- **安全、版权与不包含内容** → [docs/SAFETY.md](docs/SAFETY.md)
- **版本对应与整理记录** → [docs/CHANGELOG.md](docs/CHANGELOG.md)
- **构建工具 / 版本 / 安装** → [docs/BUILD-TOOLS.md](docs/BUILD-TOOLS.md)

## 仓库结构

```text
README.md
requirements.txt        Python 依赖：ziglang==0.17.1、pyelftools==0.33
android-sdk-packages.txt SDK 组件：platforms;android-36 / build-tools;35.0.0 / platform-tools
docs/
  STATUS.md            实车验证状态（必读）
  ARCHITECTURE.md      架构、看门狗、泊车交接
  SAFETY.md            风险、版权、范围
  CHANGELOG.md         版本对应与项目整理记录
  BUILD-TOOLS.md       构建工具、版本、安装、版权说明
screenshots/
  q100-sr-dark.png     云朵 EQ100 实车效果（暗色主题）
  q100-sr-light.png    云朵 EQ100 实车效果（亮色主题）
q100/                  宝骏云朵 EQ100（已实车测试）
  README.md            云朵刷写 / 构建 / 部署指南
  instrument/          v24 仪表补丁、原厂 update.bin、刷写 / 只读检查脚本
  host/                q100_host（车机侧取帧 / 合成 / 编码 / XG10）
  srvd/                SrVd（虚拟屏帧源，原生 1280×480）
  frida/               resize / setres / guard 脚本（含时钟悬浮窗与红绿灯恢复）
  sr_boot/             dsh_sr_boot.sh v22 看门狗 + VehicleGate + init rc
yunhai/                宝骏云海 v1.09（未实车测试）
  README.md            固件清单、静态移植要点、限制
  build_yunhai_patch.py
  make_install_zip.py
  src/                 vid10010_yunhai.c / yunhai.ld
  firmware/            原厂固件、补丁固件、升级包 / 内层补丁包
```

`q100/` 里的 `host/srvd/frida/sr_boot` 是车机侧实现，目前只在云朵 EQ100 上实车验证；**云海是否可直接复用这些车机侧脚本，尚无实车结论**。

## 构建工具

不需要 Android Studio / Gradle / NDK。工具按组件分：

| 组件 | 工具 |
|---|---|
| 云朵/云海仪表补丁 | **Python 3** + `pip install -r requirements.txt`（`ziglang==0.17.1`、`pyelftools==0.33`） |
| `q100_host`（aarch64） | **Zig**（`zig cc`） |
| `SrVd` → `srvd.dex` | **JDK 17** + Android SDK 的 `android.jar` + `d8.jar` |
| Frida 脚本 | **Node.js + npm** + `frida-compile`（`q100/frida/package.json`） |
| 刷写 / 只读检查 | **PowerShell 7** + **adb** + Python 3 |

完整清单、实测版本组合、安装命令和“为什么工具二进制不进仓库”见 **[docs/BUILD-TOOLS.md](docs/BUILD-TOOLS.md)**；SDK 组件见 **[android-sdk-packages.txt](android-sdk-packages.txt)**。

## 已包含的固件

| 车型 | 路径 | 内容 |
|---|---|---|
| 云朵 EQ100 | `q100/instrument/update.bin` | 原厂 UPDF 固件 18,344,320 B（Q10000600HA0140006） |
| 云海 v1.09 | `yunhai/firmware/update_v1.09_original.bin` | 云海 v1.09 原厂 `update.bin`（20,228,032 B） |
| 云海 v1.09 | `yunhai/firmware/mcuapp_v1.09_original.bin` | 云海 v1.09 原厂 `mcuapp.bin`（210,128 B） |
| 云海 v1.09 | `yunhai/firmware/yunhai_v1.09_original_upgrade.zip` | 云海 v1.09 原厂完整升级包（11,070,757 B） |
| 云海 v1.09 | `yunhai/firmware/update_v1.09_sr_patch.bin` | 编译后的云海 SR 补丁 `update.bin`（**未实车测试**） |
| 云海 v1.09 | `yunhai/firmware/patch_yunhai_v1.09.zip` | 补丁内层包（`mcuapp.bin` 原厂 + 补丁 `update.bin`，**未实车测试**） |

云朵/云海的 MD5、CRC、UPDF 长度及固定检查值见各自 README；云海所有固件只做静态编译/校验，**不是已验证可刷版本**。

## 快速开始（仅云朵 EQ100，已实车测试）

1. 先读 [docs/SAFETY.md](docs/SAFETY.md) 与 [q100/README.md](q100/README.md)。
2. 只读检查通过（退出码 0）后才允许继续；**任何 FAIL 都不要刷**。
3. 按 [q100/README.md](q100/README.md) 刷写仪表并部署车机侧脚本。
4. 云海 v1.09 目前**没有刷写流程**；请只把它当作固件与移植资料查看，详见 [yunhai/README.md](yunhai/README.md)。

## 重要说明

- 仓库包含原厂固件用于同版本车型生成补丁和恢复参考；原厂固件版权归原厂/供应商所有，仅供个人研究、备份与恢复，请勿商用或二次分发；如权利人要求会立即移除。
- 仓库**不包含** `SGMWAuto.apk`、Frida 二进制、eMMC 备份、车辆/日志数据、编译产物。
- 只读检查/构建脚本会校验原厂固件的大小、MD5、CRC、UPDF 长度及 hook 原始指令等；**云海部分只有离线静态校验，没有实车确认**。
- **云朵已实车测试，云海没有实车测试**——这是本仓库当前最重要的状态边界。

# 宝骏云朵 EQ100 仪表 SR 投屏（已实车测试）

> ✅ **宝骏云朵 EQ100 已实车测试。** 本指南只适用于云朵 EQ100 当前固件基线。  
> ⚠️ **宝骏云海 v1.09 未实车测试**，不要套用本页流程；见 [yunhai/README.md](../yunhai/README.md) 与 [docs/STATUS.md](../docs/STATUS.md)。  
> 刷写前请先读 [docs/SAFETY.md](../docs/SAFETY.md)。

把车机 `com.dji.autoivi`（辅助行车 SR 画面）输出投到 **宝骏云朵 EQ100 全液晶仪表** 的最底层作为行车背景；原厂 UI 保留在上层。架构与看门狗见 [docs/ARCHITECTURE.md](../docs/ARCHITECTURE.md)。

## 实车效果（云朵 EQ100）

![云朵 EQ100 SR 实车效果 · 暗色主题](../screenshots/q100-sr-dark.png)

![云朵 EQ100 SR 实车效果 · 亮色主题](../screenshots/q100-sr-light.png)

> 以下命令默认**在仓库根目录**执行；`<车机IP>:5557` 换成你车机的 adb 地址，`<adb>` 换成 adb 路径。

## 已验证环境

- 仪表：宝骏云朵 EQ100 仪表，原厂 APP `Q10000600HA0140006`（UPDF `update.bin` 18,344,320 字节，MD5 `1a6202c18426bebf611ea40c386630f5`，CRC32/MPEG-2 `0xA088A2A2`）
- 车机：Android 9（API 28），已 root，`/system` 可写；辅助行车 App `com.dji.autoivi` 3.6.4.12121424（`SGMWAuto.apk`，**不随仓库分发**）
- 仪表与车机走 USB NCM 内网（仪表侧 `192.168.2.99/100`），仪表 `10003` 为升级通道、`10010` 为 MJPEG 投屏通道

## 刷写前必读

- **只适用于**：宝骏云朵 EQ100，仪表软件版本 `Q10000600HA0140006`，车机 Android 9 已 root，辅助行车 `com.dji.autoivi` 3.6.4.12121424。同车型但版本不同（尤其是仪表软件版本不同）**绝对不要刷**。
- **刷写前必须先跑只读检查**：`q100/instrument/probe_instrument.py` 全部 PASS（退出码 0）才允许继续；任意一项 FAIL 立即停止。
- 风险提示与版权说明见 [docs/SAFETY.md](../docs/SAFETY.md)。强烈建议先保留自己的 eMMC 备份 / 确认可恢复手段后再操作。
- 不要跳步骤、不要自行拼假 `mcuapp.bin` 或拿未经验证的包试探 `0x74`。

## 云朵 EQ100 直接刷写流程（先通过只读检查）

1. **只读检查（必须，退出码 0 才继续）**
   ```sh
   cd q100/instrument
   python probe_instrument.py --serial <车机IP>:5557 --adb adb --update-bin update.bin
   ```
2. **用仓库自带原厂固件生成补丁安装包**（无需自备 `update.bin`）
   ```sh
   cd q100/instrument
   python build_q100_patch.py
   python make_install_zip.py
   ```
   产物：`q100/instrument/build/update_q100_v1.bin`（打好补丁的仪表固件）、`q100/instrument/build/patch_q100_v2.zip`、`q100/instrument/build/frames_patch/`（0x71/0x73/0x74 刷写帧）。
3. **上传并做条件检查（这一步还不写仪表 flash）**，回到仓库根目录：
   ```powershell
   pwsh ./q100/instrument/install_q100_patch.ps1 -Serial <车机IP>:5557
   ```
   必须每一步 ack 都通过，最后出现 `[OK] upload + condition check done; ready for 0x74` 再继续。
4. **正式刷仪表（0x71 → 0x73 → 0x74）**
   ```powershell
   pwsh ./q100/instrument/install_q100_patch.ps1 -Serial <车机IP>:5557 -Go74
   ```
   0x74 发送后仪表约 45–65 秒处理并自动重启；脚本会在 0x74 前暂停止投屏（停看门狗、`q100_host`、`SrVd`）避免升级界面残留 SR，完成后自动拉起看门狗，等 120 秒后自动发 0x70 做存活检查，最后打印 `DONE`。
5. **部署车机侧**：按下面「构建」2)–4) 和「部署（车机 adb root）」两节编译并推送 `q100_host`、`srvd.dex`、frida 脚本、看门狗脚本。
6. **验证**：仪表重启后先确认原厂界面正常；点「辅助行车」SR 应投到仪表全屏，点「辅助泊车」应回到车机显示。真冷启动第一次投屏要等约 2 分钟（看门狗 v19 冷启动闸门）；熄火后车机通常只是休眠（`boot_id` 不变），v20 的 wake gate 会在休眠唤醒后清掉旧管线并重建。

## 构建

> 完整工具/版本/安装/版权说明见 [docs/BUILD-TOOLS.md](../docs/BUILD-TOOLS.md)，Python 依赖见 `requirements.txt`，SDK 组件清单见 `android-sdk-packages.txt`。

### 1) 仪表补丁

依赖：Python 3、`pip install ziglang pyelftools`。原厂 `update.bin` 已随仓库放在 `q100/instrument/update.bin`，可直接构建；也可用环境变量 `Q100_ORIG_UPDATE` 指向你自己备份的原厂固件。

```sh
cd q100/instrument
python build_q100_patch.py     # 编译 src/vid10010_q100.c → build/update_q100_v1.bin
python make_install_zip.py     # 打包 build/patch_q100_v2.zip + build/frames_patch/
```

脚本会校验原厂固件的 MD5 / CRC / 两个 hook 原始指令 / 0xFF cave 区，全部通过才会输出。夜间抠图使用的静态模板由 `q100/instrument/templates/gen_templates.py` 生成 `q100/instrument/src/q100_templates.inc`（已随仓库提交，普通构建无需重新生成）。

### 2) q100_host（车机侧，aarch64）

依赖：[zig](https://ziglang.org/download/)（或 `pip install ziglang`）。

```sh
cd q100/host
./build_host.sh                # 或 pwsh build_host.ps1
# 等价命令：zig cc --target=aarch64-linux-musl -O2 -static -s -I . q100_host.c -o q100_host -lm
```

### 3) SrVd（车机侧，dex）

依赖：JDK 17 + Android SDK（`platforms/android-28/android.jar` 与 `build-tools/*/lib/d8.jar`）。

```sh
cd q100/srvd
javac -cp <sdk>/platforms/android-28/android.jar -d classes SrVd.java
java -cp <sdk>/build-tools/<ver>/lib/d8.jar com.android.tools.r8.D8 \
     --lib <sdk>/platforms/android-28/android.jar --output out classes/*.class
# 产物：out/classes.dex → 重命名为 srvd.dex 推到车机 /data/local/tmp/srvd.dex
```

### 4) frida 脚本

依赖 Node.js。`frida-compile` 会把依赖（`frida-java-bridge` / `frida-il2cpp-bridge`）一起打包成单个可在设备上跑的 bundle。

```sh
cd q100/frida
npm install
npx frida-compile resize.js          -o resize.compiled.js
npx frida-compile setres.js          -o setres.compiled.js
npx frida-compile autoivi_guard.js   -o autoivi_guard.compiled.js
npx frida-compile mms_guard.js       -o mms_guard.compiled.js
```

`dsh_sr_boot.sh` 里通过 `/data/local/tmp/frida-lingfans` 执行上述脚本（Frida CLI/agent 二进制不随仓库分发，按你的设备自行准备）。

### 5) 看门狗

`q100/sr_boot/dsh_sr_boot.sh` 是纯 POSIX sh，可直接 `sh -n` 校验语法。

## 刷前只读检查（同车型其他人先跑这个）

`q100/instrument/probe_instrument.py` 用来判断另一台同车型车是否和本仓库基线完全匹配。**它只读不写**：车机上只执行 `getprop` / `dumpsys package` / `id` / `mount`；仪表上只发一帧只读的 `0x70/1` 状态查询（`192.168.2.100:10003`），绝不发送 `0x71/0x73/0x74`，也不会碰 `/system` 或仪表 flash。

```sh
cd q100/instrument
# 在线检查（车机 adb 在线 + 仪表 NCM 链路通）同时校验本地原厂 update.bin：
python probe_instrument.py --serial <车机IP>:5557 --adb adb --update-bin update.bin

# 离线：只解析之前保存的 0x70 响应（原始二进制或 base64 均可）
python probe_instrument.py --resp-file resp_70.bin

# 离线：只校验原厂 update.bin 副本
python probe_instrument.py --update-bin update.bin
```

检查项（与基线不一致即判不兼容，退出码 1；探测失败退出码 2）：

| 检查项 | 基线值 |
|---|---|
| 车机 Android 版本 | `9` |
| adb shell root | `uid=0` |
| `com.dji.autoivi` 版本 | `3.6.4.12121424` |
| `/system` 挂载可写 | `rw`（只提示 WARN，不判失败） |
| 仪表软件版本（0x70 payload+128） | `Q10000600HA0140006` |
| 仪表编号1 / 编号2（payload+0 / +64） | `26130026` / `8450555`（不一致仅 WARN） |
| `update.bin` 大小 / MD5 | `18344320` / `1a6202c18426bebf611ea40c386630f5` |
| `update.bin` CRC32/MPEG-2 / UPDF 长度 | `0xA088A2A2` / `0x27B7AB` |
| 两个 Hook 原始指令 / 0xFF 代码洞 | `0xEB0082E0` / `0xEBFE908F` / 36864 字节全 `0xFF` |

全部通过才说明这台车可以直接按本仓库流程继续；任意一项 FAIL 都不要刷。

## 部署（车机 adb root）

| 本地产物 | 车机路径 |
|---|---|
| `q100/srvd/out/classes.dex` | `/data/local/tmp/srvd.dex` |
| `q100/frida/*.compiled.js` | `/data/local/tmp/{resize,setres,autoivi_guard,mms_guard}.compiled.js` |
| `q100/host/q100_host` | `/data/local/tmp/net_test/xg10/q100_host` |
| 自行准备的 frida CLI | `/data/local/tmp/frida-lingfans`（脚本内可改 `FRIDA=`） |
| `q100/sr_boot/dsh_sr_boot.sh` | `/system/etc/dsh_sr_boot.sh`（`chmod 755`） |
| `q100/sr_boot/VehicleGate.java` 编译产物 | `/data/local/tmp/vehicle_gate.dex` |
| `q100/sr_boot/dsh_sr_boot.rc` | `/system/etc/init/dsh_sr_boot.rc` |

`VehicleGate.java` 用 Android SDK 的 `javac` + `d8` 编译（`-source 8 -target 8 -bootclasspath <android.jar>`，`d8 --min-api 28 --lib <android.jar>`），把生成的 `classes.dex` 推到车机 `/data/local/tmp/vehicle_gate.dex`；看门狗 v22 每轮用 `app_process -Djava.class.path=/data/local/tmp/vehicle_gate.dex /system/bin VehicleGate` 读取车辆电源/充电状态。

之后 `setprop ctl.start dsh_sr_boot`（rc 会在系统 `late_start` 自动拉起；改脚本后要 `setprop ctl.stop dsh_sr_boot; setprop ctl.start dsh_sr_boot` 重新加载，因为 sh 会缓存函数）。

> 注意：如果车机上还留着以前的开机自动分屏/自动开辅助行车/导航脚本 `/system/etc/init/dsh_boot_autostart.rc`（或 `.rc.disabled`），**必须把这个 rc 文件移出 `/system/etc/init/` 目录**并 `setprop ctl.stop dsh_boot_autostart`。Android 9 的 init 连 `.rc.disabled` 也会解析，单纯改名不会禁用；残留服务在休眠唤醒后会自己点分屏并把 AutoActivity 拉回主屏，导致 SrVd 虚拟屏收不到帧、仪表没有 SR。

看门狗/架构细节见 [docs/ARCHITECTURE.md](../docs/ARCHITECTURE.md)。

## 版本对应

- 仪表补丁：v24（原生 1280×480 全屏 SR 背景 + 白天/黑夜分主题抠图；夜间按页面分类：功率页白天模板、胎压页原厂车模掩码、电机页 luma-key，电池底板模板轮廓，安全带图标按原厂轮廓+纯红检测清除；v24 已刷入实车，待路试确认）
- `q100_host`：v21（`-O2` 编译；双缓冲 ping-pong 零拷贝取消每帧 1.8MB `memcpy`；启动自设 `nice -5`；看门狗启动参数 `--fps 30 --quality 70`）
- `SrVd`：v21（4 个复用帧缓冲池，取消每帧 `new byte[2.4MB]` 分配与 GC 抖动；帧率门控仅丢弃 <12ms 的重复突发帧，避免 25ms 门控把正常 30fps 源帧误丢后变成 50-67ms 空档；每 5 秒日志输出 raw/frames 帧率与最大间隔）
- `dsh_sr_boot.sh`：v22（冷启动闸门 + 休眠唤醒闸门 + 下电/充电停止投屏闸门（不单凭 READY=0 判停）+ 原生 1280×480 全屏 SR + 帧停滞自愈提速 + 现场抓取）
- `autoivi_guard.js`：原生 1280×480 布局修正、隐藏原厂 SR 仪表图标、左上角 34px 独立悬浮窗时钟（`x=26, y=10`，窗口标题 `dsh_clock_overlay`）、清洁摄像头提示居中、SR 原生红绿灯恢复到右上角 `(1200, 98)`
- 云海 v1.09 移植（**未实车测试**）：见 [yunhai/README.md](../yunhai/README.md)

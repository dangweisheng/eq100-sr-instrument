# 宝骏云朵 EQ100 仪表 SR 投屏改造

把车机 `com.dji.autoivi`（辅助行车 SR 画面）输出投到 **宝骏云朵 EQ100 全液晶仪表** 的最底层，作为行车背景显示；仪表原厂 UI（车速、电量、挡位、弹窗文字、图标等）保留在上层。

> 仅供个人技术研究与学习交流，非官方方案，与主机厂 / 供应商无关。涉及车辆仪表固件刷写，**风险自负**。

## 宝骏云海 v1.09（实验性移植）

已额外上传宝骏云海 v1.09（UPDF 头 `HV10410S0`）原厂固件与编译通过的 SR 补丁固件，源码与校验信息见 [`yunhai/README.md`](yunhai/README.md)：

- `yunhai/firmware/update_v1.09_original.bin`：云海 v1.09 原厂 `update.bin`（20,228,032 B，MD5 `ad67fe652fb02d19abc415de5fff6871`）
- `yunhai/firmware/update_v1.09_sr_patch.bin`：移植编译的 SR 补丁固件（MD5 `02df314488c1c1a0e2e5f253c1948e1a`）
- `yunhai/firmware/patch_yunhai_v1.09.zip`：补丁内层安装包（MD5 `110d30d28ff5b51b2f2c82edb4efb9c0`）
- `yunhai/firmware/yunhai_v1.09_original_upgrade.zip`：原厂完整升级包（MD5 `cf9b43b068c34ae7a13522c03b98691b`）

> ⚠️ 云海版本仅完成静态符号/地址移植与编译校验，**尚未实车验证**；UI 抠图位置暂沿用云朵 v18 参数，刷写前请务必备份并确认可恢复。

## ⚠️ 刷写前必读

- **仓库已附带原厂仪表固件 `instrument/update.bin`**：18,344,320 字节，MD5 `1a6202c18426bebf611ea40c386630f5`，CRC32/MPEG-2 `0xA088A2A2`，是未修改的原厂 UPDF 固件，用来生成同版本补丁以及作为同版本车型的恢复素材。
- **只适用于**：宝骏云朵 EQ100，仪表软件版本 `Q10000600HA0140006`，车机 Android 9 已 root，辅助行车 `com.dji.autoivi` 版本 `3.6.4.12121424`。同车型但版本不同（尤其是仪表软件版本不同）**绝对不要刷**。
- **刷写前必须先跑只读检查**：`instrument/probe_instrument.py` 全部 PASS（退出码 0）才允许继续；任意一项 FAIL 立即停止。
- **风险提示**：刷仪表固件存在变砖、仪表黑屏、失去质保等风险，后果自负；作者不对任何直接或间接损失负责。强烈建议先保留自己的 eMMC 备份/确认可恢复手段后再操作。
- **版权提示**：原厂固件版权归原厂/供应商所有，放在这里仅供同车型车主个人研究、备份与恢复使用，请勿商用或二次分发；如权利人提出要求会立即移除。

## 架构

```
车机 (Android 9, root)                                   仪表 (AMT630HV100, FreeRTOS)
┌───────────────────────────────┐                        ┌──────────────────────────────┐
│ SrVd (app_process + dex)      │  TCP 127.0.0.1:9998    │ vid10010 补丁 (C, RX 注入)     │
│  └ 虚拟屏 1024×384             │   RGBA 原始帧           │  ├ TCP 10010 收 MJPEG          │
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

- 车机不显示辅助行车分屏：autoivi 的 `AutoActivity` 被 `SrVd` 放到 1024×384 虚拟屏渲染，`q100_host` 直接从 `SrVd` 取帧。
- 仪表侧通过两个 BL hook 把补丁代码注入原厂 `vid10010` 进程里（纯 RX 代码 + 一块 4 KB 控制块），不改 Bootloader / BAM / ROMA / AWTK；只在收到第一帧并解码成功后才点亮 LCD layer0，断流 3 秒自动回退原厂 layer1。
- 白天 / 黑夜主题、原厂弹窗、电池电量等原厂 UI 由仪表 AWTK layer1 正常绘制；补丁按亮度阈值（luma-key）把 layer1 背景变透明、只留 UI 元素叠在 SR 上。
- 点击「辅助泊车」时：guard 写 `park_req` → 看门狗停整条 SR 管线 → autoivi 回车主屏按原厂流程显示泊车界面；点回「辅助行车」自动重建 SR 管线回仪表。

## 目录结构

```
instrument/                 仪表固件补丁（AMT630HV100）
  update.bin                原厂固件（18,344,320 字节，MD5 1a6202c1…6630f5，已随仓库提供）
  build_q100_patch.py       用原厂 update.bin 编译 C 补丁并生成 update_q100_v1.bin
  make_install_zip.py       打包 patch_q100_v2.zip 及 0x71/0x73/0x74 帧
  install_q100_patch.ps1    经车机 10003 net_update 通道上传/刷写仪表
  parse_ack.py              解析仪表 ACK 帧
  probe_instrument.py       刷前只读兼容性检查（只发 0x70 查询，不写任何东西）
  src/vid10010_q100.c       补丁本体（v18：含全屏 luma-key、电池框规则修复）
  src/q100.ld               链接脚本（RX @ 0x2027C000，RW 控制块 @ 0x20284000）
host/
  q100_host.c               车机侧取帧合成 + JPEG 编码 + XG10 协议客户端（v20）
  stb_image_write.h         第三方单头文件（JPEG 写出）
  build_host.sh / .ps1      zig cc 交叉编译脚本
srvd/
  SrVd.java                 虚拟屏帧源（ImageReader → TCP "SRV1" 原始帧）
frida/
  resize.js                 autoivi AutoLayout 布局改成 1024×384 并归位到 (0,0)
  setres.js                 Unity SetResolution(1024, 384, false)
  autoivi_guard.js          拦截车机「辅助行车」分屏入口 / 泊车与行车布局切换状态机
  mms_guard.js              拦截 MultiManagerService 的辅助行车强制分屏请求
  package.json              frida-compile 依赖
sr_boot/
  dsh_sr_boot.sh            车机侧看门狗（v20：冷启动/休眠唤醒闸门、自愈、现场抓取、泊车交接）
  dsh_sr_boot.rc            init 服务定义
yunhai/                     宝骏云海 v1.09 实验性移植
  README.md                 云海版文件校验与移植说明
  build_yunhai_patch.py     校验云海原厂固件并编译补丁 update.bin
  make_install_zip.py       打包云海补丁内层 zip
  src/vid10010_yunhai.c     云海补丁源码（由云朵 v18 移植）
  src/yunhai.ld             链接脚本（RX @ 0x20290000）
  firmware/                 云海原厂固件、补丁固件与升级包
```

## 已验证环境

- 仪表：宝骏云朵 EQ100 仪表，原厂 APP `Q10000600HA0140006`（UPDF `update.bin` 大小 18,344,320 字节，MD5 `1a6202c18426bebf611ea40c386630f5`，CRC32/MPEG-2 `0xA088A2A2`）
- 车机：Android 9（API 28），已 root，`/system` 可写；辅助行车 App `com.dji.autoivi` 3.6.4.12121424（`SGMWAuto.apk`，**不随仓库分发**）
- 仪表与车机走 USB NCM 内网（仪表侧 `192.168.2.99/100`），仪表 `10003` 为升级通道、`10010` 为 MJPEG 投屏通道

## 同车型直接刷写流程（先通过只读检查）

> 下面每一步都假设「刷写前必读」已读完，并且只读检查全部通过。命令里的 `<车机IP>:5557` 换成你车机的 adb 地址。

1. **只读检查（必须，退出码 0 才继续）**
   ```sh
   cd instrument
   python probe_instrument.py --serial <车机IP>:5557 --adb adb --update-bin update.bin
   ```
2. **用仓库自带原厂固件生成补丁安装包**（无需自备 `update.bin`）
   ```sh
   python build_q100_patch.py
   python make_install_zip.py
   ```
   产物：`build/update_q100_v1.bin`（打好补丁的仪表固件）、`build/patch_q100_v2.zip`、`build/frames_patch/`（0x71/0x73/0x74 刷写帧）。
3. **上传并做条件检查（这一步还不写仪表 flash）**
   ```powershell
   pwsh ./install_q100_patch.ps1 -Serial <车机IP>:5557
   ```
   必须每一步 ack 都通过，最后出现 `[OK] upload + condition check done; ready for 0x74` 再继续。
4. **正式刷仪表（0x71 → 0x73 → 0x74）**
   ```powershell
   pwsh ./install_q100_patch.ps1 -Serial <车机IP>:5557 -Go74
   ```
   0x74 发送后仪表约 45–65 秒处理并自动重启；脚本等 120 秒后自动发 0x70 做存活检查，最后打印 `DONE`。
5. **部署车机侧**：按下面「构建」2)–4) 和「部署（车机 adb root）」两节编译并推送 `q100_host`、`srvd.dex`、frida 脚本、看门狗脚本。
6. **验证**：仪表重启后先确认原厂界面正常；点「辅助行车」SR 应投到仪表全屏，点「辅助泊车」应回到车机显示。真冷启动第一次投屏要等约 2 分钟（看门狗 v19 冷启动闸门）；熄火后车机通常只是休眠（`boot_id` 不变），v20 的 wake gate 会在休眠唤醒后清掉旧管线并重建。

## 构建

### 1) 仪表补丁

依赖：Python 3、`pip install ziglang pyelftools`。原厂 `update.bin` 已随仓库放在 `instrument/update.bin`，可直接构建；也可用环境变量 `Q100_ORIG_UPDATE` 指向你自己备份的原厂固件。

```sh
cd instrument
python build_q100_patch.py     # 编译 src/vid10010_q100.c → build/update_q100_v1.bin
python make_install_zip.py     # 打包 build/patch_q100_v2.zip + build/frames_patch/
```

脚本会校验原厂固件的 MD5 / CRC / 两个 hook 原始指令 / 0xFF cave 区，全部通过才会输出。

### 2) q100_host（车机侧，aarch64）

依赖：[zig](https://ziglang.org/download/)（或 `pip install ziglang`）。

```sh
cd host
./build_host.sh                # 或 pwsh build_host.ps1
# 等价命令：zig cc --target=aarch64-linux-musl -Os -static -s -I . q100_host.c -o q100_host -lm
```

### 3) SrVd（车机侧，dex）

依赖：JDK 17 + Android SDK（`platforms/android-28/android.jar` 与 `build-tools/*/lib/d8.jar`）。

```sh
cd srvd
javac -cp <sdk>/platforms/android-28/android.jar -d classes SrVd.java
java -cp <sdk>/build-tools/<ver>/lib/d8.jar com.android.tools.r8.D8 \
     --lib <sdk>/platforms/android-28/android.jar --output out classes/*.class
# 产物：out/classes.dex → 重命名为 srvd.dex 推到车机 /data/local/tmp/srvd.dex
```

### 4) frida 脚本

依赖 Node.js。`frida-compile` 会把依赖（`frida-java-bridge` / `frida-il2cpp-bridge`）一起打包成单个可在设备上跑的 bundle。

```sh
cd frida
npm install
npx frida-compile resize.js          -o resize.compiled.js
npx frida-compile setres.js          -o setres.compiled.js
npx frida-compile autoivi_guard.js   -o autoivi_guard.compiled.js
npx frida-compile mms_guard.js       -o mms_guard.compiled.js
```

`dsh_sr_boot.sh` 里通过 `/data/local/tmp/frida-lingfans` 执行上述脚本（frida CLI/agent 二进制不随仓库分发，按你的设备自行准备）。

### 5) 看门狗

`sr_boot/dsh_sr_boot.sh` 是纯 POSIX sh，可直接 `sh -n` 校验语法。

## 刷前只读检查（同车型其他人先跑这个）

`instrument/probe_instrument.py` 用来判断另一台同车型车是否和本仓库基线完全匹配。**它只读不写**：车机上只执行 `getprop` / `dumpsys package` / `id` / `mount`；仪表上只发一帧只读的 `0x70/1` 状态查询（`192.168.2.100:10003`），绝不发送 `0x71/0x73/0x74`，也不会碰 `/system` 或仪表 flash。

```sh
cd instrument
# 在线检查（车机 adb 在线 + 仪表 NCM 链路通）同时校验本地原厂 update.bin：
python probe_instrument.py --serial <车机IP>:5557 --adb adb --update-bin update.bin

# 离线：只解析之前保存的 0x70 响应（原始二进制或 base64 均可）
python probe_instrument.py --resp-file resp_70.bin

# 离线：只校验原厂 update.bin 副本
python probe_instrument.py --update-bin update.bin
```

检查项（与基线不一致即判不兼容，退出码 1；探测失败退出码 2）：

| 检查项 | 基线值 |
| --- | --- |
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
| --- | --- |
| `srvd/out/classes.dex` | `/data/local/tmp/srvd.dex` |
| `frida/*.compiled.js` | `/data/local/tmp/{resize,setres,autoivi_guard,mms_guard}.compiled.js` |
| `host/q100_host` | `/data/local/tmp/net_test/xg10/q100_host` |
| 自行准备的 frida CLI | `/data/local/tmp/frida-lingfans`（脚本内可改 `FRIDA=`） |
| `sr_boot/dsh_sr_boot.sh` | `/system/etc/dsh_sr_boot.sh`（`chmod 755`） |
| `sr_boot/dsh_sr_boot.rc` | `/system/etc/init/dsh_sr_boot.rc` |

之后 `setprop ctl.start dsh_sr_boot`（rc 会在系统 `late_start` 自动拉起；改脚本后要 `setprop ctl.stop dsh_sr_boot; setprop ctl.start dsh_sr_boot` 重新加载，因为 sh 会缓存函数）。

> 注意：如果车机上还留着以前的开机自动分屏/自动开辅助行车/导航脚本 `/system/etc/init/dsh_boot_autostart.rc`（或 `.rc.disabled`），**必须把这个 rc 文件移出 `/system/etc/init/` 目录**并 `setprop ctl.stop dsh_boot_autostart`。Android 9 的 init 连 `.rc.disabled` 也会解析，单纯改名不会禁用；残留服务在休眠唤醒后会自己点分屏并把 AutoActivity 拉回主屏，导致 SrVd 虚拟屏收不到帧、仪表没有 SR。

看门狗做的核心事情（详细见脚本注释）：

- **启动管线**：`SrVd --w 1024 --h 384 --dpi 160 --port 9998 --fps 40` → 等 `AutoActivity` 窗口 → frida `resize`（LayoutParams 1024×384 + 归位）→ `setres`（Unity `SetResolution(1024,384,false)`）→ `autoivi_guard` → 启动 `q100_host --srfull --sf-native --srvd 127.0.0.1:9998 --fps 30 --quality 50 --enc-thread --trace ... --seconds 3600`。
- **冷启动闸门（v19）**：用 `/proc/sys/kernel/random/boot_id` 对比 `/data/local/dsh/sr_boot_bootid` 区分真冷启动与同一次开机内的看门狗重启。冷启动时：`boot_completed` 后等 20 s → 等 `com.dji.autoivi` 启动成功（进程存在 + `AutoStateService` 已登记，连续两次确认）→ 额外再等 30 s → 补足提速后的总等待（`COLD_BOOT_TOTAL=110` s）→ 才开始起投屏链路。主循环每次起管线前也要求 autoivi 就绪。
- **休眠唤醒闸门（v20）**：熄火后车机通常只是 suspend 而不是 Android 重启（`boot_id` 不变，v19 冷启动闸门不会触发）。看门狗主循环每轮把当前时间写进 `/data/local/dsh/sr_boot_tick`；若下一轮间隔超过 25 s（说明系统挂起过），走 wake gate：清掉旧 park/relayout 标志、停掉休眠前残留的 host/SrVd、等 autoivi 就绪后 `start_pipeline` 整条重建，避免用旧虚拟屏/半截状态硬撑导致仪表不出 SR。
- **帧停滞自愈**：以 `trace.log` 修改时间做心跳，8 s × 2 次判定停帧 → 先抓现场（autoivi 线程栈 `debuggerd -b`、各日志尾部存 `/data/local/dsh/stall_diag_*.txt`，保留最近 5 份）→ 停管线 → 重建（v18 起平均约 20 s，旧版约 80 s）。
- **泊车交接**：见上文架构部分。
- **其它自愈**：autoivi pid 变化重挂 hooks；guard 掉了重挂；窗口尺寸漂移重建；host 死了重启。

## 重要说明 / 不包含的内容

- 仓库**包含原厂仪表固件 `instrument/update.bin`**（未修改的原厂 UPDF，18,344,320 字节，MD5 `1a6202c18426bebf611ea40c386630f5`），仅用于同版本车型生成补丁和恢复参考；版权归原厂/供应商所有，请勿商用或二次分发。
- 仓库**不包含**其他专有二进制：`SGMWAuto.apk`（辅助行车，从你车机里自行提取）、`frida` 二进制、eMMC 备份、车辆/日志数据、编译产物。
- `build_q100_patch.py` 会校验原厂 `update.bin` 的大小 / MD5 / CRC / 两个 hook 原始指令 / 0xFF 代码洞，全部通过才会产出补丁；只改两个 BL hook 地址和 0xFF 代码洞，其余字节不变。
- 修改仪表固件存在风险（依赖 0x71/0x73/0x74 升级链路及原厂固件自带的回退机制）；操作前请确认你手里有原始 eMMC dump 或恢复包，并理解每一步在做什么。
- 代码中出现的 `192.168.2.99/100`、`127.0.0.1:9998/10010` 是仪表-车机 NCM 链路与本机回环的固定地址，不涉及个人网络信息。

## 版本对应

- 仪表补丁：v18（全屏 SR 背景 + 原厂 UI luma-key + 夜间电池电量框修复）
- `q100_host`：v20（srvd 停帧 `[STALL]` 日志）
- `dsh_sr_boot.sh`：v20（冷启动闸门 + 休眠唤醒闸门 + 帧停滞自愈提速 + 现场抓取）

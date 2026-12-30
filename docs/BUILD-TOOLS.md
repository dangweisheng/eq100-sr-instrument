# 构建工具与版本

适用于 `eq100-sr-instrument`：仪表补丁、车机侧 host/SrVd、Frida 脚本和刷写脚本。  
**云朵 EQ100 已实车测试；云海 v1.09 只有静态移植，未实车测试**（见 [STATUS.md](STATUS.md)）。

不需要 Android Studio / Gradle / NDK；各组件用独立命令编译。

## 工具矩阵

| 产出 | 目录 | 需要工具 | 本机 2026-12-30 实测 |
|---|---|---|---|
| 云朵仪表补丁 `update_q100_v1.bin` | `q100/instrument/` | Python 3、`ziglang`、`pyelftools` | ✅ 成功（MD5 `8a085e7e29a5a8091afa91b50aafba48`） |
| 云海 SR 补丁 `update_v1.09_sr_patch.bin` | `yunhai/` | 同上 | ✅ 成功（MD5 `02df314488c1c1a0e2e5f253c1948e1a`，与仓库内一致；**未实车测试**） |
| 补丁 zip / 刷写帧 | `q100/instrument/`、`yunhai/` | Python 3（标准库） | ✅ Q100 `make_install_zip.py`、云海 `make_install_zip.py` 成功 |
| 车机侧 `q100_host`（aarch64 静态） | `q100/host/` | **Zig**（`zig cc --target=aarch64-linux-musl`） | ✅ 用 ziglang 0.17.1 成功（把 `ziglang` 的 `zig.exe` 目录加入 PATH 后） |
| `SrVd` → `srvd.dex` | `q100/srvd/` | **JDK 17** + Android `android.jar` + build-tools 的 `d8.jar` | ✅ javac + d8 用 android-36 成功（`classes.dex` 10,668 B） |
| Frida 脚本 bundle | `q100/frida/` | **Node.js + npm**、`frida-compile` 等（见 `package.json`） | ⚠️ 本机未装 Node，未在此次验证 |
| 刷写 / 只读检查 | `q100/instrument/` | **PowerShell 7 (`pwsh`)** + `adb` + Python 3 | ⚠️ 本机 PATH 无 `pwsh`，未在此次验证；刷写需车机在线 |
| 看门狗 | `q100/sr_boot/` | POSIX `sh`（无需编译） | 已有脚本 |

## 最短安装步骤

1. **Python 3**（本项目用 3.12.14 实测）+ Python 依赖：
   ```sh
   python -m pip install -r requirements.txt
   ```
   `requirements.txt` 固定：`ziglang==0.17.1`、`pyelftools==0.33`。
2. **JDK 17**（本项目用 Temurin 17.0.21+9 实测）：用于 `SrVd` 的 `javac`，也可执行 d8。
3. **Android SDK**：从 [Android 开发者命令行工具](https://developer.android.com/studio#command-line-tools-only)安装后：
   ```sh
   sdkmanager --licenses
   sdkmanager --package_file=android-sdk-packages.txt
   ```
   `android-sdk-packages.txt` 列出 `platforms;android-36`、`build-tools;35.0.0`、`platform-tools`。
   - `q100/README.md` 里 SrVd 示例写的是 android-28；本项目 2026-12-30 用 **android-36** 的 `android.jar` 也实测编过。用 28 或更高的平台库均可；不要再低。
4. **Zig**：`ziglang` 已由 requirements 安装。`q100/instrument/build_q100_patch.py` 会自己找 `ziglang` 包内的 zig；`q100/host/build_host.sh` / `.ps1` 则调用 PATH 里的 `zig`：
   ```sh
   python -m ziglang version     # 0.17.1
   # 若 build_host 找不到 zig：把 ziglang 包内 zig.exe 所在目录加入 PATH
   python -c "import ziglang, pathlib; print(pathlib.Path(ziglang.__file__).parent)"
   ```
5. **Node.js + npm**（仅为了重新编译 Frida 脚本）：
   ```sh
   cd q100/frida
   npm install
   ```
6. **PowerShell 7**：用于 `q100/instrument/install_q100_patch.ps1`（文件头 `#requires -Version 7`）和 `q100/host/build_host.ps1`。
7. **adb**：Android platform-tools（用于只读检查/刷写/部署）；需要车机 adb 在线并可 root。

## 构建命令

以仓库根目录为当前目录（细节见 [q100/README.md](../q100/README.md) 和 [yunhai/README.md](../yunhai/README.md)）：

```sh
# 云朵仪表补丁 + 安装包/刷写帧
cd q100/instrument
python build_q100_patch.py
python make_install_zip.py

# 云海补丁（未实车测试）
cd ../../yunhai
python build_yunhai_patch.py
python make_install_zip.py
```

```sh
# q100_host（需要 PATH 中有 zig）
cd q100/host
./build_host.sh          # 或 pwsh ./build_host.ps1
```

```sh
# SrVd -> srvd.dex
cd q100/srvd
javac -cp <sdk>/platforms/android-36/android.jar -d classes SrVd.java
java -cp <sdk>/build-tools/35.0.0/lib/d8.jar com.android.tools.r8.D8 \
     --lib <sdk>/platforms/android-36/android.jar --output out classes/*.class
```

```sh
# Frida scripts（Node.js）
cd q100/frida
npm install
npx frida-compile resize.js -o resize.compiled.js
npx frida-compile setres.js -o setres.compiled.js
npx frida-compile autoivi_guard.js -o autoivi_guard.compiled.js
npx frida-compile mms_guard.js -o mms_guard.compiled.js
```

Frida 包版本（`q100/frida/package.json`）：`frida-compile ^19.1.0`、`frida-java-bridge ^7.0.13`、`frida-il2cpp-bridge ^0.14.0`。

`q100/instrument/install_q100_patch.ps1` 用法：

```powershell
pwsh ./q100/instrument/install_q100_patch.ps1 -Serial <车机IP>:5557
pwsh ./q100/instrument/install_q100_patch.ps1 -Serial <车机IP>:5557 -Go74
```

> 刷写前必须按 [SAFETY.md](SAFETY.md) 与 [q100/README.md](../q100/README.md) 做只读检查。云海没有刷写脚本、没有实车测试。

## 本机当前状态（2026-12-30）

- 已具备：Python 3.12.14、`ziglang` 0.17.1、`pyelftools` 0.33、OpenJDK 17.0.21+9、Android build-tools 35.0.0、android-36 平台、adb。
- PATH 里未配置：`zig`、`java`/`javac`、`pwsh`、`node`/`npm`、`adb`（可用绝对路径或设环境变量）。
- 未安装/未验证：Node.js/npm（Frida bundle）、PowerShell 7（刷写脚本）、Android-28 平台（但用 36 编过了 SrVd）。
- 实测通过的构建：Q100/云海补丁、Q100/云海 `make_install_zip.py`、`q100_host`（zig）、`SrVd`（javac+d8，android-36）。

## 为什么不把工具二进制提交到仓库

这些工具都是第三方发行包，**不是“没版权就可以随便放进 Git”**：

- **Android SDK / build-tools / android.jar**：受 Android SDK 许可协议约束，`sdkmanager` 需要接受许可；跨平台/版本适配复杂
- **JDK**：OpenJDK 有 GPLv2 + Classpath Exception 等许可；Windows/Linux/macOS 各有大体积发行包
- **Zig / Python / Node.js / PowerShell**：各自有开源许可（MIT/PSF/GPL 等）和各自的许可证/署名义务；体积也大
- 直接提交进 git 会导致：仓库膨胀、旧工具安全更新困难、平台不匹配、要逐项维护许可证文本

因此本仓库**不提交这些工具二进制**，只提交：自己写的构建脚本、`requirements.txt`、`android-sdk-packages.txt`、`q100/frida/package.json` 和工具说明。  
如果确实需要“离线自带工具”，更合适的是放 **GitHub Releases/独立归档**并附上各工具的许可证，或由 CI 从官方源下载后构建；不要放进 git 历史。

## 官方来源

- Python: <https://www.python.org/downloads/>
- JDK: <https://adoptium.net/>
- Android 命令行工具: <https://developer.android.com/studio#command-line-tools-only>
- Zig: <https://ziglang.org/download/>（或 `pip install ziglang`）
- Node.js: <https://nodejs.org/en/download>
- PowerShell: <https://github.com/PowerShell/PowerShell/releases>
- Frida: <https://frida.re/docs/installation/>

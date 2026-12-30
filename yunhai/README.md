# 宝骏云海 v1.09 仪表 SR 补丁（实验性移植 · 未实车测试）

这是把云朵 EQ100 的 `vid10010` SR 投屏补丁移植到 **宝骏云海 v1.09 仪表固件**（UPDF 头标识 `HV10410S0`）的产物与源码。

## ⚠️ 实车测试状态：没有

- **云海 v1.09：未实车测试 / 没有实车测试。**
- 符号地址和 vbuf 槽表地址是在云海 v1.09 原厂固件上静态定位并编译通过的；**没有在云海车上刷写或验证过任何效果**。
- UI 抠图/弹窗/电池规则暂时沿用云朵 v18 的位置参数（两车固件同为 1280×480、图片资源大量重合）。
- **目前没有云海刷写脚本**；`patch_yunhai_v1.09.zip` 只是内层包，不是完整外层升级包（见下）。
- 对照：**宝骏云朵 EQ100 已实车测试**；这里只是云海实验资料。详见 [docs/STATUS.md](../docs/STATUS.md) 与 [docs/SAFETY.md](../docs/SAFETY.md)。
- 若自行尝试云海实车测试：务必先备份 / 确认可恢复，风险自负；不要对外声称云海已验证。

## 文件

| 文件 | 说明 | 大小 | MD5 |
| --- | --- | ---: | --- |
| `firmware/update_v1.09_original.bin` | 云海 v1.09 原厂 `update.bin`（UPDF，CRC32/MPEG-2 `0x4B987670`，UPDF len `0x28BB2C`） | 20,228,032 | `ad67fe652fb02d19abc415de5fff6871` |
| `firmware/mcuapp_v1.09_original.bin` | 云海 v1.09 原厂 `mcuapp.bin` | 210,128 | `5d2486ce3af895a7448bb4d41e14ba1e` |
| `firmware/yunhai_v1.09_original_upgrade.zip` | 原厂完整升级包（`仪表盘升级/update/`，可作恢复素材） | 11,070,757 | `cf9b43b068c34ae7a13522c03b98691b` |
| `firmware/update_v1.09_sr_patch.bin` | 编译后的 SR 补丁 `update.bin`（CRC32/MPEG-2 `0x208F3066`，UPDF len `0x299000`） | 20,228,032 | `02df314488c1c1a0e2e5f253c1948e1a` |
| `firmware/patch_yunhai_v1.09.zip` | 补丁**内层包**（原厂 `mcuapp.bin` + 补丁 `update.bin`；不是完整外层升级包） | 11,091,921 | `110d30d28ff5b51b2f2c82edb4efb9c0` |

上表全部是离线文件/哈希校验；`update_v1.09_sr_patch.bin` 与 `patch_yunhai_v1.09.zip` **未实车测试**。

## 移植要点（云海 v1.09 vs 云朵 Q100）

- 两固件同属 `AMT630HV100` / UPDF v3 / FreeRTOS + AWTK，同为 1280×480 全屏 UI；云海代码体约大 0x10381 字节。
- 两个注入点重新定位：
  - Hook1：`0x2006BFD0` 原 `bl 0x2008D2E8` → `bl 0x20290000`（补丁入口）
  - Hook2：`0x200C0618` 原 `bl 0x2006334C`（`fb_push_ready`）→ `bl 0x20290378`（`hook_fb_push_ready`）
- 代码洞：`0x20290000..0x20297FFF` 32 KiB（文件 `0x2D0000`，原为 `0xFF`）；控制块 `0x20298000..0x20298FFF`；`UPDF len @0x20` 更新为 `0x299000`，重算 CRC。只改两个 BL 与代码洞，其余字节保持不变（`0x10..0x1F` 的 `HV10410S0` 头标识保留）。
- 云海 v1.09 的 vbuf 双槽表地址为 `0x2207E874`（云朵是 `0x2207DC38`），已在源码中更新。
- 其余 SDK 函数地址重新映射：LCD 块与 `fb_push_ready` / `fb_get_base` 地址不变；vBuf/D-cache +0xE88、NCM +0x10B8、ncmlog init +0x1104、lwIP/net +0x1510、MFC +0x1510。

## 重新编译

依赖：Python 3、`pip install -r requirements.txt`（`ziglang==0.17.1`、`pyelftools==0.33`）；完整工具/安装说明见 [docs/BUILD-TOOLS.md](../docs/BUILD-TOOLS.md)。以下命令在仓库根目录执行：

```sh
cd yunhai
python build_yunhai_patch.py     # 校验原厂 update.bin → 编译 → 生成 build/update_v1.09_sr_patch.bin
python make_install_zip.py       # 生成 build/patch_yunhai_v1.09.zip（使用原厂 mcuapp.bin）
```

脚本会校验原厂固件的长度 / MD5 / CRC / UPDF 长度 / 两个 hook 原始指令 / 0xFF 代码洞，并做逐字节不变性检查。

## 说明

- 源码 `src/vid10010_yunhai.c` 由 `q100/instrument/src/vid10010_q100.c`（v18）移植；构建脚本和链接脚本均在 `yunhai/src/`、`yunhai/build_yunhai_patch.py`。
- 云海固件**未提供刷写脚本**；内层包目录结构与云海原厂 `instrument.zip` 一致（`mcuapp.bin` + `update.bin`），外层 `update_config.txt` / `md5.txt` 需要按实际刷写工具重新打包并更新 MD5。
- 如果准备在云海实车上测试，建议先只读确认仪表版本为 `SW:V1.09`、硬件标 `HV10410S0`，并保留原厂 `update_v1.09_original.bin` / `mcuapp_v1.09_original.bin` 作恢复。
- 车机侧的 `host/srvd/frida/sr_boot` 目前只在云朵上实车验证；云海能否直接复用尚无实车结论。

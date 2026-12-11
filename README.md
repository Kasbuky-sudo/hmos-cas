# HarmonyOS 7 on cas 小米 10 至尊纪念版

小米 10 至尊纪念版（Mi 10 Ultra，代号 `cas`，SM8250）的内核适配源码与主机实验。仓库只包含源码、构建说明和合成测试输入，不包含可刷写镜像。

## 源码

- [`kernel/`](kernel/SOURCE_SNAPSHOT.md)：**cas 4.19.325 适配源码快照**。基于 LineageOS `lineage-24.0` 提交 `6b34d24765327d746074c8e53b5ad0d24a51acc7`，含 cas 配置、设备树和六份适配文件。不是 v215 对应源码，不声称能重建 v215。
- [`adaptation/`](adaptation/README.md)：Wi‑Fi 启动公共逻辑、USB/MTP 字符设备接口实验、Turnip/OHOS 图形集成源码、诊断工具和输入法修复说明。
- [`repro/cas/`](repro/cas/README.md)：开机输入参考、SHA-256 和 boot v2 只读核验工具。它可以检查已有文件，不是从原包一键组包的配方。

## 构建当前组件

[构建说明](docs/BUILDING.md) · [源码选取](SOURCE-SELECTION.json)

```sh
python3 -I -B tools/build_current.py --list
```

`cas-init-overlay` 生成输入法启动配置；`wlan-runtime` 编译实际 WLAN 启动器的 AArch64 静态 ELF；`mtp-host` 编译主机 MTP 测试。所需 SDK、固件和匹配输入由使用者本地提供，生成物不随仓库分发。

## 验证范围

| 功能 | 原项目记录 | 本快照 |
| --- | --- | --- |
| Wi‑Fi | cas 真机上的 Wi‑Fi 和应用联网均正常，华为应用能打开 | v175 运行逻辑提供本地构建入口；新版以合成配置完成交叉编译，未在设备运行 |
| USB/MTP | 原实现的主机测试 22/22；真机 MTP 未验证 | `mtp-host` 重编后的 mock 测试 22/22；不含 HDI |
| Turnip/OHOS | 原工作区有图形集成实验 | 集成源码和参数化交叉编译示例，未验证整机或完整集成构建 |
| 诊断工具 | 面向图形导入与资源生命周期 | 仅带合成 JSON Lines 输入，未重跑 |
| 输入法 | 原项目在 cas 真机验收 | 可生成启动覆盖配置，不带 donor 配置；未重新上机 |

华为应用中仍不可用的功能与 TEE 有关，不属于 Wi‑Fi 或应用联网故障。

本次未重新构建内核或进行真机验证。开机输入核验与本机组件构建通过，不等于从原包重建整个系统。电池 HDI、蓝牙和 QRTR 不在本批次。

来源和许可证见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)，逐文件来源与摘要见 [FILES.tsv](FILES.tsv)。

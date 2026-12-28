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

`cas-boot` 用自备内核、DTB、ramdisk 和确认过的布局组装本地 boot v2 镜像；`cas-init-overlay`、`wifi-host-overlay` 各为匹配底稿生成启动配置。`wlan-runtime`、`refresh-probe`、`qrtr-ns` 和 `mtp-host` 有实际编译入口。[主机工具](output/host_tools.py)提供被动采集与本地文件备份、恢复。所需 SDK、固件和匹配输入均由使用者本地提供，生成物不随仓库分发。

## 验证范围

| 功能 | 原项目记录 | 本快照 |
| --- | --- | --- |
| 启动 | v169 有到达桌面的记录；初始画面在交互后出现 | 合成 boot v2 可重复组装并回读，未做真机启动 |
| Wi‑Fi | cas 真机上的 Wi‑Fi 和应用联网均正常，华为应用能打开 | WLAN 启动器交叉编译、host 覆盖配方合成验证；未重新上机 |
| USB/MTP | 原实现的主机测试 22/22；真机 MTP 未验证 | `mtp-host` 重编后的 mock 测试 22/22；不含 HDI |
| Turnip/OHOS | 原工作区有图形集成实验 | 保留集成源码；刷新率探针链接为 AArch64 PIE，未执行 |
| QRTR | 在历史运行链有对应项目记录 | 通用 nameservice 静态交叉编译，不随启动链自动启动 |
| 输入法 | 原项目在 cas 真机验收 | 可生成启动覆盖配置，不带 donor 配置；未重新上机 |

华为应用中仍不可用的功能与 TEE 有关，不属于 Wi‑Fi 或应用联网故障。

本次未刷机或重建完整系统。电池 v183 缺与现用发布器对应的构建来源，蓝牙仍缺可分发的完整后端，没有带入未核清的代码或预编译件。

## 许可证

项目原创的代码与文档采用 **MIT + No Capture License（MITNC-1.1，SPDX：`LicenseRef-MITNC-1.1`）**，见 [LICENSE](LICENSE)：MIT 式使用、修改、分发权利授予所有非 Excluded Party（排除在公开作品上训练通用模型、同时对公众限制研究能力或 VIP 封闭提供前沿能力的 AI 实验室及其关联方）；被排除方停止相关行为满 30 天后权利自动恢复，商业使用、fork 和转售对未被排除者完全自由。`kernel/` 仍为 GPL-2.0 WITH Linux-syscall-note，`compat/qrtr/` 上游文件仍为 BSD-3-Clause，Mesa 派生部分保留原 MIT 与 Intel 通知；未单独声明许可的历史文件维持原状。早于本次更新的版本（commit `5fd2788` 及之前）按 MITNC-1.0 发布，已发布的副本仍适用 MITNC-1.0。

来源和许可证见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)，逐文件来源与摘要见 [FILES.tsv](FILES.tsv)。

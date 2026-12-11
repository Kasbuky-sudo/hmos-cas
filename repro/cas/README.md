# cas 开机输入核验

这里可以核验自备文件的 SHA-256 和 cas Android boot v2 的结构。如果已经有匹配的内核、DTB、ramdisk 和布局，可用 [本地 `cas-boot` 组装目标](../../docs/BUILDING.md#离线启动组装cas-boot)。目前还没有从鸿蒙整包重建并在 cas 上确认启动的配方。

## 已知参考

- **v169**：用户确认真机到达桌面，不过首次桌面画面在交互后才出现。
- **v215**：候选记录的主机组包检查为 `PASS`，没有真机桌面验收记录。它仍依赖上一代已组包 boot，不能直接从鸿蒙原包开始。
- 两个版本的候选清单记录了同一个冻结内核摘要，但 DTB 摘要不同。摘要来自已有清单，不是本次重新构建或拿镜像重算的结果。本仓的 [4.19.325 源码快照](../../kernel/SOURCE_SNAPSHOT.md) 未核实为这个冻结内核的对应源码。

[inputs.status.json](inputs.status.json) 把已记录的值和缺项分开。`null` 表示尚未锁定，不是通配值。`LMR-LGRP1-CHN 207.0.0.111(SP12)` 只是一条历史版本线索，不能用它确认 v169 或 v215 所用整包。仍缺确切的鸿蒙完整原包与 SHA-256、cas 起始固件状态及冻结内核的源码、配置和工具链对应关系。

## 在本地运行

只需 Python 3 标准库。从仓库根目录执行，路径换成你自己已有的文件：

```sh
python3 -I -B repro/cas/inspect_inputs.py sha256 /path/to/full-package.zip
python3 -I -B repro/cas/inspect_inputs.py boot-v2 /path/to/cas-boot.img
```

`sha256` 分块读取普通文件；已有可靠摘要时可加 `--expect` 比对，哈希不符退出状态为 1。`boot-v2` 仅接受 cas 参考布局：Android boot v2、4096 字节页、无 second 或 recovery DTBO 段、gzip 封装的单个 `newc` ramdisk。它检查分段边界并输出各段摘要，不解包写盘；碰到标准 FDT 魔数时额外检查声明长度。压缩 ramdisk 上限为 128 MiB，解压读取上限为 96 MiB。工具不判定原包归属、不检查刷机签名、不连接设备，也不证明文件能启动。

只用合成样本运行工具回归：

```sh
python3 -I -B repro/cas/test_inspect_inputs.py
```

下一步是按候选的构建记录找到实际输入，并从明确固件状态的 cas 上验证公开配方冷启动到桌面。首次屏幕渲染、网络和 TEE 相关功能分别记录，不互相代替。

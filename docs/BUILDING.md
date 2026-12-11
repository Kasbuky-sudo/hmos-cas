# cas 当前组件构建

本仓保留选定的 cas 运行时片段和实际组件构建入口。参考 [sheng 的发布结构](https://github.com/AnyHarmonyOSNext/anyhmos_xiaomi_sheng/tree/8095782bddbb9e9a74a4b5aaf9b9aef82c743ebb)，不复用 sheng 的设备参数或载荷。本页命令从仓库根目录执行，只使用本机提供的输入；生成物放在 `--out` 指定的目录，不包含整套系统组包或刷机操作。

```sh
python3 -I -B tools/build_current.py --list
```

## 启动配置：`cas-init-overlay`

输入是与目标匹配的**自备** `init.cfg`，而不是任何一份 ROM ZIP。配置须已有 `early-boot` 与匹配的 `inputmethod_service`；如果服务单独保存在原包中，可通过 `--ime-service` 传入该服务的 JSON 对象。需要时用 `--base-sha256` 固定输入摘要。工具保留其余服务和权限字段，只按 v214 已用配置补齐输入法目录的 `early-boot` 初始化，拒绝已有的冲突命令。

```sh
python3 -I -B tools/build_current.py cas-init-overlay --out work/current-build \
    --base-init /path/to/your/init.cfg
```

产物是 `cas-init-overlay/hmos/overrides/init.cfg`，用于既有组包链中的同名条目；同目录的 `first-stage-mounts.sh` 是可在准备好 `/dev` 后调用的普通挂载片段，不是完整 PID 1。

## WLAN 启动器：`wlan-runtime`

运行逻辑来自 cas 真机使用的 v175：等待固件目录交接、比对配置及固件清单摘要、核对设备节点、领取一次性启动标记，再按顺序执行驱动握手。它与 `adaptation/wifi/` 下不触碰真实硬件的注入式主机用例是两个不同入口。

需要 Linux Clang/LLD 和本地 HarmonyOS Native SDK。默认用 `15.0.4` 编译器资源目录；可以用 `--clang`、`--lld` 和 `--resource-version` 显式指定。复制 [`profiles/cas-wlan.example.json`](../profiles/cas-wlan.example.json) 后填写**自己的可信输入**：底包和内核摘要、配置及清单摘要、精确配置字节数和固件条目数、运行环境的路径。示例 `null` 不可用，工具也没有默认跳过校验的配置。`config_primary`、`config_alias` 和 `firmware_subdir` 是相对于 `firmware_root` 的路径；其它路径字段是绝对路径。

```sh
python3 -I -B tools/build_current.py wlan-runtime --out work/current-build \
    --sdk /path/to/ohos/native --wlan-profile /path/to/your-wlan-profile.json
```

产物 `wlan-runtime/cas_wlan_start` 是静态 AArch64 ELF。已有启动环境需提供匹配驱动、已校验的固件和配置、控制及就绪节点、一次性标记目录，以及调用所需的 `--candidate`、`--boot-id`、`--base-sha`、`--kernel-sha`；程序不获取额外权限。编译成功不等于已联网，驱动写入返回也不证明接口已就绪。本仓不带这些本地固件、配置或设备侧输入。

## MTP 主机：`mtp-host`

复用 `adaptation/mtp/` 的 C++17 核心和原主机测试，编译目标 `mtp_contract_tests`。使用 `--run-mtp-tests` 时，只用 mock 和普通文件测试，未连接 USB 设备。

```sh
python3 -I -B tools/build_current.py mtp-host --out work/current-build --run-mtp-tests
```

每个成功目标写入 `build-report.json` 和产物 SHA-256。构建不会覆盖已有目标目录。源码选取与实测范围见 [SOURCE-SELECTION.json](../SOURCE-SELECTION.json)。从鸿蒙整包冷启动到桌面仍取决于匹配的外部输入和完整运行时，参见 [开机输入参考](../repro/cas/README.md)。

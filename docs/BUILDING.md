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

## 离线启动组装：`cas-boot`

准备同一目标的本地 kernel、DTB、完整 gzip/newc ramdisk，以及匹配的 AOSP boot v2 布局。按 [`profiles/cas-boot.example.json`](../profiles/cas-boot.example.json) 填写可信加载参数和三个文件的 SHA-256；地址用 JSON 整数、系统版本和补丁级别用 AOSP 格式。示例空值不是默认参数。`mkbootimg.py` 使用可信的本地 AOSP 工具副本，不运行从原包中提取的脚本。

```sh
python3 -I -B tools/build_current.py cas-boot --out work/current-build \
    --mkbootimg /path/to/mkbootimg.py --boot-layout /path/to/layout.json \
    --boot-kernel /path/to/kernel --boot-ramdisk /path/to/ramdisk.gz --boot-dtb /path/to/device.dtb
```

如需合入启动配置，额外传 `--boot-overlay /path/to/generated/init.cfg` 和 `--boot-base-init-sha256`（原 ramdisk 内 `hmos/overrides/init.cfg` 的已确认摘要）。组装器只替换这一已存在的普通文件，保留其它条目和所有者、权限，不将归档解包写到主机。产物 `cas-boot/boot.img` 会按 v2 格式回读并核对段摘要，仅用于本地组装，不包含签名或刷写流程。

## Wi-Fi host 配方：`wifi-host-overlay`

从匹配的自备底包提取原 `hdf_devhost.cfg`、`hdf_default.hcb`、旧 `wifi_hal_service.cfg`，以及本地 `system/` 和 `vendor/` 根目录。使用选定的 v173 形状底稿，按 [`profiles/cas-wifi-hosts.example.json`](../profiles/cas-wifi-hosts.example.json) 固定这些输入及 `vendor/bin/hdf_devhost` 的摘要。

```sh
python3 -I -B tools/build_current.py wifi-host-overlay --out work/current-build \
    --base-init /path/to/base-init.cfg --wifi-lock /path/to/wifi-lock.json \
    --wifi-hosts-cfg /path/to/hdf_devhost.cfg --wifi-hcb /path/to/hdf_default.hcb \
    --wifi-legacy-hal /path/to/wifi_hal_service.cfg \
    --wifi-system-root /path/to/system --wifi-vendor-root /path/to/vendor
```

产物同样是 `hmos/overrides/init.cfg`。透传供给文件中的两个 host 定义、只搬动原有五条目录准备命令，不修改 HCB、不提前启动 host。若原 HAL 可执行文件实际存在，或 HCB 的 host 顺序不匹配，停止。匹配的驱动、firmware 和 HDF provider 仍由使用者准备。两个覆盖目标对应不同底稿，不能不经确认地叠用。

## 刷新率探针和 QRTR

```sh
python3 -I -B tools/build_current.py refresh-probe --out work/current-build \
    --sdk /path/to/ohos/native --clangxx /path/to/linux/clang++ --lld /path/to/linux/ld.lld \
    --refresh-cpp-config /path/to/platform_cpp_config.h --refresh-typed /path/to/rosen-headers \
    --refresh-cutils /path/to/c_utils-headers --refresh-donor-libs /path/to/your/donor-libs
python3 -I -B tools/build_current.py qrtr-ns --out work/current-build --sdk /path/to/ohos/native
```

刷新率目标依赖与底包 ABI 一致的 Rosen/c_utils 头、目标 SDK C++ 头、`librender_service_base.z.so`、`libutils.z.so`、`libc++.so`；动态 RenderService 客户端由目标系统提供。产出 AArch64 PIE，不带 RPATH。QRTR 由固定的 BSD 上游源码构建静态 AArch64 ELF，不包含 cas 启动门，不自动启动第二个 nameservice。两者本次只构建，没有上机执行。

## 电脑端工具与本地验证

[`output/host_tools.py`](../output/host_tools.py) 的 `capture` 被动读取普通文件、stdin 或已配置的 Linux 串口，不发送数据。`backup` 和 `restore` 复制并核对自己显式指定的主机文件，不访问分区或调用刷机工具，恢复目标目录须不存在。

```sh
python3 -I -B output/host_tools.py capture --input - --out capture.bin --seconds 5
python3 -I -B output/host_tools.py backup --file boot.img=/path/to/local/boot.img --out local-backup
python3 -I -B output/host_tools.py restore --backup local-backup --out local-restored
python3 -I -B tools/test_local_workflows.py --mkbootimg /path/to/mkbootimg.py
```

每个成功目标写入 `build-report.json` 和产物 SHA-256，不覆盖已有目标目录。实际选取与验证见 [SOURCE-SELECTION.json](../SOURCE-SELECTION.json)。从鸿蒙整包冷启动到桌面仍取决于匹配的外部输入与完整运行时，参见 [开机输入参考](../repro/cas/README.md)。

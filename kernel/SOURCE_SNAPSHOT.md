# cas 4.19.325 适配源码快照

基线：[LineageOS android_kernel_xiaomi_sm8250](https://github.com/LineageOS/android_kernel_xiaomi_sm8250)，分支 `lineage-24.0`，提交 `6b34d24765327d746074c8e53b5ad0d24a51acc7`。**不是 v215 的对应源码，也不声称能够重建 v215。** 上游 [COPYING](COPYING) 和逐文件声明保持原样。

本地覆盖范围：`arch/arm64/configs/vendor/kona-perf_defconfig`、`drivers/android/vendor_hooks.c`、`fs/erofs/inode.c`、`kernel/fork.c`、`kernel/kallsyms.c` 和新增 `include/trace/hooks/sched.h`。包括 USB CDC ACM、DMA-BUF heaps 和 USB redriver 配置、EROFS 跨页符号链接处理、HarmonyOS 接口兼容所需的任务钩子与 GPL-only 符号导出。不附外部兼容模块。

## cas 配置与设备树

- 配置以 `arch/arm64/configs/vendor/kona-perf_defconfig` 为基底，叠加 `vendor/xiaomi/sm8250-common.config` 与 `vendor/xiaomi/cas.config`。cas 片段设置 `CONFIG_MACH_XIAOMI_CAS=y`，不是独立 defconfig。
- `arch/arm64/boot/dts/vendor/qcom/cas-sm8250-overlay.dts` 引用 `cas-sm8250.dtsi`、相机、pinctrl 和音频等片段。上游 Makefile 将该覆盖层与 kona 基底设备树关联。

## 工具链与配置入口

需要 GNU Make、AArch64 Clang/LLD 及匹配的交叉工具、Bison、Flex、bc 和对应的主机开发库。完整的上游工具依赖见 [Documentation/process/changes.rst](Documentation/process/changes.rst)。工具链路径由使用者提供；不依赖本机 SDK 路径。

从仓库根目录开始，下面是配置入口示例。请使用不含空格的 checkout 路径，因为该版本的 `merge_config.sh` 会拆分参数列表：

```sh
k="$PWD/kernel"
out=$(mktemp -d)
export ARCH=arm64
export CROSS_COMPILE="${CROSS_COMPILE:-aarch64-linux-gnu-}"
(
    cd "$out"
    "$k/scripts/kconfig/merge_config.sh" -m -O "$out" \
        "$k/arch/arm64/configs/vendor/kona-perf_defconfig" \
        "$k/arch/arm64/configs/vendor/xiaomi/sm8250-common.config" \
        "$k/arch/arm64/configs/vendor/xiaomi/cas.config"
)
make -C "$k" O="$out" ARCH=arm64 CC=clang LLVM=1 olddefconfig
```

原工程使用 `Image.gz-dtb` 入口；设备树使用 `dtbs` 入口。这里未执行全量构建。见 [EXCLUDED.tsv](EXCLUDED.tsv)：快照主动省略上游固件、内嵌硬件载荷、证书及其它非源码输入；依赖这些文件的目标不保证能构建。若需要这类目标，应按相应授权和上游配置取得所需输入，而不是用本仓猜测其内容。本仓不提供镜像、签名材料或刷机配方。

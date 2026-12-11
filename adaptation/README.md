# 鸿蒙适配与主机用例

以下命令均从仓库根目录执行，产物写入独立临时目录。此次源码发布未运行这些命令，也不需要连接设备。

## Wi‑Fi：只测试通用启动顺序

依赖 Linux C11 编译器与 OpenSSL `libcrypto` 开发包。新实现沿用原 `wl_ops` 注入方式：可信清单校验、目标检查、原子占用一次尝试，再执行两个顺序操作。测试输入是标准 `abc` 摘要及合成异常，不包含真实配置或固件。没有实际设备后端；成功只表示回调按顺序返回，不表示网络就绪。

```sh
out=$(mktemp -d)
cc -std=c11 -Wall -Wextra -Werror \
    adaptation/wifi/cas_wlan_start_v175.c adaptation/wifi/cas_wlan_start_v175_host.c \
    -lcrypto -o "$out/wlan_host"
"$out/wlan_host"
```

## USB/MTP：字符设备接口实验

依赖 64 位 Linux、POSIX、C++17 标准库和线程。`CharCore` 的实际设备路径须由上层显式提供；用例通过 `Syscalls` 使用 mock，并用一个临时普通文件验证文件描述符与写入语义。不含 HDI 服务或设备配置。**真机 MTP 未验证。** 原工程对应主机用例 22/22；此版本未重跑。

```sh
out=$(mktemp -d)
mkdir "$out/scratch"
c++ -std=c++17 -pthread -Wall -Wextra -Wpedantic -I adaptation/mtp \
    adaptation/mtp/mtp_char_contract.cpp adaptation/mtp/mtp_char_contract_tests.cpp \
    -o "$out/mtp_contract_tests"
"$out/mtp_contract_tests" --scratch "$out/scratch"
```

## Turnip/OHOS：Mesa 集成源文件

`graphics/tu_ohos.cc` 和 `tu_ohos.h` 面向固定 Mesa 提交 `ea74a6339917390657db153cb9792f9ccac9f5ae` 的 `src/freedreno/vulkan/`，依赖 Mesa 生成的 `tu_entrypoints.h`、Vulkan runtime、DRM UAPI 和 DMA-BUF。平台层应从其获准的公开 SDK 填写规范化缓冲区描述，不应把私有 buffer handle 当作这里的结构强制转换。仅处理单层单采样线性布局 RGB / NV12；平台调用方负责选择与 FD 和图像兼容的内存类型，成功后持有返回的 Vulkan 内存；布局失败时应丢弃该导入图像。显式同步的 FD 所有权说明在头文件中。

用本地 OHOS SDK 的 LLVM bin、sysroot 和目标 `pkg-config` 目录替换 `ohos-turnip.example.ini` 中的三个 `@...@`。在获得相应依赖的 Mesa 源树中配置 `meson setup --cross-file`，Turnip 选择 `-Dvulkan-drivers=freedreno -Dfreedreno-kmds=kgsl -Dgallium-drivers=[] -Dplatforms=[]`。可选 Zink 需要 Mesa 树支持 OHOS 平台，在基础 cross file 后叠加 `ohos-zink.example.ini`。两个示例都不提供 SDK 库、旧平台声明、编译生成物或原平台接线补丁。源文件不是独立的可执行程序；此处没有验证完整集成构建。

## 诊断：合成事件

依赖 Python 3 标准库。`synthetic-trace.jsonl` 由示例事件编写，不是日志脱敏产物。每行一个事件：导入工具使用 `stage`、可选 `thread`、布尔 `ok` 和整数 `result`；资源工具使用 `stage`、`resource`、`generation` 与 `ok`/`refs`。`thread` 和 `resource` 只在内存中关联，不进入输出；资源地址复用必须分配新世代。输出是聚合统计，不证明实际设备状态。

```sh
out=$(mktemp -d)
trace=adaptation/diagnostics/synthetic-trace.jsonl
python3 -I -B adaptation/diagnostics/summarize_import_trace_v158.py "$trace" --output "$out/import.json"
python3 -I -B adaptation/diagnostics/summarize_resource_refs_v162.py "$trace" --output "$out/refs.json"
```

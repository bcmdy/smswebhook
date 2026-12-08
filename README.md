# smswebhook

中兴 F32 Pro / U10L / U15 等 ARM32 设备上的短信转发服务源码。

## 快速开始

**👉 要改代码或编译，请先读 [MODIFICATION_GUIDE.md](MODIFICATION_GUIDE.md)**

那份文档包含：待修复问题、精确修改位置、构建方法、GitHub Actions 配置、部署与验证步骤、实测参考数据。

## 当前状态

| 项目 | 状态 |
|---|---|
| 源码 | ✅ 完整（`src/` 14 个文件） |
| 已知缺陷 1~3 | ✅ 已修复 |
| 已知缺陷 4（响应缓冲区 1024 B） | ✅ **已修复**（`SW_RESP_BUF` = 8192，见文档 4.0 节） |
| 回归测试 | ✅ `scripts/test_response_buffer.sh`（含飞书 1301 B 响应头场景） |
| 工具链 | ✅ `toolchain.tar.gz` 已入库（4 MB 精简包，开箱即用） |
| CI | ✅ `.github/workflows/build.yml`（宿主机测试 + ARM 交叉编译 + tag 发布） |

## 目标设备

| 项目 | 值 |
|---|---|
| CPU | ARMv7 (armv7l) |
| libc | uClibc 0.9.33.2 |
| 链接 | 静态 |
| 默认端口 | 32095 |

## 构建

仓库自带精简工具链包 `toolchain.tar.gz`，克隆后即可编译，**不需要**另外下载 121 MB 的完整工具链。

```sh
# 交叉编译 ARM 版（刷入设备用）
sh build.sh arm
# → output/smswebhook

# 编译主机测试版（x86_64，本地跑测试用）
sh build.sh host
# → output/smswebhook-host

# 两者都编
sh build.sh all

# 跑回归测试
sh scripts/test_response_buffer.sh output/smswebhook-host
```

### 需要重新生成工具链包时

`toolchain.tar.gz` 是从完整 Buildroot 工具链里提取的最小集合（只含 sysroot + libgcc +
gcc driver）。需要重建时，直接从 Buildroot 源码编译——**不依赖任何第三方成品**
（设备是 soft-float ABI，而公开预编译工具链都是 hard-float，用不了）：

```sh
# 从源码编译工具链并验证（约 1 小时）
sh build.sh --from-source

# 只编工具链，不编程序
sh build.sh --from-source --pack-only
```

也可以从 CI 生成：Actions 页面手动触发 workflow，勾选 `regen_toolchain`，
下载 `toolchain-tar-gz` artifact。

`sh build.sh --help` 查看全部选项。

### 前置依赖

| 依赖 | 说明 |
|---|---|
| Linux 环境 | WSL / Docker / Linux 机器（Windows 无法直接编译） |
| `make` | 构建 |
| `gcc-arm-linux-gnueabi` | 交叉编译前端，`apt install gcc-arm-linux-gnueabi` |
| `python3` + `curl` | 仅回归测试需要 |

编译前端用 apt 的 `arm-linux-gnueabi-gcc`，目标 ABI 由 `toolchain.tar.gz` 里的 uClibc
sysroot 决定。**不要**用 SDK 自带的 gcc 4.9.3：它的 `cc1` 依赖 `libmpfr.so.4`，
新版 Ubuntu 已移除该包。

## 目录

```
src/                  C 源码
third_party/          sqlite3 + bearssl
.github/              GitHub Actions：宿主机测试 + ARM 交叉编译
scripts/              回归测试 + 工具链打包
build.sh              构建入口（工具链两种获取方式）
make.sh               底层编译脚本（arm / host）
toolchain.tar.gz      精简工具链（4 MB，已入库）
test-host.sh          主机测试
```

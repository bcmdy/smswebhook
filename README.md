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
| CI | ✅ `build.yml`（测试 + 编译 + 发布）、`toolchain.yml`（编译工具链） |
| 发布 | ✅ CI 填 `release_tag` 输入，或本地 `scripts/release.sh`（已实测，见 `v1.0.0`） |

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

### 选择工具链

仓库里有两类工具链：

| 类型 | 路径 | 说明 |
|---|---|---|
| **保底包** | `toolchain.tar.gz` | 开箱可用，**永不删除** |
| **版本化包** | `toolchains/tc-gcc*.tar.gz` | 从源码新编，最多保留 3 份 |

默认用最新的版本化包；没有时回退保底包。

```sh
sh build.sh arm                              # 默认：最新编译的包，无则保底包
sh build.sh --toolchain baseline arm         # 强制用保底包
sh build.sh --toolchain tc-gcc14.4.0 arm     # 按名字前缀选
sh build.sh --toolchain build arm            # 现场编译工具链再用它编译
sh build.sh --toolchain list                 # 看有哪些可用
```

### 编译新工具链

设备是 soft-float ABI，公开的预编译工具链都是 hard-float，用不了，
只能从 Buildroot 源码自行构建（约 1 小时）：

```sh
# 自动探测最新正式版 Buildroot，编完推送到本仓库，保留最近 3 份
sh scripts/build-toolchain.sh

# 指定具体版本
sh scripts/build-toolchain.sh --version 2026.08.2

# 只编不推
sh scripts/build-toolchain.sh --no-push

# 或用 build.sh，编完直接用它编译程序
sh build.sh --toolchain build arm
```

详见 [docs/toolchain-management.md](docs/toolchain-management.md)。

`sh build.sh --help` 查看全部选项。

## 发布 Release

两种方式，**推 tag 本身不会触发任何 workflow**：

**方式一：CI（不用本地环境）**

Actions → `构建 smswebhook` → Run workflow → 填 `release_tag`（如 `v1.0.0`）。
留空则只编译不发布；填写则编译成功后自动创建 Release。

**方式二：本地脚本（可先演练）**

```sh
sh scripts/release.sh v1.0.0          # 编译 + 打 tag + 创建 Release
sh scripts/release.sh v1.0.0 --dry-run  # 演练，不做任何写操作
sh scripts/release.sh v1.1.0-rc1 --prerelease
```

产物共三个：

| 文件 | 说明 |
|---|---|
| `smswebhook` | 可直接推设备的二进制（文件名固定，无需改名） |
| `smswebhook-<tag>.zip` | 带版本号归档，解压后得到 `smswebhook` |
| `sha256.txt` | 所有文件的 sha256 |

详见 [docs/release.md](docs/release.md)。

`sh build.sh --help` 查看全部选项。

### 前置依赖

| 依赖 | 用于 | 说明 |
|---|---|---|
| Linux 环境 | 全部 | WSL / Docker / Linux 机器（Windows 无法直接编译） |
| `make` + `gcc` + `libc6-dev` | 构建 | 编主机测试版与交叉编译前端 |
| `gcc-arm-linux-gnueabi` | ARM 编译 | `apt install gcc-arm-linux-gnueabi` |
| `python3` + `curl` | 回归测试 / 发布脚本 | 测试用；`release.sh` 用 python 生成 JSON |
| `readelf`（binutils） | 产物校验 | 系统自带即可，**不需** cross-binutils |
| bison/flex/bc 等 | 编工具链 | 仅 `build-toolchain.sh` 需要 |

编译前端用 apt 的 `arm-linux-gnueabi-gcc`，目标 ABI 由工具链包里的 uClibc
sysroot 决定。**不要**用 SDK 自带的 gcc 4.9.3：它的 `cc1` 依赖 `libmpfr.so.4`，
新版 Ubuntu 已移除该包。

预置环境可直接用容器：

```sh
docker build -t smswebhook-build:jammy .devcontainer/
docker run --rm -v "$PWD:/src" -w /src smswebhook-build:jammy sh build.sh all
```

## 目录

```
src/                  C 源码
third_party/          sqlite3 + bearssl
.github/
  workflows/
    build.yml         日常构建：host-test / arm-build / release
    toolchain.yml     编译工具链（手动触发，编完提交回仓库）
  buildroot/          Buildroot defconfig（soft-float + uClibc）
.devcontainer/        构建环境 Dockerfile
scripts/
  build-toolchain.sh  从 Buildroot 源码编译工具链（含版本探测、打包、推送）
  pack-toolchain.sh   从已有完整工具链提取精简包
  prune-toolchains.sh 清理旧版本化包
  release.sh          本地发布：编译 + 打 tag + 创建 Release
  test_response_buffer.sh  响应缓冲区回归测试
build.sh              构建入口（工具链选择）
make.sh               底层编译脚本（arm / host）
toolchain.tar.gz      保底工具链（4 MB，已入库，永不删除）
toolchains/           版本化工具链（最多 3 份）+ manifest.txt
docs/                 toolchain-management.md / release.md
test-host.sh          主机测试
```

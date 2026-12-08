# smswebhook

中兴 F32 Pro / U10L / U15 等 ARM32 设备上的短信转发服务源码。

## 快速开始

**👉 要改代码或编译，请先读 [MODIFICATION_GUIDE.md](MODIFICATION_GUIDE.md)**

那份文档包含：待修复问题、精确修改位置、构建方法、GitHub Actions 配置、部署与验证步骤、实测参考数据。

## 当前状态

| 项目 | 状态 |
|---|---|
| 源码 | ✅ 完整（`src/` 14 个文件） |
| 已知缺陷 1~3 | ✅ 本源码已修复 |
| 已知缺陷 4（响应缓冲区 1024 B） | ❌ **待修复** |
| ARM 交叉编译 | 需 Buildroot uClibc 工具链（见文档第 4 节） |
| 本地（Windows）编译 | ❌ 不可行（见文档 Q4） |

## 目标设备

| 项目 | 值 |
|---|---|
| CPU | ARMv7 (armv7l) |
| libc | uClibc 0.9.33.2 |
| 链接 | 静态 |
| 默认端口 | 32095 |

## 构建

```sh
export ALICE_TOOLCHAIN=/path/to/toolchain    # Buildroot: host/usr/bin/arm-buildroot-linux-uclibcgnueabi-gcc
sh make.sh arm                               # → output/smswebhook
```

## 目录

```
src/            C 源码
third_party/    sqlite3 + bearssl
make.sh         构建脚本（arm / host）
test-host.sh    主机测试
```

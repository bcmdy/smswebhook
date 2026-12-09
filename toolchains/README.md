# 版本化工具链包目录

本目录存放从 Buildroot 源码新编译的工具链包。

## 命名规则

```
tc-gcc<gcc版本>-<YYYYMMDD>-<HHMMSS>.tar.gz
例: tc-gcc14.4.0-20261209-101530.tar.gz
```

## 保留策略

最多保留最近 **3 份**（可用 `--keep` 或 `TC_KEEP` 调整），超出自动删除最旧的。

## 清单

`manifest.txt` 记录每个包的 sha256、创建时间、gcc 版本与 Buildroot 版本：

```
<文件名> <sha256> <创建时间(UTC)> <gcc版本> <buildroot版本>
```

## 生成方式

```sh
# 编译并自动推送（保留最近 3 份）
sh scripts/build-toolchain.sh

# 或用 build.sh，编完直接编译程序
sh build.sh --toolchain build arm
```

## 使用方式

```sh
sh build.sh --toolchain latest arm           # 最新的
sh build.sh --toolchain tc-gcc14.4.0 arm     # 按前缀选
sh build.sh --toolchain list                 # 列出全部
```

## 注意

仓库根目录的 `toolchain.tar.gz` 是**保底包**，与本目录的版本化包相互独立。
保底包永不删除，编译与清理操作都不会触碰它。

详见 [docs/toolchain-management.md](../docs/toolchain-management.md)。

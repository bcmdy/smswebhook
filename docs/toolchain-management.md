# 工具链管理

本文档说明 smswebhook 的工具链如何编译、存放、选择与清理。

## 一、背景：为什么要自己维护工具链

目标设备是 **ARMv7-A + soft-float ABI + uClibc**（中兴 F32 Pro 等）。

| 来源 | 结论 |
|---|---|
| Bootlin `armv7-eabihf` | ❌ **hard-float**，函数调用约定与设备不兼容 |
| apt `gcc-arm-linux-gnueabi` | ⚠️ sysroot 是 glibc，不能直接用于目标 ABI |
| SDK 自带 GCC 4.9.3 的 `cc1` | ❌ 依赖 `libmpfr.so.4`，Ubuntu 22.04+ 已移除 |

因此这套 soft-float + uClibc 组合**没有官方预编译分发包**，只能自行构建。

当前的做法：用 apt 的 `arm-linux-gnueabi-gcc` 当**编译前端**，`--sysroot` 指向
我们维护的 uClibc sysroot。目标 ABI 由 sysroot 决定，与前端 glibc 无关。

## 二、两类工具链包

| 类型 | 路径 | 说明 | 可否删除 |
|---|---|---|---|
| **保底包** | `toolchain.tar.gz` | 从厂商旧工具链（GCC 4.9.3）提取，无 wrapper 机制 | ❌ **永不删除** |
| **版本化包** | `toolchains/tc-gcc<ver>-<时间戳>.tar.gz` | 从 Buildroot 源码新编（GCC 14，含 wrapper 机制） | ✅ 超过保留数删最旧 |

保底包的作用：当 Buildroot 源码下载失败、或新工具链编译出问题时，仍能用它
编出可用的 ARM 产物。**任何编译、打包、清理操作都不得删除或覆盖它。**

两者结构不同但都能用：

```
旧工具链（保底包）          新工具链（版本化包）
  <prefix>-gcc                <prefix>-gcc          ← 壳
    （真实二进制）              toolchain-wrapper    ← 参数处理
                              <prefix>-gcc.br_real ← 真实二进制
```

## 三、目录结构

```
toolchain.tar.gz                     保底包（入库，不删）
toolchains/
  manifest.txt                       清单
  tc-gcc14.4.0-20261209-101530.tar.gz
  tc-gcc14.4.0-20261208-183000.tar.gz
.github/workflows/
  toolchain.yml                      工具链编译（手动触发，编完提交回仓库）
  build.yml                          日常构建（用仓库里的工具链）
scripts/
  build-toolchain.sh                 编译工具链 + 打包 + 清单 + 清理 + 推送
  prune-toolchains.sh                清理旧版本化包
  pack-toolchain.sh                  从已有完整工具链提取精简包
  release.sh                         编译程序 + 打 tag + 创建 GitHub Release
build.sh                             构建入口，提供工具链选择
```

`toolchains/manifest.txt` 每行格式：

```
<文件名> <sha256> <创建时间(UTC)> <gcc版本> <buildroot版本>
```

## 四、编译工具链

```sh
# 默认：自动探测最新正式版 Buildroot，编完自动推送，保留最近 3 份
sh scripts/build-toolchain.sh

# 指定具体版本（跳过探测）
sh scripts/build-toolchain.sh --version 2026.08.2

# 指定 Buildroot 版本
sh scripts/build-toolchain.sh --version 2026.08.2

# 只编不推送（CI 用）
sh scripts/build-toolchain.sh --no-push

# 不清理旧包
sh scripts/build-toolchain.sh --no-prune

# 保留 5 份
sh scripts/build-toolchain.sh --keep 5
```

编译流程：

1. 下载 / 复用 Buildroot 源码
2. 应用 `defconfig`，**显式校验** `BR2_ARM_EABI` / `BR2_ARM_SOFT_FLOAT` /
   `BR2_TOOLCHAIN_BUILDROOT_UCLIBC` 确实生效
3. `make toolchain`
4. **编译测试程序并用 readelf 校验 ELF flags 必须含 `soft-float`**，不符直接失败
5. 提取精简包 → `toolchains/tc-gcc<ver>-<时间戳>.tar.gz`
6. 更新 `manifest.txt`
7. 清理超出保留数的旧包
8. `git add toolchains/` → commit → push

### 4.1 关键校验（为什么必须有）

Buildroot 对**未知配置符号静默忽略**。如果只检查 `make` 是否成功，可能编出
ABI 错误的工具链却浑然不觉。因此第 2、4 步是硬性关卡：

- 第 2 步防止 defconfig 符号名变更导致静默落成 hard-float
- 第 4 步用实际产物验证，是最后一道保险

### 4.2 推送的边界

只操作 `toolchains/` 目录与 `manifest.txt`：

```sh
git add -- "$TC_LIST_DIR"        # 只加工具链目录
git commit -- "$TC_LIST_DIR"     # 只提交该目录
```

绝不 `git add -A`，绝不触碰保底包、源码或其它文件。

## 五、编译程序时选择工具链

```sh
# 默认：用最新编译的版本化包；没有则回退保底包
sh build.sh arm

# 强制用保底包
sh build.sh --toolchain baseline arm

# 按名字前缀选（先在仓库根目录找，再在 toolchains/ 匹配）
sh build.sh --toolchain tc-gcc14.4.0 arm

# 现场编译工具链再用它编译（约 1 小时，编完自动推送）
sh build.sh --toolchain build arm

# 用任意本地包
sh build.sh --toolchain /path/to/xxx.tar.gz arm

# 看有哪些可用
sh build.sh --toolchain list
```

| 选项 | 行为 |
|---|---|
| `--toolchain default`（默认） | 用 `toolchains/` 里**最新编译的版本化包**；没有则回退保底包 |
| `--toolchain baseline` | **强制**用保底包 `toolchain.tar.gz` |
| `--toolchain latest` | 同 `default`（别名） |
| `--toolchain <文件名或前缀>` | 用指定的包，先在仓库根目录找，再在 `toolchains/` 按前缀匹配 |
| `--toolchain build` | 调 `scripts/build-toolchain.sh` 现场编译，编完自动推送，再用它编程序 |
| `--toolchain /path/to/x.tar.gz` | 用任意本地包（路径含 `/` 时按路径处理） |

> **默认值说明**：默认用最新编译的包，意味着工具链一旦重建并被 CI 提交回仓库，
> 后续所有构建会自动用上新版本。保底包只在 `toolchains/` 为空时兜底；
> 需要强制使用它时加 `--toolchain baseline`。

其它相关选项：

| 选项 | 说明 |
|---|---|
| `--keep <n>` | `--toolchain build` 时版本化包保留份数（默认 3） |
| `--no-push` | `--toolchain build` 时编完不推送 |
| `--br-version <v>` | 指定 Buildroot 版本 |
| `--tc-dir <目录>` | 复用已有 Buildroot 工作目录 |
| `--gen-toolchain` | 从本地完整工具链提取精简包 |
| `--pack-only` | 只生成工具链包，不编译程序 |

### 5.1 兼容旧选项

| 旧选项 | 等价于 |
|---|---|
| `--with-repo-tc` | `--toolchain default` |
| `--from-source` | `--toolchain build` |

## 六、清理规则

```sh
sh scripts/prune-toolchains.sh          # 保留 3 份
sh scripts/prune-toolchains.sh 5        # 保留 5 份
TC_KEEP=2 sh scripts/prune-toolchains.sh
```

逻辑：

1. 列出 `toolchains/*.tar.gz`，按**修改时间**从旧到新
2. 超出保留数的，从最旧开始删除
3. 同步删除 `manifest.txt` 中对应条目
4. **绝不触碰保底包**

## 七、CI 中的使用

工具链与日常构建拆成两个独立 workflow：

| 文件 | 职责 | 触发 |
|---|---|---|
| `.github/workflows/toolchain.yml` | 从源码编译工具链，编完自动提交回仓库 | 仅手动 |
| `.github/workflows/build.yml` | 宿主机测试 + ARM 交叉编译 | push / PR / 手动 |

### 7.1 toolchain.yml

手动触发时可设：

| 输入 | 默认 | 说明 |
|---|---|---|
| `buildroot_version` | `latest` | `latest` 自动探测最新正式版（当前 `2026.11`）；也可填具体版本 |
| `keep` | `3` | 版本化包保留份数 |
| `commit_result` | `true` | 编完是否自动提交回仓库 |

**版本探测规则**（`scripts/build-toolchain.sh` 的 `resolve_latest_buildroot`）：

1. 优先 `git ls-remote` 取 buildroot 仓库的 tag（快，无需下载）
2. 解析出形如 `YYYY.MM` 或 `YYYY.MM.N` 的**正式版**，排除 `-rc` 预发布
3. 按版本号排序取最大
4. 取不到时回退解析 `buildroot.org/downloads/` 目录页
5. 都失败则报错并要求用 `--version` 显式指定

脚本会把最终采用的版本写到 `.buildroot-version` 文件，workflow 读取它
拼 Buildroot 目录路径与缓存 key——因为输入可能是 `latest`，
真实版本号只有脚本内部才知道。

编译成功后 workflow 会 `git add toolchains/` 并推送，因此**下次 build.yml
运行会自动用上最新工具链**（默认选择最新版本化包）。
`permissions.contents: write` 用于此用途。

**缓存策略**：只缓存 `.buildroot-cache/dl`（Buildroot 下载的源码包），
按 defconfig 哈希区分。不缓存 `output/`——它含各包的 `.stamp_*` 编译标记，
跨 Buildroot 版本复用会让 `make` 误判"已编译"而跳过，产出与版本不符的产物。

脚本本身用 `--no-push` 调用——提交动作交给 workflow 步骤统一处理，
这样提交逻辑与权限都在 CI 配置里，便于审计。

### 7.2 build.yml

| 触发方式 | 行为 |
|---|---|
| push / PR | 默认用最新的版本化包；没有则用保底包 |
| 手动 | 可用 `toolchain` 输入指定 `baseline`（强制保底包）或具体文件名 |

编译前校验工具链包完整性（gcc driver、libc.a 存在），产物再校验
`Machine: ARM` / `soft-float ABI` / 无 `PT_INTERP` / 体积下限。

**tag 推送不会触发 CI**。发布 Release 由手动触发填 `release_tag`，
或本地脚本 `scripts/release.sh` 完成，见 [release.md](release.md)。

**并发行为**：`build.yml` 用 `concurrency: build-<ref>` + `cancel-in-progress: true`。
对同一个 commit 连续触发时，后启动的运行会取消先前的，前一次显示为
`cancelled` 而非 `failure`——这是预期行为，同一 commit 无需重复构建。
`toolchain.yml` 用独立并发组且 `cancel-in-progress: false`，
耗时的工具链编译不会被其它运行打断。

## 八、常见问题

### Q1：为什么版本化包和保底包结构不同？

保底包来自 GCC 4.9.3 时代，`<prefix>-gcc` 是真实二进制。版本化包来自
Buildroot 2024+（GCC 14），采用 wrapper 机制，需要 `toolchain-wrapper` +
`<prefix>-gcc.br_real` 三个文件协作。

`build.sh` 解压后会自动判断：若存在 `toolchain-wrapper`，则强制要求
`.br_real` 也存在，否则报错并提示重新生成。这是之前踩过的坑——只复制
`gcc` 会导致 `gcc.br_real: No such file or directory`。

### Q2：为什么清理按修改时间而不是文件名时间戳？

git checkout 会重置文件修改时间，但本地编译产物不会。用修改时间能反映
"哪份是最近生成的"。文件名里的时间戳仅用于可读性。

### Q3：`--toolchain latest` 会不会选到坏包？

选择时只按时间排序，不校验内容。但 `build.sh` 解压后会做完整性检查
（gcc driver 存在、wrapper 三件套齐全），坏包会在解压阶段就失败。

### Q4：推送失败怎么办？

脚本会保留本地包并打印提示，不会静默吞掉。可手动执行 `git push`。
常见原因：无远程、无权限、或本地有冲突。

### Q5：保底包会被覆盖吗？

不会。`build-toolchain.sh` 在打包前有显式检查：

```sh
case "$OUT" in
"$BASELINE_PKG") echo "拒绝写入保底包路径" >&2; exit 1 ;;
esac
```

版本化包一律输出到 `toolchains/` 下，与保底包不在同一目录。

## 九、相关文件

| 文件 | 作用 |
|---|---|
| `build.sh` | 构建入口，工具链选择 |
| `make.sh` | 底层编译（接收解压后的工具链路径） |
| `scripts/build-toolchain.sh` | 编译工具链 + 打包 + 清单 + 清理 + 推送 |
| `scripts/prune-toolchains.sh` | 清理旧版本化包 |
| `scripts/pack-toolchain.sh` | 从已有完整工具链提取精简包 |
| `.github/buildroot/smswebhook_toolchain_defconfig` | Buildroot 配置 |
| `.devcontainer/Dockerfile` | 构建环境镜像 |

# 发布 Release

本文档说明如何编译 ARM 产物并发布到 GitHub Release。

## 一、为什么用脚本发布，而不是推 tag 触发 CI

早期做法是「推一个 tag → CI 自动构建 → 自动发布」。这个方式有几个问题：

| 问题 | 说明 |
|---|---|
| 不可控 | 随手推 tag 就会触发一整套 CI（含耗时 40~90 分钟的工具链 job） |
| 耦合 | 想只发个版本，却要先跑完整个流水线 |
| 难以本地验证 | 发布前无法完整演练，只能推上去看结果 |

现在改为：**tag 推送不再触发 CI**，发布由 `scripts/release.sh` 在本地一条命令完成。

```
sh scripts/release.sh v1.0.0
        │
        ├─ 1. 检查环境（工作区干净、tag 不冲突、凭据可用）
        ├─ 2. 编译 ARM 产物（可选指定工具链）
        ├─ 3. 校验产物（ARM + soft-float + 体积）
        ├─ 4. 创建本地 tag
        ├─ 5. 推送 tag
        └─ 6. 创建 GitHub Release 并上传产物
```

## 二、基本用法

```sh
# 发布 v1.0.0（用保底工具链编译）
sh scripts/release.sh v1.0.0

# 省略版本号：自动基于上一个 tag 递增 patch，并交互确认
sh scripts/release.sh

# 指定工具链
sh scripts/release.sh v1.0.1 --toolchain latest
sh scripts/release.sh v1.0.1 --toolchain build     # 现场编工具链再用它编译

# 预发布 / 草稿
sh scripts/release.sh v1.1.0-rc1 --prerelease
sh scripts/release.sh v1.2.0 --draft

# 自定义说明
sh scripts/release.sh v1.0.0 --notes "本次修复飞书重复推送问题"
sh scripts/release.sh v1.0.0 --notes-file CHANGELOG.md
```

## 三、选项

| 选项 | 说明 |
|---|---|
| `--toolchain <选择>` | 工具链选择，与 `build.sh` 一致（`default`/`latest`/`<名字>`/`build`/`<路径>`） |
| `--draft` | 创建草稿 Release（不公开，先预览） |
| `--prerelease` | 标记为预发布 |
| `--notes <文本>` | Release 说明 |
| `--notes-file <文件>` | 从文件读说明 |
| `--skip-build` | 跳过编译，直接用 `output/smswebhook` |
| `--no-push` | 只本地产出（打本地 tag），不创建远程 tag 与 Release |
| `--dry-run` | 演练，打印将要执行的操作，不做任何写操作 |

## 四、认证

创建 Release 需要 GitHub API 认证。脚本按顺序查找：

1. 环境变量 `GH_TOKEN`
2. 环境变量 `GITHUB_TOKEN`
3. **git 凭据助手**（`git credential fill`，可复用平时推送用的凭据）

前两个都要手动配；第三个通常已经可用——只要平时 `git push` 不需要反复输密码，
脚本就能自动拿到凭据。

如需显式配置：

```sh
# 临时（当前终端）
export GH_TOKEN=ghp_xxxxxxxx

# 或写进环境变量（Windows）
setx GH_TOKEN "ghp_xxxxxxxx"
```

Token 需要的权限：`contents: write`（创建 Release 与上传资产）。

## 五、产物

发布两个文件：

| 文件 | 说明 |
|---|---|
| `smswebhook-<tag>` | ARM32 静态二进制，刷入设备用 |
| `sha256.txt` | 产物与工具链的 sha256，便于溯源校验 |

Release 说明默认自动生成，包含架构信息、产物大小、sha256 与最近提交记录。

## 六、前置条件与安全约束

脚本会在动手前检查，任一项不满足就退出：

| 检查 | 原因 |
|---|---|
| 工作区干净 | 避免把未提交改动打进发布 |
| 本地 tag 不存在 | 防止覆盖 |
| 远程 tag 不存在 | 防止冲突 |
| 凭据可用 | 否则创建 Release 会失败 |
| 产物是 ARM + soft-float | 防止发布刷不上设备的二进制 |
| 产物体积 ≥ 300 KB | 防止发布未编入 sqlite3 的空壳 |

**发布是不可逆的公开操作**。建议首次先用 `--dry-run` 演练：

```sh
sh scripts/release.sh v1.0.0 --dry-run
```

确认输出符合预期后再实际执行。

## 七、撤销发布

如果发布错了：

```sh
# 删除远程 Release（保留 tag）—— 在网页操作，或用 API
# 删除远程 tag
git push origin :refs/tags/v1.0.0

# 删除本地 tag
git tag -d v1.0.0
```

## 八、与 CI 的分工

| 环节 | 由谁负责 |
|---|---|
| 日常提交的编译验证 | CI（push 触发，用仓库保底工具链） |
| 工具链重建 | CI 手动触发 `regen_toolchain`（产出 artifact，不推送仓库） |
| 发布 Release | 本地 `scripts/release.sh` |

## 九、常见问题

### Q1：为什么不能在 CI 里发布？

技术上可以，但当前设计刻意不这么做。原因见第一节：tag 触发整套 CI 不可控、
且发布前无法本地演练。如果需要 CI 发布，可在 workflow 里加一个仅响应 tag 的
轻量 job，但那是另一个设计选择。

### Q2：`--dry-run` 需要凭据吗？

不需要。演练模式下凭据缺失只提示不阻断，且不会调用任何 API。

### Q3：`--skip-build` 有什么用？

当 `output/smswebhook` 已经是想要发布的那份产物时，可以跳过编译直接发布，
省掉一次完整构建（约 1~2 分钟）。

### Q4：发布失败但 tag 已推送怎么办？

tag 已推但 Release 没建成时，直接重跑脚本会因 tag 已存在而退出。此时：

- 到网页手动创建 Release 并上传 `output/smswebhook`，或
- 删除远程 tag 后重跑脚本

脚本在创建 Release 失败时会打印 HTTP 响应体，便于判断原因。

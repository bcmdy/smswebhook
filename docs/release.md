# 发布 Release

本文档说明如何编译 ARM 产物并发布到 GitHub Release。

## 一、两种发布方式

发布有两条路径，按场景选：

| 方式 | 入口 | 适合场景 |
|---|---|---|
| **CI 发布** | Actions → Run workflow，填 `release_tag` | 编译完顺手发版，不用本地环境 |
| **本地脚本** | `sh scripts/release.sh v1.0.0` | 需要先演练（`--dry-run`）、自定义说明、跳过编译 |

两者都**不会**因为推 tag 而自动触发 —— tag 推送不触发任何 workflow。

### 为什么不用「推 tag 自动发布」

早期做法是「推一个 tag → CI 自动构建 → 自动发布」。问题：

| 问题 | 说明 |
|---|---|
| 不可控 | 随手推 tag 就会触发一整套 CI（含耗时 40~90 分钟的工具链 job） |
| 耦合 | 想只发个版本，却要先跑完整个流水线 |
| 难以本地验证 | 发布前无法完整演练，只能推上去看结果 |

现在 tag 只作为**发布结果的产物**（由发布流程创建），不再作为触发器。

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

## 二、CI 发布（Actions 页面）

1. 打开 Actions → `构建 smswebhook` → **Run workflow**
2. 填写：

| 输入 | 必填 | 说明 |
|---|---|---|
| `release_tag` | 否 | 版本号如 `v1.0.0`。**留空则只编译不发布**；填写则编译成功后创建 Release |
| `release_notes` | 否 | Release 说明。留空自动生成（含架构、大小、sha256、最近提交） |
| `release_prerelease` | 否 | 勾选则标记为预发布 |
| `toolchain` | 否 | 工具链选择，默认最新编译包 |

3. 点 Run。`release` job 只在 `release_tag` 非空时执行。

**流程**：编译 → 校验产物（ARM + soft-float）→ 准备文件 → 生成说明 →
创建 Release（自动打 tag、上传 `smswebhook-<tag>` 与 `sha256.txt`）。

**前置条件**：仓库 Settings → Actions → General → Workflow permissions
需要允许 "Read and write permissions"，否则创建 Release 会 403。

**失败常见原因**：

| 现象 | 原因 |
|---|---|
| 版本号格式不合法 | 只接受 `v1.0.0` 或 `1.0.0` 形式 |
| tag 已存在 | 本地或远程已有同名 tag，换一个版本号 |
| 403 Resource not accessible | workflow 权限不足，见上 |
| 产物校验失败 | 编译产物不是 ARM 或不是 soft-float ABI |
| job 被 cancelled 而非失败 | 同一 commit 重复触发，被并发规则取消（见下） |

### 并发行为须知

`build.yml` 用 `concurrency: build-<ref>` + `cancel-in-progress: true`。
因此对**同一个 commit** 连续触发（例如先 push 再手动 Run）时，
后启动的运行会取消先前的运行，前一次显示为 `cancelled` 而非 `failure`。
这是预期行为——同一 commit 无需重复构建。想避免误判，看结论前先确认
是 `cancelled` 还是 `failure`。

### 实测记录

CI 发布链路已于 commit `94cbccc` 实测通过（run 48223665939 全绿），
产出 Release `v1.0.0`：

| 资产 | 大小 | 说明 |
|---|---|---|
| `smswebhook` | 860,692 B | 由源码新编的 GCC 14 工具链编译，文件名可直接用 |
| `smswebhook-v1.0.0.zip` | — | 带版本号归档 |
| `sha256.txt` | — | 所有发布文件的 sha256 + 构建期指纹 |

> 注：`v1.0.0` 发布时产物名为 `smswebhook-v1.0.0`（旧方案，需手动改名），
> 后续版本已改为 `smswebhook` + `smswebhook-<tag>.zip`。

注意：产物大小随工具链 GCC 版本变化（保底包 GCC 4.9.3 约 807 KB，
新编包 GCC 14 约 860 KB），两者都在正常范围内，不影响功能。

## 三、本地脚本发布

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

### 3.1 选项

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

### 3.2 认证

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

## 四、产物

发布三个文件：

| 文件 | 说明 |
|---|---|
| `smswebhook` | ARM32 静态二进制，**文件名就是设备上要用的名字**，下载后可直接 `adb push` |
| `smswebhook-<tag>.zip` | 带版本号的归档，内含 `smswebhook`（权限 0755） |
| `sha256.txt` | 所有发布文件的 sha256，附构建期产物与工具链指纹 |

### 为什么二进制叫 `smswebhook` 而不是 `smswebhook-<tag>`

设备上的程序名固定是 `smswebhook`（`/mnt/userdata/smswebhook/smswebhook`），
如果发布名带版本号，用户下载后还得手动改名才能推送替换。所以：

- **二进制保持原名** `smswebhook` —— 开箱即用
- **版本号放在 zip 包名里** —— 既能区分版本，又不影响使用

zip 包内同样只有 `smswebhook`（不带版本号），且写入了 Unix 权限位 `0755`，
解压后可直接执行。实测压缩率约 55%（807 KB → 444 KB）。

### 下载后的用法

```sh
# 方式一：直接用裸二进制（最快）
adb push smswebhook /mnt/userdata/smswebhook/smswebhook
adb shell chmod 755 /mnt/userdata/smswebhook/smswebhook

# 方式二：下载 zip 后解压
unzip smswebhook-v1.0.0.zip
adb push smswebhook /mnt/userdata/smswebhook/smswebhook

# 校验完整性
sha256sum -c sha256.txt
```

Release 说明默认自动生成，包含架构信息、产物大小、sha256 与最近提交记录。

## 五、前置条件与安全约束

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

## 六、撤销发布

如果发布错了：

```sh
# 删除远程 Release（保留 tag）—— 在网页操作，或用 API
# 删除远程 tag
git push origin :refs/tags/v1.0.0

# 删除本地 tag
git tag -d v1.0.0
```

## 七、分工总览

| 环节 | 由谁负责 |
|---|---|
| 日常提交的编译验证 | `build.yml`（push 触发，默认用最新工具链） |
| 工具链重建 | `toolchain.yml`（手动触发，编完自动提交回仓库） |
| 发布 Release | 二选一：`build.yml` 填 `release_tag`，或本地 `scripts/release.sh` |

发布本身**不由 tag 推送触发**。tag 是发布流程的产物，不是触发器。

## 八、常见问题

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

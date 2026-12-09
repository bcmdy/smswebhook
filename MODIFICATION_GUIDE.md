# smswebhook 修复与编译指南

> 本文档面向后续开发者：说明**要改什么、为什么改、怎么编译、怎么验证**。
> 读完本文 + 仓库源码，即可独立完成修改与编译，无需其他上下文。

---

## 一、项目背景

### 1.1 这是什么

`smswebhook` 是一个运行在中兴 F32 Pro / U10L / U15 等 ARM32 设备上的短信转发服务：

```
设备 SQLite 短信库 (/mnt/userdata/etc_rw/sms.db)
        ↓ 轮询（默认 10 秒）
   读取新短信
        ↓
推送到 4 个可配目标：
   · 钉钉（dingtalk）
   · 企业微信（wecom）
   · 飞书（feishu）
   · 自定义 Webhook（custom）
   · 邮件（SMTP）
```

### 1.2 运行环境

| 项目 | 值 |
|---|---|
| CPU | ARMv7 (armv7l) |
| 内核 | Linux 3.4.110-rt140 |
| libc | **uClibc 0.9.33.2** |
| 链接方式 | **静态链接**（无解释器、无动态依赖） |
| 设备安装路径 | `/mnt/userdata/smswebhook/` 或 `/mnt/userdata/smsims/` |
| 配置文件 | `/mnt/userdata/etc_rw/smswebhook.conf` |
| 默认端口 | **32095**（程序内置默认值） |
| 默认配置路径 | `/mnt/userdata/etc_rw/smswebhook.conf` |

### 1.3 源码与二进制的对应关系

本仓库是**源码**。目标设备上运行的是**旧版二进制**（795,208 B，已 strip）。

```
旧版二进制（设备上跑的）      795,208 B  md5=03432a673c1d6881f386621e646b2a33
新版二进制（kit 里编译好的）  860,744 B  md5=b8276d2b2620762e...
```

**新版二进制已修复下面第二节的问题 1~3；问题 4（缓冲区）也已在本仓库源码修复（见 4.5 节），并配有回归测试 `scripts/test_response_buffer.sh`。**

---

## 二、需要修复的问题

### 问题 1：响应只 recv 一次（旧版）→ ✅ 本仓库源码已修

**旧版行为**：`send_http_webhook()` 只调用一次 `recv()`，不检查是否读完整。

**后果**：当响应头和响应体分属不同 TCP 段时，只读到响应头，响应体里的 JSON 拿不到。

**本仓库源码的修复**（`src/webhook.c` 第 599-615 行）：

```c
for (;;) {
    if (response_len >= 1023) break;
    ret = alice_transport_read(&transport, response + response_len,
                               1023 - response_len);
    if (ret <= 0) break;
    response_len += (size_t)ret;
    if (header_end < 0) {
        header_end = find_header_end(response, response_len);
        if (header_end > 0)
            body_len = parse_content_length(response, (size_t)header_end);
    }
    if (header_end > 0 && body_len >= 0 &&
        response_len >= (size_t)header_end + (size_t)body_len)
        break;          /* 读满头 + 体才停 */
}
```

配套新增 `parse_content_length()`（第 440-455 行）。

**状态：已修复，无需再改。**

---

### 问题 2：飞书字段名不匹配（旧版）→ ✅ 本仓库源码已修

**旧版行为**：自动识别字段只有 `errcode` 和 `StatusCode`。

| 平台 | 响应体 | 旧版是否认得 |
|---|---|---|
| 钉钉 | `{"errcode":0,"errmsg":"ok"}` | ✅ 认 `errcode` |
| 企业微信 | `{"errcode":0,"errmsg":"ok"}` | ✅ 认 `errcode` |
| **飞书** | `{"code":0,"data":{},"msg":"success"}` | ❌ **不认 `code`** |

**本仓库源码的修复**（`src/webhook.c` 第 522-527 行）：

```c
if (strcmp(platform, "feishu") == 0) {
    r = json_field_zero(body, "code");          /* ★ 新增 */
    if (r < 0)
        r = json_field_zero(body, "StatusCode");
    return r == 1;
}
```

**状态：已修复。**

---

### 问题 3：`vkey` 配置不生效（旧版）→ ✅ 本仓库源码已修

**旧版行为**：UI 有「校验参数」输入框（`t0_vkey`，placeholder=`code`），配置也能保存，但校验代码疑似没有真正使用它。

**本仓库源码的修复**（`src/webhook.c` 第 528-537 行）：

```c
if (strcmp(platform, "custom") == 0 && verify_key) {
    val = verify_value && verify_value[0] ? verify_value : "0";
    if (verify_key[0])
        return json_field_equals(body, verify_key, val) == 1;  /* ★ 生效 */
    /* 开启校验但留空时默认 code = 0；响应里没有 code 时兼容 errcode */
    r = json_field_equals(body, "code", val);
    if (r < 0)
        r = json_field_equals(body, "errcode", val);
    return r == 1;
}
```

**状态：已修复。**

---

### 问题 4：响应缓冲区只有 1024 B → ✅ **本仓库源码已修复**

#### 4.0 当前状态

已修复，改动如下（`src/webhook.c`）：

| 位置 | 修改后 |
|---|---|
| 文件顶部 | 新增 `#define SW_RESP_BUF 8192` |
| `post_body()` 缓冲区分配 | `response = (char *)malloc(SW_RESP_BUF);` |
| 读取循环上限 | `if (response_len >= SW_RESP_BUF - 1)` |
| 单次读取长度 | `SW_RESP_BUF - 1 - response_len` |
| 响应头不完整时 | 明确报 `响应头不完整(已读 N B, 缓冲区 8192 B)`，不再把响应头当响应体校验 |
| 校验失败日志 | `message[600]`、`%.400s`，并附上实际读到长度与声明的 `Content-Length` |

缓冲区大小只需改 `SW_RESP_BUF` 这一处。回归测试见 `scripts/test_response_buffer.sh`。

> 以下 4.1~4.6 保留为问题分析与修改依据，供后续排查参考。

#### 4.1 问题定位

`src/webhook.c`：

| 行号 | 代码 | 问题 |
|---|---|---|
| 571 | `response = (char *)malloc(1024);` | 只分配 1024 字节 |
| 600 | `if (response_len >= 1023)` | 读取上限 1023 |
| 602-603 | `alice_transport_read(..., 1023 - response_len)` | 每次最多读到 1023 |

#### 4.2 实测证据（2026-12-08，5 次完全一致）

对飞书和钉钉的真实响应做了测量：

| 平台 | 响应头 | 响应体 | 合计 | 是否 > 1023 |
|---|---|---|---|---|
| 钉钉 | 224 B | 48 B | **272 B** | ❌ 能装下 |
| **飞书** | **1,301 B** | 85 B | **1,386 B** | ✅ **超了 363 B** |

**飞书响应头为什么这么大？**

飞书走火山引擎 CDN（`Server: volc-dcdn`），响应头带 14 个追踪字段：

```
x-tt-logid            ~90 B
x-lgw-dst-svc         ~250 B   ← 单个字段就超 200 字节
x-tt-trace-host       ~230 B   ← 同上
x-request-id / request-id
x-tt-trace-id
x-dsa-trace-id
x-timestamp / x-request-ip / via / tt_stable / server-timing
x-lgw-arrived / x-dsa-origin-status
```

#### 4.3 失败的执行路径（飞书）

```
L599  for(;;) 开始读
L600  response_len 增长到 1023 → break（缓冲区满）
L607  find_header_end(response, 1023)
      但响应头就有 1301 B → 1023 B 里找不到 "\r\n\r\n"
      → header_end 保持 -1
L628  if (header_end < 0) header_end = 0;
L630  body_reports_ok(platform, response + 0, ...)
      → body 指向缓冲区开头（全是响应头，没有 JSON 体）
L523  json_field_zero(body, "code") → 找不到 "code" → 返回 -1
L526  return r == 1;   /* -1 != 1 → 判定失败 */
L633  snprintf(message, ..., "响应校验未通过: %.110s", response + header_end)
      → 日志里打印的是被截断的响应头前 110 字符
```

**这就是用户看到的现象**：明明消息已经发到飞书群，程序却报"响应校验未通过"，并触发重试导致重复推送。

#### 4.4 需要做的修改

**文件：`src/webhook.c`，共 3 处、4 个数字。**

修改点 A —— 第 571 行（缓冲区分配）：

```c
/* 修改前 */
response = (char *)malloc(1024);

/* 修改后 */
response = (char *)malloc(8192);
```

修改点 B —— 第 600 行（循环上限）：

```c
/* 修改前 */
if (response_len >= 1023)
    break;

/* 修改后 */
if (response_len >= 8191)
    break;
```

修改点 C —— 第 602-603 行（单次读取长度）：

```c
/* 修改前 */
ret = alice_transport_read(&transport, response + response_len,
                           1023 - response_len);

/* 修改后 */
ret = alice_transport_read(&transport, response + response_len,
                           8191 - response_len);
```

**重要**：三处必须一起改，否则缓冲区大小与检查条件不一致会导致越界写或提前 break。

#### 4.5 建议的做法（更健壮）

如果不想写死数字，可以引入宏：

```c
/* 在文件顶部（#include 之后）加 */
#define SW_RESP_BUF  8192

/* 然后三处改为 */
response = (char *)malloc(SW_RESP_BUF);
if (response_len >= SW_RESP_BUF - 1) break;
ret = alice_transport_read(&transport, response + response_len,
                           SW_RESP_BUF - 1 - response_len);
```

这样以后调整只需改一处。

#### 4.6 更彻底的做法（可选）

如果想彻底解决大响应问题，可以改成**动态扩容**：

```c
size_t resp_cap = 4096;
response = (char *)malloc(resp_cap);

for (;;) {
    if (response_len + 1 >= resp_cap) {
        /* 缓冲区不够，翻倍扩容 */
        char *nb = (char *)realloc(response, resp_cap * 2);
        if (!nb) { /* 内存不足，退出 */ break; }
        response = nb;
        resp_cap *= 2;
        if (resp_cap > 65536) break;   /* 上限保护 */
    }
    ret = alice_transport_read(&transport, response + response_len,
                               resp_cap - 1 - response_len);
    /* ... 其余逻辑不变 ... */
}
```

**注意**：`cleanup:` 标签处用的是 `free(response)`，realloc 后仍是同一个指针，无需额外改。

---

## 三、其它可选改进

### 3.1 错误信息截断（`%.110s`）

**现状**：校验失败时只打印响应的前 110 字符，排查困难。

**位置**：`src/webhook.c` 第 633 行

```c
snprintf(message, sizeof(message), "响应校验未通过: %.110s",
         response + header_end);
```

**建议**：增大到 300 或 500，同时把 message 缓冲区从 200 加大。

```c
/* 第 632 行附近 */
char message[600];                                    /* 200 → 600 */
snprintf(message, sizeof(message), "响应校验未通过: %.500s",
         response + header_end);                      /* 110 → 500 */
```

**价值**：下次出问题时日志里能看到完整响应体，快速定位。

### 3.2 记录响应长度（便于排查）

在校验失败的分支里，可以额外打印实际读到的长度和声明的 Content-Length：

```c
snprintf(message, sizeof(message),
         "响应校验未通过(读到 %zu B, 声明 %ld B): %.300s",
         response_len, body_len, response + header_end);
```

### 3.3 自动重试导致的重复推送

**现象**：程序判定失败后排队重试（日志「已排队，10 秒后重试」「第 1/3 次重试」），但消息实际已送达 → 重复推送到群里。

**根因**：问题 4 修复后，飞书应能正确判定成功，重试自然消失。

**如果仍要加固**（可选）：可以在 HTTP 请求成功后即视为"已发送"，不依赖响应体校验。但这会失去失败检测能力，**不建议**。

---

## 四、构建方法

### 4.1 工具链要求

**目标 ABI 必须匹配设备的 uClibc**，不能直接用 `apt install gcc-arm-linux-gnueabi` 的
glibc sysroot。但注意：apt 的那个**编译器前端**是可以用的，只要 `--sysroot` 指向
Buildroot 的 uClibc sysroot 即可（见 4.2.1 节）。

完整 Buildroot 工具链：

```
arm-buildroot-linux-uclibcgnueabi-gcc
  GCC 4.9.3
  uClibc（与设备 0.9.33.2 同族）
  目标：ARM32 / 小端 / 静态链接
```

**完整工具链目录结构**（Buildroot 输出）：

```
toolchain/
  host/
    usr/
      bin/
        arm-buildroot-linux-uclibcgnueabi-gcc       ← 主编译器
        arm-buildroot-linux-uclibcgnueabi-ld
        arm-buildroot-linux-uclibcgnueabi-ar
        arm-buildroot-linux-uclibcgnueabi-strip
        ...
      arm-buildroot-linux-uclibcgnueabi/
        sysroot/                                     ← 目标 sysroot
```

**获取方式**：这类完整工具链来自厂商（中兴）的 Buildroot 定制构建，**没有公开的
官方分发渠道**。本仓库因此不依赖它，而是自带精简包 `toolchain.tar.gz`，
需要重建时用 `sh build.sh --toolchain build` 从 Buildroot 源码现编（见 6.4 节）。

**工具链分两类**（详见 [docs/toolchain-management.md](docs/toolchain-management.md)）：

| 类型 | 路径 | 说明 |
|---|---|---|
| 保底包 | `toolchain.tar.gz` | 开箱可用，**永不删除** |
| 版本化包 | `toolchains/tc-gcc*.tar.gz` | 源码新编，最多保留 3 份，超出删最旧 |

### 4.1.1 仓库内的精简工具链（推荐）

完整工具链 121.8 MB，不适合入库。本仓库改为入库一个**精简包**
`toolchain.tar.gz`（约 4 MB，约 1,160 个文件），只包含编译真正需要的三部分：

| 内容 | 作用 | 大小 |
|---|---|---|
| `host/usr/<prefix>/sysroot/` | 目标头文件 + `libc.a` + `crt*.o` | ~9 MB（压缩后主要部分） |
| `host/usr/lib/gcc/<prefix>/4.9.3/libgcc.a` | 64 位除法等辅助例程 | 5.4 MB |
| `host/usr/bin/<prefix>-gcc` | **只用来查询** `-print-sysroot` / `-print-libgcc-file-name` | 0.9 MB |

被剔除的内容：`cc1`/`cc1plus`（编译前端交给 apt 的 `arm-linux-gnueabi-gcc`）、
`binutils`（用系统自带的）、`sysroot/usr/share`（3.8 MB，编译无关）、gdb 等。

这样 clone 后即可编译，不必再找 121 MB 的完整工具链。

**重新生成精简包**（换了完整工具链时）：

```sh
sh build.sh --gen-toolchain --tc-dir /path/to/full/toolchain   # 打包并编译
sh build.sh --gen-toolchain --tc-dir /path/to/full/toolchain --pack-only  # 只打包
# 或直接调用打包脚本
sh scripts/pack-toolchain.sh /path/to/full/toolchain toolchain.tar.gz
```

### 4.2 构建入口 `build.sh`

`build.sh` 提供两种工具链获取方式，最终都解压到 `.toolchain/` 再交给 `make.sh`：

| 模式 | 命令 | 说明 |
|---|---|---|
| **用仓库内的包**（默认） | `sh build.sh arm`<br>`sh build.sh --with-repo-tc arm` | 直接用 `./toolchain.tar.gz`，CI 走这条 |
| **现场生成** | `sh build.sh --gen-toolchain --tc-dir <完整工具链>` | 先从完整工具链提取最小集打包，再编译 |
| **用版本化包** | `sh build.sh arm`（默认）<br>`sh build.sh --toolchain tc-gcc14.4.0 arm` | 默认用 `toolchains/` 里最新的包，无则回退保底包 |
| **强制保底包** | `sh build.sh --toolchain baseline arm` | 强制用 `toolchain.tar.gz` |
| **现场编译** | `sh build.sh --toolchain build arm` | 调 `scripts/build-toolchain.sh`，编完自动推送再用它编译 |

其他参数：

```sh
sh build.sh host        # 主机测试版
sh build.sh all         # 主机版 + ARM 版
sh build.sh --help      # 全部选项
```

### 4.2.2 make.sh 的工具链查找逻辑

`make.sh` 是底层脚本，`build.sh` 会把解压后的路径通过 `ALICE_TOOLCHAIN` 传给它。
直接调用 `make.sh` 时，脚本会按顺序查找工具链：

```sh
TOOLCHAIN_DIR=${ALICE_TOOLCHAIN:-}
if [ -z "$TOOLCHAIN_DIR" ]; then
    for candidate in \
        "$ROOT_DIR/.toolchain/toolchain" \
        "$ROOT_DIR/toolchain"; do
        [ -x "$candidate/host/usr/bin/arm-buildroot-linux-uclibcgnueabi-gcc" ] \
            && TOOLCHAIN_DIR="$candidate" && break
    done
fi
# ALICE_TOOLCHAIN 既可以指向工具链根目录，也可以直接指向 host/usr/bin
CROSS_PREFIX="$TOOLCHAIN_DIR/host/usr/bin/arm-buildroot-linux-uclibcgnueabi-"
SDK_CC="${CROSS_PREFIX}gcc"
```

`strip` / `readelf` 也优先使用工具链自带的同名工具，不再依赖宿主 PATH 里存在
`arm-linux-gnueabi-strip`。

**直接调用 make.sh 的用法**：

```sh
# 方式 1：显式指定
export ALICE_TOOLCHAIN=/abs/path/to/toolchain
sh make.sh arm

# 方式 2：把完整工具链放到 ./toolchain/ 下
cp -r /path/to/toolchain ./toolchain
sh make.sh arm
```

> 日常构建建议用 `build.sh`，它会自动解压 `toolchain.tar.gz` 并检查前置依赖。

### 4.2.1 编译前端（`CC`）的选择

目标 ABI 由 `--sysroot` 与 `-B` 决定，与编译前端版本无关。`make.sh` 的默认规则：

| 情况 | 使用的 `CC` |
|---|---|
| 宿主存在 `arm-linux-gnueabi-gcc`（CI 走这条） | `arm-linux-gnueabi-gcc` |
| 否则 | 工具链自带的 `arm-buildroot-linux-uclibcgnueabi-gcc` |
| 显式传 `CC=...` | 以传入值为准 |

**重要**：精简包 `toolchain.tar.gz` 里**没有 `cc1`**，所以必须装 apt 前端：
`sudo apt-get install gcc-arm-linux-gnueabi`。`build.sh` 会检查这一项，缺失时直接报错
并给出安装命令，避免落到「gcc 4.9.3 缺 `libmpfr.so.4`」那个坑上。

### 4.3 编译命令

```sh
# 交叉编译 ARM32（目标设备用）
sh make.sh arm
# 输出: output/smswebhook

# 编译主机测试版（x86_64，用于本地功能测试）
sh make.sh host
# 输出: output/smswebhook-host
```

### 4.4 编译脚本做了什么

`make.sh` 的核心逻辑（6,570 B）：

```sh
SOURCES="src/main.c src/httpd.c src/config.c src/smsdb.c \
         src/webhook.c src/mail.c src/bearssl_transport.c"

BEARSSL_SOURCES="
  src/codec/*.c src/ec/*.c src/hash/*.c src/int/*.c
  src/mac/*.c src/rsa/*.c src/symcipher/*.c src/x509/*.c
"

SQLITE_DIR="third_party/sqlite"    # sqlite3.c 9 MB

# 交叉编译时：
#   CC = $TOOLCHAIN_DIR/host/usr/bin/arm-buildroot-linux-uclibcgnueabi-gcc
#   编译所有源码 + bearssl + sqlite3.c
#   静态链接（-static）
#   输出 output/smswebhook
#   可选 strip
```

### 4.5 编译产物的验证

编译完成后，验证 ELF 属性与设备匹配：

```sh
# 1. 文件类型
file output/smswebhook
# 实测: ELF 32-bit LSB executable, ARM, EABI5 version 1 (SYSV),
#       statically linked, BuildID[sha1]=..., stripped

# 2. 架构确认
.toolchain/toolchain/host/usr/bin/arm-buildroot-linux-uclibcgnueabi-readelf \
    -h output/smswebhook | grep -E "Class|Data|Machine|Type"
# 期望: Class: ELF32
#       Data: 2's complement, little endian
#       Machine: ARM
#       Type: EXEC

# 3. 确认静态链接（无解释器）
... readelf -l output/smswebhook | grep -i interpreter
# 期望: 无输出（静态链接的程序没有 PT_INTERP）

# 4. 大小对比
ls -l output/smswebhook
# 实测（取决于用哪套工具链）：
#   保底包 toolchain.tar.gz（GCC 4.9.3）        → 807,508 B
#   源码新编包 toolchains/tc-gcc14*（GCC 14）   → 860,692 B
# 800KB ~ 1MB 之间都正常。小于 100 KB 说明没编进 sqlite3。

# 5. 在设备上验证（最可靠）
adb push output/smswebhook /tmp/smswebhook-test
adb shell chmod 755 /tmp/smswebhook-test
adb shell /tmp/smswebhook-test -h
# 期望: 打印用法，包含「默认端口: 32095」
```

---

## 五、部署到设备

### 5.1 备份现有版本（必须）

```sh
adb pull /mnt/userdata/smswebhook/smswebhook ./smswebhook.backup
# 或如果安装在 smsims 目录
adb pull /mnt/userdata/smsims/smswebhook ./smswebhook.backup
```

### 5.2 替换二进制

```sh
# 1. 停止服务
adb shell /mnt/userdata/smswebhook/stop.sh
# 或
adb shell /mnt/userdata/smsims/stop.sh

# 2. 推送新版本
adb push output/smswebhook /mnt/userdata/smswebhook/smswebhook
adb shell chmod 755 /mnt/userdata/smswebhook/smswebhook

# 3. 启动服务
adb shell /mnt/userdata/smswebhook/start.sh

# 4. 验证
adb shell netstat -lnt | grep 32095
adb shell curl -s http://127.0.0.1:32095/api/status
```

### 5.3 验证修复效果

```sh
# 看日志
adb shell tail -50 /tmp/smswebhook.log

# 触发一次测试推送（网页操作或 API）
# 检查飞书是否收到，且日志不再报"响应校验未通过"

# 关键：如果日志里还有 "Content-Length: 1301" 之类的截断，
# 说明缓冲区还是太小
```

### 5.4 失败回滚

```sh
adb shell /mnt/userdata/smswebhook/stop.sh
adb push ./smswebhook.backup /mnt/userdata/smswebhook/smswebhook
adb shell chmod 755 /mnt/userdata/smswebhook/smswebhook
adb shell /mnt/userdata/smswebhook/start.sh
```

---

## 六、GitHub Actions 自动编译方案

### 6.1 为什么用 Actions

本地（Windows）没有可用的 ARM 交叉编译器：

| 组件 | 状态 |
|---|---|
| 本机 gcc/clang/make | ❌ 全无 |
| Buildroot 工具链 | ⚠️ 有，但是 Linux ELF，Windows 无法执行 |
| WSL | ⚠️ 只有 docker-desktop（不适合编译） |
| Docker Desktop | ⚠️ 已装但未运行 |

GitHub Actions 的 `ubuntu-latest` runner 自带完整 Linux 环境，是最省事的方案。

### 6.2 工具链的获取方式

| 方案 | 做法 | 结论 |
|---|---|---|
| **入库精简包（采用）** | `toolchain.tar.gz` 4 MB 提交进仓库 | ✅ clone 即编译，CI 零下载 |
| **从 Buildroot 源码现编** | `sh build.sh --from-source` | ✅ 完全自给自足，但要 ~1 小时 |
| 用 Bootlin 等预编译工具链 | `armv7-eabihf` 是 **hard-float** | ❌ ABI 与设备不兼容 |
| 只用 apt `gcc-arm-linux-gnueabi` | glibc sysroot，ABI 不匹配 | ❌ 单独用不行 |

> **为什么必须自己构建**：设备二进制实测 ELF flags 为
> `Version5 EABI, soft-float ABI`，而 Bootlin 等公开预编译工具链只提供
> `armv7-eabihf`（hard-float）。两者函数调用约定不兼容，换用会产出
> 无法运行或行为异常的二进制。**soft-float + uClibc 没有官方成品分发包**。
>
> **关键点**：apt 的 `arm-linux-gnueabi-gcc` 只当**编译前端**，`--sysroot` 指向
> 精简包里的 uClibc sysroot。目标 ABI 由 sysroot 决定，与前端 glibc 无关，
> 产物是纯静态 uClibc 程序（已实测验证，BuildID 可复现）。
>
> 精简包**不含 `cc1`**，所以前端必须来自 apt。反过来也不能用 SDK 自带的
> gcc 4.9.3：它的 `cc1` 依赖 `libmpfr.so.4`，Ubuntu 22.04 已移除该包。

### 6.3 实际使用的 workflow

工具链编译与日常构建已拆成两个独立 workflow：

**`.github/workflows/toolchain.yml`**（仅手动触发）

| 输入 | 默认 | 说明 |
|---|---|---|
| `buildroot_version` | `latest` | 自动探测最新正式版；也可填具体版本 |
| `keep` | `3` | 版本化包保留份数 |
| `commit_result` | `true` | 编完是否自动提交回仓库 |

成功后会 `git add toolchains/` 并推送，下次 `build.yml` 自动用上新工具链。

**`.github/workflows/build.yml`**（push / PR / 手动）

| job | 作用 |
|---|---|
| `host-test` | `sh build.sh host` + 跑 `scripts/test_response_buffer.sh` |
| `arm-build` | 默认用最新版本化包（无则保底包）编译 → 校验 ELF → 上传 artifact |
| `release` | 仅在手动触发且填写 `release_tag` 时执行，创建 Release 并上传产物 |

关键步骤摘录：

```yaml
      - name: 校验仓库内 toolchain.tar.gz
        run: |
          test -f toolchain.tar.gz
          tar tzf toolchain.tar.gz >/dev/null      # 完整性
          SIZE=$(stat -c%s toolchain.tar.gz)
          if [ "$SIZE" -lt 1000000 ]; then         # 防占位文件/损坏
            echo "::error::toolchain.tar.gz 疑似损坏"; exit 1
          fi

      - name: 交叉编译
        run: |
          rm -rf .build output .toolchain   # 删旧产物，防止校验蒙混过关
          sh build.sh --with-repo-tc arm 2>&1 | tee cross-build.log
```

校验步骤除了 `file` / `readelf`，还检查：

- `Machine: ARM`（架构没搞错）
- 无 `PT_INTERP`（确实是静态链接）
- 大小下限 300 KB（防止没编进 `sqlite3.c`）

### 6.4 重新生成 toolchain.tar.gz

**方式 A：从 Buildroot 源码现编（不依赖任何第三方成品）**

工具链编译已拆成独立脚本 `scripts/build-toolchain.sh`：

```sh
# 编译工具链，完成后自动推送到本仓库（保留最近 3 份）
sh scripts/build-toolchain.sh

# 只编不推
sh scripts/build-toolchain.sh --no-push

# 指定 Buildroot 版本 / 保留份数
sh scripts/build-toolchain.sh --version 2026.08.2 --keep 5

# 或者用 build.sh：编完直接用它编译程序
sh build.sh --toolchain build arm
```

脚本会：

1. 下载并解压指定版本的 Buildroot 源码到 `.buildroot/`
2. 应用 `.github/buildroot/smswebhook_toolchain_defconfig`
3. `make olddefconfig` 后**显式校验** `BR2_ARM_EABI` / `BR2_ARM_SOFT_FLOAT` /
   `BR2_TOOLCHAIN_BUILDROOT_UCLIBC` 确实生效（防止符号名变更导致静默落成 hard-float）
4. `make toolchain`
5. **编译一个测试程序并用 readelf 验证 ELF flags 必须是 `soft-float ABI`**，
   不符直接失败
6. 提取精简包（sysroot + libgcc + gcc driver）打成 `toolchain.tar.gz`

> 第 3、5 步是这个脚本的核心价值：Buildroot 对未知配置符号是**静默忽略**的，
> 如果只检查 `make` 是否成功，可能编出 ABI 错误的工具链却浑然不觉。

**打包与推送**：产物命名 `toolchains/tc-gcc<版本>-<时间戳>.tar.gz`，
同步更新 `toolchains/manifest.txt`（记录 sha256、时间、gcc 与 Buildroot 版本），
超出保留份数自动删除最旧的。默认会 `git add toolchains/` 并提交推送，
**只操作 `toolchains/` 目录，绝不触碰保底包 `toolchain.tar.gz`**。
用 `--no-push` 可关闭推送。

**方式 B：CI 里生成**

Actions 页面手动触发 `编译工具链` workflow（`.github/workflows/toolchain.yml`）。
它会缓存 `.buildroot-cache/dl`（Buildroot 下载的源码包），重复构建明显更快；
成功后自动把新包提交进 `toolchains/` 并推送，同时也上传 artifact 备用。

**方式 C：从已有的完整工具链提取**（仅当你手头正好有一套同构工具链）

```sh
sh build.sh --gen-toolchain --tc-dir /path/to/full/toolchain
```

### 6.5 本地验证方法

Windows 下可用 Docker（本次验证就是这么做的）：

```sh
docker run --rm -v "$PWD:/src" -w /src ubuntu:22.04 bash -c '
  apt-get update && apt-get install -y gcc-arm-linux-gnueabi make &&
  sh build.sh arm'
```

注意：**旧版 SDK gcc 4.9.3 的 `cc1` 需要 `libmpfr.so.4`，jammy 已无此包**，
所以不要试图用 SDK 自己的 gcc 编译，除非同时提供该库。

---

## 七、代码结构速查

### 7.1 文件职责

| 文件 | 行数 | 职责 |
|---|---|---|
| `src/main.c` | 1,969 | 主程序、参数解析、守护循环、Web API 路由 |
| `src/webui.h` | 216 | Web 管理界面的 HTML（C 字符串常量，单行很长） |
| **`src/webhook.c`** | **710** | **HTTP 请求发送、响应读取与校验（★核心）** |
| `src/smsdb.c` | 526 | SQLite 短信库读取与清理 |
| `src/mail.c` | 412 | SMTP 邮件推送（支持 SSL/STARTTLS） |
| `src/config.c` | 351 | 配置文件解析与保存 |
| `src/bearssl_transport.c` | 278 | BearSSL TLS 封装 + TCP 读写 |
| `src/httpd.c` | 241 | 内置 HTTP 服务端（提供 Web UI 和 API） |

### 7.1.1 构建与脚本文件

| 文件 | 职责 |
|---|---|
| `build.sh` | **构建入口**：两种工具链获取方式（用仓库包 / 现场生成） |
| `make.sh` | 底层编译脚本（arm / host），被 `build.sh` 调用 |
| `scripts/pack-toolchain.sh` | 从完整工具链提取最小集，生成 `toolchain.tar.gz` |
| `scripts/test_response_buffer.sh` | 响应缓冲区回归测试 |
| `toolchain.tar.gz` | 精简工具链（4 MB，已入库） |
| `test-host.sh` | 手工主机测试脚本 |

### 7.2 `webhook.c` 关键函数

| 函数 | 行号 | 作用 |
|---|---|---|
| `find_header_end()` | ~429 | 找 `\r\n\r\n`，返回响应头长度 |
| **`parse_content_length()`** | **440** | **解析响应头里的 Content-Length** |
| `json_field_zero()` | 458 | 判断 JSON 某字段是否为 0 |
| `json_field_equals()` | 479 | 判断 JSON 某字段是否等于指定值 |
| **`body_reports_ok()`** | **511** | **校验响应体（各平台字段名不同）** |
| `post_body()` | 545 | 发送 HTTP POST 并读取响应（★`SW_RESP_BUF` 用在这里） |
| `sw_webhook_send()` | 661 | 对外入口，组装各平台请求体 |

> 行号会随代码变动漂移，用 `grep -n` 定位函数名比记行号可靠。

### 7.3 平台字段对照（`body_reports_ok` 实现）

| platform 值 | 自动识别字段 | 成功条件 |
|---|---|---|
| `wecom`（企业微信） | `errcode` | `errcode == 0` |
| `dingtalk`（钉钉） | `errcode` | `errcode == 0` |
| `feishu`（飞书） | **`code`**（优先）→ `StatusCode` | `code == 0` |
| `custom`（自定义） | 用户填的 `vkey`；留空则 `code` → `errcode` | 等于 `vval`（默认 `"0"`） |

### 7.4 配置文件格式

`/mnt/userdata/etc_rw/smswebhook.conf`：

```properties
enabled=1
listen_port=32095
interval=10
keep_sms=99
baseline=1
sms_db=/mnt/userdata/etc_rw/sms.db
headtxt=【随身WIFI】

# 邮件
mail_enabled=0
mail_host=smtp.qq.com
mail_port=465
mail_security=ssl
...

# 平台 0~3（四个目标）
t0_enabled=1
t0_name=钉钉
t0_platform=dingtalk
t0_webhook=https://oapi.dingtalk.com/robot/send?access_token=xxx
t0_verify=1
t0_vkey=              ← 留空则自动识别
t0_vval=0
...
```

**配置缺失时程序会自动生成默认值**（`listen_port=32095`、`interval=10`、`keep_sms=99`）。

---

## 八、给后续对话的操作清单

**代码与 CI 部分（步骤 1~6）已完成**，见下方勾选状态。步骤 7（部署到设备）需要真机。

```
☑ 步骤 1：理解现有逻辑（post_body 的读取循环、find_header_end、
           parse_content_length、body_reports_ok）

☑ 步骤 2：改 src/webhook.c 的缓冲区
           · 新增 #define SW_RESP_BUF 8192
           · malloc(SW_RESP_BUF)
           · response_len >= SW_RESP_BUF - 1
           · SW_RESP_BUF - 1 - response_len
           · 响应头不完整时明确报错，不再拿响应头当响应体
           三处数字已统一由宏管理，以后只需改 SW_RESP_BUF

☑ 步骤 3：改错误信息截断
           · message[600]
           · "响应校验未通过(读到 %zu B, 声明 %ld B): %.400s"

☑ 步骤 4：提交修改（本地提交，不推送）

☑ 步骤 5：配置 GitHub Actions（已拆成两个 workflow）
           · .github/workflows/toolchain.yml（仅手动）
             - build-toolchain ：从源码编译工具链，编完自动提交回仓库
           · .github/workflows/build.yml（push / PR / 手动）
             - host-test       ：编译主机版 + 跑回归测试
             - arm-build       ：默认最新版本化包编译 + 校验 ELF
             - release         ：仅在手动触发并填写 release_tag 时执行
           · toolchain.tar.gz（4 MB 保底包）已入库，无需再上传大文件

☑ 步骤 6：已实测验证
           【本地：Docker + ubuntu:22.04】
           · 主机版编译成功，回归测试 3/3 通过
           · 负向对照：修复前的 webhook.c 跑同一测试 → 失败（证明测试有效）
           · ARM 交叉编译成功（用保底包 GCC 4.9.3）：
             ELF 32-bit LSB executable, ARM, EABI5, statically linked, stripped
             807,508 B，无 PT_INTERP，BuildID 可复现
           · build.sh 全部模式验证通过：
             default / baseline / latest / build / gen / list / 兼容旧选项
           【CI：GitHub Actions】
           · toolchain.yml：从 Buildroot 源码编译成功，包已自动提交回仓库
             （toolchains/tc-gcc14.4.0-*.tar.gz，产物 860,692 B）
           · build.yml：host-test / arm-build / release 三个 job 全绿
           · Release v1.0.0 已创建并上传产物，发布链路实测可用
           · 并发行为已确认：同 commit 重复触发时旧的显示 cancelled（预期）

□ 步骤 7：部署到设备并验证飞书推送（参考 5.2 / 5.3 节）
           需要真机 adb 连接，当前会话无设备
```

### 8.1 回归测试说明

`scripts/test_response_buffer.sh` 用 mock HTTP 服务复现真实响应特征：

| 用例 | 模拟场景 | 期望 |
|---|---|---|
| `ok-1301` | 飞书：1301 B 响应头 + `{"code":0,...}` | 判定成功 |
| `fail-1301` | 飞书：1301 B 响应头 + `{"code":19001,...}` | 判定失败，日志含完整响应体 |
| `huge-9000` | 9000 B 响应头（超出 8192 B） | 报「响应头不完整」，不误判 |

第一个用例就是修复前必然失败的那个场景。断言以程序日志为准，因为单目标推送
失败会进入重试队列，`/api/check` 的 `ok` 字段只表示检查流程本身跑通。

---

## 九、常见问题

### Q1：为什么不用 apt 装交叉编译器？

`apt install gcc-arm-linux-gnueabi` 带的 sysroot 是 **glibc**，目标设备是 **uClibc 0.9.33.2**，
所以**不能**拿它的 sysroot 直接用（静态链接 glibc 体积大、结构体定义可能不一致、
可能运行时报 `Illegal instruction`）。

**但可以把它当编译前端用**：`--sysroot` 指向仓库里 `toolchain.tar.gz` 的 uClibc sysroot，
`-B` 指向对应库目录。目标 ABI 完全由 sysroot 决定，与前端 glibc 无关。
本仓库就是这样做的，产物已实测为纯静态 uClibc 程序。

反过来，SDK 自带的 gcc 4.9.3 不能直接用：它的 `cc1` 依赖 `libmpfr.so.4`，
Ubuntu 22.04 起已移除该包（可用 `libmpfr6` 但 soname 不匹配）。

精简包 `toolchain.tar.gz` 因此**只含 sysroot + libgcc + gcc driver，不含 `cc1`**。

### Q2：编译产物大小多少算正常？

| 版本 | 大小 | 工具链 | 说明 |
|---|---|---|---|
| 旧版（设备上） | 795,208 B | 厂商 GCC 4.9.3 | 已 strip |
| 新版（kit 里） | 860,744 B | 厂商较新版本 | 已 strip |
| 保底包编译 | 807,508 B | `toolchain.tar.gz`（GCC 4.9.3） | 已 strip |
| 源码新编包编译 | 860,692 B | `toolchains/tc-gcc14*`（GCC 14） | 已 strip |

产物大小取决于所用工具链的 GCC 版本，**800 KB ~ 1 MB 都正常**。
用 `sh build.sh --toolchain list` 可查看当前有哪些工具链。

如果产物 **< 100 KB**，说明没编进 sqlite3.c（那是 9 MB 的源码，编完约 500 KB）。
如果 **> 2 MB**，可能是没 strip。

### Q3：`make.sh arm` 报找不到工具链怎么办？

```sh
# 1. 显式指定
export ALICE_TOOLCHAIN=/abs/path/to/toolchain
sh make.sh arm

# 2. 确认工具链路径正确
ls $ALICE_TOOLCHAIN/host/usr/bin/arm-buildroot-linux-uclibcgnueabi-gcc
# 应该有这个文件

# 3. 确认有执行权限
chmod +x $ALICE_TOOLCHAIN/host/usr/bin/*
```

### Q4：能不能在 Windows 上直接编译？

**不能**。原因：
1. Windows 没有 ARM 交叉编译器
2. 现成的 Buildroot 工具链是 Linux ELF，Windows 执行不了
3. 项目用 `make.sh`（sh 脚本），依赖 Unix 环境

**必须用**：GitHub Actions / WSL / Linux 机器 / Docker。

### Q5：修好缓冲区后，还需要改校验逻辑吗？

**不需要**。本仓库源码的问题 1~4 均已修复（问题 4 见 4.0 节）。

修好缓冲区后：
- 钉钉/企微：`errcode == 0` → 通过
- 飞书：`code == 0` → 通过
- 自定义：按用户填的 `vkey` 校验

### Q6：怎么在本地测试（不用设备）？

```sh
sh make.sh host
sh scripts/test_response_buffer.sh output/smswebhook-host   # 回归测试
```

回归测试会自带 mock 服务，覆盖飞书那种 1301 B 响应头的真实场景，无需手工搭。

只想手工起服务时：

```sh
./output/smswebhook-host -c /tmp/test.conf
```

然后用 curl 模拟 webhook 服务器：

```sh
# 起一个 mock 服务器
python3 -m http.server 8888 &
# 或者用 nc
nc -l 8888
```

在配置里把 webhook 指向 `http://127.0.0.1:8888`，观察程序日志。

**注意**：`test-host.sh` 可能已有部分测试逻辑，看一眼它。

---

## 十、参考数据（实测）

### 10.1 平台响应特征（2026-12-08 实测，各 5 次一致）

| 平台 | 响应头 | 响应体 | 合计 | 响应体内容（假 token） |
|---|---|---|---|---|
| 钉钉 | 224 B | 48 B | 272 B | `{"errcode":300005,"errmsg":"token is not exist"}` |
| 飞书 | **1,301 B** | 85 B | **1,386 B** | `{"code":19001,"data":{},"msg":"param invalid: incoming webhook access token invalid"}` |

**成功时**：

| 平台 | 响应体 |
|---|---|
| 钉钉 | `{"errcode":0,"errmsg":"ok"}` |
| 飞书 | `{"code":0,"data":{},"msg":"success"}` |

### 10.2 设备现状（供参考）

| 项目 | 值 |
|---|---|
| 设备型号 | 中兴 F32 Pro（armv7l / 3.4.110-rt140） |
| 已安装版本 | 旧版 795,208 B（md5 `03432a673c1d6881...`） |
| 服务端口 | :32095 |
| 配置路径 | `/mnt/userdata/etc_rw/smswebhook.conf`（1,336 B） |
| 当前问题 | 飞书推送显示"失败"但消息实际送达，导致重复推送 |

### 10.3 工具链信息

| 项目 | 值 |
|---|---|
| 名称 | arm-buildroot-linux-uclibcgnueabi |
| GCC | 4.9.3 |
| libc | uClibc（与设备 0.9.33.2 同族） |
| 位置 | 本仓库 `toolchain.tar.gz`（精简包）或 `--from-source` 现编 |
| 大小 | 7,509 文件 / 121.80 MB |
| 结构 | `host/usr/bin/`（编译器）+ `host/usr/arm-buildroot-linux-uclibcgnueabi/sysroot/`（sysroot） |

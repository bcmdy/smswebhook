#!/bin/sh
# smswebhook 构建入口。
#
# 用法：
#   sh build.sh [选项] [目标]
#
# 目标:
#   arm          交叉编译 ARM 版（默认）→ output/smswebhook
#   host         编译主机测试版 → output/smswebhook-host
#   all          两者都编
#
# 工具链选择（--toolchain）:
#   default      用 toolchains/ 里最新的版本化包；没有则回退保底包（默认）
#   baseline     强制用仓库保底包 toolchain.tar.gz
#   latest       同上 default（保留该别名）
#   <文件名>      用 toolchains/ 里指定包，支持前缀匹配（如 tc-gcc14.4.0）
#   build        调 scripts/build-toolchain.sh 现场编译（约 1 小时，编完自动推送）
#   <路径>        用任意本地包（含 / 时按路径处理）
#   list         列出可用的工具链包
#
# 其它选项:
#   --keep <n>      --toolchain build 时版本化包保留份数（默认 3）
#   --no-push       --toolchain build 时编完不推送
#   --br-version <v> --toolchain build 时指定 Buildroot 版本
#   --tc-dir <目录> --toolchain build 时复用已有 Buildroot 工作目录
#   --tarball <路径> 兼容旧选项，等价于 --toolchain <路径>
#   -h, --help     显示帮助
#
# 向后兼容:
#   --with-repo-tc  等价于 --toolchain default
#   --from-source   等价于 --toolchain build
#   --gen-toolchain 从本地完整工具链提取精简包（调 scripts/pack-toolchain.sh）
#   --pack-only     只生成工具链包，不编译程序
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
MODE=arm
TOOLCHAIN=default
TC_DIR="$ROOT/.toolchain"
TC_LIST_DIR="$ROOT/toolchains"
BASELINE_PKG="$ROOT/toolchain.tar.gz"
FULL_TC=""
BR_VERSION=2026.08.2
KEEP=${TC_KEEP:-3}
PUSH=1
PACK_ONLY=""

usage() {
	cat <<'EOF'
用法: sh build.sh [选项] [目标]

目标:
  arm              交叉编译 ARM 版（默认）→ output/smswebhook
  host             编译主机测试版 → output/smswebhook-host
  all              两者都编

工具链选择:
  --toolchain default        用 toolchains/ 里最新的版本化包，无则保底包（默认）
  --toolchain baseline       强制用仓库保底包 toolchain.tar.gz
  --toolchain latest         同 default（别名）
  --toolchain <文件名>        用指定版本化包，支持前缀匹配
  --toolchain build          现场编译工具链（约 1 小时，编完自动推送）
  --toolchain <路径>          用任意本地包
  --toolchain list           列出可用工具链

其它:
  --keep <n>          版本化包保留份数（默认 3）
  --no-push           编译工具链后不推送
  --br-version <v>    Buildroot 版本（默认 2026.08.2）
  --tc-dir <目录>     复用已有 Buildroot 工作目录
  --gen-toolchain     从本地完整工具链提取精简包
  --pack-only         只生成工具链包，不编译程序
  -h, --help          显示本帮助

说明:
  设备是 ARMv7-A + soft-float ABI + uClibc，公开的预编译工具链
  （如 Bootlin armv7-eabihf）都是 hard-float，ABI 不兼容。
  · toolchain.tar.gz        保底包，永不删除
  · toolchains/tc-gcc*.tar.gz 编译产物，最多保留 3 份

示例:
  sh build.sh                                      # 用最新工具链（无则保底包）
  sh build.sh --toolchain baseline arm             # 强制用保底包
  sh build.sh --toolchain tc-gcc14.4.0 arm         # 指定版本
  sh build.sh --toolchain build arm                # 现场编工具链再用它编译
  sh build.sh --toolchain list                     # 看看有哪些可用
  sh build.sh --toolchain tc-gcc14.4.0 arm         # 按前缀选
EOF
}

list_toolchains() {
	echo "可用的工具链："
	echo
	if [ -f "$BASELINE_PKG" ]; then
		echo "  [保底] toolchain.tar.gz  ($(du -h "$BASELINE_PKG" | cut -f1))  ← --toolchain baseline"
	else
		echo "  [保底] toolchain.tar.gz  (缺失!)"
	fi
	echo
	if [ -d "$TC_LIST_DIR" ] && ls "$TC_LIST_DIR"/*.tar.gz >/dev/null 2>&1; then
		echo "  版本化包（最多保留 $KEEP 份，新的在前）："
		# 按修改时间倒序
		ls -1t "$TC_LIST_DIR"/*.tar.gz 2>/dev/null | while IFS= read -r f; do
			printf '    %-46s %s\n' "$(basename "$f")" "$(du -h "$f" | cut -f1)"
		done
	else
		echo "  版本化包：无（可用 --toolchain build 生成）"
	fi
	echo
	if [ -f "$TC_LIST_DIR/manifest.txt" ]; then
		echo "  清单: $TC_LIST_DIR/manifest.txt"
	fi
}

while [ $# -gt 0 ]; do
	case "$1" in
	arm|host|all)
		MODE=$1
		shift
		;;
	--toolchain)
		TOOLCHAIN=$2
		shift 2
		;;
	--keep)
		KEEP=$2
		shift 2
		;;
	--no-push)
		PUSH=0
		shift
		;;
	--br-version)
		BR_VERSION=$2
		shift 2
		;;
	--tc-dir)
		FULL_TC=$2
		shift 2
		;;
	--gen-toolchain)
		TOOLCHAIN=gen
		shift
		;;
	--pack-only)
		PACK_ONLY=1
		shift
		;;
	--with-repo-tc)
		TOOLCHAIN=default
		shift
		;;
	--from-source)
		TOOLCHAIN=build
		shift
		;;
	--tarball)
		TOOLCHAIN=$2
		shift 2
		;;
	-h|--help)
		usage
		exit 0
		;;
	*)
		echo "未知参数: $1" >&2
		usage >&2
		exit 1
		;;
	esac
done

# ------------------------------------------------------- 解析工具链来源 --
# 输出选定的包路径到 stdout 的变量 SELECTED_PKG
resolve_toolchain() {
	case "$TOOLCHAIN" in
	default)
		# 默认用「最新编译的版本化包」，没有则回退保底包。
		# 这样 CI 与本地都会自动用上最新工具链，保底包只在无版本包时兜底。
		echo "== 工具链：默认（最新的版本化包，无则保底包）=="
		if [ -d "$TC_LIST_DIR" ] && ls "$TC_LIST_DIR"/*.tar.gz >/dev/null 2>&1; then
			SELECTED_PKG=$(ls -1t "$TC_LIST_DIR"/*.tar.gz | head -1)
			echo "   选中: $(basename "$SELECTED_PKG")"
		else
			[ -f "$BASELINE_PKG" ] || {
				echo "既无版本化包也无保底包: $BASELINE_PKG" >&2
				exit 1
			}
			echo "   toolchains/ 下没有版本化包，回退到保底包"
			SELECTED_PKG="$BASELINE_PKG"
		fi
		;;
	baseline)
		echo "== 工具链：强制使用保底包 =="
		SELECTED_PKG="$BASELINE_PKG"
		if [ ! -f "$SELECTED_PKG" ]; then
			echo "缺少保底包: $SELECTED_PKG" >&2
			exit 1
		fi
		echo "   选中: $(basename "$SELECTED_PKG")"
		;;
	latest)
		echo "== 工具链：最新的版本化包 =="
		if [ -d "$TC_LIST_DIR" ] && ls "$TC_LIST_DIR"/*.tar.gz >/dev/null 2>&1; then
			SELECTED_PKG=$(ls -1t "$TC_LIST_DIR"/*.tar.gz | head -1)
			echo "   选中: $(basename "$SELECTED_PKG")"
		else
			echo "   toolchains/ 下没有版本化包，回退到保底包"
			SELECTED_PKG="$BASELINE_PKG"
			if [ ! -f "$SELECTED_PKG" ]; then
				echo "缺少保底包: $SELECTED_PKG" >&2
				exit 1
			fi
		fi
		;;
	build)
		echo "== 工具链：现场编译（约 1 小时）=="
		echo "   Buildroot 版本: $BR_VERSION"
		BUILD_ARGS="--version $BR_VERSION --keep $KEEP"
		if [ "$PUSH" = "0" ]; then
			BUILD_ARGS="$BUILD_ARGS --no-push"
		fi
		if [ -n "$FULL_TC" ]; then
			BUILD_ARGS="$BUILD_ARGS --reuse $FULL_TC"
		fi
		# 编译工具链（脚本自己负责打包、清单、清理、推送）
		# shellcheck disable=SC2086
		BUILD_LOG=$(mktemp)
		if ! sh "$ROOT/scripts/build-toolchain.sh" $BUILD_ARGS 2>&1 | tee "$BUILD_LOG"; then
			echo "工具链编译失败" >&2
			rm -f "$BUILD_LOG"
			exit 1
		fi
		# 从输出里取出产物路径
		SELECTED_PKG=$(sed -n 's/^  工具链包: //p' "$BUILD_LOG" | tail -1)
		rm -f "$BUILD_LOG"
		if [ -z "$SELECTED_PKG" ] || [ ! -f "$SELECTED_PKG" ]; then
			echo "工具链编译完成但未能确定产物路径" >&2
			echo "请检查 toolchains/ 目录" >&2
			exit 1
		fi
		echo "   产物: $SELECTED_PKG"
		;;
	gen)
		echo "== 工具链：从本地完整工具链提取精简包 =="
		DEST="$TC_LIST_DIR/tc-extract-$(date +%Y%m%d-%H%M%S).tar.gz"
		mkdir -p "$TC_LIST_DIR"
		if [ -n "$FULL_TC" ]; then
			sh "$ROOT/scripts/pack-toolchain.sh" "$FULL_TC" "$DEST"
		else
			sh "$ROOT/scripts/pack-toolchain.sh" "" "$DEST"
		fi
		SELECTED_PKG="$DEST"
		;;
	list)
		list_toolchains
		exit 0
		;;
	*)
		# 含 / 视为路径
		case "$TOOLCHAIN" in
		*/*)
			echo "== 工具链：本地路径 =="
			SELECTED_PKG=$TOOLCHAIN
			;;
		*)
			# 按名称匹配。查找顺序：
			#   1. 仓库根目录（保底包 toolchain.tar.gz 在这里）
			#   2. toolchains/ 下的版本化包
			# 这样 `--toolchain toolchain.tar.gz` 与
			# `--toolchain tc-gcc14.4.0-...` 都能用。
			echo "== 工具链：按名称匹配 =="
			MATCHES=""
			if [ -f "$ROOT/$TOOLCHAIN" ]; then
				MATCHES="$ROOT/$TOOLCHAIN"
			elif [ -d "$ROOT/toolchain" ] && [ -f "$ROOT/toolchain/$TOOLCHAIN" ]; then
				MATCHES="$ROOT/toolchain/$TOOLCHAIN"
			else
				if [ -d "$TC_LIST_DIR" ]; then
					MATCHES=$(ls -1 "$TC_LIST_DIR"/*.tar.gz 2>/dev/null | grep -F "$TOOLCHAIN" || true)
				fi
				# 也允许带 .tar.gz 后缀的完整名在根目录
				if [ -z "$MATCHES" ] && [ -f "$ROOT/$TOOLCHAIN.tar.gz" ]; then
					MATCHES="$ROOT/$TOOLCHAIN.tar.gz"
				fi
			fi
			if [ -z "$MATCHES" ]; then
				echo "未找到匹配的工具链包: $TOOLCHAIN" >&2
				echo "可用列表：" >&2
				[ -f "$BASELINE_PKG" ] && echo "  保底包: toolchain.tar.gz" >&2
				ls -1 "$TC_LIST_DIR"/*.tar.gz 2>/dev/null >&2 || echo "  toolchains/: (空)" >&2
				exit 1
			fi
			MATCH_COUNT=$(printf '%s\n' "$MATCHES" | wc -l)
			if [ "$MATCH_COUNT" -gt 1 ]; then
				echo "匹配到多个包，请指定更精确的名称：" >&2
				printf '%s\n' "$MATCHES" >&2
				exit 1
			fi
			SELECTED_PKG=$MATCHES
			echo "   选中: $SELECTED_PKG"
			;;
		esac
		if [ ! -f "$SELECTED_PKG" ]; then
			echo "工具链包不存在: $SELECTED_PKG" >&2
			exit 1
		fi
		;;
	esac

	# 统一转绝对路径：后续会 cd 到别处解压，相对路径会失效
	case "$SELECTED_PKG" in
	/*) : ;;
	*) SELECTED_PKG="$ROOT/$SELECTED_PKG" ;;
	esac
}

# ------------------------------------------------------------------ 解压 --
extract_toolchain() {
	echo "解压工具链到 $TC_DIR ..."
	rm -rf "$TC_DIR"
	mkdir -p "$TC_DIR"
	tar xzf "$SELECTED_PKG" -C "$TC_DIR"
	# Windows 打包/检出会丢失执行位，统一补回。
	# 注意要把 toolchain-wrapper 与 *.br_real 也覆盖到：新版 Buildroot 的
	# <prefix>-gcc 是个壳，真正执行的是这两个，缺执行位会报 Permission denied。
	find "$TC_DIR" -type f \( -name '*-gcc' -o -name '*-gcc.br_real' \
		-o -name 'toolchain-wrapper' -o -name '*.br_real' -o -name '*.sh' \) \
		-exec chmod +x {} \; 2>/dev/null || true
	chmod -R +x "$TC_DIR/toolchain/host/usr/bin" 2>/dev/null || true

	if [ ! -x "$TC_DIR/toolchain/host/usr/bin/arm-buildroot-linux-uclibcgnueabi-gcc" ]; then
		echo "解压后找不到 gcc driver：$TC_DIR/toolchain/host/usr/bin/" >&2
		find "$TC_DIR" -maxdepth 4 -type d | head -20 >&2
		exit 1
	fi
	# 若是 wrapper 机制，确认 .br_real 与 toolchain-wrapper 都在
	if [ -f "$TC_DIR/toolchain/host/usr/bin/toolchain-wrapper" ]; then
		if [ ! -e "$TC_DIR/toolchain/host/usr/bin/arm-buildroot-linux-uclibcgnueabi-gcc.br_real" ]; then
			echo "工具链不完整：有 toolchain-wrapper 但缺少 gcc.br_real" >&2
			echo "该包可能由旧版打包脚本生成，请重新生成：" >&2
			echo "  sh build.sh --toolchain build" >&2
			exit 1
		fi
		echo "已确认 wrapper 机制所需文件齐全（toolchain-wrapper + gcc.br_real）"
	fi
	echo "工具链就绪: $TC_DIR/toolchain"
}

# ------------------------------------------------------------------ 依赖检查 --
check_cross_frontend() {
	if command -v arm-linux-gnueabi-gcc >/dev/null 2>&1; then
		return 0
	fi
	cat >&2 <<'EOF'
警告: 未找到 arm-linux-gnueabi-gcc（apt 交叉编译前端）。

make.sh 会退回使用工具链自带的 gcc，但旧版 SDK（4.9.3）的 cc1 依赖
libmpfr.so.4，Ubuntu 22.04+ 已不再提供该包，编译会失败。

安装前端：
  Debian/Ubuntu: sudo apt-get install -y gcc-arm-linux-gnueabi
EOF
	exit 1
}

# --------------------------------------------------------------------- 编译 --
build_arm() {
	check_cross_frontend
	echo
	echo "== 交叉编译 ARM =="
	ALICE_TOOLCHAIN="$TC_DIR/toolchain" sh "$ROOT/make.sh" arm
	echo
	echo "产物: $ROOT/output/smswebhook"
}

build_host() {
	echo
	echo "== 编译主机测试版 =="
	sh "$ROOT/make.sh" host
	echo
	echo "产物: $ROOT/output/smswebhook-host"
}

# ------------------------------------------------------------------- 主流程 --
case "$MODE" in
host)
	build_host
	;;
all)
	resolve_toolchain
	if [ -n "$PACK_ONLY" ]; then
		echo "仅生成工具链包，跳过编译。"
		exit 0
	fi
	extract_toolchain
	build_host
	build_arm
	;;
arm|*)
	resolve_toolchain
	if [ -n "$PACK_ONLY" ]; then
		echo "仅生成工具链包，跳过编译。"
		exit 0
	fi
	extract_toolchain
	build_arm
	;;
esac

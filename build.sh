#!/bin/sh
# smswebhook 构建入口。
#
# 用法：
#   sh build.sh                  # 默认：用仓库里的 toolchain.tar.gz 编译 ARM
#   sh build.sh --with-repo-tc   # 同上（显式）
#   sh build.sh --gen-toolchain  # 从本地已有的完整工具链提取精简包，再编译
#   sh build.sh --from-source    # 从 Buildroot 源码现编工具链，再编译（约 1 小时）
#   sh build.sh host             # 编译主机测试版（x86_64，用于本地跑测试）
#   sh build.sh all              # 主机版 + ARM 版
#
# 工具链获取的三种模式：
#   --with-repo-tc   直接使用已入库的 ./toolchain.tar.gz（CI 默认走这条，最快）
#   --gen-toolchain  从"本地已有的完整 Buildroot 工具链"提取最小集并打包
#                    （见 scripts/pack-toolchain.sh）
#   --from-source    从 Buildroot 源码真正编译 soft-float + uClibc 工具链
#                    （见 scripts/build-toolchain.sh；设备是 ARMv7-A + soft-float
#                      ABI，没有官方预编译分发包，只能用这条自行构建）
#
# 无论哪种模式，最终都解压到 .toolchain/，再交给 make.sh 编译。
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
MODE=arm
TC_MODE=repo
TARBALL="$ROOT/toolchain.tar.gz"
TC_DIR="$ROOT/.toolchain"
FULL_TC=""
BR_VERSION=2026.08.2

usage() {
	cat <<'EOF'
用法: sh build.sh [选项] [目标]

目标:
  arm          交叉编译 ARM 版（默认）→ output/smswebhook
  host         编译主机测试版 → output/smswebhook-host
  all          两者都编

工具链选项:
  --with-repo-tc    使用仓库内的 toolchain.tar.gz（默认，最快）
  --gen-toolchain   从本地已有的完整工具链提取精简包
  --from-source     从 Buildroot 源码现编工具链（约 1 小时，最可靠）
  --pack-only       只生成 toolchain.tar.gz，不编译
  --tc-dir <路径>   指定本地完整工具链目录（配合 --gen-toolchain）
  --tarball <路径>  指定 toolchain.tar.gz 路径
  --br-version <v>  Buildroot 版本（配合 --from-source，默认 2026.08.2）

说明:
  设备是 ARMv7-A + soft-float ABI + uClibc，而公开的预编译工具链
  （如 Bootlin armv7-eabihf）都是 hard-float，ABI 不兼容。
  因此本仓库自带 toolchain.tar.gz；需要重建时用 --from-source。

示例:
  sh build.sh                              # 用仓库自带包编译
  sh build.sh --from-source arm            # 从源码编工具链再编译
  sh build.sh --gen-toolchain --tc-dir /path/to/full/toolchain
  sh build.sh all
EOF
}

while [ $# -gt 0 ]; do
	case "$1" in
	arm|host|all)
		MODE=$1
		shift
		;;
	--with-repo-tc)
		TC_MODE=repo
		shift
		;;
	--gen-toolchain)
		TC_MODE=gen
		shift
		;;
	--from-source)
		TC_MODE=source
		shift
		;;
	--pack-only)
		# --from-source --pack-only 表示"只编工具链，不编程序"
		PACK_ONLY=1
		if [ "$TC_MODE" != "source" ]; then
			TC_MODE=gen
		fi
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
	--tarball)
		TARBALL=$2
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

# ------------------------------------------------------------------ 准备工具链 --
prepare_toolchain() {
	if [ "$TC_MODE" = "source" ]; then
		echo "== 模式：从 Buildroot 源码现编工具链（约 1 小时）=="
		echo "   Buildroot 版本: $BR_VERSION"
		if [ -n "$FULL_TC" ]; then
			# 允许复用已下载/已编译的 Buildroot 目录
			echo "   复用已有 Buildroot 工作目录: $FULL_TC"
			BR_WORK=$FULL_TC sh "$ROOT/scripts/build-toolchain.sh" \
				"$BR_VERSION" "$TARBALL"
		else
			sh "$ROOT/scripts/build-toolchain.sh" "$BR_VERSION" "$TARBALL"
		fi
	elif [ "$TC_MODE" = "gen" ]; then
		echo "== 模式：从本地完整工具链生成 toolchain.tar.gz =="
		if [ -n "$FULL_TC" ]; then
			sh "$ROOT/scripts/pack-toolchain.sh" "$FULL_TC" "$TARBALL"
		else
			sh "$ROOT/scripts/pack-toolchain.sh" "" "$TARBALL"
		fi
	elif [ "$TC_MODE" = "repo" ]; then
		echo "== 模式：使用仓库内 toolchain.tar.gz =="
		if [ ! -f "$TARBALL" ]; then
			echo "缺少 $TARBALL" >&2
			echo "先执行以下之一：" >&2
			echo "  sh build.sh --from-source      # 从 Buildroot 源码现编（约 1 小时）" >&2
			echo "  sh build.sh --gen-toolchain --tc-dir /path/to/full/toolchain" >&2
			exit 1
		fi
	fi

	if [ -n "${PACK_ONLY:-}" ]; then
		echo "仅打包，跳过编译。"
		return 0
	fi

	echo "解压工具链到 $TC_DIR ..."
	rm -rf "$TC_DIR"
	mkdir -p "$TC_DIR"
	tar xzf "$TARBALL" -C "$TC_DIR"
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
	GCC_BIN="$TC_DIR/toolchain/host/usr/bin/arm-buildroot-linux-uclibcgnueabi-gcc"
	if [ -f "$TC_DIR/toolchain/host/usr/bin/toolchain-wrapper" ]; then
		if [ ! -e "$TC_DIR/toolchain/host/usr/bin/arm-buildroot-linux-uclibcgnueabi-gcc.br_real" ]; then
			echo "工具链不完整：有 toolchain-wrapper 但缺少 gcc.br_real" >&2
			echo "该包可能由旧版打包脚本生成，请用 --from-source 重新生成：" >&2
			echo "  sh build.sh --from-source" >&2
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

make.sh 会退回使用工具链自带的 gcc 4.9.3，但它的 cc1 依赖 libmpfr.so.4，
Ubuntu 22.04+ 已不再提供该包，编译会失败。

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

case "$MODE" in
host)
	build_host
	;;
all)
	prepare_toolchain
	build_host
	build_arm
	;;
arm|*)
	prepare_toolchain
	[ -n "${PACK_ONLY:-}" ] && exit 0
	build_arm
	;;
esac

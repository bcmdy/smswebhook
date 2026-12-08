#!/bin/sh
# 从完整 Buildroot 工具链里提取「编译所需的最小集合」，打包成 toolchain.tar.gz。
#
# 为什么只打子集：完整工具链 121.8 MB / 7509 文件，但编译本项目真正用到的
# 只有三部分——sysroot（头文件 + libc.a + crt*.o）、libgcc.a、以及一个仅用于
# `-print-sysroot` / `-print-libgcc-file-name` 的 gcc driver。其余（cc1、cc1plus、
# binutils、gdb、share 等）都不需要，因为编译前端由宿主 apt 的
# arm-linux-gnueabi-gcc 承担（见 make.sh 的 CC 选择逻辑）。
#
# 用法：
#   sh scripts/pack-toolchain.sh [源工具链目录] [输出文件]
# 默认：
#   源 = ./toolchain 或 ../alice-pusher-bot-zxic/toolchain
#   输出 = ./toolchain.tar.gz
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
SRC=${1:-}
OUT=${2:-$ROOT/toolchain.tar.gz}

if [ -z "$SRC" ]; then
	for candidate in \
		"$ROOT/toolchain" \
		"$ROOT/../alice-pusher-bot-zxic/toolchain" \
		"$ROOT/../alice-pusher-bot-zxic-main/toolchain"; do
		if [ -x "$candidate/host/usr/bin/arm-buildroot-linux-uclibcgnueabi-gcc" ]; then
			SRC=$candidate
			break
		fi
	done
fi

if [ -z "$SRC" ] || [ ! -d "$SRC" ]; then
	echo "找不到源工具链。请显式指定：" >&2
	echo "  sh scripts/pack-toolchain.sh /path/to/toolchain" >&2
	exit 1
fi

SRC=$(CDPATH= cd -- "$SRC" && pwd)
PREFIX=arm-buildroot-linux-uclibcgnueabi
GCC_DRIVER="$SRC/host/usr/bin/$PREFIX-gcc"
SYSROOT="$SRC/host/usr/$PREFIX/sysroot"

echo "源工具链: $SRC"

for need in "$GCC_DRIVER" "$SYSROOT/usr/lib/libc.a"; do
	if [ ! -e "$need" ]; then
		echo "工具链不完整，缺少: $need" >&2
		exit 1
	fi
done

# libgcc 目录（版本号不写死）
LIBGCC_DIR=$(find "$SRC/host/usr/lib/gcc/$PREFIX" -maxdepth 1 -mindepth 1 -type d | head -1)
if [ -z "$LIBGCC_DIR" ] || [ ! -f "$LIBGCC_DIR/libgcc.a" ]; then
	echo "找不到 libgcc.a（在 $SRC/host/usr/lib/gcc/$PREFIX 下）" >&2
	exit 1
fi

STAGE=$(mktemp -d)
trap 'rm -rf "$STAGE"' EXIT
DEST="$STAGE/toolchain"
mkdir -p "$DEST/host/usr/bin"
mkdir -p "$DEST/host/usr/lib/gcc/$PREFIX"
mkdir -p "$DEST/host/usr/$PREFIX"

echo "收集 gcc driver（仅用于查询 sysroot/libgcc 路径）..."
cp "$GCC_DRIVER" "$DEST/host/usr/bin/"

echo "收集 libgcc.a 与 crtbegin/crtend..."
mkdir -p "$DEST/host/usr/lib/gcc/$PREFIX/$(basename "$LIBGCC_DIR")"
cp -a "$LIBGCC_DIR/libgcc.a" "$DEST/host/usr/lib/gcc/$PREFIX/$(basename "$LIBGCC_DIR")/"
for f in crtbegin.o crtbeginS.o crtbeginT.o crtend.o crtendS.o libgcov.a; do
	[ -f "$LIBGCC_DIR/$f" ] && \
		cp -a "$LIBGCC_DIR/$f" "$DEST/host/usr/lib/gcc/$PREFIX/$(basename "$LIBGCC_DIR")/"
done

echo "收集 sysroot（剔除 usr/share、bin 等编译无关内容）..."
mkdir -p "$DEST/host/usr/$PREFIX/sysroot"
for sub in lib usr/lib usr/include; do
	if [ -d "$SYSROOT/$sub" ]; then
		mkdir -p "$DEST/host/usr/$PREFIX/sysroot/$(dirname "$sub")"
		cp -a "$SYSROOT/$sub" "$DEST/host/usr/$PREFIX/sysroot/$(dirname "$sub")/"
	fi
done
# 某些工具链把 crt1.o 放在 sysroot/usr/lib，上面已包含；这里补 lib32（若有）
[ -d "$SYSROOT/lib32" ] && cp -a "$SYSROOT/lib32" "$DEST/host/usr/$PREFIX/sysroot/"

echo "打包 -> $OUT"
tar czf "$OUT" -C "$STAGE" toolchain

echo
echo "完成：$OUT"
echo "  大小: $(du -h "$OUT" | cut -f1)"
echo "  原始工具链: $(du -sh "$SRC" | cut -f1)"
echo
echo "内容概览："
tar tzf "$OUT" | awk -F/ '{print $1"/"$2"/"$3}' | sort -u | head -20

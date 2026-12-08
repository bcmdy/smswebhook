#!/bin/sh
# 从 Buildroot 源码现编 soft-float / uClibc-ng 工具链，并提取精简包。
#
# 为什么需要它：目标设备是 ARMv7-A + soft-float ABI + uClibc，而 Bootlin 等
# 公开预编译工具链只有 armv7-eabihf（hard-float），与设备 ABI 不兼容；
# 这套组合没有官方成品分发包，只能自己从源码构建。
#
# 用法：
#   sh scripts/build-toolchain.sh [buildroot版本] [输出文件]
#   默认版本 2026.08.2，默认输出 ./toolchain.tar.gz
#
# 依赖：make、gcc、g++、bison、flex、bc、wget/curl、tar、cpio、rsync、
#       python3、perl、unzip、file（Debian/Ubuntu 见 .devcontainer）
#
# 产物：toolchain.tar.gz，可直接被 build.sh 使用（结构与 pack-toolchain.sh 一致）
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
BR_VERSION=${1:-2026.08.2}
OUT=${2:-$ROOT/toolchain.tar.gz}
DEFCONFIG="$ROOT/.github/buildroot/smswebhook_toolchain_defconfig"

WORK=${WORK:-$ROOT/.buildroot}
SRC="$WORK/buildroot-$BR_VERSION"

for need in make gcc g++ bison flex bc tar cpio python3 perl file; do
	if ! command -v "$need" >/dev/null 2>&1; then
		echo "缺少依赖: $need" >&2
		echo "  Debian/Ubuntu: sudo apt-get install -y build-essential bison flex bc \\" >&2
		echo "    libncurses-dev python3 perl cpio rsync unzip file wget" >&2
		exit 1
	fi
done
if [ ! -f "$DEFCONFIG" ]; then
	echo "缺少 defconfig: $DEFCONFIG" >&2
	exit 1
fi

mkdir -p "$WORK"

# ------------------------------------------------------------- 取源码 --
if [ ! -d "$SRC" ]; then
	echo "== 下载 Buildroot $BR_VERSION =="
	URL="https://buildroot.org/downloads/buildroot-$BR_VERSION.tar.gz"
	# 优先 buildroot.org，失败再走 GitHub 归档
	if command -v curl >/dev/null 2>&1; then
		curl -fL --retry 3 --retry-delay 3 -o "$WORK/br.tar.gz" "$URL" || \
		curl -fL --retry 3 -o "$WORK/br.tar.gz" \
			"https://github.com/buildroot/buildroot/archive/refs/tags/$BR_VERSION.tar.gz"
	else
		wget -O "$WORK/br.tar.gz" "$URL" || \
		wget -O "$WORK/br.tar.gz" \
			"https://github.com/buildroot/buildroot/archive/refs/tags/$BR_VERSION.tar.gz"
	fi
	echo "解压..."
	pipeless_tar() { tar xzf "$WORK/br.tar.gz" -C "$WORK"; }
	pipeless_tar
	# buildroot.org 的包解压为 buildroot-<ver>；GitHub 归档为 buildroot-<ver>
	if [ ! -d "$SRC" ]; then
		echo "解压后找不到 $SRC，实际内容：" >&2
		ls -1 "$WORK" >&2
		exit 1
	fi
else
	echo "== 复用已有源码 $SRC =="
fi

# ------------------------------------------------------------- 配置 --
echo "== 应用 defconfig =="
cp -f "$DEFCONFIG" "$SRC/.config"
cd "$SRC"
make olddefconfig

# 显式确认关键项，防止符号名变更导致静默落到 hard-float
echo "== 校验关键配置 =="
check_cfg() {
	if grep -qx "$1" .config; then
		echo "  OK   $1"
	else
		echo "  FAIL $1 未生效（符号名可能已变更）" >&2
		exit 1
	fi
}
check_cfg "BR2_ARM_EABI=y"
check_cfg "BR2_ARM_SOFT_FLOAT=y"
check_cfg "BR2_TOOLCHAIN_BUILDROOT_UCLIBC=y"
if grep -qx "BR2_ARM_EABIHF=y" .config; then
	echo "  FAIL 出现 BR2_ARM_EABIHF=y，配置成了 hard-float" >&2
	exit 1
fi

# ------------------------------------------------------------- 编译 --
echo "== 编译工具链（首次通常 40~90 分钟）=="
make toolchain

# ------------------------------------------------------------- 校验 ABI --
HOST_DIR="$SRC/output/host"
TC_CC="$HOST_DIR/bin/arm-buildroot-linux-uclibcgnueabi-gcc"
if [ ! -x "$TC_CC" ]; then
	echo "编译结束但找不到编译器: $TC_CC" >&2
	exit 1
fi

echo "== 用新工具链试编一个程序，确认 ABI =="
TMPD=$(mktemp -d)
TMP_TAR=""
cleanup_tmp() {
	rm -rf "$TMPD"
	[ -n "$TMP_TAR" ] && rm -f "$TMP_TAR"
}
trap cleanup_tmp EXIT

printf '#include <stdio.h>\nint main(void){printf("ok\\n");return 0;}\n' > "$TMPD/t.c"
if ! "$TC_CC" -static "$TMPD/t.c" -o "$TMPD/t"; then
	echo "  FAIL 新工具链无法编译最基本的程序" >&2
	exit 1
fi
if [ ! -f "$TMPD/t" ]; then
	echo "  FAIL 编译命令返回成功但没有产物" >&2
	exit 1
fi

READELF="$HOST_DIR/bin/arm-buildroot-linux-uclibcgnueabi-readelf"
if [ ! -x "$READELF" ]; then
	READELF=$(command -v arm-linux-gnueabi-readelf || command -v readelf)
fi

FLAGS=$("$READELF" -h "$TMPD/t" 2>/dev/null | sed -n 's/.*Flags: *//p' | head -1)
echo "  生成物 ELF flags: $FLAGS"
case "$FLAGS" in
*soft-float*)
	echo "  OK   soft-float ABI"
	;;
*)
	echo "  FAIL 期望 soft-float ABI，实际为: ${FLAGS:-<空>}" >&2
	echo "  说明 defconfig 未生效，编出来的是错 ABI 的工具链" >&2
	exit 1
	;;
esac

# 顺带确认动态链接器名与设备一致（uClibc 是 ld-uClibc.so.0）
INTERP=$("$READELF" -l "$TMPD/t" 2>/dev/null | grep -o 'ld-uClibc[^]]*' | head -1 || true)
echo "  参考：sysroot 里的解释器 = ${INTERP:-静态链接，无 PT_INTERP}"

# ------------------------------------------------------------- 打包 --
echo "== 提取精简包 =="
# 把 Buildroot 输出整理成 pack-toolchain.sh 认识的布局：
#   <root>/host/usr/bin/<prefix>-gcc
#   <root>/host/usr/lib/gcc/<prefix>/<ver>/libgcc.a
#   <root>/host/usr/<prefix>/sysroot/
STAGE="$WORK/stage"
rm -rf "$STAGE"
mkdir -p "$STAGE"

# Buildroot 的 output/host/bin 已含前缀软链；sysroot 在 output/host/<tuple>/sysroot
TUPLE=arm-buildroot-linux-uclibcgnueabi
if [ -d "$HOST_DIR/$TUPLE/sysroot" ]; then
	SYSROOT_SRC="$HOST_DIR/$TUPLE/sysroot"
elif [ -d "$HOST_DIR/arm-buildroot-linux-uclibcgnueabi/sysroot" ]; then
	SYSROOT_SRC="$HOST_DIR/arm-buildroot-linux-uclibcgnueabi/sysroot"
else
	SYSROOT_SRC=$("$TC_CC" -print-sysroot)
fi
echo "  源 sysroot: $SYSROOT_SRC"

mkdir -p "$STAGE/host/usr/bin"
mkdir -p "$STAGE/host/usr/lib/gcc/$TUPLE"
mkdir -p "$STAGE/host/usr/$TUPLE"

cp -f "$TC_CC" "$STAGE/host/usr/bin/"

LIBGCC_DIR=$(dirname -- "$("$TC_CC" -print-libgcc-file-name)")
LIBGCC_VER=$(basename "$LIBGCC_DIR")
echo "  源 libgcc: $LIBGCC_DIR (ver=$LIBGCC_VER)"
mkdir -p "$STAGE/host/usr/lib/gcc/$TUPLE/$LIBGCC_VER"
cp -f "$LIBGCC_DIR/libgcc.a" "$STAGE/host/usr/lib/gcc/$TUPLE/$LIBGCC_VER/"
for f in crtbegin.o crtbeginS.o crtbeginT.o crtend.o crtendS.o libgcov.a; do
	[ -f "$LIBGCC_DIR/$f" ] && \
		cp -f "$LIBGCC_DIR/$f" "$STAGE/host/usr/lib/gcc/$TUPLE/$LIBGCC_VER/"
done

echo "  复制 sysroot（只取 lib / usr/lib / usr/include）..."
mkdir -p "$STAGE/host/usr/$TUPLE/sysroot/usr"
for sub in lib usr/lib usr/include; do
	if [ -d "$SYSROOT_SRC/$sub" ]; then
		mkdir -p "$STAGE/host/usr/$TUPLE/sysroot/$(dirname "$sub")"
		cp -a "$SYSROOT_SRC/$sub" "$STAGE/host/usr/$TUPLE/sysroot/$(dirname "$sub")/"
	fi
done

echo "== 整理包结构 =="
# pack-toolchain.sh 产出的包根目录是 toolchain/，这里保持一致
STAGE2="$WORK/stage2"
rm -rf "$STAGE2"
mkdir -p "$STAGE2/toolchain"
mv "$STAGE/host" "$STAGE2/toolchain/"

echo "== 打包 -> $OUT =="
TMP_TAR="$OUT.tmp.$$"
tar czf "$TMP_TAR" -C "$STAGE2" toolchain
mv -f "$TMP_TAR" "$OUT"
TMP_TAR=""

echo "  包内文件数: $(tar tzf "$OUT" | wc -l)"
ls -lh "$OUT"
echo "== 完成 =="

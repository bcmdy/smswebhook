#!/bin/sh
# 从 Buildroot 源码现编 soft-float / uClibc-ng 工具链，版本化打包并可自动推送。
#
# 为什么需要它：目标设备是 ARMv7-A + soft-float ABI + uClibc，而 Bootlin 等
# 公开预编译工具链只有 armv7-eabihf（hard-float），与设备 ABI 不兼容；
# 这套组合没有官方成品分发包，只能自己从源码构建。
#
# 用法：
#   sh scripts/build-toolchain.sh [选项]
#
# 选项：
#   --version <v>     Buildroot 版本。默认 latest = 自动探测最新正式版
#                     （只认 YYYY.MM 或 YYYY.MM.N，排除 -rc 预发布）。
#                     也可指定具体版本，如 --version 2026.11
#   --out <路径>      指定输出包路径（默认 toolchains/tc-gcc<ver>-<时间戳>.tar.gz）
#   --keep <n>        版本化包保留份数（默认 3）
#   --no-push         编译完不提交推送（默认会推送）
#   --no-prune        不清理旧包
#   --reuse <目录>    复用已有 Buildroot 工作目录（配合缓存）
#
# 产物：toolchains/tc-gcc<gcc版本>-<YYYYMMDD>-<HHMMSS>.tar.gz
#   并更新 toolchains/manifest.txt，必要时清理旧版本。
#
# 安全边界（重要）：
#   · 只写 toolchains/ 下的新包与 manifest.txt
#   · 绝不删除或覆盖仓库根目录的保底包 toolchain.tar.gz
#   · git 只 add 上述路径
#
# 依赖：make、gcc、g++、bison、flex、bc、wget/curl、tar、cpio、rsync、
#       python3、perl、unzip、file（Debian/Ubuntu 见 .devcontainer）
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
DEFCONFIG="$ROOT/.github/buildroot/smswebhook_toolchain_defconfig"

BR_VERSION=latest
OUT=""
KEEP=${TC_KEEP:-3}
DO_PUSH=1
DO_PRUNE=1
REUSE_WORK=""

while [ $# -gt 0 ]; do
	case "$1" in
	--version)   BR_VERSION=$2; shift 2 ;;
	--out)       OUT=$2; shift 2 ;;
	--keep)      KEEP=$2; shift 2 ;;
	--no-push)   DO_PUSH=0; shift ;;
	--no-prune)  DO_PRUNE=0; shift ;;
	--reuse)     REUSE_WORK=$2; shift 2 ;;
	-h|--help)
		sed -n '3,30p' "$0" | sed 's/^# \{0,1\}//'
		exit 0
		;;
	*)
		# 兼容旧用法：第一个位置参数当 Buildroot 版本，第二个当输出路径
		if [ "$BR_VERSION" = "latest" ]; then
			BR_VERSION=$1
		elif [ -z "$OUT" ]; then
			OUT=$1
		else
			echo "未知参数: $1" >&2
			exit 1
		fi
		shift
		;;
	esac
done

TC_LIST_DIR="$ROOT/toolchains"
MANIFEST="$TC_LIST_DIR/manifest.txt"

# ------------------------------------------------------- 解析 Buildroot 版本 --
# 支持 BR_VERSION=latest 或空，自动探测最新正式版。
# 只认形如 YYYY.MM 或 YYYY.MM.N 的正式 tag，排除 -rc 预发布。
resolve_latest_buildroot() {
	# 优先 git ls-remote（快、无需下载）；失败再退回 buildroot.org 目录列表
	if command -v git >/dev/null 2>&1; then
		TAGS=$(git ls-remote --tags --refs \
			https://github.com/buildroot/buildroot.git 2>/dev/null \
			| sed 's|.*refs/tags/||' \
			| grep -E '^[0-9]{4}\.[0-9]{2}(\.[0-9]+)?$' || true)
		if [ -n "$TAGS" ]; then
			# 按版本号排序取最大（sort -V 是 GNU 扩展，不可用时退回 sort -t. -k）
			BEST=$(printf '%s\n' "$TAGS" | sort -V 2>/dev/null | tail -1 || true)
			if [ -z "$BEST" ]; then
				BEST=$(printf '%s\n' "$TAGS" | sort -t. -k1,1n -k2,2n -k3,3n | tail -1)
			fi
			if [ -n "$BEST" ]; then
				printf '%s\n' "$BEST"
				return 0
			fi
		fi
	fi
	# 兜底：解析下载目录页
	if command -v curl >/dev/null 2>&1; then
		BEST=$(curl -fsSL --connect-timeout 15 --max-time 60 \
			https://buildroot.org/downloads/ 2>/dev/null \
			| sed -n 's/.*buildroot-\([0-9][0-9.]*\)\.tar\.gz.*/\1/p' \
			| grep -E '^[0-9]{4}\.[0-9]{2}(\.[0-9]+)?$' \
			| sort -V 2>/dev/null | tail -1 || true)
		if [ -n "$BEST" ]; then
			printf '%s\n' "$BEST"
			return 0
		fi
	fi
	return 1
}

case "$BR_VERSION" in
""|latest)
	echo "== 探测最新 Buildroot 正式版 =="
	if ! RESOLVED=$(resolve_latest_buildroot); then
		echo "无法自动探测最新版本，请用 --version 指定，例如：" >&2
		echo "  --version 2026.11" >&2
		exit 1
	fi
	BR_VERSION=$RESOLVED
	echo "   最新正式版: $BR_VERSION"
	;;
esac

# 把最终采用的版本写到文件，供 CI 读取。
# 因为输入可能是 latest，实际版本只有脚本内部才知道；
# workflow 里拼 Buildroot 目录路径、缓存 key 等都需要真实版本号。
if [ -n "${BR_VERSION_OUT:-}" ]; then
	printf '%s\n' "$BR_VERSION" > "$BR_VERSION_OUT"
fi
echo "   最终 Buildroot 版本: $BR_VERSION"

# 保底包：仓库根目录的 toolchain.tar.gz，任何情况下都不动它
BASELINE_PKG="$ROOT/toolchain.tar.gz"

WORK=${WORK:-${REUSE_WORK:-$ROOT/.buildroot}}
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

mkdir -p "$WORK" "$TC_LIST_DIR"

# ------------------------------------------------------------- 取源码 --
# 依次尝试多个来源，每个都带超时，避免某站点慢导致无限期挂住。
fetch_buildroot() {
	# 方式 1：官方 tarball
	if command -v curl >/dev/null 2>&1; then
		echo "  尝试 buildroot.org tarball..."
		if curl -fL --connect-timeout 20 --max-time 900 --retry 2 --retry-delay 3 \
			-o "$WORK/br.tar.gz" \
			"https://buildroot.org/downloads/buildroot-$BR_VERSION.tar.gz"; then
			return 0
		fi
		echo "  尝试 GitHub 归档 tarball..."
		if curl -fL --connect-timeout 20 --max-time 900 --retry 2 --retry-delay 3 \
			-o "$WORK/br.tar.gz" \
			"https://github.com/buildroot/buildroot/archive/refs/tags/$BR_VERSION.tar.gz"; then
			return 0
		fi
	else
		echo "  尝试 buildroot.org tarball..."
		if wget -T 30 -t 2 -O "$WORK/br.tar.gz" \
			"https://buildroot.org/downloads/buildroot-$BR_VERSION.tar.gz"; then
			return 0
		fi
		echo "  尝试 GitHub 归档 tarball..."
		if wget -T 30 -t 2 -O "$WORK/br.tar.gz" \
			"https://github.com/buildroot/buildroot/archive/refs/tags/$BR_VERSION.tar.gz"; then
			return 0
		fi
	fi

	# 方式 2：git clone（tarball 都失败时兜底；只取需要的 tag，节省带宽）
	if command -v git >/dev/null 2>&1; then
		echo "  tarball 均失败，尝试 git clone（--depth 1）..."
		rm -rf "$WORK/br-git"
		if git clone --depth 1 --branch "$BR_VERSION" \
			https://github.com/buildroot/buildroot.git "$WORK/br-git"; then
			mv "$WORK/br-git" "$SRC"
			return 0
		fi
	fi
	return 1
}

# 判断源码树是否可用：必须有 Makefile。
# 不能只看目录是否存在——actions/cache 恢复 output/ 路径时会顺带创建出
# buildroot-<ver>/ 这个父目录，但里面只有 output/，没有源码，
# 于是 make 会报 "No rule to make target 'olddefconfig'"。
src_ready() {
	[ -f "$SRC/Makefile" ] && [ -d "$SRC/package" ]
}

if src_ready; then
	echo "== 复用已有源码 $SRC =="
else
	# 目录存在但不完整（多为缓存留下的空壳），先清掉再下载
	if [ -e "$SRC" ]; then
		echo "== 已有的 $SRC 不完整（无 Makefile），清理后重新下载 =="
		rm -rf "$SRC"
	fi
	echo "== 下载 Buildroot $BR_VERSION =="
	if ! fetch_buildroot; then
		echo "所有下载方式均失败（buildroot.org / GitHub tarball / git clone）" >&2
		exit 1
	fi
	# git 方式已直接得到 $SRC，tarball 方式需要解压
	if [ ! -d "$SRC" ]; then
		echo "解压..."
		tar xzf "$WORK/br.tar.gz" -C "$WORK"
	fi
	if ! src_ready; then
		echo "解压后 $SRC 仍不完整（缺 Makefile），实际内容：" >&2
		ls -1 "$WORK" >&2
		ls -1 "$SRC" 2>/dev/null >&2 || true
		exit 1
	fi
fi

# ------------------------------------------------------------- 复用缓存 --
# 从 CI 缓存恢复 output/ 能省掉重新编译 GCC/binutils/uClibc-ng 的时间。
# 约定：缓存放在 $WORK/../.buildroot-cache/output（由 workflow 准备），
# 这里把它接回 Buildroot 期望的 $SRC/output。
CACHE_OUT="${BR_CACHE_OUT:-$ROOT/.buildroot-cache/output}"
if [ -d "$CACHE_OUT" ] && [ ! -d "$SRC/output" ]; then
	echo "== 从缓存恢复 Buildroot output/ =="
	mkdir -p "$SRC/output"
	if command -v rsync >/dev/null 2>&1; then
		rsync -a "$CACHE_OUT/" "$SRC/output/"
	else
		cp -a "$CACHE_OUT/." "$SRC/output/"
	fi
	echo "  已恢复: $(du -sh "$SRC/output" 2>/dev/null | cut -f1)"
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
# Buildroot 失败时会把原因写进 output/build/<pkg>/ 下的日志，
# 这里捕获失败并把最有用的信息打出来，避免只能靠翻 artifact 猜。
if ! make toolchain; then
	echo "" >&2
	echo "==================== Buildroot 编译失败 ====================" >&2
	echo "-- 失败的包（若有）--" >&2
	for d in "$SRC"/output/build/*/; do
		[ -d "$d" ] || continue
		pkg=$(basename "$d")
		# Buildroot 用 .stamp_* 记录阶段，缺 .stamp_target_installed 说明未完成
		if [ ! -f "$d/.stamp_target_installed" ]; then
			echo "  未完成: $pkg" >&2
			# 打印该包目录下的日志尾部
			for f in "$d"/*.log; do
				[ -f "$f" ] || continue
				echo "  ---- $(basename "$f") 尾部 ----" >&2
				tail -n 40 "$f" >&2 || true
			done
		fi
	done
	echo "-- defconfig 关键项 --" >&2
	grep -E 'BR2_ARM_(EABI|SOFT_FLOAT|EABIHF)|BR2_TOOLCHAIN_BUILDROOT_(UCLIBC|GLIBC)|BR2_GCC_VERSION|BR2_BINUTILS_VERSION' .config >&2 || true
	echo "===========================================================" >&2
	exit 1
fi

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
# 注意：EXIT trap 的返回值会覆盖脚本退出码。最后一条命令若是
# `[ -n "$X" ] && cmd` 这种，X 为空时返回 1，会让整个脚本"假失败"
# （工具链已成功编译却报退出码 1）。因此必须显式 return 0。
cleanup_tmp() {
	rm -rf "$TMPD"
	if [ -n "$TMP_TAR" ]; then
		rm -f "$TMP_TAR"
	fi
	return 0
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

# 注意：新版 Buildroot（GCC 14 起）的 <prefix>-gcc 不是真实二进制，
# 而是一个 wrapper 机制：
#   host/bin/<prefix>-gcc        → 壳，转发给 toolchain-wrapper
#   host/bin/toolchain-wrapper   → 真正做参数处理与 sysroot 注入
#   host/bin/<prefix>-gcc.br_real→ 真正的 gcc 可执行文件
# 编译时 Buildroot 用 -DBR_CROSS_PATH_SUFFIX='".br_real"' 固化此后缀。
# 只复制 <prefix>-gcc 会导致运行时报
#   "arm-buildroot-linux-uclibcgnueabi-gcc.br_real: No such file or directory"
# 因此必须把这一组文件一起带走。
GCC_WRAPPER_OK=0
if [ -f "$HOST_DIR/bin/toolchain-wrapper" ]; then
	GCC_WRAPPER_OK=1
	echo "  检测到工具链使用 wrapper 机制，连同 .br_real 一起打包"
fi

cp -f "$TC_CC" "$STAGE/host/usr/bin/"
if [ "$GCC_WRAPPER_OK" = "1" ]; then
	cp -f "$HOST_DIR/bin/toolchain-wrapper" "$STAGE/host/usr/bin/"
	for f in "$HOST_DIR/bin/$TUPLE"-*.br_real; do
		if [ -e "$f" ]; then
			cp -f "$f" "$STAGE/host/usr/bin/"
		fi
	done
	# 除 gcc 外，实际编译还需要 cc/cpp/ld/as/ar/strip/readelf/objdump 等。
	# 这些都是 host/bin 下的同名工具（部分是指向 gcc 的软链）。
	for tool in cc cpp ld as ar ranlib strip readelf objdump nm objcopy; do
		if [ -e "$HOST_DIR/bin/$TUPLE-$tool" ]; then
			cp -a "$HOST_DIR/bin/$TUPLE-$tool" "$STAGE/host/usr/bin/"
		fi
		if [ -e "$HOST_DIR/bin/$TUPLE-$tool.br_real" ]; then
			cp -a "$HOST_DIR/bin/$TUPLE-$tool.br_real" "$STAGE/host/usr/bin/"
		fi
	done
fi

LIBGCC_DIR=$(dirname -- "$("$TC_CC" -print-libgcc-file-name)")
LIBGCC_VER=$(basename "$LIBGCC_DIR")
echo "  源 libgcc: $LIBGCC_DIR (ver=$LIBGCC_VER)"
mkdir -p "$STAGE/host/usr/lib/gcc/$TUPLE/$LIBGCC_VER"
cp -f "$LIBGCC_DIR/libgcc.a" "$STAGE/host/usr/lib/gcc/$TUPLE/$LIBGCC_VER/"
for f in crtbegin.o crtbeginS.o crtbeginT.o crtend.o crtendS.o libgcov.a; do
	# 用 if 而不是 `[ -f x ] && cp`：后者在文件不存在时返回 1，
	# 作为循环体最后一条命令会被 set -e 判为失败。
	if [ -f "$LIBGCC_DIR/$f" ]; then
		cp -f "$LIBGCC_DIR/$f" "$STAGE/host/usr/lib/gcc/$TUPLE/$LIBGCC_VER/"
	fi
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

# ---------------------------------------------------------- 版本化命名 --
# 形如 tc-gcc14.4.0-20261209-101530.tar.gz，含 gcc 版本便于识别、时间戳保证唯一
GCC_VER=$("$TC_CC" -dumpversion 2>/dev/null || echo unknown)
STAMP=$(date +%Y%m%d-%H%M%S)
if [ -z "$OUT" ]; then
	OUT="$TC_LIST_DIR/tc-gcc${GCC_VER}-${STAMP}.tar.gz"
fi

# 安全边界：绝不覆盖保底包
case "$OUT" in
"$BASELINE_PKG")
	echo "拒绝写入保底包路径: $OUT" >&2
	echo "保底包是仓库根目录的 toolchain.tar.gz，版本化包应放到 toolchains/ 下" >&2
	exit 1
	;;
esac

echo "== 打包 -> $OUT =="
TMP_TAR="$OUT.tmp.$$"
tar czf "$TMP_TAR" -C "$STAGE2" toolchain
mv -f "$TMP_TAR" "$OUT"
TMP_TAR=""

PKG_COUNT=$(tar tzf "$OUT" | wc -l)
echo "  包内文件数: $PKG_COUNT"
ls -lh "$OUT"

# ------------------------------------------------------------- 更新清单 --
# 清单每行：<文件名> <sha256> <创建时间> <gcc版本> <buildroot版本>
echo "== 更新清单 $MANIFEST =="
SHA=$(sha256sum "$OUT" | awk '{print $1}')
BASENAME=$(basename "$OUT")
if [ ! -f "$MANIFEST" ]; then
	{
		echo "# smswebhook 版本化工具链清单"
		echo "# 格式: <文件名> <sha256> <创建时间(UTC)> <gcc版本> <buildroot版本>"
		echo "# 保底包 toolchain.tar.gz 不在此清单内，永不删除"
	} > "$MANIFEST"
fi
printf '%s %s %s %s %s\n' \
	"$BASENAME" "$SHA" "$(date -u +%Y-%m-%dT%H:%M:%SZ)" \
	"$GCC_VER" "$BR_VERSION" >> "$MANIFEST"

# ------------------------------------------------------------- 清理旧包 --
if [ "$DO_PRUNE" = "1" ]; then
	echo "== 清理旧包（保留最近 $KEEP 份）=="
	sh "$ROOT/scripts/prune-toolchains.sh" "$KEEP" "$ROOT" || {
		echo "警告：清理失败，但新包已生成，继续" >&2
	}
fi

# ------------------------------------------------------------- 推送 --
if [ "$DO_PUSH" = "1" ]; then
	echo "== 提交并推送工具链包 =="
	if ! command -v git >/dev/null 2>&1; then
		echo "未找到 git，跳过推送（包已保存在 $OUT）" >&2
	elif [ ! -d "$ROOT/.git" ]; then
		echo "当前不是 git 仓库，跳过推送（包已保存在 $OUT）" >&2
	else
		cd "$ROOT"
		# 只 add 工具链目录，绝不 add 保底包或其它文件
		git add -- "$TC_LIST_DIR" || {
			echo "git add 失败，请手动提交 $TC_LIST_DIR" >&2
		}
		if git diff --cached --quiet -- "$TC_LIST_DIR"; then
			echo "  工具链目录无变化，跳过提交"
		else
			MSG="新增工具链包 $BASENAME

- gcc $GCC_VER / Buildroot $BR_VERSION
- sha256: $SHA
- 包内文件数: $PKG_COUNT
- 保留上限 $KEEP 份，已自动清理更旧版本

保底包 toolchain.tar.gz 未改动。"
			if git commit -q -m "$MSG" -- "$TC_LIST_DIR"; then
				echo "  已提交: $BASENAME"
				if git push -q 2>/dev/null; then
					echo "  已推送到远程"
				else
					echo "  提交成功但推送失败（可能无远程或无权限）" >&2
					echo "  可稍后手动执行: git push" >&2
				fi
			else
				echo "提交失败，包已保存在 $OUT" >&2
			fi
		fi
	fi
else
	echo "== 跳过推送（--no-push）=="
fi

echo ""
echo "== 完成 =="
echo "  工具链包: $OUT"
echo "  sha256:   $SHA"
echo "  gcc 版本: $GCC_VER"
echo ""
echo "用这份工具链编译程序："
echo "  sh build.sh --toolchain $(basename "$OUT") arm"

#!/bin/sh
set -eu

ROOT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
MODE=${1:-arm}
BUILD_DIR="$ROOT_DIR/.build"
OUTPUT_DIR="$ROOT_DIR/output"
SQLITE_DIR="$ROOT_DIR/third_party/sqlite"
BEARSSL_DIR="$ROOT_DIR/third_party/bearssl"
TARGET="$OUTPUT_DIR/smswebhook"

SOURCES="src/main.c src/httpd.c src/config.c src/smsdb.c src/webhook.c src/mail.c src/bearssl_transport.c"

BEARSSL_SOURCES="
src/codec/ccopy.c
src/codec/dec16be.c
src/codec/dec32be.c
src/codec/enc16be.c
src/codec/enc32be.c
src/codec/enc32le.c
src/codec/enc64be.c
src/ec/ec_prime_i31.c
src/ec/ec_secp256r1.c
src/ec/ec_secp384r1.c
src/ec/ec_secp521r1.c
src/ec/ecdsa_atr.c
src/ec/ecdsa_i31_bits.c
src/ec/ecdsa_i31_vrfy_asn1.c
src/ec/ecdsa_i31_vrfy_raw.c
src/hash/ghash_ctmul.c
src/hash/multihash.c
src/hash/sha1.c
src/hash/sha2small.c
src/int/i31_add.c
src/int/i31_bitlen.c
src/int/i31_decmod.c
src/int/i31_decode.c
src/int/i31_encode.c
src/int/i31_fmont.c
src/int/i31_iszero.c
src/int/i31_modpow.c
src/int/i31_modpow2.c
src/int/i31_montmul.c
src/int/i31_muladd.c
src/int/i31_ninv31.c
src/int/i31_rshift.c
src/int/i31_sub.c
src/int/i31_tmont.c
src/int/i32_div32.c
src/mac/hmac.c
src/mac/hmac_ct.c
src/rand/hmac_drbg.c
src/rand/sysrng.c
src/rsa/rsa_i31_pkcs1_vrfy.c
src/rsa/rsa_i31_pub.c
src/rsa/rsa_pkcs1_sig_unpad.c
src/ssl/prf.c
src/ssl/prf_sha256.c
src/ssl/ssl_client.c
src/ssl/ssl_engine.c
src/ssl/ssl_hashes.c
src/ssl/ssl_hs_client.c
src/ssl/ssl_io.c
src/ssl/ssl_rec_cbc.c
src/ssl/ssl_rec_gcm.c
src/symcipher/aes_common.c
src/symcipher/aes_small_cbcdec.c
src/symcipher/aes_small_cbcenc.c
src/symcipher/aes_small_ctr.c
src/symcipher/aes_small_dec.c
src/symcipher/aes_small_enc.c
src/x509/x509_decoder.c
"

SQLITE_DEFS="-DSQLITE_THREADSAFE=0 -DSQLITE_OMIT_LOAD_EXTENSION -DSQLITE_OMIT_DEPRECATED -DSQLITE_DEFAULT_MEMSTATUS=0"

mkdir -p "$BUILD_DIR" "$OUTPUT_DIR"

if [ ! -f "$SQLITE_DIR/sqlite3.c" ]; then
	echo "缺少 third_party/sqlite/sqlite3.c" >&2
	exit 1
fi

if [ "$MODE" = "host" ]; then
	CC=${CC:-gcc}
	CFLAGS="-O2 -std=gnu99 -Wall -I$ROOT_DIR/src -I$SQLITE_DIR -I$BEARSSL_DIR/inc"
	LDFLAGS="-pthread -lm"
	OBJECTS=""
	for source in $SOURCES; do
		object="$BUILD_DIR/host_$(basename "$source" .c).o"
		$CC $CFLAGS -c "$ROOT_DIR/$source" -o "$object"
		OBJECTS="$OBJECTS $object"
	done
	object="$BUILD_DIR/host_sqlite3.o"
	$CC $CFLAGS $SQLITE_DEFS -c "$SQLITE_DIR/sqlite3.c" -o "$object"
	OBJECTS="$OBJECTS $object"
	for source in $BEARSSL_SOURCES; do
		object="$BUILD_DIR/host_bearssl_$(basename "$source" .c).o"
		$CC $CFLAGS -I"$BEARSSL_DIR/src" -c "$BEARSSL_DIR/$source" -o "$object"
		OBJECTS="$OBJECTS $object"
	done
	$CC $OBJECTS -o "$OUTPUT_DIR/smswebhook-host" $LDFLAGS
	echo "已生成主机测试程序: $OUTPUT_DIR/smswebhook-host"
	exit 0
fi

TOOLCHAIN_DIR=${ALICE_TOOLCHAIN:-}
if [ -z "$TOOLCHAIN_DIR" ]; then
	# 查找顺序：.toolchain/（build.sh 解压精简包的位置）→ ./toolchain/（完整工具链）
	for candidate in \
		"$ROOT_DIR/.toolchain/toolchain" \
		"$ROOT_DIR/toolchain"; do
		if [ -x "$candidate/host/usr/bin/arm-buildroot-linux-uclibcgnueabi-gcc" ]; then
			TOOLCHAIN_DIR="$candidate"
			break
		fi
	done
	if [ -z "$TOOLCHAIN_DIR" ]; then
		echo "找不到工具链。推荐直接用构建入口：" >&2
		echo "  sh build.sh arm              # 使用仓库自带 toolchain.tar.gz" >&2
		echo "  sh build.sh --from-source    # 从 Buildroot 源码现编（约 1 小时）" >&2
		echo "也可以显式指定：ALICE_TOOLCHAIN=/path/to/toolchain sh make.sh arm" >&2
		exit 1
	fi
fi
if [ -x "$TOOLCHAIN_DIR/host/usr/bin/arm-buildroot-linux-uclibcgnueabi-gcc" ]; then
	CROSS_BIN="$TOOLCHAIN_DIR/host/usr/bin"
elif [ -x "$TOOLCHAIN_DIR/arm-buildroot-linux-uclibcgnueabi-gcc" ]; then
	# 允许 ALICE_TOOLCHAIN 直接指向 host/usr/bin
	CROSS_BIN="$TOOLCHAIN_DIR"
else
	echo "找不到目标 SDK 编译器: $TOOLCHAIN_DIR" >&2
	echo "可设置 ALICE_TOOLCHAIN 指向包含 host/usr/bin 的 buildroot 输出目录" >&2
	exit 1
fi
CROSS_PREFIX="$CROSS_BIN/arm-buildroot-linux-uclibcgnueabi-"
SDK_CC="${CROSS_PREFIX}gcc"
# strip/readelf 优先用工具链自带的，避免依赖宿主 PATH
CROSS_STRIP="${CROSS_PREFIX}strip"
CROSS_READELF="${CROSS_PREFIX}readelf"
[ -x "$CROSS_STRIP" ] || CROSS_STRIP=arm-linux-gnueabi-strip
[ -x "$CROSS_READELF" ] || CROSS_READELF=arm-linux-gnueabi-readelf
# 目标 ABI 由 --sysroot 与 -B 决定，与编译前端版本无关。
# 宿主有 arm-linux-gnueabi-gcc 时优先用它（CI 走这条路径，已在实际设备验证）；
# 否则退回工具链自带的 gcc。可用 CC 显式覆盖。
if [ -z "${CC:-}" ]; then
	if command -v arm-linux-gnueabi-gcc >/dev/null 2>&1; then
		CC=arm-linux-gnueabi-gcc
	else
		CC=$SDK_CC
	fi
fi
SYSROOT=$($SDK_CC -print-sysroot)
LIBGCC_DIR=$(dirname -- "$($SDK_CC -print-libgcc-file-name)")
if [ ! -f "$SYSROOT/usr/lib/libc.a" ]; then
	echo "目标 sysroot 缺少 libc.a: $SYSROOT" >&2
	exit 1
fi

CFLAGS="-Os -ffunction-sections -fdata-sections -fno-unwind-tables -fno-asynchronous-unwind-tables -march=armv7-a -mfloat-abi=soft --sysroot=$SYSROOT -nostdinc -isystem $($CC -print-file-name=include) -isystem $SYSROOT/usr/include -B$SYSROOT/usr/lib/ -B$LIBGCC_DIR -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0 -fno-stack-protector -std=gnu99 -Wall -I$ROOT_DIR/src -I$SQLITE_DIR -I$BEARSSL_DIR/inc ${EXTRA_CFLAGS:-}"
LDFLAGS="-static -Wl,--gc-sections -fno-use-linker-plugin -fno-lto --sysroot=$SYSROOT -B$SYSROOT/usr/lib/ -B$LIBGCC_DIR"

echo "工具链: $CC"
echo "目标 sysroot: $SYSROOT"

OBJECTS=""
for source in $SOURCES; do
	object="$BUILD_DIR/$(basename "$source" .c).o"
	$CC $CFLAGS -c "$ROOT_DIR/$source" -o "$object"
	OBJECTS="$OBJECTS $object"
done

echo "编译 sqlite3（首次较慢）..."
$CC $CFLAGS $SQLITE_DEFS -c "$SQLITE_DIR/sqlite3.c" -o "$BUILD_DIR/sqlite3.o"
OBJECTS="$OBJECTS $BUILD_DIR/sqlite3.o"

for source in $BEARSSL_SOURCES; do
	object="$BUILD_DIR/bearssl_$(echo "$source" | tr '/' '_' | sed 's/\.c$//').o"
	$CC $CFLAGS -I"$BEARSSL_DIR/src" -c "$BEARSSL_DIR/$source" -o "$object"
	OBJECTS="$OBJECTS $object"
done

$CC $OBJECTS -o "$TARGET" $LDFLAGS -pthread -lm
$CROSS_STRIP --strip-all "$TARGET" 2>/dev/null || true

# 简化版：仅 SQLite 动态链接设备 libsqlite.so，libc/libpthread/BearSSL 全部保持静态
SLIM_LIBS="$ROOT_DIR/../smsims/src/ims/compat/libs"
if [ -f "$SLIM_LIBS/libsqlite.so" ]; then
	echo "构建简化版（仅 SQLite 动态）..."
	SLIM_OBJECTS=$(echo "$OBJECTS" | sed "s|$BUILD_DIR/sqlite3.o||")
	# 设备 libsqlite.so 本身依赖动态 libc，因此 libc/pthread 只能跟随动态；
	# BearSSL 等其余代码仍直接编进可执行文件（静态）。
	SLIM_SQLITE_DIR="$ROOT_DIR/../payload"
	if [ ! -f "$SLIM_SQLITE_DIR/libsqlite.so" ]; then
		SLIM_SQLITE_DIR="$SLIM_LIBS"
	fi
	# 优先用 payload/libsqlite.so（带 SONAME），避免把绝对路径写进 DT_NEEDED
	$CC $SLIM_OBJECTS -o "$OUTPUT_DIR/smswebhook-slim" \
		--sysroot=$SYSROOT -Wl,--gc-sections -fno-use-linker-plugin -fno-lto -nodefaultlibs \
		-B"$SYSROOT/usr/lib/" -B"$LIBGCC_DIR" \
		-L"$SLIM_SQLITE_DIR" \
		-L"$SLIM_LIBS" \
		-l:libsqlite.so -l:libpthread.so.0 -l:libgcc_s.so.1 -l:libdl.so.0 -l:libc.so.0 \
		-Wl,--allow-shlib-undefined \
		-Wl,--dynamic-linker=/lib/ld-uClibc.so.0
	$CROSS_STRIP --strip-all "$OUTPUT_DIR/smswebhook-slim" 2>/dev/null || true
	ls -lh "$OUTPUT_DIR/smswebhook-slim"
fi

if ! $CROSS_READELF -h "$TARGET" | grep -q 'Machine:.*ARM'; then
	echo "错误：产物不是 ARM 程序" >&2
	exit 1
fi
if ! $CROSS_READELF -l "$TARGET" | grep -q 'INTERP'; then
	echo "已生成静态 ARM 程序（无动态解释器）"
fi
for extra in install.sh uninstall.sh; do
	if [ -f "$ROOT_DIR/$extra" ]; then
		cp -f "$ROOT_DIR/$extra" "$OUTPUT_DIR/"
	fi
done
ls -lh "$TARGET"

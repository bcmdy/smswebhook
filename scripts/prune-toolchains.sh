#!/bin/sh
# 清理版本化工具链包，只保留最近 N 份。
#
# 严格边界：只操作 <仓库>/toolchains/ 下的 *.tar.gz 与 manifest.txt，
# 绝不触碰保底包 <仓库>/toolchain.tar.gz。
#
# 用法：
#   sh scripts/prune-toolchains.sh [保留份数] [仓库目录]
#   保留份数默认 3（也可用环境变量 TC_KEEP）
#   仓库目录默认由脚本位置推导，跨仓库调用时可显式指定
set -eu

SELF_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
DEFAULT_ROOT=$(CDPATH= cd -- "$SELF_DIR/.." && pwd)

KEEP=${1:-${TC_KEEP:-3}}
ROOT=${2:-${TC_ROOT:-$DEFAULT_ROOT}}

TC_LIST_DIR="$ROOT/toolchains"
MANIFEST="$TC_LIST_DIR/manifest.txt"

if ! [ "$KEEP" -ge 1 ] 2>/dev/null; then
	echo "保留份数必须是 >=1 的整数，当前: $KEEP" >&2
	exit 1
fi

if [ ! -d "$TC_LIST_DIR" ]; then
	echo "目录不存在，无需清理: $TC_LIST_DIR"
	exit 0
fi

# 按修改时间从旧到新列出（最旧的在前）
LIST=$(ls -1tr "$TC_LIST_DIR"/*.tar.gz 2>/dev/null || true)
if [ -z "$LIST" ]; then
	echo "没有版本化工具链包，无需清理"
	exit 0
fi

COUNT=$(printf '%s\n' "$LIST" | wc -l)
echo "当前版本化包数量: $COUNT，保留上限: $KEEP"

REMOVE_COUNT=$((COUNT - KEEP))
if [ "$REMOVE_COUNT" -le 0 ]; then
	echo "未超出上限，无需删除"
	exit 0
fi

echo "需要删除 $REMOVE_COUNT 份（最旧的优先）"
printf '%s\n' "$LIST" | head -n "$REMOVE_COUNT" | while IFS= read -r victim; do
	[ -n "$victim" ] || continue
	base=$(basename "$victim")
	# 双保险：绝不删除保底包（它本不该出现在 toolchains/ 下，但防误放）
	if [ "$base" = "toolchain.tar.gz" ]; then
		echo "  跳过保底包: $base"
		continue
	fi
	echo "  删除旧包: $base"
	rm -f "$victim"
done

# 同步清单：只保留仍存在的条目
if [ -f "$MANIFEST" ]; then
	TMP="$MANIFEST.tmp.$$"
	: > "$TMP"
	while IFS= read -r line; do
		[ -n "$line" ] || continue
		case "$line" in
		\#*) printf '%s\n' "$line" >> "$TMP"; continue ;;
		esac
		fname=$(printf '%s\n' "$line" | awk '{print $1}')
		if [ -f "$TC_LIST_DIR/$fname" ]; then
			printf '%s\n' "$line" >> "$TMP"
		fi
	done < "$MANIFEST"
	mv -f "$TMP" "$MANIFEST"
fi

echo "清理完成，剩余 $(find "$TC_LIST_DIR" -maxdepth 1 -name '*.tar.gz' -type f | wc -l) 份"

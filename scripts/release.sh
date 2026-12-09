#!/bin/sh
# 编译 ARM 产物并发布 GitHub Release。
#
# 设计目标：一条命令完成「编译 → 打 tag → 创建 Release → 上传产物」，
# 不再依赖推送 tag 触发 CI 的旧机制。
#
# 用法：
#   sh scripts/release.sh [版本号] [选项]
#
# 版本号（必填，或由交互提示）：
#   v1.0.0  /  1.0.0  /  v1.0.0-rc1
#   未传则自动取上一个 tag 递增 patch 并询问确认。
#
# 选项：
#   --toolchain <选择>   同 build.sh：default/latest/<名字>/build/<路径>
#   --draft              创建为草稿 Release（默认直接发布）
#   --prerelease         标记为预发布
#   --notes <文本>       Release 说明（默认自动生成）
#   --notes-file <文件>  从文件读说明
#   --skip-build         跳过编译，直接用已有 output/smswebhook
#   --no-push            只在本地产出，不创建远程 tag / Release
#   --dry-run            演练：打印将要执行的操作，不做任何写操作
#   -h, --help           显示帮助
#
# 认证：
#   创建 Release 需要 GitHub API 认证。按以下顺序查找 token：
#     1. 环境变量 GH_TOKEN / GITHUB_TOKEN
#     2. git 凭据助手（git credential fill，可复用已有推送凭据）
#   都没有时提示手动设置。
#
# 安全约束：
#   · 默认要求工作区干净，避免把未提交改动打进发布
#   · 打 tag 前校验版本号格式与是否已存在
#   · --dry-run 不产生任何远程副作用
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
REPO_SLUG="bcmdy/smswebhook"
ARTIFACT="$ROOT/output/smswebhook"

VERSION=""
TOOLCHAIN_ARG=""
DRAFT=0
PRERELEASE=0
NOTES=""
NOTES_FILE=""
SKIP_BUILD=0
DO_PUSH=1
DRY_RUN=0

usage() {
	cat <<'EOF'
用法: sh scripts/release.sh [版本号] [选项]

版本号:
  v1.0.0 / 1.0.0 / v1.0.0-rc1   省略则基于上一个 tag 自动递增

选项:
  --toolchain <选择>    工具链选择，同 build.sh（default/latest/<名字>/build/<路径>）
  --draft               创建草稿 Release
  --prerelease          标记预发布
  --notes <文本>        Release 说明
  --notes-file <文件>   从文件读说明
  --skip-build          跳过编译，直接用 output/smswebhook
  --no-push             只本地产出，不打远程 tag、不创建 Release
  --dry-run             演练，不做任何写操作
  -h, --help            显示本帮助

认证:
  需要 GH_TOKEN 或 GITHUB_TOKEN，或可用的 git 凭据助手。

示例:
  sh scripts/release.sh v1.0.0
  sh scripts/release.sh v1.0.1 --toolchain build
  sh scripts/release.sh v1.1.0-rc1 --prerelease
  sh scripts/release.sh v1.0.0 --dry-run
EOF
}

while [ $# -gt 0 ]; do
	case "$1" in
	--toolchain)   TOOLCHAIN_ARG=$2; shift 2 ;;
	--draft)       DRAFT=1; shift ;;
	--prerelease)  PRERELEASE=1; shift ;;
	--notes)       NOTES=$2; shift 2 ;;
	--notes-file)  NOTES_FILE=$2; shift 2 ;;
	--skip-build)  SKIP_BUILD=1; shift ;;
	--no-push)     DO_PUSH=0; shift ;;
	--dry-run)     DRY_RUN=1; shift ;;
	-h|--help)     usage; exit 0 ;;
	-*)            echo "未知选项: $1" >&2; usage >&2; exit 1 ;;
	*)             VERSION=$1; shift ;;
	esac
done

info()  { printf '%s\n' "$*"; }
step()  { printf '\n== %s ==\n' "$*"; }
warn()  { printf '警告: %s\n' "$*" >&2; }
die()   { printf '错误: %s\n' "$*" >&2; exit 1; }

run() {
	# dry-run 下只打印
	if [ "$DRY_RUN" = "1" ]; then
		printf '  [dry-run] %s\n' "$*"
		return 0
	fi
	"$@"
}

# ------------------------------------------------------------ 版本号处理 --
normalize_version() {
	case "$1" in
	v*) printf '%s\n' "$1" ;;
	[0-9]*) printf 'v%s\n' "$1" ;;
	*) die "版本号格式不合法: $1（应为 v1.0.0 或 1.0.0）" ;;
	esac
}

suggest_next_version() {
	# 取最近一个 tag；没有则建议 v0.1.0
	LAST=$(git -C "$ROOT" tag -l 'v*' --sort=-v:refname | head -1)
	if [ -z "$LAST" ]; then
		printf 'v0.1.0\n'
		return 0
	fi
	# 去掉前缀 v，按 . 拆出三段；非 semver 时退回 v0.1.0
	BODY=${LAST#v}
	# 去掉 -rcN 之类的后缀
	BODY=${BODY%%-*}
	MAJOR=$(printf '%s' "$BODY" | cut -d. -f1)
	MINOR=$(printf '%s' "$BODY" | cut -d. -f2)
	PATCH=$(printf '%s' "$BODY" | cut -d. -f3)
	case "$MAJOR$MINOR$PATCH" in
	''|*[!0-9]*) printf 'v0.1.0\n'; return 0 ;;
	esac
	printf 'v%s.%s.%s\n' "$MAJOR" "$MINOR" "$((PATCH + 1))"
}

if [ -z "$VERSION" ]; then
	SUGGEST=$(suggest_next_version)
	if [ -t 0 ]; then
		printf '版本号（回车使用 %s）: ' "$SUGGEST"
		read -r INPUT_VERSION || INPUT_VERSION=""
		VERSION=${INPUT_VERSION:-$SUGGEST}
	else
		VERSION=$SUGGEST
	fi
fi
VERSION=$(normalize_version "$VERSION")
TAG="$VERSION"

info "发布版本: $TAG"

# ------------------------------------------------------------ 前置检查 --
step "检查环境"

if [ "$DO_PUSH" = "1" ] && [ "$DRY_RUN" = "0" ]; then
	if [ -n "$(git -C "$ROOT" status --porcelain)" ]; then
		git -C "$ROOT" status --short >&2
		die "工作区有未提交改动，请先提交（或使用 --dry-run 演练）"
	fi
	info "  工作区干净"
fi

# tag 是否已存在
if git -C "$ROOT" rev-parse -q --verify "refs/tags/$TAG" >/dev/null 2>&1; then
	die "tag $TAG 已存在，请换一个版本号"
fi
info "  tag $TAG 可用"

# 远程是否已有该 tag
if [ "$DO_PUSH" = "1" ] && [ "$DRY_RUN" = "0" ]; then
	if git -C "$ROOT" ls-remote --tags origin "$TAG" 2>/dev/null | grep -q .; then
		die "远程已存在 tag $TAG"
	fi
fi

# 认证 token
TOKEN=""
resolve_token() {
	if [ -n "${GH_TOKEN:-}" ]; then
		printf '%s\n' "$GH_TOKEN"
		return 0
	fi
	if [ -n "${GITHUB_TOKEN:-}" ]; then
		printf '%s\n' "$GITHUB_TOKEN"
		return 0
	fi
	# 复用 git 凭据助手
	if command -v git >/dev/null 2>&1; then
		OUT=$(printf 'protocol=https\nhost=github.com\n\n' | git credential fill 2>/dev/null || true)
		PW=$(printf '%s\n' "$OUT" | sed -n 's/^password=//p' | head -1)
		if [ -n "$PW" ]; then
			printf '%s\n' "$PW"
			return 0
		fi
	fi
	return 1
}

if [ "$DO_PUSH" = "1" ] && [ "$DRY_RUN" = "0" ]; then
	if TOKEN=$(resolve_token); then
		info "  已取得 GitHub 凭据（长度 ${#TOKEN}）"
	else
		die "未找到 GitHub 凭据。请设置 GH_TOKEN 或 GITHUB_TOKEN，或配置 git 凭据助手"
	fi
elif [ "$DRY_RUN" = "1" ] && [ "$DO_PUSH" = "1" ]; then
	# dry-run 不实际调用 API，凭据缺失只提示不阻断
	if TOKEN=$(resolve_token 2>/dev/null); then
		info "  已取得 GitHub 凭据（长度 ${#TOKEN}）"
	else
		info "  [dry-run] 未找到凭据，实际发布时会失败"
		TOKEN=""
	fi
fi

# ------------------------------------------------------------ 编译产物 --
if [ "$SKIP_BUILD" = "1" ]; then
	step "跳过编译（--skip-build）"
	[ -f "$ARTIFACT" ] || die "output/smswebhook 不存在，无法跳过编译"
else
	step "编译 ARM 产物"
	if [ -n "$TOOLCHAIN_ARG" ]; then
		run sh "$ROOT/build.sh" --toolchain "$TOOLCHAIN_ARG" arm
	else
		run sh "$ROOT/build.sh" arm
	fi
fi

if [ "$DRY_RUN" = "0" ]; then
	[ -f "$ARTIFACT" ] || die "编译后仍找不到产物: $ARTIFACT"
fi

# 产物校验：必须是 ARM + soft-float
# 即使 --dry-run 也校验（只要产物存在），这样演练能真正反映能否发布。
if [ "$DRY_RUN" = "1" ] && [ ! -f "$ARTIFACT" ]; then
	step "校验产物"
	info "  [dry-run] 产物不存在（未编译），跳过校验"
else
	[ -f "$ARTIFACT" ] || die "找不到产物: $ARTIFACT"
	step "校验产物"
	READELF=$(command -v arm-linux-gnueabi-readelf || command -v readelf)
	HDR=$("$READELF" -h "$ARTIFACT")
	case "$HDR" in
	*Machine:*ARM*) info "  OK  Machine: ARM" ;;
	*) die "产物不是 ARM 架构" ;;
	esac
	FLAGS=$(printf '%s\n' "$HDR" | sed -n 's/.*Flags: *//p' | head -1)
	case "$FLAGS" in
	*soft-float*) info "  OK  soft-float ABI" ;;
	*) die "产物 ABI 不是 soft-float（实际: $FLAGS），可能刷不上设备" ;;
	esac
	FILE_SIZE=$(stat -c%s "$ARTIFACT" 2>/dev/null || stat -f%z "$ARTIFACT")
	info "  产物大小: $FILE_SIZE 字节"
	[ "$FILE_SIZE" -ge 300000 ] || die "产物过小，疑似未编入 sqlite3"
	ARTIFACT_SHA=$(sha256sum "$ARTIFACT" | awk '{print $1}')
	info "  sha256: $ARTIFACT_SHA"
fi

# ------------------------------------------------------------ Release 说明 --
if [ -n "$NOTES_FILE" ]; then
	[ -f "$NOTES_FILE" ] || die "说明文件不存在: $NOTES_FILE"
	BODY=$(cat "$NOTES_FILE")
elif [ -n "$NOTES" ]; then
	BODY=$NOTES
else
	# 自动生成：取最近提交 + 产物信息
	BODY=$(cat <<EOF
## smswebhook $TAG

### 产物

| 文件 | 说明 |
|---|---|
| \`smswebhook\` | ARM32 静态二进制，**下载后可直接推设备** |
| \`smswebhook-$TAG.zip\` | 同上，带版本号归档（内含 smswebhook） |
| \`sha256.txt\` | 所有发布文件的 sha256 与工具链指纹 |

- 架构: ARMv7-A / soft-float ABI / uClibc
- 链接: 静态（无 PT_INTERP）
EOF
)
	if [ "$DRY_RUN" = "0" ]; then
		BODY="$BODY

- 大小: $FILE_SIZE 字节
- sha256: \`$ARTIFACT_SHA\`"
	fi
	BODY="$BODY

### 最近变更

\`\`\`
$(git -C "$ROOT" log --oneline -10)
\`\`\`"
fi

# ------------------------------------------------------------ 本地 tag --
step "创建 tag $TAG"
if [ "$DRY_RUN" = "1" ]; then
	printf '  [dry-run] git tag -a %s -m "发布 %s"\n' "$TAG" "$TAG"
else
	git -C "$ROOT" tag -a "$TAG" -m "发布 $TAG"
	info "  已创建本地 tag"
fi

if [ "$DO_PUSH" = "1" ]; then
	step "推送 tag 到远程"
	run git -C "$ROOT" push origin "$TAG"
fi

# ------------------------------------------------------------ 创建 Release --
if [ "$DO_PUSH" = "1" ]; then
	step "创建 GitHub Release"
	WORK=$(mktemp -d)
	TMP_FILES=""

	cleanup_release() {
		rm -rf "$WORK"
		return 0
	}
	trap cleanup_release EXIT

	if [ "$DRY_RUN" = "0" ]; then
		# 准备上传文件。命名原则与 CI 保持一致：
		#   · 二进制本身叫 smswebhook —— 推设备时就是这个名字，
		#     带版本号用户还得手动改名才能用
		#   · 版本信息放在 zip 包名里：smswebhook-<tag>.zip
		#   · 裸二进制也一并上传，方便直接下载后推设备
		cp -f "$ARTIFACT" "$WORK/smswebhook"
		chmod 755 "$WORK/smswebhook"

		# zip 内显式写入 Unix 权限位（0o755），解压后可直接执行
		python3 - "$WORK" "$TAG" <<'PY'
import os, stat, sys, zipfile

work, tag = sys.argv[1], sys.argv[2]
src = os.path.join(work, 'smswebhook')
zip_path = os.path.join(work, 'smswebhook-%s.zip' % tag)

st = os.stat(src)
zi = zipfile.ZipInfo(filename='smswebhook', date_time=(2026, 1, 1, 0, 0, 0))
zi.create_system = 3           # 3 = Unix，解压工具据此读权限位
zi.external_attr = (stat.S_IMODE(st.st_mode) | stat.S_IFREG) << 16
zi.compress_type = zipfile.ZIP_DEFLATED

with zipfile.ZipFile(zip_path, 'w', allowZip64=True) as z:
    z.writestr(zi, open(src, 'rb').read())
print('  已生成 %s (%d 字节)' % (os.path.basename(zip_path),
                                 os.path.getsize(zip_path)))
PY

		# sha256.txt：只列发布文件名，用户下载后可直接 sha256sum -c
		{
			( cd "$WORK" && sha256sum smswebhook "smswebhook-$TAG.zip" )
			if [ -f "$ROOT/output/sha256.txt" ]; then
				echo "# ---- 构建期原始指纹（产物与工具链）----"
				sed 's/^/# /' "$ROOT/output/sha256.txt"
			fi
		} > "$WORK/sha256.txt"
		echo "  发布文件："
		ls -l "$WORK" | sed 's/^/    /'
	fi

	# 组装 API 请求体
	API_BODY="$WORK/release.json"
	if [ "$DRY_RUN" = "0" ]; then
		DRAFT_JSON=$([ "$DRAFT" = "1" ] && echo true || echo false)
		PRE_JSON=$([ "$PRERELEASE" = "1" ] && echo true || echo false)
		# 用 python 生成 JSON，避免转义问题
		python3 - "$TAG" "$DRAFT_JSON" "$PRE_JSON" "$BODY" > "$API_BODY" <<'PY'
import json, sys
tag, draft, pre, body = sys.argv[1], sys.argv[2] == 'true', sys.argv[3] == 'true', sys.argv[4]
print(json.dumps({
    "tag_name": tag,
    "name": tag,
    "body": body,
    "draft": draft,
    "prerelease": pre,
}, ensure_ascii=False))
PY

		info "  调用 GitHub API 创建 Release..."
		RESP=$(curl -sS -w '\n%{http_code}' -X POST \
			-H "Authorization: Bearer $TOKEN" \
			-H "Accept: application/vnd.github+json" \
			-H "X-GitHub-Api-Version: 2022-11-28" \
			--data-binary "@$API_BODY" \
			"https://api.github.com/repos/$REPO_SLUG/releases" 2>&1) || die "API 请求失败"

		CODE=$(printf '%s\n' "$RESP" | tail -1)
		JSON=$(printf '%s\n' "$RESP" | sed '$d')
		case "$CODE" in
		201) info "  Release 创建成功" ;;
		422)
			warn "Release 创建失败(422)，可能已存在。响应："
			printf '%s\n' "$JSON" >&2
			die "请检查是否已为该 tag 创建过 Release"
			;;
		401|403)
			warn "认证失败($CODE)"
			printf '%s\n' "$JSON" >&2
			die "token 无效或权限不足（需要 contents:write）"
			;;
		*)
			warn "Release 创建失败(HTTP $CODE)"
			printf '%s\n' "$JSON" >&2
			exit 1
			;;
		esac

		# 解析上传地址
		UPLOAD_URL=$(printf '%s' "$JSON" | python3 -c 'import json,sys; print(json.load(sys.stdin).get("upload_url",""))' 2>/dev/null || true)
		RELEASE_URL=$(printf '%s' "$JSON" | python3 -c 'import json,sys; print(json.load(sys.stdin).get("html_url",""))' 2>/dev/null || true)
		if [ -z "$UPLOAD_URL" ]; then
			warn "未能解析上传地址，请到网页手动上传产物"
			exit 1
		fi
		# upload_url 形如 https://uploads.github.com/...{?name,label}
		UPLOAD_BASE=$(printf '%s' "$UPLOAD_URL" | sed 's/{.*}$//')

		step "上传产物"
		for f in "$WORK/smswebhook" "$WORK/smswebhook-$TAG.zip" "$WORK/sha256.txt"; do
			NAME=$(basename "$f")
			UP=$(curl -sS -w '\n%{http_code}' -X POST \
				-H "Authorization: Bearer $TOKEN" \
				-H "Accept: application/vnd.github+json" \
				-H "Content-Type: application/octet-stream" \
				--data-binary "@$f" \
				"$UPLOAD_BASE?name=$NAME" 2>&1) || die "上传 $NAME 失败"
			UP_CODE=$(printf '%s\n' "$UP" | tail -1)
			case "$UP_CODE" in
			201) info "  已上传: $NAME" ;;
			*) warn "上传 $NAME 失败(HTTP $UP_CODE)"; printf '%s\n' "$UP" | sed '$d' >&2 ;;
			esac
		done

		step "完成"
		info "  Release: ${RELEASE_URL:-（见仓库 Releases 页面）}"
		info "  版本:    $TAG"
		info "  产物:    smswebhook ($FILE_SIZE 字节)"
		info "  归档:    smswebhook-$TAG.zip"
	else
		printf '  [dry-run] POST https://api.github.com/repos/%s/releases\n' "$REPO_SLUG"
		printf '  [dry-run] 上传 smswebhook、smswebhook-%s.zip 与 sha256.txt\n' "$TAG"
	fi
else
	step "跳过发布（--no-push）"
	info "  已创建本地 tag $TAG"
	info "  产物: $ARTIFACT"
fi

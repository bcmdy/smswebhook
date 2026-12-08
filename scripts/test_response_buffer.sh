#!/bin/sh
# 响应缓冲区回归测试（问题 4）。
#
# 用 mock HTTP 服务复现真实平台的响应特征：
#   · 飞书响应头经火山 CDN 约 1301 B，超过旧版 1024 B 缓冲区；
#   · 旧代码读不到 \r\n\r\n，把响应头当响应体校验，误判为失败。
#
# 用法： sh scripts/test_response_buffer.sh [被测二进制]
#   默认使用 output/smswebhook-host
#
# 依赖：python3（建库 + mock 服务）、curl。
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
BIN=${1:-$ROOT/output/smswebhook-host}
TMP=${TMPDIR:-/tmp}/smswebhook-buf.$$
PORT_APP=19195
PORT_HOOK=19196
APP_PID=""
HOOK_PID=""
FAILED=0

if [ ! -x "$BIN" ]; then
	echo "被测二进制不存在或不可执行: $BIN" >&2
	exit 1
fi

cleanup() {
	[ -n "$APP_PID" ] && kill "$APP_PID" 2>/dev/null || true
	[ -n "$HOOK_PID" ] && kill "$HOOK_PID" 2>/dev/null || true
	rm -rf "$TMP"
}
trap cleanup EXIT

mkdir -p "$TMP"

# ---------------------------------------------------------------- mock 服务 --
# /ok-1301     1301 B 响应头 + {"code":0,...}      → 旧版失败，新版成功
# /fail-1301   1301 B 响应头 + {"code":19001,...}  → 新旧都失败（正常失败）
# /huge-9000   9000 B 响应头 + {"code":0,...}      → 超出 8192 B，应报"响应头不完整"
cat > "$TMP/mock.py" <<'PY'
import http.server
import socketserver
import sys

SUCCESS = b'{"code":0,"data":{},"msg":"success"}'
FAILURE = b'{"code":19001,"data":{},"msg":"param invalid"}'


def pad_header(target_len, body_len):
    """构造总长度约等于 target_len 的响应头（含首行与结尾空行）。"""
    lines = [b"HTTP/1.1 200 OK",
             b"Server: volc-dcdn",
             b"Content-Type: application/json;charset=utf-8",
             b"Content-Length: %d" % body_len]
    base = b"\r\n".join(lines) + b"\r\n\r\n"
    need = target_len - len(base)
    if need > 0:
        # 用多个追踪字段拼出真实 CDN 的形态
        fields = []
        i = 0
        while sum(len(f) for f in fields) < need:
            name = b"x-tt-trace-%d" % i
            # 每个字段行 = name + ": " + value + "\r\n"
            value_len = min(240, max(1, need - sum(len(f) for f in fields)))
            value_len = max(1, value_len - len(name) - 4)
            fields.append(name + b": " + b"a" * value_len + b"\r\n")
            i += 1
        pad = b"".join(fields)
        pad = pad[:need]
        if not pad.endswith(b"\r\n"):
            pad = pad[: max(0, len(pad) - 2)] + b"\r\n"
        return b"\r\n".join(lines) + b"\r\n" + pad + b"\r\n"
    return base


class H(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def do_POST(self):
        n = int(self.headers.get("Content-Length", "0") or 0)
        if n:
            self.rfile.read(n)
        path = self.path.split("?")[0]
        if path == "/ok-1301":
            hdr, body = pad_header(1301, len(SUCCESS)), SUCCESS
        elif path == "/fail-1301":
            hdr, body = pad_header(1301, len(FAILURE)), FAILURE
        elif path == "/huge-9000":
            hdr, body = pad_header(9000, len(SUCCESS)), SUCCESS
        else:
            hdr, body = pad_header(224, len(SUCCESS)), SUCCESS
        with open(sys.argv[1], "a") as f:
            f.write("%s %d\n" % (path, len(hdr) + len(body)))
        self.wfile.write(hdr + body)
        self.wfile.flush()

    def log_message(self, *a):
        pass


socketserver.TCPServer.allow_reuse_address = True
with socketserver.TCPServer(("127.0.0.1", int(sys.argv[2])), H) as s:
    s.serve_forever()
PY

python3 "$TMP/mock.py" "$TMP/hook.log" "$PORT_HOOK" &
HOOK_PID=$!
sleep 1

# ------------------------------------------------------------ 单用例执行器 --
run_case() {
	name=$1
	path=$2
	expect_ok=$3
	expect_msg=$4

	rm -f "$TMP/sms.db"
	python3 - "$TMP/sms.db" <<'PY'
import sqlite3, sys
db = sqlite3.connect(sys.argv[1])
db.execute("CREATE TABLE sms(id INTEGER PRIMARY KEY, Number TEXT, Tag TEXT,"
           " Content TEXT, Year INT, Month INT, Day INT, Hour INT, Minute INT,"
           " Second INT, ind TEXT)")
db.execute("INSERT INTO sms VALUES(1,'10086','','回归测试短信',2026,12,8,19,0,0,'0')")
db.commit()
PY

	cat > "$TMP/conf.txt" <<EOF
enabled=1
listen_port=$PORT_APP
interval=3600
baseline=0
sms_db=$TMP/sms.db
headtxt=
t0_enabled=1
t0_name=回归测试
t0_platform=feishu
t0_webhook=http://127.0.0.1:$PORT_HOOK/$path
t0_verify=1
EOF

	rm -f /tmp/smswebhook.log
	"$BIN" -c "$TMP/conf.txt" > "$TMP/app.log" 2>&1 &
	APP_PID=$!

	ready=0
	i=0
	while [ "$i" -lt 50 ]; do
		if curl -s -o /dev/null "http://127.0.0.1:$PORT_APP/api/status"; then
			ready=1
			break
		fi
		i=$((i + 1))
		sleep 0.1
	done
	if [ "$ready" != "1" ]; then
		echo "  [失败] 应用未在预期时间内启动"
		sed -n '1,20p' "$TMP/app.log"
		FAILED=1
		kill "$APP_PID" 2>/dev/null || true
		APP_PID=""
		return
	fi

	reply=$(curl -s -X POST "http://127.0.0.1:$PORT_APP/api/check")
	kill "$APP_PID" 2>/dev/null || true
	APP_PID=""
	wait "$APP_PID" 2>/dev/null || true

	# /api/check 的 ok 只表示"检查流程本身跑通"；单个目标的成败会
	# 记进日志并进入重试队列，所以断言以日志为准。
	logtext=$(cat /tmp/smswebhook.log 2>/dev/null | tr '\n' ' ')

	ok=0
	case "$reply" in
	*'"ok":true'*) ok=1 ;;
	esac

	bad=0
	if [ "$expect_ok" = "1" ]; then
		# 应判定成功：日志里必须是"推送成功"，且不能出现校验失败
		case "$logtext" in
		*"推送成功"*) : ;;
		*) bad=1 ;;
		esac
		case "$logtext" in
		*"响应校验未通过"*|*"响应头不完整"*) bad=1 ;;
		esac
	else
		# 应判定失败：日志里必须出现预期错误
		if [ -n "$expect_msg" ]; then
			case "$logtext" in
			*"$expect_msg"*) : ;;
			*) bad=1 ;;
			esac
		fi
		case "$logtext" in
		*"推送成功"*) bad=1 ;;
		esac
	fi

	if [ "$bad" = "0" ]; then
		echo "  [通过] $name"
	else
		echo "  [失败] $name"
		echo "        返回: $reply"
		echo "        日志: $(echo "$logtext" | tail -c 400)"
		FAILED=1
	fi
}

echo "== 响应缓冲区回归测试 =="
echo "被测二进制: $BIN"

run_case "1301 B 响应头 + code:0 应判定成功" ok-1301 1 ""
run_case "1301 B 响应头 + code:19001 应判定失败" fail-1301 0 "响应校验未通过"
run_case "9000 B 响应头应报缓冲区不足" huge-9000 0 "响应头不完整"

if [ -n "$HOOK_PID" ]; then
	kill "$HOOK_PID" 2>/dev/null || true
	HOOK_PID=""
fi

if [ "$FAILED" != "0" ]; then
	echo "== 结论：存在失败用例 =="
	exit 1
fi
echo "== 结论：全部通过 =="
